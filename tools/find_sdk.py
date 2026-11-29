#!/usr/bin/env python3
"""Locate the Sony SDK functions that toa.exe replaces with runtime handlers (HLE) in SLUS_213.86.

  python tools/find_sdk.py <SLUS_213.86> <generated dir> <out.inc>

The executable has no symbols, so each function is found from what it does (the method column of the output):
  bind     sceSifBindRpc: the callee whose call sites pass an RPC server id (0x8000xxxx) in a1.
  call     sceSifCallRpc: the callee called most often with a bound RPC client in a0.
  stat     sceSifCheckStatRpc: the next most called callee with a client in a0 (a small function).
  binder   the function that binds a server and is the public entry for it (sceCdInit, sceSifInitIopHeap...).
  rpc      a client function, named by the server and function number of its sceSifCallRpc call (PS2SDK's
           numbering of the same protocol).
  string   the function that loads a characteristic string ("rom0:UDNL " -> sceSifRebootIop).
  sync     sceCdSync / sceCdSyncS: the callers of sceSifCheckStatRpc on the N- and S-command clients.
Function starts come from the recompiler's output (generated/sub_XXXXXXXX_*.cpp).
"""
import bisect
import collections
import hashlib
import os
import re
import struct
import sys

SHA1 = '14433ab91a8d93a83a34cefba41b93d843912bb2'
BASE, OFF, TEXT_END = 0x00100000, 0x100, 0x003C4030
GP = 0x005DD4F0  # .reginfo ri_gp_value

FILEIO, IOPHEAP, LOADFILE = 0x80000001, 0x80000003, 0x80000006
CD_INIT, CD_SCMD, CD_NCMD, CD_SEARCH, CD_DISKREADY = 0x80000592, 0x80000593, 0x80000595, 0x80000597, 0x8000059A
BINDERS = {CD_INIT: 'sceCdInit', CD_SEARCH: 'sceCdSearchFile', CD_DISKREADY: 'sceCdDiskReady',
           IOPHEAP: 'sceSifInitIopHeap', FILEIO: 'sceFsInit'}
RPC_NAMES = {
    FILEIO: {0: 'sceOpen', 1: 'sceClose', 2: 'sceRead', 3: 'sceWrite', 4: 'sceLseek', 5: 'sceIoctl'},
    # 4 and 6 are not in PS2SDK: Sony's sceSifAllocSysMemory(type, size, addr), which the IRXARC loader uses for the
    # IOP buffer it sends each module to before sceSifLoadModuleBuffer, and sceSifQueryMaxFreeMemSize() (finding 004).
    IOPHEAP: {1: 'sceSifAllocIopHeap', 2: 'sceSifFreeIopHeap', 3: 'sceSifLoadIopHeap', 4: 'sceSifAllocSysMemory',
              6: 'sceSifQueryMaxFreeMemSize'},
    LOADFILE: {6: 'sceSifLoadModuleBuffer'},
    CD_NCMD: {1: 'sceCdRead', 4: 'sceCdGetToc', 5: 'sceCdSeek', 6: 'sceCdStandby', 7: 'sceCdStop', 8: 'sceCdPause'},
    CD_SCMD: {1: 'sceCdReadClock', 3: 'sceCdGetDiskType', 4: 'sceCdGetError', 5: 'sceCdTrayReq',
              0x0C: 'sceCdStatus', 0x16: 'sceCdBreak', 0x22: 'sceCdMmode'},
}
# Placed by hand, evidence in docs/findings/004-sdk-functions.md.
MANUAL = {
    # _CdCheckSCmd(0x22) (PS2SDK's CD_SCMD_MMODE), then an S-command RPC with the media mode; the game calls it right
    # after sceCdInit, as in Sony's samples (sceCdInit(SCECdINIT); sceCdMmode(SCECdDVD)).
    'sceCdMmode': (0x00112388, 'S-command 0x22 after sceCdInit'),
    # libsif's sender behind sceSifSendCmd and isceSifSendCmd: it fills in the command header (sizes, extra data
    # destination, id) and two SIF DMA descriptors, the packet's with attr 0x44 to the IOP command buffer, then calls
    # sceSifSetDma (0x103260) or isceSifSetDma (0x103270) by its mode argument.
    '_sceSifSendCmd': (0x001060B0, 'SIF command sender, attr 0x44 descriptor'),
    # The software registers at 0x005DA100, which libsif's SIF_CMD_SET_SREG handler (0x00105C88) writes: replaced
    # together, since that handler is registered by sceSifInitCmd, which is replaced with sceSifInitRpc.
    'sceSifGetSreg': (0x00105CB8, 'reads sregs[reg] at 0x005DA100'),
    'sceSifSetSreg': (0x00105CD0, 'writes sregs[reg] at 0x005DA100'),
}
CALLER_SAVED = set(range(1, 16)) | {24, 25, 31}


class Image:
    def __init__(self, data):
        self.data = data

    def word(self, a):
        return struct.unpack_from('<I', self.data, OFF + a - BASE)[0]

    def cstr(self, a):
        i = OFF + a - BASE
        return self.data[i:i + 64].split(b'\0')[0]


def sx16(v):
    return ((v & 0xFFFF) ^ 0x8000) - 0x8000


def written_gpr(w):
    """The general register an instruction writes, or None (stores, branches, jumps)."""
    op = w >> 26
    rs, rt, rd = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
    if op == 0:
        return None if (w & 0x3F) in (0x08, 0x0C, 0x0D, 0x0F, 0x11, 0x13) else rd
    if op == 0x1C:
        return rd
    if op in (0x11, 0x12) and rs in (0, 1, 2):  # mfc1/dmfc1/cfc1, qmfc2/cfc2
        return rt
    if op in (0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x18, 0x19, 0x1A, 0x1B, 0x1E,
              0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x37):
        return rt
    return None


def scan_calls(img, lo, hi):
    """(site, target, a0, a1, a2, a3) of every jal in [lo, hi), with registers tracked linearly."""
    regs = {0: 0, 28: GP}
    out = []
    a = lo
    while a < hi:
        w = img.word(a)
        if w >> 26 == 3:
            step(regs, img.word(a + 4))
            out.append((a, (w & 0x3FFFFFF) << 2) + tuple(regs.get(r) for r in (4, 5, 6, 7)))
            for r in CALLER_SAVED:
                regs.pop(r, None)
            a += 8
            continue
        if w >> 26 == 0 and (w & 0x3F) == 0x09:  # jalr
            for r in CALLER_SAVED:
                regs.pop(r, None)
        else:
            step(regs, w)
        a += 4
    return out


def true_start(img, fn, site):
    """The start of the function holding a call site. The recompiler merges a function only reached through a
    pointer into the one before it; such a function starts with a prologue right after the previous jr ra."""
    a = site
    while a >= fn + 12:
        if img.word(a - 8) == 0x03E00008:  # jr ra, then its delay slot
            b = a
            while img.word(b) == 0 and b < site:
                b += 4
            w = img.word(b)
            if w >> 16 == 0x27BD and w & 0x8000:  # addiu sp, sp, -N
                return b
        a -= 4
    return fn


def step(regs, w):
    op = w >> 26
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    if op == 0x0F:
        regs[rt] = (w & 0xFFFF) << 16
    elif op in (0x09, 0x19) and rs in regs:
        regs[rt] = (regs[rs] + sx16(w)) & 0xFFFFFFFF
    elif op == 0x0D and rs in regs:
        regs[rt] = regs[rs] | (w & 0xFFFF)
    elif op == 0 and (w & 0x3F) in (0x21, 0x25, 0x2D) and rt == 0 and rs in regs:  # addu/or/daddu rd, rs, zero
        regs[(w >> 11) & 31] = regs[rs]
    else:
        r = written_gpr(w)
        if r:
            regs.pop(r, None)
    regs[0] = 0


def main():
    if len(sys.argv) != 4:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    data = open(sys.argv[1], 'rb').read()
    if hashlib.sha1(data).hexdigest() != SHA1:
        print('error: %s is not SLUS_213.86 of the USA disc' % sys.argv[1], file=sys.stderr)
        return 1
    img = Image(data)
    starts = sorted(int(m.group(1), 16) for f in os.listdir(sys.argv[2])
                    for m in [re.match(r'sub_([0-9A-F]{8})_0x', f)] if m and int(m.group(1), 16) < TEXT_END)
    if not starts:
        print('error: no recompiled functions in %s (run build.bat)' % sys.argv[2], file=sys.stderr)
        return 1
    owner = lambda a: starts[bisect.bisect_right(starts, a) - 1]
    size = lambda a: (starts[bisect.bisect_right(starts, a)] if a < starts[-1] else TEXT_END) - a
    calls = []
    for i, lo in enumerate(starts):
        hi = starts[i + 1] if i + 1 < len(starts) else TEXT_END
        calls += [(lo,) + c for c in scan_calls(img, lo, hi)]

    found = {}  # name -> (address, method)

    def put(name, addr, method):
        if name in found and found[name][0] != addr:
            print('warning: %s at %08X and %08X; keeping the first' % (name, found[name][0], addr), file=sys.stderr)
            return
        found[name] = (addr, method)

    by_server = collections.Counter(t for _, _, t, _, a1, _, _ in calls if a1 is not None and a1 >> 16 == 0x8000)
    bind = by_server.most_common(1)[0][0]
    put('sceSifBindRpc', bind, 'bind')
    clients = {}
    for fn, site, t, a0, a1, _, _ in calls:
        if t == bind and a0 is not None and a1 is not None:
            clients[a0] = a1
            if a1 in BINDERS:
                put(BINDERS[a1], fn, 'binder')
    for name, (addr, why) in MANUAL.items():
        put(name, addr, 'manual')
    with_client = collections.Counter(t for _, _, t, a0, _, _, _ in calls if t != bind and a0 in clients)
    call = with_client.most_common(1)[0][0]
    put('sceSifCallRpc', call, 'call')
    stat = next((t for t, _ in with_client.most_common() if t not in (call, bind) and
                 starts[bisect.bisect_right(starts, t)] - t <= 0x80), None)
    if stat:
        put('sceSifCheckStatRpc', stat, 'stat')
    # Helpers that wrap sceSifCallRpc take (client, function number) too (libfileio's calls go through one).
    callees = collections.defaultdict(set)
    for fn, site, t, *_ in calls:
        callees[fn].add(t)
    rpc_like = {call} | {t for _, _, t, a0, a1, _, _ in calls
                         if a0 in clients and a1 is not None and t != bind and call in callees.get(t, ())}
    for fn, site, t, a0, a1, _, _ in calls:
        if a0 not in clients:
            continue
        server = clients[a0]
        if t in rpc_like and a1 is not None and RPC_NAMES.get(server, {}).get(a1):
            put(RPC_NAMES[server][a1], true_start(img, fn, site), 'rpc')
        elif t == stat and server in (CD_NCMD, CD_SCMD):
            put('sceCdSync' if server == CD_NCMD else 'sceCdSyncS', fn, 'sync')

    # sceSifInitRpc registers the RPC command handlers 0x80000008/9/A/C through sceSifAddCmdHandler.
    rpc_cmds = {0x80000008, 0x80000009, 0x8000000A, 0x8000000C}
    per_fn = collections.defaultdict(lambda: collections.defaultdict(set))
    for fn, site, t, a0, *_ in calls:
        if a0 in rpc_cmds:
            per_fn[fn][t].add(a0)
    for fn, targets in per_fn.items():
        for t, cids in targets.items():
            if cids == rpc_cmds:
                put('sceSifInitRpc', fn, 'cmd-handlers')
                put('sceSifAddCmdHandler', t, 'cmd-handlers')

    # sceSifLoadModule: the small wrapper of the loadfile call whose function number is computed. A second one
    # passes its caller's result pointer through in $a3 (a load-and-start variant); sceSifLoadModule has no result
    # argument and gives the core its own stack slot.
    def sets_a3(fn):
        for a in range(fn, fn + size(fn), 4):
            w = img.word(a)
            op = w >> 26
            if (op == 0 and (w >> 11) & 31 == 7) or (op in (0x08, 0x09, 0x0D, 0x0F, 0x19) and (w >> 16) & 31 == 7):
                return True
        return False

    lf_core = {fn for fn, site, t, a0, a1, _, _ in calls if t == call and clients.get(a0) == LOADFILE and a1 is None}
    wrappers = sorted({fn for fn, site, t, *_ in calls if t in lf_core and size(fn) <= 0x40})
    if len(wrappers) > 1:
        wrappers = [fn for fn in wrappers if sets_a3(fn)]
    if len(wrappers) == 1:
        put('sceSifLoadModule', wrappers[0], 'loadfile-wrapper')
    else:
        print('loadfile-wrapper: %d candidates %s' % (len(wrappers), ' '.join('%08X' % w for w in wrappers)),
              file=sys.stderr)

    for a in range(BASE, TEXT_END, 4):  # lui/addiu pairs that load "rom0:UDNL "
        w = img.word(a)
        if w >> 26 != 0x0F:
            continue
        for k in range(1, 9):
            x = img.word(a + 4 * k)
            if x >> 26 == 0x09 and (x >> 21) & 31 == (w >> 16) & 31:
                v = (((w & 0xFFFF) << 16) + sx16(x)) & 0xFFFFFFFF
                if BASE <= v < BASE + 0x4D7800 and img.cstr(v) == b'rom0:UDNL ':
                    put('sceSifRebootIop', owner(a), 'string')
                break

    # The IOP start-up of Sony's samples, which the game follows:
    #   sceSifInitRpc; sceSifRebootIop...; while (!sceSifSyncIop()); sceSifInitRpc; sceSifInitIopHeap;
    #   sceSifLoadFileReset; sceFsReset
    if 'sceSifRebootIop' in found and 'sceSifInitRpc' in found:
        reboot, initrpc = found['sceSifRebootIop'][0], found['sceSifInitRpc'][0]
        for fn in sorted({fn for fn, site, t, *_ in calls if t == reboot}):
            seq = [t for f2, site, t, *_ in calls if f2 == fn]
            last_reboot = max(i for i, t in enumerate(seq) if t == reboot)
            after = seq[last_reboot + 1:]
            if len(after) >= 5 and after[1] == initrpc and found.get('sceSifInitIopHeap', (None,))[0] == after[2]:
                put('sceSifSyncIop', after[0], 'sequence')
                put('sceSifLoadFileReset', after[3], 'sequence')
                put('sceFsReset', after[4], 'sequence')

    with open(sys.argv[3] + '.tmp', 'w', newline='\n') as o:
        o.write('// Generated by tools/find_sdk.py from SLUS_213.86 - do not edit.\n')
        o.write('// X(guest address, SDK name, how it was found)\n')
        for name, (addr, method) in sorted(found.items(), key=lambda kv: kv[1][0]):
            o.write('X(0x%08Xu, %s, "%s")\n' % (addr, name, method))
    os.replace(sys.argv[3] + '.tmp', sys.argv[3])
    for name, (addr, method) in sorted(found.items(), key=lambda kv: kv[1][0]):
        print('%08X  %-24s %s' % (addr, name, method))
    print('%d functions -> %s; RPC clients: %s' % (len(found), sys.argv[3],
          ', '.join('%08X=%X' % kv for kv in sorted(clients.items()))))
    return 0


if __name__ == '__main__':
    sys.exit(main())
