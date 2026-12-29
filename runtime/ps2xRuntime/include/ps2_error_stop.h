#pragma once
// A stop caused by an error inside the port (missing game function, exception on the game thread, ...), so that the
// program can end with an exit code other than 0. A stop someone asked for goes through PS2Runtime::requestStop alone.
class PS2Runtime;

namespace ps2x
{
    void stopOnError(PS2Runtime &runtime); // does not count once a stop was already asked for
    bool stoppedOnError();
}
