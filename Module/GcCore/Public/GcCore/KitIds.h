// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Kit identifier matching: GCR1 asset paths against runtime kit names, settings ids, and spawn-card labels.

#pragma once

#include <string>

namespace Kyber::GcCore
{
// Text after the last '/' of a kit path (the whole text when there is none).
std::string KitShortName(const std::string& kit);

// True when two kit paths name the same asset: equal ignoring case, equal short names, or one short name ending
// the other (both at least 4 characters).
bool KitPathsMatch(const std::string& left, const std::string& right);

// Uppercase letters and digits of the last path segment, without a leading KITSPECIAL / KITHERO / KITVEHICLE / KIT.
std::string NormalizeKitId(const std::string& text);

// Drops a faction prefix (REBEL, IMPERIAL, CLONE, ...) from a normalized id when more than two characters remain.
std::string StripFactionPrefix(const std::string& normalized);

// True when two ids name the same unit after normalizing, also comparing with faction prefixes stripped.
bool KitIdsMatch(const std::string& left, const std::string& right);

// Lowercase form of NormalizeKitId.
std::string CompactKitTokens(const std::string& text);

// True when a settings id is a game rule (time of day, spawn waves, mode flags) rather than a spawn card.
bool IsNoiseSettingId(const std::string& token);
} // namespace Kyber::GcCore
