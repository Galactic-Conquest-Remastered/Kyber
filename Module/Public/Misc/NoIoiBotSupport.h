// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

#pragma once

namespace Kyber
{
class DataContainer;

namespace NoIoiBotSupport
{
/** Fills missing WSTeamData AutoPlayer* kit lists before native entity creation so bots spawn without IOI. */
void PatchEntityDataBeforeCreate(const char* typeName, DataContainer* data);
} // namespace NoIoiBotSupport
} // namespace Kyber
