// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Test probe: logs the GC limits this client applied (star levels, revoked unlocks, reinforcement counts) as one line.

#pragma once

namespace Kyber
{
namespace LimitsDump
{
// With GC_LIMITS_DUMP=1, registers the console command Kyber.GcLimitsDump, which logs "[GCLimits] <json>".
void Install();
} // namespace LimitsDump
} // namespace Kyber
