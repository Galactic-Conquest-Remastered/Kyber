// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Unequips revoked star cards from the client's saved loadouts (ProfileOptions keys c<class>_as<slot>[_lss<set>]).

#pragma once

namespace Kyber
{
namespace StarCardLoadout
{
// Clears every revoked card from star card slots 0..2 of every class and loadout set once per settled change of the
// revoked set or local team; called every client frame, checks twice a second.
void Poll();
} // namespace StarCardLoadout
} // namespace Kyber
