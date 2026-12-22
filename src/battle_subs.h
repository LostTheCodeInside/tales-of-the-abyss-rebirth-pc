#pragma once

class PS2Runtime;

// Subtitles for battle voices that the game has no text for (GitHub issues 11 and 15): victory talks and Mystic Arte
// lines, shown in the game's own battle caption window. On by default; PS2X_BATTLE_SUBS=0 (toa.ini [Game]
// BattleSubtitles=0) turns it off. Without a text nothing is bound. USA only (battle_subs_jp.cpp: no-op install).
namespace toa::battle_subs
{
    void install(PS2Runtime &runtime);
}
