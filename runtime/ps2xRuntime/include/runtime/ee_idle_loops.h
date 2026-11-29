#pragma once
// Idle loops of the game's own code (docs/findings/017-ee-idle-loops.md): loops that only wait for an event, seen at
// the generated code's checkpoints. PS2X_EE_IDLE=stats counts each wait (how long, why), =1 also advances the EE
// clock to the event the loop waits for instead of running it; on by default (=0 off).
class PS2Runtime;

namespace ps2x::ee_idle
{
    // Set once at start-up from PS2X_EE_IDLE; the checkpoint looks at it before calling atCheckpoint.
    extern const bool g_enabled;

    // From PS2Runtime::eeCheckpointDue's slow path, before the scheduler's checkpoint.
    void atCheckpoint(PS2Runtime &runtime) noexcept;
}
