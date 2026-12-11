# Multipass Relay Station

**A dual-radio Meshtastic preset bridge for the LilyGO T-LoRa Dual.**
One station, two LoRa radios, two channels — merged into a single
logical mesh. By default it bridges the **LongFast** public channel
(906.875 MHz, Canada) and the **LongTurbo** public channel
(908.750 MHz, US), but each radio can run any of the 16 Meshtastic
modem presets.

![Multipass Relay Station dashboard — unlocking the settings](docs/images/demo.gif)

## How it works

- **Packet-level forwarding.** The bridge never decrypts to forward.
  Both default channels share Meshtastic's published default PSK, so
  a forwarded packet only needs its 1-byte channel hash (header
  offset 13) rewritten — everything else passes through untouched.
- **One rule does it all.** First sighting of a (from, id) pair →
  transmit once on *each* side (cross-side bridge first, then
  same-side repeat, hop_limit − 1). Every later sighting → drop.
  That single rule, backed by a 256-entry seen-table with a 5-minute
  expiry, is the repeater, the bridge, and the loop prevention.
- **Good citizen.** Per-side TX duty cap, per-direction bridge rate
  limit, listen-before-talk deferral, and repeat suppression (if
  another node repeats first, the queued repeat is cancelled;
  bridges are never cancelled).
- **Standalone firmware.** Written directly on RadioLib — not a
  Meshtastic fork (Meshtastic is single-radio). It speaks just
  enough of the protocol to relay, decode for display, and
  originate its own packets.

## The dashboard

The station serves a live web dashboard on the LAN (stats are open;
controls sit behind a 4-digit code):

- **Per-radio cards** — received / transmitted / bridged / new /
  duplicate counters, noise floor, channel utilisation, last packet
  detail (RSSI / SNR / hop).
- **Live Traffic terminal** — a retro green terminal decoding
  channel traffic in real time: texts, positions, and nodeinfo,
  with sender names learned from the mesh and Manitoba-time stamps.
  GPS coordinates render as links that open Google Maps. An
  optional two-tone chime sounds on incoming messages.
- **Messaging** — send broadcast texts *as the station* on Radio 1,
  Radio 2, or both.
- **Identity** — the station announces itself (nodeinfo) on both
  channels ~20 s after boot and hourly, under a name you choose.
- **Settings (code-protected)** — per-radio preset dropdowns (all
  16 Meshtastic presets, with frequency / BW / SF / CR and channel
  hash shown), TX-power "gain knobs" (−9 to +22 dBm), RX boosted
  gain toggles, a live Forwarding ON/OFF switch, and the station
  name fields. Saved to NVS; radio changes apply on reboot.

![Live traffic — a two-way conversation across the bridge](docs/images/dashboard-traffic.png)

*The station introduces itself, takes a "Hello Mesh" out on both
channels, and the replies come back across the bridge.*

![Settings unlocked — presets, gain knobs, and the forwarding switch](docs/images/settings.png)

## Hardware notes

**Get the board:** [T-LoRa Dual at LilyGO](https://www.lilygo.cc/3cbm9h) — *affiliate link: buying through it supports this project at no extra cost to you.*

**Board docs:** [LilyGO T-LoRa Dual wiki](https://wiki.lilygo.cc/products/t-lora-series/t-lora-dual/) — official pinout, specs, and schematic.

- **Board:** LilyGO T-LoRa Dual — ESP32-PICO-D4 with **two Semtech
  LR1121** radios on one SPI bus, an AT2401 FEM per radio, and a
  WS2812 status LED (blink count = radio, green = RX, red = TX).
- **High-power PA only.** The board's antenna path is wired to the
  LR1121's HP PA; the LP PA is unrouted. Firmware must force the
  high-power PA (> 14 dBm) — this build always does.
- **LDO, not DC-DC.** The board is LDO-designed; DC-DC regulator
  mode wedges the radios. Firmware forces LDO mode.
- **Power matters.** High-power TX pulls hard bursts — use a solid
  5 V supply with short leads. Thin USB leads caused brownouts and
  SPI timeouts during development.
- **Flashing** is over the 4-pin 3.3 V TTL UART (no USB on the
  board): hold BOOT while powering up, then flash the factory image
  at `0x0` with esptool at 460800 baud. WiFi credentials are set
  over serial after flashing (key `w`) — they are never compiled in.

Serial console keys: `1` / `2` / `b` listen on Radio 1 / Radio 2 /
both · `s` stats · `r` forwarding on/off · `a` ANSI colour ·
`w` WiFi setup · `p` reset the settings code · `h` help.

## Firmware

Current release: **rev 0.9.1** — OTA firmware updates proven both directions 2026-12-05; app0 = 0.9.1, app1 = 0.9.0 fallback — see
[Releases](https://github.com/chadodes/MultiPassRelayStation-MT/releases)
for the factory bins (plus an archive release with every earlier
stage build). Each stage of the build is a self-contained
PlatformIO project in its own folder (`stage-a-sniffer/` …
`stage-e-settings/`, the current firmware), with its own README.
`SPEC.md` carries the full design and the stage-by-stage build log.

**Building:** PlatformIO with the pioarduino platform (55.03.312),
RadioLib 7.8.1, and Adafruit NeoPixel. The vendored `lib/` copies
used for the offline builds aren't committed — a fresh clone
resolves RadioLib via `lib_deps`; pin 7.8.1 for an exact match with
the shipped builds.

## Roadmap

- **Home Assistant via MQTT** — ✅ built in rev 0.7.0: the station
  publishes its health and traffic stats (counters, noise floor,
  utilisation, forwarding state, uptime, last decoded message) to
  Home Assistant via MQTT discovery, with Last-Will availability
  so a dead station goes unavailable in HA within seconds — the
  hook for a silence alert. Setup guide:
  [docs/home-assistant.md](docs/home-assistant.md). Still open
  from SPEC.md §8: originated telemetry beacons.

## If you like this project, you may also like my other projects

- **[Meshtastic for the T-LoRa Dual](https://github.com/chadodes/tlora-dual-meshtastic)** —
  a Meshtastic firmware variant for the same board (the first for a
  classic-ESP32 + LR1121 variant): boot-time radio select between
  the indoor and outdoor antennas, full Meshtastic app support.
  Flash it from your browser with the
  [web flasher](https://chadodes.github.io/tlora-dual-meshtastic/).
- **[MeshCore for the T-LoRa Dual](https://github.com/chadodes/lilygo-dual-mesh)** —
  a MeshCore port for the same hardware: companion and repeater
  firmware that use both radios, with Wi-Fi and Bluetooth
  transports. Browser flashing at the
  [web flasher](https://chadodes.github.io/lilygo-dual-mesh/).
## Firmware revisions and bin naming (decided 2026-12-02)

Release bins are named `multipass-stage-<x>-v<rev>.bin` and the same
revision prints in the firmware's boot banner. The minor number is
the stage: A = 0.1, B = 0.2, C = 0.3, D = 0.4, E = 0.5; **1.0.0** is
the complete bridge. The patch number bumps for every build handed
over within a stage (0.2.0 = first Stage B build, 0.2.1 = + LED
feedback and serial colour, …). Named bins live in their stage's
project folder, next to the source.

---

Designed by Chad Ringström, 2026 · Niverville, Manitoba

