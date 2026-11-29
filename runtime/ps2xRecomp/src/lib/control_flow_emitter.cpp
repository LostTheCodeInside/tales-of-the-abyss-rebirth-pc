#include "ps2recomp/Emitters/control_flow_emitter.h"

#include "ps2recomp/control_flow_utils.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/r5900_decoder.h"
#include "ps2_runtime_calls.h"

#include <algorithm>
#include <functional>
#include <queue>
#include <fmt/format.h>
#include <sstream>
#include <utility>

namespace ps2recomp
{
    namespace
    {
        // Charge of a loop whose path cannot be measured (finding 019).
        constexpr uint32_t kUnknownLoopCycles = 32u;
        // loopPathEighths: no path leads back to the branch, so it closes no loop (a jump back to a shared tail).
        constexpr uint64_t kNoLoop = UINT64_MAX;

        // Cost of one instruction in eighths of an EE cycle, by class (finding 019, weighted loop charge). The
        // R5900 issues two instructions a cycle when they pair, so plain ALU work costs about one cycle, not two.
        uint32_t instructionEighths(uint32_t raw)
        {
            const uint32_t op = raw >> 26;
            const uint32_t rs = (raw >> 21) & 0x1Fu;
            const uint32_t rt = (raw >> 16) & 0x1Fu;
            const uint32_t sa = (raw >> 6) & 0x1Fu;
            const uint32_t fn = raw & 0x3Fu;
            constexpr uint32_t alu = 9u, branch = 11u, memory = 14u, mult = 16u, div = 112u;
            constexpr uint32_t mmi = 14u, mmiMult = 24u, mmiDiv = 176u;
            switch (op)
            {
            case OPCODE_SPECIAL:
                if (fn == SPECIAL_MULT || fn == SPECIAL_MULTU)
                    return mult;
                if (fn == SPECIAL_DIV || fn == SPECIAL_DIVU)
                    return div;
                if (fn == SPECIAL_JR || fn == SPECIAL_JALR)
                    return branch;
                return alu;
            case OPCODE_REGIMM:
                return (rt <= REGIMM_BGEZL || (rt >= REGIMM_BLTZAL && rt <= REGIMM_BGEZALL)) ? branch : alu;
            case OPCODE_J:
            case OPCODE_JAL:
            case OPCODE_BEQ:
            case OPCODE_BNE:
            case OPCODE_BLEZ:
            case OPCODE_BGTZ:
            case OPCODE_BEQL:
            case OPCODE_BNEL:
            case OPCODE_BLEZL:
            case OPCODE_BGTZL:
                return branch;
            case OPCODE_MMI:
                switch (fn)
                {
                case MMI_MADD:
                case MMI_MADDU:
                case MMI_MSUB:
                case MMI_MSUBU:
                case MMI_MULT1:
                case MMI_MULTU1:
                case MMI_MADD1:
                case MMI_MADDU1:
                    return mult;
                case MMI_DIV1:
                case MMI_DIVU1:
                    return div;
                case MMI_MMI2:
                    if (sa == MMI2_PDIVW || sa == MMI2_PDIVBW)
                        return mmiDiv;
                    if (sa == MMI2_PMADDW || sa == MMI2_PMSUBW || sa == MMI2_PMULTW || sa == MMI2_PMADDH ||
                        sa == MMI2_PHMADH || sa == MMI2_PMSUBH || sa == MMI2_PHMSBH || sa == MMI2_PMULTH)
                        return mmiMult;
                    return mmi;
                case MMI_MMI3:
                    if (sa == MMI3_PDIVUW)
                        return mmiDiv;
                    if (sa == MMI3_PMADDUW || sa == MMI3_PMULTUW)
                        return mmiMult;
                    return mmi;
                default:
                    return mmi;
                }
            case OPCODE_COP1:
                if (rs == COP1_BC)
                    return branch;
                if (rs == COP1_S)
                {
                    switch (fn)
                    {
                    case COP1_S_MUL:
                    case COP1_S_MULA:
                    case COP1_S_MADD:
                    case COP1_S_MSUB:
                    case COP1_S_MADDA:
                    case COP1_S_MSUBA:
                        return 32u;
                    case COP1_S_DIV:
                    case COP1_S_SQRT:
                        return 48u;
                    case COP1_S_RSQRT:
                        return 64u;
                    default:
                        break;
                    }
                }
                return 7u;
            case OPCODE_COP2:
                return rs == COP2_BC ? branch : 9u;
            default:
                break;
            }
            const bool loadStore = (op >= OPCODE_LDL && op <= OPCODE_SQ && op != OPCODE_MMI) ||
                                   (op >= OPCODE_LB && op <= OPCODE_SD);
            return loadStore ? memory : alu;
        }

        // Control flow of one instruction, as far as a loop's path needs it.
        struct PathBranch
        {
            bool isBranch = false;    // has a delay slot
            bool conditional = false; // may fall through
            bool likely = false;      // the delay slot runs only when taken
            bool call = false;        // continues after the delay slot either way
            bool hasTarget = false;   // direct target known
            uint32_t target = 0u;
        };

        PathBranch decodePathBranch(uint32_t raw, uint32_t address)
        {
            PathBranch b;
            const uint32_t op = raw >> 26;
            const uint32_t rs = (raw >> 21) & 0x1Fu;
            const uint32_t rt = (raw >> 16) & 0x1Fu;
            const uint32_t relative = address + 4u + (static_cast<uint32_t>(static_cast<int16_t>(raw & 0xFFFFu)) << 2);
            switch (op)
            {
            case OPCODE_SPECIAL:
                if ((raw & 0x3Fu) == SPECIAL_JR)
                    b.isBranch = true;
                else if ((raw & 0x3Fu) == SPECIAL_JALR)
                    b.isBranch = b.call = true;
                break;
            case OPCODE_J:
                b.isBranch = b.hasTarget = true;
                b.target = buildAbsoluteJumpTarget(address, raw & 0x03FFFFFFu);
                break;
            case OPCODE_JAL:
                b.isBranch = b.call = true;
                break;
            case OPCODE_REGIMM:
                if (rt <= REGIMM_BGEZL || (rt >= REGIMM_BLTZAL && rt <= REGIMM_BGEZALL))
                {
                    b.isBranch = b.hasTarget = true;
                    b.target = relative;
                    b.likely = rt == REGIMM_BLTZL || rt == REGIMM_BGEZL || rt == REGIMM_BLTZALL || rt == REGIMM_BGEZALL;
                    b.call = rt >= REGIMM_BLTZAL;
                    // bgez/bgezal $zero is an unconditional b/bal.
                    b.conditional = !(rs == 0u && (rt == REGIMM_BGEZ || rt == REGIMM_BGEZAL));
                }
                break;
            case OPCODE_BEQ:
            case OPCODE_BNE:
            case OPCODE_BLEZ:
            case OPCODE_BGTZ:
            case OPCODE_BEQL:
            case OPCODE_BNEL:
            case OPCODE_BLEZL:
            case OPCODE_BGTZL:
                b.isBranch = b.hasTarget = true;
                b.target = relative;
                b.likely = op >= OPCODE_BEQL;
                b.conditional = !((op == OPCODE_BEQ || op == OPCODE_BEQL) && rs == rt);
                break;
            case OPCODE_COP0:
            case OPCODE_COP1:
            case OPCODE_COP2:
                if (rs == 0x08u && rt <= 0x03u) // BCxF, BCxT, BCxFL, BCxTL
                {
                    b.isBranch = b.hasTarget = b.conditional = true;
                    b.target = relative;
                    b.likely = rt >= 0x02u;
                }
                break;
            default:
                break;
            }
            return b;
        }

        // Cheapest path, in eighths of a cycle, from a loop's head `target` to the back-edge at `sourcePc` and through
        // its delay slot, over the function's control flow (Dijkstra; the body may run past the back-edge and jump
        // back to it). Other edges to the head close other loops and are not followed; calls continue after their
        // delay slot; returns, indirect jumps and jumps out of the function end a path. kNoLoop when no path leads
        // to the branch; 0 when it cannot be measured (an indirect jump other than a return was reachable).
        uint64_t loopPathEighths(const std::vector<Instruction> &instructions, uint32_t target, uint32_t sourcePc)
        {
            if (instructions.empty())
                return 0u;
            const uint32_t base = instructions.front().address;
            const size_t count = instructions.size();
            const auto index = [&](uint32_t address) -> size_t
            {
                return (address >= base && ((address - base) & 3u) == 0u && (address - base) / 4u < count)
                           ? (address - base) / 4u
                           : count;
            };
            const size_t head = index(target), source = index(sourcePc);
            if (head == count || source + 1u >= count || head > source)
                return 0u;
            for (size_t k = head; k <= source + 1u; ++k)
            {
                if (instructions[k].address != base + static_cast<uint32_t>(k) * 4u)
                    return 0u; // not one contiguous decode
            }

            constexpr uint64_t unreached = UINT64_MAX;
            std::vector<uint64_t> cost(count, unreached);
            using Entry = std::pair<uint64_t, size_t>;
            std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> open;
            const auto relax = [&](size_t k, uint64_t from)
            {
                if (k >= count || k == head)
                    return;
                const uint64_t c = from + instructionEighths(instructions[k].raw);
                if (c < cost[k])
                {
                    cost[k] = c;
                    open.emplace(c, k);
                }
            };
            bool indirect = false;
            cost[head] = instructionEighths(instructions[head].raw);
            open.emplace(cost[head], head);
            while (!open.empty())
            {
                const auto [c, k] = open.top();
                open.pop();
                if (c != cost[k])
                    continue;
                if (k == source)
                    return c + instructionEighths(instructions[k + 1u].raw); // taken: its delay slot ends the iteration
                const PathBranch owner = k == head || k == 0u ? PathBranch{}
                                                              : decodePathBranch(instructions[k - 1u].raw,
                                                                                 instructions[k - 1u].address);
                if (owner.isBranch)
                {
                    // k is a delay slot: go on where its branch leads.
                    if (owner.call)
                    {
                        relax(k + 1u, c);
                        continue;
                    }
                    if (owner.hasTarget)
                        relax(index(owner.target), c);
                    else if (((instructions[k - 1u].raw >> 21) & 0x1Fu) != 31u)
                        indirect = true; // jr other than jr $ra: a jump table, its targets are not followed
                    if (owner.conditional && !owner.likely)
                        relax(k + 1u, c);
                    continue;
                }
                relax(k + 1u, c); // the next instruction, or the delay slot of a branch here
                const PathBranch here = decodePathBranch(instructions[k].raw, instructions[k].address);
                if (here.isBranch && here.conditional && here.likely)
                    relax(k + 2u, c); // not taken: a likely branch skips its delay slot
            }
            return indirect ? 0u : kNoLoop;
        }
    }

    ControlFlowEmitter::ControlFlowEmitter(CodeGenerator &generator,
                                           const Instruction &branchInst,
                                           const Instruction &delaySlot,
                                           const Function &function,
                                           const CodeGenerator::AnalysisResult &analysisResult,
                                           std::string delaySlotOverride)
        : m_gen(generator),
          m_branchInst(branchInst),
          m_delaySlot(delaySlot),
          m_function(function),
          m_analysisResult(analysisResult),
          m_delaySlotOverride(std::move(delaySlotOverride))
    {
    }

    uint32_t ControlFlowEmitter::branchPc() const
    {
        return m_branchInst.address;
    }

    uint32_t ControlFlowEmitter::delayPc() const
    {
        return m_branchInst.address + 4u;
    }

    uint32_t ControlFlowEmitter::fallthroughPc() const
    {
        return m_branchInst.address + 8u;
    }

    bool ControlFlowEmitter::hasRealDelaySlot() const
    {
        return !m_delaySlotOverride.empty() || !isGuestNop(m_delaySlot);
    }

    bool ControlFlowEmitter::isCallLikeEdge() const
    {
        return (m_branchInst.opcode == OPCODE_JAL) ||
               (m_branchInst.opcode == OPCODE_SPECIAL && m_branchInst.function == SPECIAL_JALR);
    }

    bool ControlFlowEmitter::isInternalTarget(uint32_t target) const
    {
        return m_analysisResult.entryPoints.contains(target);
    }

    bool ControlFlowEmitter::isLikelyBranch() const
    {
        return (m_branchInst.opcode == OPCODE_BEQL || m_branchInst.opcode == OPCODE_BNEL ||
                m_branchInst.opcode == OPCODE_BLEZL || m_branchInst.opcode == OPCODE_BGTZL ||
                (m_branchInst.opcode == OPCODE_REGIMM &&
                 (m_branchInst.rt == REGIMM_BLTZL || m_branchInst.rt == REGIMM_BGEZL ||
                  m_branchInst.rt == REGIMM_BLTZALL || m_branchInst.rt == REGIMM_BGEZALL)) ||
                (m_branchInst.opcode == OPCODE_COP1 && m_branchInst.rs == COP1_BC &&
                 (m_branchInst.rt == COP1_BC_BCFL || m_branchInst.rt == COP1_BC_BCTL)) ||
                (m_branchInst.opcode == OPCODE_COP2 && m_branchInst.rs == COP2_BC &&
                 (m_branchInst.rt == COP2_BC_BCFL || m_branchInst.rt == COP2_BC_BCTL)));
    }

    std::vector<uint32_t> ControlFlowEmitter::resolvedLocalIndirectTargets() const
    {
        if (m_branchInst.opcode != OPCODE_SPECIAL)
        {
            return {};
        }

        if (!((m_branchInst.function == SPECIAL_JR && m_branchInst.rs != 31u) ||
              m_branchInst.function == SPECIAL_JALR))
        {
            return {};
        }

        auto jtIt = m_analysisResult.jumpTableTargets.find(m_branchInst.address);
        if (jtIt == m_analysisResult.jumpTableTargets.end())
        {
            return {};
        }

        std::vector<uint32_t> targets = jtIt->second;
        std::sort(targets.begin(), targets.end());
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
        return targets;
    }

    std::string ControlFlowEmitter::delaySlotCode() const
    {
        if (!hasRealDelaySlot())
        {
            return {};
        }

        if (!m_delaySlotOverride.empty())
        {
            return m_delaySlotOverride;
        }

        std::string code;
        if (m_gen.m_emitInstructionComments)
        {
            code = "// 0x" + fmt::format("{:x}", m_delaySlot.address) + ": 0x" + fmt::format("{:x}", m_delaySlot.raw);
            std::string disassembly = R5900Decoder::disassembleInstruction(m_delaySlot);
            if (!disassembly.empty())
            {
                code += "  " + disassembly;
            }
            code += " (Delay Slot)\n";
        }

        code += m_gen.translateInstruction(m_delaySlot);
        return code;
    }

    void ControlFlowEmitter::emitDelaySlot(std::string_view indent)
    {
        if (!hasRealDelaySlot())
        {
            return;
        }

        m_ss << fmt::format("{}ctx->pc = 0x{:X}u;\n", indent, delayPc());
        m_ss << fmt::format("{}ctx->in_delay_slot = true;\n", indent);
        m_ss << fmt::format("{}ctx->branch_pc = 0x{:X}u;\n", indent, branchPc());

        const std::string code = delaySlotCode();
        std::istringstream lines(code);
        std::string line;
        while (std::getline(lines, line))
        {
            if (!line.empty())
            {
                m_ss << indent << line << "\n";
            }
        }

        m_ss << fmt::format("{}ctx->in_delay_slot = false;\n", indent);
    }

    void ControlFlowEmitter::emitResumeFromDelaySlotEntry()
    {
        if (!isInternalTarget(delayPc()))
        {
            return;
        }

        m_ss << fmt::format("    if (ctx->pc == 0x{:X}u) {{\n", delayPc());
        emitDelaySlot("        ");
        m_ss << fmt::format("        ctx->pc = 0x{:X}u;\n", fallthroughPc());

        if (isInternalTarget(fallthroughPc()))
        {
            m_ss << fmt::format("        goto label_{:x};\n", fallthroughPc());
        }
        else
        {
            m_ss << fmt::format("        goto label_fallthrough_0x{:x};\n", branchPc());
        }

        m_ss << "    }\n";
    }

    void ControlFlowEmitter::emitInternalTarget(uint32_t target, uint32_t sourcePc, std::string_view indent)
    {
        m_ss << fmt::format("{}ctx->pc = 0x{:X}u;\n", indent, target);
        if (target <= sourcePc && !isCallLikeEdge())
        {
            // One iteration's charge in EE cycles under PS2X_EE_LOOP_CYCLES=auto (the runtime ignores it otherwise,
            // finding 019): the weighted cost of the cheapest path from the loop head through this back-edge,
            // rounded up, at least 2 (also for a jump back that closes no loop); 32 when the path cannot be measured.
            const uint64_t eighths = loopPathEighths(
                m_gen.m_currentInstructions ? *m_gen.m_currentInstructions : m_function.instructions, target, sourcePc);
            const uint32_t loopCycles =
                eighths == 0u        ? kUnknownLoopCycles
                : eighths == kNoLoop ? 2u
                                     : static_cast<uint32_t>(std::clamp<uint64_t>((eighths + 7u) / 8u, 2u, 0xFFFFu));
            m_ss << fmt::format("{}if (runtime->eeCheckpointDue({}u)) {{\n", indent, loopCycles);
            m_ss << fmt::format("{}    return;\n", indent);
            m_ss << fmt::format("{}}}\n", indent);
        }
        m_ss << fmt::format("{}goto label_{:x};\n", indent, target);
    }

    void ControlFlowEmitter::emitRuntimeBranchDispatch(std::string_view targetExpression,
                                                       uint32_t sourcePc,
                                                       uint32_t returnPc,
                                                       std::string_view runtimeKind,
                                                       std::string_view debugName,
                                                       std::string_view indent,
                                                       bool returnOnTransfer)
    {
        m_ss << fmt::format(
            "{}if (!runtime->dispatchGuestBranch(rdram, ctx, {}, 0x{:X}u, 0x{:X}u, PS2Runtime::GuestBranchKind::{}, \"{}\")) {{\n",
            indent,
            targetExpression,
            sourcePc,
            returnPc,
            runtimeKind,
            debugName);
        if (returnOnTransfer)
        {
            m_ss << fmt::format("{}    return;\n", indent);
        }
        m_ss << fmt::format("{}}}\n", indent);
    }

    bool ControlFlowEmitter::emitDirectFunctionJumpIfAvailable(uint32_t target, StaticBranchKind kind, std::string_view indent)
    {
        if (kind != StaticBranchKind::Jump || !m_gen.directTailCalls())
        {
            return false;
        }

        const std::string functionName = m_gen.getFunctionName(target);
        if (functionName.empty())
        {
            return false;
        }

        m_ss << indent << functionName << "(rdram, ctx, runtime); return;\n";
        return true;
    }

    void ControlFlowEmitter::emitExternalJumpDispatch(uint32_t target, StaticBranchKind kind, std::string_view indent)
    {
        const bool isCall = kind == StaticBranchKind::Call;
        emitRuntimeBranchDispatch(fmt::format("0x{:X}u", target),
                                  branchPc(),
                                  isCall ? fallthroughPc() : 0u,
                                  isCall ? "DirectCall" : "DirectJump",
                                  isCall ? "JAL" : "J",
                                  indent,
                                  true);
    }

    void ControlFlowEmitter::emitExternalRegisterCallDispatch(std::string_view jumpTargetExpression, std::string_view indent)
    {
        emitRuntimeBranchDispatch(jumpTargetExpression,
                                  branchPc(),
                                  fallthroughPc(),
                                  "IndirectCall",
                                  "JALR",
                                  indent,
                                  true);
    }

    void ControlFlowEmitter::emitExternalRegisterJumpDispatch(std::string_view jumpTargetExpression,
                                                              RegisterBranchKind kind,
                                                              uint8_t rsReg,
                                                              std::string_view indent)
    {
        const bool isReturn = kind == RegisterBranchKind::Jump && rsReg == 31u;

        if (isReturn)
        {
            m_ss << indent << "#if defined(PS2X_STRICT_RETURN_DIAGNOSTICS) && PS2X_STRICT_RETURN_DIAGNOSTICS\n";
            m_ss << indent << "(void)runtime->dispatchGuestBranch(rdram, ctx, " << jumpTargetExpression
                 << ", 0x" << fmt::format("{:X}", branchPc())
                 << "u, 0u, PS2Runtime::GuestBranchKind::Return, \"JR $ra\");\n";
            m_ss << indent << "return;\n";
            m_ss << indent << "#else\n";
            m_ss << indent << "ctx->pc = " << jumpTargetExpression << ";\n";
            m_ss << indent << "return;\n";
            m_ss << indent << "#endif\n";
            return;
        }

        emitRuntimeBranchDispatch(jumpTargetExpression,
                                  branchPc(),
                                  0u,
                                  "IndirectJump",
                                  "JR",
                                  indent,
                                  true);
    }

    bool ControlFlowEmitter::emitRelocationCallIfAvailable(StaticBranchKind kind, std::string_view indent)
    {
        const auto relocIt = m_gen.m_relocationCallNames.find(m_branchInst.address);
        if (relocIt == m_gen.m_relocationCallNames.end() || relocIt->second.empty())
        {
            return false;
        }

        const std::string_view resolvedSyscallName = ps2_runtime_calls::resolveSyscallName(relocIt->second);
        const std::string_view resolvedStubName = ps2_runtime_calls::resolveStubName(relocIt->second);
        if (resolvedSyscallName.empty() && resolvedStubName.empty())
        {
            return false;
        }

        const bool isSyscall = !resolvedSyscallName.empty();
        const std::string_view handlerName = isSyscall ? resolvedSyscallName : resolvedStubName;

        m_ss << indent << "{\n";
        if (kind == StaticBranchKind::Call)
        {
            m_ss << fmt::format("{}    ctx->pc = 0x{:X}u;\n", indent, fallthroughPc());
        }
        else
        {
            m_ss << indent << "    ctx->pc = getRegU32(ctx, 31);\n";
        }
        m_ss << indent << "    " << (isSyscall ? "ps2_syscalls::" : "ps2_stubs::")
             << handlerName << "(rdram, ctx, runtime);\n";
        m_ss << indent << "}\n";

        if (kind == StaticBranchKind::Jump)
        {
            m_ss << indent << "return;\n";
        }
        else
        {
            m_ss << fmt::format("{}if (ctx->pc != 0x{:X}u) {{ return; }}\n", indent, fallthroughPc());
        }

        return true;
    }

    void ControlFlowEmitter::emitStaticJump(StaticBranchKind kind)
    {
        if (m_gen.isRuntimeRelocationSite(m_branchInst.address, RuntimeRelocationKind::Jump26))
        {
            m_ss << "    {\n";
            m_ss << fmt::format("        const uint32_t jumpTarget = ((FAST_READ32(0x{:X}u) & 0x03FFFFFFu) << 2) | 0x{:X}u;\n",
                                m_branchInst.address, (m_branchInst.address + 4u) & 0xF0000000u);
            if (kind == StaticBranchKind::Call)
            {
                m_ss << fmt::format("        SET_GPR_U32(ctx, 31, 0x{:X}u);\n", fallthroughPc());
            }
            emitDelaySlot("        ");
            m_ss << "        ctx->pc = jumpTarget;\n";
            if (kind == StaticBranchKind::Call)
            {
                emitExternalRegisterCallDispatch("jumpTarget", "        ");
            }
            else
            {
                emitExternalRegisterJumpDispatch("jumpTarget", RegisterBranchKind::Jump, 0u, "        ");
            }
            m_ss << "    }\n";
            return;
        }

        if (kind == StaticBranchKind::Call)
        {
            m_ss << fmt::format("    SET_GPR_U32(ctx, 31, 0x{:X}u);\n", fallthroughPc());
        }

        emitDelaySlot("    ");

        const uint32_t target = buildAbsoluteJumpTarget(m_branchInst.address, m_branchInst.target);
        if (isInternalTarget(target))
        {
            emitInternalTarget(target, branchPc(), "    ");
            return;
        }

        m_ss << fmt::format("    ctx->pc = 0x{:X}u;\n", target);

        if (kind == StaticBranchKind::Call && emitRelocationCallIfAvailable(kind, "    "))
        {
            return;
        }

        if (emitDirectFunctionJumpIfAvailable(target, kind, "    "))
        {
            return;
        }

        emitExternalJumpDispatch(target, kind, "    ");
    }

    void ControlFlowEmitter::emitRegisterJump(RegisterBranchKind kind)
    {
        const uint8_t rsReg = static_cast<uint8_t>(m_branchInst.rs);
        const uint8_t rdReg = static_cast<uint8_t>(m_branchInst.rd);
        const std::vector<uint32_t> sortedInternalTargets = resolvedLocalIndirectTargets();

        m_ss << "    {\n";
        m_ss << "        const uint32_t jumpTarget = GPR_U32(ctx, " << static_cast<int>(rsReg) << ");\n";

        if (kind == RegisterBranchKind::Call && rdReg != 0u)
        {
            m_ss << fmt::format("        SET_GPR_U32(ctx, {}, 0x{:X}u);\n", rdReg, fallthroughPc());
        }

        emitDelaySlot("        ");
        m_ss << "        ctx->pc = jumpTarget;\n";

        if (!sortedInternalTargets.empty())
        {
            m_ss << "        switch (jumpTarget) {\n";
            for (uint32_t target : sortedInternalTargets)
            {
                m_ss << fmt::format("            case 0x{:X}u: goto label_{:x};\n", target, target);
            }
            m_ss << "            default: break;\n";
            m_ss << "        }\n";
        }

        if (kind == RegisterBranchKind::Jump)
        {
            emitExternalRegisterJumpDispatch("jumpTarget", kind, rsReg, "        ");
        }
        else
        {
            emitExternalRegisterCallDispatch("jumpTarget", "        ");
        }

        m_ss << "    }\n";
    }

    std::string ControlFlowEmitter::conditionalBranchExpression() const
    {
        const uint8_t rsReg = static_cast<uint8_t>(m_branchInst.rs);
        const uint8_t rtReg = static_cast<uint8_t>(m_branchInst.rt);

        switch (m_branchInst.opcode)
        {
        case OPCODE_BEQ:
        case OPCODE_BEQL:
            return fmt::format("GPR_U64(ctx, {}) == GPR_U64(ctx, {})", rsReg, rtReg);
        case OPCODE_BNE:
        case OPCODE_BNEL:
            return fmt::format("GPR_U64(ctx, {}) != GPR_U64(ctx, {})", rsReg, rtReg);
        case OPCODE_BLEZ:
        case OPCODE_BLEZL:
            return fmt::format("GPR_S64(ctx, {}) <= 0", rsReg);
        case OPCODE_BGTZ:
        case OPCODE_BGTZL:
            return fmt::format("GPR_S64(ctx, {}) > 0", rsReg);
        case OPCODE_REGIMM:
            switch (m_branchInst.rt)
            {
            case REGIMM_BLTZ:
            case REGIMM_BLTZL:
            case REGIMM_BLTZAL:
            case REGIMM_BLTZALL:
                return fmt::format("GPR_S64(ctx, {}) < 0", rsReg);
            case REGIMM_BGEZ:
            case REGIMM_BGEZL:
            case REGIMM_BGEZAL:
            case REGIMM_BGEZALL:
                return fmt::format("GPR_S64(ctx, {}) >= 0", rsReg);
            default:
                return "false";
            }
        case OPCODE_COP1:
            if (m_branchInst.rs == COP1_BC)
            {
                const uint8_t bcCond = static_cast<uint8_t>(m_branchInst.rt);
                return (bcCond == COP1_BC_BCF || bcCond == COP1_BC_BCFL)
                           ? "!(ctx->fcr31 & 0x800000)"
                           : "(ctx->fcr31 & 0x800000)";
            }
            break;
        case OPCODE_COP2:
            if (m_branchInst.rs == COP2_BC)
            {
                const uint8_t bcCond = static_cast<uint8_t>(m_branchInst.rt);
                return (bcCond == COP2_BC_BCF || bcCond == COP2_BC_BCFL)
                           ? "!(ctx->vu0_status & 0x1)"
                           : "(ctx->vu0_status & 0x1)";
            }
            break;
        default:
            break;
        }

        return "false";
    }

    uint32_t ControlFlowEmitter::conditionalBranchTarget() const
    {
        const int32_t offsetBytes = static_cast<int32_t>(static_cast<int16_t>(m_branchInst.simmediate)) << 2;
        return static_cast<uint32_t>(static_cast<int64_t>(m_branchInst.address + 4u) +
                                     static_cast<int64_t>(offsetBytes));
    }

    void ControlFlowEmitter::emitConditionalBranch()
    {
        const uint32_t target = conditionalBranchTarget();
        const bool likely = isLikelyBranch();
        const std::string branchTakenVar = fmt::format("branch_taken_0x{:x}", m_branchInst.address);
        std::string unconditionalLinkCode;
        std::string conditionalLinkCode;

        if (m_branchInst.opcode == OPCODE_REGIMM)
        {
            if (m_branchInst.rt == REGIMM_BLTZAL || m_branchInst.rt == REGIMM_BGEZAL)
            {
                unconditionalLinkCode = fmt::format("SET_GPR_U32(ctx, 31, 0x{:X}u);", fallthroughPc());
            }
            else if (m_branchInst.rt == REGIMM_BLTZALL || m_branchInst.rt == REGIMM_BGEZALL)
            {
                conditionalLinkCode = fmt::format("SET_GPR_U32(ctx, 31, 0x{:X}u);", fallthroughPc());
            }
        }

        m_ss << "    {\n";
        m_ss << "        const bool " << branchTakenVar << " = (" << conditionalBranchExpression() << ");\n";

        if (!unconditionalLinkCode.empty())
        {
            m_ss << "        " << unconditionalLinkCode << "\n";
        }

        if (likely)
        {
            m_ss << "        if (" << branchTakenVar << ") {\n";
            if (!conditionalLinkCode.empty())
            {
                m_ss << "            " << conditionalLinkCode << "\n";
            }
            emitDelaySlot("            ");

            if (isInternalTarget(target))
            {
                emitInternalTarget(target, branchPc(), "            ");
            }
            else
            {
                m_ss << fmt::format("            ctx->pc = 0x{:X}u;\n", target);
                m_ss << "            return;\n";
            }
            m_ss << "        }\n";
        }
        else
        {
            if (!conditionalLinkCode.empty())
            {
                m_ss << "        if (" << branchTakenVar << ") { " << conditionalLinkCode << " }\n";
            }

            emitDelaySlot("        ");

            m_ss << "        if (" << branchTakenVar << ") {\n";
            if (isInternalTarget(target))
            {
                emitInternalTarget(target, branchPc(), "            ");
            }
            else
            {
                m_ss << fmt::format("            ctx->pc = 0x{:X}u;\n", target);
                m_ss << "            return;\n";
            }
            m_ss << "        }\n";
        }

        m_ss << "    }\n";
    }

    void ControlFlowEmitter::emitFallbackInstruction()
    {
        m_ss << "    " << m_gen.translateInstruction(m_branchInst) << "\n";
        emitDelaySlot("    ");
    }

    void ControlFlowEmitter::emitFallthroughLabelIfNeeded()
    {
        if (isInternalTarget(delayPc()) && !isInternalTarget(fallthroughPc()))
        {
            m_ss << fmt::format("label_fallthrough_0x{:x}:\n", branchPc());
        }
    }

    void ControlFlowEmitter::emitFinalFallthrough()
    {
        m_ss << fmt::format("    ctx->pc = 0x{:X}u;\n", fallthroughPc());
    }

    std::string ControlFlowEmitter::emit()
    {
        (void)m_function;
        emitResumeFromDelaySlotEntry();
        m_ss << fmt::format("    ctx->pc = 0x{:X}u;\n", branchPc());

        if (m_branchInst.opcode == OPCODE_J || m_branchInst.opcode == OPCODE_JAL)
        {
            emitStaticJump(m_branchInst.opcode == OPCODE_JAL ? StaticBranchKind::Call : StaticBranchKind::Jump);
        }
        else if (m_branchInst.opcode == OPCODE_SPECIAL &&
                 (m_branchInst.function == SPECIAL_JR || m_branchInst.function == SPECIAL_JALR))
        {
            emitRegisterJump(m_branchInst.function == SPECIAL_JALR ? RegisterBranchKind::Call : RegisterBranchKind::Jump);
        }
        else if (m_branchInst.isBranch)
        {
            emitConditionalBranch();
        }
        else
        {
            emitFallbackInstruction();
        }

        emitFallthroughLabelIfNeeded();
        emitFinalFallthrough();
        return m_ss.str();
    }
}
