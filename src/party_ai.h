#pragma once
// The fighters the computer plays on the player's side (also the player's own on Auto) decide better on Unknown and Chaos.
//
// Only there; below Unknown nothing is read or changed. Enemies and fighters a human plays are never touched, and the
// Strategy settings, switched-off artes and orders of the player go first. What is done stands at the top of the .cpp.
// PS2X_PARTY_AI=0: off (for tests).
namespace toa::party_ai
{
    void install();
}
