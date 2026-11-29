# 020: black screen after a battle - a sound bank overwritten during its upload (2026-11-10)

## Symptom

PC, B2 / B3.1 / B3.3.x: in some battles the sound breaks (noise, missing effects) and the screen stays black at the
loading after the battle. Log: frame kicks stop, the EE spins in `sub_0032BCE0` (the game's vblank wait) under
`sub_001187C0`; the IOP idles. Reproduced from `quick-user-1016.state` (map 475 `san_d01`, an enemy next to the party):
PC 3 of 3; Linux 4 of 4 with the IOP thread and 4 of 4 with `PS2X_IOP_THREAD=0`, about 0.6 s after the battle starts.

## How the game loads a sound bank

A bank (`iSE2` header; sizes of its three parts at +0x28, +0x2C, +0x30, their offsets at +0x1C, +0x20, +0x24) is
registered in one of 7 slots (EE 0x608320, 0x24 bytes each: status in the low 5 bits, the bank's address at +0xC) by
`sub_002D08B0(slot or 0, bank)`. The sound thread (EE thread 8, woken once a vblank, `sub_002CFF40`) walks a state
machine per slot: 2 allocate, 3 / 5 / 7 queue the transfer jobs of the three parts (`sub_002C6140`: type, source,
destination, size; pool at 0x5FDB80, queue at 0x5FDF80), 4 / 6 / 8 wait for each job, 9-11 tell the IOP, 12 ready.
The header is read again at each of the states 3, 5 and 7, and the jobs copy from the bank's memory, so the bank must
stay in place until the slot is ready; the slot's bank pointer is cleared at state 10.

One job runs at a time (`sub_002C4A80`, EE state at 0x5D7D00, running job at 0x5FDFC0): the EE sends the data in
chunks of up to 0x4000 bytes to the IOP's buffer, the IOP uploads them and reports the bytes it took (reply record at
EE 0x5FE000, +0xC); the job ends when the bytes sent reach its size.

## Root cause

The battle loader (BTL overlay `0x68DA60`, one call per enemy file) decompresses the file into one shared buffer
(`sub_00335100(*(*(0x5D802C) + 4) + 0xC8000, packed)`), copies the part it keeps, and registers the enemy's own SE
bank straight from that buffer: `sub_00118530(0, buffer + *(file + 0x3DC))`. It does not wait for the slot (the
field's loader does: `sub_001185B0`). Then it starts the next enemy file's CD read and, when the read is done,
decompresses that file over the same buffer.

On the console the read (seek and transfer) lasts many frames, the three jobs of a small bank only three or four. In
the port a CD read ends at once (finding 009, "Loading time"), so the next file is decompressed two fields after the
registration. Trace of the repro (slot 2, bank at 0x8D2E00, parts 0x60 / 0xD0 / 0x1D60 bytes):

| game frame | slot 2 | bank header |
| --- | --- | --- |
| 14003 | 4: job 0x5B (0x60 bytes) | `iSE2` |
| 14004 | 6: job 0x5C (0xD0 bytes) | `iSE2` |
| 14005 | 8: job 0x5D, size **0xBABD2FBD**, source 0x92551A91 | overwritten |

The writer of 0x8D2E30 (hardware watchpoint): `sub_003351E0` (decompressor, type 3) under `sub_00335100`, for the
next files. Job 0x5D is built from the new file's bytes at the old header's place: a size of 3 GB. Its upload never
reaches that size: it runs through SPU2 RAM in 0x4000-byte steps (every resident bank is overwritten: the sound
breaks) and stays at the head of the queue. The battle goes on; the bank loads of the field after it (`sub_001187C0`)
queue behind that job and its wait never ends: black screen.

Both PC hangs and the Linux repro show the same job (type 2, destination 0x134CC0, source 0x92551A91, size
0xBABD2FBD): the data is the next file's, not noise. It needs a formation whose first enemy file carries its own bank
and a next file that covers the bank's place, which is why only some battles hang. Not B3 / MTVU / threading, not a
state load: the game's own timing assumption about the drive.

## Fix

`src/se_bank_guard.cpp` (on by default, `TOA_SE_BANK_GUARD=0` = the game's own timing): `sub_00335100` is bound to a
guard that, before the function writes its output, looks for a slot whose bank pointer lies in the range to be written
(output, and the size from the packed file's header); while there is one it waits a field with the game's own vblank
wait (`sub_0032BCE0`) and checks again. The wait is a guest jump with a frame on the guest stack (ra, a0-a3, the
fields waited; ra = 0x335100 marks the return), so nothing is kept on the host and a state saved in the wait loads.
After 600 fields it gives up with a log line. Cost: the fields the upload needs (3-4 for these banks), once per enemy
file that follows one with a bank.

Not chosen: CD reads with the drive's timing (the port keeps loading short).

### Second writer: a plain CD read (2026-11-10, B3.3.3)

The decompress guard was not enough. The boss fight at map 477 (formation 32, stage 0x3E: enemies 0x10D and 0x113) hung
three times on the PC with B3.3.3, with fast loading on and off and with the sound muted, and `[se-guard]` never
fired. Each hang shows the same job: source 0xBC444366, size 0x71EF67D1, slot 2 at status 8, bank at 0x9495A0 (buffer
+ 0x8C660).

Linux repro: `serepro.py --state build/states/garden-bridge.state --battle 32:3e` (the battle started as warp-test
does) hangs 3 of 3 in 0.4 s with those values. Trace and watchpoint on the bank header:

| game frame | slot 2 | bank header |
| --- | --- | --- |
| +0 | 4: job 0x46 (0x100 bytes), 6: job 0x47 (0x170 bytes) | `iSE2`, third part 0xBB00 bytes |
| +2 | 6 | zeros: host `memset` under `sub_001F8BE0` (CRI's read server, state 1: `sceCdRead`), from `sub_001F8FA8` |
| +3 | 8: job 0x48, size **0x71EF67D1** | the read's data |

The bank belongs to the last enemy file, so no decompression follows it: the battle's next file is read straight into
the buffer and covers the bank (it lies high in a large file). The console's drive needs longer to reach that offset
than the upload takes.

`src/se_bank_guard.cpp` therefore also guards the registration: `sub_00118530` is bound to a handler that, for the
battle loader's call (return address 0x68DED8, BTL overlay loaded), runs the game's function with its return at the
handler's entry, then waits a field at a time (`sub_0032BCE0`) until the slot that holds the bank is ready (status 12)
or free, at most 600 fields, and returns the function's result to the loader. This is what the field's loader does
after its registrations (`sub_001185B0`). The frame (ra, v0, slot, fields waited, bank) is on the guest stack, as in
the decompress guard. Cost: 5 fields per enemy file with a bank. No later write of the buffer can reach a bank that
still uploads, whatever function does it; a guard on the CD read would cover that one writer only. The decompress
guard stays as a second layer (it no longer waits on this path).

## Diagnostics kept

`[se-diag]` (`ps2x/iop/se_diag.h`): fires once per process when the running job's size (EE 0x5FDFCC) or the transfer
mark (0x5D7D08) is above 16 MB or a slot stays at status 4 for 30 s; logs the last 64 SPU2 DMAs and saves
`diag/diag-<time>.state`. The save now goes through the ordinary request and is retried until a safe point (as a
one-shot it was lost when the frame had a blocker, and its end dropped a request of the user's).

Tools (`blackscreen/`): `sejobs.py <state>` (slots, bank headers, job pool and queue of a state),
`serepro.py` (repro loop: runs a state N times with pad input, HANG / PASS per run, a trace of slots, jobs and bank
headers, `--dump` keeps the EE RAM).

## Open

The battle overlay's in-battle loader (`0x68F5A0`, called from `0x68F8D0` once its file's read is done) is the only
other caller of `sub_00118530`. It registers the bank from the file buffer it keeps for that enemy (the record holds
pointers into it), not from the shared buffer, and runs in the battle's frame loop, where a wait would freeze the fight
for some fields. It is left as it is; `[se-diag]` would catch a hang there (job size, or a slot at status 4) and save a
state. Other direct callers of `sub_002D08B0` (`0x118680`, `0x1187C0`, `0x118A00`, `0x2E42D0`) are the field's.

Results (Linux, 2026-11-10): `quick-user-1016.state` 4/4 HANG on both IOP arms before; 13/13 PASS default and 12/12
PASS with `PS2X_IOP_THREAD=0` after; `TOA_SE_BANK_GUARD=0` on the fixed exe still hangs (control).
PC (2026-11-10, B3.3.3 exe 8f0fb46b): `quick-user-1016.state` 3/3 PASS (3/3 HANG before), boot OK, 1x gate against
B3.3.1 PASS; play build since 13:42 WIB.
Registration guard (Linux, 2026-11-10, exe eec9f3e6): formation 32 (`--battle 32:3e`) 3/3 HANG on B3.3.3, 10/10 PASS
with fast loading off and 10/10 with it on ("battle loader waits for sound slot 2 ... goes on after 5 field(s)" in
every run); `quick-user-1016.state` 10/10 and 10/10 (two banks a run, 4-5 fields each); regression test 12/12 (three
cases on a rerun: the busy host gave their first runs no slot within 300 s).
