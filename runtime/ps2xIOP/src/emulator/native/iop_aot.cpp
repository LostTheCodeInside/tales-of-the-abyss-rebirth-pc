#include "iop_aot.h"

namespace ps2x::iop::detail::aot
{
    namespace
    {
        std::vector<const Module *> &registry()
        {
            static std::vector<const Module *> modules;
            return modules;
        }

        uint32_t fieldMask(uint8_t type)
        {
            switch (type)
            {
            case 2u: return 0xFFFFFFFFu;
            case 4u: return 0x03FFFFFFu;
            case 5u:
            case 6u: return 0x0000FFFFu;
            default: return 0u;
            }
        }

        // The field the loader writes for a relocation at load base `base`.
        uint32_t relocatedField(const Relocation &r, uint32_t base)
        {
            const uint32_t value = r.addend + base;
            switch (r.type)
            {
            case 2u: return value;
            case 4u: return (value >> 2u) & 0x03FFFFFFu;
            case 5u: return hi16(value);
            case 6u: return lo16(value);
            default: return 0u;
            }
        }
    }

    void registerModule(const Module &module)
    {
        registry().push_back(&module);
    }

    std::span<const Module *const> modules()
    {
        return registry();
    }

    uint64_t imageHash(std::span<const uint8_t> text, std::span<const Relocation> relocations)
    {
        std::vector<uint8_t> image(text.begin(), text.end());
        for (const Relocation &r : relocations)
        {
            if (uint64_t{r.offset} + 4u > image.size())
                continue;
            uint32_t word;
            std::memcpy(&word, image.data() + r.offset, 4u);
            word &= ~fieldMask(r.type);
            std::memcpy(image.data() + r.offset, &word, 4u);
        }
        uint64_t h = 0xcbf29ce484222325ull;
        for (const uint8_t b : image)
            h = (h ^ b) * 0x100000001b3ull;
        return h;
    }

    bool matches(const Module &module, std::span<const uint8_t> ram, uint32_t base)
    {
        if ((base & 3u) != 0u || uint64_t{base} + module.textSize > ram.size())
            return false;
        const std::span<const uint8_t> text = ram.subspan(base, module.textSize);
        const std::span<const Relocation> relocations(module.relocations, module.relocationCount);
        if (imageHash(text, relocations) != module.imageHash)
            return false;
        for (const Relocation &r : relocations)
        {
            uint32_t word;
            std::memcpy(&word, text.data() + r.offset, 4u);
            if ((word & fieldMask(r.type)) != relocatedField(r, base))
                return false;
        }
        return true;
    }

    void Runner::bind(const Module &module, uint32_t base)
    {
        Bound bound{&module, base, std::vector<int32_t>(module.textSize / 4u, -1)};
        for (size_t i = 0; i < module.functionCount; ++i)
            for (uint32_t off = module.functions[i].lo; off < module.functions[i].hi; off += 4u)
                bound.index[off / 4u] = static_cast<int32_t>(i);
        m_bound.push_back(std::move(bound));
    }

    bool Runner::owns(uint32_t pc) const noexcept
    {
        const uint32_t phys = IopMemory::physicalAddress(pc);
        const Bound *bound = find(phys);
        return bound && bound->index[(phys - bound->base) / 4u] >= 0;
    }

    uint64_t Runner::run(IopCpuState &cpu, IopMemory &memory, uint64_t &clock, uint64_t budget, bool &hardware,
                         void (*afterHardware)(void *), void *context)
    {
        Ctx c{cpu, memory};
        c.ram = memory.ram().data();
        (void)afterHardware; // the generated code leaves hardware accesses to the interpreter (ABI 3)
        (void)context;
        const uint64_t start = clock;
        c.now = clock;
        c.end = start + budget;
        cpu.exception = false;
        while (c.now < c.end && !cpu.branchPending && !cpu.pendingLoad)
        {
            const uint32_t phys = IopMemory::physicalAddress(cpu.pc);
            const Bound *bound = find(phys);
            if (!bound || (phys & 3u) != 0u)
                break;
            const int32_t index = bound->index[(phys - bound->base) / 4u];
            if (index < 0)
                break;
            c.base = bound->base;
            c.pcBase = (cpu.pc & 0xE0000000u) | bound->base;
            bound->module->functions[index].fn(c);
            if (cpu.exception)
                break;
        }
        hardware = false;
        clock = c.now;
        return clock - start;
    }

    std::vector<std::pair<const Module *, uint32_t>> Runner::bound() const
    {
        std::vector<std::pair<const Module *, uint32_t>> out;
        for (const Bound &b : m_bound)
            out.emplace_back(b.module, b.base);
        return out;
    }
}
