/*
  MultipassRelayStation — Stage E: bridge + dashboard + MQTT (§11)
  -------------------------------------------------------------------
  Everything from Stage D (the full SPEC §4 bridge: first sighting
  is bridged cross-side then repeated same-side, hop −1 each;
  suppression cancels repeats only; serialised TX queue with
  preamble listen check and airtime guards). Stage E adds the
  SPEC §7 operator surface: a WiFi web dashboard — a self-contained
  status page at / and a JSON endpoint at /json showing uptime,
  per-side counters, last packet per side with RSSI/SNR, noise
  floor per radio (idle-channel RSSI sampling), a channel-
  utilisation estimate per side, and free heap. The dashboard is
  READ-ONLY — nothing can be changed over HTTP in this stage.
  WiFi credentials are runtime-set only (serial 'w', stored in
  NVS), never compiled in. The 'r' key toggles all forwarding off.
  ANSI colour is OFF by default (Chad's miniterm console shows the
  codes raw); 'a' enables it for terminals like PuTTY.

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
    r  toggle ALL forwarding (bridge + repeat) on/off (on by default)
    w  set the WiFi credentials for the dashboard (stored in NVS)
    h  print this help

  Rev 0.12.8: serial 'w' credentials are tried first and saved
  (NVS + meshtoy escrow) only after a successful connect, like
  Improv since 0.12.7; on failure the previous credentials are
  restored and reconnected, nothing bad persisted.

  Flash like the other bench sketches: hold BOOT, power up, upload,
  power-cycle without BOOT. Antennas on before power, always.
*/

#include <Arduino.h>
#include <Adafruit_NeoPixel.h>
#include <RadioLib.h>
#include <SPI.h>
#include <WiFi.h>
#include <WebServer.h>
#include <PubSubClient.h>
#include <Update.h>
#include <SPIFFS.h>
#include "esp_ota_ops.h"
#include <Preferences.h>
#include <ESPmDNS.h>
#include "mbedtls/aes.h"
#include <time.h>
#include "esp_random.h"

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
#define FW_REV "0.12.8"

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
  const char *label;    // "R1" / "R2"
  const char *preset;   // channel name, e.g. "LongFast"
  float freqMHz;
  float bwKhz;
  uint8_t sf;
  uint8_t cr;           // coding rate denominator: 5 => 4/5, 8 => 4/8
  uint8_t hash;         // computed at boot from the preset name
  uint8_t presetId = 0;
  int8_t txPower = 22;  // dBm; HP PA is forced at init (only routed PA)
  bool rxBoost = false; // RX boosted gain mode
};

static SideConfig kSideLF = {"R1", kNameLF, 906.875f, 250.0f, 11, 5, 0, 0, 22, false};
static SideConfig kSideLT = {"R2", kNameLT, 908.750f, 500.0f, 11, 8, 0, 1, 22, false};

// ---- Meshtastic modem presets (SPEC §7 settings) ---------------------------
// Names, bandwidths, SF and CR are Meshtastic 2.8.3's own table
// (MeshRadio.h modemPresetToParams, DisplayFormatters.cpp names —
// note LONG_MODERATE's channel name really is "LongMod").
// VERY_LONG_SLOW is excluded: in 2.8.3 it has neither a channel name
// nor parameters of its own. Frequency slots follow RadioInterface:
// numSlots = round(26 MHz / slotWidth), slot = djb2(name) % numSlots,
// freq = 902 + BW/2000 + slot * slotWidth (US region, spacing and
// padding 0). Verified: LongFast -> 906.875, LongTurbo -> 908.750.
struct PresetDef {
  const char *name;
  float bwKhz;
  uint8_t sf;
  uint8_t cr;
};
static const PresetDef kPresets[] = {
    {"LongFast", 250.0f, 11, 5},   {"LongTurbo", 500.0f, 11, 8},
    {"LongMod", 125.0f, 11, 8},    {"LongSlow", 125.0f, 12, 8},
    {"MediumFast", 250.0f, 9, 5},  {"MediumSlow", 250.0f, 10, 5},
    {"MediumTurbo", 500.0f, 9, 5}, {"ShortFast", 250.0f, 7, 5},
    {"ShortSlow", 250.0f, 8, 5},   {"ShortTurbo", 500.0f, 7, 5},
    {"LiteFast", 125.0f, 9, 5},    {"LiteSlow", 125.0f, 10, 5},
    {"NarrowFast", 62.5f, 7, 6},   {"NarrowSlow", 62.5f, 8, 6},
    {"TinyFast", 15.6f, 7, 5},     {"TinySlow", 15.6f, 8, 6},
};
#define NUM_PRESETS 16
#define PRESET_LF 0
#define PRESET_LT 1

static uint32_t djb2Hash(const char *s)
{
  uint32_t h = 5381;
  while (*s)
    h = ((h << 5) + h) + (uint8_t)*s++;
  return h;
}

static float presetFreqMHz(uint8_t idx)
{
  const PresetDef &P = kPresets[idx];
  float slotWidth = P.bwKhz / 1000.0f;  // MHz; US spacing/padding are 0
  uint32_t slots = (uint32_t)lroundf(26.0f / slotWidth);
  uint32_t slot0 = djb2Hash(P.name) % slots;
  return 902.0f + P.bwKhz / 2000.0f + slot0 * slotWidth;
}

static void applyPreset(SideConfig &cfg, uint8_t presetId)
{
  const PresetDef &P = kPresets[presetId];
  cfg.presetId = presetId;
  cfg.preset = P.name;
  cfg.freqMHz = presetFreqMHz(presetId);
  cfg.bwKhz = P.bwKhz;
  cfg.sf = P.sf;
  cfg.cr = P.cr;
  cfg.hash = channelHash(P.name);
}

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
  uint32_t txRepeat = 0;      // transmissions made on this side
  uint32_t txBridge = 0;      // of those, cross-side bridges (subset)
  uint32_t txSuppressed = 0;  // queued repeats cancelled: heard again
  uint32_t txBusy = 0;        // forwards skipped: TX queue was full
  uint32_t txGuard = 0;       // transmissions dropped by an airtime cap
  uint32_t txDefer = 0;       // TX starts deferred: target side busy RX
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

static int txQueueDepth();  // defined with the TX queue, below

static void printStats()
{
  Serial.println(F("counters"));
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
  Serial.print(F(" br="));
  Serial.print(c1.txBridge);
  Serial.print(F(" txSupp="));
  Serial.print(c1.txSuppressed);
  Serial.print(F(" txBusy="));
  Serial.print(c1.txBusy);
  Serial.print(F(" guard="));
  Serial.print(c1.txGuard);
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
  Serial.print(F(" br="));
  Serial.print(c2.txBridge);
  Serial.print(F(" txSupp="));
  Serial.print(c2.txSuppressed);
  Serial.print(F(" txBusy="));
  Serial.print(c2.txBusy);
  Serial.print(F(" guard="));
  Serial.print(c2.txGuard);
  Serial.print(F(" hashMiss="));
  Serial.print(c2.hashMiss);
  Serial.print(F(" crcFail="));
  Serial.print(c2.crcFail);
  Serial.print(F(" hop0="));
  Serial.print(c2.hop0);
  Serial.print(F(" short="));
  Serial.println(c2.tooShort);
  Serial.print(F("seen: "));
  Serial.print(seenStored);
  Serial.println(F("/256"));
  Serial.print(F("txq: "));
  Serial.print(txQueueDepth());
  Serial.println(F("/6"));
  Serial.print(F("R1 "));
  Serial.print(kSideLF.preset);
  Serial.print(F(" @ "));
  Serial.print(kSideLF.txPower);
  Serial.print(F(" dBm, R2 "));
  Serial.print(kSideLT.preset);
  Serial.print(F(" @ "));
  Serial.print(kSideLT.txPower);
  Serial.println(F(" dBm"));
}

static void printHelp()
{
  Serial.println(F("commands: 1/2/b listen, s stats, c clear seen, "
                   "a ANSI, r forwarding, w WiFi, m MQTT, "
                   "p reset code 1234, h help"));
}

// FEM switches. Radio 1 drives both its TX and RX lines; Radio 2's
// RX line is GPIO 9 (a flash pin) and is never driven — TX line only.
static void femRx1() { digitalWrite(SW1_TX, LOW); digitalWrite(SW1_RX, HIGH); }
static void femTx1() { digitalWrite(SW1_RX, LOW); digitalWrite(SW1_TX, HIGH); }
static void femRx2() { digitalWrite(SW2_TX, LOW); /* GPIO 9 untouched */ }
static void femTx2() { digitalWrite(SW2_TX, HIGH); /* GPIO 9 untouched */ }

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
  config.power = cfg.txPower;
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
  state = radio.setOutputPower(cfg.txPower, true);  // force HP PA
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(F("setOutputPower FAILED, code "));
    Serial.println(state);
    return false;
  }
  state = radio.setRxBoostedGainMode(cfg.rxBoost);
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(F("setRxBoostedGainMode FAILED, code "));
    Serial.println(state);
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

// ---- Forwarding (Stage D, SPEC §4) -----------------------------------------
// One serialised TX queue for both radios (never transmit on both at
// once). Each first sighting queues two jobs: the cross-side bridge
// (due first) and the same-side repeat. Only repeats can be
// suppressed; bridges always fire unless an airtime cap drops them.
#define KIND_REPEAT 0
#define KIND_BRIDGE 1
#define KIND_ORIGIN 2
// The station's own node number (its old Meshtastic identity).
#define STATION_NODE_NUM 0xdc47b6d9UL
struct TxJob {
  bool active = false;
  uint8_t target = 0;  // radio to transmit on: 1 or 2
  uint8_t kind = 0;    // KIND_REPEAT or KIND_BRIDGE
  uint8_t buf[256];
  size_t len = 0;
  uint32_t from = 0;
  uint32_t id = 0;
  uint32_t dueMs = 0;
  uint8_t hopAfter = 0;  // hop_limit after decrement, for the TX log
  uint8_t deferCount = 0;
};
static TxJob txQueue[6];
static bool forwardOn = true;

static int txQueueDepth()
{
  int n = 0;
  for (int i = 0; i < 6; i++)
    if (txQueue[i].active)
      n++;
  return n;
}

// Airtime guards (SPEC §4.7): per-side rolling TX-duty cap of
// DUTY_CAP_MS per rolling minute (~10%), plus a per-direction bridge
// rate limit. Bookkeeping rings hold the last 24 transmissions.
#define DUTY_CAP_MS 6000
#define BRIDGE_RATE_MAX 20
struct TxStamp {
  uint32_t atMs;
  uint16_t airMs;
};
static TxStamp txAirLog[2][24];    // per side: [0] = R1, [1] = R2
static uint8_t txAirHead[2] = {0, 0};
static uint32_t bridgeLog[2][24];  // per direction: [0] = LF->LT, [1] = LT->LF
static uint8_t bridgeHead[2] = {0, 0};

static uint32_t airtimeUsedMs(int sideIdx, uint32_t now)
{
  uint32_t sum = 0;
  for (int i = 0; i < 24; i++)
    if (txAirLog[sideIdx][i].atMs != 0 &&
        now - txAirLog[sideIdx][i].atMs < 60000)
      sum += txAirLog[sideIdx][i].airMs;
  return sum;
}

static int bridgeCountLastMinute(int dirIdx, uint32_t now)
{
  int n = 0;
  for (int i = 0; i < 24; i++)
    if (bridgeLog[dirIdx][i] != 0 && now - bridgeLog[dirIdx][i] < 60000)
      n++;
  return n;
}

// Queue one transmission. rewriteHash == 0 leaves the channel byte
// untouched (same-side repeat); otherwise the byte is set to the
// target side's hash (cross-side bridge). Hop is decremented here;
// every other bit and byte passes through untouched.
static void enqueueTx(int target, uint8_t kind, const uint8_t *buf,
                      size_t len, uint32_t from, uint32_t id,
                      uint8_t flags, uint8_t hopLimit,
                      uint8_t rewriteHash, uint32_t delayMs)
{
  if (!forwardOn)
    return;
  Counters &tcnt = (target == 1) ? c1 : c2;
  for (int i = 0; i < 6; i++) {
    if (txQueue[i].active)
      continue;
    TxJob &job = txQueue[i];
    memcpy(job.buf, buf, len);
    job.buf[12] = (uint8_t)((flags & ~0x07) | ((hopLimit - 1) & 0x07));
    if (rewriteHash != 0)
      job.buf[13] = rewriteHash;
    job.len = len;
    job.from = from;
    job.id = id;
    job.target = (uint8_t)target;
    job.kind = kind;
    job.hopAfter = (uint8_t)(hopLimit - 1);
    job.dueMs = millis() + delayMs;
    job.deferCount = 0;
    job.active = true;
    return;
  }
  tcnt.txBusy++;  // queue full — this forward is skipped
}

// Queue a packet built by the station itself (web messaging):
// the buffer is transmitted exactly as built - no hop decrement,
// no hash rewrite (both were baked in at build time).
static bool enqueueRaw(int target, const uint8_t *buf, size_t len,
                       uint32_t from, uint32_t id, uint32_t delayMs)
{
  Counters &tcnt = (target == 1) ? c1 : c2;
  for (int i = 0; i < 6; i++) {
    if (txQueue[i].active)
      continue;
    TxJob &job = txQueue[i];
    memcpy(job.buf, buf, len);
    job.len = len;
    job.from = from;
    job.id = id;
    job.target = (uint8_t)target;
    job.kind = KIND_ORIGIN;
    job.hopAfter = (uint8_t)(buf[12] & 0x07);
    job.dueMs = millis() + delayMs;
    job.deferCount = 0;
    job.active = true;
    return true;
  }
  tcnt.txBusy++;  // queue full
  return false;
}

// Suppression (SPEC §4.5): a packet re-heard on a side cancels that
// side's still-queued REPEAT of it. Bridges are never cancelled.
static void cancelRepeatFor(int sideNum, uint32_t from, uint32_t id)
{
  for (int i = 0; i < 6; i++) {
    TxJob &job = txQueue[i];
    if (job.active && job.kind == KIND_REPEAT && job.target == sideNum &&
        job.from == from && job.id == id) {
      job.active = false;
      Counters &cnt = (sideNum == 1) ? c1 : c2;
      cnt.txSuppressed++;
      Serial.print(sideNum == 1 ? F("R1") : F("R2"));
      Serial.print(F(" repeat suppressed id=0x"));
      printHex32(id);
      Serial.println(F(" (another repeater won)"));
      return;
    }
  }
}

static void clearQueueFor(int target)
{
  for (int i = 0; i < 6; i++)
    if (txQueue[i].target == target)
      txQueue[i].active = false;
}

static void clearQueue()
{
  for (int i = 0; i < 6; i++)
    txQueue[i].active = false;
}

// Fire one queued transmission on its target radio: airtime guards
// first, then a blocking transmit (a LongFast packet is ~1 s of
// airtime; the other radio's packets arriving meanwhile wait safely
// in its FIFO), then straight back to receive with the IRQ state
// cleaned — the phantom-empty-reception fix from 0.3.1, generalised.
static void fireTx(TxJob &job)
{
  LR1121 &radio = (job.target == 1) ? radio1 : radio2;
  Counters &cnt = (job.target == 1) ? c1 : c2;
  const char *side = (job.target == 1) ? "R1" : "R2";
  int dirIdx = (job.target == 2) ? 0 : 1;  // LF->LT : LT->LF
  uint32_t now = millis();
  uint32_t airMs = (uint32_t)(radio.getTimeOnAir(job.len) / 1000);

  // Duty cap: this side's rolling-minute TX airtime budget.
  if (airtimeUsedMs(job.target - 1, now) + airMs > DUTY_CAP_MS) {
    job.active = false;
    cnt.txGuard++;
    Serial.print(side);
    Serial.println(F(" TX dropped (duty)"));
    return;
  }
  // Bridge rate limit, per direction.
  if (job.kind == KIND_BRIDGE &&
      bridgeCountLastMinute(dirIdx, now) >= BRIDGE_RATE_MAX) {
    job.active = false;
    cnt.txGuard++;
    Serial.print(side);
    Serial.println(F(" bridge dropped (rate)"));
    return;
  }

  job.active = false;
  if (job.target == 1)
    femTx1();
  else
    femTx2();
  int state = radio.transmit(job.buf, job.len);
  if (job.target == 1)
    femRx1();
  else
    femRx2();
  radio.clearIrqFlags(RADIOLIB_LR11X0_IRQ_ALL);
  radio.setIrqAction(job.target == 1 ? onRx1 : onRx2);
  if (job.target == 1)
    flag1 = false;
  else
    flag2 = false;
  radio.startReceive();
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(side);
    Serial.print(F(" TX FAILED, code "));
    Serial.println(state);
    return;
  }
  cnt.txRepeat++;
  if (job.kind == KIND_BRIDGE) {
    cnt.txBridge++;
    bridgeLog[dirIdx][bridgeHead[dirIdx]] = now;
    bridgeHead[dirIdx] = (bridgeHead[dirIdx] + 1) % 24;
  }
  TxStamp &stamp = txAirLog[job.target - 1][txAirHead[job.target - 1]];
  stamp.atMs = now;
  stamp.airMs = (uint16_t)airMs;
  txAirHead[job.target - 1] = (txAirHead[job.target - 1] + 1) % 24;
  ledEvent(job.target, true);  // red blink(s): this radio transmitted
  colStart(job.target == 1 ? kColR1Tx : kColR2Tx);
  Serial.print(side);
  Serial.print(job.kind == KIND_BRIDGE ? F(" TX bridge ")
                   : job.kind == KIND_ORIGIN ? F(" TX origin ")
                                             : F(" TX repeat "));
  Serial.print(F("from=0x"));
  printHex32(job.from);
  Serial.print(F(" id=0x"));
  printHex32(job.id);
  Serial.print(F(" hop="));
  Serial.print(job.hopAfter);
  Serial.print(F(" len="));
  Serial.print(job.len);
  colEnd();
  Serial.println();
}

// Service the TX queue: fire the earliest-due job, one per call.
// Before firing, listen on the target side (SPEC §4.6): if a
// preamble is being received there, defer briefly and retry; after
// ~4 s of continuous deferral, transmit anyway.
static void serviceTxQueue()
{
  TxJob *best = nullptr;
  for (int i = 0; i < 6; i++) {
    if (!txQueue[i].active)
      continue;
    if ((int32_t)(millis() - txQueue[i].dueMs) < 0)
      continue;
    if (best == nullptr || (int32_t)(txQueue[i].dueMs - best->dueMs) < 0)
      best = &txQueue[i];
  }
  if (best == nullptr)
    return;
  LR1121 &radio = (best->target == 1) ? radio1 : radio2;
  Counters &cnt = (best->target == 1) ? c1 : c2;
  if (best->deferCount < 26 &&
      (radio.getIrqFlags() & RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED)) {
    best->deferCount++;
    best->dueMs = millis() + 150;
    cnt.txDefer++;
    return;
  }
  fireTx(*best);
}


// ---------------- Traffic log + payload decode (Stage E web UI) -----------
// The dashboard terminal shows decoded channel traffic. Both public
// channels use Meshtastic's published default key, so payloads decrypt
// with AES-CTR exactly as a stock node does it (nonce = packet id
// (u64 LE) || from (u32 LE) || zero; only the counter's low 32 bits
// advance, which matches mbedTLS CTR at our packet sizes). Only first
// sightings (NEW) are logged. PKI-encrypted DMs and AEAD channels do
// not decode and are skipped silently.

// (kDefaultPsk is defined with the channel constants near the top.)

#define LOG_LINES 36
#define LOG_WIDTH 168
static char logRing[LOG_LINES][LOG_WIDTH];
static uint8_t logHead = 0;
static uint32_t logSeq = 0;

struct NodeName { uint32_t num; char name[40]; };
static NodeName nodeNames[16];
static uint8_t nodeNameNext = 0;

static String clockStamp()
{
  time_t now = time(nullptr);
  if (now > 1760000000) {  // NTP-synced (past ~Oct 2025)
    struct tm tmv;
    localtime_r(&now, &tmv);
    char b[12];
    snprintf(b, sizeof(b), "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    return String(b);
  }
  uint32_t s = millis() / 1000;
  char b[16];
  snprintf(b, sizeof(b), "+%u:%02u:%02u", (unsigned)(s / 3600),
           (unsigned)((s / 60) % 60), (unsigned)(s % 60));
  return String(b);
}

static void logPush(const String &line)
{
  strncpy(logRing[logHead], line.c_str(), LOG_WIDTH - 1);
  logRing[logHead][LOG_WIDTH - 1] = 0;
  logHead = (logHead + 1) % LOG_LINES;
  logSeq++;
}

static const char *nameOf(uint32_t num)
{
  for (auto &n : nodeNames)
    if (n.num == num && n.name[0]) return n.name;
  return nullptr;
}

static void rememberName(uint32_t num, const char *name)
{
  if (!name || !*name) return;
  for (auto &n : nodeNames)
    if (n.num == num) {
      strncpy(n.name, name, sizeof(n.name) - 1);
      n.name[sizeof(n.name) - 1] = 0;
      return;
    }
  NodeName &n = nodeNames[nodeNameNext];
  nodeNameNext = (nodeNameNext + 1) % 16;
  n.num = num;
  strncpy(n.name, name, sizeof(n.name) - 1);
  n.name[sizeof(n.name) - 1] = 0;
}

// Scrub control characters so a payload can't break the log framing;
// printable and UTF-8 bytes pass through untouched.
static void scrub(char *dst, size_t dstCap, const uint8_t *src, size_t n)
{
  size_t w = 0;
  for (size_t i = 0; i < n && w < dstCap - 1; i++) {
    uint8_t c = src[i];
    dst[w++] = (c < 0x20 || c == 0x7f) ? '.' : (char)c;
  }
  dst[w] = 0;
}

static bool pbVarint(const uint8_t *&p, const uint8_t *end, uint64_t &v)
{
  v = 0;
  int shift = 0;
  while (p < end && shift < 64) {
    uint8_t b = *p++;
    v |= (uint64_t)(b & 0x7f) << shift;
    if (!(b & 0x80)) return true;
    shift += 7;
  }
  return false;
}

static bool pbSkip(const uint8_t *&p, const uint8_t *end, uint32_t wire)
{
  uint64_t v;
  switch (wire) {
    case 0: return pbVarint(p, end, v);
    case 1: if (end - p < 8) return false; p += 8; return true;
    case 5: if (end - p < 4) return false; p += 4; return true;
    case 2:
      if (!pbVarint(p, end, v) || (uint64_t)(end - p) < v) return false;
      p += (size_t)v;
      return true;
  }
  return false;
}

// Decrypt + decode one first-sighting packet payload and log a
// terminal line for the app types worth showing. Silent on failure.
static void mqttPublishMessage(const char *side, const char *who,
                                 const char *text);
static void mqttPublishPosition(const char *side, const char *who,
                                int32_t latE7, int32_t lonE7);

static uint32_t rebootDueMs = 0;  // set by settings save / OTA; loop() reboots

static void handleNoise();  // defined with the noise service below
static bool otherSlotValid();
static void handleUpdateDone();
static void handleUpdateUpload();
static void handleRevert();
static void handleSwitch();
static void handleEscrow();
static void handleFlashPage();
static void handleFlashUploadDone();
static void handleFlashUploadData();
static void handleToys();
static void handleToysRefresh();
static void handleToyDownload();
static bool scanFileFor(File &f, const String &prefix, String &revOut);


// Decode a meshtastic.Telemetry payload into a one-line summary for
// the terminal: device metrics (battery, voltage, channel/air
// utilisation, uptime) or environment metrics (temperature,
// humidity, pressure) — whichever the sender included. Falls back
// to the plain " sent telemetry" when nothing familiar is inside.
static String telemetrySummary(const uint8_t *payload, size_t payloadLen)
{
  bool haveBatt = false, haveVolt = false, haveChU = false,
       haveAirU = false, haveUp = false;
  uint32_t batt = 0, upSec = 0;
  float volt = 0, chU = 0, airU = 0;
  bool haveTemp = false, haveHum = false, havePres = false;
  float temp = 0, hum = 0, pres = 0;
  const uint8_t *q = payload, *qend = payload + payloadLen;
  while (q < qend) {
    uint64_t tag;
    if (!pbVarint(q, qend, tag)) break;
    uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7);
    if ((field == 2 || field == 3) && wire == 2) {
      uint64_t v;
      if (!pbVarint(q, qend, v) || (uint64_t)(qend - q) < v) break;
      const uint8_t *sq = q, *sqend = q + (size_t)v;
      q += (size_t)v;
      while (sq < sqend) {
        uint64_t stag;
        if (!pbVarint(sq, sqend, stag)) break;
        uint32_t sf = (uint32_t)(stag >> 3), sw = (uint32_t)(stag & 7);
        if (sw == 5 && sqend - sq >= 4) {
          float f;
          memcpy(&f, sq, 4);
          sq += 4;
          if (field == 2) {
            if (sf == 2) { volt = f; haveVolt = true; }
            else if (sf == 3) { chU = f; haveChU = true; }
            else if (sf == 4) { airU = f; haveAirU = true; }
          } else {
            if (sf == 1) { temp = f; haveTemp = true; }
            else if (sf == 2) { hum = f; haveHum = true; }
            else if (sf == 3) { pres = f; havePres = true; }
          }
        } else if (sw == 0) {
          uint64_t sv;
          if (!pbVarint(sq, sqend, sv)) break;
          if (field == 2 && sf == 1) { batt = (uint32_t)sv; haveBatt = true; }
          else if (field == 2 && sf == 5) { upSec = (uint32_t)sv; haveUp = true; }
        } else if (!pbSkip(sq, sqend, sw)) break;
      }
    } else if (!pbSkip(q, qend, wire)) break;
  }
  String out;
  char buf[44];
  auto add = [&](const char *piece) {
    if (out.length()) out += " · ";
    out += piece;
  };
  if (haveBatt) {
    if (batt >= 101) add("ext power");
    else { snprintf(buf, sizeof(buf), "batt %u%%", (unsigned)batt); add(buf); }
  }
  if (haveVolt) { snprintf(buf, sizeof(buf), "%.2f V", volt); add(buf); }
  if (haveTemp) { snprintf(buf, sizeof(buf), "%.1f °C", temp); add(buf); }
  if (haveHum) { snprintf(buf, sizeof(buf), "%.0f%% RH", hum); add(buf); }
  if (havePres) { snprintf(buf, sizeof(buf), "%.1f hPa", pres); add(buf); }
  if (haveChU) { snprintf(buf, sizeof(buf), "ch-util %.1f%%", chU); add(buf); }
  if (haveAirU) { snprintf(buf, sizeof(buf), "air-util %.1f%%", airU); add(buf); }
  if (haveUp) {
    uint32_t d = upSec / 86400, hh = (upSec % 86400) / 3600, mm = (upSec % 3600) / 60;
    if (d) snprintf(buf, sizeof(buf), "up %ud %02u:%02u", (unsigned)d, (unsigned)hh, (unsigned)mm);
    else snprintf(buf, sizeof(buf), "up %u:%02u", (unsigned)hh, (unsigned)mm);
    add(buf);
  }
  if (!out.length())
    return String(" sent telemetry");
  return String(" telemetry: ") + out;
}

static void decodeAndLog(const char *sideTag, uint32_t from, uint32_t to,
                         uint32_t id, const uint8_t *enc, size_t encLen)
{
  if (encLen < 4 || encLen > 240) return;
  uint8_t plain[244];
  uint8_t nonce[16] = {0};
  memcpy(nonce, &id, 4);        // packet id as u64 LE (top half zero)
  memcpy(nonce + 8, &from, 4);  // from node; counter bytes stay zero
  uint8_t streamBlock[16] = {0};
  size_t ncOff = 0;
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  mbedtls_aes_setkey_enc(&aes, kDefaultPsk, 128);
  mbedtls_aes_crypt_ctr(&aes, encLen, &ncOff, nonce, streamBlock, enc, plain);
  mbedtls_aes_free(&aes);

  // meshtastic.Data: field 1 = portnum (varint), field 2 = payload.
  uint32_t portnum = 0;
  const uint8_t *payload = nullptr;
  size_t payloadLen = 0;
  const uint8_t *p = plain, *end = plain + encLen;
  bool sawPort = false;
  while (p < end) {
    uint64_t tag;
    if (!pbVarint(p, end, tag)) return;
    uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7);
    if (field == 1 && wire == 0) {
      uint64_t v;
      if (!pbVarint(p, end, v)) return;
      portnum = (uint32_t)v;
      sawPort = true;
    } else if (field == 2 && wire == 2) {
      uint64_t v;
      if (!pbVarint(p, end, v) || (uint64_t)(end - p) < v) return;
      payload = p;
      payloadLen = (size_t)v;
      p += (size_t)v;
    } else if (!pbSkip(p, end, wire)) return;
  }
  if (!sawPort || portnum == 0 || portnum > 511 || !payload) return;

  char who[64];
  const char *nm = nameOf(from);
  if (nm) snprintf(who, sizeof(who), "%s (!%08x)", nm, (unsigned)from);
  else snprintf(who, sizeof(who), "!%08x", (unsigned)from);
  String head = clockStamp() + " " + sideTag + " " + who;

  if (portnum == 1) {  // TEXT_MESSAGE_APP
    char text[120];
    scrub(text, sizeof(text), payload, payloadLen);
    String line = head;
    if (to != 0xFFFFFFFFu) {
      char d[20];
      snprintf(d, sizeof(d), " -> !%08x", (unsigned)to);
      line += d;
    }
    line += ": ";
    line += text;
    logPush(line);
    mqttPublishMessage(sideTag, who, text);
  } else if (portnum == 4) {  // NODEINFO_APP: User {1 id, 2 long, 3 short}
    char lname[48] = "", sname[24] = "";
    const uint8_t *q = payload, *qend = payload + payloadLen;
    while (q < qend) {
      uint64_t tag;
      if (!pbVarint(q, qend, tag)) break;
      uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7);
      if ((field == 2 || field == 3) && wire == 2) {
        uint64_t v;
        if (!pbVarint(q, qend, v) || (uint64_t)(qend - q) < v) break;
        if (field == 2) scrub(lname, sizeof(lname), q, (size_t)v);
        else scrub(sname, sizeof(sname), q, (size_t)v);
        q += (size_t)v;
      } else if (!pbSkip(q, qend, wire)) break;
    }
    const char *best = lname[0] ? lname : sname;
    if (best[0]) {
      rememberName(from, best);
      logPush(head + " announced as \"" + best + "\"");
    }
  } else if (portnum == 3) {  // POSITION_APP: 1 lat_i, 2 lon_i (sfixed32)
    int32_t lat = 0, lon = 0;
    const uint8_t *q = payload, *qend = payload + payloadLen;
    while (q < qend) {
      uint64_t tag;
      if (!pbVarint(q, qend, tag)) break;
      uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7);
      if ((field == 1 || field == 2) && wire == 5 && qend - q >= 4) {
        int32_t v;
        memcpy(&v, q, 4);
        if (field == 1) lat = v; else lon = v;
        q += 4;
      } else if (!pbSkip(q, qend, wire)) break;
    }
    if (lat || lon) {
      char coords[56];
      snprintf(coords, sizeof(coords), " position %.5f, %.5f",
               lat / 1e7, lon / 1e7);
      logPush(head + coords);
      mqttPublishPosition(sideTag, who, lat, lon);
    } else {
      logPush(head + " position");
    }
  } else if (portnum == 67) {  // TELEMETRY_APP
    logPush(head + telemetrySummary(payload, payloadLen));
  } else {
    const char *app = nullptr;
    switch (portnum) {
      case 2: app = "remote hardware"; break;
      case 5: app = "routing"; break;
      case 6: app = "admin"; break;
      case 7: app = "compressed text"; break;
      case 8: app = "waypoint"; break;
      case 9: app = "audio"; break;
      case 10: app = "detection sensor"; break;
      case 11: app = "alert"; break;
      case 12: app = "key verification"; break;
      case 13: app = "remote shell"; break;
      case 32: app = "reply"; break;
      case 33: app = "IP tunnel"; break;
      case 34: app = "paxcounter"; break;
      case 35: app = "store & forward ++"; break;
      case 36: app = "node status"; break;
      case 37: app = "mesh beacon"; break;
      case 38: app = "paging"; break;
      case 64: app = "serial"; break;
      case 65: app = "store & forward"; break;
      case 66: app = "range test"; break;
      case 68: app = "ZPS"; break;
      case 69: app = "simulator"; break;
      case 70: app = "traceroute"; break;
      case 71: app = "neighbor info"; break;
      case 72: app = "ATAK"; break;
      case 73: app = "map report"; break;
      case 74: app = "power stress"; break;
      case 75: app = "LoRaWAN bridge"; break;
      case 76: app = "Reticulum tunnel"; break;
      case 77: app = "Cayenne"; break;
      case 79: app = "LoRa OTA"; break;
      case 112: app = "group alarm"; break;
      case 256: app = "private app"; break;
      default: break;
    }
    if (app) {
      logPush(head + " sent " + app);
    } else {
      char b[28];
      snprintf(b, sizeof(b), " sent app #%u", (unsigned)portnum);
      logPush(head + b);
    }
  }
}

// ---- Stage E: WiFi dashboard (SPEC §7) --------------------------------------
// Credentials are runtime-set only (serial 'w'), stored in NVS —
// never compiled in. The dashboard is READ-ONLY: no settings can be
// changed over HTTP in this stage.
static WebServer webServer(80);
static Preferences prefs;
static String wifiSsid, wifiPass;
// Credential trial (0.12.8): wifiSsid/wifiPass hold unproven creds
// while improvPending (Improv or serial 'w'); improvOld* is the
// restore point (RAM only). Nothing persists until the connect
// succeeds (improvService() decides). Passwords are never logged.
static bool improvPending = false;
static bool trialImprov = false;  // trial came from Improv RPC
static uint32_t improvDeadline = 0;
static String improvOldSsid, improvOldPass;

// ---- WiFi credential escrow (MeshToys SPEC 6.7) ---------------------------
// The shared NVS namespace "meshtoy" (keys wssid/wpass) lets any
// MeshToys firmware on this board adopt WiFi credentials set by any
// other. This station mirrors its own creds there once connected
// (once per boot) and adopts from it on boot when it has none.
static bool escrowPresent()
{
  Preferences p;
  if (!p.begin("meshtoy", true)) return false;
  bool has = p.getString("wssid", "").length() > 0;
  p.end();
  return has;
}

static void escrowWrite(const String &ssid, const String &pass)
{
  Preferences p;
  if (!p.begin("meshtoy", false)) return;
  p.putString("wssid", ssid);
  p.putString("wpass", pass);
  p.end();
}

static void escrowMirrorOnce()
{
  static bool done = false;
  if (done || improvPending) return;  // never mirror unproven creds
  done = true;
  if (wifiSsid.length() == 0) return;
  Preferences p;
  if (!p.begin("meshtoy", false)) return;
  String curS = p.getString("wssid", "");
  String curP = p.getString("wpass", "");
  if (curS != wifiSsid || curP != wifiPass) {
    p.putString("wssid", wifiSsid);
    p.putString("wpass", wifiPass);
    Serial.println(F("WiFi creds mirrored to meshtoy escrow"));
  }
  p.end();
}

// Boot adoption: own "multipass" creds empty -> try the escrow, then
// the MeshCore station's namespace ("multipassmc" ssid/pass). Adopted
// creds are saved into "multipass", so this runs once.
static void adoptWifiCreds()
{
  if (wifiSsid.length() > 0) return;
  String s, p;
  {
    Preferences q;
    if (q.begin("meshtoy", true)) {
      s = q.getString("wssid", "");
      p = q.getString("wpass", "");
      q.end();
    }
  }
  if (!s.length()) {
    Preferences q;
    if (q.begin("multipassmc", true)) {
      s = q.getString("ssid", "");
      p = q.getString("pass", "");
      q.end();
    }
  }
  if (!s.length()) return;
  wifiSsid = s;
  wifiPass = p;
  Preferences q;
  if (q.begin("multipass", false)) {
    q.putString("wssid", s);
    q.putString("wpass", p);
    q.end();
  }
  Serial.println(F("WiFi creds adopted from MeshToys escrow"));
}
static String mqttHost, mqttUser, mqttPass;
static uint16_t mqttPort = 1883;
static bool mqttUp = false;
// Dual MQTT (rev 0.12.3): Home Assistant broker (above, existing
// NVS keys) and a Meshtastic broker for the public map. Each has
// its own checkbox; both may run at once on separate connections.
static bool haMqttOn = false;
static bool meshMqttOn = false;
static bool meshMqttEnc = true;  // encrypt nodeinfo uplink (rev 0.12.4)
static bool meshMqttUplink = false;  // uplink heard pkts (0.12.5, opt-in)
static uint32_t meshUplinkCount = 0;
static String meshMqttHost = "mqtt.meshtastic.org";
static uint16_t meshMqttPort = 1883;
static String meshMqttUser = "meshdev";
static String meshMqttPass = "large4cats";
static String meshMqttRoot = "msh/US";
static int32_t meshLatI = 0, meshLonI = 0;  // degrees x1e7, manual (no GPS); int32 keeps double formatting out of the image
static bool meshMqttUp = false;
static bool webRunning = false;
static bool webRoutesSet = false;
static uint32_t lastWifiTryMs = 0;
static float noiseFloor1 = 0.0f;  // dBm EMA, 0 = no sample yet
static float noiseFloor2 = 0.0f;
static uint32_t lastNoiseMs = 0;

// ---- Station settings (NVS) + web auth --------------------------------------
// Stats are open on the LAN; changing settings needs a 4-digit code.
// The code lives in NVS ("setpin", default 1234), can be changed from
// the settings page, and can be reset from serial with 'p'. A correct
// code earns a RAM-only session cookie; five wrong tries lock
// unlocking out for a minute. Nothing here is reachable off-LAN.
static uint8_t setPreset1 = PRESET_LF, setPreset2 = PRESET_LT;
static int8_t setTxPwr1 = 22, setTxPwr2 = 22;
static bool setRxBoost1 = false, setRxBoost2 = false;
static String settingsPin = "1234";
static String stationLongName = "Multipass Relay";
static String stationShortName = "MPAS";
static char sessionToken[20] = "";
static uint8_t pinFails = 0;
static uint32_t pinLockoutUntil = 0;
// (rebootDueMs is declared above the OTA block)

static int8_t clampPwr(int v) { return v < -9 ? -9 : (v > 22 ? 22 : v); }

static void loadSettings()
{
  prefs.begin("multipass", true);
  setPreset1 = prefs.getUChar("preset1", PRESET_LF);
  setPreset2 = prefs.getUChar("preset2", PRESET_LT);
  setTxPwr1 = clampPwr(prefs.getChar("txpwr1", 22));
  setTxPwr2 = clampPwr(prefs.getChar("txpwr2", 22));
  setRxBoost1 = prefs.getBool("rxbst1", false);
  setRxBoost2 = prefs.getBool("rxbst2", false);
  forwardOn = prefs.getBool("fwd", true);
  settingsPin = prefs.getString("setpin", "1234");
  stationLongName = prefs.getString("lname", "Multipass Relay");
  stationShortName = prefs.getString("sname", "MPAS");
  mqttHost = prefs.getString("mqhost", "");
  mqttPort = prefs.getUShort("mqport", 1883);
  mqttUser = prefs.getString("mquser", "");
  mqttPass = prefs.getString("mqpass", "");
  // HA checkbox defaults ON when a broker was already configured,
  // so existing installs keep publishing exactly as before.
  haMqttOn = prefs.getBool("mqha", mqttHost.length() > 0);
  meshMqttOn = prefs.getBool("mqmon", false);
  meshMqttEnc = prefs.getBool("mqenc", true);
  meshMqttUplink = prefs.getBool("mqup", false);
  meshMqttHost = prefs.getString("mqmhost", "mqtt.meshtastic.org");
  meshMqttPort = prefs.getUShort("mqmport", 1883);
  meshMqttUser = prefs.getString("mqmuser", "meshdev");
  meshMqttPass = prefs.getString("mqmpass", "large4cats");
  meshMqttRoot = prefs.getString("mqmroot", "msh/US");
  meshLatI = prefs.getInt("mqmlat", 0);
  meshLonI = prefs.getInt("mqmlon", 0);
  prefs.end();
  if (setPreset1 >= NUM_PRESETS)
    setPreset1 = PRESET_LF;
  if (setPreset2 >= NUM_PRESETS || setPreset2 == setPreset1)
    setPreset2 = (setPreset1 == PRESET_LT) ? PRESET_LF : PRESET_LT;
  if (settingsPin.length() != 4)
    settingsPin = "1234";
  applyPreset(kSideLF, setPreset1);
  kSideLF.txPower = setTxPwr1;
  kSideLF.rxBoost = setRxBoost1;
  applyPreset(kSideLT, setPreset2);
  kSideLT.txPower = setTxPwr2;
  kSideLT.rxBoost = setRxBoost2;
}

static bool settingsAuthed()
{
  if (sessionToken[0] == 0)
    return false;
  String want = String("mpauth=") + sessionToken;
  return webServer.header("Cookie").indexOf(want) >= 0;
}

static void handleUnlock()
{
  if ((int32_t)(millis() - pinLockoutUntil) < 0) {
    webServer.send(200, "application/json",
                   "{\"ok\":false,\"error\":\"Too many tries - wait 1 min.\"}");
    return;
  }
  if (webServer.arg("pin") == settingsPin) {
    pinFails = 0;
    if (sessionToken[0] == 0)
      snprintf(sessionToken, sizeof(sessionToken), "%08x%08x",
               (unsigned)esp_random(), (unsigned)esp_random());
    webServer.sendHeader("Set-Cookie",
                         String("mpauth=") + sessionToken + "; Path=/; HttpOnly");
    webServer.send(200, "application/json", "{\"ok\":true}");
  } else {
    if (++pinFails >= 5) {
      pinFails = 0;
      pinLockoutUntil = millis() + 60000;
    }
    webServer.send(200, "application/json", "{\"ok\":false,\"error\":\"Wrong code.\"}");
  }
}

static void handleLock()
{
  sessionToken[0] = 0;
  webServer.sendHeader("Set-Cookie", "mpauth=; Path=/; Max-Age=0");
  webServer.send(200, "application/json", "{\"ok\":true}");
}

static bool allDigits(const String &s)
{
  for (size_t i = 0; i < s.length(); i++)
    if (!isDigit(s[i]))
      return false;
  return s.length() > 0;
}

static void putVarint(uint8_t *&w, uint32_t v)
{
  do {
    uint8_t b = (uint8_t)(v & 0x7F);
    v >>= 7;
    if (v)
      b |= 0x80;
    *w++ = b;
  } while (v);
}

// Parse a decimal-degrees string into degrees x1e7 without
// pulling in strtod/double formatting. Empty string = 0 (unset).
static bool parseCoord(const String &s, int32_t &out)
{
  out = 0;
  if (s.length() == 0)
    return true;
  size_t i = 0;
  bool neg = false;
  if (s[i] == '-' || s[i] == '+') {
    neg = s[i] == '-';
    i++;
  }
  uint32_t ip = 0;
  bool any = false;
  while (i < s.length() && isDigit(s[i])) {
    ip = ip * 10 + (s[i] - '0');
    i++;
    any = true;
    if (ip > 1000)
      return false;
  }
  uint32_t frac = 0;
  int fd = 0;
  if (i < s.length() && s[i] == '.') {
    i++;
    while (i < s.length() && isDigit(s[i]) && fd < 7) {
      frac = frac * 10 + (s[i] - '0');
      i++;
      fd++;
      any = true;
    }
    while (i < s.length() && isDigit(s[i]))
      i++;  // extra precision digits are dropped
  }
  if (!any || i != s.length())
    return false;
  while (fd < 7) {
    frac *= 10;
    fd++;
  }
  uint32_t v = ip * 10000000u + frac;
  out = neg ? -(int32_t)v : (int32_t)v;
  return true;
}

static String fmtCoord(int32_t v)
{
  char buf[16];
  int32_t a = v < 0 ? -v : v;
  snprintf(buf, sizeof(buf), "%s%d.%07d", v < 0 ? "-" : "",
           (int)(a / 10000000), (int)(a % 10000000));
  return String(buf);
}

// Build a complete Meshtastic broadcast text packet for one side:
// 16-byte header (to = broadcast, from = the station, hop 3/3,
// the side's channel hash) + AES-CTR-encrypted Data protobuf
// (portnum TEXT_MESSAGE_APP, payload = the text). Same crypto as
// the terminal decoder, run in reverse. Returns the packet id
// used (generated here so a both-sides send shares one id).
// Wrap a payload in a meshtastic.Data protobuf for `portnum`,
// encrypt it, and frame it with the 16-byte header (broadcast,
// from = the station, hop 3/3, the side's channel hash).
static size_t buildDataPacket(uint8_t hash, uint32_t portnum,
                              const uint8_t *payload, size_t payloadLen,
                              uint32_t id, uint8_t *out)
{
  uint8_t plain[220];
  uint8_t *w = plain;
  *w++ = 0x08;
  putVarint(w, portnum);  // Data.portnum
  *w++ = 0x12;            // Data.payload
  putVarint(w, (uint32_t)payloadLen);
  memcpy(w, payload, payloadLen);
  w += payloadLen;
  size_t plainLen = (size_t)(w - plain);
  uint32_t from = STATION_NODE_NUM;
  uint8_t nonce[16] = {0};
  memcpy(nonce, &id, 4);
  memcpy(nonce + 8, &from, 4);
  uint8_t streamBlock[16] = {0};
  size_t ncOff = 0;
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  mbedtls_aes_setkey_enc(&aes, kDefaultPsk, 128);
  mbedtls_aes_crypt_ctr(&aes, plainLen, &ncOff, nonce, streamBlock,
                        plain, out + 16);
  mbedtls_aes_free(&aes);
  memset(out, 0xFF, 4);  // to = broadcast
  memcpy(out + 4, &from, 4);
  memcpy(out + 8, &id, 4);
  out[12] = 0x63;  // hop_limit 3, hop_start 3
  out[13] = hash;
  out[14] = 0;
  out[15] = 0;
  return 16 + plainLen;
}

// POST /send (session required): originate a broadcast text on
// Radio 1, Radio 2, or both (one packet id across both sides).
// The id is pre-inserted into the seen-table, so repeats of our
// own message come back as DUPs and are never re-forwarded.
static size_t buildTextPacket(uint8_t hash, const String &text,
                              uint32_t id, uint8_t *out)
{
  return buildDataPacket(hash, 1, (const uint8_t *)text.c_str(),
                         text.length(), id, out);
}

// meshtastic.User for the station's nodeinfo: id (1), long name
// (2), short name (3), hw_model (5) = 255 (PRIVATE_HW, same as
// the variant). Field numbers per meshtastic/mesh.proto.
static size_t buildUserPayload(uint8_t *out)
{
  uint8_t *w = out;
  char idbuf[12];
  snprintf(idbuf, sizeof(idbuf), "!%08x", (unsigned)STATION_NODE_NUM);
  *w++ = 0x0A;
  *w++ = 9;
  memcpy(w, idbuf, 9);
  w += 9;
  *w++ = 0x12;
  putVarint(w, (uint32_t)stationLongName.length());
  memcpy(w, stationLongName.c_str(), stationLongName.length());
  w += stationLongName.length();
  *w++ = 0x1A;
  putVarint(w, (uint32_t)stationShortName.length());
  memcpy(w, stationShortName.c_str(), stationShortName.length());
  w += stationShortName.length();
  *w++ = 0x28;  // field 5, hw_model (field 4 is macaddr)
  putVarint(w, 255);
  return (size_t)(w - out);
}

// Nodeinfo beacon: announce the station on both sides ~20 s
// after boot, then hourly. Rides the origin TX path (works with
// forwarding off; the duty guard still applies at fire time).
static uint32_t nextBeaconMs = 0;
static void serviceBeacon()
{
  if (nextBeaconMs == 0) {
    nextBeaconMs = millis() + 20000;
    return;
  }
  if ((int32_t)(millis() - nextBeaconMs) < 0)
    return;
  nextBeaconMs = millis() + 3600000UL;
  uint32_t id = esp_random();
  if (id == 0)
    id = 1;
  seenCheckAndInsert(STATION_NODE_NUM, id);
  uint8_t upl[96];
  size_t ul = buildUserPayload(upl);
  uint8_t pkt[16 + 128];
  size_t n1 = buildDataPacket(kSideLF.hash, 4, upl, ul, id, pkt);
  enqueueRaw(1, pkt, n1, STATION_NODE_NUM, id, 300);
  size_t n2 = buildDataPacket(kSideLT.hash, 4, upl, ul, id, pkt);
  enqueueRaw(2, pkt, n2, STATION_NODE_NUM, id, 1100);
  logPush(clockStamp() + " You -> both: nodeinfo (" + stationLongName + ")");
  Serial.println(F("Nodeinfo beacon queued"));
}

static void handleSend()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"ok\":false,\"error\":\"Locked.\"}");
    return;
  }
  String text = webServer.arg("text");
  String tgt = webServer.arg("target");
  for (size_t i = 0; i < text.length(); i++) {
    char c = text[i];
    if (c == '\r' || c == '\n')
      text.setCharAt(i, ' ');
  }
  if (text.length() == 0 || text.length() > 200) {
    webServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"Message must be 1-200 chars.\"}");
    return;
  }
  if (tgt != "1" && tgt != "2" && tgt != "both") {
    webServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"Bad target.\"}");
    return;
  }
  uint32_t id = esp_random();
  if (id == 0)
    id = 1;
  seenCheckAndInsert(STATION_NODE_NUM, id);
  uint8_t pkt[16 + 212];
  bool ok = true;
  if (tgt == "1" || tgt == "both") {
    size_t n = buildTextPacket(kSideLF.hash, text, id, pkt);
    if (!enqueueRaw(1, pkt, n, STATION_NODE_NUM, id, 250))
      ok = false;
  }
  if (tgt == "2" || tgt == "both") {
    size_t n = buildTextPacket(kSideLT.hash, text, id, pkt);
    if (!enqueueRaw(2, pkt, n, STATION_NODE_NUM, id, 900))
      ok = false;
  }
  if (!ok) {
    webServer.send(503, "application/json",
                   "{\"ok\":false,\"error\":\"TX queue full - retry shortly.\"}");
    return;
  }
  if (tgt == "1" || tgt == "both")
    logPush(clockStamp() + " You -> " + kSideLF.preset + ": " + text);
  if (tgt == "2" || tgt == "both")
    logPush(clockStamp() + " You -> " + kSideLT.preset + ": " + text);
  Serial.print(F("Web send id=0x"));
  printHex32(id);
  Serial.print(F(" target="));
  Serial.println(tgt);
  webServer.send(200, "application/json", "{\"ok\":true}");
}

// POST /fwd (session required): live forwarding on/off switch.
// Mirrors the serial 'r' key (queue cleared on off) and persists
// the flag to NVS. Takes effect immediately - no reboot.
static void handleFwd()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"ok\":false,\"error\":\"Locked.\"}");
    return;
  }
  String st = webServer.arg("state");
  if (st != "on" && st != "off") {
    webServer.send(400, "application/json", "{\"ok\":false,\"error\":\"Bad state.\"}");
    return;
  }
  forwardOn = (st == "on");
  if (!forwardOn)
    clearQueue();
  prefs.begin("multipass", false);
  prefs.putBool("fwd", forwardOn);
  prefs.end();
  Serial.print(F("Forwarding "));
  Serial.print(forwardOn ? F("ON") : F("OFF"));
  Serial.println(F(" (web)"));
  String j = "{\"ok\":true,\"forwarding\":";
  j += forwardOn ? "true" : "false";
  j += "}";
  webServer.send(200, "application/json", j);
}

static bool badMqttField(const String &s)
{
  return s.indexOf('"') >= 0 || s.indexOf('\\') >= 0 ||
         s.indexOf(' ') >= 0;
}

static void handleSettings()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"ok\":false,\"error\":\"Locked.\"}");
    return;
  }
  int p1 = webServer.arg("p1").toInt();
  int p2 = webServer.arg("p2").toInt();
  int t1 = webServer.arg("t1").toInt();
  int t2 = webServer.arg("t2").toInt();
  int b1 = webServer.arg("b1").toInt();
  int b2 = webServer.arg("b2").toInt();
  String newpin = webServer.arg("newpin");
  String lname = webServer.arg("lname");
  String sname = webServer.arg("sname");
  bool mqha = webServer.arg("mqha").toInt() != 0;
  String mqhost = webServer.arg("mqhost");
  String mqportS = webServer.arg("mqport");
  String mquser = webServer.arg("mquser");
  String mqpass = webServer.arg("mqpass");
  bool mqmon = webServer.arg("mqmon").toInt() != 0;
  bool mqenc = webServer.arg("mqenc").toInt() != 0;
  bool mqup = webServer.arg("mqup").toInt() != 0;
  String mqmhost = webServer.arg("mqmhost");
  String mqmportS = webServer.arg("mqmport");
  String mqmuser = webServer.arg("mqmuser");
  String mqmpass = webServer.arg("mqmpass");
  String mqmroot = webServer.arg("mqmroot");
  String mqmlatS = webServer.arg("mqmlat");
  String mqmlonS = webServer.arg("mqmlon");
  mqhost.trim(); mqportS.trim(); mquser.trim();
  mqmhost.trim(); mqmportS.trim(); mqmuser.trim(); mqmroot.trim();
  mqmlatS.trim(); mqmlonS.trim();
  while (mqmroot.length() && mqmroot[0] == '/')
    mqmroot = mqmroot.substring(1);
  while (mqmroot.length() && mqmroot[mqmroot.length() - 1] == '/')
    mqmroot = mqmroot.substring(0, mqmroot.length() - 1);
  int mqport = mqportS.length() ? mqportS.toInt() : 1883;
  int mqmport = mqmportS.length() ? mqmportS.toInt() : 1883;
  int32_t mqmlat = 0, mqmlon = 0;
  bool coordOk = parseCoord(mqmlatS, mqmlat) &&
                 parseCoord(mqmlonS, mqmlon);
  const char *err = nullptr;
  if (p1 < 0 || p1 >= NUM_PRESETS || p2 < 0 || p2 >= NUM_PRESETS)
    err = "Unknown preset.";
  else if (p1 == p2)
    err = "Radios need different presets.";
  else if (t1 < -9 || t1 > 22 || t2 < -9 || t2 > 22)
    err = "TX power -9..22 dBm.";
  else if (newpin.length() > 0 && (newpin.length() != 4 || !allDigits(newpin)))
    err = "New code: 4 digits.";
  else if (lname.length() < 1 || lname.length() > 39 ||
           sname.length() < 1 || sname.length() > 4)
    err = "Long 1-39, short 1-4 chars.";
  else if (lname.indexOf('"') >= 0 || lname.indexOf('\\') >= 0 ||
           sname.indexOf('"') >= 0 || sname.indexOf('\\') >= 0)
    err = "Names: no quotes/backslashes.";
  else if (mqhost.length() > 63 || mquser.length() > 63 ||
           mqmhost.length() > 63 || mqmuser.length() > 63 ||
           mqmroot.length() > 31)
    err = "MQTT field too long.";
  else if (badMqttField(mqhost) || badMqttField(mquser) ||
           badMqttField(mqmhost) || badMqttField(mqmuser) ||
           badMqttField(mqmroot) || mqmroot.indexOf('#') >= 0 ||
           mqmroot.indexOf('+') >= 0)
    err = "Bad MQTT character.";
  else if (mqport < 1 || mqport > 65535 || mqmport < 1 || mqmport > 65535)
    err = "MQTT port invalid.";
  else if (!coordOk || mqmlat < -900000000 || mqmlat > 900000000 ||
           mqmlon < -1800000000 || mqmlon > 1800000000)
    err = "Lat -90..90, lon -180..180.";
  if (err) {
    webServer.send(200, "application/json",
                   String("{\"ok\":false,\"error\":\"") + err + "\"}");
    return;
  }
  prefs.begin("multipass", false);
  prefs.putUChar("preset1", (uint8_t)p1);
  prefs.putUChar("preset2", (uint8_t)p2);
  prefs.putChar("txpwr1", (int8_t)t1);
  prefs.putChar("txpwr2", (int8_t)t2);
  prefs.putBool("rxbst1", b1 != 0);
  prefs.putBool("rxbst2", b2 != 0);
  if (newpin.length() > 0)
    prefs.putString("setpin", newpin);
  prefs.putString("lname", lname);
  prefs.putString("sname", sname);
  prefs.putBool("mqha", mqha);
  prefs.putString("mqhost", mqhost);
  prefs.putUShort("mqport", (uint16_t)mqport);
  prefs.putString("mquser", mquser);
  if (mqpass.length())  // blank password field = keep stored one
    prefs.putString("mqpass", mqpass);
  prefs.putBool("mqmon", mqmon);
  prefs.putBool("mqenc", mqenc);
  prefs.putBool("mqup", mqup);
  prefs.putString("mqmhost", mqmhost);
  prefs.putUShort("mqmport", (uint16_t)mqmport);
  prefs.putString("mqmuser", mqmuser);
  if (mqmpass.length())
    prefs.putString("mqmpass", mqmpass);
  prefs.putString("mqmroot", mqmroot.length() ? mqmroot : "msh/US");
  prefs.putInt("mqmlat", mqmlat);
  prefs.putInt("mqmlon", mqmlon);
  prefs.end();
  webServer.send(200, "application/json", "{\"ok\":true}");
  rebootDueMs = millis() + 900;  // apply-on-reboot (SPEC §7)
}

// Last valid packet heard per side, for the dashboard.
struct LastPkt {
  bool valid = false;
  uint32_t from = 0;
  uint32_t id = 0;
  uint8_t hop = 0;
  uint8_t hopStart = 0;
  size_t len = 0;
  float rssi = 0;
  float snr = 0;
  uint32_t atMs = 0;
};
static LastPkt lastPkt1, lastPkt2;

// RX airtime bookkeeping for the channel-utilisation estimate
// (mirrors the TX rings in the forwarding section).
static TxStamp rxAirLog[2][24];
static uint8_t rxAirHead[2] = {0, 0};

static void stampRxAir(int sideNum, uint32_t airMs)
{
  int i = sideNum - 1;
  rxAirLog[i][rxAirHead[i]].atMs = millis();
  rxAirLog[i][rxAirHead[i]].airMs = (uint16_t)airMs;
  rxAirHead[i] = (rxAirHead[i] + 1) % 24;
}

static uint32_t rxAirtimeUsedMs(int sideIdx, uint32_t now)
{
  uint32_t sum = 0;
  for (int i = 0; i < 24; i++)
    if (rxAirLog[sideIdx][i].atMs != 0 &&
        now - rxAirLog[sideIdx][i].atMs < 60000)
      sum += rxAirLog[sideIdx][i].airMs;
  return sum;
}

static float utilPercent(int sideIdx, uint32_t now)
{
  uint32_t total = airtimeUsedMs(sideIdx, now) +
                   rxAirtimeUsedMs(sideIdx, now);
  return (float)total / 600.0f;  // percent of the last 60 s
}

static String uptimeStr()
{
  uint32_t s = millis() / 1000;
  char buf[24];
  snprintf(buf, sizeof(buf), "%ud %02u:%02u:%02u",
           (unsigned)(s / 86400), (unsigned)((s / 3600) % 24),
           (unsigned)((s / 60) % 60), (unsigned)(s % 60));
  return String(buf);
}

static String hex32(uint32_t v)
{
  char buf[11];
  snprintf(buf, sizeof(buf), "0x%08x", (unsigned)v);
  return String(buf);
}

static void sideJson(String &j, const char *key, const SideConfig &cfg,
                     const Counters &c, const LastPkt &lp, float noise,
                     int sideIdx)
{
  uint32_t now = millis();
  j += ",\"";
  j += key;
  j += "\":{\"preset\":\"";
  j += cfg.preset;
  j += "\",\"freqMHz\":";
  j += String(cfg.freqMHz, 3);
  j += ",\"rx\":";
  j += c.rx;
  j += ",\"valid\":";
  j += c.valid;
  j += ",\"new\":";
  j += c.newPkt;
  j += ",\"dup\":";
  j += c.dup;
  j += ",\"tx\":";
  j += c.txRepeat;
  j += ",\"bridgeTx\":";
  j += c.txBridge;
  j += ",\"txSuppressed\":";
  j += c.txSuppressed;
  j += ",\"txBusy\":";
  j += c.txBusy;
  j += ",\"guardDrops\":";
  j += c.txGuard;
  j += ",\"hop0\":";
  j += c.hop0;
  j += ",\"noiseFloorDbm\":";
  j += (noise == 0.0f) ? "null" : String(noise, 1);
  j += ",\"utilPercent\":";
  j += String(utilPercent(sideIdx, now), 1);
  j += ",\"lastPacket\":";
  if (!lp.valid) {
    j += "null";
  } else {
    j += "{\"from\":\"";
    j += hex32(lp.from);
    j += "\",\"id\":\"";
    j += hex32(lp.id);
    j += "\",\"hop\":\"";
    j += lp.hop;
    j += "/";
    j += lp.hopStart;
    j += "\",\"len\":";
    j += (unsigned)lp.len;
    j += ",\"rssi\":";
    j += String(lp.rssi, 1);
    j += ",\"snr\":";
    j += String(lp.snr, 2);
    j += ",\"ageSec\":";
    j += (now - lp.atMs) / 1000;
    j += "}";
  }
  j += "}";
}


// partner-firmware switch state (protocol switch block below)
static bool pSlotPartner = false, pStored = false;
static String pSlotRev, pStoredRev;
static uint32_t pStoredSize = 0;
static void partnerScan(bool force);

static void handleJson()
{
  String j = "{";
  j += "\"station\":\"MultipassRelayStation\"";
  j += ",\"rev\":\"" FW_REV "\"";
  j += ",\"uptimeSec\":";
  j += millis() / 1000;
  j += ",\"uptime\":\"";
  j += uptimeStr();
  j += "\"";
  j += ",\"forwarding\":";
  j += forwardOn ? "true" : "false";
  j += ",\"freeHeap\":";
  j += ESP.getFreeHeap();
  j += ",\"heapTotal\":";
  j += ESP.getHeapSize();
  j += ",\"ota\":{\"slot\":\"";
  {
    const esp_partition_t *run = esp_ota_get_running_partition();
    j += run ? run->label : "?";
  }
  j += "\",\"otherValid\":";
  j += otherSlotValid() ? "true" : "false";
  j += "}";
  partnerScan(false);
  j += ",\"partner\":{\"slotPartner\":";
  j += pSlotPartner ? "true" : "false";
  j += ",\"slotRev\":\"" + pSlotRev + "\",\"slotValid\":";
  j += otherSlotValid() ? "true" : "false";
  j += ",\"stored\":";
  j += pStored ? "true" : "false";
  j += ",\"storedRev\":\"" + pStoredRev + "\",\"storedSize\":";
  j += (int)pStoredSize;
  j += "}";
  j += ",\"seenTable\":";
  j += seenStored;
  j += ",\"txQueue\":";
  j += txQueueDepth();
  j += ",\"wifi\":{\"ssid\":\"";
  j += wifiSsid;
  j += "\",\"ip\":\"";
  j += WiFi.localIP().toString();
  j += "\",\"rssi\":";
  j += WiFi.RSSI();
  j += "}";
  j += ",\"escrow\":";
  j += escrowPresent() ? "true" : "false";
  j += ",\"mqtt\":{\"broker\":\"";
  j += mqttHost;
  j += "\",\"connected\":";
  j += mqttUp ? "true" : "false";
  j += ",\"mqttHa\":";
  j += mqttUp ? "true" : "false";
  j += ",\"mqttMesh\":";
  j += meshMqttUp ? "true" : "false";
  j += ",\"uplink\":";
  j += meshUplinkCount;
  j += "}";
  sideJson(j, "radio1", kSideLF, c1, lastPkt1, noiseFloor1, 0);
  sideJson(j, "radio2", kSideLT, c2, lastPkt2, noiseFloor2, 1);
  j += ",\"settings\":{\"locked\":";
  j += settingsAuthed() ? "false" : "true";
  j += ",\"longName\":\"";
  j += stationLongName;
  j += "\",\"shortName\":\"";
  j += stationShortName;
  j += "\"";
  j += ",\"radio1\":{\"presetId\":";
  j += kSideLF.presetId;
  j += ",\"txPower\":";
  j += kSideLF.txPower;
  j += ",\"rxBoost\":";
  j += kSideLF.rxBoost ? "true" : "false";
  j += "},\"radio2\":{\"presetId\":";
  j += kSideLT.presetId;
  j += ",\"txPower\":";
  j += kSideLT.txPower;
  j += ",\"rxBoost\":";
  j += kSideLT.rxBoost ? "true" : "false";
  j += "},\"presets\":[";
  for (uint8_t i = 0; i < NUM_PRESETS; i++) {
    if (i)
      j += ",";
    j += "{\"id\":";
    j += i;
    j += ",\"name\":\"";
    j += kPresets[i].name;
    j += "\",\"freqMHz\":";
    j += String(presetFreqMHz(i), 3);
    j += ",\"bwKhz\":";
    j += String(kPresets[i].bwKhz, 1);
    j += ",\"sf\":";
    j += kPresets[i].sf;
    j += ",\"cr\":";
    j += kPresets[i].cr;
    j += ",\"hash\":";
    j += channelHash(kPresets[i].name);
    j += "}";
  }
  j += "]";
  if (settingsAuthed()) {
    // Broker config for the settings form — unlocked sessions
    // only, and passwords are never sent back to the page.
    j += ",\"mqtt\":{\"haOn\":";
    j += haMqttOn ? "true" : "false";
    j += ",\"haHost\":\"" + mqttHost + "\",\"haPort\":";
    j += mqttPort;
    j += ",\"haUser\":\"" + mqttUser + "\"";
    j += ",\"meshOn\":";
    j += meshMqttOn ? "true" : "false";
    j += ",\"meshHost\":\"" + meshMqttHost + "\",\"meshPort\":";
    j += meshMqttPort;
    j += ",\"meshUser\":\"" + meshMqttUser + "\"";
    j += ",\"meshEnc\":";
    j += meshMqttEnc ? "true" : "false";
    j += ",\"meshUp\":";
    j += meshMqttUplink ? "true" : "false";
    j += ",\"meshRoot\":\"" + meshMqttRoot + "\",\"lat\":";
    j += fmtCoord(meshLatI);
    j += ",\"lon\":";
    j += fmtCoord(meshLonI);
    j += "}";
  }
  j += "}}";
  webServer.send(200, "application/json", j);
}

static void sideHtml(String &h, const char *title, const SideConfig &cfg,
                     const Counters &c, const LastPkt &lp, float noise,
                     int sideIdx)
{
  h += "<h2>";
  h += title;
  h += " — ";
  h += cfg.preset;
  h += " (";
  h += String(cfg.freqMHz, 3);
  h += " MHz)</h2><table>";
  h += "<tr><th>RX</th><th>Valid</th><th>New</th><th>Dup</th><th>TX</th>"
       "<th>Bridge TX</th><th>Suppressed</th><th>Queue-full</th>"
       "<th>Guard drops</th><th>Hop-0</th></tr><tr><td>";
  h += c.rx;
  h += "</td><td>";
  h += c.valid;
  h += "</td><td>";
  h += c.newPkt;
  h += "</td><td>";
  h += c.dup;
  h += "</td><td>";
  h += c.txRepeat;
  h += "</td><td>";
  h += c.txBridge;
  h += "</td><td>";
  h += c.txSuppressed;
  h += "</td><td>";
  h += c.txBusy;
  h += "</td><td>";
  h += c.txGuard;
  h += "</td><td>";
  h += c.hop0;
  h += "</td></tr></table><p>Noise floor: ";
  h += (noise == 0.0f) ? String("—") : String(noise, 1) + " dBm";
  h += " &middot; Channel util. (60 s): ";
  h += String(utilPercent(sideIdx, millis()), 1);
  h += " %<br>Last packet: ";
  if (!lp.valid) {
    h += "<span class='dim'>none yet</span>";
  } else {
    h += "from ";
    h += hex32(lp.from);
    h += " id ";
    h += hex32(lp.id);
    h += " hop ";
    h += lp.hop;
    h += "/";
    h += lp.hopStart;
    h += " len ";
    h += (unsigned)lp.len;
    h += " RSSI ";
    h += String(lp.rssi, 1);
    h += " dBm SNR ";
    h += String(lp.snr, 2);
    h += " dB, ";
    h += (millis() - lp.atMs) / 1000;
    h += " s ago";
  }
  h += "</p>";
}

static const char kPage[] PROGMEM = R"MPAGE(<!DOCTYPE html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Multipass Relay Station</title><style>:root{--card:#0A1836;--card2:#0D2050;--line:#1E3A6E;--txt:#EDF2FF;--mut:#93A5CC;--lime:#A9D92B;--cyan:#2BB7C6;--term:#020B06;--phos:#46FF7A}*{box-sizing:border-box}body{margin:0;font-family:system-ui,'Segoe UI',Roboto,sans-serif;color:var(--txt);background:linear-gradient(155deg,#04081A 0%,#071227 52%,#0A1E46 100%);min-height:100vh}body::before{content:"";position:fixed;inset:0;background-image:linear-gradient(rgba(90,130,220,.06) 1px,transparent 1px),linear-gradient(90deg,rgba(90,130,220,.06) 1px,transparent 1px);background-size:44px 44px;pointer-events:none}body::after{content:"";position:fixed;inset:0;background:radial-gradient(900px 480px at 88% -8%,rgba(38,90,200,.35),transparent 60%);pointer-events:none}.wrap{position:relative;max-width:1180px;margin:0 auto;padding:28px 18px 40px}header.top{display:flex;flex-wrap:wrap;align-items:flex-end;gap:14px 26px;margin-bottom:18px}.mark{width:46px;height:46px;border-radius:12px;background:linear-gradient(140deg,var(--lime),#6FA316);display:flex;align-items:center;justify-content:center;font-size:24px;font-weight:900;color:#0A1402;box-shadow:0 6px 22px rgba(169,217,43,.35)}h1{font-size:1.65rem;margin:0;line-height:1.1;font-weight:800}h1 .thin{color:var(--lime)}.tag{color:var(--cyan);font-size:.72rem;letter-spacing:.32em;text-transform:uppercase;margin-top:5px;font-weight:600}.pills{display:flex;flex-wrap:wrap;gap:8px;margin-left:auto;flex-basis:100%;justify-content:flex-end}.protos{display:flex;gap:10px;margin-left:auto;align-self:center}.proto{font-size:.8rem;font-weight:800;letter-spacing:.18em;padding:8px 16px;border-radius:999px;border:1px solid var(--line);white-space:nowrap}.proto.on{color:var(--lime);border-color:var(--lime);text-shadow:0 0 9px rgba(169,217,43,.95),0 0 26px rgba(169,217,43,.55);box-shadow:0 0 16px rgba(169,217,43,.35),inset 0 0 10px rgba(169,217,43,.14)}.proto.off{color:var(--mut);opacity:.42}.proto svg{width:14px;height:14px;vertical-align:-2px;margin-right:7px}.proto.on svg{filter:drop-shadow(0 0 4px rgba(169,217,43,.9))}.pill{background:rgba(13,32,80,.65);border:1px solid var(--line);border-radius:99px;padding:7px 13px;font-size:.8rem;color:var(--mut);white-space:nowrap}.pill b{color:var(--txt);font-weight:700}.pill.on{border-color:rgba(169,217,43,.55);color:var(--lime);font-weight:700}.grid{display:grid;grid-template-columns:1fr 1fr;gap:16px}@media(max-width:820px){.grid{grid-template-columns:1fr}}.card{background:linear-gradient(180deg,var(--card2),var(--card));border:1px solid var(--line);border-radius:16px;padding:20px 22px;box-shadow:0 12px 32px rgba(0,0,0,.35)}.cardhead{display:flex;align-items:baseline;gap:12px;flex-wrap:wrap;margin-bottom:14px}.cardhead h2{margin:0;font-size:1.02rem;letter-spacing:.22em;text-transform:uppercase;color:#fff}.freq{margin-left:auto;color:var(--cyan);font-weight:700;font-size:1.05rem}.kpis{display:grid;grid-template-columns:repeat(5,1fr);gap:10px;margin:6px 0 16px}@media(max-width:520px){.kpis{grid-template-columns:repeat(3,1fr)}}.kpi{background:rgba(4,10,28,.55);border:1px solid rgba(30,58,110,.7);border-radius:12px;padding:10px 6px 8px;text-align:center}.num{font-size:2.1rem;font-weight:800;line-height:1.05;color:#fff;font-variant-numeric:tabular-nums}.num.lime{color:var(--lime)}.num.cyan{color:var(--cyan)}.lab{font-size:.62rem;letter-spacing:.16em;text-transform:uppercase;color:var(--mut);margin-top:3px}.meter{margin:10px 0}.meter .row{display:flex;justify-content:space-between;align-items:baseline}.meter .name{font-size:.7rem;letter-spacing:.18em;text-transform:uppercase;color:var(--mut)}.meter .val{font-size:1.25rem;font-weight:800}.bar{height:9px;background:#050D24;border:1px solid var(--line);border-radius:99px;margin-top:5px;overflow:hidden}.bar i{display:block;height:100%;width:0;background:linear-gradient(90deg,var(--cyan),var(--lime));border-radius:99px;transition:width .6s}.last{font-size:.92rem;margin:14px 0 4px}.ex{font-size:.78rem;color:var(--mut);margin:0}.termcard{grid-column:1/-1}.dot{display:inline-block;width:9px;height:9px;border-radius:50%;background:var(--lime);box-shadow:0 0 10px var(--lime);margin-right:9px;animation:pulse 2s infinite}@keyframes pulse{50%{opacity:.35}}#term{background:var(--term);border:1px solid #14532D;border-radius:12px;padding:14px 16px;height:330px;overflow-y:auto;font-family:ui-monospace,'Cascadia Mono',Menlo,Consolas,monospace;font-size:.93rem;line-height:1.55;color:var(--phos);text-shadow:0 0 7px rgba(70,255,122,.4);box-shadow:inset 0 0 60px rgba(0,0,0,.75);background-image:repeating-linear-gradient(0deg,rgba(255,255,255,.025) 0 1px,transparent 1px 3px)}#term .line{white-space:pre-wrap;word-break:break-word}#termgrip{height:16px;display:flex;align-items:center;justify-content:center;cursor:ns-resize;touch-action:none}#termgrip span{display:block;width:52px;height:5px;border-radius:3px;background:#14532D}#termgrip:hover span{background:var(--lime)}.nfgraph{margin-top:10px}.nfgraph canvas{width:100%;height:64px;display:block;background:rgba(2,6,17,.55);border:1px solid rgba(143,163,200,.25);border-radius:8px}.nfbtns{display:flex;gap:6px;margin-top:6px;align-items:center}.nfbtns .lab2{font-size:.72rem;letter-spacing:.14em;color:#8FA3C8;text-transform:uppercase;margin-right:2px}.nfbtns button{background:transparent;border:1px solid rgba(143,163,200,.35);color:#8FA3C8;border-radius:20px;padding:2px 10px;font-size:.74rem;cursor:pointer}.nfbtns button.on{background:var(--lime);color:#0A1428;border-color:var(--lime);font-weight:700}#upfile{min-width:320px;flex:1 1 auto;max-width:560px}#term .dimline{color:#2E9E57;text-shadow:none}#term a.maplink{color:#57B6FF;text-decoration:underline;text-underline-offset:3px;cursor:pointer;text-shadow:0 0 7px rgba(87,182,255,.45)}#term a.maplink:hover{color:#9AD4FF}.cursor{display:inline-block;width:9px;height:1.02em;background:var(--phos);vertical-align:text-bottom;animation:blink 1.06s steps(1) infinite;box-shadow:0 0 8px rgba(70,255,122,.6)}@keyframes blink{50%{opacity:0}}select{background:#050D24;color:var(--txt);border:1px solid var(--line);border-radius:9px;padding:9px 11px;font-size:1rem;width:100%}.pinbox{background:#050D24;color:var(--txt);border:1px solid var(--line);border-radius:9px;padding:9px 11px;width:140px;text-align:center;letter-spacing:.4em;font-size:1.15rem}.btn{background:#12295C;color:var(--txt);border:1px solid var(--line);border-radius:9px;padding:10px 16px;font-size:.95rem;cursor:pointer}.btn.lime{background:linear-gradient(140deg,var(--lime),#7FB01B);color:#0A1402;font-weight:800;border:none}.btn.ghost{background:transparent}.sbtn{width:34px;height:34px;border-radius:8px;background:#12295C;color:var(--txt);border:1px solid var(--line);font-size:1.1rem;cursor:pointer}.setgrid{display:grid;grid-template-columns:1fr 1fr;gap:22px}.fwdrow{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:16px;padding:11px 13px;border:1px solid var(--line);border-radius:12px;background:rgba(13,32,80,.45);font-weight:700}.fwdsw{border-radius:99px;padding:8px 16px;font:inherit;font-size:.85rem;font-weight:800;cursor:pointer;border:1px solid rgba(255,93,93,.45);background:rgba(255,93,93,.12);color:#FF8A8A}.fwdsw.on{border-color:rgba(169,217,43,.55);background:rgba(169,217,43,.13);color:var(--lime)}.msgin{flex:1;letter-spacing:0;text-align:left;font-size:1rem;padding:11px 13px;width:100%}.idrow{display:grid;grid-template-columns:1fr 132px;gap:14px;margin-bottom:8px}@media(max-width:820px){.setgrid{grid-template-columns:1fr}}.setside h3{margin:0 0 6px;font-size:.95rem;letter-spacing:.14em;text-transform:uppercase}.flab{display:block;font-size:.68rem;letter-spacing:.16em;text-transform:uppercase;color:var(--mut);margin:14px 0 6px}.chk{display:flex;gap:8px;align-items:center;margin-top:16px;font-size:.95rem}.knobwrap{display:flex;gap:16px;align-items:center}.knob{--ang:135deg;width:104px;height:104px;border-radius:50%;background:radial-gradient(circle at 35% 30%,#1B3263,#0A1836 70%);border:2px solid var(--line);position:relative;cursor:ns-resize;touch-action:none;box-shadow:0 8px 20px rgba(0,0,0,.45)}.knobpointer{position:absolute;inset:0;transform:rotate(var(--ang))}.knobpointer::before{content:"";position:absolute;left:50%;top:7px;width:4px;height:30px;margin-left:-2px;border-radius:2px;background:var(--lime);box-shadow:0 0 8px rgba(169,217,43,.8)}.knobcap{position:absolute;inset:34px;border-radius:50%;background:radial-gradient(circle at 40% 32%,#24457F,#0C1E42);border:1px solid var(--line)}.knobval{font-size:1.5rem;font-weight:800}.kbtns{display:flex;gap:6px;margin-top:6px}footer{color:var(--mut);font-size:.78rem;margin-top:18px;text-align:center}footer a{color:var(--cyan)}</style></head><body><div class="wrap"><header class="top"><div class="mark">M</div><div><h1>Multipass <span class="thin">Relay Station</span></h1><div class="tag">Meshtastic Bridge · T-LoRa Dual</div></div><div class="protos"><span class="proto on"><svg viewBox="0 0 24 24" aria-hidden="true"><polyline points="4,18 8,6 12,14 16,6 20,18" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"/><circle cx="4" cy="18" r="1.9" fill="currentColor"/><circle cx="8" cy="6" r="1.9" fill="currentColor"/><circle cx="12" cy="14" r="1.9" fill="currentColor"/><circle cx="16" cy="6" r="1.9" fill="currentColor"/><circle cx="20" cy="18" r="1.9" fill="currentColor"/></svg>MESHTASTIC</span><span class="proto off"><svg viewBox="0 0 24 24" aria-hidden="true"><g stroke="currentColor" stroke-width="1.6"><line x1="12" y1="12" x2="12" y2="4"/><line x1="12" y1="12" x2="19" y2="8"/><line x1="12" y1="12" x2="19" y2="16"/><line x1="12" y1="12" x2="12" y2="20"/><line x1="12" y1="12" x2="5" y2="16"/><line x1="12" y1="12" x2="5" y2="8"/></g><circle cx="12" cy="4" r="1.9" fill="currentColor"/><circle cx="19" cy="8" r="1.9" fill="currentColor"/><circle cx="19" cy="16" r="1.9" fill="currentColor"/><circle cx="12" cy="20" r="1.9" fill="currentColor"/><circle cx="5" cy="16" r="1.9" fill="currentColor"/><circle cx="5" cy="8" r="1.9" fill="currentColor"/><circle cx="12" cy="12" r="2.4" fill="currentColor"/></svg>MESHCORE</span></div><div class="pills"><span class="pill on" id="fwdPill">Forwarding</span><span class="pill" id="wifiPill">WiFi —</span> <span class="pill" id="mqttPill">MQTT —</span><span class="pill">Uptime <b id="upV">—</b></span><span class="pill">Heap <b id="heapV">—</b> <b id="heapP"></b></span><span class="pill">Seen <b id="seenV">—</b></span></div></header><div class="grid"><section class="card"><div class="cardhead"><h2 id="pn1">Radio 1</h2><span class="freq" id="pf1">—</span></div><div class="kpis"><div class="kpi"><div class="num" id="rx1">–</div><div class="lab">RX</div></div><div class="kpi"><div class="num lime" id="tx1">–</div><div class="lab">TX</div></div><div class="kpi"><div class="num cyan" id="br1">–</div><div class="lab">Bridge</div></div><div class="kpi"><div class="num" id="nw1">–</div><div class="lab">New</div></div><div class="kpi"><div class="num" id="dp1">–</div><div class="lab">Dupes</div></div></div><div class="meter"><div class="row"><span class="name">Noise floor</span><span class="val" id="nf1">—</span></div><div class="bar"><i id="nfb1"></i></div></div><div class="nfgraph"><canvas id="nfg1"></canvas><div class="nfbtns" id="nfbtns1"><span class="lab2">History</span><button data-h="1">1h</button><button data-h="6">6h</button><button data-h="12">12h</button><button data-h="24" class="on">24h</button></div></div><div class="meter"><div class="row"><span class="name">Channel util.</span><span class="val" id="ut1">—</span></div><div class="bar"><i id="utb1"></i></div></div><p class="last" id="lp1">Last: —</p><p class="ex" id="ex1"></p></section><section class="card"><div class="cardhead"><h2 id="pn2">Radio 2</h2><span class="freq" id="pf2">—</span></div><div class="kpis"><div class="kpi"><div class="num" id="rx2">–</div><div class="lab">RX</div></div><div class="kpi"><div class="num lime" id="tx2">–</div><div class="lab">TX</div></div><div class="kpi"><div class="num cyan" id="br2">–</div><div class="lab">Bridge</div></div><div class="kpi"><div class="num" id="nw2">–</div><div class="lab">New</div></div><div class="kpi"><div class="num" id="dp2">–</div><div class="lab">Dupes</div></div></div><div class="meter"><div class="row"><span class="name">Noise floor</span><span class="val" id="nf2">—</span></div><div class="bar"><i id="nfb2"></i></div></div><div class="nfgraph"><canvas id="nfg2"></canvas><div class="nfbtns" id="nfbtns2"><span class="lab2">History</span><button data-h="1">1h</button><button data-h="6">6h</button><button data-h="12">12h</button><button data-h="24" class="on">24h</button></div></div><div class="meter"><div class="row"><span class="name">Channel util.</span><span class="val" id="ut2">—</span></div><div class="bar"><i id="utb2"></i></div></div><p class="last" id="lp2">Last: —</p><p class="ex" id="ex2"></p></section><section class="card termcard"><div class="cardhead"><h2><span class="dot"></span>Live Traffic</h2><span class="freq" style="font-size:.78rem;letter-spacing:.16em">DECODED MESSAGES</span><button id="chimbtn" class="btn ghost" style="padding:5px 12px;font-size:.78rem">CHIME: OFF</button></div><div id="term"><div id="tlines"></div><div class="line"><span style="color:#2E9E57">multipass@tlora-dual:~$</span> <span class="cursor"></span></div></div><div id="termgrip" title="Drag to resize"><span></span></div></section><section class="card"><div class="cardhead"><h2>Messaging</h2><span class="freq" id="msgAs" style="font-size:.78rem;letter-spacing:.16em">BROADCAST</span></div><div id="msglock"><p class="ex">Unlock Settings to send.</p></div><div id="msgview" style="display:none"><div style="display:flex;gap:10px;align-items:center"><input id="msgtxt" type="text" maxlength="200" placeholder="Message for the mesh…" class="pinbox msgin"></div><div style="display:flex;gap:14px;align-items:center;flex-wrap:wrap;margin-top:12px"><span class="flab" style="margin:0">Send on</span><label class="chk"><input type="radio" name="msgtgt" value="both" checked> Both</label><label class="chk"><input type="radio" name="msgtgt" value="1"> <span id="msglab1">Radio 1</span></label><label class="chk"><input type="radio" name="msgtgt" value="2"> <span id="msglab2">Radio 2</span></label><button id="msgsend" class="btn lime">Send</button><span id="msgstatus" class="ex"></span></div><p class="ex" style="margin-top:10px">Default key · max 200 chars.</p></div></section><section class="card termcard"><div class="cardhead"><h2>Settings</h2><span class="freq" id="lockstate" style="font-size:.78rem;letter-spacing:.16em">LOCKED</span></div><div id="lockview"><p class="ex" style="margin-bottom:12px">Stats open; changes need the code.</p><div style="display:flex;gap:10px;align-items:center;flex-wrap:wrap"><input id="pin" type="password" inputmode="numeric" autocomplete="off" maxlength="4" placeholder="••••" class="pinbox"><button id="unlockbtn" class="btn">Unlock</button><span id="lockmsg" class="ex"></span></div></div><div id="setview" style="display:none"><div class="fwdrow"><span>Forwarding</span><button type="button" id="fwdBtn" class="fwdsw on">● Forwarding ON</button></div><div class="idrow"><div><label class="flab">Long name</label><input id="lname" type="text" maxlength="39" class="pinbox msgin"></div><div><label class="flab">Short name</label><input id="sname" type="text" maxlength="4" class="pinbox msgin"></div></div><p class="ex" style="margin:0 0 14px">Seen by other nodes; hourly.</p><div class="setgrid"><div class="setside"><h3 id="settitle1">Radio 1</h3><label class="flab">Preset</label><select id="sel1"></select><p class="ex" id="pd1" style="margin-top:6px"></p><label class="flab">TX power (gain)</label><div class="knobwrap"><div class="knob" id="knob1"><div class="knobpointer"></div><div class="knobcap"></div></div><div><div class="knobval" id="kv1">22 dBm</div><div class="kbtns"><button class="sbtn" id="kminus1">−</button><button class="sbtn" id="kplus1">+</button></div><p class="ex" style="margin-top:6px">−9 to +22 dBm.</p></div></div><label class="chk"><input type="checkbox" id="boost1"> RX boosted gain</label></div><div class="setside"><h3 id="settitle2">Radio 2</h3><label class="flab">Preset</label><select id="sel2"></select><p class="ex" id="pd2" style="margin-top:6px"></p><label class="flab">TX power (gain)</label><div class="knobwrap"><div class="knob" id="knob2"><div class="knobpointer"></div><div class="knobcap"></div></div><div><div class="knobval" id="kv2">22 dBm</div><div class="kbtns"><button class="sbtn" id="kminus2">−</button><button class="sbtn" id="kplus2">+</button></div><p class="ex" style="margin-top:6px">−9 to +22 dBm.</p></div></div><label class="chk"><input type="checkbox" id="boost2"> RX boosted gain</label></div></div><div class="setside" style="margin-top:22px"><h3>MQTT</h3></div><div class="setgrid"><div class="setside"><label class="chk"><input type="checkbox" id="mqha"> HA MQTT</label><p class="ex">HA stats.</p><div id="mqhafields"></div></div><div class="setside"><label class="chk"><input type="checkbox" id="mqmon"> Meshtastic MQTT (map)</label><p class="ex">Nodeinfo/map. Blank lat/lon = no map.</p><label class="chk"><input type="checkbox" id="mqenc"> Encrypt packets</label><label class="chk"><input type="checkbox" id="mqup"> Uplink packets</label><div id="mqmfields"></div></div></div><div style="margin-top:18px;display:flex;gap:10px;align-items:center;flex-wrap:wrap"><label class="flab" style="margin:0">New code</label><input id="newpin" type="password" inputmode="numeric" autocomplete="off" maxlength="4" placeholder="4 digits" class="pinbox" style="letter-spacing:.2em"><button id="savebtn" class="btn lime">Save &amp; reboot</button><button id="lockbtn" class="btn ghost">Lock</button><span id="savemsg" class="ex"></span></div><p class="ex" style="margin-top:10px">Saves + reboots.</p></div></section><section class="card termcard"><div class="cardhead"><h2>Firmware</h2><span class="freq" style="font-size:.78rem;letter-spacing:.16em">OVER-THE-AIR</span></div><div id="uplock"><p class="ex">Unlock to update (-app.bin).</p></div><div id="upview" style="display:none"><p class="ex" style="margin-bottom:10px">Running: <b id="upinfo">—</b></p><div style="display:flex;gap:10px;align-items:center;flex-wrap:wrap"><input id="upfile" type="file" accept=".bin" class="pinbox" style="letter-spacing:0"><button id="upbtn" class="btn lime">Upload &amp; reboot</button><span id="upmsg" class="ex"></span></div><div class="bar" style="margin-top:12px;display:none" id="upbarwrap"><i id="upbar"></i></div><p class="ex" style="margin-top:10px">Bad uploads change nothing.</p><div style="margin-top:8px;display:flex;gap:10px;align-items:center;flex-wrap:wrap" id="revrow"><button id="revbtn" class="btn ghost">Revert to other slot</button><span id="revmsg" class="ex"></span></div><div style="margin-top:14px;border-top:1px solid #24457F;padding-top:12px"><p class="ex" style="margin-bottom:10px">Switch: <b id="swinfo">—</b></p><div style="display:flex;gap:10px;align-items:center;flex-wrap:wrap"><button id="swbtn" class="btn lime">Switch</button><span id="swmsg" class="ex"></span></div><div style="display:flex;gap:10px;align-items:center;flex-wrap:wrap"><p class="ex" style="margin-top:10px">Other firmware: other slot. <a href="/flash" style="color:var(--cyan)">Flash directly</a> (unlock first).</p></div></div></section></div><section class="card"><div class="cardhead"><h2>Marketplace</h2><span class="freq" style="font-size:.78rem;letter-spacing:.16em">MESHTOYS</span></div><div id="mplock"><p class="ex">Unlock to browse MeshToys.</p></div><div id="mpview" style="display:none"><p class="ex" id="mpinfo">Catalog not loaded.</p><div id="mptoys"></div><div class="row" style="margin-top:10px"><button id="mprefresh" class="btn">Refresh</button><span id="mpmsg" class="ex"></span></div><div id="mpbarwrap" style="display:none;height:8px;background:var(--line);border-radius:4px;margin-top:8px"><div id="mpbar" style="height:100%;width:0%;background:var(--lime);border-radius:4px"></div></div></div></section><footer>rev <span id="revV">—</span> · <a href="/json">/json</a> · Designed by Chad Ringström 2026</footer></div>
<script>const $=function(id){return document.getElementById(id)};
function clamp(v,a,b){return v<a?a:(v>b?b:v)}
function setRadio(n,r){
$('pn'+n).textContent='Radio '+n+' — '+r.preset;
$('pf'+n).textContent=r.freqMHz.toFixed(3)+' MHz';
$('rx'+n).textContent=r.rx; $('tx'+n).textContent=r.tx; $('br'+n).textContent=r.bridgeTx;
$('nw'+n).textContent=r.new; $('dp'+n).textContent=r.dup;
if(r.noiseFloorDbm){ $('nf'+n).textContent=r.noiseFloorDbm.toFixed(1)+' dBm'; $('nfb'+n).style.width=clamp((r.noiseFloorDbm+120)/40*100,0,100)+'%'; }
$('ut'+n).textContent=r.utilPercent.toFixed(1)+'%'; $('utb'+n).style.width=clamp(r.utilPercent/25*100,0,100)+'%';
const lp=r.lastPacket;
$('lp'+n).textContent=lp?('Last — from '+lp.from+' · id '+lp.id+' · hop '+lp.hop+' · '+lp.len+' B · RSSI '+lp.rssi.toFixed(1)+' dBm · SNR '+lp.snr.toFixed(2)+' · '+lp.ageSec+' s ago'):'Last: none yet';
$('ex'+n).textContent='Valid '+r.valid+' · Suppr. '+r.txSuppressed+' · Busy '+r.txBusy+' · Guard '+r.guardDrops+' · Hop0 '+r.hop0;
}
let upBase=null, upBaseAt=0;
function fmtUp(s){ const d=Math.floor(s/86400); const p=function(n){ return String(n).padStart(2,'0'); }; return d+'d '+p(Math.floor(s%86400/3600))+':'+p(Math.floor(s%3600/60))+':'+p(s%60); }
setInterval(function(){ if(upBase===null) return; $('upV').textContent=fmtUp(upBase+Math.floor((Date.now()-upBaseAt)/1000)); },1000);
async function stats(){
try{
const j=await (await fetch('/json')).json();
const fp=$('fwdPill');
if(j.forwarding){ fp.textContent='● Forwarding ON'; fp.className='pill on'; }
else{ fp.textContent='● Forwarding OFF'; fp.className='pill'; }
const fb=$('fwdBtn');
if(j.forwarding){ fb.textContent='● Forwarding ON'; fb.className='fwdsw on'; }
else{ fb.textContent='● Forwarding OFF'; fb.className='fwdsw'; }
$('wifiPill').textContent=(j.wifi&&j.wifi.ssid)?('WiFi '+j.wifi.ssid+' · '+j.wifi.ip+' · '+j.wifi.rssi+' dBm'):'WiFi offline';
var mq=$('mqttPill'); if(j.mqtt){ if(!j.mqtt.broker){ mq.textContent='MQTT not set'; mq.className='pill'; mq.style.color=''; } else if(j.mqtt.connected){ mq.textContent='MQTT up'; mq.className='pill on'; mq.style.color=''; } else { mq.textContent='MQTT offline'; mq.className='pill'; mq.style.color='#e8a33d'; } }
if(typeof j.uptimeSec==='number'){ upBase=j.uptimeSec; upBaseAt=Date.now(); $('upV').textContent=fmtUp(upBase); }
else $('upV').textContent=j.uptime;
$('heapV').textContent=Math.round(j.freeHeap/1024)+' KB';
if(j.heapTotal){ const pc=Math.round(j.freeHeap/j.heapTotal*100); const hp=$('heapP'); hp.textContent='('+pc+'% free)'; hp.style.color=pc>=40?'#A9D92B':(pc>=20?'#FFB02E':'#FF6B6B'); }
$('seenV').textContent=j.seenTable+'/256 · Q '+j.txQueue+'/6';
$('revV').textContent=j.rev;
setRadio(1,j.radio1); setRadio(2,j.radio2); applySettings(j);
}catch(e){}
}
function renderLine(s){
const d=document.createElement('div'); d.className='line';
const m=s.match(/position (-?\d+\.\d+), (-?\d+\.\d+)/);
if(!m){ d.textContent=s; return d; }
const a=document.createElement('a');
a.className='maplink'; a.target='_blank'; a.rel='noopener';
a.href='https://www.google.com/maps/search/?api=1&query='+m[1]+','+m[2];
a.textContent=m[1]+', '+m[2];
a.title='Google Maps';
d.appendChild(document.createTextNode(s.slice(0,m.index)+'position '));
d.appendChild(a);
d.appendChild(document.createTextNode(s.slice(m.index+m[0].length)));
return d;
}
let lastLog=null;
async function traffic(){
try{
const t=await (await fetch('/log')).text();
if(t===lastLog) return; lastLog=t;
const box=$('tlines'); box.innerHTML='';
const lines=t.split('\n').filter(function(x){return x.length>0});
if(prevLines!==null && chimeOn){ let fresh=[];
if(lines.length>prevLines.length) fresh=lines.slice(prevLines.length);
else if(lines.length&&prevLines.length&&lines[lines.length-1]!==prevLines[prevLines.length-1]) fresh=[lines[lines.length-1]];
if(fresh.some(function(s){ return s.indexOf(' You -> ')<0; })) ding(); }
prevLines=lines;
if(!lines.length){ const d=document.createElement('div'); d.className='line dimline'; d.textContent='… listening …'; box.appendChild(d); }
lines.forEach(function(s){ box.appendChild(renderLine(s)); });
const term=$('term'); term.scrollTop=term.scrollHeight;
}catch(e){}
}
let presets=[], setSig='';
const knobVal={1:22,2:22};
function knobDraw(n){ const v=knobVal[n]; const ang=-135+(v+9)/31*270; $('knob'+n).style.setProperty('--ang',ang+'deg'); $('kv'+n).textContent=v+' dBm'; }
function knobSet(n,v){ knobVal[n]=Math.max(-9,Math.min(22,Math.round(v))); knobDraw(n); }
function knobWire(n){ const el=$('knob'+n); let dragY=null,dragV=0;
el.addEventListener('pointerdown',function(e){ dragY=e.clientY; dragV=knobVal[n]; el.setPointerCapture(e.pointerId); });
el.addEventListener('pointermove',function(e){ if(dragY===null) return; knobSet(n,dragV+(dragY-e.clientY)/3); });
el.addEventListener('pointerup',function(){ dragY=null; });
el.addEventListener('wheel',function(e){ e.preventDefault(); knobSet(n,knobVal[n]+(e.deltaY<0?1:-1)); },{passive:false});
$('kminus'+n).onclick=function(){ knobSet(n,knobVal[n]-1); };
$('kplus'+n).onclick=function(){ knobSet(n,knobVal[n]+1); };
}
function presetDetails(n){ const p=presets[Number($('sel'+n).value)]; if(p) $('pd'+n).textContent=p.freqMHz.toFixed(3)+' MHz · BW '+p.bwKhz+' kHz · SF'+p.sf+' · CR 4/'+p.cr+' · hash 0x'+p.hash.toString(16).toUpperCase(); }
function applySettings(j){
const s=j.settings; if(!s) return;
if(s.presets && s.presets.length && !presets.length){ presets=s.presets;
[1,2].forEach(function(n){ const sel=$('sel'+n); presets.forEach(function(p){ const o=document.createElement('option'); o.value=p.id; o.textContent=p.name; sel.appendChild(o); }); sel.onchange=function(){ presetDetails(n); }; });
}
$('lockview').style.display=s.locked?'':'none';
$('setview').style.display=s.locked?'none':'';
$('msglock').style.display=s.locked?'':'none';
$('msgview').style.display=s.locked?'none':'';
$('uplock').style.display=s.locked?'':'none';
$('upview').style.display=s.locked?'none':'';
$('mplock').style.display=s.locked?'':'none';
$('mpview').style.display=s.locked?'none':'';
const ls=$('lockstate');
ls.textContent=s.locked?'LOCKED':'UNLOCKED';
ls.style.color=s.locked?'':'var(--lime)';
if(j.ota){ $('upinfo').textContent='rev '+(j.rev||'?')+' · slot '+(j.ota.slot||'?'); $('revrow').style.display=j.ota.otherValid?'':'none'; } renderPartner(j);
$('msgAs').textContent='BROADCAST · AS '+(s.longName?s.longName.toUpperCase():'!DC47B6D9');
const sig=[s.radio1.presetId,s.radio2.presetId,s.radio1.txPower,s.radio2.txPower,s.radio1.rxBoost,s.radio2.rxBoost,s.longName,s.shortName,JSON.stringify(s.mqtt||{})].join('|');
if(!s.locked && sig!==setSig && presets.length){ setSig=sig;
$('sel1').value=s.radio1.presetId; $('sel2').value=s.radio2.presetId;
knobSet(1,s.radio1.txPower); knobSet(2,s.radio2.txPower);
$('boost1').checked=!!s.radio1.rxBoost;     $('boost2').checked=!!s.radio2.rxBoost;
$('lname').value=s.longName||''; $('sname').value=s.shortName||'';
const mq=s.mqtt||{};
$('mqha').checked=!!mq.haOn; $('mqmon').checked=!!mq.meshOn; $('mqenc').checked=mq.meshEnc!==false; $('mqup').checked=!!mq.meshUp;
[['mqhost',mq.haHost],['mqport',mq.haPort||1883],['mquser',mq.haUser],['mqpass',''],['mqmhost',mq.meshHost],['mqmport',mq.meshPort||1883],['mqmuser',mq.meshUser],['mqmpass',''],['mqmroot',mq.meshRoot||'msh/US'],['mqmlat',mq.lat||''],['mqmlon',mq.lon||'']].forEach(function(p){ $(p[0]).value=p[1]||''; });
mqGate();
$('msglab1').textContent='Radio 1 — '+presets[s.radio1.presetId].name;
$('msglab2').textContent='Radio 2 — '+presets[s.radio2.presetId].name;
$('settitle1').textContent='Radio 1 — '+presets[s.radio1.presetId].name;
$('settitle2').textContent='Radio 2 — '+presets[s.radio2.presetId].name;
presetDetails(1); presetDetails(2);
}
}
async function post(path,params){ const r=await fetch(path,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:new URLSearchParams(params).toString()}); return r.json(); }
$('unlockbtn').onclick=async function(){ const pin=$('pin').value.trim(); if(pin.length!==4){ $('lockmsg').textContent='4-digit code needed.'; return; }
try{ const r=await post('/unlock',{pin:pin}); if(r.ok){ $('lockmsg').textContent=''; $('pin').value=''; stats(); } else $('lockmsg').textContent=r.error||'Wrong code.'; }catch(e){ $('lockmsg').textContent='Failed.'; } };
$('pin').addEventListener('keydown',function(e){ if(e.key==='Enter') $('unlockbtn').click(); });
let chimeOn=false, actx=null, prevLines=null;
function ding(){ if(!actx||!chimeOn) return; const t0=actx.currentTime;
[[1318.5,0],[1760,0.11]].forEach(function(n){ const o=actx.createOscillator(), g=actx.createGain();
o.type='sine'; o.frequency.value=n[0];
g.gain.setValueAtTime(0.0001,t0+n[1]); g.gain.exponentialRampToValueAtTime(0.22,t0+n[1]+0.02); g.gain.exponentialRampToValueAtTime(0.0001,t0+n[1]+0.34);
o.connect(g); g.connect(actx.destination); o.start(t0+n[1]); o.stop(t0+n[1]+0.4); }); }
$('chimbtn').onclick=function(){ if(!actx){ try{ actx=new (window.AudioContext||window.webkitAudioContext)(); }catch(e){} }
if(actx&&actx.state==='suspended') actx.resume();
chimeOn=!chimeOn; this.textContent=chimeOn?'CHIME: ON':'CHIME: OFF'; this.classList.toggle('lime',chimeOn);
if(chimeOn) ding(); };
$('fwdBtn').onclick=async function(){ const fb=$('fwdBtn'); const turnOn=fb.className.indexOf('on')<0; fb.disabled=true;
try{ const r=await fetch('/fwd',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'state='+(turnOn?'on':'off')}); const j=await r.json(); if(j&&j.ok) stats(); }catch(e){}
fb.disabled=false; };
async function doSend(){ const t=$('msgtxt').value.trim(); if(!t){ $('msgstatus').textContent='Type a message.'; return; }
const tgt=document.querySelector('input[name="msgtgt"]:checked').value;
$('msgsend').disabled=true; $('msgstatus').textContent='Sending…';
try{ const r=await post('/send',{text:t,target:tgt});
if(r.ok){ $('msgstatus').textContent='Sent ✓'; $('msgtxt').value=''; traffic(); }
else $('msgstatus').textContent=r.error||'Send failed.';
}catch(e){ $('msgstatus').textContent='Failed.'; }
$('msgsend').disabled=false; }
$('msgsend').onclick=doSend;
$('msgtxt').addEventListener('keydown',function(e){ if(e.key==='Enter') doSend(); });
$('lockbtn').onclick=async function(){ try{ await post('/lock',{}); setSig=''; stats(); }catch(e){} };
function mqFields(el,rows){ el.innerHTML=rows.map(function(r){ return '<label class="flab">'+r[1]+'</label><input id="'+r[0]+'" type="'+(r[2]||'text')+'" maxlength="'+(r[3]||63)+'" class="pinbox msgin"'+(r[4]?' placeholder="'+r[4]+'"':'')+'>'; }).join(''); }
mqFields($('mqhafields'),[['mqhost','Broker host'],['mqport','Port','text',5],['mquser','Username'],['mqpass','Password (blank=keep)','password']]);
mqFields($('mqmfields'),[['mqmhost','Broker host'],['mqmport','Port','text',5],['mqmuser','Username'],['mqmpass','Password (blank=keep)','password'],['mqmroot','Root topic','text',31],['mqmlat','Latitude','text',12,'49.5955'],['mqmlon','Longitude','text',13,'-97.0271']]);
function mqGate(){ $('mqhafields').style.opacity=$('mqha').checked?'':'0.45'; $('mqmfields').style.opacity=$('mqmon').checked?'':'0.45'; }
$('mqha').onchange=mqGate; $('mqmon').onchange=mqGate;
$('savebtn').onclick=async function(){ const np=$('newpin').value.trim();
if(np && np.length!==4){ $('savemsg').textContent='New code: 4 digits/blank.'; return; }
if($('sel1').value===$('sel2').value){ $('savemsg').textContent='Radios need different presets.'; return; }
$('savemsg').textContent='Saving…';
const pr={p1:$('sel1').value,p2:$('sel2').value,t1:knobVal[1],t2:knobVal[2],b1:$('boost1').checked?1:0,b2:$('boost2').checked?1:0,newpin:np,lname:$('lname').value.trim(),sname:$('sname').value.trim(),mqha:$('mqha').checked?1:0,mqmon:$('mqmon').checked?1:0,mqenc:$('mqenc').checked?1:0,mqup:$('mqup').checked?1:0};
['mqhost','mqport','mquser','mqpass','mqmhost','mqmport','mqmuser','mqmpass','mqmroot','mqmlat','mqmlon'].forEach(function(id){ pr[id]=$(id).value.trim(); });
try{ const r=await post('/settings',pr);
if(r.ok){ $('savemsg').textContent='Saved - rebooting.'; setSig=''; }
else $('savemsg').textContent=r.error||'Save failed.';
}catch(e){ $('savemsg').textContent='Failed.'; } };
knobWire(1); knobWire(2);
let mpTimer=null;
var mpAutoId=null;
function verNewer(a,b){ const pa=a.split('.'), pb=b.split('.'); for(let i=0;i<4;i++){ const x=parseInt(pa[i]||'0'), y=parseInt(pb[i]||'0'); if(x!==y) return x>y; } return false; }
async function loadToys(){ try{ const j=await (await fetch('/toys')).json(); renderToys(j); const dl=j.download||{}; if(mpAutoId && dl.state==='done' && dl.id===mpAutoId){ mpAutoId=null; $('mpmsg').textContent='Installed - switching...'; doSwitch('mpmsg'); } else if(mpAutoId && dl.state==='error'){ mpAutoId=null; } }catch(e){} }
function renderToys(j){
const info=$('mpinfo'), box=$('mptoys'); if(!info||!box) return;
if(j.error) info.textContent='Catalog: '+j.error;
else if(j.fetched) info.textContent='Catalog from MeshToys repo'+(j.updated?(' (updated '+j.updated+')'):'')+'. Downloads verify and write the idle slot; boot with Switch.';
else info.textContent='No catalog - Refresh.';
const dl=j.download||{state:'idle'};
const busy=(dl.state==='start'||dl.state==='stream');
box.innerHTML='';
(j.toys||[]).forEach(function(t){
const d=document.createElement('div');
d.style.cssText='border:1px solid var(--line);border-radius:10px;padding:10px 12px;margin-top:8px';
const h=document.createElement('div');
const nm=document.createElement('b'); nm.textContent=t.name; h.appendChild(nm);
const vr=document.createElement('span'); vr.className='ex'; vr.textContent=' v'+t.version+' · '+(t.size/1024).toFixed(0)+' KB'; h.appendChild(vr);
const st=document.createElement('span'); st.style.cssText='float:right;font-weight:700';
if(t.status==='running'){ st.textContent='Running'; st.style.color='var(--lime)'; if(t.update) st.textContent='Running · update v'+t.version; }
else if(t.status==='installed'){ st.textContent='Other slot (rev '+t.installedRev+')'+(t.update?' · update v'+t.version:''); st.style.color='var(--cyan)'; }
else { st.textContent='Not installed'; st.style.color='var(--mut)'; }
h.appendChild(st); d.appendChild(h);
const ds=document.createElement('p'); ds.className='ex'; ds.textContent=t.desc; d.appendChild(ds);
const b=document.createElement('button'); b.className='btn'; b.textContent=(t.status==='running'&&t.update)?('Update to v'+t.version):((t.status==='installed'&&t.update)?'Download update':'Download');
b.disabled=busy;
b.onclick=function(){ if(t.status==='running'&&t.update) updToy(t.id); else dlToy(t.id); };
d.appendChild(b);
if(t.status==='installed'){ const lb=document.createElement('button'); lb.className='btn lime'; lb.textContent='Launch'; lb.style.marginLeft='8px'; lb.disabled=busy; lb.onclick=function(){ if(!confirm('Launch '+t.name+' v'+t.installedRev+'?')) return; withEscrow().then(function(ok){ if(!ok){ $('mpmsg').textContent='WiFi creds needed.'; return; } $('mpmsg').textContent='Launching '+t.name+'...'; doSwitch('mpmsg'); }); }; d.appendChild(lb); }
box.appendChild(d);
});
const bw=$('mpbarwrap'), bar=$('mpbar');
if(busy){ bw.style.display=''; const pct=dl.total?Math.floor(100*dl.received/dl.total):0; bar.style.width=pct+'%'; $('mpmsg').textContent='Downloading '+(dl.id||'')+' … '+pct+'%'; if(!mpTimer) mpTimer=setInterval(loadToys,2000); }
else { bw.style.display='none'; if(mpTimer){ clearInterval(mpTimer); mpTimer=null; }
if(dl.state==='error') $('mpmsg').textContent='Download failed: '+(dl.error||'unknown');
else if(dl.state==='done') $('mpmsg').textContent='Installed - use Switch.'; }
}
async function dlToy(id){ $('mpmsg').textContent='Downloading…'; try{ const r=await post('/toy-download',{id:id}); if(r.ok){ if(!mpTimer) mpTimer=setInterval(loadToys,2000); loadToys(); } else $('mpmsg').textContent=r.error||'Start failed.'; }catch(e){ $('mpmsg').textContent='Failed.'; } }
async function updToy(id){ if(!(await withEscrow())){ $('mpmsg').textContent='WiFi creds needed.'; return; } mpAutoId=id; dlToy(id); }
$('mprefresh').onclick=async function(){ $('mpmsg').textContent='Fetching…'; try{ const r=await post('/toys-refresh',{}); if(r.ok){ $('mpmsg').textContent='Refreshed.'; loadToys(); } else $('mpmsg').textContent=r.error||'Refresh failed.'; }catch(e){ $('mpmsg').textContent='Failed.'; } };
loadToys();
stats(); traffic(); setInterval(stats,5000); setInterval(traffic,2500);
let nfRange={1:24,2:24}, nfFull={1:[],2:[]}, nfFetched=0;
function drawNf(n){
const cv=$('nfg'+n); if(!cv) return;
const dpr=window.devicePixelRatio||1;
const w=cv.clientWidth, h=cv.clientHeight;
if(!w) return;
if(cv.width!==Math.round(w*dpr)){ cv.width=Math.round(w*dpr); cv.height=Math.round(h*dpr); }
const g=cv.getContext('2d'); g.setTransform(dpr,0,0,dpr,0,0);
g.clearRect(0,0,w,h);
const full=nfFull[n]||[];
const data=full.slice(-nfRange[n]*60);
let lo=-125, hi=-55;
data.forEach(v=>{ if(v!==null&&v!==undefined){ if(v-4<lo)lo=v-4; if(v+4>hi)hi=v+4; } });
g.strokeStyle='rgba(143,163,200,.18)'; g.fillStyle='rgba(143,163,200,.8)';
g.font='9px sans-serif'; g.lineWidth=1;
[-70,-90,-110].forEach(t=>{ if(t>lo&&t<hi){ const y=h-(t-lo)/(hi-lo)*h; g.beginPath(); g.moveTo(0,y); g.lineTo(w,y); g.stroke(); g.fillText(t+'',3,y-2); } });
if(data.length<2){ g.fillText('collecting',8,14); return; }
const col = n===1 ? '#A9D92B' : '#2BB7C6';
g.beginPath();
let started=false;
data.forEach((v,i)=>{ if(v===null||v===undefined){ started=false; return; } const x=i/(data.length-1)*w, y=h-(v-lo)/(hi-lo)*h; if(!started){ g.moveTo(x,y); started=true; } else g.lineTo(x,y); });
g.strokeStyle=col; g.lineWidth=1.4; g.stroke();
}
function fetchNoise(){
const need=Math.max(nfRange[1],nfRange[2])*60;
fetch('/noise?n='+need).then(r=>r.json()).then(j=>{
nfFull={1:j.r1||[],2:j.r2||[]}; nfFetched=need;
drawNf(1); drawNf(2);
}).catch(()=>{});
}
[1,2].forEach(n=>{
const box=$('nfbtns'+n); if(!box) return;
box.querySelectorAll('button').forEach(b=>{
b.onclick=()=>{ nfRange[n]=parseInt(b.dataset.h,10);
box.querySelectorAll('button').forEach(x=>x.classList.toggle('on',x===b));
if(nfRange[n]*60>nfFetched) fetchNoise(); else drawNf(n); };
});
});
fetchNoise();
setInterval(fetchNoise,30000);
window.addEventListener('resize',()=>{ drawNf(1); drawNf(2); });
var PARTNER_NAME="MeshCore";
var mpEscrow=false;
async function withEscrow(){ if(mpEscrow) return true; var sd=prompt('WiFi SSID for other firmware:'); if(!sd) return false; var pw=prompt('WiFi password for '+sd+':')||''; try{ const r=await post('/escrow',{ssid:sd,pass:pw}); if(r.ok){ mpEscrow=true; return true; } }catch(e){} return false; }
function renderPartner(j){
var p=j.partner||{}; var txt;
if(p.slotPartner) txt=PARTNER_NAME+" rev "+p.slotRev+" in other slot — switch is a boot flip.";
else if(p.slotValid) txt="Other slot: valid firmware (older, no marker) — switch boots it.";
else txt="Nothing bootable in other slot.";
var si=$("swinfo"); if(si) si.textContent=txt;
var sb=$("swbtn"); if(sb){ sb.textContent="Switch"; sb.disabled=!(p.slotPartner||p.slotValid); }
mpEscrow=!!j.escrow;
}
function sigNow(cb){ fetch("/json").then(function(r){ return r.json(); }).then(function(j){ cb(j?((j.toy||j.station||"")+"/"+(j.rev||"")):"", j?(j.uptimeSec||0):-1); }).catch(function(){ cb("",-1); }); }
function verdict(el,sig0,up0){
var t0=Date.now(), down=false, tries=0;
var iv=setInterval(function(){
tries++;
fetch("/json").then(function(r){ return r.json(); }).then(function(j){
var sig=(j.toy||j.station||"")+"/"+(j.rev||""), el2=Math.round((Date.now()-t0)/1000);
if(sig!==sig0 || (up0>=0 && j.uptimeSec<up0) || (down && j.uptimeSec<el2+20)){
clearInterval(iv);
var nm=(j.station||j.toy||"the other firmware")+" rev "+(j.rev||"?"), cd=3;
$(el).textContent="Switched — "+nm+". Reloading in "+cd+"…";
var iv2=setInterval(function(){ cd--; if(cd<=0){ clearInterval(iv2); location.reload(); } else $(el).textContent="Switched — "+nm+". Reloading in "+cd+"…"; },1000);
}
else if(tries>=12){ clearInterval(iv); $(el).textContent="Still on this firmware — switch failed. Retry."; }
}).catch(function(){ down=true; if(tries>=16){ clearInterval(iv); $(el).textContent="Device did not come back — check serial."; } });
},1500);
}
function doSwitch(el){
$(el).textContent="Switching...";
sigNow(function(sig0,up0){
fetch("/switch",{method:"POST"}).then(function(r){ return r.text().then(function(t){ return {st:r.status,t:t}; }); }).catch(function(){ return {st:0,t:""}; }).then(function(res){
if(res.st===403){ $(el).textContent="Switch refused - locked. Unlock first."; return; }
if(res.st>=400){ var m="Switch failed (HTTP "+res.st+")."; try{ m=JSON.parse(res.t).error||m; }catch(e){} $(el).textContent=m; return; }
$(el).textContent="Switch sent - waiting...";
verdict(el,sig0,up0);
});
});
}
$("swbtn").onclick=function(){
if(!confirm("Switch to other slot? This firmware stays as the way back.")) return;
withEscrow().then(function(ok){
if(!ok){ $("swmsg").textContent="WiFi creds needed so other firmware can return online."; return; }
doSwitch("swmsg");
});
};
$('upbtn').onclick=function(){
const f=$('upfile').files[0];
if(!f){ $('upmsg').textContent='Choose .bin.'; return; }
if(!/-app\.bin$/.test(f.name) && !confirm('Not -app.bin. Upload anyway?')) return;
const fd=new FormData(); fd.append('firmware',f,f.name);
const xhr=new XMLHttpRequest();
xhr.open('POST','/update');
$('upbarwrap').style.display=''; $('upbtn').disabled=true; $('upmsg').textContent='Uploading...';
xhr.upload.onprogress=function(e){ if(e.lengthComputable){ $('upbar').style.width=Math.round(e.loaded/e.total*100)+'%'; } };
xhr.onload=function(){
$('upbtn').disabled=false;
if(xhr.status===200){ $('upmsg').textContent='Verified - rebooting.'; $('upbar').style.width='100%'; }
else { let m='Update failed ('+xhr.status+').'; try{ m+=' '+JSON.parse(xhr.responseText).error; }catch(_){} $('upmsg').textContent=m; }
};
xhr.onerror=function(){ $('upbtn').disabled=false; $('upmsg').textContent='Upload interrupted.'; };
xhr.send(fd);
};
$("revbtn").onclick=function(){
if(!confirm("Reboot into other slot?")) return;
$("revmsg").textContent="Switching slots…";
sigNow(function(sig0,up0){
fetch("/revert",{method:"POST"}).then(function(r){ return r.text().then(function(t){ return {st:r.status,t:t}; }); }).catch(function(){ return {st:0,t:""}; }).then(function(res){
if(res.st>=400){ var m="Revert failed (HTTP "+res.st+")."; try{ m=JSON.parse(res.t).error||m; }catch(e){} $("revmsg").textContent=m; return; }
$("revmsg").textContent="Switch sent — waiting…";
verdict("revmsg",sig0,up0);
});
});
};
(function(){
const term=$('term'), grip=$('termgrip');
if(!term||!grip) return;
const saved=parseInt(localStorage.getItem('termh')||'',10);
if(saved>=140&&saved<=900) term.style.height=saved+'px';
let drag=null;
grip.addEventListener('pointerdown',e=>{ drag={y:e.clientY,h:term.offsetHeight}; try{ grip.setPointerCapture(e.pointerId); }catch(_){} e.preventDefault(); });
grip.addEventListener('pointermove',e=>{ if(!drag) return; let nh=drag.h+(e.clientY-drag.y); nh=Math.max(140,Math.min(900,nh)); term.style.height=nh+'px'; });
grip.addEventListener('pointerup',()=>{ if(!drag) return; drag=null; localStorage.setItem('termh',String(term.offsetHeight)); });
})();
</script>
</body></html>
)MPAGE";

static void handleRoot()
{
  webServer.send_P(200, "text/html; charset=utf-8", kPage);
}

static void handleLog()
{
  String out;
  out.reserve(6144);
  uint32_t count = logSeq < LOG_LINES ? logSeq : LOG_LINES;
  for (uint32_t i = 0; i < count; i++) {
    uint8_t idx = (uint8_t)((logHead + LOG_LINES - count + i) % LOG_LINES);
    out += logRing[idx];
    out += '\n';
  }
  webServer.send(200, "text/plain; charset=utf-8", out);
}

static void wifiBegin()
{
  if (wifiSsid.length() == 0)
    return;
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("meshtoy");
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  lastWifiTryMs = millis();
}

static void wifiService()
{
  if (wifiSsid.length() == 0)
    return;
  if (WiFi.status() == WL_CONNECTED) {
    if (!webRunning) {
      if (!webRoutesSet) {
        webServer.on("/", handleRoot);
        webServer.on("/json", handleJson);
        webServer.on("/log", handleLog);
        webServer.on("/noise", handleNoise);
        webServer.on("/update", HTTP_POST, handleUpdateDone,
                     handleUpdateUpload);
        webServer.on("/revert", HTTP_POST, handleRevert);
        webServer.on("/escrow", HTTP_POST, handleEscrow);
        webServer.on("/flash", handleFlashPage);
        webServer.on("/flash-upload", HTTP_POST, handleFlashUploadDone,
                     handleFlashUploadData);
        webServer.on("/switch", HTTP_POST, handleSwitch);
        webServer.on("/toys", handleToys);
        webServer.on("/toys-refresh", HTTP_POST, handleToysRefresh);
        webServer.on("/toy-download", HTTP_POST, handleToyDownload);
        webServer.on("/unlock", HTTP_POST, handleUnlock);
        webServer.on("/lock", HTTP_POST, handleLock);
        webServer.on("/settings", HTTP_POST, handleSettings);
        webServer.on("/fwd", HTTP_POST, handleFwd);
        webServer.on("/send", HTTP_POST, handleSend);
        {
          const char *hdrs[] = {"Cookie"};
          webServer.collectHeaders(hdrs, 1);
        }
        webRoutesSet = true;
      }
      webServer.begin();
      setenv("TZ", "CST6CDT,M3.2.0/2,M11.1.0/2", 1);
      tzset();
      configTime(0, 0, "pool.ntp.org", "time.nist.gov");
      MDNS.begin("meshtoy");
      webRunning = true;
      escrowMirrorOnce();
      Serial.print(F("WiFi: http://"));
      Serial.print(WiFi.localIP());
      Serial.println(F("/"));
    }
    webServer.handleClient();
  } else {
    webRunning = false;
    if (millis() - lastWifiTryMs > 30000) {
      Serial.println(F("WiFi reconnecting"));
      WiFi.disconnect();
      WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
      lastWifiTryMs = millis();
    }
  }
}

// Idle-channel RSSI sampling, ~every 10 s per listening radio.
// getRSSI(false, true) reads the instantaneous channel RSSI while
// leaving the radio in RX (the skipReceive form — the plain form
// would drop the radio to standby afterwards). Smoothed with an
// EMA; a sample taken during a neighbour's packet just blips the
// average, which is fine for a floor estimate. 0 means the read
// failed and is ignored (a real floor is never 0 dBm).

// ---- Noise floor history (rev 0.8.0) ----------------------------------
// One sample per minute per radio into a 24 h ring buffer (1,440
// int8 slots each, -128 = no sample). RAM-only: a reboot restarts
// the graph; Home Assistant keeps the long-term record via MQTT.
#define NF_HIST_N 1440
static int8_t nfHist1[NF_HIST_N], nfHist2[NF_HIST_N];
static uint16_t nfHistHead = 0;
static uint16_t nfHistCount = 0;
static uint32_t lastNfHistMs = 0;

static void nfHistPush()
{
  nfHist1[nfHistHead] = noiseFloor1 == 0.0f ? (int8_t)-128 : (int8_t)lroundf(noiseFloor1);
  nfHist2[nfHistHead] = noiseFloor2 == 0.0f ? (int8_t)-128 : (int8_t)lroundf(noiseFloor2);
  nfHistHead = (nfHistHead + 1) % NF_HIST_N;
  if (nfHistCount < NF_HIST_N)
    nfHistCount++;
}

// ---- OTA firmware update (rev 0.9.0) ----------------------------------
// The partition table has two app slots (app0/app1) + otadata: a web
// upload writes the idle slot, the image is verified, and the
// bootloader switches on reboot. NVS is never touched, so WiFi /
// MQTT / presets all survive an update. Both the upload and the
// revert are gated by the settings code. The serial cable stays
// the recovery path of last resort.
static const esp_partition_t *otherAppPartition()
{
  return esp_ota_get_next_update_partition(NULL);
}

static bool otherSlotValid()
{
  const esp_partition_t *part = otherAppPartition();
  if (!part)
    return false;
  esp_app_desc_t desc;
  return esp_ota_get_partition_description(part, &desc) == ESP_OK;
}

static bool otaError = false;


// ===================== protocol switch (partner firmware) =============
// A standalone app image is self-delimiting: walk the segment table
// and confirm the computed length matches the image size. A factory
// image fails (its first image is the ~40 KB bootloader). Reading
// back from a flash partition - used to verify a direct-to-slot
// download after Update.end().
static bool partitionImageOk(const esp_partition_t *part, uint32_t imgSize)
{
  if (!part || imgSize < 64 || imgSize > part->size) return false;
  uint8_t hdr[24];
  if (esp_partition_read(part, 0, hdr, sizeof(hdr)) != ESP_OK) return false;
  if (hdr[0] != 0xE9) return false;
  int segs = hdr[1];
  if (segs < 1 || segs > 32) return false;
  uint32_t len = 24, off = 24;
  for (int i = 0; i < segs; i++) {
    uint8_t sh[8];
    if (esp_partition_read(part, off, sh, sizeof(sh)) != ESP_OK) return false;
    uint32_t slen = sh[4] | (sh[5] << 8) | (sh[6] << 16) | ((uint32_t)sh[7] << 24);
    len += 8 + slen;
    if (len > imgSize) return false;
    off += 8 + slen;
  }
  len += 1;
  len = (len + 15) & ~15u;
  if (hdr[23]) len += 32;
  return imgSize >= len && imgSize - len <= 64;
}

// Incremental version of the same segment walk, fed chunk by chunk -
// used by the /flash upload so the image structure is fully validated
// BEFORE Update.end() commits the slot.
struct ImgWalk {
  uint8_t hdr[24];
  size_t hdrHave = 0;
  int segsLeft = -1;
  uint8_t sh[8];
  size_t shHave = 0;
  uint32_t segLeft = 0;
  uint32_t computed = 0;
  bool hashAppended = false;
  bool bad = false;

  void feed(const uint8_t *p, size_t n)
  {
    while (n > 0 && !bad) {
      if (segsLeft < 0) {
        size_t take = sizeof(hdr) - hdrHave;
        if (take > n) take = n;
        memcpy(hdr + hdrHave, p, take);
        hdrHave += take; p += take; n -= take;
        if (hdrHave == sizeof(hdr)) {
          if (hdr[0] != 0xE9 || hdr[1] < 1 || hdr[1] > 32) { bad = true; return; }
          segsLeft = hdr[1];
          hashAppended = hdr[23] != 0;
          computed = sizeof(hdr);
        }
      } else if (segLeft > 0) {
        size_t take = segLeft;
        if (take > n) take = n;
        segLeft -= (uint32_t)take; p += take; n -= take;
      } else if (segsLeft > 0) {
        size_t take = sizeof(sh) - shHave;
        if (take > n) take = n;
        memcpy(sh + shHave, p, take);
        shHave += take; p += take; n -= take;
        if (shHave == sizeof(sh)) {
          segLeft = sh[4] | (sh[5] << 8) | (sh[6] << 16) | ((uint32_t)sh[7] << 24);
          computed += 8 + segLeft;
          if (computed > 1310720) { bad = true; return; }
          segsLeft--;
          shHave = 0;
        }
      } else {
        return;
      }
    }
  }

  bool valid(uint32_t received) const
  {
    if (bad || segsLeft != 0 || segLeft != 0 || shHave != 0) return false;
    uint32_t len = computed + 1;
    len = (len + 15) & ~15u;
    if (hashAppended) len += 32;
    return received >= len && received - len <= 64;
  }
};

// Update.end() points the boot config at the freshly written slot.
// Installs here are two-step by design (write, then Switch), so put
// the boot config back on the running firmware right away; /switch
// flips it again when the user asks.
static void restoreBootToRunning()
{
  const esp_partition_t *run = esp_ota_get_running_partition();
  if (run) esp_ota_set_boot_partition(run);
}

// The two Multipass firmwares share this board and partition table.
// Each image carries a marker string ("multipass-proto:<name>
// rev:<rev>"). The idle app slot and the on-board SPIFFS store are
// scanned for the PARTNER's marker, so the dashboard can offer a
// one-tap protocol switch - fully offline: the partner either already
// sits in the other slot (a boot flip) or in the SPIFFS store at
// /partner.bin (flash + boot). A normal update that overwrites the
// partner's slot is healed from the store.
static const char kProtoMarker[] = "multipass-proto:meshtastic rev:" FW_REV;
static const char kPartnerPrefix[] = "multipass-proto:meshcore rev:";
#define PARTNER_FILE "/partner.bin"
#define PARTNER_TMP "/partner.tmp"

static bool scanPartitionMarker(const esp_partition_t *part, String &revOut)
{
  const size_t mlen = strlen(kPartnerPrefix);
  const size_t CH = 4096, KEEP = 64;
  static uint8_t buf[4096 + 64];
  size_t overlap = 0;
  for (uint32_t off = 0; off < part->size; off += CH) {
    size_t want = part->size - off;
    if (want > CH) want = CH;
    if (esp_partition_read(part, off, buf + overlap, want) != ESP_OK)
      return false;
    size_t total = overlap + want;
    size_t limit = (off + want >= part->size) ? total : (total > KEEP ? total - KEEP : 0);
    for (size_t i = 0; i + mlen <= limit; i++) {
      if (memcmp(buf + i, kPartnerPrefix, mlen) == 0) {
        char v[20];
        size_t n = 0;
        for (size_t k = i + mlen; k < total && n < 19; k++) {
          char c = (char)buf[k];
          if ((c >= '0' && c <= '9') || c == '.') v[n++] = c; else break;
        }
        v[n] = 0;
        if (n > 0 && strchr(v, '.')) { revOut = v; return true; }
      }
    }
    overlap = total > KEEP ? KEEP : total;
    memmove(buf, buf + total - overlap, overlap);
  }
  return false;
}

static bool scanFileMarker(File &f, String &revOut)
{
  const size_t mlen = strlen(kPartnerPrefix);
  const size_t CH = 4096, KEEP = 64;
  static uint8_t buf[4096 + 64];
  size_t overlap = 0;
  uint32_t fsize = f.size();
  f.seek(0);
  while (f.position() < fsize) {
    size_t want = fsize - f.position();
    if (want > CH) want = CH;
    size_t got = f.read(buf + overlap, want);
    if (got == 0) return false;
    size_t total = overlap + got;
    size_t limit = (f.position() >= fsize) ? total : (total > KEEP ? total - KEEP : 0);
    for (size_t i = 0; i + mlen <= limit; i++) {
      if (memcmp(buf + i, kPartnerPrefix, mlen) == 0) {
        char v[20];
        size_t n = 0;
        for (size_t k = i + mlen; k < total && n < 19; k++) {
          char c = (char)buf[k];
          if ((c >= '0' && c <= '9') || c == '.') v[n++] = c; else break;
        }
        v[n] = 0;
        if (n > 0 && strchr(v, '.')) { revOut = v; return true; }
      }
    }
    overlap = total > KEEP ? KEEP : total;
    memmove(buf, buf + total - overlap, overlap);
  }
  return false;
}

// A standalone app image is self-delimiting: walk the segment table
// and confirm the computed length matches the file size. A factory
// image fails (its first image is the ~40 KB bootloader), which keeps
// factory bins out of the partner store.
static bool fileImageOk(File &f, uint32_t fileSize)
{
  if (fileSize < 64 || fileSize > 1300000) return false;
  f.seek(0);
  uint8_t hdr[24];
  if (f.read(hdr, 24) != 24 || hdr[0] != 0xE9) return false;
  int segs = hdr[1];
  if (segs < 1 || segs > 32) return false;
  uint32_t len = 24;
  for (int i = 0; i < segs; i++) {
    uint8_t sh[8];
    if (f.read(sh, 8) != 8) return false;
    uint32_t slen = sh[4] | (sh[5] << 8) | (sh[6] << 16) | ((uint32_t)sh[7] << 24);
    len += 8 + slen;
    if (len > fileSize) return false;
    if (!f.seek(f.position() + slen)) return false;
  }
  len += 1;
  len = (len + 15) & ~15u;
  if (hdr[23]) len += 32;
  return fileSize >= len && fileSize - len <= 64;
}

static uint32_t pScanMs = 0;
static void partnerScan(bool force)
{
  if (!force && pScanMs && millis() - pScanMs < 30000) return;
  pScanMs = millis();
  pSlotPartner = false;
  pStored = false;
  pStoredSize = 0;
  pSlotRev = "";
  pStoredRev = "";
  const esp_partition_t *other = otherAppPartition();
  if (other && otherSlotValid())
    pSlotPartner = scanPartitionMarker(other, pSlotRev);
  if (SPIFFS.exists(PARTNER_FILE)) {
    File f = SPIFFS.open(PARTNER_FILE, "r");
    if (f) {
      pStoredSize = f.size();
      pStored = scanFileMarker(f, pStoredRev);
      if (!pStored) { f.seek(0); pStored = scanFileFor(f, "meshtoy:", pStoredRev); }
      f.close();
    }
  }
}

static void handleSwitch()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  partnerScan(true);
  const esp_partition_t *other = otherAppPartition();
  if (other && pSlotPartner) {
    if (esp_ota_set_boot_partition(other) == ESP_OK) {
      webServer.send(200, "application/json", "{\"ok\":true}");
      rebootDueMs = millis() + 1200;
    } else {
      webServer.send(500, "application/json", "{\"error\":\"boot flip failed\"}");
    }
    return;
  }
  if (other && otherSlotValid()) {
    if (esp_ota_set_boot_partition(other) == ESP_OK) {
      webServer.send(200, "application/json", "{\"ok\":true}");
      rebootDueMs = millis() + 1200;
    } else {
      webServer.send(500, "application/json", "{\"error\":\"boot flip failed\"}");
    }
    return;
  }
  webServer.send(400, "application/json",
                 "{\"error\":\"no partner firmware in other slot\"}");
}


// ---- MeshToys marketplace client (MeshToys SPEC v0.1, section 6) -------
// Browses the toys.json catalog from the MeshToys repo and downloads
// a toy DIRECTLY into the idle app slot (rev 0.12.0, the MeshToys
// direct-slot model the toys already use): size + SHA-256 are checked
// before the slot commits, the written slot is read back for the
// structure walk and identity marker, and the boot config is restored
// to the running firmware - Switch performs the real flip.
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "mbedtls/sha256.h"

static const char kToyId[] = "multipass-meshtastic";
static const char kManifestUrl[] =
    "https://raw.githubusercontent.com/chadodes/MeshToys/main/toys.json";
static const char kProfileName[] = "tlora-dual-1280";
#define MAX_TOYS 12
#define TOY_TMP_FILE "/toy.tmp"
#define MANIFEST_FILE "/toys.json"

static String jsonEscape(const String &s)
{
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if (c == '\n') o += "\\n";
    else if (c >= 0x20) o += c;
  }
  return o;
}

struct ToyEntry {
  String id, name, desc, version, url, sha, marker;
  uint32_t size = 0;
  bool base = false;
};
static ToyEntry gToys[MAX_TOYS];
static int gToyCount = -1;  // -1 = not parsed yet
static String gManifestError;
static String gManifestUpdated;
static String gSlotRev[MAX_TOYS];
static String gStoreToyId, gStoreToyRev;
static uint32_t gToyScanMs = 0;

static bool scanPartitionFor(const esp_partition_t *part, const String &prefix,
                             String &revOut)
{
  const size_t mlen = prefix.length();
  const size_t CH = 4096, KEEP = 64;
  static uint8_t buf[4096 + 64];
  size_t overlap = 0;
  for (uint32_t off = 0; off < part->size; off += CH) {
    size_t want = part->size - off;
    if (want > CH) want = CH;
    if (esp_partition_read(part, off, buf + overlap, want) != ESP_OK)
      return false;
    size_t total = overlap + want;
    size_t limit = (off + want >= part->size) ? total : (total > KEEP ? total - KEEP : 0);
    for (size_t i = 0; i + mlen <= limit; i++) {
      if (memcmp(buf + i, prefix.c_str(), mlen) == 0) {
        char v[20];
        size_t n = 0;
        for (size_t k = i + mlen; k < total && n < 19; k++) {
          char c = (char)buf[k];
          if ((c >= '0' && c <= '9') || c == '.') v[n++] = c; else break;
        }
        v[n] = 0;
        if (n > 0 && strchr(v, '.')) { revOut = v; return true; }
      }
    }
    overlap = total > KEEP ? KEEP : total;
    memmove(buf, buf + total - overlap, overlap);
  }
  return false;
}

static bool scanFileFor(File &f, const String &prefix, String &revOut)
{
  const size_t mlen = prefix.length();
  const size_t CH = 4096, KEEP = 64;
  static uint8_t buf[4096 + 64];
  size_t overlap = 0;
  uint32_t fsize = f.size();
  f.seek(0);
  while (f.position() < fsize) {
    size_t want = fsize - f.position();
    if (want > CH) want = CH;
    size_t got = f.read(buf + overlap, want);
    if (got == 0) return false;
    size_t total = overlap + got;
    size_t limit = (f.position() >= fsize) ? total : (total > KEEP ? total - KEEP : 0);
    for (size_t i = 0; i + mlen <= limit; i++) {
      if (memcmp(buf + i, prefix.c_str(), mlen) == 0) {
        char v[20];
        size_t n = 0;
        for (size_t k = i + mlen; k < total && n < 19; k++) {
          char c = (char)buf[k];
          if ((c >= '0' && c <= '9') || c == '.') v[n++] = c; else break;
        }
        v[n] = 0;
        if (n > 0 && strchr(v, '.')) { revOut = v; return true; }
      }
    }
    overlap = total > KEEP ? KEEP : total;
    memmove(buf, buf + total - overlap, overlap);
  }
  return false;
}

static int verCmp(const String &a, const String &b)
{
  int pa[4] = {0, 0, 0, 0}, pb[4] = {0, 0, 0, 0};
  int n = 0;
  for (size_t i = 0; i <= a.length() && n < 4; i++) {
    if (i == a.length() || a[i] == '.') n++;
    else if (a[i] >= '0' && a[i] <= '9') pa[n] = pa[n] * 10 + (a[i] - '0');
  }
  n = 0;
  for (size_t i = 0; i <= b.length() && n < 4; i++) {
    if (i == b.length() || b[i] == '.') n++;
    else if (b[i] >= '0' && b[i] <= '9') pb[n] = pb[n] * 10 + (b[i] - '0');
  }
  for (int i = 0; i < 4; i++)
    if (pa[i] != pb[i]) return pa[i] > pb[i] ? 1 : -1;
  return 0;
}

static String jsonStr(const String &obj, const char *key)
{
  String pat = String("\"") + key + "\"";
  int p = obj.indexOf(pat);
  if (p < 0) return "";
  int c = obj.indexOf(':', p + pat.length());
  if (c < 0) return "";
  int q1 = obj.indexOf('"', c);
  if (q1 < 0) return "";
  int q2 = obj.indexOf('"', q1 + 1);
  if (q2 < 0) return "";
  return obj.substring(q1 + 1, q2);
}

static long jsonInt(const String &obj, const char *key)
{
  String pat = String("\"") + key + "\"";
  int p = obj.indexOf(pat);
  if (p < 0) return 0;
  int c = obj.indexOf(':', p + pat.length());
  if (c < 0) return 0;
  size_t i = c + 1;
  while (i < obj.length() && obj[i] == ' ') i++;
  long v = 0;
  while (i < obj.length() && obj[i] >= '0' && obj[i] <= '9') {
    v = v * 10 + (obj[i] - '0');
    i++;
  }
  return v;
}

static bool parseManifest()
{
  gToyCount = 0;
  gManifestError = "";
  File f = SPIFFS.open(MANIFEST_FILE, "r");
  if (!f) {
    gManifestError = "no catalog - Refresh needs internet";
    return false;
  }
  String s = f.readString();
  f.close();
  if (s.indexOf("\"schema\":1") < 0 && s.indexOf("\"schema\": 1") < 0) {
    gManifestError = "unsupported catalog schema";
    return false;
  }
  if (s.indexOf(kProfileName) < 0) {
    gManifestError = "catalog: wrong partition profile";
    return false;
  }
  gManifestUpdated = jsonStr(s, "updated");
  int pos = s.indexOf("\"toys\"");
  if (pos < 0) {
    gManifestError = "catalog has no toys list";
    return false;
  }
  int i = pos;
  while (gToyCount < MAX_TOYS) {
    int open = s.indexOf('{', i);
    if (open < 0) break;
    int depth = 0, close = -1;
    for (int k = open; k < (int)s.length(); k++) {
      if (s[k] == '{') depth++;
      else if (s[k] == '}' && --depth == 0) { close = k; break; }
    }
    if (close < 0) break;
    String obj = s.substring(open, close + 1);
    ToyEntry &t = gToys[gToyCount];
    t.id = jsonStr(obj, "id");
    t.name = jsonStr(obj, "name");
    t.desc = jsonStr(obj, "description");
    t.version = jsonStr(obj, "version");
    t.url = jsonStr(obj, "url");
    t.sha = jsonStr(obj, "sha256");
    t.marker = jsonStr(obj, "marker");
    t.size = (uint32_t)jsonInt(obj, "size");
    t.base = obj.indexOf("\"base\":true") >= 0 || obj.indexOf("\"base\": true") >= 0;
    if (t.id.length() && t.url.length() && t.marker.length()) gToyCount++;
    i = close + 1;
  }
  if (!gToyCount) gManifestError = "catalog lists no usable toys";
  return gToyCount > 0;
}

static void toysScan(bool force)
{
  if (!force && gToyScanMs && (int32_t)(millis() - gToyScanMs) < 30000) return;
  gToyScanMs = millis();
  const esp_partition_t *other = otherAppPartition();
  for (int i = 0; i < gToyCount; i++) {
    gSlotRev[i] = "";
    if (other && gToys[i].marker.length())
      scanPartitionFor(other, gToys[i].marker + " rev:", gSlotRev[i]);
  }
  gStoreToyId = "";
  gStoreToyRev = "";
  File f = SPIFFS.open(PARTNER_FILE, "r");
  if (f) {
    for (int i = 0; i < gToyCount; i++) {
      f.seek(0);
      String r;
      if (scanFileFor(f, gToys[i].marker + " rev:", r)) {
        gStoreToyId = gToys[i].id;
        gStoreToyRev = r;
        break;
      }
    }
    f.close();
  }
}

enum DlState : uint8_t { DL_IDLE, DL_START, DL_STREAM, DL_DONE, DL_ERROR };
static DlState gDlState = DL_IDLE;
static String gDlId, gDlError;
static uint32_t gDlReceived = 0, gDlTotal = 0, gDlLastMs = 0;
static ToyEntry *gDlToy = nullptr;
static WiFiClientSecure gDlSec;
static HTTPClient gDlHttp;
static WiFiClient *gDlStream = nullptr;
static mbedtls_sha256_context gDlSha;

// ---- credential escrow endpoint (SPEC 6.7, session required) --------------
static void handleEscrow()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  String ssid = webServer.arg("ssid");
  String pass = webServer.arg("pass");
  if (!ssid.length()) {
    webServer.send(400, "application/json", "{\"error\":\"ssid required\"}");
    return;
  }
  escrowWrite(ssid, pass);
  webServer.send(200, "application/json", "{\"ok\":true}");
}

// ---- /flash: manual OTA back door (SPEC 6.8, PIN-gated) ---------------------
static bool gUpOk = false;
static String gUpError;
static uint32_t gUpReceived = 0;
static ImgWalk gUpWalk;
static bool gUpActive = false;

static void flashAbort(const String &why)
{
  if (Update.isRunning()) Update.abort();
  gUpActive = false;
  if (!gUpError.length()) gUpError = why;
}

static void handleFlashUploadData()
{
  HTTPUpload &up = webServer.upload();
  if (up.status == UPLOAD_FILE_START) {
    gUpOk = false;
    gUpError = "";
    gUpReceived = 0;
    gUpWalk = ImgWalk();
    gUpActive = false;
    if (!settingsAuthed()) {
      gUpError = "locked - unlock Settings first";
      return;
    }
    if (gDlState == DL_START || gDlState == DL_STREAM) {
      gUpError = "marketplace download running";
      return;
    }
    const esp_partition_t *other = otherAppPartition();
    const esp_partition_t *upd = esp_ota_get_next_update_partition(nullptr);
    if (!other || !upd || upd != other) {
      gUpError = "no idle slot";
      return;
    }
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      gUpError = "cannot start slot write";
      return;
    }
    gUpActive = true;
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (!gUpActive) return;
    const esp_partition_t *other = otherAppPartition();
    if (gUpReceived == 0 && up.currentSize > 0 && up.buf[0] != 0xE9) {
      flashAbort("not an ESP32 app image (bad magic byte)");
      return;
    }
    if (!other || gUpReceived + up.currentSize > other->size) {
      flashAbort("image is larger than the idle slot");
      return;
    }
    gUpWalk.feed(up.buf, up.currentSize);
    if (gUpWalk.bad) {
      flashAbort("image structure invalid");
      return;
    }
    if (Update.write(up.buf, up.currentSize) != up.currentSize) {
      flashAbort("slot write failed");
      return;
    }
    gUpReceived += up.currentSize;
  } else if (up.status == UPLOAD_FILE_END) {
    if (!gUpActive) return;
    gUpActive = false;
    if (!gUpWalk.valid(gUpReceived)) {
      flashAbort("image structure invalid");
      return;
    }
    if (!Update.end(true)) {
      restoreBootToRunning();
      gUpError = "slot commit failed";
      return;
    }
    restoreBootToRunning();  // booting it is /switch's job, not the upload's
    gUpOk = true;
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    flashAbort("upload aborted");
  }
}

static String flashPageHead()
{
  return String(
      "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
      "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
      "<title>Manual flash - MeshToys</title><style>"
      "body{margin:0;font-family:system-ui,sans-serif;background:#0A1120;color:#E8EEF7}"
      ".w{max-width:640px;margin:0 auto;padding:18px 14px}"
      ".c{background:#101A30;border:1px solid #24457F;border-radius:14px;padding:14px 16px}"
      "p{color:#8FA3C8;line-height:1.55}"
      ".btn{background:#A9D92B;color:#0A1120;border:0;font-weight:800;padding:8px 16px;border-radius:8px;cursor:pointer}"
      "a{color:#2BB7C6}</style></head><body><div class=\"w\">");
}

static void handleFlashPage()
{
  if (!settingsAuthed()) {
    String h = flashPageHead();
    h += "<section class=\"c\"><h2 style=\"margin-top:0\">Locked</h2>"
         "<p>Unlock Settings on the <a href=\"/\">main page</a> "
         "</p></section></div></body></html>";
    webServer.send(403, "text/html", h);
    return;
  }
  const esp_partition_t *other = otherAppPartition();
  String slot = other ? String(other->label) : String("?");
  String kb = other ? String(other->size / 1024) : String("0");
  String h = flashPageHead();
  h += "<section class=\"c\"><h2 style=\"margin-top:0\">Manual flash</h2>"
       "<p>Writes the file <b>directly into the idle slot (" +
       slot + ", " + kb +
       " KB)</b>, bypassing marketplace checks. "
       "Boot it with Switch on the "
       "<a href=\"/\">main page</a>.</p>"
       "<form method=\"POST\" action=\"/flash-upload\" enctype=\"multipart/form-data\">"
       "<p><input type=\"file\" name=\"firmware\" accept=\".bin\"></p>"
       "<p><button class=\"btn\" type=\"submit\">Upload &amp; write</button></p>"
       "</form></section></div></body></html>";
  webServer.send(200, "text/html", h);
}

static void handleFlashUploadDone()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  const esp_partition_t *other = otherAppPartition();
  String slot = other ? String(other->label) : String("?");
  String h = flashPageHead();
  if (gUpOk) {
    h += "<section class=\"c\"><h2 style=\"margin-top:0\">Written to " + slot +
         "</h2><p>" + String(gUpReceived) +
         " bytes written to the idle slot, structure-checked. Boot with "
         "Switch on the <a href=\"/\">main page</a>.</p></section>";
  } else {
    h += "<section class=\"c\"><h2 style=\"margin-top:0\">Flash failed</h2><p>" +
         jsonEscape(gUpError.length() ? gUpError : String("no file received")) +
         ". Running firmware untouched.</p>"
         "<p><a href=\"/flash\">Try again</a></p></section>";
  }
  h += "</div></body></html>";
  webServer.send(200, "text/html", h);
}


static void dlFail(const String &why)
{
  if (gDlState == DL_STREAM) {
    mbedtls_sha256_free(&gDlSha);
    if (Update.isRunning()) Update.abort();
  }
  gDlError = why;
  gDlState = DL_ERROR;
  gDlHttp.end();
  gDlStream = nullptr;
}

static void dlFinish()
{
  gDlHttp.end();
  gDlStream = nullptr;
  unsigned char digest[32];
  mbedtls_sha256_finish(&gDlSha, digest);
  mbedtls_sha256_free(&gDlSha);
  char hex[65];
  for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", digest[i]);
  hex[64] = 0;
  String why;
  if (gDlReceived != gDlToy->size) why = "size mismatch";
  else if (gDlToy->sha != hex) why = "SHA-256 mismatch";
  if (why.length()) {  // never commit a slot write that failed checks
    if (Update.isRunning()) Update.abort();
    gDlState = DL_ERROR;
    gDlError = why;
    return;
  }
  if (!Update.end(true)) {
    restoreBootToRunning();
    gDlState = DL_ERROR;
    gDlError = "slot commit failed";
    return;
  }
  restoreBootToRunning();  // Update.end() armed the new slot; Switch decides
  const esp_partition_t *other = otherAppPartition();
  String rev;
  if (!partitionImageOk(other, gDlToy->size)) why = "image structure invalid";
  else if (!scanPartitionFor(other, gDlToy->marker + " rev:", rev) ||
           rev != gDlToy->version)
    why = "identity marker mismatch";
  if (why.length()) {
    gDlState = DL_ERROR;
    gDlError = why;
    return;
  }
  partnerScan(true);
  gToyScanMs = 0;
  toysScan(true);
  gDlState = DL_DONE;
}


static void dlService()
{
  if (gDlState == DL_START) {
    if (!gDlToy) {
      gDlState = DL_ERROR;
      gDlError = "internal error";
      return;
    }
    gDlSec.setInsecure();
    if (!gDlHttp.begin(gDlSec, gDlToy->url)) {
      gDlState = DL_ERROR;
      gDlError = "bad download URL";
      return;
    }
    gDlHttp.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    gDlHttp.addHeader("User-Agent", "MeshToys-Base/1.0");
    int code = gDlHttp.GET();
    if (code != 200) {
      gDlHttp.end();
      gDlState = DL_ERROR;
      gDlError = "HTTP " + String(code);
      return;
    }
    int len = gDlHttp.getSize();
    if (len > 0 && (uint32_t)len != gDlToy->size) {
      gDlHttp.end();
      gDlState = DL_ERROR;
      gDlError = "size mismatch";
      return;
    }
    gDlTotal = gDlToy->size;
    gDlStream = gDlHttp.getStreamPtr();
    const esp_partition_t *other = otherAppPartition();
    const esp_partition_t *upd = esp_ota_get_next_update_partition(nullptr);
    if (!other || !upd || upd != other || gDlToy->size > other->size) {
      gDlHttp.end();
      gDlState = DL_ERROR;
      gDlError = "no idle slot";
      return;
    }
    if (!Update.begin(gDlToy->size, U_FLASH)) {
      gDlHttp.end();
      gDlState = DL_ERROR;
      gDlError = "cannot start slot write";
      return;
    }
    mbedtls_sha256_init(&gDlSha);
    mbedtls_sha256_starts(&gDlSha, 0);
    gDlReceived = 0;
    gDlLastMs = millis();
    gDlState = DL_STREAM;
    return;
  }
  if (gDlState == DL_STREAM) {
    static uint8_t buf[2048];
    int avail = gDlStream ? gDlStream->available() : 0;
    if (avail > 0) {
      int want = avail > (int)sizeof(buf) ? (int)sizeof(buf) : avail;
      int n = gDlStream->read(buf, want);
      if (n > 0) {
        if (Update.write(buf, (size_t)n) != (size_t)n) {
          dlFail("slot write failed");
          return;
        }
        mbedtls_sha256_update(&gDlSha, buf, n);
        gDlReceived += n;
        gDlLastMs = millis();
      }
    }
    if (gDlReceived >= gDlToy->size) {
      dlFinish();
      return;
    }
    if ((int32_t)(millis() - gDlLastMs) > 20000) {
      dlFail("download stalled");
      return;
    }
    if (!gDlHttp.connected() && (!gDlStream || gDlStream->available() <= 0))
      dlFail("connection lost");
  }
}

static void handleToys()
{
  if (gToyCount < 0) parseManifest();
  toysScan(false);
  String j = "{\"ok\":true";
  if (gManifestError.length())
    j += ",\"error\":\"" + jsonEscape(gManifestError) + "\"";
  j += ",\"updated\":\"" + jsonEscape(gManifestUpdated) + "\"";
  j += ",\"fetched\":";
  j += SPIFFS.exists(MANIFEST_FILE) ? "true" : "false";
  j += ",\"download\":{\"state\":\"";
  switch (gDlState) {
    case DL_START: j += "start"; break;
    case DL_STREAM: j += "stream"; break;
    case DL_DONE: j += "done"; break;
    case DL_ERROR: j += "error"; break;
    default: j += "idle";
  }
  j += "\",\"id\":\"" + jsonEscape(gDlId) + "\",\"received\":" + String(gDlReceived) +
       ",\"total\":" + String(gDlTotal) + ",\"error\":\"" + jsonEscape(gDlError) + "\"}";
  j += ",\"store\":{\"toy\":\"" + jsonEscape(gStoreToyId) + "\",\"rev\":\"" +
       jsonEscape(gStoreToyRev) + "\"}";
  j += ",\"toys\":[";
  for (int i = 0; i < gToyCount; i++) {
    ToyEntry &t = gToys[i];
    if (i) j += ",";
    j += "{\"id\":\"" + jsonEscape(t.id) + "\",\"name\":\"" + jsonEscape(t.name) +
         "\",\"desc\":\"" + jsonEscape(t.desc) + "\",\"version\":\"" + t.version +
         "\",\"size\":" + String(t.size) + ",\"base\":" + (t.base ? "true" : "false");
    String st = "none";
    if (t.id == kToyId) st = "running";
    else if (gSlotRev[i].length()) st = "installed";
    j += ",\"status\":\"" + st + "\",\"installedRev\":\"" + gSlotRev[i] + "\"";
    j += ",\"staged\":";
    j += (gStoreToyId == t.id) ? "true" : "false";
    j += ",\"update\":";
    bool upd = false;
    if (t.id == kToyId) upd = verCmp(t.version, FW_REV) > 0;
    else if (gSlotRev[i].length()) upd = verCmp(t.version, gSlotRev[i]) > 0;
    j += upd ? "true" : "false";
    j += "}";
  }
  j += "]}";
  webServer.send(200, "application/json", j);
}

static void handleToysRefresh()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  if (gDlState == DL_START || gDlState == DL_STREAM) {
    webServer.send(409, "application/json", "{\"error\":\"download running\"}");
    return;
  }
  WiFiClientSecure sec;
  sec.setInsecure();
  HTTPClient http;
  if (!http.begin(sec, kManifestUrl)) {
    webServer.send(500, "application/json", "{\"error\":\"bad catalog URL\"}");
    return;
  }
  http.addHeader("User-Agent", "MeshToys-Base/1.0");
  int code = http.GET();
  if (code != 200) {
    http.end();
    webServer.send(502, "application/json",
                   "{\"error\":\"catalog fetch HTTP " + String(code) + "\"}");
    return;
  }
  String body = http.getString();
  http.end();
  File f = SPIFFS.open("/toys.tmp", "w");
  if (!f) {
    webServer.send(500, "application/json", "{\"error\":\"cannot cache catalog\"}");
    return;
  }
  f.print(body);
  f.close();
  SPIFFS.remove(MANIFEST_FILE);
  SPIFFS.rename("/toys.tmp", MANIFEST_FILE);
  gToyCount = -1;
  gToyScanMs = 0;
  if (parseManifest()) {
    webServer.send(200, "application/json", "{\"ok\":true}");
  } else {
    webServer.send(200, "application/json",
                   "{\"error\":\"" + jsonEscape(gManifestError) + "\"}");
  }
}

static void handleToyDownload()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  if (gToyCount < 0) parseManifest();
  if (gDlState == DL_START || gDlState == DL_STREAM) {
    webServer.send(409, "application/json", "{\"error\":\"download already running\"}");
    return;
  }
  String id = webServer.arg("id");
  for (int i = 0; i < gToyCount; i++) {
    if (gToys[i].id == id) {
      gDlToy = &gToys[i];
      gDlId = id;
      gDlError = "";
      gDlReceived = 0;
      gDlTotal = gToys[i].size;
      gDlState = DL_START;
      webServer.send(200, "application/json", "{\"ok\":true}");
      return;
    }
  }
  webServer.send(404, "application/json", "{\"error\":\"unknown toy\"}");
}

static void handleUpdateUpload()
{
  HTTPUpload &up = webServer.upload();
  if (up.status == UPLOAD_FILE_START) {
    otaError = !settingsAuthed();
    if (!otaError &&
        !Update.begin(up.totalSize > 0 ? up.totalSize
                                       : UPDATE_SIZE_UNKNOWN,
                      U_FLASH)) {
      otaError = true;
      Serial.printf("OTA begin failed (code %d)\n",
                    (int)Update.getError());
    }
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (!otaError &&
        Update.write(up.buf, up.currentSize) != up.currentSize)
      otaError = true;
  } else if (up.status == UPLOAD_FILE_END) {
    if (!otaError && !Update.end(true))
      otaError = true;
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.end();
    otaError = true;
  }
}

static void handleUpdateDone()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  if (otaError || Update.hasError()) {
    webServer.send(500, "application/json",
                   "{\"error\":\"update failed, code " +
                       String((int)Update.getError()) + "\"}");
    return;
  }
  webServer.send(200, "application/json", "{\"ok\":true}");
  rebootDueMs = millis() + 1500;
}

static void handleRevert()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  const esp_partition_t *part = otherAppPartition();
  if (!part || !otherSlotValid()) {
    webServer.send(400, "application/json",
                   "{\"error\":\"no firmware in other slot\"}");
    return;
  }
  if (esp_ota_set_boot_partition(part) != ESP_OK) {
    webServer.send(500, "application/json",
                   "{\"error\":\"switch boot slot failed\"}");
    return;
  }
  webServer.send(200, "application/json", "{\"ok\":true}");
  rebootDueMs = millis() + 1500;
}

static void handleNoise()
{
  int want = webServer.hasArg("n") ? webServer.arg("n").toInt() : 60;
  if (want < 1)
    want = 1;
  if (want > NF_HIST_N)
    want = NF_HIST_N;
  if (want > nfHistCount)
    want = nfHistCount;
  String j = "{\"stepSec\":60,\"r1\":[";
  for (int side = 0; side < 2; side++) {
    if (side == 1)
      j += "],\"r2\":[";
    const int8_t *hist = side == 0 ? nfHist1 : nfHist2;
    for (int i = 0; i < want; i++) {
      int idx = (nfHistHead - want + i + NF_HIST_N * 2) % NF_HIST_N;
      int8_t v = hist[idx];
      if (i)
        j += ",";
      j += (v == (int8_t)-128) ? "null" : String((int)v);
    }
  }
  j += "]}";
  webServer.send(200, "application/json", j);
}

static void noiseService()
{
  if (millis() - lastNoiseMs < 10000)
    return;
  lastNoiseMs = millis();
  float r;
  if (listen1 && !flag1) {
    r = radio1.getRSSI(false, true);
    if (r != 0.0f)
      noiseFloor1 = (noiseFloor1 == 0.0f) ? r : noiseFloor1 * 0.7f + r * 0.3f;
  }
  if (listen2 && !flag2) {
    r = radio2.getRSSI(false, true);
    if (r != 0.0f)
      noiseFloor2 = (noiseFloor2 == 0.0f) ? r : noiseFloor2 * 0.7f + r * 0.3f;
  }
  if (millis() - lastNfHistMs >= 60000) {
    lastNfHistMs = millis();
    nfHistPush();
  }
}

// Serial credential entry ('w'): two line prompts run as a state
// machine, so the radios keep being serviced while Chad types.
// The password is masked with '*' as he types.
static uint8_t wifiPrompt = 0;  // 0 idle, 1 = SSID line, 2 = password line
static String wifiLineBuf;
static String wifiNewSsid;


// ---- MQTT publishing for Home Assistant (SPEC §8, rev 0.7.0) ---------
// Publish-only. Stats go to one JSON state topic every 30 s; Home
// Assistant learns the entities from MQTT discovery configs that are
// re-published (retained) on every connect. Availability rides the
// broker Last Will: if the station dies, the broker itself posts
// "offline" and every entity goes unavailable in HA — the hook the
// HA-side silence alert uses. Broker settings live in NVS and are
// set over serial ('m'); nothing is compiled in.
#define MQTT_BASE "multipass"
#define MQTT_STATE_T MQTT_BASE "/state"
#define MQTT_AVAIL_T MQTT_BASE "/availability"
#define MQTT_MSG_T MQTT_BASE "/last_message"
#define MQTT_POS_T MQTT_BASE "/last_position"

static WiFiClient mqttNet;
static PubSubClient mqtt(mqttNet);
static uint32_t mqttNextTryMs = 0;
static uint32_t mqttLastPubMs = 0;

static String jsonEsc(const char *s)
{
  String o;
  for (const char *q = s; *q; q++) {
    char ch = *q;
    if (ch == '"' || ch == '\\') {
      o += '\\';
      o += ch;
    } else if (ch >= 0x20)
      o += ch;
  }
  return o;
}

static void mqttPublishPosition(const char *side, const char *who,
                                int32_t latE7, int32_t lonE7)
{
  if (!mqttUp)
    return;
  char la[16], lo[16];
  snprintf(la, sizeof(la), "%.6f", latE7 / 1e7);
  snprintf(lo, sizeof(lo), "%.6f", lonE7 / 1e7);
  String j = "{\"latitude\":";
  j += la;
  j += ",\"longitude\":";
  j += lo;
  j += ",\"from\":\"";
  j += jsonEsc(who);
  j += "\",\"side\":\"";
  j += jsonEsc(side);
  j += "\"}";
  mqtt.publish(MQTT_POS_T, j.c_str(), true);
}

static void mqttPublishMessage(const char *side, const char *who, const char *text)
{
  if (!mqttUp)
    return;
  String j = "{\"text\":\"";
  j += jsonEsc(text);
  j += "\",\"from\":\"";
  j += jsonEsc(who);
  j += "\",\"side\":\"";
  j += jsonEsc(side);
  j += "\"}";
  mqtt.publish(MQTT_MSG_T, j.c_str(), true);
}

static void discPub(const char *comp, const char *key, String payload)
{
  String topic = "homeassistant/";
  topic += comp;
  topic += "/multipass/";
  topic += key;
  topic += "/config";
  payload += ",\"dev\":{\"ids\":[\"multipass_dc47b6d9\"],\"name\":"
             "\"Multipass Relay Station\",\"mdl\":\"LilyGO T-LoRa Dual\","
             "\"mf\":\"Chad Ringstrom\",\"sw\":\"" FW_REV "\"}}";
  mqtt.publish(topic.c_str(), payload.c_str(), true);
}

static String discBase(const char *name, const char *key, const char *statT,
                       const char *tpl)
{
  String p = "{\"name\":\"";
  p += name;
  p += "\",\"uniq_id\":\"multipass_";
  p += key;
  p += "\",\"stat_t\":\"";
  p += statT;
  p += "\"";
  if (tpl) {
    p += ",\"val_tpl\":\"";
    p += tpl;
    p += "\"";
  }
  p += ",\"avty_t\":\"" MQTT_AVAIL_T "\"";
  return p;
}

static void discSensor(const char *key, const char *name, const char *tpl,
                       const char *unit, const char *devCla,
                       const char *statCla)
{
  String p = discBase(name, key, MQTT_STATE_T, tpl);
  if (unit) {
    p += ",\"unit_of_meas\":\"";
    p += unit;
    p += "\"";
  }
  if (devCla) {
    p += ",\"dev_cla\":\"";
    p += devCla;
    p += "\"";
  }
  if (statCla) {
    p += ",\"stat_cla\":\"";
    p += statCla;
    p += "\"";
  }
  discPub("sensor", key, p);
}

static void discRadio(const char *rk, const char *label)
{
  char key[24], name[44], tpl[48];
  struct Row {
    const char *suffix, *field, *what, *unit, *devCla, *statCla;
  };
  static const Row rows[] = {
      {"rx", "rx", "received", nullptr, nullptr, "total_increasing"},
      {"tx", "tx", "transmitted", nullptr, nullptr, "total_increasing"},
      {"bridged", "br", "bridged", nullptr, nullptr, "total_increasing"},
      {"new", "new", "new packets", nullptr, nullptr, "total_increasing"},
      {"dup", "dup", "duplicates", nullptr, nullptr, "total_increasing"},
      {"noise", "nf", "noise floor", "dBm", "signal_strength", "measurement"},
      {"util", "util", "channel utilisation", "%", nullptr, "measurement"},
      {"preset", "preset", "preset", nullptr, nullptr, nullptr},
  };
  for (const Row &r : rows) {
    snprintf(key, sizeof(key), "%s_%s", rk, r.suffix);
    snprintf(name, sizeof(name), "%s %s", label, r.what);
    snprintf(tpl, sizeof(tpl), "{{ value_json.%s.%s }}", rk, r.field);
    discSensor(key, name, tpl, r.unit, r.devCla, r.statCla);
  }
}

static void mqttPublishDiscovery()
{
  {
    String p = discBase("Forwarding", "forwarding", MQTT_STATE_T,
                        "{{ value_json.fwd }}");
    p += ",\"pl_on\":\"True\",\"pl_off\":\"False\"";
    discPub("binary_sensor", "forwarding", p);
  }
  discSensor("uptime", "Uptime", "{{ value_json.up }}", "s", "duration",
             nullptr);
  discSensor("wifi_rssi", "WiFi signal", "{{ value_json.rssi }}", "dBm",
             "signal_strength", "measurement");
  discSensor("heap", "Free heap", "{{ value_json.heap }}", "kB", nullptr,
             "measurement");
  discSensor("seen", "Seen table", "{{ value_json.seen }}", nullptr, nullptr,
             "measurement");
  discSensor("queue", "TX queue", "{{ value_json.q }}", nullptr, nullptr,
             "measurement");
  discRadio("r1", "Radio 1");
  discRadio("r2", "Radio 2");
  {
    String p = discBase("Last message", "last_message", MQTT_MSG_T,
                        "{{ value_json.text }}");
    p += ",\"json_attr_t\":\"" MQTT_MSG_T "\"";
    discPub("sensor", "last_message", p);
  }
  {
    String p = discBase("Last position", "last_position", MQTT_POS_T,
                        "{{ value_json.from }}");
    p += ",\"json_attr_t\":\"" MQTT_POS_T "\"";
    discPub("sensor", "last_position", p);
  }
}

static void mqttSideJson(String &j, const char *key, const SideConfig &cfg,
                         const Counters &c, float noise, int sideIdx)
{
  j += ",\"";
  j += key;
  j += "\":{\"preset\":\"";
  j += cfg.preset;
  j += "\",\"rx\":";
  j += c.rx;
  j += ",\"tx\":";
  j += c.txRepeat;
  j += ",\"br\":";
  j += c.txBridge;
  j += ",\"new\":";
  j += c.newPkt;
  j += ",\"dup\":";
  j += c.dup;
  j += ",\"nf\":";
  j += (noise == 0.0f) ? "null" : String(noise, 1);
  j += ",\"util\":";
  j += String(utilPercent(sideIdx, millis()), 1);
  j += "}";
}

static void mqttPublishState()
{
  String j = "{\"up\":";
  j += millis() / 1000;
  j += ",\"heap\":";
  j += ESP.getFreeHeap() / 1024;
  j += ",\"rssi\":";
  j += WiFi.RSSI();
  j += ",\"fwd\":";
  j += forwardOn ? "true" : "false";
  j += ",\"seen\":";
  j += seenStored;
  j += ",\"q\":";
  j += txQueueDepth();
  mqttSideJson(j, "r1", kSideLF, c1, noiseFloor1, 0);
  mqttSideJson(j, "r2", kSideLT, c2, noiseFloor2, 1);
  j += "}";
  if (mqtt.publish(MQTT_STATE_T, j.c_str(), true))
    mqttLastPubMs = millis();
}

static void mqttConnect()
{
  mqtt.setServer(mqttHost.c_str(), mqttPort);
  mqtt.setBufferSize(2048);
  bool ok;
  if (mqttUser.length())
    ok = mqtt.connect("multipass-dc47b6d9", mqttUser.c_str(),
                      mqttPass.c_str(), MQTT_AVAIL_T, 1, true, "offline");
  else
    ok = mqtt.connect("multipass-dc47b6d9", nullptr, nullptr, MQTT_AVAIL_T,
                      1, true, "offline");
  if (!ok) {
    Serial.print(F("MQTT: connect to "));
    Serial.print(mqttHost);
    Serial.print(F(" failed, rc="));
    Serial.println(mqtt.state());
    return;
  }
  mqttUp = true;
  mqtt.publish(MQTT_AVAIL_T, "online", true);
  mqttPublishDiscovery();
  mqttPublishState();
  Serial.print(F("MQTT: connected to "));
  Serial.print(mqttHost);
  Serial.println(F(" (discovery)"));
}

static void mqttService()
{
  if (!haMqttOn || mqttHost.length() == 0 ||
      WiFi.status() != WL_CONNECTED) {
    mqttUp = false;
    return;
  }
  if (mqtt.connected()) {
    mqttUp = true;
    mqtt.loop();
    if (millis() - mqttLastPubMs >= 30000)
      mqttPublishState();
  } else {
    mqttUp = false;
    if ((int32_t)(millis() - mqttNextTryMs) >= 0) {
      mqttNextTryMs = millis() + 15000;
      mqttConnect();
    }
  }
}

// ---- Meshtastic MQTT (public map, rev 0.12.3) ----------------------
// Second, independent broker connection. Publishes the station's
// own nodeinfo and (when lat/lon are set) a map report in
// Meshtastic's gateway format so public mesh maps can list it:
//   <root>/2/e/LongFast/!<nodeid>   ServiceEnvelope{packet =
//     MeshPacket{decoded{portnum 4, User}}, channel_id, gateway_id}
//   <root>/2/map/                   ServiceEnvelope{packet =
//     MeshPacket{decoded{portnum 73, MapReport}}, ...}
// Field numbers per meshtastic/mqtt.proto + mesh.proto (verified
// against the local Meshtastic tree); wrapping mirrors upstream
// src/mqtt/MQTT.cpp. Heard third-party packets are NOT uplinked.
static WiFiClient meshMqttNet;
static PubSubClient meshMqtt(meshMqttNet);
static uint32_t meshMqttNextTryMs = 0;
static uint32_t meshMqttLastPubMs = 0;

static void putLenField(uint8_t *&w, uint8_t tag, const void *p,
                        size_t len)
{
  *w++ = tag;
  putVarint(w, (uint32_t)len);
  memcpy(w, p, len);
  w += len;
}

// MeshPacket from/to are fixed32 on the wire (tags 0x0D/0x15),
// as seen in real gateway captures — not varints.
static void putFixed32(uint8_t *&w, uint8_t tag, uint32_t v)
{
  *w++ = tag;
  memcpy(w, &v, 4);
  w += 4;
}

// Wrap a MeshPacket (portnum + payload) in a ServiceEnvelope
// for channel "LongFast" and publish it. With enc=true the Data
// protobuf is AES-128-CTR encrypted under the default LongFast
// PSK exactly as upstream does with mqtt.encryption_enabled
// (CryptoEngine::encryptPacket: nonce = packet id u64 LE, then
// from-node at offset 8, extraNonce 0) and carried in
// MeshPacket.encrypted (5) with channel hash in field 3 — the
// form Canadaverse-style ingestors expect. Map reports stay
// decoded, matching upstream.
static void meshMqttPublish(const String &topic, uint32_t portnum,
                            const uint8_t *payload, size_t payloadLen,
                            bool enc)
{
  uint8_t data[192];
  uint8_t *w = data;
  *w++ = 0x08;  // Data.portnum (1)
  putVarint(w, portnum);
  putLenField(w, 0x12, payload, payloadLen);  // Data.payload (2)
  size_t dataLen = (size_t)(w - data);

  uint32_t id = esp_random();
  if (id == 0)
    id = 1;
  if (enc) {
    uint32_t from = STATION_NODE_NUM;
    uint8_t nonce[16] = {0};
    memcpy(nonce, &id, 4);
    memcpy(nonce + 8, &from, 4);
    uint8_t streamBlock[16] = {0};
    size_t ncOff = 0;
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, kDefaultPsk, 128);
    mbedtls_aes_crypt_ctr(&aes, dataLen, &ncOff, nonce,
                          streamBlock, data, data);
    mbedtls_aes_free(&aes);
  }

  uint8_t pkt[224];
  w = pkt;
  putFixed32(w, 0x0D, STATION_NODE_NUM);  // from (1)
  putFixed32(w, 0x15, 0xFFFFFFFFu);       // to (2) = broadcast
  if (enc) {
    *w++ = 0x18;  // MeshPacket.channel (3) = LongFast hash
    putVarint(w, channelHash(kNameLF));
    putLenField(w, 0x2A, data, dataLen);  // encrypted (5)
  } else
    putLenField(w, 0x22, data, dataLen);  // decoded (4)
  *w++ = 0x30;  // MeshPacket.id (6)
  putVarint(w, id);
  *w++ = 0x48;  // MeshPacket.hop_limit (9)
  putVarint(w, 3);
  *w++ = 0x78;  // MeshPacket.hop_start (15)
  putVarint(w, 3);
  size_t pktLen = (size_t)(w - pkt);

  char gw[12];
  snprintf(gw, sizeof(gw), "!%08x", (unsigned)STATION_NODE_NUM);
  uint8_t env[256];
  w = env;
  putLenField(w, 0x0A, pkt, pktLen);       // envelope.packet (1)
  putLenField(w, 0x12, "LongFast", 8);     // envelope.channel_id (2)
  putLenField(w, 0x1A, gw, 9);             // envelope.gateway_id (3)
  meshMqtt.publish(topic.c_str(), env, (size_t)(w - env), false);
}

static void meshMqttPublishAll()
{
  meshMqttLastPubMs = millis();
  char gw[12];
  snprintf(gw, sizeof(gw), "!%08x", (unsigned)STATION_NODE_NUM);
  uint8_t upl[96];
  size_t ul = buildUserPayload(upl);
  meshMqttPublish(meshMqttRoot + "/2/e/LongFast/" + gw, 4, upl, ul,
                  meshMqttEnc);
  if (meshLatI == 0 && meshLonI == 0)
    return;  // no position entered: nodeinfo only, no map report
  // MapReport (mqtt.proto): 1 long_name, 2 short_name, 3 role,
  // 4 hw_model, 5 firmware_version, 6 region, 7 modem_preset,
  // 8 has_default_channel, 9 latitude_i, 10 longitude_i,
  // 12 position_precision, 14 has_opted_report_location.
  const uint32_t prec = 14;  // upstream default (~1.5 km fuzz)
  int32_t latI = meshLatI;
  int32_t lonI = meshLonI;
  latI = (int32_t)(((uint32_t)latI & (0xFFFFFFFFu << (32 - prec))) +
                   (1u << (31 - prec)));
  lonI = (int32_t)(((uint32_t)lonI & (0xFFFFFFFFu << (32 - prec))) +
                   (1u << (31 - prec)));
  uint8_t mr[160];
  uint8_t *w = mr;
  putLenField(w, 0x0A, stationLongName.c_str(),
              stationLongName.length() > 24 ? 24
                                            : stationLongName.length());
  putLenField(w, 0x12, stationShortName.c_str(),
              stationShortName.length());
  *w++ = 0x18;  // role = ROUTER (2)
  putVarint(w, 2);
  *w++ = 0x20;  // hw_model = PRIVATE_HW (255)
  putVarint(w, 255);
  putLenField(w, 0x2A, FW_REV, strlen(FW_REV));
  *w++ = 0x30;  // region = US (1)
  putVarint(w, 1);
  // modem_preset (7) = LONG_FAST (0): proto3 default, omitted
  *w++ = 0x40;  // has_default_channel (8) = true
  putVarint(w, 1);
  // latitude_i/longitude_i are sfixed32 (mqtt.proto), tags
  // 0x4D/0x55 + 4-byte LE, as in real gateway map reports —
  // not signed varints (strict ingestors dropped those).
  putFixed32(w, 0x4D, (uint32_t)latI);  // latitude_i (9)
  putFixed32(w, 0x55, (uint32_t)lonI);  // longitude_i (10)
  *w++ = 0x60;  // position_precision (12)
  putVarint(w, prec);
  *w++ = 0x70;  // has_opted_report_location (14) = true
  putVarint(w, 1);
  meshMqttPublish(meshMqttRoot + "/2/map/", 73, mr, (size_t)(w - mr),
                  false);
}


// Gateway uplink (0.12.5): forward a first-sighting LongFast
// packet heard on Radio 1 to the broker, mirroring upstream
// gateway behaviour. Encrypted mode forwards the raw on-air
// ciphertext untouched; decoded mode decrypts with the default
// PSK and skips anything that does not parse as Data.
static void meshMqttUplinkPkt(uint32_t from, uint32_t to, uint32_t id,
                              uint8_t hopLimit, uint8_t hopStart,
                              const uint8_t *pay, size_t payLen)
{
  static uint32_t winStart = 0;
  static uint8_t winCount = 0;
  if (!meshMqttUplink || !meshMqttOn || !meshMqtt.connected())
    return;
  if (payLen == 0 || payLen > 240)
    return;
  uint32_t now = millis();
  if (now - winStart >= 60000UL) {
    winStart = now;
    winCount = 0;
  }
  if (winCount >= 20)  // broker/loop guard: max 20 uplinks/min
    return;
  uint8_t plain[240];
  const uint8_t *body = pay;
  if (!meshMqttEnc) {
    uint8_t nonce[16] = {0};
    memcpy(nonce, &id, 4);
    memcpy(nonce + 8, &from, 4);
    uint8_t streamBlock[16] = {0};
    size_t ncOff = 0;
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, kDefaultPsk, 128);
    mbedtls_aes_crypt_ctr(&aes, payLen, &ncOff, nonce, streamBlock,
                          pay, plain);
    mbedtls_aes_free(&aes);
    // Must parse as Data{portnum 1..511, payload} or skip.
    const uint8_t *q = plain, *qend = plain + payLen;
    uint64_t tag, v;
    bool sawPort = false, sawPay = false;
    while (q < qend) {
      if (!pbVarint(q, qend, tag))
        return;
      uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7);
      if (field == 1 && wire == 0) {
        if (!pbVarint(q, qend, v) || v == 0 || v > 511)
          return;
        sawPort = true;
      } else if (field == 2 && wire == 2) {
        if (!pbVarint(q, qend, v) || (uint64_t)(qend - q) < v)
          return;
        q += (size_t)v;
        sawPay = true;
      } else if (!pbSkip(q, qend, wire))
        return;
    }
    if (!sawPort || !sawPay)
      return;
    body = plain;
  }
  uint8_t pkt[272];
  uint8_t *w = pkt;
  putFixed32(w, 0x0D, from);  // from (1)
  putFixed32(w, 0x15, to);    // to (2)
  if (meshMqttEnc) {
    *w++ = 0x18;  // channel (3) = LongFast hash
    putVarint(w, channelHash(kNameLF));
    putLenField(w, 0x2A, body, payLen);  // encrypted (5), as heard
  } else
    putLenField(w, 0x22, body, payLen);  // decoded (4)
  *w++ = 0x30;  // id (6)
  putVarint(w, id);
  *w++ = 0x48;  // hop_limit (9), as received
  putVarint(w, hopLimit);
  *w++ = 0x78;  // hop_start (15), as received
  putVarint(w, hopStart);
  size_t pktLen = (size_t)(w - pkt);
  char gw[12];
  snprintf(gw, sizeof(gw), "!%08x", (unsigned)STATION_NODE_NUM);
  uint8_t env[320];
  w = env;
  putLenField(w, 0x0A, pkt, pktLen);    // envelope.packet (1)
  putLenField(w, 0x12, "LongFast", 8);  // channel_id (2)
  putLenField(w, 0x1A, gw, 9);          // gateway_id (3)
  meshMqtt.publish((meshMqttRoot + "/2/e/LongFast/" + gw).c_str(),
                   env, (size_t)(w - env), false);
  winCount++;
  meshUplinkCount++;
}

static void meshMqttConnect()
{
  meshMqtt.setServer(meshMqttHost.c_str(), meshMqttPort);
  meshMqtt.setBufferSize(512);
  char cid[24];
  snprintf(cid, sizeof(cid), "multipass-!%08x",
           (unsigned)STATION_NODE_NUM);
  // Presence like upstream: LWT "offline", publish "online" on
  // <root>/2/stat/!<nodeid> (retained).
  String statTopic = meshMqttRoot + "/2/stat/" +
                     String(cid + 10);  // skip "multipass-"
  bool ok;
  if (meshMqttUser.length())
    ok = meshMqtt.connect(cid, meshMqttUser.c_str(),
                          meshMqttPass.c_str(), statTopic.c_str(),
                          0, true, "offline");
  else
    ok = meshMqtt.connect(cid, statTopic.c_str(), 0, true,
                          "offline");
  if (!ok) {
    Serial.print(F("Mesh MQTT failed, rc="));
    Serial.println(meshMqtt.state());
    return;
  }
  meshMqttUp = true;
  Serial.println(F("Mesh MQTT connected"));
  meshMqtt.publish(statTopic.c_str(), "online", true);
  meshMqttPublishAll();
}

static void meshMqttService()
{
  if (!meshMqttOn || meshMqttHost.length() == 0 ||
      WiFi.status() != WL_CONNECTED) {
    meshMqttUp = false;
    return;
  }
  if (meshMqtt.connected()) {
    meshMqttUp = true;
    meshMqtt.loop();
    if (millis() - meshMqttLastPubMs >= 900000UL)  // every 15 min
      meshMqttPublishAll();
  } else {
    meshMqttUp = false;
    if ((int32_t)(millis() - meshMqttNextTryMs) >= 0) {
      meshMqttNextTryMs = millis() + 15000;
      meshMqttConnect();
    }
  }
}

// Serial 'm' prompt: broker host, port, username, password — the
// same pattern as the WiFi prompt; the password echoes as '*'.
static uint8_t mqttPrompt = 0;  // 0 idle, 1 host, 2 port, 3 user, 4 pass
static String mqttLineBuf, mqNewHost, mqNewUser;
static uint16_t mqNewPort = 1883;

static void mqttPromptStart()
{
  mqttPrompt = 1;
  mqttLineBuf = "";
  Serial.println();
  Serial.println(F("MQTT setup (HA). Blank host disables."));
  Serial.print(F("Current: "));
  if (mqttHost.length()) {
    Serial.print(mqttHost);
    Serial.print(':');
    Serial.println(mqttPort);
  } else
    Serial.println(F("not set"));
  Serial.print(F("Broker host/IP: "));
}

static bool mqttPromptChar(char ch)
{
  if (mqttPrompt == 0)
    return false;
  if (ch == '\r')
    return true;
  if (ch != '\n') {
    mqttLineBuf += ch;
    if (mqttPrompt == 4)
      Serial.print('*');
    return true;
  }
  Serial.println();
  if (mqttPrompt == 1) {
    mqNewHost = mqttLineBuf;
    mqttLineBuf = "";
    mqttPrompt = 2;
    Serial.print(F("Port (blank = 1883): "));
    return true;
  }
  if (mqttPrompt == 2) {
    mqNewPort = mqttLineBuf.length() ? (uint16_t)mqttLineBuf.toInt() : 1883;
    if (mqNewPort == 0)
      mqNewPort = 1883;
    mqttLineBuf = "";
    mqttPrompt = 3;
    Serial.print(F("Username (blank = none): "));
    return true;
  }
  if (mqttPrompt == 3) {
    mqNewUser = mqttLineBuf;
    mqttLineBuf = "";
    mqttPrompt = 4;
    Serial.print(F("Password (blank = none): "));
    return true;
  }
  mqttPrompt = 0;
  prefs.begin("multipass", false);
  prefs.putString("mqhost", mqNewHost);
  prefs.putUShort("mqport", mqNewPort);
  prefs.putString("mquser", mqNewUser);
  prefs.putString("mqpass", mqttLineBuf);
  prefs.putBool("mqha", mqNewHost.length() > 0);
  prefs.end();
  haMqttOn = mqNewHost.length() > 0;
  mqttHost = mqNewHost;
  mqttPort = mqNewPort;
  mqttUser = mqNewUser;
  mqttPass = mqttLineBuf;
  mqttLineBuf = "";
  if (mqtt.connected())
    mqtt.disconnect();
  mqttUp = false;
  mqttNextTryMs = 0;
  Serial.println(mqttHost.length() ? F("MQTT settings saved.")
                                   : F("MQTT disabled."));
  return true;
}

// Rev 0.12.7: shared WiFi scan (serial 'w' pick-list + Improv RPC
// 0x04). Deduped by SSID (strongest kept), strongest first, max 15.
struct ScanNet { char ssid[33]; int8_t rssi; bool auth; };
static ScanNet scanNets[15];
static uint8_t scanCount = 0;
static uint8_t wifiScan()
{
  scanCount = 0;
  WiFi.mode(WIFI_STA);
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n; i++) {
    String ss = WiFi.SSID(i);
    if (!ss.length()) continue;
    int8_t r = (int8_t)WiFi.RSSI(i);
    bool a = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
    int at = -1, weak = 0;
    for (int j = 0; j < scanCount; j++) {
      if (ss == scanNets[j].ssid) at = j;
      if (scanNets[j].rssi < scanNets[weak].rssi) weak = j;
    }
    if (at >= 0) {
      if (r > scanNets[at].rssi) { scanNets[at].rssi = r; scanNets[at].auth = a; }
      continue;
    }
    if (scanCount < 15) at = scanCount++;
    else if (r > scanNets[weak].rssi) at = weak;
    else continue;
    ss.toCharArray(scanNets[at].ssid, sizeof(scanNets[at].ssid));
    scanNets[at].rssi = r;
    scanNets[at].auth = a;
  }
  WiFi.scanDelete();
  for (int i = 0; i < scanCount; i++)
    for (int j = i + 1; j < scanCount; j++)
      if (scanNets[j].rssi > scanNets[i].rssi) {
        ScanNet t = scanNets[i]; scanNets[i] = scanNets[j]; scanNets[j] = t;
      }
  // Scanning drops any live link; restore it (e.g. prompt cancelled).
  if (wifiSsid.length() && WiFi.status() != WL_CONNECTED) wifiBegin();
  return scanCount;
}

// Persist wifiSsid/wifiPass to NVS + meshtoy escrow. Called only
// once a credential trial has connected (improvService()).
static void wifiPersist()
{
  prefs.begin("multipass", false);
  prefs.putString("wssid", wifiSsid);
  prefs.putString("wpass", wifiPass);
  prefs.end();
  escrowWrite(wifiSsid, wifiPass);
}

static void wifiTrialStart(const String &ssid, const String &pass,
                           bool fromImprov);  // Improv block below
static void wifiPromptStart()
{
  if (improvPending) {
    Serial.println(F("WiFi setup in progress - try 'w' again shortly"));
    return;
  }
  wifiPrompt = 1;
  wifiLineBuf = "";
  Serial.println(F("Scanning WiFi (blank=cancel)..."));
  wifiScan();
  for (int i = 0; i < scanCount; i++) {
    Serial.print(i + 1);
    Serial.print(F(") "));
    Serial.print(scanNets[i].ssid);
    Serial.print(' ');
    Serial.print(scanNets[i].rssi);
    Serial.print(F(" dBm "));
    Serial.println(scanNets[i].auth ? F("secured") : F("open"));
  }
  if (!scanCount) Serial.println(F("None found."));
  // Keep the "SSID: " token: tools/multipass_setup.py waits for it.
  Serial.print(scanCount ? F("Pick # or SSID: ") : F("SSID: "));
}

// Returns true when the character was consumed by the prompt.
static bool wifiPromptChar(char ch)
{
  if (wifiPrompt == 0)
    return false;
  if (ch == '\r')
    return true;
  if (ch != '\n') {
    wifiLineBuf += ch;
    if (wifiPrompt == 2)
      Serial.print('*');
    return true;
  }
  Serial.println();
  if (wifiPrompt == 1) {
    if (!wifiLineBuf.length()) {
      wifiPrompt = 0;
      Serial.println(F("Cancelled."));
      return true;
    }
    bool num = true;
    for (unsigned i = 0; i < wifiLineBuf.length(); i++)
      if (!isDigit(wifiLineBuf[i])) num = false;
    int pick = num ? wifiLineBuf.toInt() : 0;
    wifiNewSsid = (pick >= 1 && pick <= scanCount)
                      ? scanNets[pick - 1].ssid : wifiLineBuf;
    wifiLineBuf = "";
    wifiPrompt = 2;
    Serial.print(F("Password: "));
    return true;
  }
  wifiPrompt = 0;
  Serial.print(F("Trying "));
  Serial.print(wifiNewSsid);
  Serial.println(F(" - saved only if it connects"));
  wifiTrialStart(wifiNewSsid, wifiLineBuf, false);
  wifiLineBuf = "";
  return true;
}


// ---- Improv Wi-Fi serial provisioning (rev 0.12.7) -------------------
// Hand-rolled improv-wifi.com/serial: IMPROV + ver 1 + type + len +
// data + checksum (sum & 0xFF). RPCs 0x01 wifi settings, 0x02 state,
// 0x03 device info, 0x04 scan; anything else -> error 0x02. Creds are
// saved (NVS + escrow) only after a successful connect; a failed
// attempt restores the previous creds. Passwords are never logged.
static const char kImprovHdr[] = "IMPROV";
static uint8_t improvState = 2;  // 2 ready, 3 provisioning, 4 provisioned
static uint8_t improvRxState = 0, improvRxType = 0, improvRxLen = 0;
static uint16_t improvRxAt = 0;
static uint8_t improvRx[128], improvOut[160];
static uint8_t improvOutLen = 0;
static uint32_t improvRxMs = 0;

// Start trying new creds (RAM only), from Improv or serial 'w'.
// A retry mid-trial keeps the true restore point. Caller sends
// Improv state 0x03 first if the trial came from Improv.
static void wifiTrialStart(const String &ssid, const String &pass,
                           bool fromImprov)
{
  if (!improvPending) {
    improvOldSsid = wifiSsid;
    improvOldPass = wifiPass;
  }
  wifiSsid = ssid;
  wifiPass = pass;
  improvPending = true;
  trialImprov = fromImprov;
  improvDeadline = millis() + 30000;
  WiFi.disconnect();
  wifiBegin();
}

static void improvSend(uint8_t type, const uint8_t *d, uint8_t len)
{
  uint8_t hdr[3] = {1, type, len};
  uint8_t sum = 1 + type + len;
  for (int i = 0; i < 6; i++) sum += (uint8_t)kImprovHdr[i];
  for (int i = 0; i < len; i++) sum += d[i];
  Serial.write((const uint8_t *)kImprovHdr, 6);
  Serial.write(hdr, 3);
  if (len) Serial.write(d, len);
  Serial.write(sum);
}
static void improvSend1(uint8_t type, uint8_t v) { improvSend(type, &v, 1); }
static void improvSetState(uint8_t v)
{
  improvState = v;
  improvSend1(1, v);
}
static void improvResultBegin(uint8_t cmd)
{
  improvOut[0] = cmd;
  improvOutLen = 2;
}
static void improvAddStr(const char *str)
{
  uint8_t l = (uint8_t)strlen(str);
  improvOut[improvOutLen++] = l;
  memcpy(improvOut + improvOutLen, str, l);
  improvOutLen += l;
}
static void improvResultSend()
{
  improvOut[1] = improvOutLen - 2;
  improvSend(4, improvOut, improvOutLen);
}
static void improvUrlResult(uint8_t cmd)
{
  improvResultBegin(cmd);
  if (WiFi.status() == WL_CONNECTED) {
    String u = "http://" + WiFi.localIP().toString() + "/";
    improvAddStr(u.c_str());
  }
  improvResultSend();
}

static void improvRpc()
{
  if (improvRxLen >= 1) improvSend1(2, 0);  // error none first, any RPC
  if (improvRxLen < 2) { improvSend1(2, 1); return; }
  uint8_t cmd = improvRx[0];
  if (improvRx[1] != improvRxLen - 2) { improvSend1(2, 1); return; }
  if (cmd == 1) {
    uint8_t sl = improvRxLen > 2 ? improvRx[2] : 0;
    uint8_t pl = (sl && 3 + sl < improvRxLen) ? improvRx[3 + sl] : 0xFF;
    if (sl < 1 || sl > 32 || pl > 63 || 4 + sl + pl != improvRxLen) {
      improvSend1(2, 1);
      return;
    }
    improvSetState(3);
    wifiTrialStart(String((const char *)improvRx + 3, sl),
                   String((const char *)improvRx + 4 + sl, pl), true);
  } else if (cmd == 2) {
    improvSend1(1, improvState);
    if (improvState == 4) improvUrlResult(2);
  } else if (cmd == 3) {
    improvResultBegin(3);
    improvAddStr("Multipass Relay Station (Meshtastic)");  // = manifest name
    improvAddStr(FW_REV);
    improvAddStr("ESP32-PICO-D4");
    improvAddStr(stationLongName.c_str());
    improvResultSend();
  } else if (cmd == 4) {
    wifiScan();
    for (int i = 0; i < scanCount; i++) {
      char rb[5];
      snprintf(rb, sizeof(rb), "%d", scanNets[i].rssi);
      improvResultBegin(4);
      improvAddStr(scanNets[i].ssid);
      improvAddStr(rb);
      improvAddStr(scanNets[i].auth ? "YES" : "NO");
      improvResultSend();
    }
    improvResultBegin(4);  // final result: 0 strings
    improvResultSend();
  } else {
    improvSend1(2, 2);
  }
}

// Feed one RX byte; true = consumed by Improv. Header matching only
// runs while no 'w'/'m' prompt is open, and a mismatching byte falls
// through to the normal command switch, so the console is unaffected.
static bool improvChar(char ch)
{
  uint8_t c = (uint8_t)ch;
  if (improvRxState == 0) {
    if (wifiPrompt || mqttPrompt) return false;
    if (c == (uint8_t)kImprovHdr[improvRxAt]) {
      improvRxMs = millis();
      if (++improvRxAt == 6) { improvRxState = 1; improvRxAt = 0; }
      return true;
    }
    improvRxAt = (c == 'I') ? 1 : 0;
    if (improvRxAt) improvRxMs = millis();
    return improvRxAt != 0;
  }
  improvRxMs = millis();
  if (improvRxState == 1) {  // version
    if (c != 1) { improvRxState = 0; improvSend1(2, 1); }
    else improvRxState = 2;
  } else if (improvRxState == 2) {  // type
    improvRxType = c;
    improvRxState = 3;
  } else if (improvRxState == 3) {  // length
    improvRxLen = c;
    improvRxAt = 0;
    improvRxState = c > sizeof(improvRx) ? 6 : (c ? 4 : 5);
    if (improvRxState == 6) improvRxAt = c + 1;  // discard data + checksum
  } else if (improvRxState == 4) {  // data
    improvRx[improvRxAt++] = c;
    if (improvRxAt == improvRxLen) improvRxState = 5;
  } else if (improvRxState == 6) {  // oversize packet: swallow it
    if (--improvRxAt == 0) { improvRxState = 0; improvSend1(2, 1); }
  } else {  // checksum
    uint8_t sum = 1 + improvRxType + improvRxLen;
    for (int i = 0; i < 6; i++) sum += (uint8_t)kImprovHdr[i];
    for (int i = 0; i < improvRxLen; i++) sum += improvRx[i];
    improvRxState = 0;
    improvRxAt = 0;
    if (sum != c || improvRxType != 3) improvSend1(2, 1);
    else improvRpc();
    memset(improvRx, 0, sizeof(improvRx));  // held the password
  }
  return true;
}

static void improvService()
{
  if ((improvRxState || improvRxAt) && millis() - improvRxMs > 3000) {
    improvRxState = 0;  // truncated packet: give the console back
    improvRxAt = 0;
  }
  if (improvPending) {
    // 2 s grace: re-provisioning while online must not "succeed" on
    // the old link before the disconnect lands.
    if (WiFi.status() == WL_CONNECTED &&
        (int32_t)(millis() - (improvDeadline - 28000)) >= 0) {
      improvPending = false;
      improvOldSsid = "";
      improvOldPass = "";
      wifiPersist();  // NVS + meshtoy escrow, only once it works
      if (trialImprov) {
        improvSetState(4);
        improvUrlResult(1);
      } else {
        Serial.print(F("WiFi saved: "));
        Serial.println(wifiSsid);
      }
    } else if ((int32_t)(millis() - improvDeadline) >= 0) {
      improvPending = false;
      wifiSsid = improvOldSsid;
      wifiPass = improvOldPass;
      improvOldSsid = "";
      improvOldPass = "";
      WiFi.disconnect();
      if (wifiSsid.length()) wifiBegin();
      if (trialImprov) {
        improvSend1(2, 3);  // unable to connect
        improvSetState(2);
      } else {
        Serial.println(F("WiFi connect failed - previous credentials "
                         "restored, nothing saved"));
      }
    }
  } else if (improvState == 2 && wifiSsid.length() &&
             WiFi.status() == WL_CONNECTED) {
    improvState = 4;  // e.g. 'w' creds, or restored creds reconnected
  }
}

// Handle one flagged reception. May queue Stage D transmissions;
// they are fired by serviceTxQueue().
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
    Serial.print(F(" CRC mismatch"));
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
        // Gateway uplink: first sighting, Radio 1, LongFast
        // channel only; never our own originated packets.
        if (!dup && sideNum == 1 && hash == 0x08 &&
            from != STATION_NODE_NUM)
          meshMqttUplinkPkt(from, to, id, hopLimit, hopStart,
                            buf + 16, (size_t)(len - 16));
      } else {
        cnt.hashMiss++;
      }
      // Stage D (SPEC §4): a first sighting with hops left queues
      // both transmissions — bridge (cross-side, hash rewritten,
      // due first) and repeat (same-side). A repeat sighting on a
      // side cancels that side's queued repeat; bridges never cancel.
      if (ok) {
        if (!dup && hopLimit > 0) {
          int other = (sideNum == 1) ? 2 : 1;
          uint8_t otherHash = (other == 1) ? kSideLF.hash : kSideLT.hash;
          enqueueTx(other, KIND_BRIDGE, buf, len, from, id, flags,
                    hopLimit, otherHash, (uint32_t)random(200, 800));
          enqueueTx(sideNum, KIND_REPEAT, buf, len, from, id, flags,
                    hopLimit, 0, (uint32_t)random(1000, 2000));
        } else if (dup) {
          cancelRepeatFor(sideNum, from, id);
        }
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
      if (ok) {
        // Stage E: remember this packet for the dashboard, and log
        // its airtime for the channel-utilisation estimate.
        LastPkt &lp = (sideNum == 1) ? lastPkt1 : lastPkt2;
        lp.valid = true;
        lp.from = from;
        lp.id = id;
        lp.hop = hopLimit;
        lp.hopStart = hopStart;
        lp.len = len;
        lp.rssi = radio.getRSSI();
        lp.snr = radio.getSNR();
        lp.atMs = millis();
        stampRxAir(sideNum, (uint32_t)(radio.getTimeOnAir(len) / 1000));
        if (!dup) decodeAndLog(cfg.preset, from, to, id, buf + 16, (size_t)(len - 16));
      }
    }
  }
  // Back to listening immediately.
  radio.startReceive();
}

// ---- Setup / loop --------------------------------------------------------
void setup()
{
  Serial.begin(115200);
  Serial.println(kProtoMarker);
  if (SPIFFS.begin(true))
    Serial.println(F("SPIFFS mounted - partner store ready"));
  else
    Serial.println(F("SPIFFS mount FAILED"));
  delay(500);
  Serial.println();
  Serial.println(F("=== Multipass Relay Station rev " FW_REV " ==="));
  randomSeed((uint32_t)(ESP.getEfuseMac() & 0xFFFFFFFFULL));

  loadSettings();
  for (int s = 0; s < 2; s++) {
    const SideConfig &cfg = (s == 0) ? kSideLF : kSideLT;
    Serial.print(s == 0 ? F("R1 ") : F("R2 "));
    Serial.print(cfg.preset);
    Serial.print(F(": "));
    Serial.print(cfg.freqMHz, 3);
    Serial.print(F(" MHz, BW "));
    Serial.print(cfg.bwKhz, 1);
    Serial.print(F(", SF"));
    Serial.print(cfg.sf);
    Serial.print(F(", CR 4/"));
    Serial.print(cfg.cr);
    Serial.print(F(", hash 0x"));
    Serial.print(cfg.hash, HEX);
    Serial.print(F(", TX "));
    Serial.print(cfg.txPower);
    Serial.print(F(" dBm, RX boost "));
    Serial.println(cfg.rxBoost ? F("on") : F("off"));
  }
  if (kSideLF.presetId == PRESET_LF && kSideLF.hash != 0x08)
    Serial.println(F("WARNING: LongFast hash != 0x08"));
  if (kSideLT.presetId == PRESET_LT && kSideLT.hash != 0x76)
    Serial.println(F("WARNING: LongTurbo hash != 0x76"));

  pinMode(SW1_TX, OUTPUT);
  pinMode(SW1_RX, OUTPUT);
  pinMode(SW2_TX, OUTPUT);
  digitalWrite(SW1_TX, LOW);
  digitalWrite(SW1_RX, LOW);
  digitalWrite(SW2_TX, LOW);

  radioSPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, R1_CS);

  char lbl1[28], lbl2[28];
  snprintf(lbl1, sizeof(lbl1), "R1 %s ", kSideLF.preset);
  snprintf(lbl2, sizeof(lbl2), "R2 %s ", kSideLT.preset);
  bool ok1 = beginRadio(radio1, kSideLF, lbl1);
  bool ok2 = beginRadio(radio2, kSideLT, lbl2);
  if (!ok1 || !ok2) {
    Serial.println(F("HALT: radio init failed. Power-cycle."));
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
  Serial.println(F("LED: green=RX red=TX, blinks=radio#"));

  // Default: BOTH radios (Stage B). '1' / '2' narrow to one side.
  if (listen1)
    startRx(radio1, femRx1, "R1");
  if (listen2)
    startRx(radio2, femRx2, "R2");

  Serial.println(F("Listening: BOTH radios. h=help"));
  prefs.begin("multipass", true);
  wifiSsid = prefs.getString("wssid", "");
  wifiPass = prefs.getString("wpass", "");
  prefs.end();
  adoptWifiCreds();
  if (wifiSsid.length() > 0) {
    Serial.print(F("WiFi: connecting to "));
    Serial.println(wifiSsid);
    wifiBegin();
  } else {
    Serial.println(F("WiFi: not configured — press w"));
  }
  improvState = wifiSsid.length() ? 4 : 2;
  improvSend1(1, improvState);  // Improv boot state packet
  lastStatsMs = millis();
}

void loop()
{
  serviceBeacon();
  dlService();
  if (Serial.available()) {
    char c = (char)Serial.read();
    if (improvChar(c)) {
      // consumed by Improv provisioning
    } else if (mqttPromptChar(c)) {
      // consumed by the MQTT broker prompt
    } else if (wifiPromptChar(c)) {
      // consumed by the WiFi credential prompt
    } else switch (c) {
    case '1':
      listen1 = true;
      listen2 = false;
      flag1 = false;
      flag2 = false;
      clearQueueFor(2);  // R2 out of service: drop its queued TX
      startRx(radio1, femRx1, "R1");
      Serial.print(F("Now listening: R1 / "));
      Serial.println(kSideLF.preset);
      break;
    case '2':
      listen1 = false;
      listen2 = true;
      flag1 = false;
      flag2 = false;
      clearQueueFor(1);  // R1 out of service: drop its queued TX
      startRx(radio2, femRx2, "R2");
      Serial.print(F("Now listening: R2 / "));
      Serial.println(kSideLT.preset);
      break;
    case 'b':
      listen1 = listen2 = true;
      flag1 = false;
      flag2 = false;
      startRx(radio1, femRx1, "R1");
      startRx(radio2, femRx2, "R2");
      Serial.println(F("Now listening: BOTH"));
      break;
    case 's':
      printStats();
      break;
    case 'c':
      seenClear();
      Serial.println(F("seen-table cleared"));
      break;
    case 'a':
      colorOn = !colorOn;
      Serial.print(F("ANSI colour "));
      Serial.println(colorOn ? F("ON") : F("OFF"));
      break;
    case 'r':
      forwardOn = !forwardOn;
      if (!forwardOn)
        clearQueue();
      Serial.print(F("Forwarding "));
      Serial.println(forwardOn ? F("ON") : F("OFF"));
      break;
    case 'm':
      mqttPromptStart();
      break;
    case 'w':
      wifiPromptStart();
      break;
    case 'p':
      prefs.begin("multipass", false);
      prefs.putString("setpin", "1234");
      prefs.end();
      settingsPin = "1234";
      sessionToken[0] = 0;
      Serial.println(F("Settings code reset to 1234; locked."));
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
  serviceTxQueue();
  improvService();
  wifiService();
  mqttService();
  meshMqttService();
  if (rebootDueMs && (int32_t)(millis() - rebootDueMs) >= 0) {
    Serial.println(F("Rebooting..."));
    Serial.flush();
    ESP.restart();
  }
  noiseService();

  if (millis() - lastStatsMs > 60000) {
    lastStatsMs = millis();
    printStats();
  }
  delay(5);
}
