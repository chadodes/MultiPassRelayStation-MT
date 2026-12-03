/*
  MultipassRelayStation — Stage A sniffer (SPEC.md §11)
  ------------------------------------------------------
  RX-ONLY. One radio at a time (default Radio 1 / LongFast), or both
  together with the 'b' serial command. Parses the 16-byte Meshtastic
  header of every received packet and prints (from, id, channel hash,
  hop_limit, RSSI, SNR). Nothing is ever transmitted.

  Radio parameters are Meshtastic's exact preset values, verified
  2026-12-01 from Chad's own Meshtastic 2.8.3 source tree:
    LongFast : 906.875 MHz, BW 250 kHz, SF 11, CR 4/5, sync 0x2B, pre 16
    LongTurbo: 908.750 MHz, BW 500 kHz, SF 11, CR 4/8, sync 0x2B, pre 16
  (MeshRadio.h modemPresetToParams; LongTurbo CR is 4/8, not 4/5.)

  Channel hashes are computed at boot the same way Meshtastic does
  (Channels.cpp generateHash): xorHash(channel name) XOR xorHash(default
  PSK). Expected results, verified by hand 2026-12-02:
    LongFast  0x08     LongTurbo 0x76
  If the boot log shows anything else, the name/PSK constants are wrong
  and no packet will ever validate — fix them before trusting a quiet
  sniffer.

  Board facts (from the Nov 2026 T-LoRa Dual work):
  - Shared SPI: SCK 25, MOSI 32, MISO 33.
  - Radio 1: CS 27, IRQ 37, RST 26, BUSY 36, FEM TX 14 / RX 10.
  - Radio 2: CS 13, IRQ 34, RST 21, BUSY 39, FEM TX 15 / RX 9.
  - GPIO 9 (RX2 FEM) is a flash pin and is NEVER driven.
  - RadioLib begin() defaults to the LDO regulator; this board has no
    DC-DC inductor, so setRegulatorDCDC() must never be called (that
    was the original TX-failure root cause — see MeshCore
    CustomLR1121.h). LDO is forced explicitly below as a belt-and-braces
    check that the call exists; if it ever fails to compile, plain
    begin() is already LDO.
  - TCXO 1.6 V (proven on this board).

  Serial commands (115200 baud):
    1  listen on Radio 1 / LongFast only
    2  listen on Radio 2 / LongTurbo only
    b  listen on both radios
    s  print counters now
    h  print this help

  Flash like the other bench sketches: hold BOOT, power up, upload,
  power-cycle without BOOT. Antennas on before power, always.
*/

#include <Arduino.h>
#include <RadioLib.h>
#include <SPI.h>

// ---- Pins ---------------------------------------------------------------
#define LORA_SCK 25
#define LORA_MOSI 32
#define LORA_MISO 33

#define R1_CS 27
#define R1_IRQ 37
#define R1_RST 26
#define R1_BUSY 36

#define R2_CS 13
#define R2_IRQ 34
#define R2_RST 21
#define R2_BUSY 39

#define SW1_TX 14
#define SW1_RX 10
#define SW2_TX 15
// SW2_RX is GPIO 9 — flash pin, never driven. Radio 2 receives fine
// without it (proven by the Nov 28 gating test).

// ---- Meshtastic protocol constants (SPEC.md §2) -------------------------
// Default public-channel PSK (Meshtastic Channels.h `defaultpsk`).
static const uint8_t kDefaultPsk[16] = {
    0xd4, 0xf1, 0xbb, 0x3a, 0x20, 0x29, 0x07, 0x59,
    0xf0, 0xbc, 0xff, 0xab, 0xcf, 0x4e, 0x69, 0x01};
static const char *kNameLF = "LongFast";
static const char *kNameLT = "LongTurbo";

// Meshtastic Channels.cpp xorHash: plain byte-wise XOR.
static uint8_t xorHash(const uint8_t *p, size_t len)
{
  uint8_t code = 0;
  for (size_t i = 0; i < len; i++)
    code ^= p[i];
  return code;
}

static uint8_t channelHash(const char *name)
{
  return xorHash((const uint8_t *)name, strlen(name)) ^
         xorHash(kDefaultPsk, sizeof(kDefaultPsk));
}

// ---- Per-side config -----------------------------------------------------
struct SideConfig {
  const char *label;    // "LF" / "LT"
  const char *preset;   // "LongFast" / "LongTurbo"
  float freqMHz;
  float bwKhz;
  uint8_t sf;
  uint8_t cr;           // coding rate denominator: 5 => 4/5, 8 => 4/8
  uint8_t hash;         // computed at boot, expected 0x08 / 0x76
};

static SideConfig kSideLF = {"LF", kNameLF, 906.875f, 250.0f, 11, 5, 0};
static SideConfig kSideLT = {"LT", kNameLT, 908.750f, 500.0f, 11, 8, 0};

// ---- Radios --------------------------------------------------------------
SPIClass radioSPI(VSPI);
LR1121 radio1 = new Module(R1_CS, R1_IRQ, R1_RST, R1_BUSY, radioSPI);
LR1121 radio2 = new Module(R2_CS, R2_IRQ, R2_RST, R2_BUSY, radioSPI);

volatile bool flag1 = false;
volatile bool flag2 = false;

#if defined(ESP8266) || defined(ESP32)
ICACHE_RAM_ATTR
#endif
void onRx1(void) { flag1 = true; }
#if defined(ESP8266) || defined(ESP32)
ICACHE_RAM_ATTR
#endif
void onRx2(void) { flag2 = true; }

// ---- Counters ------------------------------------------------------------
struct Counters {
  uint32_t rx = 0;        // packets read (any hash)
  uint32_t valid = 0;     // channel hash matched this side
  uint32_t hashMiss = 0;  // heard, wrong channel hash
  uint32_t crcFail = 0;
  uint32_t hop0 = 0;      // valid packets already at hop limit 0
  uint32_t tooShort = 0;  // < 17 bytes, no header to parse
};
static Counters c1, c2;

static bool listen1 = true;   // Stage A default: Radio 1 / LongFast only
static bool listen2 = false;

static uint32_t lastStatsMs = 0;

// ---- Helpers -------------------------------------------------------------
static void printHex32(uint32_t v)
{
  char buf[9];
  snprintf(buf, sizeof(buf), "%08x", v);
  Serial.print(buf);
}

static uint32_t le32(const uint8_t *p)
{
  return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void printStats()
{
  Serial.println(F("--- counters ---"));
  Serial.print(F("R1 LongFast : rx="));
  Serial.print(c1.rx);
  Serial.print(F(" valid="));
  Serial.print(c1.valid);
  Serial.print(F(" hashMiss="));
  Serial.print(c1.hashMiss);
  Serial.print(F(" crcFail="));
  Serial.print(c1.crcFail);
  Serial.print(F(" hop0="));
  Serial.print(c1.hop0);
  Serial.print(F(" short="));
  Serial.println(c1.tooShort);
  Serial.print(F("R2 LongTurbo: rx="));
  Serial.print(c2.rx);
  Serial.print(F(" valid="));
  Serial.print(c2.valid);
  Serial.print(F(" hashMiss="));
  Serial.print(c2.hashMiss);
  Serial.print(F(" crcFail="));
  Serial.print(c2.crcFail);
  Serial.print(F(" hop0="));
  Serial.print(c2.hop0);
  Serial.print(F(" short="));
  Serial.println(c2.tooShort);
}

static void printHelp()
{
  Serial.println(F("commands: 1 = R1/LongFast only, 2 = R2/LongTurbo only, "
                   "b = both, s = stats, h = help"));
}

// FEM switch: RX only in this stage. TX lines stay LOW throughout.
static void femRx1() { digitalWrite(SW1_TX, LOW); digitalWrite(SW1_RX, HIGH); }
static void femRx2() { digitalWrite(SW2_TX, LOW); /* GPIO 9 untouched */ }

static bool beginRadio(LR1121 &radio, const SideConfig &cfg, const char *name)
{
  // TCXO reference voltage on DIO3. The field is a plain float in
  // RadioLib 7.x and already defaults to 1.6 V; set explicitly so a
  // future default change can never silently break this board.
  radio.tcxoVoltage = 1.6f;
  Serial.print(name);
  Serial.print(F(" init ... "));
  ConfigLoRa_t config;
  config.frequency = cfg.freqMHz;  // float MHz in RadioLib 7.x
  config.bandwidth = cfg.bwKhz;
  config.spreadingFactor = cfg.sf;
  config.codingRate = cfg.cr;
  config.syncWord = 0x2B;
  config.power = 22;  // HP PA state for later stages; RX-only here
  config.preambleLength = 16;
  int state = radio.begin(config);
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(F("begin FAILED, code "));
    Serial.println(state);
    return false;
  }
  // LDO regulator: the board has no DC-DC inductor. begin() already
  // defaults to LDO; force it explicitly so a library change can never
  // silently reintroduce the -705 TX wedge.
  state = radio.setRegulatorLDO();
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(F("setRegulatorLDO FAILED, code "));
    Serial.println(state);
    return false;
  }
  state = radio.setOutputPower(22, true);  // force high-power PA
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(F("setOutputPower FAILED, code "));
    Serial.println(state);
    return false;
  }
  // Meshtastic packets use explicit header + CRC-16; begin() already
  // enables CRC-16 (LR11x0::begin calls setCRC(2)), so nothing more
  // is needed here — this comment is the record of that check.
  Serial.println(F("ok"));
  return true;
}

static void startRx(LR1121 &radio, void (*femRx)(), const char *name)
{
  femRx();
  int state = radio.startReceive();
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(name);
    Serial.print(F(" startReceive FAILED, code "));
    Serial.println(state);
  }
}

// Handle one flagged reception. Never transmits.
static void handleRx(LR1121 &radio, const SideConfig &cfg, Counters &cnt,
                     const char *side)
{
  uint8_t buf[256];
  size_t len = radio.getPacketLength();
  if (len > sizeof(buf))
    len = sizeof(buf);
  int state = radio.readData(buf, len);
  if (state == RADIOLIB_ERR_CRC_MISMATCH) {
    cnt.crcFail++;
    Serial.print(side);
    Serial.println(F(" CRC mismatch (packet heard, CRC failed)"));
  } else if (state != RADIOLIB_ERR_NONE) {
    Serial.print(side);
    Serial.print(F(" readData FAILED, code "));
    Serial.println(state);
  } else {
    cnt.rx++;
    if (len < 17) {
      cnt.tooShort++;
      Serial.print(side);
      Serial.print(F(" too short: "));
      Serial.print(len);
      Serial.println(F(" bytes"));
    } else {
      uint32_t to = le32(&buf[0]);
      uint32_t from = le32(&buf[4]);
      uint32_t id = le32(&buf[8]);
      uint8_t flags = buf[12];
      uint8_t hash = buf[13];
      uint8_t hopLimit = flags & 0x07;
      uint8_t hopStart = (flags >> 5) & 0x07;
      bool ok = (hash == cfg.hash);
      if (ok) {
        cnt.valid++;
        if (hopLimit == 0)
          cnt.hop0++;
      } else {
        cnt.hashMiss++;
      }
      Serial.print(side);
      Serial.print(ok ? F(" VALID  ") : F(" hash?  "));
      Serial.print(F("from=0x"));
      printHex32(from);
      Serial.print(F(" id=0x"));
      printHex32(id);
      Serial.print(F(" to=0x"));
      printHex32(to);
      Serial.print(F(" hash=0x"));
      if (hash < 0x10)
        Serial.print('0');
      Serial.print(hash, HEX);
      Serial.print(F(" hop="));
      Serial.print(hopLimit);
      Serial.print('/');
      Serial.print(hopStart);
      Serial.print(F(" len="));
      Serial.print(len);
      Serial.print(F(" RSSI="));
      Serial.print(radio.getRSSI());
      Serial.print(F(" SNR="));
      Serial.println(radio.getSNR());
    }
  }
  // Back to listening immediately.
  radio.startReceive();
}

// ---- Setup / loop --------------------------------------------------------
void setup()
{
  Serial.begin(115200);
  delay(500);
  Serial.println();
  Serial.println(F("=== MultipassRelayStation — Stage A sniffer (RX only) ==="));

  kSideLF.hash = channelHash(kNameLF);
  kSideLT.hash = channelHash(kNameLT);
  Serial.print(F("LongFast  hash = 0x"));
  Serial.println(kSideLF.hash, HEX);
  Serial.print(F("LongTurbo hash = 0x"));
  Serial.println(kSideLT.hash, HEX);
  if (kSideLF.hash != 0x08 || kSideLT.hash != 0x76) {
    Serial.println(F("WARNING: hashes differ from verified 0x08/0x76 — "
                     "check name/PSK constants before trusting this run."));
  }

  pinMode(SW1_TX, OUTPUT);
  pinMode(SW1_RX, OUTPUT);
  pinMode(SW2_TX, OUTPUT);
  digitalWrite(SW1_TX, LOW);
  digitalWrite(SW1_RX, LOW);
  digitalWrite(SW2_TX, LOW);

  radioSPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, R1_CS);

  bool ok1 = beginRadio(radio1, kSideLF, "R1 LongFast ");
  bool ok2 = beginRadio(radio2, kSideLT, "R2 LongTurbo");
  if (!ok1 || !ok2) {
    Serial.println(F("HALT: a radio failed to init. Note the code above, "
                     "power-cycle, and report back."));
    while (true) {
      delay(1000);
    }
  }

  radio1.setIrqAction(onRx1);
  radio2.setIrqAction(onRx2);

  // Default: Radio 1 only (Stage A step 1). '2' / 'b' from serial.
  if (listen1)
    startRx(radio1, femRx1, "R1");
  if (listen2)
    startRx(radio2, femRx2, "R2");

  Serial.println(F("Listening on R1 / LongFast. Send 2 for LongTurbo, "
                   "b for both, s for stats, h for help."));
  lastStatsMs = millis();
}

void loop()
{
  if (Serial.available()) {
    char c = (char)Serial.read();
    switch (c) {
    case '1':
      listen1 = true;
      listen2 = false;
      flag1 = false;
      flag2 = false;
      startRx(radio1, femRx1, "R1");
      Serial.println(F("Now listening: R1 / LongFast only"));
      break;
    case '2':
      listen1 = false;
      listen2 = true;
      flag1 = false;
      flag2 = false;
      startRx(radio2, femRx2, "R2");
      Serial.println(F("Now listening: R2 / LongTurbo only"));
      break;
    case 'b':
      listen1 = listen2 = true;
      flag1 = false;
      flag2 = false;
      startRx(radio1, femRx1, "R1");
      startRx(radio2, femRx2, "R2");
      Serial.println(F("Now listening: BOTH radios"));
      break;
    case 's':
      printStats();
      break;
    case 'h':
      printHelp();
      break;
    default:
      break;
    }
  }

  if (listen1 && flag1) {
    flag1 = false;
    handleRx(radio1, kSideLF, c1, "R1");
  }
  if (listen2 && flag2) {
    flag2 = false;
    handleRx(radio2, kSideLT, c2, "R2");
  }

  if (millis() - lastStatsMs > 60000) {
    lastStatsMs = millis();
    printStats();
  }
  delay(5);
}
