// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

#include <Misc/ReinforcementLimits.h>

#include <Base/Log.h>
#include <GcCore/KitIds.h>
#include <GcCore/Wire.h>
#include <Misc/ReinforcementText.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>

namespace Kyber
{
namespace
{
constexpr auto kStaleAfter = std::chrono::seconds(90);

std::mutex s_mutex;
std::map<std::string, ReinforcementLimits::Entry> s_store;
std::vector<std::string> s_order; // First-seen GCR1 kit order.
std::map<std::string, ReinforcementLimits::Mode> s_modes; // Unlock-mode marks by kit.
std::atomic<uint64_t> s_generation{ 0 };

// True when the entry was refreshed recently enough to trust.
bool IsFresh(const ReinforcementLimits::Entry& entry)
{
    if (entry.updatedAt.time_since_epoch().count() == 0)
    {
        return false;
    }
    return std::chrono::steady_clock::now() - entry.updatedAt <= kStaleAfter;
}
} // namespace

// Parses GCR1 admin chat and merges counts keyed by kit name.
bool ReinforcementLimits::ParseLine(const std::string& line)
{
    std::optional<GcCore::ReinforcementLine> parsed = GcCore::ParseReinforcementLine(line);
    if (!parsed)
    {
        return false;
    }

    KYBER_LOG(Debug, "[ReinforcementLimits] GCR1 line parsed, entries=" << parsed->counts.size() << " marks=" << parsed->lockMarks.size()
                                                                       << " first=" << (parsed->counts.empty() ? std::string() : parsed->counts.front().kit));
    const auto now = std::chrono::steady_clock::now();
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        for (const GcCore::ReinforcementCount& count : parsed->counts)
        {
            const Entry entry{ count.kit, count.cur, count.start, now };
            auto it = s_store.find(entry.kit);
            if (it == s_store.end())
            {
                s_order.push_back(entry.kit);
                s_store[entry.kit] = entry;
                changed = true;
            }
            else
            {
                if (it->second.cur != entry.cur || it->second.start != entry.start)
                {
                    changed = true;
                }
                const int bots = it->second.bots;
                it->second = entry;
                it->second.bots = bots;
            }
        }
        for (const GcCore::ReinforcementBotCount& bots : parsed->botCounts)
        {
            auto it = s_store.find(bots.kit);
            if (it != s_store.end() && it->second.bots != bots.bots)
            {
                it->second.bots = bots.bots;
                changed = true;
            }
        }
        for (const GcCore::ReinforcementLockMark& mark : parsed->lockMarks)
        {
            auto it = s_modes.find(mark.kit);
            if (it == s_modes.end() || it->second != Mode::Locked)
            {
                s_modes[mark.kit] = Mode::Locked;
                changed = true;
            }
        }
        if (changed)
        {
            s_generation.fetch_add(1, std::memory_order_release);
        }
    }
    if (changed && ReinforcementText::LabelHooksEnabled())
    {
        ReinforcementText::InvalidatePending();
        ReinforcementText::ResolvePending();
    }
    return true;
}

// Drops every cached kit count (new online session).
void ReinforcementLimits::Clear()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_store.empty() || !s_order.empty() || !s_modes.empty())
    {
        s_store.clear();
        s_order.clear();
        s_modes.clear();
        s_generation.fetch_add(1, std::memory_order_release);
    }
}

// Returns every unlock-mode mark.
std::vector<ReinforcementLimits::ModeMark> ReinforcementLimits::SnapshotModes()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    std::vector<ModeMark> out;
    out.reserve(s_modes.size());
    for (const auto& [kit, mode] : s_modes)
    {
        out.push_back(ModeMark{ kit, mode });
    }
    return out;
}

// True when no kit is stored (stale entries count as stored).
bool ReinforcementLimits::IsEmpty()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_store.empty();
}

uint64_t ReinforcementLimits::Generation()
{
    return s_generation.load(std::memory_order_acquire);
}

// Returns fresh entries sorted by kit for overlay drawing.
std::vector<ReinforcementLimits::Entry> ReinforcementLimits::Snapshot()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    std::vector<Entry> out;
    out.reserve(s_store.size());
    for (const auto& [kit, entry] : s_store)
    {
        if (IsFresh(entry))
        {
            out.push_back(entry);
        }
    }
    std::sort(out.begin(), out.end(), [](const Entry& left, const Entry& right) { return left.kit < right.kit; });
    return out;
}

// Returns fresh entries in the order the first GCR1 line named each kit.
std::vector<ReinforcementLimits::Entry> ReinforcementLimits::SnapshotOrdered()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    std::vector<Entry> out;
    out.reserve(s_order.size());
    for (const std::string& kit : s_order)
    {
        auto it = s_store.find(kit);
        if (it != s_store.end() && IsFresh(it->second))
        {
            out.push_back(it->second);
        }
    }
    return out;
}

// Returns every stored entry regardless of age.
std::vector<ReinforcementLimits::Entry> ReinforcementLimits::SnapshotAll()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    std::vector<Entry> out;
    out.reserve(s_store.size());
    for (const auto& [kit, entry] : s_store)
    {
        out.push_back(entry);
    }
    return out;
}

// True when the kit is tracked, fresh, and exhausted.
bool ReinforcementLimits::IsDepleted(const std::string& kit)
{
    Entry entry;
    return Find(kit, entry) && entry.cur == 0;
}

// Copies a fresh entry for one kit when it exists.
bool ReinforcementLimits::Find(const std::string& kit, Entry& out)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    auto it = s_store.find(kit);
    if (it != s_store.end() && IsFresh(it->second))
    {
        out = it->second;
        return true;
    }
    for (const auto& [stored, entry] : s_store)
    {
        if (IsFresh(entry) && GcCore::KitPathsMatch(stored, kit))
        {
            out = entry;
            return true;
        }
    }
    return false;
}
} // namespace Kyber
