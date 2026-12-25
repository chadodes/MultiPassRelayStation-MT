# Multipass Relay Station

**A dual-radio Meshtastic preset bridge for the LilyGO T-LoRa Dual.**
One station, two LoRa radios, two channels — merged into a single
logical mesh. By default it bridges the **LongFast** public channel
(906.875 MHz, Canada) and the **LongTurbo** public channel
(908.750 MHz, US), but each radio can run any of the 16 Meshtastic
modem presets.

<!-- TODO screenshot refresh: demo.gif predates 0.12.8 (marketplace / TX UI / MQTT settings not shown) -->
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

The station serves a live web dashboard on the LAN at
**http://meshtoy.local** (mDNS + DHCP hostname `meshtoy`; stats are
open, controls sit behind a 4-digit code):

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
  hash shown), per-radio TX-power controls (−9 to +22 dBm) in the
  dashboard TX UI, RX boosted gain toggles, a live Forwarding
  ON/OFF switch, and the station name fields. Saved to NVS; radio
  changes apply on reboot. On serial-adapter power keep TX at
  11 dBm or lower; 22 dBm needs a real 5 V supply.
- **MeshToys marketplace** — this station is a MeshToys base: from
  the dashboard it browses the [MeshToys](https://github.com/chadodes/MeshToys)
  catalog, downloads a toy firmware, verifies it (size, SHA-256,
  identity marker, image structure), installs it into the idle app
  slot, and can switch/launch it — and switch back, fully offline
  once installed. Wi-Fi credentials are kept in the shared MeshToys
  credential escrow, so the incoming firmware adopts them instead
  of booting stranded.
- **Dual MQTT** — two MQTT feeds at once: a public-map uplink
  (MapReport, so the station can appear on public Meshtastic maps)
  and a Home Assistant feed via MQTT discovery (health/traffic
  stats, Last-Will availability — setup in
  [docs/home-assistant.md](docs/home-assistant.md)).

<!-- TODO screenshot refresh: dashboard-traffic.png predates 0.12.8 -->
![Live traffic — a two-way conversation across the bridge](docs/images/dashboard-traffic.png)

*The station introduces itself, takes a "Hello Mesh" out on both
channels, and the replies come back across the bridge.*

<!-- TODO screenshot refresh: settings.png predates 0.12.8 (TX UI / MQTT / marketplace not shown) -->
![Settings unlocked — presets, gain knobs, and the forwarding switch](docs/images/settings.png)

<!-- TODO screenshot: docs/images/marketplace.png — MeshToys marketplace / catalog card -->
![MeshToys marketplace](docs/images/marketplace.png)

<!-- TODO screenshot refresh: ha-dashboard.png predates 0.12.8 -->
![Home Assistant dashboard](docs/images/ha-dashboard.png)

<!-- TODO screenshot: docs/images/mqtt-settings.png — dual MQTT (public map + Home Assistant) settings -->
![MQTT settings](docs/images/mqtt-settings.png)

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
  at `0x0` with esptool at 460800 baud — or use the web flasher,
  which also provisions Wi-Fi over **Improv**. Credentials are never
  compiled in.
- **Wi-Fi setup** — Improv (web flasher) or serial `w`
  scan-and-pick: the station scans, you pick the network and enter
  the password, and credentials are saved only after a successful
  connect — a wrong password restores the previous network and
  saves nothing. Saved credentials are mirrored into the MeshToys
  escrow for the other toys.

Serial console keys: `1` / `2` / `b` listen on Radio 1 / Radio 2 /
both · `s` stats · `r` forwarding on/off · `a` ANSI colour ·
`w` WiFi setup · `p` reset the settings code · `h` help.

## Firmware

Current release: **v0.12.8** — a MeshToys base station (see the
marketplace note above); the catalog entry is in
[MeshToys](https://github.com/chadodes/MeshToys) (`toys.json`).
App image `multipass-stage-e-v0.12.8-app.bin`, 1,299,936 B,
SHA-256 `8e5adbc79bc3019c66780f7379a03339a4b2192ab5124b8191e36bf031e4831e`.
See [Releases](https://github.com/chadodes/MultiPassRelayStation-MT/releases)
for factory and app bins. Each stage of the build is a
self-contained PlatformIO project in its own folder
(`stage-a-sniffer/` … `stage-e-settings/`, the current firmware),
with its own README. `SPEC.md` carries the full design and the
stage-by-stage build log.

**Building:** PlatformIO with the pioarduino platform (55.03.312),
RadioLib 7.8.1, and Adafruit NeoPixel. The vendored `lib/` copies
used for the offline builds aren't committed — a fresh clone
resolves RadioLib via `lib_deps`; pin 7.8.1 for an exact match with
the shipped builds.

## If you like this project, you may also like my other projects

- **[Multipass Relay Station (MeshCore)](https://github.com/chadodes/MultiPassRelayStation-MC)** —
  the MeshCore sibling station: dual-radio profile bridge with the
  same dashboard, marketplace, and protocol switcher.
- **[MeshToys](https://github.com/chadodes/MeshToys)** — the
  firmware marketplace/catalog this station installs toys from
  (companion, repeater + companion, and scanner toys included).
- **[Meshtastic for the T-LoRa Dual](https://github.com/chadodes/TLoRa-Dual-Meshtastic)** —
  a Meshtastic firmware variant for the same board: boot-time radio
  select between the indoor and outdoor antennas, full Meshtastic
  app support. Flash it from your browser with the
  [web flasher](https://chadodes.github.io/TLoRa-Dual-Meshtastic/).
- **[MeshCore for the T-LoRa Dual](https://github.com/chadodes/TLoRa-Dual-MeshCore)** —
  a MeshCore port for the same hardware: companion and repeater
  firmware that use both radios, with Wi-Fi and Bluetooth
  transports, plus the MeshToys companion and repeater + companion
  toys. Browser flashing at the
  [web flasher](https://chadodes.github.io/TLoRa-Dual-MeshCore/).

---

Designed by Chad Ringström, 2026 · Niverville, Manitoba
