# MultipassRelayStation

Relay-only bridge station firmware for the LilyGO T-LoRa Dual
(ESP32-PICO-D4, dual LR1121): merges the Meshtastic **LongFast**
(906.875 MHz) and **LongTurbo** (908.750 MHz) public channels into one
logical mesh.

- Radio 1 listens/repeats/bridges on one preset, Radio 2 on the other.
- Packet-level forwarding only: the bridge never decrypts. Both public
  channels share the default PSK, so a forwarded packet only needs its
  1-byte channel hash rewritten (see SPEC.md §2 for the verified
  protocol facts).
- First-sighting rule: first sight of a (from, id) pair → transmit once
  on each side (hop_limit −1, cross-side first); every later sighting →
  drop. That one rule is the repeater, the bridge, and the loop
  prevention.
- v1 telemetry: WiFi web dashboard + serial stats. The Meshtastic app
  does not connect to this firmware (standalone RadioLib build, not a
  Meshtastic fork).

**Status (2026-12-02):** Stages A–E complete and hardware-verified.
Current firmware is **rev 0.6.0** in `stage-e-settings/` — the full
bridge plus a WiFi dashboard with a decoded-traffic terminal
(clickable GPS coordinates), per-radio preset / TX-power / RX-boost
settings behind a 4-digit code, a live forwarding on/off switch,
web messaging (the station sends broadcast texts as itself), and
nodeinfo identity beacons. See `SPEC.md` §11 for the stage-by-stage
build log and each stage folder's README for its own notes.

## Home Assistant connectivity & MQTT (planned)

Next on the roadmap (SPEC.md §8): the station will publish its
health and traffic stats — per-side counters, noise floor, channel
utilisation, forwarding state, uptime — to **Home Assistant via
MQTT**, so the bridge shows up on the home dashboard like any other
sensor. A companion **silence alert** (HA-side automation watching
for missing reports) will flag it if the station ever stops
reporting, so a dead bridge doesn't go unnoticed on the mesh.

## Building

Each stage folder is a self-contained PlatformIO project
(pioarduino 55.03.312, RadioLib 7.8.1, Adafruit NeoPixel). The
vendored `lib/` copies used for the offline builds aren't in this
repo — a fresh clone resolves RadioLib via `lib_deps`; pin 7.8.1
for an exact match with the shipped builds. Release bins are
attached to GitHub Releases rather than committed.

See `SPEC.md` for the full design.

## Firmware revisions and bin naming (decided 2026-12-02)

Release bins are named `multipass-stage-<x>-v<rev>.bin` and the same
revision prints in the firmware's boot banner. The minor number is the
stage: A = 0.1, B = 0.2, C = 0.3, D = 0.4, E = 0.5; **1.0.0** is the
complete bridge. The patch number bumps for every build handed over
within a stage (0.2.0 = first Stage B build, 0.2.1 = + LED feedback
and serial colour, …). Named bins live in their stage's project
folder, next to the source.
