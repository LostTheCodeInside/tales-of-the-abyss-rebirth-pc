#pragma once

#include <filesystem>

#include "autosave.h"
#include "ps2x/iop/toasave.h"

class PS2Runtime;

// The autosave's card write. The game's own save routine writes a real save
// into the reserved slot (kSlot, the last row of the Load list; the title menu's "Continue" loads it); src/autosave
// decides when.
namespace toa::autosave_card
{
    inline constexpr unsigned kSlot = ps2x::toasave::kAutosaveSlot; // 0-based card slot: No. 50, the last of the Load list

    // Registers the writer with toa::autosave (call once after loadELF, before the game runs). `memcards` = the
    // memcards folder (its savedata/ sibling holds the toasave files and the ownership note autosave.json).
    void install(PS2Runtime &runtime, const std::filesystem::path &memcards);

    // Before install(), at the start of toa: the reserved slot holds a save that is not our autosave (the player's own, or
    // one the launcher imported). Autosave never writes over it, so there is none while it is there. toasave format only.
    // install() found everything an autosave needs (its hooks, one file per save, saves in one step).
    bool available();
    bool slotHoldsOtherSave(const std::filesystem::path &memcards);
    // EE thread only (src/autosave's field hook): start the save now. See toa::autosave::Result.
    toa::autosave::Result requestForAutosave();
    // The write itself runs (any thread: a byte of guest RAM).
    bool writing();
    // The reserved slot holds our autosave (EE thread: title menu "Continue"). Hashes the slot's file: not per frame.
    bool hasAutosave();

    // "Continue" (EE thread, nothing else running): open the card, scan it and load the reserved slot; false: the
    // card manager is in use (ask again, or open the Load list). Then loadState() once per frame.
    bool startLoad();
    enum class Load { Running, Done, Failed };
    Load loadState();
    // A load that has not begun yet (the card manager never took it up) is dropped; false: it runs, wait for its end.
    bool cancelLoad();
}
