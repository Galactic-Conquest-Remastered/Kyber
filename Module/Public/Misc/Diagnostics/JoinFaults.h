// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Test switch: makes this game's next server lookups fail so the app's join retry can be tested against a real game.

#pragma once

namespace Kyber
{
namespace JoinFaults
{
// True when GC_FAULT_LOOKUP_FAILS=<n> asks for another failed lookup (the first n of this process); logs each one.
bool TakeLookupFailure();
} // namespace JoinFaults
} // namespace Kyber
