// Copyright Armchair Developers / Sean Kahler. Licensed under GPLv3.

// Per-player revoked unlock bits on the server (GC campaign locks), for hooks that enforce them.

#pragma once

#include <cstdint>
#include <vector>

namespace Kyber
{
class DataContainer;
class ServerPlayer;

// The player's revoked unlock bits in ascending order (empty when none were set).
std::vector<uint32_t> RevokedUnlockBits(const ServerPlayer* player);

// Drops the player's revoked set when they leave, so a later player at the same address starts clean.
void ForgetRevokedUnlocks(const ServerPlayer* player);

// True when the human player's revoked set holds this unlock bit.
bool IsUnlockBitRevoked(const ServerPlayer* player, uint32_t bit);

// The game's unlock bit index for an unlock asset (by instance guid), or -1.
int32_t UnlockBitIndex(const DataContainer* unlock);

// True when the unlock asset (by instance guid) maps to a bit the player has revoked.
bool IsUnlockAssetRevoked(const ServerPlayer* player, const DataContainer* unlock);
} // namespace Kyber
