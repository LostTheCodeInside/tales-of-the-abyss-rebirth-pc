#pragma once
// The camp menu's item picture, as the EE side last saw it (texture upscaling "esrgan"): the guest picture object's
// update (fast_load.cpp) publishes whether a picture shows and the sprite's rect in the menu's 640x480 space, with the
// guest vsync tick; the native renderer reads it to know which draw is the picture. Host memory only, no guest writes.
#include <cstdint>
#include <mutex>

namespace toa::render
{
    struct ItemPicture
    {
        uint64_t tick = 0;       // guest vsync tick of the update
        bool active = false;     // a picture shows (object +0x104)
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0; // sprite rect, 640x480 menu space
    };

    // The last kItemPictureHistory updates: the renderer draws a field some time after the EE side updated it (the GS
    // queue, a slow device), so it looks up the update of the draw's own field rather than the newest one.
    constexpr size_t kItemPictureHistory = 128;
    struct ItemPictureHistory
    {
        std::mutex mutex;
        ItemPicture ring[kItemPictureHistory];
        size_t next = 0;
        uint64_t updates = 0, active = 0; // every update / with a picture showing (exit line)
    };
    inline ItemPictureHistory &itemPictureHistory()
    {
        static ItemPictureHistory h;
        return h;
    }
    inline void publishItemPicture(const ItemPicture &p)
    {
        ItemPictureHistory &h = itemPictureHistory();
        std::lock_guard<std::mutex> lock(h.mutex);
        ++h.updates;
        h.active += p.active ? 1u : 0u;
        const size_t last = (h.next + kItemPictureHistory - 1) % kItemPictureHistory;
        if (h.next && h.ring[last].tick == p.tick)
            h.ring[last] = p; // a second update in the same field: the later one counts
        else
            h.ring[h.next++ % kItemPictureHistory] = p;
    }
    // The update of field `tick`, else of field tick - 1 (the draw shows the next field); none (tick 0, inactive) if
    // neither is held.
    inline ItemPicture itemPictureAt(uint64_t tick)
    {
        ItemPictureHistory &h = itemPictureHistory();
        std::lock_guard<std::mutex> lock(h.mutex);
        ItemPicture best;
        const size_t n = h.next < kItemPictureHistory ? h.next : kItemPictureHistory;
        for (size_t i = 0; i < n; ++i)
        {
            const ItemPicture &e = h.ring[i];
            if (e.tick != 0 && (e.tick == tick || e.tick + 1u == tick) && e.tick >= best.tick)
                best = e;
        }
        return best;
    }
    struct ItemPictureCounts
    {
        uint64_t updates = 0, active = 0;
    };
    inline ItemPictureCounts itemPictureCounts()
    {
        ItemPictureHistory &h = itemPictureHistory();
        std::lock_guard<std::mutex> lock(h.mutex);
        return {h.updates, h.active};
    }
}
