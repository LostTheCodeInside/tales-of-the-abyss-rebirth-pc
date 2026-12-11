#ifndef PS2RECOMP_RAM_FAST_H
#define PS2RECOMP_RAM_FAST_H

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps2recomp
{
    struct Instruction;

    // ramfast-1210: the static class of a checked guest access through a register base (RecompilerConfig::ramFast).
    // The runtime counts accesses per class; the numbers are the ones RAMFAST_READn / RAMFAST_WRITEn carry.
    enum RamFastClass : uint8_t
    {
        kRamFastUnknown = 0, // emitted outside FunctionEmitter::emit (no function context)
        kRamFastSp = 1,      // base $sp (29)
        kRamFastGp = 2,      // base $gp (28)
        kRamFastFn = 3,      // base never written in the function, and the function makes no call (leaf)
        kRamFastBlk = 4,     // an earlier checked access through the same register, with no write of it, no call
                             // and no label in between (emission order, the census's "ebb" reach)
        kRamFastOther = 5,   // any other register base
    };

    // Per-function classifier. FunctionEmitter::emit drives it in emission order (beginFunction, label, after) and
    // InstructionTranslator asks classify() when it emits a checked access; each output worker owns its own copy
    // (it lives in CodeGenerator, which the workers copy).
    //
    // Register writes are read from the disassembly text the generated comments show, with the rules of the study's
    // census.py (first "$reg" operand is the destination unless the mnemonic writes no GPR), plus three corrections
    // the census lacks: R5900 mult/multu/mult1/multu1/madd/maddu/madd1/maddu1 write rd (their first operand), sc
    // writes rt, and a branch-likely's delay slot sets no guard for the fall-through; also a call's delay slot sets
    // no guard past the call, an unknown non-COP1 word counts as a call, and k0/k1 are never FN. FN uses the same
    // write rules over the whole function and census.py's call set (fnlevel.py's set is a subset of it).
    class RamFastClassifier
    {
    public:
        void beginFunction(const std::vector<Instruction> &instructions);
        void endFunction();
        // A label (merge point): forget every guard.
        void label();
        // After an instruction (or a branch, before its delay slot): a call forgets every guard, a GPR write forgets
        // that register's guard.
        void after(const Instruction &inst);
        // The class of the checked access of <inst>; the first call for an address decides (a delay slot emitted on
        // two paths, or LWL-type read + write, keeps one class).
        uint8_t classify(const Instruction &inst);

        // Branch-likely (beql, bnel, ..., bc1tl, bgezall): its delay slot runs only on the taken path, so the
        // fall-through must not keep the guards the delay slot set. Correction to the census, which keeps them.
        static bool isLikelyBranch(const Instruction &inst);
        // A call (or an unknown word that counts as one): nothing set in its delay slot is a guard after it.
        static bool isCall(const Instruction &inst);
        const std::array<bool, 32> &guards() const { return m_guarded; }
        void setGuards(const std::array<bool, 32> &guards) { m_guarded = guards; }

        // Stage 2 ("fast"): FN also needs the base unwritten by the encoding's destination fields (fieldWriteMask), on
        // top of the disassembly rules. Only narrows FN; set before beginFunction.
        void setFieldWrites(bool on) { m_fieldWrites = on; }

        // Every GPR the encoding may write (bit n = $n, $zero never), read from the instruction word alone and
        // conservative: an unknown or reserved encoding counts as writing rt and rd. Independent of the disassembly.
        static uint32_t fieldWriteMask(const Instruction &inst);
        // The $gp / $sp writes of <inst> that need the stage-2 run-time check (bit 28 / 29): any write by the
        // disassembly rules or fieldWriteMask, except addi/addiu/daddi/daddiu of the register to itself (a constant
        // adjust: the check at the last real write covers it, see RAMFAST_BASE_MARGIN in ps2_runtime_macros.h).
        static uint32_t spGpCheckMask(const Instruction &inst);
        // A write of the constant 0 into <reg> from $zero alone (crt0's "padduw $sp, $zero, $zero"): no run-time check
        // (it would always fail), but zeroWindowIsUnused must prove the zero is never used as a base.
        static bool isStaticZeroWrite(const Instruction &inst, unsigned reg);
        // True when no recompiled access can use <reg> = 0 between the function's start and the next write of <reg>
        // after instructions[index] (the "zero window" [functionStart, address of that write]): every instruction in
        // the list before that write (also the ones before the zeroing: the runtime may enter at the start with
        // <reg> = 0, e.g. the boot context's $gp) makes no access through <reg>, no call, no jr / jalr, and every branch
        // or jump among them targets an address inside the window (a loop back stays inside; a branch past the write
        // or out of the function fails). The write must exist, must not be a constant adjust and must not sit in a
        // branch-likely delay slot (the fall-through would skip it). A syscall is allowed: the runtime's own accesses
        // are checked and PS2Runtime::handleSyscall re-checks $sp / $gp after it. On success <windowEnd> = the
        // write's address; <why> names a failure.
        static bool zeroWindowIsUnused(const std::vector<Instruction> &instructions, size_t index, unsigned reg,
                                       uint32_t functionStart, uint32_t functionEnd, std::string *why,
                                       uint32_t *windowEnd);

    private:
        bool m_fieldWrites = false;
        bool m_active = false;
        bool m_leaf = true;
        std::array<bool, 32> m_written{};
        std::array<bool, 32> m_guarded{};
        std::unordered_map<uint32_t, uint8_t> m_classByAddress;
    };
}

#endif // PS2RECOMP_RAM_FAST_H
