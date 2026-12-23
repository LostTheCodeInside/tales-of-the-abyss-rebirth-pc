#pragma once

class PS2Runtime;

// GitHub #23: in a scene that field60 holds at 30 (field60_rules.h kHold30), an NPC that stands still a few units
// short of its scripted walk target is put on the target, so the game's own arrival code ends the walk and the scene
// goes on. This frees a save state made after the walk got stuck. Default on; TOA_NPC_UNSTICK=0 = off.
// JP watches active scenes only. The extra map/story trigger is USA-specific.
namespace toa::npc_unstick
{
    void install(PS2Runtime &runtime);
}
