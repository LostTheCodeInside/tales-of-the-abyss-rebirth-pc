#pragma once
// When the tip card is up while a save loads (load_tips.h). Pure: no guest, no clock of its own; tested alone.
#include <cstdint>

namespace toa::load_tips
{
    // What the game's memory says in one host frame.
    struct Seen
    {
        uint32_t mode = 0u;  // g_Game + 0x3AC: low 12 bits 1 title, 2 Load list; 0x4000 our Continue (title_menu.cpp)
        uint32_t list = 0u;  // the Load list's state; kListLoaded: "loaded" is up; kListLeaves: the list closes
        uint32_t field = 0u; // the map's object, 0 while there is none
        uint32_t tick = 0u;  // the game's frame counter; it stands still while a map loads
        uint32_t loads = 0u; // save states loaded
        bool title = false;
        bool scene = false; // the game draws a map in this frame: its first picture follows
        bool operator==(const Seen &) const = default;
    };

    class Timing
    {
    public:
        enum class Kind : uint8_t
        {
            None,
            Continue,
            List,
        };
        static constexpr uint32_t kListLoaded = 6u, kListLeaves = 16u;
        static constexpr double kFadeIn = 0.25, kFadeOut = 0.12;
        static constexpr double kLongest = 60.0; // a load that never ends keeps no card up

        // One host frame at `now` (seconds); returns the card's opacity, 0..1. `ready`: the overlay can draw (the fade starts then).
        float step(const Seen &s, double now, bool ready = true)
        {
            const uint32_t mode = s.mode & 0xFFFu;
            const bool ours = (s.mode & 0x4000u) != 0u;
            const uint32_t before = list_; // leaving the list without a load comes from another state
            list_ = s.list;
            if (kind_ == Kind::None)
            {
                const Kind kind = mode != 2u || s.title || s.scene ? Kind::None
                                  : ours                                           ? Kind::Continue
                                  : s.list == kListLeaves && before == kListLoaded ? Kind::List
                                                                                   : Kind::None;
                if (kind == Kind::None)
                    return 0.0f;
                clear();
                kind_ = kind;
                begun_ = now;
                loads_ = s.loads;
            }
            const bool listBack = mode == 2u && (kind_ == Kind::Continue ? !ours : s.list != 0u && s.list != kListLeaves);
            if (s.scene || s.title || mode == 1u || listBack || s.loads != loads_ || now - begun_ > kLongest)
            {
                clear();
                return 0.0f;
            }
            if (s.field != 0u && s.field != field_)
                fieldTick_ = s.tick;
            field_ = s.field;
            if (!shown_)
            {
                // Once the game's frames go on with the map's object there, the card would only flash.
                if (!ready || (s.field != 0u && s.tick != fieldTick_))
                    return 0.0f;
                shown_ = true;
                shownAt_ = now;
            }
            if (!leaving_ && s.field != 0u && s.tick != fieldTick_)
            {
                leaving_ = true;
                leftAt_ = now;
            }
            const double in = (now - shownAt_) / kFadeIn;
            const double out = leaving_ ? 1.0 - (now - leftAt_) / kFadeOut : 1.0;
            const double a = (in < 1.0 ? in : 1.0) * (out > 0.0 ? out : 0.0);
            return static_cast<float>(a);
        }
        [[nodiscard]] Kind kind() const { return kind_; }
        [[nodiscard]] double begun() const { return begun_; } // when the load began, in step()'s seconds
        [[nodiscard]] bool shown() const { return shown_; }

    private:
        void clear()
        {
            const uint32_t list = list_;
            *this = Timing{};
            list_ = list;
        }

        Kind kind_ = Kind::None;
        bool shown_ = false, leaving_ = false;
        double begun_ = 0.0, shownAt_ = 0.0, leftAt_ = 0.0;
        uint32_t field_ = 0u, fieldTick_ = 0u, loads_ = 0u, list_ = 0u;
    };

    // One of the `count` tips that may show, not `last` when there is another; `random` is any number.
    template <class Usable>
    int pick(int count, int last, uint32_t random, Usable usable)
    {
        int left = 0;
        for (int i = 0; i < count; ++i)
            left += i != last && usable(i);
        if (left == 0)
            return last >= 0 && last < count && usable(last) ? last : -1;
        int n = static_cast<int>(random % static_cast<uint32_t>(left));
        for (int i = 0; i < count; ++i)
            if (i != last && usable(i) && n-- == 0)
                return i;
        return -1;
    }
}
