# MultiPassRelayStation-MT — Design Spec v0.2 — DRAFT

Repo renamed 2026-12-06: **MultiPassRelayStation-MT** (originally MultipassRelayStation, Chad's pick 2026-12-01).

Drafted 2026-12-01 (Chad's idea, same evening). Status: draft for Chad's
review — nothing here is locked yet.
Revised 2026-12-01 (v0.2: per-radio preset selection in the web UI,
§7/§10 — Chad's request). Companion project to the T-LoRa Dual
Meshtastic/MeshCore ports; reuses everything learned on that board.

## 1. Purpose

US Meshtastic users are migrating to the **LongTurbo** modem preset while
Canadian users remain on **LongFast**. The two presets are different
"channels" in every sense — different frequency, bandwidth, and coding
rate — so a stock node on one cannot hear the other at all. The two meshes
are drifting apart.

This project turns a LilyGO T-LoRa Dual (one ESP32-PICO-D4, **two**
LR1121 radios) into a **relay-only bridge station**: it listens on both
presets, repeats traffic on the side it heard it on (normal repeater
behaviour), and re-transmits it on the other preset (the bridge). The two
meshes merge into one logical mesh for the public channels.

## 2. Why this works (protocol facts, verified 2026-12-01)

All facts below were read out of Chad's own Meshtastic 2.8.3 source tree
(`~/workspace/lora/meshtastic/`), not from memory:

- An on-air Meshtastic packet is a fixed **16-byte header** followed by an
  encrypted payload. Header layout (offsets in bytes):
  `to` 0–3 · `from` 4–7 · `id` 8–11 · `flags` 12 · `channel` 13 ·
  `next_hop` 14 · `relay_node` 15.
- `flags` bits: hop_limit = bits 0–2 (mask 0x07), want_ack = 0x08,
  via_mqtt = 0x10, hop_start = bits 5–7 (mask 0xE0).
- The payload is AES-CTR encrypted with the **channel PSK**; the nonce is
  built from the packet `id` and `from`. Both public channels ("LongFast"
  and "LongTurbo") use the **same default PSK**
  (`d4 f1 bb 3a 20 29 07 59 …`, 16 bytes). Therefore the ciphertext of a
  packet is **identical on both channels** — a bridge never needs to
  decrypt or re-encrypt anything.
- The only header byte that differs between the channels is offset 13,
  the **channel hash**: `xorHash(channel name) XOR xorHash(PSK bytes)`
  (Channels.cpp `generateHash`). A receiving node drops packets whose
  hash matches none of its channels — which is why a dumb RF repeater
  cannot work, and why rewriting this one byte can.
- Radio parameters (MeshRadio.h `modemPresetToParams`, US region):

  | | LongFast | LongTurbo |
  |---|---|---|
  | Centre freq (default primary slot) | 906.875 MHz | 908.750 MHz |
  | Bandwidth | 250 kHz | 500 kHz |
  | Spreading factor | 11 | 11 |
  | Coding rate | 4/5 | **4/8** |
  | Sync word | 0x2B | 0x2B |
  | Preamble | 16 | 16 |

  Frequencies are the values Chad's own nodes log on the US/Canada
  region plan; both become config constants (see §10).
  Note the coding-rate difference — LongTurbo is 4/8 in current firmware,
  not 4/5. Getting any of BW/SF/CR/sync-word wrong means the radio never
  even syncs to a real Meshtastic packet. (Chad's earlier RadioLib bench
  sketches used library defaults and talked only to each other; this
  firmware must replicate Meshtastic's exact settings.)
  The firmware's parameter table covers **every** Meshtastic preset, not
  just these two — §7 lets each radio be assigned any preset, so
  LongFast/LongTurbo is the shipped default pair, not a hardcoding. The
  full table is lifted from `modemPresetToParams` at build time.

- **Scope limit that follows from the above:** the bridge can only carry
  channels whose PSK it knows — in practice the two **default public
  channels**. Private/PSK'd channels cannot be bridged by this design,
  by anyone, without their keys. v1 bridges the primary channel of each
  preset only.

## 3. Platform (all known quantities from the Nov 2026 board work)

- LilyGO T-LoRa Dual, ESP32-PICO-D4, 4 MB flash.
- Shared SPI: MISO 33, MOSI 32, SCK 25.
  Radio 1: CS 27, IRQ 37, RST 26, BUSY 36, FEM TX 14 / RX 10.
  Radio 2: CS 13, IRQ 34, RST 21, BUSY 39, FEM TX 15 / RX 9 —
  **GPIO 9 is a flash pin and is never driven**; the Nov 28 gating test
  proved Radio 2 receives fine without it.
- **Force LDO regulator mode** on both LR1121s after begin (the board has
  no DC-DC inductor; DC-DC mode is the original TX-failure root cause).
- **Force the high-power PA** (>14 dBm; the LP PA output is unrouted on
  this board). TX power 22 dBm. TCXO 1.6 V.
- Status LED: WS2812 NeoPixel on GPIO 5. BOOT button GPIO 0.
- Power: this is a fixed relay station — mains power via a *good* 5 V
  supply with short leads. The board draws ~313 mA in TX bursts; the
  thin-lead brownout saga (−705/−707 wedges) must not be re-created.
  Antennas connected before power, always.
- Radio 1 = indoor antenna, Radio 2 = outdoor antenna (existing
  convention on Chad's board).

## 4. Forwarding rules (the core algorithm)

One rule covers repeating, bridging, and loop prevention:

> **The first time the station sees a packet, it transmits it once on
> each side. Every later sighting, it does nothing.**

Per received packet, in order:

1. **Validate.** Length ≥ 17 and ≤ max LoRa payload; header `channel`
   byte equals the receiving side's expected hash. Anything else is
   counted and dropped. (This also rejects our own transmissions heard
   cross-side and foreign-preset traffic.)
2. **Dedup.** Key = (`from`, `id`). If the key is in the seen-table,
   drop (count as a duplicate). Otherwise insert it with a timestamp.
3. **Hop gate.** If hop_limit (flags & 0x07) is 0, stop — the packet has
   reached its intended range. No repeat, no bridge. (It still counts
   as seen.)
4. **Queue two transmissions** of the packet with hop_limit decremented
   by 1 (hop_start and all other bytes unchanged; `relay_node` and
   `next_hop` pass through unchanged in v1):
   a. **Cross-side first:** on the other radio, with the `channel` byte
      rewritten to that side's hash and that side's RF parameters.
   b. **Same-side repeat:** on the receiving radio, hash byte unchanged.
5. **Suppression.** If, while the same-side repeat is still queued, the
   same packet is heard again on that side (another repeater beat us),
   cancel the same-side repeat. The cross-side transmission is **never**
   cancelled — no other station can do it. (Heard-again packets are
   already dropped by rule 2; the queue entries carry state so the
   canceller can find them.)
6. **Arbitration.** Never transmit on both radios at once — one shared
   SPI bus, and a 22 dBm transmission 1.875 MHz away deafens the other
   receiver anyway. Transmissions are serialised through one queue.
   Before each transmission: a randomised backoff (Meshtastic-style,
   ~200–800 ms) and a listen check — if the target side is mid-reception
   (preamble detected), defer and retry. After transmitting, return the
   radio to RX immediately.
7. **Airtime guard.** Per-side rolling TX-duty cap (default ~10%) plus a
   configurable per-direction bridge rate limit (packets/minute). The
   risk direction is LongTurbo → LongFast: the fast side's traffic costs
   ~2× the airtime on the slow side. When a cap trips, drop and count —
   never queue indefinitely.

## 5. Seen-table

- Key: 64-bit (`from` << 32 | `id`). Ring buffer of the last **256**
  keys with millisecond timestamps; entries expire after **5 minutes**.
- 256 entries × 16 B ≈ 4 KB RAM — trivial. The expiry window comfortably
  exceeds real flood propagation times, so late echoes still get caught.

## 6. Radio configuration

- Two RadioLib `LR1121` instances on the shared SPI bus; a mutex wraps
  every SPI transaction (RX interrupt handlers included).
- Per-side config from the §2 table: frequency, BW, SF, CR, sync word
  0x2B, preamble 16, explicit header, CRC on, LDRO as required by
  SF11/BW250 (RadioLib derives it the same way Meshtastic does — verify
  against a real packet in Stage A).
- FEM handling mirrors the Meshtastic port: TX pin high to transmit,
  RX pin high to receive, both low at idle; Radio 2's RX FEM pin is
  never driven (§3).
- Both radios sit in continuous RX whenever not transmitting.

## 7. Status and operator interface (v1)

- **NeoPixel language** (decided 2026-12-02, Chad — replaces the
  colour-per-role scheme from the v0.1 draft): the blink **count**
  names the radio — Radio 1 = 1 blink, Radio 2 = 2 blinks; the
  **colour** names the direction — green = received, red =
  transmitted. One white blink at boot = LED alive. Implemented in
  Stage B (green live; red wired, first used when Stage C transmits).
- **Serial console** (115200): boot log, per-packet debug at a
  configurable verbosity, and a stats dump on demand.
- **WiFi web dashboard** — the primary way to check on the station:
  a self-contained status page (plus a JSON endpoint) showing uptime,
  supply voltage, per-side counters (RX, repeat TX, bridge TX,
  duplicates dropped, hop-gate drops, rate-limit drops), last packet
  per side with RSSI/SNR, **noise floor per radio** (idle-channel RSSI
  sampling), channel-utilisation estimate per side, free heap.
  WiFi credentials are **runtime-set only** (serial command), never
  compiled in — Chad's standing rule from the MeshCore work.
- **Per-radio preset selection (added v0.2, Chad's request):** the web UI
  carries a settings section with one **preset dropdown per radio**,
  Meshtastic-style — LongFast, LongTurbo, LongSlow, LongModerate,
  MediumSlow, MediumFast, MediumTurbo, ShortSlow, ShortFast, ShortTurbo.
  For each radio the firmware derives everything from the chosen preset
  exactly as Meshtastic does: BW/SF/CR from the parameter table, the
  channel name (= the preset name for the public channel), the channel
  **hash** from the name + default PSK, and the **frequency slot** from
  the name hash over the US/Canada region plan. Nothing is hardcoded to
  the LF/LT pair, so the station can be re-purposed to bridge any two
  public presets (or re-pointed if the local mesh migrates again).
  Settings persist in NVS and apply on reboot (save → the station
  restarts itself, same pattern as the Stage 2 radio select). The UI
  refuses to save the same preset+channel on both radios — a bridge to
  itself is a loop machine. Note this makes the web UI a *settings*
  surface, not just read-only status; the §10 LAN-auth default should be
  revisited when this lands.
- WiFi and Bluetooth are otherwise unused; the Meshtastic app does
  **not** connect to this firmware (see §9 for why, and §8 for the
  alternative).

## 8. Telemetry roadmap (v2, not v1)

- **Mesh beacons:** the station originates its own nodeinfo and device
  telemetry packets on **both** presets under its own node number, so it
  appears in the NodeDB (and therefore the Meshtastic app, via any
  connected node) like any other node — uptime, channel utilisation,
  noise floor included. This requires real AES-CTR encryption and
  protobuf encoding of originated packets (the bridge path in §4 never
  encrypts; origination does). Identity: reuse the board's Meshtastic
  node number (!dc47b6d9) — it's the same hardware in a different role.
- **Home Assistant:** publish the §7 stats via MQTT (or the JSON
  endpoint polled by HA), with a silence/dead-station alert. For an
  unattended relay, the alert is the most valuable telemetry of all.
  **Status (2026-12-02): BUILT in rev 0.7.0** — publish-only MQTT
  with discovery (25 entities on one device), 30 s state topic,
  per-text last-message topic, and Last-Will availability (the
  silence alert hooks the resulting `unavailable` state on the HA
  side). Broker settings via serial `m`, NVS-stored. HA-side guide:
  Rev 0.8.0 (2026-12-05) adds a console/graphs bundle on top:
  full app-name descriptors in the terminal, decoded telemetry
  lines, a drag-resizable terminal, and per-radio noise-floor
  history graphs (1h/6h/12h/24h) from a 24 h RAM ring buffer
  (1 sample/min) served at `/noise`. Rev 0.9.0 (2026-12-05) adds OTA
  firmware updates: the existing dual app slots (app0/app1 +
  otadata) host a code-gated web upload (`/update`) and a
  revert (`/revert`); settings in NVS survive updates.
  `docs/home-assistant.md`. Telemetry beacons (above) still open.

## 9. What this firmware is not

- **Not a Meshtastic fork.** Meshtastic's architecture assumes exactly
  one radio interface; embedding the bridge inside it means maintaining
  a fork against a fast-moving upstream. This is a standalone RadioLib
  firmware, like Chad's bench sketches grown up. The board runs either
  this *or* Meshtastic, never both at once — it's a dedicated appliance.
- **Not a node.** In v1 it has no name, originates nothing, and is
  invisible in the app and NodeDBs. It only moves other people's
  packets.
- **Not an MQTT/internet bridge.** RF-local only; no traffic leaves
  over IP.

## 10. Open decisions (Chad's call, defaults proposed)

1. **Antenna assignment.** Default: Radio 2 (outdoor antenna) =
   LongTurbo — the US mesh is the farther, weaker path from Niverville;
   Radio 1 (indoor) = LongFast for the local mesh. Flipping is a
   one-line config change.
2. **Preset pair.** Shipped default: Radio 1 = LongFast, Radio 2 =
   LongTurbo. Frequencies are **not** constants — per §7 each radio's
   frequency slot is computed from its channel name over the US/Canada
   region plan, which yields the observed 906.875 / 908.750 MHz for the
   default pair and stays correct if the pair ever changes.
3. **Rate limits.** Default: generous caps in §4 rule 7, tuned after a
   soak test on the real meshes.
4. **Dashboard access.** Default: open on the LAN (it's a read-only
   status page on a home network), no auth in v1.

## 11. Build plan (staged, each stage bench-verifiable)

- **Stage A — Sniffer.** One radio at a time, RX only. Parse headers,
  print (`from`, `id`, hash, hop_limit, RSSI/SNR) for real LongFast
  traffic; then the same for LongTurbo. Proves the §2 radio parameters
  against the live meshes with zero transmission. *This stage de-risks
  everything else.* — **DONE 2026-12-02:** live valid traffic captured
  on both presets, each radio solo and both concurrently (final tally
  R1 8/8 valid, R2 6/6 valid, 0 hash misses, 0 CRC failures); §2
  parameters verified on air.
- **Stage B — Dual RX + seen-table.** Both radios receiving
  concurrently; dedup logic live; still no TX. Proves shared-SPI
  concurrency and the table under real traffic. (Concurrency half was
  already proven by Stage A's both-radios test, 2026-12-02.) Firmware
  built 2026-12-02 (`stage-b-seentable/`; rev 0.2.1 with LED feedback
  and ANSI serial colour, 399,168 B) — **flash test PASSED 2026-12-02:**
  live traffic classified correctly on both sides (DualBooter repeats
  → NEW then DUP at hop −1; the Super Base Duo's triple broadcasts
  collapsed to 1 NEW + 2 DUP each; counters and table occupancy agreed
  exactly, 0 hash misses, 0 CRC failures). Stage B complete.
- **Stage C — Repeater.** Same-side repeat on one preset only
  (LongFast), hop decrement + suppression live. Verify with two of
  Chad's nodes: no duplicates, no loops. Firmware built 2026-12-02
  (`stage-c-repeater/`, rev 0.3.0, 402,848 B): randomised 250–1000 ms
  backoff, single pending slot (txBusy counter), `r` toggle, ANSI
  colour now OFF by default (`a` enables it — Chad's miniterm console
  renders the codes raw; PuTTY renders them properly). Flash test
  2026-12-02: the repeater WORKS (NEW → TX with hop 5→4, twice,
  counters exact) — one bug: a phantom "too short: 0 bytes" reception
  after every TX (RX handler firing on an empty buffer in the TX→RX
  transition). Fixed in rev 0.3.1 (IRQ state cleared + latched flag
  dropped after TX; zero-length triggers silently re-arm). Retest
  PASSED 2026-12-02: two more NEW → TX cycles (hop 5→4), short=0,
  all counters clean on both radios — **Stage C complete.**
- **Stage D — Full bridge.** Cross-side both directions + airtime
  guards. Verify: a text sent on LongFast appears on a LongTurbo node
  and vice versa; duplicates still zero; 24 h soak. Firmware built
  2026-12-02 (`stage-d-bridge/`, rev 0.4.0, 404,256 B): serialised
  6-job TX queue (bridge due 200–800 ms, repeat 1000–2000 ms),
  preamble listen-check with deferral, duty cap 6 s/min per side +
  bridge rate limit 20/min per direction (drops counted as guard=).
  Flash test PASSED 2026-12-02: both directions bridged first try —
  DualBooter's "bridge test 1" appeared in the Super Base Duo's
  LongTurbo channel, the SBD's "bridge test 2" bridged back and
  showed **Delivered to mesh** (first time ever on LongTurbo; its
  retransmission triples gone). Bonus proof: real nodes on BOTH
  sides relayed the bridged packets onward (echoes heard back at
  hop 3/5 on LT and hop 5/7 on LF, both correctly classified DUP).
  All counters reconciled exactly, guard=0. Remaining: 24 h soak.
- **Stage E — Dashboard.** WiFi status page + JSON + noise-floor
  sampling. Firmware built 2026-12-02 (`stage-e-dashboard/`, rev
  0.5.0, 1,096,176 B): read-only status page at / and /json (uptime,
  per-side counters, last packet with RSSI/SNR, noise floor via
  idle RSSI sampling every ~10 s, channel-utilisation estimate,
  free heap), mDNS at multipass.local, WiFi creds runtime-set via
  serial 'w' into NVS (never compiled in). Supply voltage omitted —
  the board has no rail-sense divider. Flash test PASSED 2026-12-02:
  credentials set over serial (password masked), connected to
  Ringstrom.2.Unifi at 192.168.0.218, dashboard verified in Chad's
  browser AND independently via /json fetched over the LAN (values
  matched exactly) — noise floors −108.9 dBm (LF) / −108.6 dBm (LT),
  utilisation ~1–3% at bench traffic, bridge regression with WiFi
  on passed both directions. Reboot persistence confirmed
  2026-12-02 (power-cycled, rejoined WiFi from NVS on its own;
  verified over the LAN — uptime 40 s, counters zeroed). **Stage E
  complete.** The preset-dropdown settings UI (§7, v0.2) is the
  follow-on step.
- **Stage E rev 0.5.1 — web UI overhaul** (built 2026-12-02,
  `stage-e-webui/`, 1,123,088 B, SHA-256 starts 7589712de5c2d8f1):
  dashboard redesigned in the Opus brochure palette (navy / lime
  #A9D92B / cyan, sampled from the cover), big-number KPI cards,
  in-place updates via /json polling (no page reload). New retro
  green terminal on the page shows decoded channel traffic with
  sender + timestamp: payloads AES-CTR-decrypted with the published
  default key (nonce per Meshtastic's initNonce), minimal protobuf
  decode of Data/User/Position, node names learned from nodeinfo,
  first sightings only, /log endpoint, NTP-synced Manitoba clock
  (uptime stamps before sync). PKI DMs and AEAD channels do not
  decode. Flashed 2026-12-02 — station verified back online on
  0.5.1 via /json. Lesson: the merged factory bin pads the NVS
  region (0x9000–0xE000) with 0xFF, so a factory flash wipes
  stored WiFi creds (Chad re-entered them once); same-family
  upgrades must use the app-only image at 0x10000 to preserve
  NVS. Flash test PASSED 2026-12-02 (Chad: UI and terminal all
  working — "everything is amazing").
- **Stage E rev 0.5.2 — preset / gain settings UI** (built
  2026-12-02, `stage-e-settings/`; app image 1,073,184 B SHA-256
  starts 511118c073f2ce40, factory 1,138,720 B starts
  382dcd6d90ef6150): §7 settings surface. Per radio, NVS-persisted,
  apply-on-reboot: preset dropdown (all 16 usable Meshtastic
  presets; names/BW/SF/CR from the 2.8.3 tables, VERY_LONG_SLOW
  excluded as nameless/parameterless there; freq slot = djb2(name)
  mod round(26 MHz / slot width), US plan — LF 906.875/0x08 and
  LT 908.750/0x76 reproduced exactly), TX-power knob −9…+22 dBm
  (HP PA always forced — the board's only routed PA), RX boosted
  gain toggle. Auth per Chad (2026-12-02): stats open on the LAN,
  settings behind a 4-digit code (NVS, default 1234, changeable on
  the page, serial 'p' resets; RAM session cookie; 5 wrong tries
  → 1-min lockout). Same-preset-on-both refused in page, handler,
  and boot guard. First flash attempt boot-looped (ROM flash
  read err 1000 / ets_main.c 371 — bootloader region overwritten;
  bins verified good, app-only upgrade path benched in favour of
  factory flashes — **superseded 2026-12-05:** the app image had
  been written at 0x0, overwriting the bootloader; app-only at
  0x10000 verified with rev 0.8.0 and is the standard upgrade
  route); recovered by erase + factory flash, 0.5.2
  confirmed running. **Rev 0.5.3** (built 2026-12-02, factory
  1,139,440 B, SHA-256 starts 00b9a198c449f99b): terminal position
  lines render their coordinates as a blue underlined link opening
  Google Maps in a new tab; confirmed running. **Rev 0.5.4**
  (built 2026-12-02, factory 1,141,296 B, SHA-256 starts
  da5387e8d2bd0831): code-protected Forwarding ON/OFF switch in
  the settings card (POST /fwd) flipping the existing forwardOn
  flag live, queue cleared on off, persisted to NVS — the header
  pill reflects it; confirmed running. **Rev 0.5.5** (built
  2026-12-02, factory 1,145,792 B, SHA-256 starts a1c06d48d840):
  web messaging — a code-unlocked Messaging card sends broadcast
  texts as the station (!dc47b6d9) on Radio 1 / Radio 2 / Both
  (full packet build + AES-CTR, KIND_ORIGIN TX jobs, own id
  pre-seeded in the seen-table). Never flashed — superseded by
  **Rev 0.5.6** (built 2026-12-02, factory 1,145,904 B, SHA-256
  starts cc7f0223a8ae): Settings header shows live LOCKED /
  UNLOCKED state instead of "PROTECTED BY A 4-DIGIT CODE".
  Never flashed — superseded by **Rev 0.5.7** (built 2026-12-02,
  factory 1,146,384 B, SHA-256 starts efd75cb940920122): header
  Uptime pill ticks every second (counted in the browser between
  the 5 s /json polls, seeded from uptimeSec); confirmed
  running. **Rev 0.6.0** (built 2026-12-02, factory 1,150,256 B,
  SHA-256 starts df1d14a89d32dfca) — first slice of §8 v2:
  nodeinfo identity beacons on both channels (~20 s after boot,
  then hourly) as !dc47b6d9 with NVS-configurable long/short
  names (Settings boxes, defaults Multipass Relay / MPAS);
  web chime on incoming terminal messages (WebAudio, toggle in
  the Live Traffic header, own traffic excluded); footer credit
  "Designed by Chad Ringström 2026". Confirmed running
  2026-12-02 ("Working Perfectly"). Repo sync 2026-12-02: all
  stage sources + updated README (incl. the Home Assistant /
  MQTT roadmap section) + SPEC pushed to GitHub in 3 commits
  (ecada4d, ef8386c, 72573ab) and verified. Bins published the
  same day via two GitHub Releases (through Chad's Chrome):
  v0.6.0 (current bin, marked Latest) and archive-0.1.0-0.5.7
  (all 15 earlier bins, incl. the two -app images with the
  benched-path warning — superseded 2026-12-05).

## 12. Test checklist (Stage D acceptance)

- [ ] Text LongFast → LongTurbo received exactly once.
- [ ] Text LongTurbo → LongFast received exactly once.
- [ ] No packet ever appears twice on either side (dedup counters agree).
- [ ] Hop_limit decremented exactly once per station pass; hop-0 packets
      never retransmitted.
- [ ] Station's own bridge transmission heard cross-side does not
      re-enter the pipeline (hash + seen-table both reject it).
- [ ] 24 h soak: no watchdog resets, no SPI wedges, heap stable.
- [ ] Dashboard counters match serial counters; noise floor plausible
      vs a Meshtastic node's reported value on the same antenna.
- [ ] Full-rate test: sustained conversation on the fast side does not
      push LongFast TX duty past its cap; drops are counted, not silent.
