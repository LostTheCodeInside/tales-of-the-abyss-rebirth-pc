#include "skip_intro.h"

#include "runtime/ps2_input_options.h"
#include "ps2_runtime.h"
#include "ps2x/iop/toasave.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string_view>
#include <vector>

// SkipIntro: the boot logos and the opening movie skipped for the player (Decision A3 + B2, boot-time note 11-11).
// The game skips both itself when START is pressed: a logo (mode 0000) ends early, the movie (mode 8005) stops and
// the title menu (8001) comes up. This presses START through the pad, so the game takes its own path; nothing in its
// state is written. The mode is the u16 at +0x3AC of the system object (*0x5D7808): None -> 0000 logos and the
// boot card check -> 8005 movie -> 8001 title. The presses stop for good at the first other mode, so the title menu,
// the attract movie after an idle title and everything later are untouched. The movie is skipped only when the
// card holds a save of the game (a BASLUS-21386_TOA_nnn directory); without one, a new player sees it. A card that is
// missing, unformatted or turned off (PS2X_MEMCARD=0) gets no presses at all, so the game's card warnings at boot
// stay on screen until the player answers them.
// The first logo (stage 0 of the logo callback sub_00117AB0) takes no START: it holds 180 fields once faded in. With
// SkipIntro on, its hold is ended when the fade-in is complete (the hold's start field moved back), so it fades out at
// once; the other stages are left to the presses.
void sub_00117AB0_0x117ab0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

namespace toa::skip_intro
{
namespace
{
    constexpr uint32_t kRamSize = 32u << 20;
    constexpr uint32_t kSystemPtr = 0x5D7808u;  // the system object
    constexpr uint32_t kModeOffset = 0x3ACu;    // its mode word
    constexpr uint16_t kModeLogos = 0x0000u;
    constexpr uint16_t kModeMovie = 0x8005u;
    constexpr uint16_t kStart = 1u << 3u;        // PadButton::Start
    constexpr uint64_t kPeriod = 16u;            // fields: press START 4 fields of every 16 (a new press each time)
    constexpr uint64_t kHold = 4u;

    const uint8_t *g_rdram = nullptr;
    bool g_skipMovie = false;
    std::atomic<bool> g_done{false};
    std::atomic<uint16_t> g_lastMode{0xFFFFu};

    uint32_t read32(uint32_t address)
    {
        uint32_t value = 0u;
        std::memcpy(&value, g_rdram + address, sizeof(value)); // aligned word the EE writes whole; read only
        return value;
    }

    // ---- the card in slot 1: raw 8 MB image with ECC, 528-byte pages (VirtualMemoryCard's layout) ----
    constexpr uint32_t kPage = 512u, kRawPage = 528u, kPages = 0x4000u;
    constexpr uint32_t kClusterPages = 2u, kCluster = kPage * kClusterPages;
    constexpr uint32_t kClusters = kPages / kClusterPages;
    constexpr uint32_t kEntry = 512u;
    constexpr uint16_t kExists = 0x8000u, kDirectory = 0x20u;

    enum class Card { Unusable, Empty, Save };

    struct Image
    {
        std::vector<uint8_t> data;
        uint32_t u32(uint64_t offset) const
        {
            uint32_t v = 0u;
            if (offset + 4u <= data.size())
                std::memcpy(&v, data.data() + offset, 4u);
            return v;
        }
        // byte `offset` of (absolute) cluster c; out of range reads give 0
        uint32_t clusterU32(uint32_t c, uint32_t offset) const
        {
            if (c >= kClusters || offset + 4u > kCluster)
                return 0u;
            const uint32_t page = c * kClusterPages + offset / kPage;
            return u32(uint64_t{page} * kRawPage + offset % kPage);
        }
        const uint8_t *entry(uint32_t c, uint32_t index) const // index 0/1 of the 2 entries in a cluster
        {
            const uint64_t at = uint64_t{c * kClusterPages + index} * kRawPage;
            return c < kClusters && at + kEntry <= data.size() ? data.data() + at : nullptr;
        }
    };

    Card readCard(const std::filesystem::path &path)
    {
        Image card;
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return Card::Unusable;
        card.data.resize(uint64_t{kRawPage} * kPages);
        file.read(reinterpret_cast<char *>(card.data.data()), static_cast<std::streamsize>(card.data.size()));
        if (file.gcount() != static_cast<std::streamsize>(card.data.size()))
            return Card::Unusable;
        static constexpr std::string_view kMagic = "Sony PS2 Memory Card Format ";
        uint16_t pageSize = 0u, clusterPages = 0u;
        std::memcpy(&pageSize, card.data.data() + 0x28, 2u);
        std::memcpy(&clusterPages, card.data.data() + 0x2A, 2u);
        if (std::memcmp(card.data.data(), kMagic.data(), kMagic.size()) != 0 || pageSize != kPage ||
            clusterPages != kClusterPages)
            return Card::Unusable;
        const uint32_t alloc = card.u32(0x34), root = card.u32(0x3C);
        std::array<uint32_t, 32> ifc{};
        for (uint32_t i = 0; i < ifc.size(); ++i)
            ifc[i] = card.u32(0x50u + 4u * i);
        // next cluster of relative cluster c in the FAT (through the indirect FAT); 0xFFFFFFFF = end / broken
        const auto next = [&](uint32_t c) -> uint32_t
        {
            const uint32_t fatIndex = c / 256u;
            if (fatIndex / 256u >= ifc.size())
                return 0xFFFFFFFFu;
            const uint32_t fatCluster = card.clusterU32(ifc[fatIndex / 256u], (fatIndex % 256u) * 4u);
            const uint32_t value = card.clusterU32(fatCluster, (c % 256u) * 4u);
            return (value & 0x80000000u) && value != 0xFFFFFFFFu ? value & 0x7FFFFFFFu : 0xFFFFFFFFu;
        };
        uint32_t cluster = root, count = 0u;
        for (uint32_t index = 0, guard = 0; guard < kClusters; ++guard)
        {
            for (uint32_t half = 0; half < 2u; ++half, ++index)
            {
                const uint8_t *e = card.entry(alloc + cluster, half);
                if (!e)
                    return Card::Empty;
                if (index == 0u)
                    std::memcpy(&count, e + 4, 4u); // "." holds the number of entries
                if (index >= count)
                    return Card::Empty;
                uint16_t mode = 0u;
                std::memcpy(&mode, e, 2u);
                const std::string_view name(reinterpret_cast<const char *>(e + 0x40), strnlen(reinterpret_cast<const char *>(e + 0x40), 32u));
                static constexpr std::string_view kSave = "BASLUS-21386_TOA_";
                if ((mode & (kExists | kDirectory)) == (kExists | kDirectory) && name.size() > kSave.size() &&
                    name.substr(0, kSave.size()) == kSave && name[kSave.size()] >= '0' && name[kSave.size()] <= '9')
                    return Card::Save;
            }
            cluster = next(cluster);
            if (cluster == 0xFFFFFFFFu)
                return Card::Empty;
        }
        return Card::Empty;
    }

    uint16_t press(uint64_t fieldTick)
    {
        if (g_done.load(std::memory_order_relaxed))
            return 0u;
        const uint32_t system = read32(kSystemPtr) & 0x1FFFFFFFu;
        if (system == 0u || system > kRamSize - kModeOffset - 4u)
            return 0u;
        const uint16_t mode = static_cast<uint16_t>(read32(system + kModeOffset));
        if (g_lastMode.exchange(mode, std::memory_order_relaxed) != mode)
            std::fprintf(stderr, "[skip-intro] mode %04X at field %llu\n", mode, static_cast<unsigned long long>(fieldTick));
        if (mode != kModeLogos && !(mode == kModeMovie && g_skipMovie))
        {
            if (mode != kModeMovie) // the title or later: done for this run
                g_done.store(true, std::memory_order_relaxed);
            return 0u;
        }
        return fieldTick % kPeriod < kHold ? kStart : 0u;
    }

    // Logo callback: stage 0x5D7834, start field of the current step 0x5D7838, alpha float 0x5D783C; the field counter
    // is the word at *0x5D802C. A stage holds while alpha is 255 until field >= start + 0xB4.
    constexpr uint32_t kLogos = 0x117AB0u;
    constexpr uint32_t kLogoStage = 0x5D7834u, kLogoStart = 0x5D7838u, kLogoAlpha = 0x5D783Cu, kFieldPtr = 0x5D802Cu;
    constexpr uint32_t kLogoHold = 0xB4u;

    void logos(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kLogos && !g_done.load(std::memory_order_relaxed) && read32(kLogoStage) == 0u)
        {
            float alpha = 0.0f;
            const uint32_t bits = read32(kLogoAlpha);
            std::memcpy(&alpha, &bits, sizeof(alpha));
            const uint32_t counter = read32(kFieldPtr) & 0x1FFFFFFFu;
            if (alpha == 255.0f && counter != 0u && counter <= kRamSize - 4u)
            {
                const uint32_t field = read32(counter);
                if (field >= kLogoHold && read32(kLogoStart) > field - kLogoHold)
                {
                    const uint32_t start = field - kLogoHold;
                    std::memcpy(rdram + kLogoStart, &start, sizeof(start));
                    std::fprintf(stderr, "[skip-intro] first logo: hold ended at field %u\n", field);
                }
            }
        }
        sub_00117AB0_0x117ab0(rdram, ctx, runtime);
    }
}

    void install(PS2Runtime &runtime, const std::filesystem::path &card)
    {
        const char *value = std::getenv("PS2X_SKIP_INTRO");
        if (!value || std::string_view(value) != "1")
            return;
        const char *memcard = std::getenv("PS2X_MEMCARD");
        Card state = Card::Unusable;
        if (!(memcard && *memcard == '0'))
        {
            // PS2X_SAVE_FORMAT=toasave: card 1 is built from savedata/ (or imported from the card file once)
            std::error_code error;
            const std::filesystem::path folder = ps2x::toasave::folderFor(card.parent_path());
            if (!ps2x::toasave::enabled())
                state = readCard(card);
            else if (std::filesystem::exists(folder, error))
                state = ps2x::toasave::hasGameSave(folder) ? Card::Save : Card::Empty;
            else
                state = std::filesystem::exists(card, error) ? readCard(card) : Card::Empty;
            if (ps2x::toasave::enabled() && state == Card::Unusable)
                state = Card::Empty; // an unreadable card file is not imported: the game gets an empty card
        }
        if (state == Card::Unusable)
        {
            std::fprintf(stderr, "[skip-intro] off: no formatted card in slot 1 (%s)\n", card.string().c_str());
            return;
        }
        g_rdram = runtime.memory().getRDRAM();
        g_skipMovie = state == Card::Save;
        std::fprintf(stderr, "[skip-intro] on: logos%s\n", g_skipMovie ? ", movie (the card has a save)" : "; movie plays (no save on the card)");
        ps2_host_input::setButtonSource(&press);
        if (!runtime.replaceFunction(kLogos, &logos))
            std::fprintf(stderr, "[skip-intro] could not bind the logo callback: the first logo keeps its hold\n");
    }
}
