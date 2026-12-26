#pragma once

#include <cstdint>
#include <string>

// WHEN the game saves by itself. The save is a real game save into a reserved card
// slot, written by the game's own save routine (src/autosave_card.cpp); this file only decides when and
// shows the save icon while it writes.
//
// When (map change): the current map changed (from one real map to another), and then the player has had control of the field or the world map for 3 s without a break: the game's own test sub_002165E0 on the current field
// object (no event, cutscene, dialogue, scripted walk), mode 6 or 9 (no battle, skit, minigame, menu scene, movie).
// When (event): an event cutscene or an event's battle starts. That save holds the game as it was right before the event
// (src/autosave_card.cpp keeps that state); it has no minimum gap.
// Map changes: at most one autosave per 2 minutes of play time; none right after a state load. It only reads guest memory.
// toa.ini [Game] Autosave = on (default) | off; TOA_AUTOSAVE (0 / off, 1 / on, log) wins.
namespace toa::autosave
{
    // The writer (src/autosave_card.cpp registers itself; EE thread only). request(): start a save now.
    enum class Result
    {
        Started,   // the game's card task writes it from now on
        Busy,      // a card job runs or the save / load menu is open: asked again on a later field
        NoCard,    // nothing to save to: this map change gives none
        SlotTaken, // the reserved slot holds a save of the player's: never overwritten
        Off,
    };
    struct Writer
    {
        Result (*request)() = nullptr;
        bool (*writing)() = nullptr; // the write is in progress (the save icon shows while true)
    };
    void setWriter(const Writer &writer);
    [[nodiscard]] bool writing(); // the registered writer is writing (false without one)

    // Reads the setting and registers the field hook (EE thread, once per field).
    void install(const std::string &setting);
    [[nodiscard]] bool enabled();
    // The panel's switch (sq-markers-070): off at once; on from the next change of real map (never mid-map).
    void setLive(bool on);
    [[nodiscard]] bool livePending(); // an "on" waits for that map change
    // The save icon while an autosave writes: toa.ini [Game] AutosaveIcon = 1 (default) | 0, TOA_AUTOSAVE_ICON wins; live from
    // the panel. It only hides the icon: the autosave goes on, and a state file's icon (F5) stays. Any thread.
    void setIcon(bool shown);

    // For the writer (EE thread). The player has control of the field or the world map at this moment; the last request
    // came to nothing because the moment had passed: ask again after the next stretch of free control.
    [[nodiscard]] bool playerHasControl(const uint8_t *rdram);
    void askAgain();
    // The writer saved the state before an event: a map change that still waits gives no save of its own after it.
    void eventSaved();
}
