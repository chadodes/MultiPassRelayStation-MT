# Stage E — WiFi dashboard — MultipassRelayStation

Stage E of the build plan (SPEC.md §11), rev 0.5.0. The Stage D
bridge, plus the SPEC §7 operator surface: a **WiFi web dashboard**.

## The dashboard

- **`/`** — a self-contained status page (auto-refreshes every 5 s):
  uptime, forwarding state, free heap, seen-table and TX-queue
  depth, WiFi SSID/IP/RSSI, and per radio: preset + frequency, the
  full counter set (RX, valid, new, dup, TX, bridge TX, suppressed,
  queue-full, guard drops, hop-0), **noise floor**, **channel
  utilisation** over the last 60 s (RX + TX airtime), and the
  **last packet** heard (from/id, hop, length, RSSI, SNR, age).
- **`/json`** — the same data as JSON, for scripts and the future
  Home Assistant / MQTT work (SPEC §8).
- Reachable at the station's DHCP address or **http://multipass.local/**
  (mDNS). The page is **read-only** — nothing can be changed over
  HTTP in this stage. (The preset-dropdown settings UI is a separate
  later step; it reopens the LAN-auth question in SPEC §10.)
- SPEC §7 also lists *supply voltage*: omitted, deliberately. This
  board has no rail-sense divider, so there is nothing truthful to
  display — the field will appear if a future board revision adds
  one.

## WiFi credentials — runtime-set only

Never compiled in (Chad's standing rule). Set them once over serial:

1. Press **`w`** in the serial console.
2. Type the SSID, Enter. Type the password, Enter (it echoes back
   as `*` characters).
3. The firmware saves both to NVS and connects immediately. On
   every later boot it reconnects on its own; if the connection
   drops, it retries every 30 s. Press `w` again to change them.

## Noise floor

Every ~10 s, each listening radio's instantaneous channel RSSI is
sampled (without leaving RX) and smoothed with an EMA. A sample
that lands on a neighbour's packet blips the average briefly —
it's a floor *estimate*, not a spectrum analyser. Expect roughly
−100 dBm territory on a quiet channel; a much higher reading on
one side only would be worth investigating (local interference).

## Build & flash

```sh
cd ~/workspace/lora/mesh-bridge/stage-e-dashboard
~/.platformio/penv/bin/pio run
```

Flash `multipass-stage-e-v0.5.0.bin` at 0x0 on COM4 as usual — no
erase (same family/layout; the image is bigger than Stage D's
because the WiFi stack is now linked in, ~1.1 MB total). Antennas
on, good 5 V supply — WiFi transmit bursts add to the two radios'
draw.

## First run (Stage E acceptance)

1. Boot: banner reads Stage E rev 0.5.0; a
   `WiFi: not configured — press w…` line appears.
2. Press `w`, enter SSID + password. Expect `Saved. Connecting to…`
   then, within seconds, `WiFi connected — dashboard at http://…`.
3. Open the dashboard: uptime counting, Forwarding ON, counters at
   zero, WiFi RSSI shown. Open `/json` and confirm it parses.
4. Wait ~30 s: noise-floor values appear for both radios.
5. **Regression check (the important one):** repeat one bridge
   test each way (`bridge test 3` from DualBooter, `bridge test 4`
   from the Super Base Duo). Messages must still cross, and the
   dashboard should show the counters moving — `br=` up on both
   sides, last-packet rows updating with RSSI/SNR. WiFi must not
   disturb the bridge.
6. Power-cycle the board: it should boot and reconnect to WiFi by
   itself, no `w` needed — credentials persisted.
