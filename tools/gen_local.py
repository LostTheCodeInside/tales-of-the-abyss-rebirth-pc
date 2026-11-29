#!/usr/bin/env python3
# Turns recompiled functions (generated/sub_*.cpp) into ee_native routine structs
# (generated/ee_native/ee_native_gen.inc) that run the same statements on a local copy of the context, so the
# compiler keeps the guest registers in host registers
# and drops the dead pc / delay-slot stores. Everything that leaves the function goes through the context exactly as
# the recompiled code does it:
#   - a guest call (jal):      real run -> dispatchGuestBranch with the context written back; copy (verify / fuzz) ->
#                              dispatchGuestBranch's charge, then the callee's own generated struct;
#   - a jump to a function (j, a tail call): real run -> dispatchGuestBranch with the context written back, which
#                              unwinds to the game's dispatcher like the recompiled code (Exit::Unwound); copy -> Stopped;
#   - a backward branch:       eeCheckpointDue's fast path inline, its full call with the context written back;
#   - a special address:       real run -> runtime->LoadN / StoreN with the context written back; copy -> Stopped;
#   - SignalException:         real run -> the call with the context written back; copy -> Stopped;
#   - break (handleBreak):     real run -> the call with the context written back; copy -> Stopped;
#   - jr $ra / the end:        the context written back, Exit::Returned.
# Any other way out (an indirect jump, a syscall, a helper taking ctx) makes the generator fail.
# The build runs it right after the recompiler (tools/generate.sh, build.bat), on the recompiler's output, so the
# routines come from the player's own disc like the rest of generated/; nothing of the game is in the repository.
# Usage: python3 -I tools/gen_local.py <generated dir> <out .inc> [<name>=<hex entry>[+resume] ...]  (callees before
#   callers; without a list: ROUTINES). Also writes <out>_decl.inc (the recompiled functions' declarations).
#   +resume: the routine also takes the recompiled function's resume entries (where the dispatcher goes on after a
#   call that unwound): the function's own switch on the entry pc is kept, so it starts at the same label.
import os
import re
import sys

# The routines src/ee_native.cpp binds (struct name = entry), callees before callers.
ROUTINES = ['Gen18BAF0=18baf0', 'Gen233048=233048', 'Gen18A918=18a918', 'Gen19AAC0=19aac0', 'Gen19A8A8=19a8a8',
            'Gen1961B0=1961b0', 'Gen18B440=18b440', 'Skin11FE80=11fe80', 'Gen189B78=189b78', 'Gen189C40=189c40',
            'Gen18F768=18f768', 'Gen18F830=18f830', 'Gen2929C0=2929c0', 'Gen2930C0=2930c0', 'Gen292150=292150',
            'Gen291F80=291f80', 'Gen291F10=291f10', 'Coll22D2E0=22d2e0+resume', 'Adpcm1DACD0=1dacd0+resume']

SCALAR_FIELDS = {'pc', 'branch_pc', 'in_delay_slot', 'hi', 'lo', 'hi1', 'lo1', 'fcr31', 'f_acc', 'vu0_acc'}
ARRAY_FIELDS = {'r', 'f', 'vu0_vf'}


def fail(msg):
    raise SystemExit('gen_local: ' + msg)


def find_file(gen_dir, entry):
    for name in os.listdir(gen_dir):
        if name.startswith('sub_') and name.endswith('_0x%x.cpp' % entry):
            return os.path.join(gen_dir, name), name[:-4]
    fail('no generated file for 0x%x' % entry)


def body_of(text, func):
    m = re.search(r'^void %s\(uint8_t\* rdram, R5900Context\* ctx, PS2Runtime \*runtime\) \{\n' % re.escape(func),
                  text, re.M)
    if not m:
        fail('%s: no definition' % func)
    rest = text[m.end():].rstrip()
    if not rest.endswith('}'):
        fail('%s: no closing brace' % func)
    return rest[:-1]


def resume_entries(body, entry):
    m = re.search(r'    switch \(ctx->pc\) \{\n((?:        case 0x[0-9a-f]+u: goto label_[0-9a-f]+;\n)*)', body)
    return [int(x, 16) for x in re.findall(r'case 0x([0-9a-f]+)u', m.group(1))] if m else []


def transform(body, func, entry, callees, resume):
    body = re.sub(r'#ifdef PS2_FUNCTION_LOG_TRACKER\n[^\n]*\n#endif\n', '', body)
    # entry: the resume switch (without +resume handler() sends every entry but kEntry to the recompiled function;
    # with it the switch stays and its default, kEntry, falls through) or the check
    if resume:
        body, n = re.subn(r'(    switch \(ctx->pc\) \{\n(?:        case 0x[0-9a-f]+u: goto label_[0-9a-f]+;\n)+'
                          r'        default:\n)            if \(ctx->pc != 0x%xu\) runtime->reportUnknownEntry\(ctx->pc, '
                          r'0x%xu\);\n(            break;\n    \}\n)' % (entry, entry), r'\1\2', body)
        if n != 1:
            fail('%s: +resume without a resume switch' % func)
    body, n = re.subn(r'    switch \(ctx->pc\) \{\n(?:        case 0x[0-9a-f]+u: goto label_[0-9a-f]+;\n)*'
                      r'        default:\n            if \(ctx->pc != 0x%xu\) runtime->reportUnknownEntry\(ctx->pc, '
                      r'0x%xu\);\n            break;\n    \}\n' % (entry, entry), '', body)
    if n == 0 and not resume:
        body, n = re.subn(r'    if \(ctx->pc != 0x%xu\) runtime->reportUnknownEntry\(ctx->pc, 0x%xu\);\n'
                          % (entry, entry), '', body)
    if n != 1 and not resume:
        fail('%s: entry check not found' % func)
    body, n = re.subn(r'#if defined\(PS2X_STRICT_RETURN_DIAGNOSTICS\) && PS2X_STRICT_RETURN_DIAGNOSTICS\n'
                      r'[^\n]*dispatchGuestBranch\(rdram, ctx, jumpTarget, 0x[0-9A-Fa-f]+u, 0u, '
                      r'PS2Runtime::GuestBranchKind::Return, "JR \$ra"\);\n\s*return;\n\s*#else\n'
                      r'(\s*)ctx->pc = jumpTarget;\n\s*return;\n\s*#endif',
                      lambda m: m.group(1).lstrip('\n') + 'EN_RET();', body)
    rets = n

    def call(m):
        target = int(m.group(1), 16)
        if target not in callees:
            fail('%s: call to 0x%x, which is not in the list' % (func, target))
        return 'EN_CALL(0x%sU, 0x%sU, 0x%sU, %s);' % (m.group(1), m.group(2), m.group(3), callees[target])
    body, calls = re.subn(r'if \(!runtime->dispatchGuestBranch\(rdram, ctx, 0x([0-9A-Fa-f]+)u, 0x([0-9A-Fa-f]+)u, '
                          r'0x([0-9A-Fa-f]+)u, PS2Runtime::GuestBranchKind::DirectCall, "JAL"\)\) \{\n\s*return;\n'
                          r'\s*\}', call, body)
    body, jumps = re.subn(r'if \(!runtime->dispatchGuestBranch\(rdram, ctx, 0x([0-9A-Fa-f]+)u, 0x([0-9A-Fa-f]+)u, '
                          r'0x0u, PS2Runtime::GuestBranchKind::DirectJump, "J"\)\) \{\n\s*return;\n\s*\}',
                          r'EN_JUMP(0x\1U, 0x\2U);', body)
    calls += jumps
    body, loops = re.subn(r'if \(runtime->eeCheckpointDue\((\d+)u\)\) \{\n\s*return;\n\s*\}',
                          r'EN_LOOP(\1u);', body)
    # mula.s / madd.s / msub.s: FPU_SET_ACC(ctx, res) is ctx->f_acc = res (ps2_runtime_macros.h), on the local copy
    body = re.sub(r'\bFPU_SET_ACC\(ctx, ', 'EN_SET_ACC(', body)
    body, sigs = re.subn(r'runtime->SignalException\(ctx, (EXCEPTION_[A-Z_]+)\)', r'EN_SIGNAL(\1)', body)
    # break (the div-by-zero guard `beql rt, $zero` + `break 7`): handleBreak only raises the cop0 exception on the
    # context (epc, cause, EXL, pc), and the function goes on after it; like SignalException
    body, brks = re.subn(r'runtime->handleBreak\(rdram, ctx\)', 'EN_BREAK()', body)
    for width in ('8', '16', '32', '64', '128'):
        body = re.sub(r'\bREAD%s\(' % width, 'EN_RD%s(' % width, body)
        body = re.sub(r'\bWRITE%s\(' % width, 'EN_WR%s(' % width, body)
        body = re.sub(r'\bFAST_READ%s\(' % width, 'EN_FRD%s(' % width, body)  # no special-address check
    # the GPRs: macros on the local gl[]/gh[] halves (ee_native.cpp's EN_G*), so the low 64 bits live in integer
    # registers; the SET_ forms first, since \bGPR_ does not match inside SET_GPR_
    for mac, rep in (('SET_GPR_U32', 'EN_SGS32'), ('SET_GPR_S32', 'EN_SGS32'), ('SET_GPR_ZE32', 'EN_SGZE32'),
                     ('SET_GPR_U64', 'EN_SG64'), ('SET_GPR_S64', 'EN_SG64'), ('SET_GPR_VEC', 'EN_SGVEC'),
                     ('GPR_U32', 'EN_GU32'), ('GPR_S32', 'EN_GS32'), ('GPR_U64', 'EN_GU64'), ('GPR_S64', 'EN_GS64'),
                     ('GPR_VEC', 'EN_GVEC')):
        body = re.sub(r'\b%s\(ctx, (\d+)\b' % mac, rep + r'(\1', body)
    body = body.rstrip() + '\n    EN_RET();\n'
    for bad in ('return;', 'rdram', 'runtime', 'FAST_', 'jumpTable', 'syscall', '#if', '#else', '#endif'):
        if bad in body:
            line = next(l for l in body.split('\n') if bad in l)
            fail('%s: "%s" left: %s' % (func, bad, line.strip()[:120]))
    for m in re.finditer(r'\bctx\b', body):
        if body[m.end():m.end() + 2] != '->':
            fail('%s: ctx passed to something: %s' % (func, body[m.start() - 40:m.end() + 20]))
    return body, rets, calls, loops, sigs


def fields(body, func):
    regs = sorted({int(x) for x in re.findall(r'\bEN_S?G[A-Z0-9]+\((\d+)\b', body)} - {0})
    hiw = {int(x) for x in re.findall(r'\bEN_SGVEC\((\d+)\b', body)}
    hir = {int(x) for x in re.findall(r'\bEN_GVEC\((\d+)\b', body)}
    vf = sorted({int(x) for x in re.findall(r'ctx->vu0_vf\[(\d+)\]', body)})
    f = sorted({int(x) for x in re.findall(r'ctx->f\[(\d+)\]', body)})
    names = set(re.findall(r'ctx->([a-z_0-9]+)', body))
    if 'EN_SET_ACC(' in body:
        names.add('f_acc')
    unknown = names - SCALAR_FIELDS - ARRAY_FIELDS
    if unknown:
        fail('%s: context fields not handled: %s' % (func, sorted(unknown)))
    if 'r' in names:
        fail('%s: ctx->r used directly' % func)
    if re.search(r'ctx->(?:vu0_vf|f)\[[^0-9]', body):
        fail('%s: a register indexed by a variable' % func)
    scal = sorted((names & SCALAR_FIELDS) | {'pc', 'branch_pc', 'in_delay_slot'})
    return regs, hiw, (hir | hiw) - {0}, vf, f, scal


def copy_lines(regs, hiw, hil, vf, f, scal, dst, src):
    # GPR n: gl[n] the low 64 bits; gh[n] the high 64 bits, held only when the function reads (GPR_VEC) or writes
    # (SET_GPR_VEC) them; written back whole only when written, else just the low 64 bits.
    out = []
    for r in regs:
        if dst == 'ctx':
            out.append('gl[%d] = uint64_t(_mm_cvtsi128_si64(rctx->r[%d]));' % (r, r))
            if r in hil:
                out.append('gh[%d] = uint64_t(_mm_extract_epi64(rctx->r[%d], 1));' % (r, r))
        elif r in hiw:
            out.append('rctx->r[%d] = _mm_set_epi64x(int64_t(gh[%d]), int64_t(gl[%d]));' % (r, r, r))
        else:
            out.append('std::memcpy(&rctx->r[%d], &gl[%d], 8);' % (r, r))
    for i in vf:
        out.append('%s->vu0_vf[%d] = %s->vu0_vf[%d];' % (dst, i, src, i))
    for i in f:
        out.append('%s->f[%d] = %s->f[%d];' % (dst, i, src, i))
    for s in scal:
        out.append('%s->%s = %s->%s;' % (dst, s, src, s))
    return ' '.join(out)


def main():
    if len(sys.argv) < 3:
        fail('usage: gen_local.py <generated dir> <out .inc> [<name>=<hex entry>[+resume] ...]')
    gen_dir, out = sys.argv[1], sys.argv[2]
    if not os.path.isdir(gen_dir):
        fail('%s is not a folder: run the recompiler first' % gen_dir)
    if not out.endswith('.inc'):
        fail('the output name must end in .inc: %s' % out)
    items = []
    for arg in sys.argv[3:] or ROUTINES:
        name, _, hexe = arg.partition('=')
        hexe, plus, opt = hexe.partition('+')
        if plus and opt != 'resume':
            fail('unknown option +%s' % opt)
        items.append((name, int(hexe, 16), bool(plus)))
    callees = {}
    decls, structs, report = [], [], []
    for name, entry, resume in items:
        path, func = find_file(gen_dir, entry)
        with open(path) as fh:
            text = fh.read()
        if re.search(r'[^\x00-\x7f]', text):
            fail('%s: not ASCII' % path)
        raw = body_of(text, func)
        entries = [entry] + resume_entries(raw, entry)
        body, rets, calls, loops, sigs = transform(raw, func, entry, callees, resume)
        regs, hiw, hil, vf, f, scal = fields(body, func)
        load = copy_lines(regs, hiw, hil, vf, f, scal, 'ctx', 'rctx')
        store = copy_lines(regs, hiw, hil, vf, f, scal, 'rctx', 'ctx')
        decls.append('void %s(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);' % func)
        structs.append('''    // %(func)s, from generated/%(file)s by gen_local.py: %(rets)d returns, %(calls)d calls, %(loops)d loops.
    struct %(name)s
    {
        static constexpr uint32_t kEntry = 0x%(entry)XU;
        static constexpr const char *kName = "generated %(func)s";
        static constexpr uint32_t kEntries[] = {%(entries)s}; // kEntry, then the recompiled function's resume entries
        static constexpr PS2Runtime::RecompiledFunction kRecompiled = &%(func)s;
        static bool admit(const R5900Context *) { return true; }
        %(resumes)s

        template <class Ram, bool kCopy>
        static Exit run(Ram &ram, R5900Context *rctx, PS2Runtime *runtime, uint64_t &deferred)
        {
            LocalContext local;
            R5900Context *const ctx = &local.c;
            uint64_t gl[32], gh[32];
            (void)gh;
            bool stop = false;
            const auto load = [&]() EN_INLINE { %(load)s };
            const auto store = [&]() EN_INLINE { %(store)s };
            load();
            EN_MEMORY_ACCESS
%(body)s        }
    };
''' % dict(func=func, file=os.path.basename(path), rets=rets, calls=calls, loops=loops, name=name, entry=entry,
           load=load, store=store,
           resumes=('static bool resumes(uint32_t pc) // a resume entry: kEntries[1...]\n        {\n'
                    '            for (const uint32_t e : kEntries)\n                if (pc == e)\n'
                    '                    return true;\n            return false;\n        }' if resume else
                    'static bool resumes(uint32_t) { return false; }'), entries=', '.join('0x%XU' % e for e in entries), body='\n'.join(('        ' + l) if l.strip() else '' for l in body.split('\n'))))
        callees[entry] = name
        report.append('%s 0x%x: %d returns, %d calls, %d loops, %d exception sites, %d GPRs, %d vf, %d f' % (
            name, entry, rets, calls, loops, sigs, len(regs), len(vf), len(f)))
    hdr = ('// Generated by tools/gen_local.py from the recompiled functions: do not edit.\n'
           '// Included by ee_native.cpp inside its namespace, after the EN_* macros.\n')
    if os.path.dirname(out):
        os.makedirs(os.path.dirname(out), exist_ok=True)
    # newline='\n': the same bytes on every host (no CRLF on Windows); temp file + rename, so a stopped run leaves
    # the old file, never half a file
    for path, text in ((out, hdr + '\n'.join(structs)), (out[:-4] + '_decl.inc', hdr + '\n'.join(decls) + '\n')):
        with open(path + '.tmp', 'w', newline='\n') as fh:
            fh.write(text)
        os.replace(path + '.tmp', path)
    print('\n'.join(report))


if __name__ == '__main__':
    main()
