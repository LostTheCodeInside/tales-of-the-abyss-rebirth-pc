# 004: Sony SDK functions in the main executable

The runtime runs the game's IOP modules (from `IOPRP300.IMG`, `IRXARC.BIN` and the `.IRX` files) in its IOP, but
the EE side reaches their RPC servers only through its own handlers of the SIF RPC functions. Its libcdvd and
file I/O handlers read from the disc image. So `toa.exe` replaces these SDK functions of the game with the
runtime's handlers (`src/hle.cpp`), as the Urban Reign port does. The executable has no symbols;
`tools/find_sdk.py` finds the functions from what they do and writes `src/sdk_functions.inc`.

## Methods

| Method | Rule |
|---|---|
| bind | `sceSifBindRpc`: the callee whose call sites pass an RPC server id (0x8000xxxx) in `a1`: 13 servers |
| call | `sceSifCallRpc`: the callee called most often with a bound client in `a0` |
| stat | `sceSifCheckStatRpc`: the next most called small callee with a client in `a0` |
| binder | the public function that binds a server: `sceCdInit` (0x80000592), `sceCdSearchFile` (0x80000597), `sceCdDiskReady` (0x8000059A), `sceSifInitIopHeap` (0x80000003), `sceFsInit` (0x80000001) |
| rpc | a client function named by the server and function number of its RPC call, in PS2SDK's numbering of the same protocol; libfileio calls through a helper (0x00107690) with the client and number. iopheap calls 4 and 6 are not in PS2SDK: Sony's `sceSifAllocSysMemory(type, size, addr)` (see below) and `sceSifQueryMaxFreeMemSize()`, which `src/hle.cpp` serves itself |
| sync | `sceCdSync`, `sceCdSyncS`: the callers of `sceSifCheckStatRpc` on the N- and S-command clients |
| cmd-handlers | `sceSifInitRpc` registers the RPC command handlers 0x80000008, 9, A and C with `sceSifAddCmdHandler` |
| loadfile-wrapper | `sceSifLoadModule`: the small wrapper of the loadfile call with a computed function number that gives the core its own stack slot as `$a3` (0x0010C0C0, the other wrapper, passes its caller's result pointer) |
| string | `sceSifRebootIop` loads `"rom0:UDNL "` |
| manual | `sceCdMmode` 0x112388: `_CdCheckSCmd(0x22)` (PS2SDK's `CD_SCMD_MMODE`), then an S-command RPC with the media mode whose function number is read from memory; the game calls it right after `sceCdInit`, as in Sony's samples |
| manual (sifcmd) | `_sceSifSendCmd` 0x1060B0, the sender behind `sceSifSendCmd`/`isceSifSendCmd` (command header, then two SIF DMA descriptors, the packet's with attr 0x44); `sceSifGetSreg`/`sceSifSetSreg` read and write the software registers at 0x5DA100, which the SIF_CMD_SET_SREG handler 0x105C88 fills. They are replaced because the game's `sceSifInitCmd`, which learns the IOP command buffer and registers that handler, runs inside the replaced `sceSifInitRpc` |
| sequence | the IOP start-up of Sony's samples, which the game follows at 0x0032B840: `sceSifSyncIop` after the reboot, then `sceSifInitRpc`, `sceSifInitIopHeap`, `sceSifLoadFileReset`, `sceFsReset` |

A function that is only reached through a pointer is merged by the recompiler into the one before it; its start is
then the prologue (`addiu sp, sp, -N`) after the previous `jr ra` (this is how `sceWrite`, `sceIoctl` and
`sceCdReadClock` were placed).

## Result (40 functions)

| Library | Functions |
|---|---|
| libsif | `sceSifGetSreg` 0x105CB8, `sceSifSetSreg` 0x105CD0, `sceSifAddCmdHandler` 0x105FE8, `_sceSifSendCmd` 0x1060B0, `sceSifInitRpc` 0x106460, `sceSifBindRpc` 0x106C08, `sceSifCallRpc` 0x106DE8, `sceSifCheckStatRpc` 0x106FE8 |
| libfileio | `sceFsInit` 0x107D28, `sceFsReset` 0x107FC0, `sceOpen` 0x108228, `sceClose` 0x1084B8, `sceLseek` 0x108630, `sceRead` 0x108870, `sceWrite` 0x108AE0, `sceIoctl` 0x108DA0 |
| iopheap, loadfile | `sceSifInitIopHeap` 0x10B150, `sceSifAllocIopHeap` 0x10B1D8, `sceSifAllocSysMemory` 0x10B248, `sceSifFreeIopHeap` 0x10B2C8, `sceSifQueryMaxFreeMemSize` 0x10B4C0, `sceSifLoadIopHeap` 0x10B340, `sceSifLoadFileReset` 0x10B830, `sceSifLoadModuleBuffer` 0x10B868, `sceSifLoadModule` 0x10C0A0, `sceSifSyncIop` 0x10C580, `sceSifRebootIop` 0x10C5D0 |
| libcdvd | `sceCdSearchFile` 0x110EC8, `sceCdSync` 0x1113D8, `sceCdSyncS` 0x111478, `sceCdInit` 0x1116F0, `sceCdDiskReady` 0x1119D8, `sceCdRead` 0x111E10, `sceCdSeek` 0x111FF0, `sceCdGetDiskType` 0x1120C0, `sceCdGetError` 0x112180, `sceCdStatus` 0x112218, `sceCdBreak` 0x1122D0, `sceCdMmode` 0x112388, `sceCdReadClock` 0x112480 |

## Open

- Not verified against a symbol file; the S-command numbers above 4 (`sceCdStatus` 0x0C, `sceCdBreak` 0x16) are
  the least certain. `TOA_HLE_SKIP=<name>,...` leaves a function to the game's own code for testing.
- The argument of `_CdCheckSCmd` is not the command number (`sceCdGetDiskType` checks with 1 and sends 3).
- Not located yet: `sceCdInitEeCB`, `sceCdCallback`, the server 0x8000059C client at 0x00111BF0,
  and the pad (0x80000100/0x80000101), memory card (0x80000400) and 0x80000900 clients.

## Module loading from IRXARC.BIN

The game reads `IRXARC.BIN` (11 modules) into EE memory at start-up and, for each module (0x0032AD90), allocates
IOP memory with `sceSifAllocSysMemory`, sends the module there with `sceSifSetDma`, waits with `sceSifDmaStat`,
loads it with `sceSifLoadModuleBuffer(iop_address, ...)` (Sony's version takes an IOP address; PS2SDK's takes an
EE buffer) and frees the buffer with `sceSifFreeIopHeap`. The runtime's module loader reads the image from IOP
memory first, so only `sceSifAllocSysMemory` had to be added: the game's own copy returned 0 because its iopheap
client was never bound (`sceSifInitIopHeap` is replaced), and every module was skipped.
