// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Native "cur/total" reinforcement badge on each spawn-screen card.

#pragma once

namespace Kyber
{
class DataContainer;

namespace SpawnCardBadge
{
/** Adds the badge plate and text to a spawn card's element layer the first time that layer data is created. Cheap no-op for other types. */
void PatchBeforeCreate(const char* typeName, DataContainer* data);
} // namespace SpawnCardBadge
} // namespace Kyber
