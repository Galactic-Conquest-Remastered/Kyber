// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Fix for the game's listener crash 0x14083BFF9: drops one-way links to a node the game unregisters and then frees.

#pragma once

namespace Kyber
{
namespace StaleListenerFix
{
// Hooks the game's listener-node unregister (0x14083C1F0). The game removes an unregistered kind-3 node only from the
// lists its own +0x50 list names, but kind 0, 1 and 5 nodes hold one-way +0x50 links to it, so those links outlive the
// node and the next notify (0x14083BF70) calls into freed memory. After the unregister, the hook removes the node from
// every other node's +0x50 list.
void Install();
} // namespace StaleListenerFix
} // namespace Kyber
