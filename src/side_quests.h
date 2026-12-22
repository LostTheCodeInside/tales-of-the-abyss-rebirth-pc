#pragma once
// Side-quest markers (sq-markers-070, GitHub issue 11): which side quests are open now, from the game's own story flags
// and its scenario progress counter, read from guest RAM only (never written, no game code bound). Names come from the
// disc's own text at run time (item / arte names in TO7ROOT.CVM, title and place names in the game's tables in RAM); a
// quest whose name cannot be read is not shown. USA disc only (the Japanese build keeps it off).
//
// toa.ini [Game] SideQuestMarkers = off | missable (default) | all; PS2X_SIDEQUEST_MARKERS wins. The Port panel (F1) has
// the switch on its "Side quests" tab. Off: nothing here runs.
// Main thread only (the Port panel's tick), except install().
#include <cstdint>
#include <string>
#include <vector>

class PS2Runtime;

namespace toa::side_quests
{
    enum class Mode : uint8_t
    {
        Off,
        Missable, // quests that can be missed
        All,      // also the ones that stay open
    };
    [[nodiscard]] const char *modeValue(Mode mode); // toa.ini value: off | missable | all

    // main.cpp, before the game starts: the mode from PS2X_SIDEQUEST_MARKERS (toa.ini fills it). No-op in the
    // Japanese build.
    void install(PS2Runtime &runtime);
    [[nodiscard]] bool available(); // installed (USA build)
    [[nodiscard]] Mode mode();
    void setMode(Mode mode); // the panel's switch, live

    // Once per host frame (the panel's tick, main thread). Bounded: a few guest words and one 512-byte flag read
    // twice; the quest table is evaluated only when the progress counter, the flags or the map changed.
    void frame();

    // What the overlay shows now (empty title: nothing). `serial` changes with every new message.
    struct Message
    {
        std::string title, body;
        uint32_t serial = 0u;
        bool note = false;       // area-entry note (false: toast)
        bool lastChance = false; // the "Last chance" toast (its bar is orange)
    };
    [[nodiscard]] Message message();

    // The panel's list: last chance first, then open missable quests, then open ones that stay open, then those done in
    // the current window.
    struct Entry
    {
        enum class Status : uint8_t
        {
            Open,       // stays open
            LastChance, // closes at the next story event
            Missable,   // open, closes later in the story
            Done,
        } status = Status::Open;
        std::string name, place;
        bool missable = false;
    };
    [[nodiscard]] std::vector<Entry> list();
    // The reader's state for the panel when there is nothing to list ("no game loaded" / "no open quests").
    [[nodiscard]] bool inGame();

    // Reader cost counters (G4): frames run, total ns, worst ns.
    struct Cost
    {
        uint64_t frames = 0u, totalNs = 0u, worstNs = 0u, evals = 0u, torn = 0u;
    };
    [[nodiscard]] Cost cost();
}
