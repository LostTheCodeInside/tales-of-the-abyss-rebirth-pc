#include "ps2recomp/ram_fast.h"
#include "ps2recomp/r5900_decoder.h"
#include "ps2recomp/types.h"

#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_set>

namespace ps2recomp
{
    namespace
    {
        // census.py CALLS (fnlevel.py's set is a subset): every register counts as clobbered.
        const std::unordered_set<std::string_view> kCalls = {
            "jal", "jalr", "syscall", "bal", "bgezal", "bltzal", "bgezall", "bltzall"};

        // census.py NOGPRDST (stores, branches, moves to other units, ...) without the R5900 three-operand
        // multiplies: mult/multu/mult1/multu1/madd/maddu/madd1/maddu1 write rd (their first operand) as well as LO.
        const std::unordered_set<std::string_view> kNoGprDst = {
            "sb", "sh", "sw", "sd", "sq", "swc1", "sdc1", "sqc2", "swl", "swr", "sdl", "sdr",
            "beq", "bne", "beqz", "bnez", "blez", "bgtz", "bltz", "bgez", "beql", "bnel", "beqzl", "bnezl", "blezl",
            "bgtzl", "bltzl", "bgezl", "j", "jr", "b", "bc1t", "bc1f", "bc1tl", "bc1fl", "mtc1", "dmtc1", "ctc1",
            "mthi", "mtlo", "mthi1", "mtlo1", "sync", "nop", "break", "cache", "pref", "mtc0", "teq", "tne", "tge",
            "tlt", "mtsab", "mtsah", "qmtc2", "ctc2", "vcallms", "vcallmsr", "ei", "di", "eret",
            "c.eq.s", "c.lt.s", "c.le.s", "c.f.s", "div", "divu", "div1", "divu1",
            "jal", "jalr", "syscall", "bal", "bgezal", "bltzal", "bgezall", "bltzall"};

        // census.py FPDST: loads into FPU / VU registers (their first operand is not a GPR).
        const std::unordered_set<std::string_view> kFpDst = {"lwc1", "ldc1", "lqc2"};

        const std::unordered_set<std::string_view> kLikelyBranches = {
            "beql", "bnel", "beqzl", "bnezl", "blezl", "bgtzl", "bltzl", "bgezl", "bltzall", "bgezall",
            "bc0tl", "bc0fl", "bc1tl", "bc1fl", "bc2tl", "bc2fl"};

        std::string mnemonicOf(const Instruction &inst)
        {
            const std::string text = R5900Decoder::disassembleInstruction(inst);
            size_t p = 0;
            while (p < text.size() && text[p] == ' ')
                ++p;
            size_t q = p;
            while (q < text.size() && text[q] != ' ' && text[q] != '\t')
                ++q;
            return text.substr(p, q - p);
        }

        int gprNumber(std::string_view name)
        {
            static const char *const kNames[32] = {
                "zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
                "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};
            for (int i = 0; i < 32; ++i)
            {
                if (name == kNames[i])
                    return i;
            }
            if (name == "s8")
                return 30;
            return -1;
        }

        bool isWordChar(char c)
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        }

        struct Effect
        {
            bool call = false;
            int written = -1; // GPR number, or -1
        };

        // The register effect census.py reads from a comment line: mnemonic = first token, destination = the first
        // operand when it starts with "$" (only a GPR name counts here).
        Effect effectOf(const Instruction &inst)
        {
            Effect e;
            const std::string text = R5900Decoder::disassembleInstruction(inst);
            size_t p = 0;
            while (p < text.size() && text[p] == ' ')
                ++p;
            size_t q = p;
            while (q < text.size() && text[q] != ' ' && text[q] != '\t')
                ++q;
            const std::string_view mnemonic(text.data() + p, q - p);
            if (mnemonic.empty() || mnemonic[0] == '.')
            {
                // A word the disassembler does not know (".word"): a COP1 word only touches FPU registers (today all
                // of them are R5900 cvt.w.s); anything else may write any GPR, so it counts as a call (conservative).
                e.call = ((inst.raw >> 26) & 0x3Fu) != 0x11u;
                return e;
            }
            e.call = kCalls.contains(mnemonic);
            const bool writesFirst = mnemonic == "sc" || (!kNoGprDst.contains(mnemonic) && !kFpDst.contains(mnemonic));
            if (!writesFirst)
                return e;
            while (q < text.size() && (text[q] == ' ' || text[q] == '\t'))
                ++q;
            if (q >= text.size() || text[q] != '$')
                return e;
            size_t r = q + 1;
            while (r < text.size() && isWordChar(text[r]))
                ++r;
            e.written = gprNumber(std::string_view(text.data() + q + 1, r - q - 1));
            return e;
        }
    }

    uint32_t RamFastClassifier::fieldWriteMask(const Instruction &inst)
    {
        const uint32_t raw = inst.raw;
        const uint32_t op = raw >> 26;
        const uint32_t rs = (raw >> 21) & 31u;
        const uint32_t rt = (raw >> 16) & 31u;
        const uint32_t rd = (raw >> 11) & 31u;
        const uint32_t funct = raw & 0x3Fu;
        const uint32_t bitRt = 1u << rt;
        const uint32_t bitRd = 1u << rd;
        uint32_t mask = 0;
        switch (op)
        {
        case 0x00: // SPECIAL: rd, except the forms with no GPR result (R5900 mult/multu write rd too)
            switch (funct)
            {
            case 0x08: // jr
            case 0x0C: // syscall
            case 0x0D: // break
            case 0x0F: // sync
            case 0x11: // mthi
            case 0x13: // mtlo
            case 0x1A: // div
            case 0x1B: // divu
            case 0x29: // mtsa
            case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x36: // traps
                break;
            default:
                mask = bitRd;
                break;
            }
            break;
        case 0x01: // REGIMM: the linking branches write $ra; mtsab / mtsah and the rest nothing
            if (rt >= 0x10u && rt <= 0x13u)
                mask = 1u << 31;
            break;
        case 0x02: // j
        case 0x04: case 0x05: case 0x06: case 0x07: // beq bne blez bgtz
        case 0x14: case 0x15: case 0x16: case 0x17: // the likely forms
        case 0x1F: // sq
        case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x2C: case 0x2D: case 0x2E: case 0x2F: // stores, cache
        case 0x31: case 0x33: case 0x35: case 0x36: // lwc1 pref ldc1 lqc2
        case 0x39: case 0x3D: case 0x3E: case 0x3F: // swc1 sdc1 sqc2 sd
            break;
        case 0x03: // jal
            mask = 1u << 31;
            break;
        case 0x10: case 0x11: case 0x12: // COP0 / COP1 / COP2: the moves to a GPR (mf / dmf / cf / qmf) write rt
            if (rs <= 3u)
                mask = bitRt;
            break;
        case 0x1C: // MMI: rd (conservative: also the forms without a GPR result)
            mask = bitRd;
            break;
        case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: case 0x0F: // immediate ALU, lui
        case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1E: // daddi daddiu ldl ldr lq
        case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27: // loads
        case 0x30: case 0x34: case 0x37: case 0x38: case 0x3C: // ll lld ld sc scd
            mask = bitRt;
            break;
        default: // reserved / unknown: anything it might name
            mask = bitRt | bitRd;
            break;
        }
        return mask & ~1u;
    }

    uint32_t RamFastClassifier::spGpCheckMask(const Instruction &inst)
    {
        constexpr uint32_t kSpGp = (1u << 28) | (1u << 29);
        const Effect e = effectOf(inst);
        uint32_t mask = fieldWriteMask(inst);
        if (e.written >= 0)
            mask |= 1u << static_cast<unsigned>(e.written);
        mask &= kSpGp;
        const uint32_t op = inst.raw >> 26;
        const uint32_t rs = (inst.raw >> 21) & 31u;
        const uint32_t rt = (inst.raw >> 16) & 31u;
        const bool selfAdjust = (op == 0x08u || op == 0x09u || op == 0x18u || op == 0x19u) && rs == rt;
        if (selfAdjust)
            mask &= ~(1u << rt);
        return mask;
    }

    bool RamFastClassifier::isStaticZeroWrite(const Instruction &inst, unsigned reg)
    {
        const uint32_t raw = inst.raw;
        const uint32_t op = raw >> 26;
        const uint32_t rs = (raw >> 21) & 31u;
        const uint32_t rt = (raw >> 16) & 31u;
        const uint32_t rd = (raw >> 11) & 31u;
        const uint32_t sa = (raw >> 6) & 31u;
        const uint32_t funct = raw & 0x3Fu;
        const uint32_t imm = raw & 0xFFFFu;
        if (op == 0x00u && rs == 0u && rt == 0u && rd == reg)
        {
            // add addu sub subu or xor dadd daddu dsubu of $zero, $zero
            return funct == 0x20u || funct == 0x21u || funct == 0x22u || funct == 0x23u || funct == 0x25u ||
                   funct == 0x26u || funct == 0x2Cu || funct == 0x2Du || funct == 0x2Fu;
        }
        if (op == 0x1Cu && rs == 0u && rt == 0u && rd == reg)
        {
            return (funct == 0x28u && sa == 0x10u) || // padduw (MMI1)
                   (funct == 0x29u && sa == 0x12u);   // por (MMI3)
        }
        if ((op == 0x09u || op == 0x19u || op == 0x0Du) && rs == 0u && rt == reg && imm == 0u)
            return true; // addiu / daddiu / ori $reg, $zero, 0
        if (op == 0x0Fu && rt == reg && imm == 0u)
            return true; // lui $reg, 0
        return false;
    }

    bool RamFastClassifier::zeroWindowIsUnused(const std::vector<Instruction> &instructions, size_t index, unsigned reg,
                                               uint32_t functionStart, uint32_t functionEnd, std::string *why,
                                               uint32_t *windowEnd)
    {
        (void)functionEnd;
        auto fail = [why](const Instruction &inst, const char *what)
        {
            if (why)
            {
                char text[112];
                std::snprintf(text, sizeof(text), "%s at 0x%X", what, inst.address);
                *why = text;
            }
            return false;
        };
        auto accessesThrough = [reg](const Instruction &inst)
        {
            const uint32_t op = inst.raw >> 26;
            const uint32_t rs = (inst.raw >> 21) & 31u;
            const bool memory = (op >= 0x1Au && op <= 0x1Bu) || (op >= 0x1Eu && op <= 0x2Eu) ||
                                (op >= 0x30u && op != 0x33u); // loads / stores (not cache 0x2F, pref 0x33)
            return memory && rs == reg;
        };
        // The static target of a branch / j, or false for no transfer (jr / jalr / calls are handled before).
        auto branchTarget = [](const Instruction &inst, uint32_t &target)
        {
            const uint32_t op = inst.raw >> 26;
            const uint32_t rs = (inst.raw >> 21) & 31u;
            const uint32_t rt = (inst.raw >> 16) & 31u;
            const uint32_t rel = inst.address + 4u + (static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(inst.raw & 0xFFFFu))) << 2);
            if (op == 0x02u)
            {
                target = ((inst.address + 4u) & 0xF0000000u) | ((inst.raw & 0x03FFFFFFu) << 2);
                return true;
            }
            const bool relative = (op >= 0x04u && op <= 0x07u) || (op >= 0x14u && op <= 0x17u) ||
                                  (op == 0x01u && rt <= 0x03u) || // bltz bgez bltzl bgezl
                                  ((op >= 0x10u && op <= 0x12u) && rs == 0x08u); // bc0 / bc1 / bc2
            if (relative)
            {
                target = rel;
                return true;
            }
            return false;
        };

        // The next write of <reg> after the zeroing.
        size_t write = instructions.size();
        for (size_t j = index + 1; j < instructions.size(); ++j)
        {
            const Instruction &inst = instructions[j];
            const bool writes = ((fieldWriteMask(inst) >> reg) & 1u) || effectOf(inst).written == static_cast<int>(reg);
            if (!writes)
                continue;
            if (((spGpCheckMask(inst) >> reg) & 1u) == 0u)
                return fail(inst, "constant adjust of the zero register");
            write = j;
            break;
        }
        if (write == instructions.size())
            return fail(instructions.empty() ? Instruction{} : instructions.back(),
                        "no later write of the register in the function");
        const uint32_t end = instructions[write].address;
        if (write > 0 && isLikelyBranch(instructions[write - 1]) &&
            instructions[write - 1].address + 4u == end)
            return fail(instructions[write], "the next write sits in a branch-likely delay slot");

        for (size_t j = 0; j < write; ++j)
        {
            if (j == index)
                continue;
            const Instruction &inst = instructions[j];
            if (accessesThrough(inst))
                return fail(inst, "access through the register inside the zero window");
            const uint32_t op = inst.raw >> 26;
            const uint32_t funct = inst.raw & 0x3Fu;
            if (op == 0x00u && funct == 0x0Cu)
                continue; // syscall: runtime code (checked accesses); handleSyscall re-checks $sp / $gp
            if (effectOf(inst).call)
                return fail(inst, "call inside the zero window");
            if (op == 0x00u && (funct == 0x08u || funct == 0x09u))
                return fail(inst, "jr / jalr inside the zero window");
            uint32_t target = 0;
            if (branchTarget(inst, target) && (target < functionStart || target > end))
            {
                // The branch whose delay slot is the write: the write runs before the transfer (not likely: checked).
                if (j + 1 == write && inst.address + 4u == end)
                    continue;
                return fail(inst, "branch / jump out of the zero window");
            }
        }
        if (windowEnd)
            *windowEnd = end;
        return true;
    }

    bool RamFastClassifier::isCall(const Instruction &inst)
    {
        return effectOf(inst).call;
    }

    bool RamFastClassifier::isLikelyBranch(const Instruction &inst)
    {
        return kLikelyBranches.contains(mnemonicOf(inst));
    }

    void RamFastClassifier::beginFunction(const std::vector<Instruction> &instructions)
    {
        m_active = true;
        m_leaf = true;
        m_written.fill(false);
        m_guarded.fill(false);
        m_classByAddress.clear();
        for (const Instruction &inst : instructions)
        {
            const Effect e = effectOf(inst);
            if (e.call)
                m_leaf = false;
            if (e.written >= 0)
                m_written[static_cast<size_t>(e.written)] = true;
            if (m_fieldWrites)
            {
                const uint32_t mask = fieldWriteMask(inst);
                for (unsigned r = 1; r < 32; ++r)
                {
                    if ((mask >> r) & 1u)
                        m_written[r] = true;
                }
            }
        }
    }

    void RamFastClassifier::endFunction()
    {
        m_active = false;
        m_classByAddress.clear();
    }

    void RamFastClassifier::label()
    {
        m_guarded.fill(false);
    }

    void RamFastClassifier::after(const Instruction &inst)
    {
        if (!m_active)
            return;
        const Effect e = effectOf(inst);
        if (e.call)
            m_guarded.fill(false);
        if (e.written >= 0)
            m_guarded[static_cast<size_t>(e.written)] = false;
    }

    uint8_t RamFastClassifier::classify(const Instruction &inst)
    {
        if (!m_active)
            return kRamFastUnknown;
        const auto known = m_classByAddress.find(inst.address);
        if (known != m_classByAddress.end())
            return known->second;

        const uint32_t base = inst.rs & 31u;
        uint8_t cls = kRamFastOther;
        if (base == 29u)
            cls = kRamFastSp;
        else if (base == 28u)
            cls = kRamFastGp;
        else
        {
            // k0/k1 belong to the exception handler, which writes them behind any function's back.
            const bool fn = m_leaf && !m_written[base] && base != 26u && base != 27u;
            // The block reach (census.py): only bases other than sp/gp/k0/k1 carry a guard.
            bool blk = false;
            if (base != 26u && base != 27u)
            {
                blk = m_guarded[base];
                m_guarded[base] = true;
            }
            cls = fn ? kRamFastFn : (blk ? kRamFastBlk : kRamFastOther);
        }
        m_classByAddress.emplace(inst.address, cls);
        return cls;
    }
}
