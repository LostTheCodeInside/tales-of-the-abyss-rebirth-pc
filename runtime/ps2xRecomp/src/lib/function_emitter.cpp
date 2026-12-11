#include "ps2recomp/Emitters/function_emitter.h"
#include "ps2recomp/code_generator.h"
#include "ps2recomp/gif_dma_kick_analyzer.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/r5900_decoder.h"
#include "ps2recomp/recompiler_reporter.h"
#include "ps2recomp/types.h"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

namespace ps2recomp
{
    namespace
    {
        Instruction makeSyntheticDelaySlot(uint32_t address)
        {
            Instruction inst{};
            inst.address = address;
            inst.raw = 0;
            inst.opcode = OPCODE_SPECIAL;
            inst.function = SPECIAL_SLL;
            return inst;
        }
    }

    FunctionEmitter::FunctionEmitter(CodeGenerator &codeGenerator)
        : m_codeGenerator(codeGenerator)
    {
    }

    std::string FunctionEmitter::emit(
        const Function &function,
        const std::vector<Instruction> &instructions,
        bool useHeaders)
    {
        CodeGenerator &cg = m_codeGenerator;
        std::stringstream ss;
        cg.m_currentFunctionName = function.name;
        struct CurrentInstructions
        {
            CodeGenerator &cg;
            ~CurrentInstructions() { cg.m_currentInstructions = nullptr; }
        } currentInstructions{cg};
        cg.m_currentInstructions = &instructions;

        // ramfast-1210: the access classifier follows the emission order (labels, register writes, calls). Off: unused.
        const bool ramFast = cg.m_ramFastMode != RamFastMode::Off;
        struct RamFastScope
        {
            CodeGenerator &cg;
            bool on;
            ~RamFastScope()
            {
                if (on)
                    cg.m_ramFast.endFunction();
            }
        } ramFastScope{cg, ramFast};
        const bool ramFastFast = cg.m_ramFastMode == RamFastMode::Fast;
        cg.m_ramFast.setFieldWrites(ramFastFast);
        cg.m_ramFastFnRanges = {};
        cg.m_ramFastFastCopy = false;
        cg.m_ramFastZeroWindows.clear();

        if (useHeaders)
        {
            ss << "#include <stdexcept>\n";
            ss << "#include \"ps2_runtime_macros.h\"\n";
            ss << "#include \"ps2_runtime.h\"\n";
            // No ps2_recompiled_functions.h: a function reaches the others only through the dispatch table, and
            // without that header adding or splitting a function recompiles only the files that changed.
            ss << "#include <ps2_recompiled_stubs.h>\n\n";
            ss << "#include \"ps2_syscalls.h\"\n";
            ss << "#include \"ps2_stubs.h\"\n\n";
            ss << "#ifdef PS2_FUNCTION_LOG_TRACKER\n";
            ss << "#include \"ps2_log.h\"\n";
            ss << "#endif\n\n";
        }

        CodeGenerator::AnalysisResult analysisResult = cg.collectInternalBranchTargets(function, instructions);
        std::vector<uint32_t> resumeTargets(analysisResult.resumeEntryPoints.begin(),
                                            analysisResult.resumeEntryPoints.end());
        auto resumeIt = cg.m_resumeEntryTargetsByOwner.find(function.start);
        if (resumeIt != cg.m_resumeEntryTargetsByOwner.end())
        {
            resumeTargets.insert(resumeTargets.end(), resumeIt->second.begin(), resumeIt->second.end());
        }
        std::sort(resumeTargets.begin(), resumeTargets.end());
        resumeTargets.erase(std::unique(resumeTargets.begin(), resumeTargets.end()), resumeTargets.end());
        for (uint32_t target : resumeTargets)
        {
            analysisResult.entryPoints.insert(target);
        }

        const std::unordered_set<uint32_t> &internalTargets = analysisResult.entryPoints;
        ss << "// Function: " << function.name << "\n";
        ss << "// Address: 0x" << std::hex << function.start << " - 0x" << function.end << std::dec << "\n";

        std::string sanitizedName = cg.getFunctionName(function.start);
        if (sanitizedName.empty())
        {
            std::stringstream nameBuilder;
            nameBuilder << "Errorfunc_" << std::hex << function.start;
            sanitizedName = nameBuilder.str();
        }

        // The entry: resume switch (or the unknown-entry report) and ctx->pc. Both copies of a ramfast B1 function have
        // it, so a resume entry lands in the copy the guard chose.
        auto emitEntry = [&](std::ostream &ss)
        {
        if (!resumeTargets.empty())
        {
            ss << "    switch (ctx->pc) {\n";
            for (uint32_t target : resumeTargets)
            {
                ss << "        case 0x" << std::hex << target << "u: goto label_" << target << ";\n"
                   << std::dec;
            }
            // Any other address inside the function would run it from its start without a word: report it (a
            // function the map lacks, entered through a pointer).
            ss << "        default:\n";
            ss << "            if (ctx->pc != 0x" << std::hex << function.start << std::dec
               << "u) runtime->reportUnknownEntry(ctx->pc, 0x" << std::hex << function.start << std::dec << "u);\n";
            ss << "            break;\n";
            ss << "    }\n\n";
        }
        else
        {
            ss << "    if (ctx->pc != 0x" << std::hex << function.start << std::dec
               << "u) runtime->reportUnknownEntry(ctx->pc, 0x" << std::hex << function.start << std::dec << "u);\n";
        }
        ss << "    ctx->pc = 0x" << std::hex << function.start << "u;\n"
           << std::dec;
        ss << "\n";
        };

        // The instructions. ramfast "fast" runs it twice for a B1 function: the checked copy (records the FN ranges),
        // then the guarded fast copy; the text differs only in the FN accesses.
        auto emitBody = [&](std::ostream &ss)
        {
        ConstantRegisterState constantRegisters;
        GifDmaKickPlan gifDmaKickPlan{};
        if (ramFast)
        {
            cg.m_ramFast.beginFunction(instructions);
        }
        bool lastInstructionWasControlFlow = false;

        for (size_t i = 0; i < instructions.size(); ++i)
        {
            const Instruction &inst = instructions[i];
            lastInstructionWasControlFlow = inst.hasDelaySlot;

            if (internalTargets.contains(inst.address))
            {
                constantRegisters.clear();
                ss << "label_" << std::hex << inst.address << std::dec << ":\n";
                if (ramFast)
                    cg.m_ramFast.label();
            }

            if (cg.m_emitInstructionComments)
            {
                ss << "    // 0x" << std::hex << inst.address << ": 0x" << inst.raw << std::dec;
                std::string disassembly = R5900Decoder::disassembleInstruction(inst);
                if (!disassembly.empty())
                {
                    ss << "  " << disassembly;
                }
                ss << "\n";
            }

            try
            {
                if (inst.hasDelaySlot)
                {
                    const bool hasDecodedDelaySlot =
                        i + 1 < instructions.size() &&
                        instructions[i + 1].address == inst.address + 4u;

                    Instruction syntheticDelaySlot{};
                    const Instruction *delaySlot = nullptr;
                    if (hasDecodedDelaySlot)
                    {
                        delaySlot = &instructions[i + 1];
                    }
                    else
                    {
                        syntheticDelaySlot = makeSyntheticDelaySlot(inst.address + 4u);
                        delaySlot = &syntheticDelaySlot;
                    }

                    if (ramFastFast && RamFastClassifier::spGpCheckMask(inst) != 0u)
                    {
                        // A linking jump into $sp / $gp (jalr $sp / $gp): no place for the writer check.
                        throw std::runtime_error("ram_fast = fast: a branch writes $sp or $gp");
                    }
                    // The branch's own effect (a call forgets every guard) comes before its delay slot, as in the
                    // generated text the census reads: the branch comment precedes the delay slot's.
                    if (ramFast)
                        cg.m_ramFast.after(inst);
                    const bool ramFastLikely = ramFast && RamFastClassifier::isLikelyBranch(inst);
                    const std::array<bool, 32> ramFastBeforeDelay = ramFast ? cg.m_ramFast.guards() : std::array<bool, 32>{};
                    const bool delaySlotIsLabel = hasDecodedDelaySlot && internalTargets.contains(delaySlot->address);

                    if (hasDecodedDelaySlot && internalTargets.contains(delaySlot->address))
                    {
                        ss << "label_" << std::hex << delaySlot->address << std::dec << ":\n";
                        if (ramFast)
                            cg.m_ramFast.label();
                    }

                    if (gifDmaKickPlan.valid &&
                        gifDmaKickPlan.completesInDelaySlot &&
                        gifDmaKickPlan.branchIndex == i &&
                        hasDecodedDelaySlot)
                    {
                        if (ramFastFast && RamFastClassifier::spGpCheckMask(*delaySlot) != 0u)
                        {
                            // The override replaces the delay slot's text, so the writer check would be lost.
                            throw std::runtime_error("ram_fast = fast: a GIF DMA kick delay slot writes $sp or $gp");
                        }
                        ss << cg.handleBranchDelaySlots(
                            inst,
                            *delaySlot,
                            function,
                            analysisResult,
                            gifDmaDelaySlotOverride(*delaySlot, gifDmaKickPlan, cg.m_emitInstructionComments));
                        gifDmaKickPlan = {};
                    }
                    else
                    {
                        ss << cg.handleBranchDelaySlots(inst, *delaySlot, function, analysisResult);
                    }

                    if (hasDecodedDelaySlot)
                    {
                        if (ramFast)
                        {
                            if (!ramFastLikely)
                            {
                                cg.m_ramFast.after(*delaySlot);
                                // A call's delay slot runs before the callee, which may rewrite any register: the
                                // return address is a resume label today anyway, this keeps it so if that changes.
                                if (RamFastClassifier::isCall(inst))
                                    cg.m_ramFast.label();
                            }
                            else if (delaySlotIsLabel)
                                cg.m_ramFast.label(); // fall-through merges with a jump into the delay slot
                            else
                                cg.m_ramFast.setGuards(ramFastBeforeDelay); // the delay slot ran only if taken
                        }
                        ++i; // Skip delay slot instruction (handled inside branch logic)
                    }
                    constantRegisters.clear();
                }
                else
                {
                    if (!gifDmaKickPlan.valid)
                    {
                        gifDmaKickPlan = tryBuildGifDmaKickPlan(instructions, i, constantRegisters, internalTargets);
                    }

                    if (gifDmaKickPlan.suppresses(i))
                    {
                        const size_t slot = gifDmaKickPlan.slotFor(i);
                        emitGifDmaCapture(ss, gifDmaKickPlan, slot, "    ");
                        if (ramFastFast)
                        {
                            // A captured instruction is not translated, so it gets the writer check here.
                            const uint32_t check = RamFastClassifier::spGpCheckMask(inst);
                            for (unsigned reg : {28u, 29u})
                            {
                                if ((check >> reg) & 1u)
                                    ss << "    RAMFAST_CHECK_BASE(" << reg << ", 0x" << std::hex << inst.address << std::dec
                                       << "u);\n";
                            }
                        }

                        if (gifDmaKickPlan.completesAt(i))
                        {
                            ss << "    ctx->pc = 0x" << std::hex << inst.address << "u;\n"
                               << std::dec;
                            ss << "    " << gifDmaKickCall(gifDmaKickPlan) << "\n";
                            gifDmaKickPlan = {};
                        }

                        updateConstantRegisters(inst, constantRegisters);
                        if (ramFast)
                            cg.m_ramFast.after(inst);
                        continue;
                    }

                    ss << "    ctx->pc = 0x" << std::hex << inst.address << "u;\n"
                       << std::dec;
                    const MemoryAccessHint memoryHint = resolveMemoryAccessHint(inst, constantRegisters);
                    ss << "    " << cg.translateInstruction(inst, memoryHint);
                    if (inst.isMmio)
                    {
                        ss << " // MMIO: 0x" << std::hex << inst.mmioAddress << std::dec;
                    }
                    ss << "\n";

                    updateConstantRegisters(inst, constantRegisters);
                    if (ramFast)
                        cg.m_ramFast.after(inst);
                }
            }
            catch (const std::exception &e)
            {
                if (cg.m_reporter)
                {
                    std::ostringstream msg;
                    msg << "translation failed: " << e.what() << " raw=0x" << std::hex << inst.raw;
                    cg.m_reporter->errorAt("codegen", function.name, inst.address, msg.str());
                }

                throw;
            }
        }

        // Fallthrough with no terminating branch: publish the next PC so the EE dispatcher does not re-enter this function.
        if (!instructions.empty() && !lastInstructionWasControlFlow)
        {
            ss << "    ctx->pc = 0x" << std::hex << function.end << "u;\n"
               << std::dec;
        }
        };

        auto emitHead = [&](std::ostream &out)
        {
            out << "void " << sanitizedName << "(uint8_t* rdram, R5900Context* ctx, PS2Runtime *runtime) {\n";
            out << "#ifdef PS2_FUNCTION_LOG_TRACKER\n";
            out << "    PS_LOG_ENTRY(\"" << sanitizedName << "\");\n";
            out << "#endif\n";
            out << "\n";
        };

        if (!ramFastFast)
        {
            emitHead(ss);
            emitEntry(ss);
            emitBody(ss);
            ss << "}\n";
            return ss.str();
        }

        // ramfast-1210 stage 2, option B1. The checked copy first: it is today's code (plus option A) and records,
        // per FN base register, the offset range of the FN accesses it emitted checked.
        std::stringstream checkedBody;
        emitBody(checkedBody);
        const std::array<CodeGenerator::RamFastFnRange, 32> ranges = cg.m_ramFastFnRanges;
        bool anyFn = false;
        bool spanOk = true;
        for (const auto &range : ranges)
        {
            anyFn = anyFn || range.used;
            // Ps2RamfastRangeIsPlainRam needs span < 0x10000000 (16-bit offsets give at most 0x1000E).
            if (range.used && static_cast<int64_t>(range.maxEnd) - range.minOffset >= 0x10000000ll)
                spanOk = false;
        }
        if (anyFn && !spanOk && cg.m_reporter)
            cg.m_reporter->warning("ram_fast", "B1 refused for " + function.name + ": FN offset span >= 0x10000000");
        const bool b1 = anyFn && spanOk && !cg.m_ramFastNoFnCopy.contains(function.start);

        std::string guard;
        if (b1)
        {
            // FN bases are never written in the function (leaf, no write by the disassembly or the encoding), so the
            // value the guard reads at the top is the value every FN access uses, from any entry (the resume switch
            // sits after the guard, in both copies).
            const std::string fastName = sanitizedName + "__ramfast_b1";
            for (uint32_t reg = 0; reg < 32; ++reg)
            {
                const auto &range = ranges[reg];
                if (!range.used)
                    continue;
                const uint32_t span = static_cast<uint32_t>(range.maxEnd - range.minOffset);
                guard += fmt::format("{}Ps2RamfastRangeIsPlainRam(ADD32(GPR_U32(ctx, {}), {}), 0x{:X}u)",
                                     guard.empty() ? "" : " &&\n        ", reg,
                                     static_cast<uint32_t>(range.minOffset), span);
            }
            std::stringstream fastBody;
            cg.m_ramFastFastCopy = true;
            emitBody(fastBody);
            cg.m_ramFastFastCopy = false;

            ss << "// ramfast B1 fast copy: FN accesses unchecked; entered only through the guard in " << sanitizedName
               << ".\n";
            ss << "static void " << fastName << "(uint8_t* rdram, R5900Context* ctx, PS2Runtime *runtime) {\n";
            emitEntry(ss);
            ss << fastBody.str();
            ss << "}\n\n";
            emitHead(ss);
            ss << "    // ramfast B1 guard: every FN access of this function lies in one plain-RAM region\n";
            ss << "    if (" << guard << ")\n";
            ss << "    {\n";
            ss << "        " << fastName << "(rdram, ctx, runtime);\n";
            ss << "        return;\n";
            ss << "    }\n";
        }
        else
        {
            emitHead(ss);
        }
        emitEntry(ss);
        ss << checkedBody.str();
        ss << "}\n";
        // Proven zero windows of $sp / $gp in this function: the run-time checks accept a zero value at these pcs only.
        for (const auto &[reg, lo, hi] : cg.m_ramFastZeroWindows)
        {
            ss << fmt::format("RAMFAST_ZERO_WINDOW({}u, 0x{:X}u, 0x{:X}u);\n", reg, lo, hi);
        }
        return ss.str();
    }
}
