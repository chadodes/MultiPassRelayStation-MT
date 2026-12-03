# Stage A sniffer — MultipassRelayStation

RX-only sniffer for the T-LoRa Dual. Proves the SPEC.md §2 radio
parameters against live Meshtastic traffic before anything transmits.
This is Stage A of the build plan (SPEC.md §11); Stages B–E build on
this same init code.

## What it does

- Brings up both LR1121s (shared SPI, TCXO 1.6 V, LDO regulator forced,
  HP PA state set) at Meshtastic's exact preset parameters:
  - Radio 1 — LongFast: 906.875 MHz, BW 250, SF 11, CR 4/5
  - Radio 2 — LongTurbo: 908.750 MHz, BW 500, SF 11, CR 4/8
- Listens (default: Radio 1 only) and prints one line per received
  packet: `from`, `id`, `to`, channel hash, hop limit / hop start,
  length, RSSI, SNR. Packets whose hash doesn't match the side are
  counted separately (`hash?`), not treated as errors — they are
  foreign-preset traffic or noise.
- Computes each side's expected channel hash at boot from the channel
  name + default PSK, exactly as Meshtastic's `generateHash` does.
  Expected: LongFast `0x08`, LongTurbo `0x76`. If the boot log shows
  anything else, stop — the constants are wrong and a quiet sniffer
  would prove nothing.
- Counters per side (rx / valid / hashMiss / crcFail / hop0 / short),
  printed every 60 s and on demand (`s`).

## Serial commands (115200 baud)

| key | action |
| --- | ------ |
| `1` | Radio 1 / LongFast only |
| `2` | Radio 2 / LongTurbo only |
| `b` | both radios |
| `s` | print counters now |
| `h` | help |

## Build & flash

```sh
cd ~/workspace/lora/mesh-bridge/stage-a-sniffer
~/.platformio/penv/bin/pio run
```

Flash like the other bench sketches: hold BOOT, power the board up,
upload (`pio run -t upload` with the CH343 adapter on COM4 from the
Windows PC, or `esptool.py` from here once a port is available), then
power-cycle without BOOT held. **Antennas on before power, always.**
Mains power via a good 5 V supply with short leads — the thin-lead
brownout saga applies to RX too.

## First run (Stage A acceptance)

1. Flash, open serial at 115200. Confirm the boot log shows hashes
   `0x08` / `0x76` and both radios `ok`.
2. With real LongFast traffic nearby (any local node chatting), valid
   lines should appear on R1 with plausible RSSI/SNR. If nothing
   appears for several minutes while a known node is transmitting,
   the parameters are wrong — do not proceed to Stage B.
3. Press `2`: same check on R2 / LongTurbo.
4. Press `b`: both sides at once (also the Stage B RX-concurrency
   proof). Counters with `s` should agree with the printed lines.

## Notes

- **RadioLib 7.8.1 is vendored under `lib/RadioLib/`** (copied from the
  Meshtastic build's cached libdeps, same version Meshtastic 2.8.3
  builds against). The project therefore builds fully offline; the
  platform is pioarduino 55.03.312, also already cached here.
- RadioLib 7.x API notes, verified against that vendored copy:
  - `ConfigLoRa_t` fields are `frequency` (float MHz), `bandwidth`,
    `spreadingFactor`, `codingRate`, `syncWord`, `power`,
    `preambleLength`. (`RADIOLIB_UNIT_MEGA` and `outputPower` no
    longer exist; `tcxoVoltage` is a field on the radio, default 1.6 V.)
  - `begin()` already enables CRC-16 (`setCRC(2)`); no separate CRC
    call is needed. `setRegulatorLDO()` exists on LR11x0 and is
    called explicitly — plain `begin()` already defaults to LDO, but
    the explicit call means a library change can never silently
    reintroduce the DC-DC wedge.
  - GPIO 9 (RX2 FEM) is never driven, per the Nov 28 gating test.
- No WiFi, no dashboard, no TX in this stage — deliberately. Stage E
  adds the dashboard; Stages C/D add transmit.
