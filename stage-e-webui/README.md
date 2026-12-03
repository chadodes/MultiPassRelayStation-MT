# MultipassRelayStation — Stage E rev 0.5.1 (web UI overhaul)

Stage E (0.5.0) firmware with a fully redesigned dashboard and a live
traffic terminal. Bridge behaviour is unchanged from Stage D/E.

## What changed

- **Modernised dashboard** (still read-only, still no settings over
  HTTP). Palette sampled from Chad's Opus brochure cover: deep navy
  gradient + faint grid, lime `#A9D92B` (sampled `#A0D020`), cyan
  `#2BB7C6`, royal blue card borders. Big-number KPI cards per radio
  (Received / Transmitted / Bridged / New / Duplicates), noise-floor
  and channel-utilisation meters, last-packet line, status pills in
  the header. The page no longer reloads itself — it polls `/json`
  every 5 s and updates in place.
- **Retro terminal** under the cards: black phosphor-green window
  (scanlines, glow, blinking block cursor, `multipass@tlora-dual:~$`
  prompt) showing **decoded channel traffic** — sender, timestamp,
  message. Polls the new `/log` endpoint every 2.5 s.
- **Payload decoding.** Both public channels use Meshtastic's
  published default key, so payloads decrypt with AES-CTR exactly as
  a stock node does (verified against his Meshtastic 2.8.3 source:
  `CryptoEngine::initNonce` — nonce = packet id (u64 LE) ‖ from
  (u32 LE) ‖ zero; mbedTLS CTR matches CryptoLib's `setCounterSize(4)`
  at these packet sizes). Minimal hand-rolled protobuf parsing of
  `Data` (portnum/payload), `User`, and `Position`. Only first
  sightings (NEW) are logged, last 36 lines kept in RAM.
  - Text messages: `HH:MM:SS LF Sender Name (!hex): message`
    (DMs show `-> !dest`).
  - Nodeinfo: names are learned into a 16-entry cache, so later
    lines show names instead of bare IDs.
  - Position: coordinates shown when present; telemetry / routing /
    traceroute / neighbor-info get one-line summaries.
  - **Limits:** PKI-encrypted DMs and AEAD-enabled channels do not
    decode (silently skipped) — the public default channels are
    plain AES-CTR, so normal channel traffic decodes.
- **Real timestamps.** On WiFi connect the station now sets
  Manitoba time (CST6CDT) and syncs via NTP (`pool.ntp.org`).
  Terminal lines use wall-clock `HH:MM:SS` once synced; before sync
  they show uptime as `+H:MM:SS`.

## Build

- `multipass-stage-e-v0.5.1.bin` — factory (merged) image,
  1,123,088 B, SHA-256 starts `7589712de5c2d8f1`. **First install /
  family switch only** (flash at 0x0).
- `multipass-stage-e-v0.5.1-app.bin` — app-only image for upgrades
  (flash at 0x10000).

**Upgrade rule (learned the hard way, 2026-12-02):** the merged
factory bin spans the NVS partition (0x9000–0xE000) padded with
0xFF, so flashing it **wipes stored settings** (WiFi creds) even
without an explicit erase. For same-family upgrades, flash the
app-only image at 0x10000 instead — NVS is untouched and creds
carry over:

```
py -m esptool --port COM4 --baud 460800 write_flash 0x10000 multipass-stage-e-v0.5.1-app.bin
```

## Flash test checklist

1. Upgrade flash per the rule above (app image at 0x10000, creds
   preserved). The 0.5.1 test unit was factory-flashed and needed
   its WiFi creds re-entered once — expected with a factory image.
2. Boot banner shows rev 0.5.1; WiFi reconnects on its own.
3. Open http://multipass.local/ — new navy/lime UI, big numbers
   ticking every 5 s without page reloads.
4. Send a text from DualBooter (LongFast) and one from the Super
   Base Duo (LongTurbo). Within ~3 s each should appear in the
   terminal with a real clock timestamp (give NTP a few seconds
   after WiFi connects; early lines may show `+0:MM:SS` uptime
   stamps instead).
5. Trigger a nodeinfo (or wait for one) — the sender's name should
   appear on later lines, not just the `!hex` ID.
6. Bridge regression: messages still cross LF<->LT both ways.
