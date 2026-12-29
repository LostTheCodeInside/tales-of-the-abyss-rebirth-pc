#pragma once
// sharpentry-1226 (PS2X_NATIVE_TEX_ENTRY, on by default, "0" = off): the upscaled copies are there from the first visible picture of an area.
// "1": a copy is known by its texture's content too: the game puts the same texture at another address, or comes back to it, and the copy
// is bound in that draw. "2": more texels a field to the worker and to the card while the picture is black. "3": while it is black
// a texture is asked for at the end of the picture that filled it, not in a later one. "4": two more worker threads while it is black, and
// the disk store opened at the start. Any of the digits together; "all" or "1234": all of them.
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace toa::render
{
    enum : uint32_t { kTexEntryShare = 1u, kTexEntryLimits = 2u, kTexEntryAsk = 4u, kTexEntryWorkers = 8u };
    inline uint32_t parseTexEntry(const char *v)
    {
        if (!v || !*v || std::strcmp(v, "all") == 0)
            return 15u;
        uint32_t on = 0;
        for (; *v; ++v)
            on |= *v >= '1' && *v <= '4' ? 1u << (*v - '1') : 0u;
        return on;
    }
    inline uint32_t texEntry()
    {
        static const uint32_t on = parseTexEntry(std::getenv("PS2X_NATIVE_TEX_ENTRY"));
        return on;
    }

    // The copies by content. A copy lives while a slot holds it or it is listed under its key; one that no slot holds (idle) waits listed
    // for its texture to come back, and goes first. `retired` gets every texture let go (kept draws may still read it). Render thread only.
    template <class T> class TexShare
    {
    public:
        struct Copy
        {
            std::shared_ptr<T> texture;
            uint64_t key = 0, used = 0; // used: when its last slot let go
            size_t bytes = 0;
            uint32_t slots = 0;
            uint16_t word = 0; // CachedTexture::upWrap
            uint8_t levels = 1;
            bool listed = true;
        };
        using Ref = std::shared_ptr<Copy>;
        using Retired = std::vector<std::shared_ptr<T>>;

        static uint64_t key(uint64_t content, uint8_t wrap) { return (content ^ wrap) * 0x9E3779B97F4A7C15ull; }
        Ref find(uint64_t key) const
        {
            const auto it = m_copies.find(key);
            return it == m_copies.end() ? nullptr : it->second;
        }
        // The new copy takes the key's place (idle until held); returns the bytes the one before let go (0: slots still hold it, or none).
        size_t add(const Ref &c, Retired &retired)
        {
            size_t freed = 0;
            if (const auto it = m_copies.find(c->key); it != m_copies.end())
                freed = unlist(it, retired);
            c->listed = true;
            m_idle += c->bytes;
            m_copies.emplace(c->key, c);
            return freed;
        }
        void hold(const Ref &c) { m_idle -= c->slots++ == 0u && c->listed ? c->bytes : 0u; }
        // A slot lets go of its copy: the bytes freed (0: another slot holds it, or it stays listed).
        size_t drop(Ref &held, uint64_t now, Retired &retired)
        {
            const Ref c = std::move(held);
            held.reset();
            c->used = now;
            if (--c->slots != 0u)
                return 0u;
            if (c->listed)
            {
                m_idle += c->bytes;
                return 0u;
            }
            retired.push_back(std::move(c->texture));
            return c->bytes;
        }
        // The idle copy let go longest ago; the bytes freed (0: none idle).
        size_t evictIdle(Retired &retired)
        {
            auto oldest = m_copies.end();
            for (auto it = m_copies.begin(); it != m_copies.end(); ++it)
                if (it->second->slots == 0u && (oldest == m_copies.end() || it->second->used < oldest->second->used))
                    oldest = it;
            return oldest == m_copies.end() ? 0u : unlist(oldest, retired);
        }
        size_t trim(size_t idleCap, Retired &retired)
        {
            size_t freed = 0;
            while (m_idle > idleCap)
            {
                const size_t f = evictIdle(retired);
                if (!f)
                    break;
                freed += f;
            }
            return freed;
        }
        // With every slot gone already.
        void clear()
        {
            m_copies.clear();
            m_idle = 0;
        }
        size_t idle() const { return m_idle; }
        size_t size() const { return m_copies.size(); }

    private:
        using Map = std::unordered_map<uint64_t, Ref>;
        size_t unlist(typename Map::iterator it, Retired &retired)
        {
            const Ref c = it->second;
            m_copies.erase(it);
            c->listed = false;
            if (c->slots != 0u)
                return 0u;
            m_idle -= c->bytes;
            retired.push_back(std::move(c->texture));
            return c->bytes;
        }
        Map m_copies;
        size_t m_idle = 0;
    };
    // The picture is black, or was within the last fields, and the cures fill the card meanwhile: written by the renderer at a field's end, read by the
    // frame-rate wrapper. Always false with PS2X_NATIVE_TEX_ENTRY=0.
    inline std::atomic<bool> &entryBlackNow()
    {
        static std::atomic<bool> value{false};
        return value;
    }
    // GS thread time of a real frame as the hold of the in-betweens counts it: up at once, down by a sixteenth. The slow fields of a black picture say
    // nothing about the area behind it and would crowd its in-betweens for 0.4 s: while `black` only the last frame counts.
    inline double paceFrameCost(double mean, double ms, bool black)
    {
        return black || mean < 0.0 || ms > mean ? ms : mean + (ms - mean) / 16.0;
    }
}
