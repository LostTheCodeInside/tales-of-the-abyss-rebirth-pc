#pragma once

// The camera shake in battle at half its height. PS2X_SOFT_SHAKE (toa.ini [Game] SoftShake): 1 half (default), 0 as on the disc.
// Neither the launcher nor the F1 panel shows it.
namespace toa::battle_shake
{
    void install();
}
