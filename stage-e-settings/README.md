# MultiPassRelayStation-MT — Stage E rev 0.9.1 (preset / gain settings)

Rev 0.9.0 (2026-12-05) — over-the-air firmware updates. The
partition table has always had two app slots (app0/app1,
1,280 KiB each) + otadata, so no migration was needed. A
Firmware Update card (behind the settings code) accepts the
app-only .bin, writes the idle slot via the ESP32 Update
library, verifies it, and reboots into it; NVS settings are
untouched. A Revert button (shown only when the other slot
holds a valid image) flips the boot slot back. `/json` reports
`ota.slot` / `ota.otherValid`. Also carries rev 0.8.1's heap
percentage in the header pill (lime >= 40% free, amber 20-39%,
red < 20%). App image 1,112,080 B — ~194 KiB of slot headroom.
`multipass-stage-e-v0.9.0-app.bin` SHA-256
d6aebafd902851e1e08982bacd72caa78afcdff9571c5a75861e9ee1a328b69c;
factory `multipass-stage-e-v0.9.0.bin` SHA-256
c073471109227b71847dde567f708a4e1457496f0bad9c88389703ce8a36fcfe.
Confirmed 2026-12-05: 0.9.0 cabled on, then the OTA pipe was
exercised both directions — uploads populated app1 over the
air and Revert flipped the boot slot back and forth between
0.9.0 and 0.9.1 (verified live via /json `ota.slot`).

Rev 0.9.1 (2026-12-05) — widens the OTA file input (the native
control was squeezed by the PIN-box class, clipping the
"No file chosen" text). App image 1,112,144 B,
`multipass-stage-e-v0.9.1-app.bin` SHA-256
a983f939c99c67d207af5254f29699d455ae38c69f72cf5a42321a245db6d62e.
Confirmed running; end state app0 = 0.9.1, app1 = 0.9.0 as
the fallback slot.

Rev 0.8.0 (2026-12-05) — console + graphs feature bundle, built
after the 0.7.1 soak passed (56+ h, counters reconciling):

- **App descriptors:** the terminal names every common Meshtastic
  app (full port table from the 2.8.3 sources) instead of
  "app #N" — store & forward (65), range test, waypoint,
  paxcounter, map report, ATAK, ~30 in all.
- **Decoded telemetry:** telemetry packets expand inline:
  `telemetry: batt 87% · 4.13 V · ch-util 2.9% · air-util 0.8% ·
  up 3d 04:12` for device metrics, or temperature / humidity /
  pressure for environment nodes.
- **Resizable terminal:** drag bar under the Live Traffic
  terminal (140–900 px, default 330 px), size kept per browser.
- **Noise floor history:** each radio card gains a history graph
  under its noise meter with 1h / 6h / 12h / 24h buttons, fed by
  a 24 h ring buffer in firmware (1 sample/min, RAM only) served
  from `/noise`.

`multipass-stage-e-v0.8.0.bin` — factory image, 1,167,968 B,
SHA-256 f36db8198960f8b152ca3f9cfd12ebf0b9a9b88d8cf98fe76511993832edb03c.
Confirmed running 2026-12-05 via an app-only flash at 0x10000 —
WiFi, MQTT, station names, presets and TX powers all survived
in NVS (verified live: MQTT reconnected on its own minutes
after the flash). A serial setup script for factory-flash
recoveries lives in `tools/` (walks the `w` and `m` prompts).

Rev 0.7.1 (2026-12-02) — last-position publishing for the HA Map
card: decoded POSITION packets now also publish
`{"latitude","longitude","from","side"}` (retained) to
`multipass/last_position`, with a matching discovery sensor
(24 entities total) whose latitude/longitude attributes are what
the Home Assistant Map card plots. The updated
`docs/lovelace-multipass.yaml` appends a `type: map` card.
`multipass-stage-e-v0.7.1.bin` — factory image, 1,160,448 B,
SHA-256 starts `267a4add29e45927`. Awaiting flash test.

---

Rev 0.7.0 (2026-12-02) — MQTT for Home Assistant (SPEC §8):
- **Publish-only MQTT** (PubSubClient 2.8, vendored): full stats
  JSON to `multipass/state` every 30 s; decoded texts to
  `multipass/last_message` as they arrive; **MQTT discovery**
  configs republished (retained) on every connect — one HA device
  with 23 entities (forwarding, uptime, WiFi, heap, seen, queue,
  per-radio counters / noise floor / utilisation / preset, last
  message). Availability rides the broker **Last Will**
  (`multipass/availability`), so a dead station goes unavailable
  in HA within seconds.
- Broker settings are runtime-only like the WiFi creds: serial
  **`m`** prompt (host, port, user, password), NVS keys
  mqhost/mqport/mquser/mqpass; blank host disables. `/json` gains
  an `mqtt` status object. HA-side guide (broker setup, silence
  alert automation, Lovelace YAML): `docs/home-assistant.md`.
`multipass-stage-e-v0.7.0.bin` — factory image, 1,159,808 B,
SHA-256 starts `9bda7c5a6a32f7eb`. Confirmed running
2026-12-02 — MQTT connected, entities live in Home Assistant.

---

Rev 0.6.0 (2026-12-02) — the identity update (first slice of
SPEC §8 v2):
- **Nodeinfo beacons**: the station announces itself as
  !dc47b6d9 on both channels ~20 s after boot and hourly
  (meshtastic.User: id, long/short name, hw_model 255
  PRIVATE_HW), via a generalised buildDataPacket() (any
  portnum/payload; text sending refactored onto it). Own id
  pre-seeded in the seen-table; beacons ride KIND_ORIGIN jobs
  and are logged to the terminal.
- **Name settings**: Long name (1–39 chars) + Short name
  (1–4) boxes in Settings, NVS keys lname/sname, saved with
  Save & reboot. Defaults "Multipass Relay" / "MPAS". The
  Messaging header shows the live name.
- **Chime**: CHIME: OFF/ON button in the Live Traffic header.
  WebAudio two-tone ding (1318.5 → 1760 Hz) when a new incoming
  line lands in the terminal; own sends/beacons excluded.
  Off by default and after page reload (browsers need a click
  before audio anyway — the toggle click is the gesture, and
  enabling plays a test ding).
- Footer credit: "Designed by Chad Ringström 2026".
`multipass-stage-e-v0.6.0.bin` — factory image, 1,150,256 B,
SHA-256 starts `df1d14a89d32dfca`.

---

Rev 0.5.7 (2026-12-02, confirmed running): the header Uptime pill now ticks every
second. The page still polls /json every 5 s for data, but the
uptime is counted locally in the browser between polls (seeded
from /json's uptimeSec, resynced each poll) — smooth 1 s tick,
zero extra load on the station. Page-only; includes 0.5.5 +
0.5.6. `multipass-stage-e-v0.5.7.bin` — factory image,
1,146,384 B, SHA-256 starts `efd75cb940920122`.

---

Rev 0.5.6 (2026-12-02, superseded by 0.5.7 unflashed): the Settings card header now shows the
live lock state — LOCKED / UNLOCKED (lime when unlocked) —
instead of the static "PROTECTED BY A 4-DIGIT CODE". Page-only.
Includes everything in 0.5.5 (which was never flashed; the
station was still on 0.5.4). `multipass-stage-e-v0.5.6.bin` —
factory image, 1,145,904 B, SHA-256 starts `cc7f0223a8aea99a`.

---

Rev 0.5.5 (2026-12-02, superseded by 0.5.6 unflashed): web messaging. A Messaging card above
Settings (same 4-digit unlock) sends broadcast Meshtastic texts
AS the station (!dc47b6d9): full packet construction — 16-byte
header (hop 3/3, per-side channel hash), Data protobuf
(TEXT_MESSAGE_APP), AES-CTR with the default key (the terminal
decoder's crypto reversed). Target: Radio 1 / Radio 2 / Both
(one packet id across both sides, pre-inserted into the
seen-table so repeats of our own message return as DUPs and are
never re-forwarded). Origin packets ride the normal TX queue
(new KIND_ORIGIN job: no hop/hash rewrite, duty guard still
applies, listen-before deferral still applies) and are logged
to the terminal as "You -> <preset>: <text>". Max 200 chars.
Sending is an operator action: it works even with forwarding
OFF. `multipass-stage-e-v0.5.5.bin` — factory image, 1,145,792 B,
SHA-256 starts `a1c06d48d8409c49`.

---

Rev 0.5.4 (2026-12-02, confirmed running): web forwarding switch. The Settings card
gains a Forwarding ON/OFF toggle (code-protected, like all
settings) backed by `POST /fwd`: flips the existing `forwardOn`
flag live — no reboot — clears the TX queue on off (same as the
serial `r` key), and persists to NVS key `fwd`, so the state now
survives reboots (previously the serial-only toggle reset to ON).
The header pill (already driven by `/json`'s `forwarding` field)
reflects the state: lime "● Forwarding ON" / grey "● Forwarding
OFF". While OFF the station still receives and logs everything;
it just never transmits.
`multipass-stage-e-v0.5.4.bin` — factory image, 1,141,296 B,
SHA-256 starts `da5387e8d2bd0831`.

---

Rev 0.5.3 (2026-12-02, confirmed running): terminal position lines are clickable —
the coordinates render as a blue underlined link that opens
Google Maps (official `maps/search/?api=1&query=lat,lon` URL) in a
new tab. Page-JS only; log format unchanged.
`multipass-stage-e-v0.5.3.bin` — factory image, 1,139,440 B,
SHA-256 starts `00b9a198c449f99b`. (0.5.2's first flash attempt
boot-looped — ROM "flash read err, 1000" / ets_main.c 371, the
bootloader region had been overwritten; both 0.5.2 bins verified
good afterwards. Recovered by erase + factory flash; 0.5.2 then
ran fine. App-only upgrade flashes are benched — use factory
images at 0x0.) **Corrected 2026-12-05:** the boot loop's cause
was identified — the app image had been written at 0x0,
overwriting the bootloader at 0x1000. App-only flashes at
0x10000 are verified good (rev 0.8.0, settings preserved) and
are the standard upgrade route; factory at 0x0 is for first
installs and recovery.

---

Rev 0.5.2 notes:

The §7 follow-on to Stage E: the dashboard gains a **Settings card**.
Station stats stay open on the LAN (Chad's call, 2026-12-02);
changing settings requires a **4-digit code**. Bridge behaviour is
unchanged from Stage D/E.

## Settings (per radio, NVS-persisted, apply-on-reboot)

- **Preset dropdown** — all 16 usable Meshtastic modem presets.
  Names / BW / SF / CR are Meshtastic 2.8.3's own table
  (`modemPresetToParams`, `DisplayFormatters` — LONG_MODERATE's
  channel name is "LongMod"). VERY_LONG_SLOW is excluded (in 2.8.3
  it has no channel name or parameters of its own). Frequency and
  channel hash derive from the preset exactly as Meshtastic does:
  slot = djb2(name) % round(26 MHz / slot width), US band plan.
  Verified: LongFast → 906.875 MHz / hash 0x08, LongTurbo →
  908.750 MHz / hash 0x76. The same preset on both radios is
  refused by the page, the save handler, and a boot-time guard.
- **TX power "gain" knob** — a rotary knob per radio (drag / scroll
  / ± buttons), −9…+22 dBm. The firmware always forces the
  high-power PA (`setOutputPower(p, true)`), the only PA routed to
  the antenna on this board, so the knob can never select the
  unrouted low-power PA. (LoRa RX has no continuous gain control —
  sensitivity is set by BW/SF and the receiver AGC — so the receive
  side gets the binary **RX boosted gain** toggle instead.)
- **RX boosted gain** checkbox per radio (`setRxBoostedGainMode`).

## Auth model

- `POST /unlock` with the 4-digit code → RAM-only session cookie
  (`mpauth`, HttpOnly). Reboot re-locks. `POST /lock` ends it.
- Code stored in NVS (`setpin`), **default 1234**, changeable from
  the settings page (optional "New code" field on save), resettable
  from serial with the **`p`** key (also locks web sessions).
- 5 wrong codes → 1-minute unlock lockout.
- `POST /settings` requires the cookie; validates ranges and the
  same-preset rule server-side; saves to NVS; reboots after ~1 s.

## Builds

- `multipass-stage-e-v0.5.2.bin` — factory image, 1,138,720 B,
  SHA-256 starts `382dcd6d90ef6150` (first install / family switch).
- `multipass-stage-e-v0.5.2-app.bin` — app-only image, 1,073,184 B,
  SHA-256 starts `511118c073f2ce40`. **Use this for upgrades**
  (flash at 0x10000) so NVS (WiFi creds + settings) survives.

## Flash test checklist

1. `write_flash 0x10000 multipass-stage-e-v0.5.2-app.bin` — no
   erase; WiFi should reconnect without re-entering creds.
2. Boot serial shows both radios' preset / freq / hash / TX power /
   RX boost (defaults LongFast + LongTurbo, 22 dBm, boost off).
3. Dashboard loads with stats visible and **no** code asked; the
   Settings card at the bottom shows the lock screen.
4. Unlock with **1234** → dropdowns (16 presets), knobs at 22 dBm,
   boost toggles appear. (Optional: 5 wrong codes trigger the
   1-minute lockout message.)
5. Turn R1's knob down to ~10 dBm → Save & reboot → serial and
   dashboard show 10 dBm; bridge regression (texts cross both
   ways). Set it back to 22 when done testing.
6. Optional: swap R2 to another preset and back (its mesh goes
   quiet while mismatched — expected). Optional: change the code
   via "New code" on a save; serial `p` resets it to 1234.

## v0.10.0 — on-device protocol switcher

Built with the MeshCore station's 0.7.0. Each firmware
carries a marker string ("multipass-proto:meshtastic
rev:0.10.0"); the dashboard's Firmware card can now store
the partner station's app image in the board's SPIFFS
partition (the 1,408 KiB spiffs slot both builds share) and
switch protocols with one tap — no internet, no NAS,
nothing to carry. Switch logic: partner marker found in
the other app slot → boot flip; else a stored partner image
→ flash it into the other slot; else a valid older build in
the other slot → boot it. Storing validates the upload
(standalone app image segment walk + partner marker), so
factory images are refused. The store also restores one-tap
switching after a normal update overwrites the partner's
slot.
Rev 0.11.1: loader hostname is now meshtoy.local (mDNS + DHCP), per MeshToys spec 6.5.
Rev 0.11.2: marketplace staging fix - the store holds one image, so a download now frees the stored partner first (the 1,408 KiB store cannot hold both), and stream writes are checked byte-for-byte.
Rev 0.11.3: marketplace marker scan rewritten as a binary-safe memcmp scan (the String-based scan could not see past NUL bytes, so downloads failed the identity check), and all marker scanners now require a plausible version after the marker so a firmware cannot match its own embedded search string.
