#pragma once

#include <cstdint>
#include <span>

// Native versions of hot IOP guest code (docs/findings/009-iop-native.md): functions, or blocks such as a loop. The
// interpreter enters one when it reaches its first instruction: the routine does everything the guest code would
// until the function has returned or the block has reached its exit (registers, hi/lo, a load still in its delay
// slot, RAM, pc) and reports how many instructions the interpreter would have run, so the IOP clock moves the same
// way. A routine is bound only where the loaded code at its entry hashes to the value it was written for.
// PS2X_IOP_NATIVE=0 turns them all off; PS2X_IOP_NATIVE_VERIFY=<n> runs every n-th call through the interpreter as
// well and compares (iop_emulator.cpp, verifyNative).
namespace ps2x::iop::detail
{
    class IopMemory;
    struct IopCpuState;

    struct IopNativeCall
    {
        IopCpuState &cpu;   // at the entry: pc = the routine's address, no branch pending, no load pending
        IopMemory &memory;  // RAM only: a routine never touches hardware registers
        uint32_t base = 0u; // the module's base (entry - IopNativeRoutine::offset)
        uint64_t instructions = 0u; // set by the routine: the interpreter's instruction count for this call
    };

    struct IopNativeRoutine
    {
        const char *name;      // short description, for logs
        const char *module;    // IOPMOD name of the module it belongs to (informational: binding is by hash)
        uint32_t offset;       // entry, from the module's base
        uint32_t exitOffset;   // a block ends when the pc reaches base + exitOffset with no branch pending (the routine
                               // sets pc there, in the entry's segment); 0: a function, which ends at the return to ra
        uint32_t codeBytes;    // guest code from the entry covered by the hash
        uint64_t codeHash;     // iopNativeCodeHash of those bytes as loaded (relocated)
        bool (*run)(IopNativeCall &call); // false: not handled here, the interpreter runs the function instead
    };

    [[nodiscard]] std::span<const IopNativeRoutine> iopNativeRoutines();
    [[nodiscard]] uint64_t iopNativeCodeHash(std::span<const uint8_t> bytes);
}
