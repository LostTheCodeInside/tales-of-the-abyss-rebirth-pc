# 008: HLE coverage

What `SLUS_213.86` and its IOP modules ask of the runtime, against what `runtime/` implements: EE syscalls, IOP
imports and SIF RPC servers. Static reading only; nothing was run. `tools/hle_scan.py` prints every table below
(`--all` lists each RPC call site, `--json FILE` writes all of it).

"Reachable" means a static call path from the entry point, the constructors, or any function whose address sits
in data or is built by `lui`/`addiu` in code (an over-approximation). "Unreached" means no such path: the code is
in the image but nothing calls it. Functions replaced by `src/hle.cpp` (finding 004) count as not running.

## Gaps

Ordered by risk. "Every boot" and "reachable" are static; the run-time column of the last table says how to check
them on a running game.

Status (2026-11-01, `skit-hle`): 1 is not a gap, 2 is fixed, 3 is decided: A (left unemulated and logged; nothing in
this game reaches a call), 4 and 11 are not reached; 5-10, 12 and 13 are unchanged. The IOP findings come from
`hle-check` (`irxdis.py`, `iopvars.py`). Checked on the Linux toa with these changes (2026-11-02):
a memory card save from the world map's camp menu (`resume-2033.state`, slot 2) and, after a fresh boot, its
load from the title both complete; mcman's bind line appears once per boot, no problem line. The regression set
against `baseline-linux` passes 12 of 12 (run 20261102-062422, toa of 05:51): the bind line once per case, no
`dropped` line. That baseline already has these changes, so it shows no new problems, not a before/after. The
before/after is the PC run (toa.exe 06:28 against the PC baseline from before these changes,
`build/pc-runs/run-20261102-081016`): 12 of 12 (mansion-hall on the second run, a screenshot-timing case),
problem lines as in the patch-only snapshot.

| # | Gap | Where | Reached | Risk |
|---|---|---|---|---|
| 1 | Not a gap (checked 2026-11-01): `dispatchSyscallOverride` (`runtime/ps2xRuntime/src/lib/Kernel/Syscalls/System.cpp`) ends in `scheduler.invokeCurrent(...)`, which is `[[noreturn]]`: it throws `EeDispatcherTransfer` to the scheduler, which runs the game's handler and then resumes the caller after its syscall (the recompiled code sets `ctx->pc` there before `handleSyscall`) with the handler's `v0`. The override runs alone; the switch never runs for an overridden number. A comment there says so now | Syscalls the game re-routes to its own recompiled code with `SetSyscall`: 0x83 FindAddress (0x0010D080) and 0x5A kCopy (0x0010D048, then 0x0010C7D8). Its 0x54 handler (0x0010CD40, kernel-mode code after `syscall` and padding) is not a recompiled function, so 0x54 returns `KE_ERROR`; nothing calls 0x54 | Every boot: `_InitSys` (0x0010D218) installs them and calls 0x83 (four calls in 0x0010D108) and 0x5A (0x0010C870) | None |
| 2 | **Fixed 2026-11-01**: IOP `sifcmd` 28 and 29 (`sceSifSendCmdIntr`, `isceSifSendCmdIntr`) were stubs returning 0 (a failed send). They now send the command like 12/13 and schedule the completion handler (7th argument, called with the 8th) like `sceSifSetDmaIntr`'s (`services/iop_rpc.cpp`; the `sifcmd` branch of `iop_emulator.cpp` takes it after the import) | padman 0x798: cid 0x80000019 (16 bytes, the frame counter in the header's last word), handler 0x340 = `iSignalSema`, then `WaitSema`; on failure it skipped the wait. CeiLib's send wrapper 0xAE0 (call 0xBCC) uses 28 when its caller passes a completion callback, 12 otherwise, and retries a failed send forever | Not in this game: padman sends it only in its interrupt-driven mode (`+0x929C` = 1; 0 in every state, `hle-check/iopvars.py`), and CeiLib's two callers (0x6F0, 0x77C) always pass no callback. The EE side has a handler (libpad 0x0010F2E0), which only calls a callback the game never sets (0x003F1698) | None now; before, a CEI send with a callback would have looped forever |
| 3 | IOP to EE RPC is not emulated. **Decided: A** (2026-11-02, the coordinator for the user): leave it unemulated and logged; build it only if a run shows a call. `sifcmd` 15 (`sceSifBindRpc`) now leaves the client unbound (`command` and `server` = 0, as on a PS2 whose EE has no such server) and 16 (`sceSifCallRpc`) drops the call; each prints one `[iop-rpc]` line per server (and function). The call line says `unhandled`, which the test tools (`boot-test`, `regression-test`, `warp-test`) count as a problem, so a run that ever reaches a call shows it; the bind line (every boot) does not. `runtime/ps2xIOP/tests/iop_import_tests.cpp` (`testSifCmdSendIntrAndEeRpc`) checks gaps 2 and 3. The EE's servers are registered by the game's own libsif code (`sceSifRegisterRpc` 0x001070C0 runs recompiled), out of the runtime's sight; replacing that function would bind the EE's own libmc client of IOP 0x80000400 to the EE server of the same id | mcman's export 62 (0x42F0) binds EE server 0x80000400, which libmc's thread 0x00113E40 registers (server function 0x00114280: 1 = 0x00114150, 2 = copy what mcman DMA'd to 0x005E2BC0 on to a destination pointer). mcman calls it (0x4D78, 0x43E8) only from its exports 63 and 68, which mcserv runs for its functions 0x16 and 0x1B. sdr_driver binds 0x80000704 in a thread (0xFF0) that loops (bind, busy wait) until the client has a server. CRI_ADX_Driver's two calls (0x850, 0x8C4) have no callers and its client is never bound | mcman's bind: at memory card start-up (mcserv function 0xFE); it checks only the return value. The calls: never (libmc never sends mcserv 0x16 or 0x1B, see the RPC table). sdr_driver's thread: only if the EE asks for SDR callbacks; this game does not, and registers no 0x80000704 (it would loop on a PS2 too) | None in this game. Option B, not taken: a real implementation (find the server in the game's EE RPC data, run it on the EE, block the IOP caller until the reply; about 200 lines in 6 files) |
| 4 | Server 0x8000059C (libcdvd) is not served; its client function is not replaced. **Not reached** (2026-11-01) | `0x00111BF0(mode)`: a `sceCdDiskReady` variant that binds 0x8000059C at 0x00111CB0 and calls fn 0 (mode in, status out) under a semaphore; called only at 0x0011A710 in 0x0011A270 | Only after `sceCdStatus()` returned 1 (tray open: the wait loop 0x0011A6BC-0x0011A704). The runtime's `sceCdStatus` returns 6 or 0 (`Stubs/CD.cpp`), so never. If it ran: 17 binds that find no server, each followed by a busy wait of 0x100000 iterations, then `sceCdDiskReady` (HLE); every call again, as the bound flag 0x003F1750 stays negative | None. If `sceCdStatus` ever reports an open tray, bind 0x00111BF0 to the `sceCdDiskReady` handler |
| 5 | Syscalls whose handler the game puts in kernel memory: 0x55-0x59 (the TLB helpers `_InitSys` copies to 0x80075000) and 0x5B GetEntryAddress (0x80075000) are not recompiled code, so the override returns `KE_ERROR` (-1); 0x55-0x59 are installed with -1 as handler | 0x56 SetTLBEntry from 0x0010C9F8 (TLB set-up for 32 MB, chosen by `GetMemorySize`), which ignores the result | On the exit path (`Exit` 0x0010D618 and the `ExecPS2` wrappers call `InitTLB` first), never in play | Low |
| 6 | The runtime's guest kernel pools overlap Sony's kernel patch: kCopy writes 0x330 bytes to 0x80075000 (physical 0x75000), inside the SIF command packet pool 0x74000-0x78000 (`GuestKernelMemory.h`, slots 32-38) | 0x0010C870 | Every boot, before the first SIF command; the copied code never runs | Low |
| 7 | 0x80 `_GetGsDxDyOffset` has no case: `TODO` returns 0 and leaves the four outputs unwritten (stack garbage) | stub 0x00100658, called at 0x001006F0 by libgraph's display set-up 0x00100668 | Only when the video mode is not NTSC or PAL (omode 2/3); the game sets NTSC (finding 005) | Low |
| 8 | Alarm numbers differ: Sony's libkernel passes SetAlarm 0xFC, ReleaseAlarm 0xFD, iSetAlarm -0xFE, iReleaseAlarm -0xFF (its stub array keeps the kernel's slot order 0x18, 0x19, 0x1E, 0x1F); the dispatcher has 0xFC, 0xFE, -0xFD, -0xFF (PS2SDK's numbers), so 0xFD and -0xFE fall to `TODO` | stubs 0x00102C20-0x00102C90 | No callers | None (latent) |
| 9 | Dispatcher cases 0x50-0x5A are event flag calls; on the EE kernel these slots are RFU and this libkernel uses 0x54-0x5B for its own handlers. Without an override 0x56 would run `WaitEventFlag` | event flag stubs 0x00102FA0-0x00103040 | No callers; 0x54-0x5B are overridden at boot | None (latent) |
| 10 | Server 0x80000006 (LOADFILE, in IOPRP300.IMG) is not served and its binder 0x0010B6A0 is not replaced: `sceSifBindRpc` would retry forever | `sceSifSearchModuleByName` (0x0010BD08), `sceSifStopModule` (0x0010BA70), `sceSifUnloadModule` (0x0010BC78), called by the IRXARC loader 0x0032AD90 | Only for archive entries whose name starts with `-` (unload); IRXARC.BIN has none | None |
| 11 | fileio function 22 (0x16) on 0x80000001 is not among the replaced fileio functions (find_sdk names 0-5). **Not reached** (2026-11-01) | 0x0010A890 = `sceLseek64(fd, 64-bit offset, whence)`, called by the CRI file layer's seek 0x001F9610 | Only when CRI's 64-bit flag 0x00525A60 is 1. It is set from +8 of the config the CRI file system set-up 0x001E82E0 gets; the game's call (0x0032FD10) clears that config (only +0 is set), so `sceLseek` (HLE) is used. If called, the game's code returns -9 (EBADF) without an RPC: its fd table and init flag 0x003F004C stay empty under the HLE fileio functions | None |
| 12 | `dmacman` 33-35 (`dmac_ch_set_dpcr`, `dmac_enable`, `dmac_disable`) have no case: return 0 | sio2man, 2 calls each | Every boot; the emulated SIO2 DMA (28, 32) does not need them | None |
| 13 | Syscalls with callers but no case and no live path: 0x06 LoadExecPS2, 0x07 ExecPS2, 0x7B ExecOSD (exit paths), 0x6B sceSifStopDma, 0x79 sceSifSetReg, 0x7A sceSifGetReg (their callers are replaced by HLE) | stubs 0x00102AE0, 0x00102AF0, 0x001032C0, 0x00103170, 0x001032A0, 0x001032B0 | Unreached | None |

Not gaps, but worth knowing:

- The runtime's HLE services for MCSERV (0x80000400/0x80000480), LIBSD (0x80000701) and DBCMAN stay dormant in this
  game. They start only when a module is loaded by path under one of their names; IRXARC.BIN's modules are loaded
  from a buffer (`IopSubsystem::loadModuleBuffer`) and CEI/PFM/SDM have other names. The game's own `mcserv.irx`
  and `sdrdrv.irx` register those servers, and a physical server wins anyway (`IopSubsystem::handleRpc`).
- `-0x54` at 0x0010CC00 is inside kernel-mode code of the libkernel patch (it uses `$k0`); nothing calls it.

## EE syscalls

The recompiled code calls `handleSyscall(rdram, ctx, 0)`, so the number is `$v1` as the game set it.
`dispatchNumericSyscall` first runs a handler the game installed with `SetSyscall` (0x74), keyed by that number,
then switches on the raw 32-bit value. libkernel passes the interrupt-context variants negated (`iSignalSema`:
`addiu $v1, $zero, -0x43`); the EE kernel negates a negative `$v1` and runs the same table entry (PCSX2 does the
same). The runtime does not negate: each variant needs its own `case static_cast<uint32_t>(-0xNN)` (37 of the 111
case labels), and an unlisted one goes to `TODO`, which logs and returns 0 (0x04 `Exit` aside).

The executable has 168 `syscall` instructions, 162 of them in libkernel stubs (`li $v1, N; syscall; jr $ra; nop`),
for 145 numbers; the overlays have none. Sony's stub array covers every kernel slot, so most stubs are never called:
77 stubs have callers, 58 of them reachable ones. The SFD overlay calls the main stubs for 0x12, 0x13, 0x40, 0x41,
0x42 (7 sites), 0x44 (7) and 0x64 (2). The numbers with a reachable caller:

| Number | Kernel slot | Runtime handler | Reachable caller functions | Entry |
|---|---|---|---|---|
| 0x2 | SetGsCrt | GsSetCrt | 1 | 0x102AA0 |
| 0x4 | Exit | ExitThread | 1 | 0x102AC0 |
| 0x10 | AddIntcHandler | AddIntcHandler | 5 | 0x102B80, 0x102B90 |
| 0x11 | RemoveIntcHandler | RemoveIntcHandler | 3 | 0x102BA0 |
| 0x12 | AddDmacHandler | AddDmacHandler | 3 | 0x102BB0, 0x102BC0 |
| 0x13 | RemoveDmacHandler | RemoveDmacHandler | 4 | 0x102BD0 |
| 0x14 | _EnableIntc | EnableIntc | 1 | 0x102BE0 |
| 0x15 | _DisableIntc | DisableIntc | 1 | 0x102BF0 |
| 0x16 | _EnableDmac | EnableDmac | 1 | 0x102C00 |
| 0x17 | _DisableDmac | DisableDmac | 1 | 0x102C10 |
| 0x20 | CreateThread | CreateThread | 8 | 0x102CA0 |
| 0x22 | StartThread | StartThread | 1 | 0x102CC0 |
| 0x23 | ExitThread | ExitThread | crt0 | 0x100220 |
| 0x24 | ExitDeleteThread | ExitDeleteThread | 7 | 0x102CE0 |
| 0x29 | ChangeThreadPriority | ChangeThreadPriority | 10 | 0x102D30 |
| 0x2B | RotateThreadReadyQueue | RotateThreadReadyQueue | 1 | 0x102D50 |
| 0x2F | GetThreadId | GetThreadId | 6 | 0x102D90 |
| -0x2F | GetThreadId | GetThreadId | 3 | 0x103D68 (inline) |
| 0x30 | ReferThreadStatus | ReferThreadStatus | 6 | 0x102DA0 |
| -0x31 | iReferThreadStatus | iReferThreadStatus | 1 | 0x102DB0 |
| 0x32 | SleepThread | SleepThread | 4 | 0x102DC0 |
| 0x33 | WakeupThread | WakeupThread | 3 | 0x102DD0 |
| -0x34 | iWakeupThread | iWakeupThread | 1 | 0x102DE0 |
| 0x37 | SuspendThread | SuspendThread | 2 | 0x102E10 |
| 0x39 | ResumeThread | ResumeThread | 1 | 0x102E30 |
| 0x3C | SetupThread (RFU060) | SetupThread | crt0 | 0x100008 |
| 0x3D | SetupHeap (RFU061) | SetupHeap | crt0 | 0x100008 |
| 0x3E | EndOfHeap | EndOfHeap | 1 | 0x102E80 |
| 0x40 | CreateSema | CreateSema | 19 | 0x102EA0 |
| 0x41 | DeleteSema | DeleteSema | 5 | 0x102EB0 |
| 0x42 | SignalSema | SignalSema | 72 | 0x102EC0 |
| -0x43 | iSignalSema | iSignalSema | 9 | 0x102ED0 |
| 0x44 | WaitSema | WaitSema | 64 | 0x102EE0 |
| 0x45 | PollSema | PollSema | 12 | 0x102EF0 |
| 0x4A | SetOsdConfigParam | SetOsdConfigParam | 1 | 0x102F40 |
| 0x4B | GetOsdConfigParam | GetOsdConfigParam | 1 | 0x102F50 |
| 0x56 | RFU086 (libkernel: SetTLBEntry) | override, else WaitEventFlag (gap 5, 9) | 1 | 0x10C918 |
| 0x5A | RFU090 (libkernel: kCopy) | override (gap 1), else Copy | 4 | 0x10C7C8, 0x10D038, 0x10D280, 0x10D6A0 |
| 0x5B | RFU091 (libkernel: GetEntryAddress) | override (gap 5), else GetEntryAddress | 3 | 0x10C810, 0x10D2C8, 0x10D6E8 |
| 0x64 | FlushCache | FlushCache | 38 | 0x103120 |
| 0x70 | GsGetIMR | GsGetIMR | 1 | 0x1031C0 |
| 0x71 | GsPutIMR | GsPutIMR | 2 | 0x1031E0 |
| 0x73 | SetVSyncFlag | SetVSyncFlag | 1 | 0x103210 |
| 0x74 | SetSyscall | SetSyscall | 4 | 0x10C820, 0x10D208, 0x10D270, 0x10D690 |
| 0x76 | sceSifDmaStat | sceSifDmaStat | 8 | 0x103240 |
| 0x77 | sceSifSetDma | sceSifSetDma | 6 | 0x103260 |
| -0x78 | isceSifSetDChain | sceSifSetDChain | 1 | 0x103290 |
| 0x7C | Deci2Call | Deci2Call | 6 | 0x1032D0 |
| 0x7F | GetMemorySize | GetMemorySize | 1 | 0x103300 |
| 0x80 | _GetGsDxDyOffset | none (gap 7) | 1 | 0x100658 |
| 0x82 | _InitTLB | InitTLB | 1 | 0x103310 |
| 0x83 | FindAddress | override (gap 1), else FindAddress | 1 | 0x10D0C0 |

### libkernel's kernel patch

`_InitSys` (0x0010D218, called by crt0) installs its own syscall handlers from three tables (finding 003's
"syscall patch table"):

| Table | Entries (number, handler) | Use |
|---|---|---|
| 0x003F06D0 | (0x83, 0x0010D080), (0x5A, 0x0010D048) | 0x0010D108: FindAddress over 0x80000000-0x80080000 for both handlers to locate the kernel's syscall table (saved at 0x003F06C8). The runtime's `SetSyscall` mirrors handlers at 0x80011F80, so the search ends |
| 0x003F03F8 | (0x5A, 0x0010C7D8), (0x5B, 0x80075000), (0x54, 0x0010CD40), (0x55-0x59, from GetEntryAddress) | 0x0010C830: kCopy of 0x003F0078-0x003F03A8 to 0x80075000, then the TLB helpers |
| 0x003F0378 | (0x55, 0x80075038) PutTLBEntry, (0x56, 0x800750C8) SetTLBEntry, (0x57, 0x80075108) GetTLBEntry, (0x58, 0x80075158) ProbeTLBEntry, (0x59, 0x800751A8) ExpandScratchPad, (0x03, 0x80075330) | GetEntryAddress's table, copied to 0x80075300 |

## IOP modules and imports

The game loads the 11 modules of IRXARC.BIN from a buffer (sio2man, mtapman, padman, mcman, mcserv, libsd, cri_adxi,
sdrdrv, modhsyn, modmidi, modsein) and CEI.IRX, PFM.IRX and SDM.IRX by path. IOPRP300.IMG is not loaded:
`sceSifRebootIop` only resets the IOP, and its 16 modules (SYSMEM, LOADCORE, SIFCMD, SIFMAN, THREADMAN, IOMAN,
MODLOAD, FILEIO, CDVDMAN, CDVDFSV, LOADFILE, TIMEMANI, ROMDRV, EESYNC, SYSCLIB, STDIO) are stood in for by the
IOP's native libraries and by the EE-side HLE of finding 004.

Their 483 imports all resolve: 309 to a native handler (`dispatchImport` in `iop_emulator.cpp`), 171 to another
loaded module's export table, 3 to a stub (gap 12). The scan reads the export tables with the IRX relocations: an
export at offset 0 is 0 in the file, like the table's terminator. Native imports the game calls, by library:

| Library | Ordinals | Notes |
|---|---|---|
| thbase | 4 5 6 8 10 14 20 22 23 24 26 28 33 34 35 39 40 | |
| thsemap | 4-8 | |
| thevent | 4-10 | |
| intrman | 4-7 17 18 23 | |
| sifman | 5 7 8 29 32 | |
| sifcmd | 6 7 8 10 12 14 15 16 17 19 22 23 24 25 28 | 8, 14, 25 return 0 (harmless); 28 sends and completes (gap 2, fixed); 15 and 16 are IOP to EE RPC (gap 3) |
| sysclib | 8 11 12 14 17 19-23 27 29 30 32 36 | |
| timrman | 4 6 7 9 11 16 20 22 23 | |
| loadcore | 5 6 7 27 | |
| vblank | 5 8 9 | |
| ioman | 20 21 | mcman's AddDrv/DelDrv |
| dmacman | 28 32 (33-35 stubs) | |
| secrman | 4 5 6 | 6 returns 1 (card authenticated) |
| cdvdman | 24 | sceCdReadClock, for mcman |
| modload | 13 | |
| sysmem | 14 | Kprintf |
| stdio | 4 | printf |

## SIF RPC servers

| Server | EE bind (function) | Served by | Function numbers called (reachable) |
|---|---|---|---|
| 0x80000001 fileio | 0x00107DE4 (`sceFsInit`, HLE) | runtime (EE HLE) | 0-5 through replaced functions; 22 from 0x0010A890 (gap 11) |
| 0x80000003 iopheap | 0x0010B19C (`sceSifInitIopHeap`, HLE) | runtime (EE HLE) | 1-9, all from replaced functions |
| 0x80000006 loadfile | 0x0010B6D4 (0x0010B6A0) | nobody | 7, 8, 9, 255 (gap 10); 6 through `sceSifLoadModuleBuffer` (HLE) |
| 0x80000100, 0x80000101 pad | 0x0010F1F4, 0x0010F248 | the pad HLE (finding 015; padman.irx with `PS2X_IOP_HLE_PAD=0`) | 1 |
| 0x80000400 mcserv | 0x00112628 | mcserv.irx | 254, 2, 3, 5, 10, 13, 15, 16, 17; 1 and 6 through a client pointer the scan cannot follow, in libmc too (0x00113178, 0x00112EE0); 4, 12, 14, 18, 20-22, 27, 53 unreached |
| 0x80000592-0x8000059A libcdvd | in `sceCdInit`, `sceCdSearchFile`, `sceCdDiskReady` (HLE); 0x80000593 and 0x80000595 binders 0x001114E8 and 0x001111E8 unreached | runtime (EE HLE) | all through replaced functions; N-command 14 at 0x0011138C unreached |
| 0x8000059C libcdvd | 0x00111CB0 (0x00111BF0) | nobody | 0 (gap 4) |
| 0x80000900 mtapman | 0x002062B4 | the pad HLE (finding 015; mtapman.irx with `PS2X_IOP_HLE_PAD=0`) | 1, 3, 5, 6 |
| computed (CRI ADX) | 0x001FA594 (0x001FA550) | cri_adxi.irx | 2, 3, one computed |

The IOP modules register 0x80000900 (mtapman), 0x80000100 and 0x80000101 (padman), 0x80000400 (mcserv),
0x80000701 (sdrdrv) and one computed id (cri_adxi); mcman and sdrdrv bind EE servers (gap 3).

libcdvd and libmc: the 13 libcdvd functions of `src/sdk_functions.inc` (`sceCdInit`, `sceCdSearchFile`,
`sceCdSync`, `sceCdSyncS`, `sceCdDiskReady`, `sceCdRead`, `sceCdSeek`, `sceCdGetDiskType`, `sceCdGetError`,
`sceCdStatus`, `sceCdBreak`, `sceCdMmode`, `sceCdReadClock`) are the runtime's; the only other libcdvd client
function that is reachable is 0x00111BF0 (gap 4). No libmc function is replaced: libmc's RPCs go to the game's
`mcserv.irx` on the emulated IOP and SIO2.

## Checking at run time

| Gap | How |
|---|---|
| 1 | Nothing to check: `invokeCurrent` does not return (gap 1) |
| 2, 3 | `PS2X_SIF_CMD_LOG=1` lists each IOP command id once with its caller (0x80000019 from padman = its interrupt mode); gap 3 prints `[iop-rpc] IOP 0x... binds EE server 0x80000400 ...` once per boot (mcman), and `[iop-rpc] ... calls EE server ... unhandled, dropped` once per server and function for a call (a problem line for the test tools) |
| 4 | `TOA_HLE_LOG=1`: a `sceCdDiskReady` call with `ra` = 0x00111DB8 is the fallback after the failed binds (not expected: see gap 4) |
| 11 | `PS2X_IOP_RPC_STATS=1` shows sid 0x80000001 fn 22 if it is called (not expected: see gap 11) |
| HLE routes | The debugger's IOP/SIF tab lists the RPC servers; MCSERV/LIBSD should be served by the modules |
