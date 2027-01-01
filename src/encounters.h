#pragma once
// Encounters off (option_rows.h: a row in the game's Config page): the enemies walking in towns and dungeons and on the world
// map start no battle when they touch the party. Story enemies with an event of their own and battles started by scripts stay.
class PS2Runtime;

namespace toa::encounters
{
    void install(PS2Runtime &runtime);
}
