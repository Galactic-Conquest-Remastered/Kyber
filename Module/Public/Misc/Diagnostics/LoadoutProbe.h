// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Research probe: finds the client's star card loadout store (ProfileOptions keys c<class>_as<N>) and the code around it.

#pragma once

namespace Kyber
{
namespace LoadoutProbe
{
// With GC_LOADOUT_PROBE=1, dumps the decrypted exe image once and logs heap copies of the Assault slot keys; no-op otherwise.
void Poll();
} // namespace LoadoutProbe
} // namespace Kyber
