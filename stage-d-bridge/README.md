# Stage D — full bridge — MultipassRelayStation

Stage D of the build plan (SPEC.md §11), rev 0.4.0. **The bridge is
live.** The full SPEC §4 algorithm now runs on both radios.

## How forwarding works

- The first time the station sees a valid packet on either side with
  hop_limit > 0, it queues **two** transmissions, each with
  hop_limit decremented by 1 (hop_start and all other bytes
  untouched — exactly what any Meshtastic relay node does):
  1. **Bridge** — on the *other* radio, channel-hash byte rewritten
     to that side's hash (0x08 ↔ 0x76), due in 200–800 ms.
  2. **Repeat** — on the *same* radio, hash unchanged, due in
     1000–2000 ms.
- Later sightings do nothing, except: re-hearing a packet on a side
  cancels that side's still-queued **repeat** (suppression). The
  bridge is **never** cancelled — no other station can do it.
- One serialised queue (max 6 jobs): never both radios at once.
  Before each transmission, a listen check — if the target side is
  mid-reception (preamble detected), the job defers 150 ms and
  retries (up to ~4 s, then transmits anyway).
- **Airtime guards** (SPEC §4.7): per-side rolling cap of 6 s of TX
  per minute (~10% duty), and a bridge rate limit of 20/min per
  direction. A tripped cap drops the transmission and counts it
  (`guard=`) — nothing queues forever. The risk direction is
  LongTurbo → LongFast (fast-side traffic costs ~2× the airtime on
  the slow side), which is why the rate limit is per-direction.
- Transmissions are blocking; the other radio's packets arriving
  meanwhile wait in its FIFO and are serviced right after. After
  each TX the radio's IRQ state is cleaned before returning to RX
  (the 0.3.1 phantom fix, now on both radios).
- `r` toggles all forwarding off (pure Stage B behaviour). Switching
  to a single-radio listen mode drops that radio's queued jobs.

## Serial

Same keys as Stage C (`1` `2` `b` `s` `c` `a` `r` `h`); colour still
OFF by default, `a` enables it. TX log lines now read
`R2 TX bridge …` / `R1 TX repeat …` (red blink ×1 for R1, ×2 for R2).
New stats fields: `br=` (bridges transmitted on that side, a subset
of `tx=`), `guard=` (cap drops), and a `tx-queue: N/6 jobs held`
line under the seen-table line.

## Build & flash

```sh
cd ~/workspace/lora/mesh-bridge/stage-d-bridge
~/.platformio/penv/bin/pio run
```

Flash `multipass-stage-d-v0.4.0.bin` at 0x0 on COM4 as usual — no
erase (same family/layout). Antennas on before power, good 5 V
supply: **both** radios now transmit at 22 dBm.

## First run (Stage D acceptance, SPEC §12)

Test nodes: DualBooter V4 (0x6985adb4) on LongFast, Super Base Duo
(0x49d451de) on LongTurbo.

1. Boot: banner reads Stage D rev 0.4.0, hashes `0x08` / `0x76`,
   "Forwarding ON" line with the guard summary.
2. **LongFast → LongTurbo:** send a text from DualBooter. Expect
   `R1 NEW`, then `R2 TX bridge` (R2 `br=` → 1), then
   `R1 TX repeat`. The text should appear in the Super Base Duo's
   LongTurbo channel in the app.
3. **LongTurbo → LongFast:** send from the Super Base Duo. Expect
   `R2 NEW`, then `R1 TX bridge` (R1 `br=` → 1), then
   `R2 TX repeat`. DualBooter should receive it on LongFast.
4. **Delivery fix:** the Super Base Duo's own messages should now
   show "Delivered to mesh" (the station's R2 repeat is the
   repeat-back it was missing), and its triple retransmissions
   should collapse to single sends.
5. **No loops:** every packet id is transmitted at most once per
   side; copies returning from real nodes classify DUP and never
   re-trigger. `guard=` should stay 0 at bench traffic levels.

After the bench checks pass, the remaining Stage D item is the
24 h soak (SPEC §11) — run it attended the first while; the guards
bound the worst case, but watch the counters over the first day.
