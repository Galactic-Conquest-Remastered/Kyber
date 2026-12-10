// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Test switch GC_FAULT_LOOKUP_FAILS=<n>: the first n server lookups of a join fail as a missing server would.

#include <Misc/Diagnostics/JoinFaults.h>

#include <Base/Log.h>

#include <atomic>
#include <cstdlib>

namespace Kyber
{
namespace
{
// Failed lookups the environment asks for: GC_FAULT_LOOKUP_FAILS as a whole number, 0 when unset or not one.
int RequestedFailures()
{
    const char* value = std::getenv("GC_FAULT_LOOKUP_FAILS");
    if (value == nullptr)
    {
        return 0;
    }
    char* end = nullptr;
    const long count = std::strtol(value, &end, 10);
    return end != value && *end == '\0' && count > 0 && count < 100 ? static_cast<int>(count) : 0;
}

std::atomic<int> s_failed{0};
} // namespace

namespace JoinFaults
{
bool TakeLookupFailure()
{
    static const int requested = RequestedFailures();
    if (requested == 0)
    {
        return false;
    }
    const int failed = s_failed.fetch_add(1, std::memory_order_relaxed);
    if (failed >= requested)
    {
        return false;
    }
    KYBER_LOG(Warning, "[GCFault] failing server lookup " << (failed + 1) << " of " << requested << " (GC_FAULT_LOOKUP_FAILS)");
    return true;
}
} // namespace JoinFaults
} // namespace Kyber
