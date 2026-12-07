// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Crash research: names the listener that is freed while still listed (crash 0x14083BFF9).

#pragma once

namespace Kyber
{
namespace ListenerWatch
{
// With GC_LISTENER_WATCH=1, hooks the game's listener notify function (0x14083BF70). Each call remembers the live
// listeners on the owner's three lists; a listener whose vtable or called slot is outside every module is logged once
// as DEAD, with what it was (vtable, owner, fields) when last seen alive.
void Install();
} // namespace ListenerWatch
} // namespace Kyber
