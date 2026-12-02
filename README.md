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

**Status:** SPEC.md v0.2 draft written 2026-12-01. Build starts at
Stage A (RX-only sniffer) per SPEC.md §11.

See `SPEC.md` for the full design.
