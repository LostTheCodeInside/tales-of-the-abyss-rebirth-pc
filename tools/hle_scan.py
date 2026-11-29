#!/usr/bin/env python3
"""What SLUS_213.86 asks of the runtime against what runtime/ implements (finding 008). Static only.

  python tools/hle_scan.py [--port DIR] [--json OUT] [--all]

Reads disc/ (the executable, its four code overlays, IRXARC.BIN, IOPRP300.IMG, CEI/PFM/SDM.IRX), generated/
(function starts), src/sdk_functions.inc and the runtime sources, and prints three reports:
  syscalls  each EE syscall site with its number (the li $v1 before it), the function that holds it, its direct
            callers and whether that function is reachable (from the entry point and from every function pointer
            found in data or built by lui/addiu: an over-approximation), against the cases of the runtime's
            Dispatcher.cpp (the number as the game passes it, negative for the i* variants).
  imports   each import of the IOP modules the game loads (the 11 of IRXARC.BIN and the three .IRX), with its call
            count and how the runtime's IOP serves it: a native handler, another loaded module's export, or
            nothing ("[IOP] unhandled import", v0 = 0). IOPRP300.IMG is not loaded by the runtime
            (sceSifRebootIop only resets the IOP), so its modules are listed as the libraries' providers on a PS2.
  rpc       the RPC servers the EE binds and the function numbers it calls on each client, the servers the IOP
            modules register, and the runtime's HLE services. --all lists every call site.
"""
import argparse
import bisect
import collections
import json
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from prep_elf import REGIONS  # noqa: E402  code and data ranges of the main executable (finding 003)

GP = 0x005DD4F0  # .reginfo ri_gp_value of SLUS_213.86; the overlays run with the same gp
OVL_BASE = 0x0064B880
OVERLAYS = (('btl', 'OV_PDVD_BTL_US.OVL'), ('skit', 'OV_PDVD_SKIT_US.OVL'), ('field', 'OV_PDVD_FIELD_US.OVL'),
            ('sfd', 'OV_PDVD_SFD_US.OVL'))
GAME_IRX = ('CEI.IRX', 'PFM.IRX', 'SDM.IRX')  # loaded by path, cdrom0:\%s;1
SIFCMD_BIND, SIFCMD_REGISTER = 15, 17  # sifcmd export ordinals of sceSifBindRpc and sceSifRegisterRpc

# EE kernel table entries by number (PCSX2's R5900 bios[] names, PS2SDK's where those say RFU). libkernel passes the
# interrupt-context variants negated (iSignalSema: -0x43); the kernel negates a negative $v1 and runs the same
# entry. RFU slots are free for libkernel's own handlers, installed with SetSyscall (0x74).
SYSCALL_NAMES = {
    0x01: 'ResetEE', 0x02: 'SetGsCrt', 0x03: 'RFU003', 0x04: 'Exit', 0x06: 'LoadExecPS2', 0x07: 'ExecPS2',
    0x0A: 'AddSbusIntcHandler', 0x0B: 'RemoveSbusIntcHandler', 0x0C: 'Interrupt2Iop',
    0x0D: 'SetVTLBRefillHandler', 0x0E: 'SetVCommonHandler', 0x0F: 'SetVInterruptHandler',
    0x10: 'AddIntcHandler', 0x11: 'RemoveIntcHandler', 0x12: 'AddDmacHandler', 0x13: 'RemoveDmacHandler',
    0x14: '_EnableIntc', 0x15: '_DisableIntc', 0x16: '_EnableDmac', 0x17: '_DisableDmac', 0x18: '_SetAlarm',
    0x19: '_ReleaseAlarm', 0x1A: '_iEnableIntc', 0x1B: '_iDisableIntc', 0x1C: '_iEnableDmac', 0x1D: '_iDisableDmac',
    0x1E: '_iSetAlarm', 0x1F: '_iReleaseAlarm', 0x20: 'CreateThread', 0x21: 'DeleteThread', 0x22: 'StartThread',
    0x23: 'ExitThread', 0x24: 'ExitDeleteThread', 0x25: 'TerminateThread', 0x26: 'iTerminateThread',
    0x27: 'DisableDispatchThread', 0x28: 'EnableDispatchThread', 0x29: 'ChangeThreadPriority',
    0x2A: 'iChangeThreadPriority', 0x2B: 'RotateThreadReadyQueue', 0x2C: 'iRotateThreadReadyQueue',
    0x2D: 'ReleaseWaitThread', 0x2E: 'iReleaseWaitThread', 0x2F: 'GetThreadId', 0x30: 'ReferThreadStatus',
    0x31: 'iReferThreadStatus', 0x32: 'SleepThread', 0x33: 'WakeupThread', 0x34: 'iWakeupThread',
    0x35: 'CancelWakeupThread', 0x36: 'iCancelWakeupThread', 0x37: 'SuspendThread', 0x38: 'iSuspendThread',
    0x39: 'ResumeThread', 0x3A: 'iResumeThread', 0x3B: 'JoinThread', 0x3C: 'SetupThread (RFU060)',
    0x3D: 'SetupHeap (RFU061)', 0x3E: 'EndOfHeap', 0x40: 'CreateSema', 0x41: 'DeleteSema', 0x42: 'SignalSema',
    0x43: 'iSignalSema', 0x44: 'WaitSema', 0x45: 'PollSema', 0x46: 'iPollSema', 0x47: 'ReferSemaStatus',
    0x48: 'iReferSemaStatus', 0x49: 'iDeleteSema', 0x4A: 'SetOsdConfigParam', 0x4B: 'GetOsdConfigParam',
    0x4C: 'GetGsHParam', 0x4D: 'GetGsVParam', 0x4E: 'SetGsHParam', 0x4F: 'SetGsVParam',
    0x50: 'RFU080', 0x51: 'RFU081', 0x52: 'RFU082', 0x53: 'RFU083', 0x54: 'RFU084', 0x55: 'RFU085', 0x56: 'RFU086',
    0x57: 'RFU087', 0x58: 'RFU088', 0x59: 'RFU089', 0x5A: 'RFU090 (kCopy)', 0x5B: 'RFU091 (GetEntryAddress)',
    0x5C: 'EnableIntcHandler', 0x5D: 'DisableIntcHandler', 0x5E: 'EnableDmacHandler', 0x5F: 'DisableDmacHandler',
    0x60: 'KSeg0', 0x61: 'EnableCache', 0x62: 'DisableCache', 0x63: 'GetCop0', 0x64: 'FlushCache',
    0x66: 'CpuConfig', 0x67: 'iGetCop0', 0x68: 'iFlushCache', 0x6A: 'iCpuConfig', 0x6B: 'sceSifStopDma',
    0x6C: 'SetCPUTimerHandler', 0x6D: 'SetCPUTimer', 0x6E: 'SetOsdConfigParam2', 0x6F: 'GetOsdConfigParam2',
    0x70: 'GsGetIMR', 0x71: 'GsPutIMR', 0x72: 'SetPgifHandler', 0x73: 'SetVSyncFlag', 0x74: 'SetSyscall',
    0x75: '_print', 0x76: 'sceSifDmaStat', 0x77: 'sceSifSetDma', 0x78: 'sceSifSetDChain', 0x79: 'sceSifSetReg',
    0x7A: 'sceSifGetReg', 0x7B: 'ExecOSD', 0x7C: 'Deci2Call', 0x7D: 'PSMode', 0x7E: 'MachineType',
    0x7F: 'GetMemorySize', 0x80: '_GetGsDxDyOffset', 0x82: '_InitTLB', 0x83: 'FindAddress', 0x85: 'SetMemoryMode',
    0xFC: 'SetAlarm', 0xFD: 'iSetAlarm', 0xFE: 'ReleaseAlarm', 0xFF: 'iReleaseAlarm',
}

# How runtime/ps2xIOP/src/emulator/iop_emulator.cpp (dispatchImport) serves an import of a library with a native
# handler when the handler has no case for the ordinal: "next" goes on to the loaded modules' export tables,
# "missing" stops ("[IOP] unhandled import", v0 = 0). (file, function) locate the handler's switch (ordinal).
NATIVE = {
    'sysmem': ('emulator/imports/iop_sysmem.cpp', 'dispatchImport', 'next'),
    'cdvdman': ('emulator/imports/iop_cdvd.cpp', 'dispatchImport', 'next'),
    'loadcore': ('emulator/imports/iop_loadcore.cpp', 'dispatchImport', 'next'),
    'thbase': ('emulator/core/iop_kernel.cpp', 'dispatchThreadImport', 'missing'),
    'threadman': ('emulator/core/iop_kernel.cpp', 'dispatchThreadImport', 'missing'),
    'thsemap': ('emulator/core/iop_kernel.cpp', 'dispatchSemaphoreImport', 'missing'),
    'thevent': ('emulator/core/iop_kernel.cpp', 'dispatchEventImport', 'missing'),
    'sifcmd': ('emulator/services/iop_rpc.cpp', 'dispatchSifCmdImport', 'missing'),
    'intrman': ('emulator/imports/iop_intrman.cpp', 'dispatchImport', 'next'),
    'ioman': ('emulator/imports/iop_ioman.cpp', 'dispatchImport', 'next'),
    'sifman': ('emulator/services/iop_rpc.cpp', 'dispatchSifManImport', 'missing'),
    'vblank': ('emulator/imports/iop_vblank.cpp', 'dispatchImport', 'next'),
    'timrman': ('emulator/imports/iop_timrman.cpp', 'dispatchImport', 'next'),
    'stdio': ('emulator/imports/iop_stdio.cpp', 'dispatchImport', 'next'),
    'sysclib': ('emulator/imports/iop_sysclib.cpp', 'dispatchImport', 'missing'),
    'heaplib': ('emulator/imports/iop_heaplib.cpp', 'dispatchImport', 'next'),
}
# Handled inline in dispatchImport: library -> ({ordinal: name}, ordinals without a case: "next" or "stub0").
INLINE = {
    'secrman': ({4: 'SecrSetMcCommandHandler', 5: 'SecrSetMcDevIDHandler', 6: '(returns 1)'}, 'next'),
    'modload': ({13: '(check KELF path callback)'}, 'next'),
    'dmacman': ({28: 'dmac_request (SIO2)', 32: 'dmac_transfer (SIO2)'}, 'stub0'),
}


def u32(data, off):
    return struct.unpack_from('<I', data, off)[0]


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


def jump_target(addr, w):
    return ((addr + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)


def written_gpr(w):
    """The general register an instruction writes (None for none or $zero)."""
    op, rs, rt, rd = w >> 26, (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
    if op == 0:
        return None if (w & 63) in (0x08, 0x0C, 0x0D, 0x0F, 0x11, 0x13, 0x18, 0x19, 0x1A, 0x1B) else rd or None
    if op == 1:
        return 31 if rt in (0x10, 0x11, 0x12, 0x13) else None
    if op == 3:
        return 31
    if op in (0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x18, 0x19, 0x1A, 0x1B, 0x1E) or 0x20 <= op <= 0x27 \
            or op == 0x37:
        return rt or None
    if op in (0x10, 0x11, 0x12) and rs in (0, 1, 2):  # mfc0/mfc1/qmfc2, cfc
        return rt or None
    if op == 0x1C:  # MMI
        return rd or None
    return None


def simulate(word, lo, hi, gp=None):
    """Constants in the registers after running lo..hi linearly (lui/addiu/ori/move; gp-relative addresses)."""
    regs = {0: 0}
    if gp is not None:
        regs[28] = gp
    for a in range(lo, hi, 4):
        w = word(a)
        if w is None:
            regs = {0: 0} if gp is None else {0: 0, 28: gp}
            continue
        op, rs, rt, rd = w >> 26, (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
        value = None
        if op == 0x0F:
            value = (w & 0xFFFF) << 16
        elif op in (0x09, 0x19) and rs in regs:
            value = (regs[rs] + sx16(w & 0xFFFF)) & 0xFFFFFFFF
        elif op == 0x0D and rs in regs:
            value = regs[rs] | (w & 0xFFFF)
        elif op == 0 and (w & 63) in (0x21, 0x25, 0x2D) and rt == 0 and rs in regs:
            value = regs[rs]
        dest = written_gpr(w)
        if dest:
            if value is None:
                regs.pop(dest, None)
            else:
                regs[dest] = value
    return regs


def braces(text, start):
    """End (exclusive) of the brace block that opens at or after start."""
    i = text.index('{', start)
    depth = 0
    for j in range(i, len(text)):
        if text[j] == '{':
            depth += 1
        elif text[j] == '}':
            depth -= 1
            if not depth:
                return i, j + 1
    raise ValueError('unbalanced braces')


def strip_cpp(text):
    """C++ source without comments and string literals (same length, so offsets hold)."""
    def blank(m):
        return re.sub(r'[^\n]', ' ', m.group(0))
    return re.sub(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', blank, text, flags=re.S)


def case_labels(path, function):
    """{value: comment} of the top level of the first switch (ordinal) in function, and what its default does."""
    raw = open(path, encoding='utf-8', errors='replace').read()
    text = strip_cpp(raw)
    m = re.search(r'\b%s\s*\(\s*uint16_t\s+ordinal' % re.escape(function), text)
    if not m:
        raise ValueError('%s: no %s(uint16_t ordinal' % (path, function))
    body_lo, body_hi = braces(text, m.end())
    s = text.find('switch (ordinal)', body_lo, body_hi)
    if s < 0:
        raise ValueError('%s: %s has no switch (ordinal)' % (path, function))
    lo, hi = braces(text, s)
    labels, default = {}, 'missing'
    depth = 0
    i = lo
    while i < hi:
        c = text[i]
        if c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
        elif depth == 1 and text.startswith('case', i) and not text[i - 1].isalnum():
            cm = re.match(r'case\s+(0x[0-9A-Fa-f]+|\d+)u?\s*:', text[i:])
            if cm:
                line_end = raw.find('\n', i)
                comment = re.search(r'//\s*(.*)', raw[i:line_end])
                labels[int(cm.group(1), 0)] = comment.group(1).strip() if comment else ''
                i += cm.end()
                continue
        elif depth == 1 and text.startswith('default', i) and not text[i - 1].isalnum():
            tail = text[i:text.find('}', i)]
            default = 'missing' if re.search(r'return\s+false', tail) else 'stub0'
        i += 1
    return labels, default


# ---- EE ----------------------------------------------------------------------------------------------------------

class Space:
    """An EE address space with its code ranges and function starts: the main executable or one overlay."""

    def __init__(self, name, base, data, code, data_ranges, starts):
        self.name, self.base, self.data = name, base, data
        self.code, self.data_ranges = code, data_ranges
        self.starts = sorted(starts)
        self.start_set = set(self.starts)

    def word(self, a):
        off = a - self.base
        return u32(self.data, off) if 0 <= off <= len(self.data) - 4 else None

    def owner(self, a):
        i = bisect.bisect_right(self.starts, a) - 1
        return self.starts[i] if i >= 0 else None

    def in_code(self, a):
        return any(lo <= a < hi for lo, hi in self.code)

    def code_words(self):
        for lo, hi in self.code:
            for a in range(lo, hi, 4):
                yield a, self.word(a)


def load_main(path, starts):
    data = open(path, 'rb').read()
    entry = u32(data, 0x18)
    phoff, phnum = u32(data, 0x1C), struct.unpack_from('<H', data, 0x2C)[0]
    image = None
    for i in range(phnum):
        p_type, p_off, p_vaddr, _, p_filesz = struct.unpack_from('<5I', data, phoff + 32 * i)
        if p_type == 1 and p_filesz:
            image = (p_vaddr, data[p_off:p_off + p_filesz])
    code = [(lo, hi) for name, lo, hi in REGIONS if name == '.text']
    data_ranges = [(lo, hi) for name, lo, hi in REGIONS if name == '.data']
    return Space('main', image[0], image[1], code, data_ranges, starts), entry


def load_overlay(name, path, starts):
    ovl = open(path, 'rb').read()
    _, load, text, data = struct.unpack_from('<4I', ovl, 4)
    ctors_lo, ctors_hi = struct.unpack_from('<2I', ovl, 0x18)
    text_lo, text_hi = load + 0x40, load + 0x40 + text
    code = [(text_lo, text_hi)]
    # Static initialisers at the end of the data, before the table of their addresses (tools/ovl2elf.py).
    if load <= ctors_lo < ctors_hi <= text_hi + data:
        targets = [u32(ovl, a - load) for a in range(ctors_lo, ctors_hi, 4)]
        in_data = [t for t in targets if text_hi <= t < text_hi + data]
        if in_data:
            code.append((min(in_data), ctors_lo))
    data_ranges = [(text_hi, load + len(ovl))]
    return Space(name, load, ovl, code, data_ranges, starts)


def function_starts(generated):
    """Function starts per space from the recompiler's output file names, or None without generated/."""
    if not os.path.isdir(generated):
        return None
    starts = {'main': set()}
    for f in os.listdir(generated):
        m = re.match(r'sub_([0-9A-Fa-f]{8})_', f)
        if m:
            starts['main'].add(int(m.group(1), 16))
    for name, _ in OVERLAYS:
        d = os.path.join(generated, 'ovl_' + name)
        starts[name] = set()
        if os.path.isdir(d):
            for f in os.listdir(d):
                m = re.match(r'\w+?_sub_([0-9A-Fa-f]{8})_', f)
                if m:
                    starts[name].add(int(m.group(1), 16))
    return starts


def sdk_functions(path):
    out = {}
    for line in open(path):
        m = re.match(r'X\((0x[0-9A-Fa-f]+)u?,\s*(\w+)', line)
        if m:
            out[int(m.group(1), 16)] = m.group(2)
    return out


def dispatcher_cases(path):
    """{syscall number as uint32: handler} from Dispatcher.cpp's switch."""
    cases, pending = {}, []
    for line in open(path, encoding='utf-8'):
        for m in re.finditer(r'case\s+(?:static_cast<uint32_t>\((-?0x[0-9A-Fa-f]+)\)|(0x[0-9A-Fa-f]+)):', line):
            pending.append(int(m.group(1) or m.group(2), 16) & 0xFFFFFFFF)
        call = re.search(r'([A-Za-z_][\w:]*)\(rdram, ctx, runtime\)', line)
        if pending and call:
            for n in pending:
                cases[n] = call.group(1)
            pending = []
        elif pending and 'vectorHandlers' in line:
            for n in pending:
                cases[n] = '(inline: records the vector handler, returns the previous one)'
            pending = []
    return cases


def signed(n):
    return n - (1 << 32) if n & 0x80000000 else n


def fmt_num(n):
    s = signed(n)
    return '-0x%X' % -s if s < 0 else '0x%X' % s


def scan_ee(port, disc, generated):
    starts = function_starts(generated) or {}
    main, entry = load_main(os.path.join(disc, 'SLUS_213.86'), starts.get('main', ()))
    spaces = [main] + [load_overlay(n, os.path.join(disc, f), starts.get(n, ())) for n, f in OVERLAYS]
    hle = sdk_functions(os.path.join(port, 'src', 'sdk_functions.inc'))

    # Without generated/: jal targets serve as function starts.
    for sp in spaces:
        if not sp.starts:
            found = {jump_target(a, w) for a, w in sp.code_words() if w is not None and w >> 26 == 3}
            sp.starts = sorted(t for t in found if sp.in_code(t))
            sp.start_set = set(sp.starts)

    def space_at(src, target):
        """The spaces a jump or pointer from src can land in (code only): an overlay address from the main
        executable could be any overlay."""
        if target >= OVL_BASE:
            cands = [src] if src is not main else spaces[1:]
        else:
            cands = [main]
        return [s for s in cands if s.in_code(target)]

    # Call graph (jal/j between functions), jump targets and pointers (data words, lui + addiu/ori in code).
    edges = collections.defaultdict(set)
    callers = collections.defaultdict(list)  # (space, target) -> [(space, site)]
    pointers = set()  # (space, address)
    for sp in spaces:
        for a, w in sp.code_words():
            if w is None or w >> 26 not in (2, 3):
                continue
            t = jump_target(a, w)
            for ts in space_at(sp, t):
                callers[(ts.name, t)].append((sp.name, a))
                owner = ts.owner(t)
                if owner is not None and not (ts is sp and owner == sp.owner(a)):
                    edges[(sp.name, sp.owner(a))].add((ts.name, owner))
        for lo, hi in sp.data_ranges:
            for a in range(lo - lo % 4, hi - 3, 4):
                v = sp.word(a)
                for ts in space_at(sp, v):
                    pointers.add((ts.name, v))
        for lo, hi in sp.code:
            regs = {}
            for a in range(lo, hi, 4):
                w = sp.word(a)
                op, rs, rt = w >> 26, (w >> 21) & 31, (w >> 16) & 31
                if op == 0x0F:
                    regs[rt] = (w & 0xFFFF) << 16
                    continue
                if op in (0x09, 0x0D) and rs in regs:
                    v = (regs[rs] + (sx16(w & 0xFFFF) if op == 0x09 else (w & 0xFFFF))) & 0xFFFFFFFF
                    for ts in space_at(sp, v):
                        pointers.add((ts.name, v))
                d = written_gpr(w)
                if d:
                    regs.pop(d, None)
    roots = {('main', entry)} | {(n, a) for n, a in pointers
                                 if a in next(s for s in spaces if s.name == n).start_set}

    # Reachability; the bodies of the functions replaced by HLE handlers never run.
    reached, todo = set(), list(roots)
    while todo:
        node = todo.pop()
        if node in reached:
            continue
        reached.add(node)
        if node[0] == 'main' and node[1] in hle:
            continue
        todo.extend(edges.get(node, ()))

    # Syscall sites. A libkernel stub is li $v1, N; syscall; jr $ra; nop and is entered at the li; stubs nobody
    # calls are merged by the recompiler into the function before them, so callers are counted per entry.
    by_name = {s.name: s for s in spaces}
    sites = []
    for sp in spaces:
        for a, w in sp.code_words():
            if w is None or w >> 26 or (w & 63) != 0x0C:
                continue
            number, li = None, None
            for b in range(a - 4, a - 36, -4):
                x = sp.word(b)
                if x is None or not sp.in_code(b) or x == 0x03E00008:
                    break
                if written_gpr(x) == 3:
                    op, rs = x >> 26, (x >> 21) & 31
                    if op in (0x09, 0x19) and rs == 0:
                        number, li = sx16(x & 0xFFFF) & 0xFFFFFFFF, b
                    elif op == 0x0D and rs == 0:
                        number, li = x & 0xFFFF, b
                    break
            fn = sp.owner(a)
            stub = li == a - 4 and sp.word(a + 4) == 0x03E00008
            entry = li if stub else fn
            direct = callers.get((sp.name, entry), [])
            caller_fns = sorted({(cs, by_name[cs].owner(site)) for cs, site in direct})
            live = [c for c in caller_fns if c in reached and not (c[0] == 'main' and c[1] in hle)]
            pointer = (sp.name, entry) in pointers
            sites.append({
                'space': sp.name, 'site': a, 'function': fn, 'entry': entry, 'number': number, 'stub': stub,
                'callers': ['%s:%08X' % c for c in caller_fns],
                'live_callers': ['%s:%08X' % c for c in live],
                'pointer': pointer,
                'reachable': bool(live) or pointer or (not stub and (sp.name, fn) in reached),
                'in_hle': sp.name == 'main' and fn in hle,
            })
    return {'spaces': spaces, 'hle': hle, 'sites': sites, 'reached': reached, 'callers': callers,
            'pointers': pointers}


# ---- IOP ---------------------------------------------------------------------------------------------------------

def irxarc(path):
    data = open(path, 'rb').read()
    out, pos = [], 0x40
    for _ in range(u32(data, 0)):
        size = u32(data, pos)
        name = data[pos + 0x10:pos + 0x40].split(b'\0')[0].decode()
        out.append((name, data[pos + 0x140:pos + 0x140 + size]))
        pos += 0x140 + size
    return out


def ioprp(path):
    data = open(path, 'rb').read()
    out, pos, off = [], 0, 0
    while data[pos]:
        name, _, size = struct.unpack_from('<10sHI', data, pos)
        name = name.split(b'\0')[0].decode()
        if data[off:off + 4] == b'\x7fELF':
            out.append((name, data[off:off + size]))
        off += (size + 15) & ~15
        pos += 16
    return out


def parse_irx(blob):
    """Module name, text size and the import and export tables of an IRX (an ELF linked at address 0)."""
    phoff, phnum = u32(blob, 0x1C), struct.unpack_from('<H', blob, 0x2C)[0]
    name, text_size, seg = '?', 0, b''
    for i in range(phnum):
        p_type, p_off, p_vaddr, _, p_filesz = struct.unpack_from('<5I', blob, phoff + 32 * i)
        if p_type == 0x70000080:  # .iopmod: moduleinfo, entry, gp, text, data, bss sizes, version, name
            text_size = u32(blob, p_off + 0x0C)
            name = blob[p_off + 0x1A:p_off + 0x40].split(b'\0')[0].decode('ascii', 'replace')
        elif p_type == 1 and p_vaddr == 0:
            seg = blob[p_off:p_off + p_filesz]
    # Words the loader relocates (R_MIPS_32): an export pointing at offset 0 is 0 in the file, like the terminator.
    pointers = set()
    shoff, shentsize, shnum = u32(blob, 0x20), *struct.unpack_from('<HH', blob, 0x2E)
    for i in range(shnum):
        sh_type, _, _, sh_off, sh_size = struct.unpack_from('<5I', blob, shoff + i * shentsize + 4)
        if sh_type == 9:  # SHT_REL
            for r in range(sh_off, sh_off + sh_size, 8):
                r_offset, r_info = struct.unpack_from('<2I', blob, r)
                if r_info & 0xFF == 2:
                    pointers.add(r_offset)
    imports, exports = [], {}
    for off in range(0, len(seg) - 0x14, 4):
        magic = u32(seg, off)
        if magic not in (0x41E00000, 0x41C00000) or u32(seg, off + 4):
            continue
        version = struct.unpack_from('<H', seg, off + 8)[0]
        lib = seg[off + 0x0C:off + 0x14].split(b'\0')[0].decode('ascii', 'replace')
        if magic == 0x41E00000:
            p = off + 0x14
            while p + 8 <= len(seg) and u32(seg, p) == 0x03E00008 and u32(seg, p + 4) >> 16 == 0x2400:
                imports.append({'lib': lib, 'version': version, 'ordinal': u32(seg, p + 4) & 0xFFFF, 'stub': p})
                p += 8
        else:
            n, p = 0, off + 0x14
            while p + 4 <= len(seg) and (u32(seg, p) or p in pointers):
                n, p = n + 1, p + 4
            exports[lib] = n
    calls = collections.Counter()
    word = (lambda a: u32(seg, a) if 0 <= a <= len(seg) - 4 else None)
    for a in range(0, min(text_size or len(seg), len(seg)) - 3, 4):
        w = u32(seg, a)
        if w >> 26 in (2, 3):
            calls[(w & 0x03FFFFFF) << 2] += 1
    for imp in imports:
        imp['calls'] = calls[imp['stub']]
    # Server ids passed to sifcmd's sceSifBindRpc/sceSifRegisterRpc ($a1, set before the jal or in its delay slot).
    rpc = []
    stubs = {imp['stub']: imp['ordinal'] for imp in imports if imp['lib'] == 'sifcmd'
             and imp['ordinal'] in (SIFCMD_BIND, SIFCMD_REGISTER)}
    for a in range(0, min(text_size or len(seg), len(seg)) - 7, 4):
        w = u32(seg, a)
        if w >> 26 == 3 and (w & 0x03FFFFFF) << 2 in stubs:
            regs = simulate(word, max(0, a - 64), a + 8)  # through the delay slot (the jal writes only $ra)
            rpc.append({'call': 'register' if stubs[(w & 0x03FFFFFF) << 2] == SIFCMD_REGISTER else 'bind',
                        'site': a, 'sid': regs.get(5)})
    return {'name': name, 'imports': imports, 'exports': exports, 'rpc': rpc}


def scan_iop(port, disc):
    src = os.path.join(port, 'runtime', 'ps2xIOP', 'src')
    emulator = open(os.path.join(src, 'emulator', 'iop_emulator.cpp'), encoding='utf-8').read()
    named = set(re.findall(r'iequals\(call\.library,\s*"(\w+)"\)', emulator))
    drift = sorted(named - set(NATIVE) - set(INLINE))
    native = {}
    for lib, (rel, function, unknown) in NATIVE.items():
        labels, default = case_labels(os.path.join(src, rel), function)
        native[lib] = (labels, 'stub0' if default == 'stub0' else unknown)
    for lib, (labels, unknown) in INLINE.items():
        native[lib] = (labels, unknown)

    loaded = [('IRXARC.BIN', n, parse_irx(b)) for n, b in irxarc(os.path.join(disc, 'IRXARC.BIN'))]
    loaded += [(f, f, parse_irx(open(os.path.join(disc, f), 'rb').read())) for f in GAME_IRX]
    rom = [(n, parse_irx(b)) for n, b in ioprp(os.path.join(disc, 'IOPRP300.IMG'))]

    providers = collections.defaultdict(list)
    for _, file, mod in loaded:
        for lib, n in mod['exports'].items():
            providers[lib].append((mod['name'], n))
    rom_providers = collections.defaultdict(list)
    for file, mod in rom:
        for lib, n in mod['exports'].items():
            rom_providers[lib].append((file, n))

    rows = []
    for container, file, mod in loaded:
        for imp in mod['imports']:
            lib, ordinal = imp['lib'], imp['ordinal']
            how, detail = None, ''
            if lib in native:
                labels, unknown = native[lib]
                if ordinal in labels:
                    how, detail = 'native', labels[ordinal]
                elif unknown == 'stub0':
                    how, detail = 'stub0', 'no case: returns 0'
                elif unknown == 'missing':
                    how = 'MISSING'
            if how is None:
                own = [(m, n) for m, n in providers.get(lib, ()) if ordinal < n and m != mod['name']]
                if own:
                    how, detail = 'module', own[0][0]
                else:
                    how = 'MISSING'
            rows.append({'module': mod['name'], 'file': file, 'lib': lib, 'version': imp['version'],
                         'ordinal': ordinal, 'calls': imp['calls'], 'how': how, 'detail': detail,
                         'rom': ','.join(f for f, n in rom_providers.get(lib, ()) if ordinal < n)})
    return {'loaded': loaded, 'rom': rom, 'rows': rows, 'native': native, 'drift': drift}


def hle_services(port):
    out = []
    mod_dir = os.path.join(port, 'runtime', 'ps2xIOP', 'src', 'modules')
    for f in sorted(os.listdir(mod_dir)):
        text = open(os.path.join(mod_dir, f), encoding='utf-8').read()
        sids = sorted({int(v, 16) for v in re.findall(r'constexpr uint32_t k\w*Sid\w* = (0x[0-9A-Fa-f]+)u', text)})
        aliases = re.findall(r'"(\w+)"', ' '.join(re.findall(r'[Aa]liases[^;]*;', text)))
        out.append({'file': f, 'sids': sids, 'aliases': sorted(set(aliases))})
    return out


# ---- EE RPC clients ----------------------------------------------------------------------------------------------

def scan_rpc(ee):
    hle = ee['hle']
    by_name = {v: k for k, v in hle.items()}
    bind, call = by_name['sceSifBindRpc'], by_name['sceSifCallRpc']
    out = {'bind': [], 'call': []}
    for sp in ee['spaces']:
        for a, w in sp.code_words():
            if w is None or w >> 26 != 3:
                continue
            t = jump_target(a, w)
            if t not in (bind, call):
                continue
            fn = sp.owner(a)
            lo = max(fn if fn is not None else a - 256, a - 256)
            regs = simulate(sp.word, lo, a + 8, GP)  # through the delay slot (the jal itself writes only $ra)
            entry = {'space': sp.name, 'site': a, 'function': fn, 'client': regs.get(4),
                     'arg': regs.get(5), 'mode': regs.get(6),
                     'replaced': sp.name == 'main' and fn in hle, 'replaced_by': hle.get(fn, ''),
                     'reachable': (sp.name, fn) in ee['reached']}
            out['bind' if t == bind else 'call'].append(entry)
    sid_of = {}
    for b in out['bind']:
        if b['client'] is not None and b['arg'] is not None:
            sid_of.setdefault(b['client'], set()).add(b['arg'])
    for c in out['call']:
        c['sids'] = sorted(sid_of.get(c['client'], ()))
    return out


# ---- report ------------------------------------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--port', default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    ap.add_argument('--json', help='write everything found to this file')
    ap.add_argument('--all', action='store_true', help='list every RPC call site')
    args = ap.parse_args()
    port = args.port
    disc, generated = os.path.join(port, 'disc'), os.path.join(port, 'generated')

    ee = scan_ee(port, disc, generated)
    cases = dispatcher_cases(os.path.join(port, 'runtime', 'ps2xRuntime', 'src', 'lib', 'Kernel', 'Syscalls',
                                          'Dispatcher.cpp'))
    print('== EE syscalls (%d sites; Dispatcher.cpp: %d cases) ==' % (len(ee['sites']), len(cases)))
    print('number    name                          space  entry     stub reach callers(live) ptr  runtime')
    for s in sorted(ee['sites'], key=lambda s: (s['number'] is None, abs(signed(s['number'] or 0)), s['space'],
                                                  s['site'])):
        n = s['number']
        name = SYSCALL_NAMES.get(abs(signed(n)), '?') if n is not None else '(not a constant)'
        handler = cases.get(n, '-- none: TODO, returns 0') if n is not None else '?'
        print('%-9s %-29s %-6s %08X  %-4s %-5s %3d(%d)%-7s %-4s %s' % (
            fmt_num(n) if n is not None else '?', name, s['space'], s['entry'] or s['site'],
            'yes' if s['stub'] else 'no', 'hle' if s['in_hle'] else ('yes' if s['reachable'] else 'no'),
            len(s['callers']), len(s['live_callers']), '', 'yes' if s['pointer'] else '', handler))

    iop = scan_iop(port, disc)
    print('\n== IOP modules loaded by the game ==')
    for container, file, mod in iop['loaded']:
        print('%-12s %-14s imports %3d (%d called)  exports %s' % (
            container, mod['name'], len(mod['imports']), sum(1 for i in mod['imports'] if i['calls']),
            ', '.join('%s(%d)' % kv for kv in mod['exports'].items()) or '-'))
    print('IOPRP300.IMG (not loaded by the runtime): %s' % ', '.join(n for n, _ in iop['rom']))
    if iop['drift']:
        print('warning: iop_emulator.cpp dispatches libraries this script does not know: %s' % iop['drift'])
    print('\n== IOP imports not served (MISSING) or stubbed ==')
    print('module          library   ord  calls  how      provider on a PS2')
    for r in iop['rows']:
        if r['how'] in ('MISSING', 'stub0'):
            print('%-15s %-9s %4d  %5d  %-8s %s' % (r['module'], r['lib'], r['ordinal'], r['calls'], r['how'],
                                                   r['rom'] or '(ROM)'))
    totals = collections.Counter(r['how'] for r in iop['rows'])
    called = collections.Counter(r['how'] for r in iop['rows'] if r['calls'])
    print('imports: %s; called: %s' % (dict(totals), dict(called)))

    print('\n== IOP RPC servers registered/bound by the modules ==')
    for container, file, mod in iop['loaded']:
        for r in mod['rpc']:
            print('%-14s %-8s sid %s  (site %06X)' % (mod['name'], r['call'],
                                                    '0x%08X' % r['sid'] if r['sid'] is not None else '?', r['site']))
    print('\n== runtime HLE IOP services ==')
    for s in hle_services(port):
        print('%-12s sids %s  module aliases %s' % (s['file'], ', '.join('0x%08X' % v for v in s['sids']),
                                                    ', '.join(s['aliases'])))

    rpc = scan_rpc(ee)
    print('\n== EE sceSifBindRpc sites ==')
    for b in rpc['bind']:
        print('%-5s %08X in %08X  client %s  sid %s  %s' % (
            b['space'], b['site'], b['function'] or 0, '%08X' % b['client'] if b['client'] is not None else '?',
            '0x%08X' % b['arg'] if b['arg'] is not None else '?',
            ('HLE ' + b['replaced_by']) if b['replaced'] else ('reachable' if b['reachable'] else 'unreached')))
    print('\n== EE sceSifCallRpc: function numbers per server ==')
    per = collections.defaultdict(lambda: collections.defaultdict(list))
    for c in rpc['call']:
        key = ','.join('0x%08X' % v for v in c['sids']) or ('client %08X' % c['client'] if c['client'] is not None
                                                            else 'client ?')
        per[key][c['arg']].append(c)
    for key in sorted(per):
        parts = []
        for fno in sorted(per[key], key=lambda v: -1 if v is None else v):
            cs = per[key][fno]
            hle_n = sum(1 for c in cs if c['replaced'])
            parts.append('%s:%d%s' % ('?' if fno is None else '%d' % fno, len(cs), '(hle %d)' % hle_n if hle_n else ''))
        print('%-24s %s' % (key, '  '.join(parts)))
        if args.all:
            for fno in per[key]:
                for c in per[key][fno]:
                    print('    fno %s  %s %08X in %08X %s' % (fno, c['space'], c['site'], c['function'] or 0,
                                                            ('HLE ' + c['replaced_by']) if c['replaced'] else
                                                            ('reachable' if c['reachable'] else 'unreached')))

    if args.json:
        dump = {
            'syscalls': [dict(s, site='%08X' % s['site'], function='%08X' % (s['function'] or 0),
                              entry='%08X' % (s['entry'] or s['site']),
                              number=fmt_num(s['number']) if s['number'] is not None else None,
                              runtime=cases.get(s['number'])) for s in ee['sites']],
            'dispatcher': {fmt_num(k): v for k, v in sorted(cases.items())},
            'iop_imports': iop['rows'],
            'iop_rpc': [dict(r, module=m['name'], sid=r['sid']) for _, _, m in iop['loaded'] for r in m['rpc']],
            'ee_rpc': {k: [dict(c, site='%08X' % c['site'], function='%08X' % (c['function'] or 0))
                           for c in v] for k, v in rpc.items()},
        }
        with open(args.json, 'w') as f:
            json.dump(dump, f, indent=1)


if __name__ == '__main__':
    sys.exit(main())
