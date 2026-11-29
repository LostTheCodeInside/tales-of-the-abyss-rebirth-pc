# 022: no Albiore take-off or landing sound - the world map's SE bank loads from freed memory (2026-11-10)

Status: **Fixed.** PC pass 2026-11-10 ~22:15 WIB, play build B3.3.5 (toa.exe 8fb5bb78), listening test by the
user through the field -> world map route below: "mantap suara albiore nya udah muncul take off dan landing keren".

## Symptom

PC and Linux: on the world map the Albiore takes off and lands without its sound (user report, states
`albiore-sound-1109-*`). The EE sends the effect (`se_cmds.py`: command 3, bank row 2, index 5 for the landing,
index 4 for the hover), the IOP plays it, but nothing is heard. Every other effect of the world map's own bank is
silent as well; system and shared map effects play.

## Where the chain breaks

`se_bank_spu.py` on the user's state: slot 3 (bank row 2) holds MAP_FIELD00.SE2's sequences in IOP RAM, but its HD
is all zeros and its SPU2 range still holds the previous map's samples (0 of 263 MAP_FIELD00 BD blocks). The
sequences play over an empty instrument table: silence.

## Cause

The sound thread `sub_002CFF40` loads a bank into a slot one step per vblank: 1-2 allocate, 3-8 send sequences, HD
and BD (each job's size read from the bank's `iSE2` header at that step), 9-11 tell the IOP, 12 ready; the pending
bank pointer at slot +0xC is cleared on the way. Registering a bank (`sub_002D08B0`) into a slot at 12 only stores the
pointer; the slot stays at 12 until the thread's next step unloads it (13-16) and starts over.

The world map's loader (`sub_00217380` -> `sub_00118680`) reads MAP_FIELD00.SE2 into a heap buffer, registers it
into slot 3 - which still holds the previous map's bank at 12 - builds some objects, then waits in `sub_001185B0`
with the game's ready test `sub_002D07A0` and frees the buffer (`sub_0032BD80`) as soon as the test says ready. The
test only checks status 12. On the console the work between registration and wait spans a vblank, so the test sees
the slot in its unload. In the port the read ends at once (finding 009) and the wait comes first: the test sees the
old 12, the buffer is freed and reused, and the upload reads other data. The same class of bug as finding 020.

Trace (`se_bank_trace.py`, `garden-bridge.state` -> world map with `--mode 9`, `TOA_SE_BANK_READY=0`): the slot gets
the pointer at status 12, the sequence and HD jobs run, then the header at the bank address reads `FPS3` instead of
`iSE2` and the BD job sends 0x800 bytes instead of 0x41AE0: BD 0 of 262 blocks.

## Fix

`src/se_bank_ready.cpp` replaces `sub_002D07A0`: ready only when the slot is at 12 **and** has no pending bank
(+0xC = 0), which is what the test means. The EE scheduler runs guest threads on one host thread, so the native test
needs no semaphore. A pending bank that never loads answers ready after 1200 calls (logged), so no loader waits for
ever. `[se-ready]` logs the first delays. On by default; `TOA_SE_BANK_READY=0` keeps the game's test.

Linux, same run with the fix: one `[se-ready] sound slot 3 is ready with the bank ... still to load` line, the slot
goes 12 -> 13-16 -> 3-12 with the header intact, BD job 0x41AE0, MAP_FIELD00 BD 262 of 262 blocks.

## Notes

- `src/se_bank_guard.cpp`'s registration wait (finding 020) treats `status != 12` as uploading, so a slot at 12 with a
  pending bank counts as ready there too. Not checked whether the battle loader ever registers into a slot at 12.
- States saved before the fix keep the broken bank until the next world map load.
- PC test (2026-11-10, play build 4af42028): the first PC run proved nothing. The PC run
  `build/pc-runs/b334-1110` loaded `worldmap-albiore-1`, which was saved in flight and with the broken bank, so it had
  no take-off, no landing and no world map load (0 `[se-ready]` lines). The test has to go field -> world map: every
  world map state was saved before the fix, and only that load registers the bank into a slot still at 12, which is
  the case the fix handles. After a battle the slot is already cleared, so it does not test the fix. No fresh state:
  battle 503 from the world map was not won in 150 s of cross, and the escape attempt never reached a battle in time.
  User steps: load `albiore-sound-1109-*150207` (Luke beside the Albiore), walk into a town or dungeon and back out,
  press cross at the Albiore (take-off, then the hover hum: SE 0x203, 0x204) and circle in flight (landing: 0x205).
  Expected log: one `[se-ready] ... still to load` line on the world map load, no `could not bind`.
