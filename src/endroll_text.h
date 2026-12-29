#pragma once

class PS2Runtime;

// The staff roll's text always ends with a line end: the game reads past one that does not, and stops after the ending.
namespace toa::endroll_text
{
    void install(PS2Runtime &runtime);
}
