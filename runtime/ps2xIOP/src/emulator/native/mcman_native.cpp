// mcman (base 0x1cb00 in Tales of the Abyss): the two leaf functions that take 20.6% of all IOP instructions while
// the game saves to the memory card (build/pc-runs/saveprof-1110/m4: 0x20ac4 13.6%, 10932 calls of 1726
// instructions; 0x1cfa4 7.0%, 18683 calls of 516). Both are functions: each routine does what the guest code does up
// to the return to ra, the same final registers and stores and the interpreter's instruction count. They only read
// RAM (the chunk, mcman's own table) and store 3 bytes, so a call whose buffers are not plain RAM is declined.
#include "mcman_native.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"

namespace ps2x::iop::detail
{
    namespace
    {
        enum : uint32_t
        {
            AT = 1,
            V0 = 2,
            V1 = 3,
            A0 = 4,
            A1 = 5,
            A2 = 6,
            A3 = 7,
            T0 = 8,
            RA = 31,
        };

        // Whether [address, address + size) is plain RAM (the interpreter goes to hardware or a mirror otherwise).
        bool inRam(uint32_t address, uint32_t size)
        {
            const uint64_t physical = IopMemory::physicalAddress(address);
            return physical < IopMemory::RamSize && physical + size <= IopMemory::RamSize;
        }

        uint8_t loadByte(const uint8_t *ram, uint32_t address)
        {
            return ram[IopMemory::physicalAddress(address)];
        }

        void storeByte(IopNativeCall &call, uint32_t address, uint32_t value)
        {
            call.memory.mutableRam()[IopMemory::physicalAddress(address)] = static_cast<uint8_t>(value);
            call.memory.markWritten(address, 1u);
        }
    }

    // 0x20ac4 (a0 = 128-byte chunk, a1 = 3-byte result): for each byte i, c = table[byte] (mcman's 256-byte table,
    // lui at + lbu offset(at): 0x301ec here); a2 ^= c, and when c & 0x80: a3 ^= ~i, t0 ^= i. Then
    // a1[0] = ~a2 & 0x77, a1[1] = ~a3 & 0x7f, a1[2] = ~t0 & 0x7f. Per byte 13 instructions, 3 more when c & 0x80; 4
    // before the loop, 9 after (the jr's delay slot is the last store).
    bool mcmanEcc128(IopNativeCall &call)
    {
        IopCpuState &cpu = call.cpu;
        auto &r = cpu.gpr;
        const uint32_t entry = cpu.pc;
        const uint32_t chunk = r[A0], out = r[A1];
        if (!inRam(chunk, 128u) || !inRam(out, 3u) || !inRam(entry, kMcmanEcc128Bytes))
            return false;
        const uint8_t *ram = call.memory.mutableRam().data();
        // The table address the code builds (the binding hash covers these two words as loaded).
        const uint32_t lui = call.memory.read32(entry + 0x14u);  // lui at, hi
        const uint32_t lbu = call.memory.read32(entry + 0x1Cu);  // lbu v0, lo(at)
        const uint32_t high = (lui & 0xFFFFu) << 16u;
        const uint32_t offset = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(lbu & 0xFFFFu)));
        if (!inRam(high + offset, 256u))
            return false;
        uint32_t a2 = 0u, a3 = 0u, t0 = 0u, at = 0u;
        uint64_t count = 4u + 128u * 13u + 9u;
        for (uint32_t i = 0u; i < 128u; ++i)
        {
            const uint32_t byte = loadByte(ram, chunk + i);
            at = high + byte;
            const uint32_t c = loadByte(ram, at + offset);
            a2 ^= c;
            if ((c & 0x80u) != 0u)
            {
                a3 ^= ~i;
                t0 ^= i;
                count += 3u;
            }
        }
        storeByte(call, out + 0u, ~a2 & 0x77u);
        storeByte(call, out + 1u, ~a3 & 0x7Fu);
        storeByte(call, out + 2u, ~t0 & 0x7Fu);
        r[AT] = at;
        r[V0] = ~t0 & 0x7Fu;
        r[V1] = 128u;
        r[A0] = chunk + 128u;
        r[A2] = a2;
        r[A3] = a3;
        r[T0] = t0;
        cpu.pc = r[RA];
        call.instructions = count;
        return true;
    }

    // 0x1cfa4 (a0 = buffer, a1 = length): v0 = the XOR of the a1 bytes. 5 instructions with a1 = 0; otherwise 4, then
    // 5 per byte, then 2. Leaves a0 past the buffer, a1 = v1 = -1 (0 and -1 for an empty buffer), a2 = the sum.
    bool mcmanXorSum(IopNativeCall &call)
    {
        IopCpuState &cpu = call.cpu;
        auto &r = cpu.gpr;
        const uint32_t buffer = r[A0], length = r[A1];
        if (length > IopMemory::RamSize || (length != 0u && !inRam(buffer, length)))
            return false;
        const uint8_t *ram = call.memory.mutableRam().data();
        uint32_t sum = 0u;
        for (uint32_t i = 0u; i < length; ++i)
            sum ^= loadByte(ram, buffer + i);
        r[V0] = sum & 0xFFu;
        r[V1] = 0xFFFFFFFFu;
        r[A2] = sum;
        if (length != 0u)
        {
            r[A0] = buffer + length;
            r[A1] = 0xFFFFFFFFu;
        }
        cpu.pc = r[RA];
        call.instructions = length == 0u ? 5u : 6u + 5ull * length;
        return true;
    }
}
