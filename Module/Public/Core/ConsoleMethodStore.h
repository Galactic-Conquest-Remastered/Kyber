// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

#pragma once

// Process-lifetime copies of console method arrays for ConsoleRegistry::registerConsoleMethods.
//
// The engine keeps the caller's ConsoleMethod* in its global method table and never removes it. The server's settings
// (AutoPlayers and others) register arrays and group names that die with the server, so after a join tears the local
// server down, the next console command walks freed records and crashes (exe 0x145446C80). Registering stable copies
// keeps every table entry valid.

#include <Core/Console.h>

namespace Kyber
{
namespace ConsoleMethodStore
{
// Copy of `methods` and `groupName` that lives until exit; the same group, names and handlers reuse one copy.
// `persistentGroup` receives the copied group name. Returns `methods` unchanged when there is nothing to copy.
ConsoleMethod* Persist(const char* groupName, const ConsoleMethod* methods, int count, const char** persistentGroup);
} // namespace ConsoleMethodStore
} // namespace Kyber
