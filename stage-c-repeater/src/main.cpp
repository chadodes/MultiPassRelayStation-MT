/*
  MultipassRelayStation — Stage C: LongFast repeater (SPEC.md §11)
  -------------------------------------------------------------------
  THE FIRST STAGE THAT TRANSMITS. Both radios receive as in Stage B
  (seen-table, NEW/DUP classification). On top of that, Radio 1 /
  LongFast now REPEATS: a valid NEW packet with hop_limit > 0 is
  retransmitted once on Radio 1 after a randomised 250–1000 ms
  backoff, byte-identical except hop_limit decremented by 1
  (SPEC.md §4, same-side half). If the same packet is heard again on
  Radio 1 before the backoff fires — another repeater won — the
  pending repeat is cancelled (flood suppression). Radio 2 /
  LongTurbo remains receive-only in this stage; cross-side bridging
  is Stage D. The 'r' key toggles the repeater off, returning the
  firmware to pure Stage B behaviour. ANSI colour is OFF by default
  (Chad's miniterm console shows the codes raw); 'a' enables it for
  colour-capable terminals like PuTTY.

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
    c  clear the seen-table (test aid: next sighting is NEW again)
    a  toggle ANSI colour in the serial output (OFF by default;
       enable it in a colour-capable terminal like PuTTY)
    r  toggle the Radio 1 repeater on/off (on by default)
    h  print this help

  Flash like the other bench sketches: hold BOOT, power up, upload,
  power-cycle without BOOT. Antennas on before power, always.
*/

#include <Arduino.h>
#include <Adafruit_NeoPixel.h>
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

#define LED_PIN 5  // WS2812 NeoPixel status LED

// Firmware revision. Scheme (project README): minor number = stage
// (A=0.1, B=0.2, C=0.3, D=0.4, E=0.5; 1.0.0 = full bridge), patch
// bumps per build handed to Chad. Release bins are named
// multipass-stage-<x>-v<rev>.bin.
#define FW_REV "0.3.1"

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
  uint32_t newPkt = 0;    // valid + first sighting in the seen-table
  uint32_t dup = 0;       // valid + already in the seen-table
  uint32_t hashMiss = 0;  // heard, wrong channel hash
  uint32_t crcFail = 0;
  uint32_t hop0 = 0;      // valid packets already at hop limit 0
  uint32_t tooShort = 0;  // < 17 bytes, no header to parse
  uint32_t txRepeat = 0;      // repeats actually transmitted (Stage C)
  uint32_t txSuppressed = 0;  // pending repeats cancelled: heard again
  uint32_t txBusy = 0;        // NEW packets skipped: a repeat was pending
};
static Counters c1, c2;

static bool listen1 = true;   // Stage B default: BOTH radios listening
static bool listen2 = true;

static uint32_t lastStatsMs = 0;

// ---- Seen-table (SPEC.md §5) ---------------------------------------------
// One table shared by BOTH sides: the key is (from, id) regardless of
// which radio heard it — that is what will let the bridge proper treat
// "heard on LongFast" and "heard on LongTurbo" as the same packet.
// Ring buffer of the last 256 keys; an entry counts as seen for
// 5 minutes from its first sighting.
struct SeenEntry {
  uint32_t from = 0;
  uint32_t id = 0;
  uint32_t seenMs = 0;
  bool used = false;
};
static SeenEntry seenTable[256];
static uint8_t seenHead = 0;      // next insert slot (wraps at 256)
static uint32_t seenStored = 0;   // entries currently held, max 256
static const uint32_t kSeenExpiryMs = 5UL * 60UL * 1000UL;

// Returns true if (from, id) was already seen within the expiry window.
// Otherwise records it as seen now and returns false.
static bool seenCheckAndInsert(uint32_t from, uint32_t id)
{
  uint32_t now = millis();
  for (int i = 0; i < 256; i++) {
    if (seenTable[i].used && seenTable[i].from == from &&
        seenTable[i].id == id &&
        (uint32_t)(now - seenTable[i].seenMs) < kSeenExpiryMs)
      return true;
  }
  seenTable[seenHead].from = from;
  seenTable[seenHead].id = id;
  seenTable[seenHead].seenMs = now;
  seenTable[seenHead].used = true;
  seenHead++;  // uint8_t wraps 255 -> 0 on its own
  if (seenStored < 256)
    seenStored++;
  return false;
}

static void seenClear()
{
  for (int i = 0; i < 256; i++)
    seenTable[i].used = false;
  seenHead = 0;
  seenStored = 0;
}

// ---- Status LED ------------------------------------------------------------
// Blink language (Chad, 2026-12-02): the blink COUNT names the radio —
// Radio 1 = 1 blink, Radio 2 = 2 blinks. Colour names the direction:
// green = received, red = transmitted (red live from Stage C, when
// Radio 1 repeats). A single white blink
// at boot proves the LED is alive. Non-blocking: events queue and a
// small state machine in loop() plays them, so blinking can never
// stall packet handling.
static Adafruit_NeoPixel led(1, LED_PIN, NEO_GRB + NEO_KHZ800);

struct LedEvent {
  uint32_t color;
  uint8_t blinks;
};
static LedEvent ledQueue[4];
static uint8_t ledQHead = 0;  // next slot to play
static uint8_t ledQTail = 0;  // next slot to fill
static bool ledActive = false;
static bool ledPhaseOn = false;
static uint8_t ledBlinksLeft = 0;
static uint32_t ledEventColor = 0;
static uint32_t ledNextMs = 0;
static const uint32_t kLedOnMs = 120;
static const uint32_t kLedOffMs = 120;

static void ledQueueEvent(uint32_t color, uint8_t blinks)
{
  uint8_t next = (ledQTail + 1) % 4;
  if (next == ledQHead)
    return;  // queue full — a status blink is not worth blocking for
  ledQueue[ledQTail].color = color;
  ledQueue[ledQTail].blinks = blinks;
  ledQTail = next;
}

// sideNum is 1 or 2; the blink count equals the radio number.
static void ledEvent(int sideNum, bool isTx)
{
  uint32_t color = isTx ? led.Color(255, 0, 0) : led.Color(0, 255, 0);
  ledQueueEvent(color, (uint8_t)sideNum);
}

static void ledService()
{
  uint32_t now = millis();
  if (!ledActive) {
    if (ledQHead == ledQTail)
      return;  // nothing queued
    ledEventColor = ledQueue[ledQHead].color;
    ledBlinksLeft = ledQueue[ledQHead].blinks;
    ledQHead = (ledQHead + 1) % 4;
    ledActive = true;
    ledPhaseOn = true;
    led.setPixelColor(0, ledEventColor);
    led.show();
    ledNextMs = now + kLedOnMs;
    return;
  }
  if ((int32_t)(now - ledNextMs) < 0)
    return;  // still in the current phase
  if (ledPhaseOn) {
    led.clear();
    led.show();
    ledPhaseOn = false;
    ledBlinksLeft--;
    if (ledBlinksLeft == 0)
      ledActive = false;
    else
      ledNextMs = now + kLedOffMs;
  } else {
    led.setPixelColor(0, ledEventColor);
    led.show();
    ledPhaseOn = true;
    ledNextMs = now + kLedOnMs;
  }
}

// ---- Serial colour (ANSI) --------------------------------------------------
// Colour scheme (Chad, 2026-12-02): hue = direction (green family =
// received, red family = transmitted), intensity = radio (normal =
// Radio 1, bright = Radio 2). Yellow = not-ours / damaged (hash miss,
// CRC fail). OFF by default — Chad's miniterm console renders the
// codes raw; 'a' turns colour on for terminals like PuTTY.
static bool colorOn = false;
static const char *kColR1Rx = "\033[32m";   // green
static const char *kColR2Rx = "\033[92m";   // bright green
static const char *kColR1Tx = "\033[31m";   // red (Stage C)
static const char *kColR2Tx = "\033[91m";   // bright red (Stage C)
static const char *kColWarn = "\033[33m";   // yellow
static const char *kColOff = "\033[0m";

static void colStart(const char *code)
{
  if (colorOn)
    Serial.print(code);
}
static void colEnd()
{
  if (colorOn)
    Serial.print(kColOff);
}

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
  Serial.print(F(" new="));
  Serial.print(c1.newPkt);
  Serial.print(F(" dup="));
  Serial.print(c1.dup);
  Serial.print(F(" tx="));
  Serial.print(c1.txRepeat);
  Serial.print(F(" txSupp="));
  Serial.print(c1.txSuppressed);
  Serial.print(F(" txBusy="));
  Serial.print(c1.txBusy);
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
  Serial.print(F(" new="));
  Serial.print(c2.newPkt);
  Serial.print(F(" dup="));
  Serial.print(c2.dup);
  Serial.print(F(" tx="));
  Serial.print(c2.txRepeat);
  Serial.print(F(" txSupp="));
  Serial.print(c2.txSuppressed);
  Serial.print(F(" txBusy="));
  Serial.print(c2.txBusy);
  Serial.print(F(" hashMiss="));
  Serial.print(c2.hashMiss);
  Serial.print(F(" crcFail="));
  Serial.print(c2.crcFail);
  Serial.print(F(" hop0="));
  Serial.print(c2.hop0);
  Serial.print(F(" short="));
  Serial.println(c2.tooShort);
  Serial.print(F("seen-table: "));
  Serial.print(seenStored);
  Serial.println(F("/256 entries held"));
}

static void printHelp()
{
  Serial.println(F("commands: 1 = R1/LongFast only, 2 = R2/LongTurbo only, "
                   "b = both, s = stats, c = clear seen-table, "
                   "a = ANSI colour on/off, r = repeater on/off, "
                   "h = help"));
}

// FEM switch: RX only in this stage. TX lines stay LOW throughout.
static void femRx1() { digitalWrite(SW1_TX, LOW); digitalWrite(SW1_RX, HIGH); }
static void femTx1() { digitalWrite(SW1_RX, LOW); digitalWrite(SW1_TX, HIGH); }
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

// ---- Repeater (Stage C, Radio 1 / LongFast only) ---------------------------
// One pending repeat slot. A queued repeat fires after its backoff
// unless the packet is heard again on Radio 1 first (suppression).
struct PendingTx {
  bool active = false;
  uint8_t buf[256];
  size_t len = 0;
  uint32_t from = 0;
  uint32_t id = 0;
  uint32_t dueMs = 0;
  uint8_t hopAfter = 0;  // hop_limit after decrement, for the TX log
};
static PendingTx pendingTx;
static bool repeatOn = true;

static void queueRepeat(const uint8_t *buf, size_t len, uint32_t from,
                        uint32_t id, uint8_t flags, uint8_t hopLimit)
{
  if (!repeatOn)
    return;
  if (pendingTx.active) {
    c1.txBusy++;  // single slot occupied — this repeat is skipped
    return;
  }
  memcpy(pendingTx.buf, buf, len);
  // Decrement hop_limit (low 3 bits of the flags byte); every other
  // bit and byte passes through untouched — same side, same hash.
  pendingTx.buf[12] = (uint8_t)((flags & ~0x07) | ((hopLimit - 1) & 0x07));
  pendingTx.len = len;
  pendingTx.from = from;
  pendingTx.id = id;
  pendingTx.hopAfter = (uint8_t)(hopLimit - 1);
  pendingTx.dueMs = millis() + (uint32_t)random(250, 1000);
  pendingTx.active = true;
}

static void suppressRepeatIfPending(uint32_t from, uint32_t id)
{
  if (pendingTx.active && pendingTx.from == from && pendingTx.id == id) {
    pendingTx.active = false;
    c1.txSuppressed++;
    Serial.print(F("R1 repeat suppressed for id=0x"));
    printHex32(id);
    Serial.println(F(" (heard again first — another repeater won)"));
  }
}

// Fire the pending repeat when its backoff expires. Blocking transmit
// (a LongFast packet is ~1–2 s of airtime): Radio 2 packets arriving
// meanwhile wait safely in that radio's FIFO and are serviced right
// after. Stage D may go async if that ever matters.
static void doPendingTx()
{
  if (!pendingTx.active)
    return;
  if ((int32_t)(millis() - pendingTx.dueMs) < 0)
    return;
  pendingTx.active = false;
  femTx1();
  int state = radio1.transmit(pendingTx.buf, pendingTx.len);
  femRx1();
  // The blocking transmit path can replace the module's IRQ action;
  // re-register ours before resuming receive. Also clear the radio's
  // IRQ state and drop any flag our handler latched during the
  // transmit window — the 0.3.0 flash test showed a phantom empty
  // reception (handler fired, 0 bytes waiting) after every TX.
  radio1.clearIrqFlags(RADIOLIB_LR11X0_IRQ_ALL);
  radio1.setIrqAction(onRx1);
  flag1 = false;
  radio1.startReceive();
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(F("R1 TX FAILED, code "));
    Serial.println(state);
    return;
  }
  c1.txRepeat++;
  ledEvent(1, true);  // red blink: Radio 1 transmitted
  colStart(kColR1Tx);
  Serial.print(F("R1 TX   "));
  Serial.print(F("from=0x"));
  printHex32(pendingTx.from);
  Serial.print(F(" id=0x"));
  printHex32(pendingTx.id);
  Serial.print(F(" hop="));
  Serial.print(pendingTx.hopAfter);
  Serial.print(F(" len="));
  Serial.print(pendingTx.len);
  colEnd();
  Serial.println();
}

// Handle one flagged reception. May queue a Radio 1 repeat (Stage C);
// the transmission itself happens in doPendingTx().
static void handleRx(LR1121 &radio, const SideConfig &cfg, Counters &cnt,
                     const char *side, int sideNum)
{
  uint8_t buf[256];
  size_t len = radio.getPacketLength();
  if (len == 0) {
    // Spurious trigger with an empty buffer — seen right after our
    // own transmissions (Stage C 0.3.0 flash test, 2026-12-02). A
    // zero-byte frame is never a real packet: re-arm and return
    // without touching the counters or the log.
    radio.startReceive();
    return;
  }
  if (len > sizeof(buf))
    len = sizeof(buf);
  int state = radio.readData(buf, len);
  if (state == RADIOLIB_ERR_CRC_MISMATCH) {
    cnt.crcFail++;
    colStart(kColWarn);
    Serial.print(side);
    Serial.print(F(" CRC mismatch (packet heard, CRC failed)"));
    colEnd();
    Serial.println();
  } else if (state != RADIOLIB_ERR_NONE) {
    Serial.print(side);
    Serial.print(F(" readData FAILED, code "));
    Serial.println(state);
  } else {
    cnt.rx++;
    ledEvent(sideNum, false);  // green blink(s): a packet was received
    if (len < 17) {
      cnt.tooShort++;
      colStart(sideNum == 1 ? kColR1Rx : kColR2Rx);
      Serial.print(side);
      Serial.print(F(" too short: "));
      Serial.print(len);
      Serial.print(F(" bytes"));
      colEnd();
      Serial.println();
    } else {
      uint32_t to = le32(&buf[0]);
      uint32_t from = le32(&buf[4]);
      uint32_t id = le32(&buf[8]);
      uint8_t flags = buf[12];
      uint8_t hash = buf[13];
      uint8_t hopLimit = flags & 0x07;
      uint8_t hopStart = (flags >> 5) & 0x07;
      bool ok = (hash == cfg.hash);
      bool dup = false;
      if (ok) {
        cnt.valid++;
        // Seen-table check comes before the hop gate (SPEC.md §4):
        // even a hop-0 packet counts as seen.
        dup = seenCheckAndInsert(from, id);
        if (dup)
          cnt.dup++;
        else
          cnt.newPkt++;
        if (hopLimit == 0)
          cnt.hop0++;
      } else {
        cnt.hashMiss++;
      }
      // Stage C: on Radio 1, a first sighting with hops left earns a
      // repeat; a repeat sighting cancels the pending one (SPEC §4).
      if (ok && sideNum == 1) {
        if (!dup && hopLimit > 0)
          queueRepeat(buf, len, from, id, flags, hopLimit);
        else if (dup)
          suppressRepeatIfPending(from, id);
      }
      colStart(ok ? (sideNum == 1 ? kColR1Rx : kColR2Rx) : kColWarn);
      Serial.print(side);
      Serial.print(ok ? (dup ? F(" DUP    ") : F(" NEW    "))
                      : F(" hash?  "));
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
      Serial.print(radio.getSNR());
      colEnd();
      Serial.println();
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
  Serial.println(F("=== MultipassRelayStation — Stage C: LongFast repeater + dual RX — rev " FW_REV " ==="));
  randomSeed((uint32_t)(ESP.getEfuseMac() & 0xFFFFFFFFULL));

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

  led.begin();
  led.setBrightness(48);  // clearly visible, not desk-blinding
  led.clear();
  led.show();
  ledQueueEvent(led.Color(255, 255, 255), 1);  // boot: LED alive
  Serial.println(F("LED: 1 blink = Radio 1, 2 blinks = Radio 2; "
                   "green = RX, red = TX."));

  // Default: BOTH radios (Stage B). '1' / '2' narrow to one side.
  if (listen1)
    startRx(radio1, femRx1, "R1");
  if (listen2)
    startRx(radio2, femRx2, "R2");

  Serial.println(F("Listening on BOTH radios. Send 1 for R1 only, "
                   "2 for R2 only, s for stats, c to clear the "
                   "seen-table, h for help."));
  Serial.println(F("Repeater ON (r toggles): Radio 1 repeats NEW "
                   "LongFast packets with hop > 0 after a 250-1000 ms "
                   "backoff. ANSI colour OFF (a enables it)."));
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
      pendingTx.active = false;  // R1 out of service: drop any repeat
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
    case 'c':
      seenClear();
      Serial.println(F("seen-table cleared — next sighting of any "
                       "packet counts as NEW"));
      break;
    case 'a':
      colorOn = !colorOn;
      Serial.print(F("ANSI colour "));
      Serial.println(colorOn ? F("ON") : F("OFF"));
      break;
    case 'r':
      repeatOn = !repeatOn;
      if (!repeatOn)
        pendingTx.active = false;
      Serial.print(F("Repeater "));
      Serial.println(repeatOn ? F("ON") : F("OFF (Stage B behaviour)"));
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
    handleRx(radio1, kSideLF, c1, "R1", 1);
  }
  if (listen2 && flag2) {
    flag2 = false;
    handleRx(radio2, kSideLT, c2, "R2", 2);
  }

  ledService();
  doPendingTx();

  if (millis() - lastStatsMs > 60000) {
    lastStatsMs = millis();
    printStats();
  }
  delay(5);
}
