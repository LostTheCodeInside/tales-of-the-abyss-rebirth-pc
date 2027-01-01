#pragma once
// The mouse turns the world map's camera (GitHub issue 62), on foot and while the player can walk. toa.ini [Input]
// MouseCamera and MouseSpeed; the pointer is ps2_host_input's (takeMouseTurn).
class PS2Runtime;

namespace toa::world_camera
{
    void install();
}
