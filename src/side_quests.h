#pragma once
// Side-quest markers (sq-markers-070, GitHub issue 11): which side quests are open now, from the game's own story flags
// and its scenario progress counter, read from guest RAM only (never written, no game code bound). Names come from the
// disc's own text at run time (item / arte names in TO7ROOT.CVM, title and place names in the game's tables in RAM); a
// quest whose name cannot be read is not shown. Japanese disc: same reader and table; the panel's Japanese font
// (overlay/noto_jp.h) has exactly the characters of these names.
//
// toa.ini [Game] SideQuestMarkers = off | missable (default) | all; PS2X_SIDEQUEST_MARKERS wins. The Port panel (F1) has
// the switch on its "Side quests" tab. Off: nothing here runs.
// Main thread only (the Port panel's tick), except install().
#include "area_goals.h"

#include <array>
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

    // main.cpp, before the game starts: the mode from PS2X_SIDEQUEST_MARKERS (toa.ini fills it).
    void install(PS2Runtime &runtime);
    [[nodiscard]] bool available(); // installed (the panel can draw this disc's names)
    [[nodiscard]] Mode mode();
    void setMode(Mode mode); // the panel's switch, live

    // Once per host frame (the panel's tick, main thread). Bounded: a few guest words and one 512-byte flag read
    // twice; the quest table is evaluated only when the progress counter, the flags, the titles or the map changed.
    void frame();

    // What the overlay shows now (empty title: nothing). `serial` changes with every new message.
    struct Message
    {
        std::string title, body;
        uint32_t serial = 0u;
        bool note = false;       // the note on entering a town (false: toast)
        bool lastChance = false; // the "Last chance" toast (its bar is orange)
    };
    [[nodiscard]] Message message();

    // The panel's list. Open: last chance first, then the ones that close later, then the ones in this town, then the rest.
    // Waiting: some parts are done, the next one opens later in the story. Done: all parts, or the rest can no longer be done.
    enum class View : uint8_t
    {
        Open,
        Waiting,
        Done,
    };
    struct Entry
    {
        enum class Status : uint8_t
        {
            LastChance, // closes at the next story event
            Missable,   // open, closes later in the story
            Here,       // stays open, in the town the player is in
            Open,       // stays open
            Waiting,
            Done,
            Over, // ended with a part missed
        } status = Status::Open;
        std::string name, place;
        uint8_t done = 0u, parts = 1u; // parts done, of how many
    };
    [[nodiscard]] std::vector<Entry> list(View view);
    // The reader's state for the panel when there is nothing to list ("no game loaded" / "no open quests").
    [[nodiscard]] bool inGame();
    // The player walks freely in a town, a dungeon or on the world map: no scene, talk, menu, fight or map load. In every
    // mode; reads the game's memory live, main thread.
    [[nodiscard]] bool walking();

    // The places of the open parts of the quests list() shows, for the marks on the world map: one entry per map id, last chance
    // first, then missable ones. Any thread. Fills `out` when it changed since `seen` (0: never asked); returns the
    // change counter (never 0).
    struct Place
    {
        uint16_t map = 0u;
        bool lastChance = false;
    };
    uint32_t openPlaces(std::vector<Place> &out, uint32_t seen);

    // How far the game is, and the parts of the quests list() shows that are open, for the marks on the small map
    // (area_goals.h). In every mode (off: no parts); reads the flags live, main thread. False: no game loaded.
    struct Steps
    {
        uint32_t progress = 0u;
        std::array<uint8_t, 0x201> flags{}; // the story flags, then a bit for each character in the party (area_goals::kParty)
        std::vector<area_goals::Part> parts;
        bool operator==(const Steps &) const = default;
    };
    [[nodiscard]] bool steps(Steps &out);

    // Where the story goes next, for the star on the world map: a row of the game's place tables (towns 0..20, dungeons
    // 100 + row), also when the place was not found yet. In every mode; reads the progress counter live, so on the game
    // thread only. upper / lower: the maps the place is on at this point of the story (both once there is one world).
    constexpr uint8_t kNoPlace = 255u;
    struct MainQuest
    {
        uint8_t row = kNoPlace;
        bool upper = false, lower = false;
    };
    [[nodiscard]] MainQuest mainQuestPlace();

    // Reader cost counters (G4): frames run, total ns, worst ns.
    struct Cost
    {
        uint64_t frames = 0u, totalNs = 0u, worstNs = 0u, evals = 0u, torn = 0u;
    };
    [[nodiscard]] Cost cost();
}
