// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// The round winner the game mode itself declares, read from the server's end-of-round entity.

#pragma once

namespace Kyber
{
namespace RoundOutcome
{
// No declaration seen this round.
constexpr int kUnknown = -1;
// The mode declared a draw.
constexpr int kDraw = 0;

// Forgets the last round's declaration; called when a level loads.
void Reset();

// This round's declaration: 1 or 2 for the winning team, kDraw for a draw, kUnknown when none was made.
int Current();
} // namespace RoundOutcome
} // namespace Kyber
