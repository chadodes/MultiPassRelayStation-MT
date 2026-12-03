# Stage C — LongFast repeater — MultipassRelayStation

Stage C of the build plan (SPEC.md §11), rev 0.3.1. **The first stage
that transmits.** Everything from Stage B is here (dual RX, seen-table,
NEW/DUP, LED, counters). Added: Radio 1 / LongFast **repeats**.

**Rev 0.3.1 (2026-12-02):** the 0.3.0 flash test repeated correctly
but logged a phantom `too short: 0 bytes` after every transmission —
the RX handler fired with an empty buffer in the TX→RX transition.
0.3.1 clears the radio's IRQ state and drops any latched RX flag
after transmitting, and handleRx silently re-arms on a zero-length
trigger (never a real packet) instead of counting it.

## How the repeater behaves

- A valid **NEW** packet on Radio 1 with **hop_limit > 0** is queued
  for retransmission on Radio 1: byte-identical except hop_limit − 1.
  Same channel hash, same everything — a plain same-side repeat.
- The repeat fires after a **randomised 250–1000 ms backoff**.
- **Suppression:** if the same packet is heard again on Radio 1 before
  the backoff fires (another repeater won the race), the pending
  repeat is cancelled and counted (`txSupp=`).
- One pending slot: a NEW packet arriving while a repeat is pending
  is not repeated (`txBusy=` counts the skip). Bench-grade on purpose;
  Stage D's arbiter replaces this.
- The transmission is blocking (~1–2 s of LongFast airtime). Radio 2
  packets arriving meanwhile wait in that radio's FIFO and are
  serviced immediately after. After transmitting, the firmware
  re-registers Radio 1's RX interrupt handler before resuming receive
  (the RadioLib transmit path can replace it).
- Radio 2 / LongTurbo is **receive-only** in this stage. Cross-side
  bridging is Stage D.
- `r` toggles the repeater off — the firmware then behaves exactly
  like Stage B. Switching to Radio-2-only mode also drops any pending
  repeat.

## Serial

Colour is **OFF by default** in this revision (miniterm's console
shows ANSI codes raw — there is no miniterm switch for that; rendering
is the terminal's job). Press `a` to enable colour in a terminal that
renders ANSI, e.g. PuTTY (COM4, 115200). Keys: `1` `2` `b` `s` `c`
`a` `r` `h` — same as Stage B plus `r`.

New counters on both stats lines: `tx=` (repeats transmitted),
`txSupp=` (suppressed), `txBusy=` (skipped, slot busy). Only Radio 1's
move in this stage. A transmitted repeat prints an `R1 TX` line and
earns Radio 1's **red** LED blink — the first red of the project.

## Build & flash

```sh
cd ~/workspace/lora/mesh-bridge/stage-c-repeater
~/.platformio/penv/bin/pio run
```

Flash `multipass-stage-c-v0.3.1.bin` at 0x0 on COM4 as usual — no
erase (same family/layout). Antennas on before power; good 5 V
supply — this stage transmits at 22 dBm, so the thin-lead brownout
rules apply in full.

## First run (Stage C acceptance)

Test nodes: DualBooter V4 (0x6985adb4) on LongFast, Super Base Duo
(0x49d451de) on LongTurbo. SolRak, if it's on LongFast, is a useful
independent witness/competitor repeater.

1. Boot: banner reads Stage C rev 0.3.1, hashes `0x08` / `0x76`, both
   radios ok, "Repeater ON" line present. No ANSI garbage anywhere.
2. Send a text from DualBooter. Expect, in order: **R1 NEW**, then
   within ~1 s either:
   - an **R1 TX** line (hop one lower than received) + a single **red**
     LED blink, and `tx=` increments — the station repeated it; or
   - an **R1 DUP** of the same id (a real node's relay copy) followed
     by a "repeat suppressed" line and `txSupp=` increments — the
     station correctly stood down. **Both outcomes pass**; the race is
     random by design.
3. Send several texts. Per distinct packet, `tx=` may rise by at most
   1 — never more. Copies returning later must classify DUP and never
   re-trigger a repeat (no loops, no storms).
4. Press `r` (repeater OFF), send again: NEW/DUP lines continue, no
   TX lines. Press `r` to re-enable.
5. LongTurbo side all the while: NEW/DUP classification continues,
   `tx=` on R2 stays 0 — nothing crosses sides in this stage.

**Bench etiquette:** this build repeats *all* LongFast traffic it
hears, including strangers'. That's what a repeater does, but until
Stage D's airtime guards exist, run it attended — don't leave it live
on the mesh for days yet.
