# Stage B — dual RX + seen-table — MultipassRelayStation

Stage B of the build plan (SPEC.md §11). Still **RX-only** — nothing
transmits. Both LR1121s listen at once, each on its preset, and every
valid packet is classified against the shared seen-table (SPEC.md §5):

- First sighting of a (`from`, `id`) pair → prints **NEW**
- Every later sighting, on *either* radio → prints **DUP**

The table is deliberately global across sides: "heard on LongFast" and
"heard on LongTurbo" are the same packet. That is the exact dedup the
bridge (Stages C/D) will rely on, exercised here against live traffic
with zero transmission risk. Radio init, header parsing, and counters
are inherited unchanged from the Stage A sniffer, whose parameters were
verified on air 2026-12-02 (Stage A acceptance: R1 8/8 valid,
R2 6/6 valid, 0 CRC failures).

## Seen-table (as built)

- 256-entry ring buffer, key = (`from`, `id`), 5-minute expiry.
- Check order matches SPEC.md §4: validate hash → dedup → hop gate
  (a hop-0 packet still counts as seen).
- Counters gain `new=` / `dup=` per side; stats also print how many
  entries the table currently holds.

## Status LED (NeoPixel, GPIO 5)

Blink language (Chad, 2026-12-02): the blink **count** names the
radio — Radio 1 = 1 blink, Radio 2 = 2 blinks. The **colour** names
the direction: green = received, red = transmitted. Stage B never
transmits, so red is wired in but first lights up in Stage C. One
white blink at boot proves the LED is alive. Blinking is non-blocking
(a queued state machine in `loop()`), so it can never stall packet
handling; every packet read earns its side's green blink(s).

## Serial colour (ANSI, rev 0.2.1)

Packet lines are coloured: hue = direction (green family = received,
red family = transmitted), intensity = radio (normal = Radio 1,
bright = Radio 2). Hash-miss and CRC-fail lines are yellow. Stats and
boot text stay plain. TX colours are defined now and first appear in
Stage C. If a terminal shows raw escape codes instead of colours,
press `a` to turn colour off.

## Serial commands (115200 baud)

| key | action |
| --- | ------ |
| `1` | Radio 1 / LongFast only |
| `2` | Radio 2 / LongTurbo only |
| `b` | both radios (the boot default) |
| `s` | print counters now |
| `c` | clear the seen-table (next sighting of anything is NEW again) |
| `a` | toggle ANSI colour in the serial output |
| `h` | help |

## Build & flash

```sh
cd ~/workspace/lora/mesh-bridge/stage-b-seentable
~/.platformio/penv/bin/pio run
```

Flash like Stage A (hold BOOT, power up, write the factory image at
0x0 on COM4) — **no erase needed** this time: same project family and
partition layout as Stage A, and the firmware keeps no settings.
Antennas on before power, good 5 V supply, as always.

## First run (Stage B acceptance)

Test nodes: DualBooter V4 (0x6985adb4) on LongFast, Super Base Duo
(0x49d451de) on LongTurbo.

1. Boot: banner reads Stage B, hashes `0x08` / `0x76`, both radios ok,
   listening on BOTH by default.
2. Send a text from DualBooter. Expect an **R1 NEW** line, then an
   **R1 DUP** when a relayed copy of the same packet arrives (same id,
   hop one lower, weaker RSSI).
3. Send a text from the Super Base Duo. Expect **R2 NEW** followed by
   **R2 DUP** lines — that node emits each broadcast ~3×, so one send
   should produce 1 NEW + 2 DUP. That collapse is the table working.
4. Press `s`: per-side `new=` + `dup=` should equal `valid=`, and the
   seen-table occupancy should match the number of distinct packets.
5. Press `c`, resend from either node: the same traffic pattern starts
   again with NEW — proving the table (not luck) did the classifying.
6. Cross-side spot check: any packet heard on one side and later on
   the other (same `from`/`id`) must print DUP on its second side.
   (Opportunistic in Stage B; it becomes the core test in Stage D.)

## Notes

- RadioLib 7.8.1 vendored under `lib/RadioLib/`; platform pinned to
  pioarduino 55.03.312 — the project builds fully offline, same as
  Stage A. See the Stage A README for the RadioLib API notes.
- No TX, no WiFi, no dashboard in this stage. Stage C adds same-side
  repeat (the first transmission this project ever makes).
