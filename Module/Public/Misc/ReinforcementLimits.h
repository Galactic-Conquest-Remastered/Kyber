// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

#pragma once

// Client-side store of per-kit reinforcement counts fed by "GCR1|" admin chat lines.
// Entries are "kit:cur:start" counts, "kit:L" marks for unlock-mode kits not bought yet, and "kit:B<n>" bot pool counts.

#include <chrono>
#include <string>
#include <vector>

namespace Kyber
{
class ReinforcementLimits
{
public:
    struct Entry
    {
        std::string kit;
        int cur = 0;
        int start = 0;
        std::chrono::steady_clock::time_point updatedAt{};
        int bots = -1; // What the team's bots may still spawn from their own pool; -1 when no pool is shown.
    };

    // Spawn mode mark for a kit: count (no mark) or locked (unlock-mode kit not bought).
    enum class Mode
    {
        Count,
        Locked,
    };

    struct ModeMark
    {
        std::string kit;
        Mode mode = Mode::Count;
    };

    // Parses one GCR1 line and merges it into the store; false if the line is not a GCR1 line (pass it through).
    static bool ParseLine(const std::string& line);

    // Removes every stored kit.
    static void Clear();

    // Returns a copy of the store, sorted by kit name.
    static std::vector<Entry> Snapshot();

    // Returns a copy of the store in GCR1 parse order (first seen).
    static std::vector<Entry> SnapshotOrdered();

    // Returns every stored entry, stale or not; the store is cleared each client session.
    static std::vector<Entry> SnapshotAll();

    // Returns every unlock-mode mark (kits sent with "kit:L").
    static std::vector<ModeMark> SnapshotModes();

    // True when the store holds no kits (no allocation).
    static bool IsEmpty();

    // True when the kit is tracked and has cur == 0.
    static bool IsDepleted(const std::string& kit);

    // Copies the entry for a kit into out (exact name first, then GcCore::KitPathsMatch); false when the kit is unknown.
    static bool Find(const std::string& kit, Entry& out);

    // Monotonic counter incremented whenever stored kits or counts change.
    static uint64_t Generation();
};
} // namespace Kyber
