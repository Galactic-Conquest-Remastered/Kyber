// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Fix for the game's listener crash 0x14083BFF9: removes a just-unregistered node from other nodes' one-way +0x50 lists.

#include <Misc/StaleListenerFix.h>

#include <Base/Log.h>
#include <Hook/HookManager.h>

#include <windows.h>

#include <cstdint>

namespace Kyber
{
namespace
{
// Listener manager: unregister(manager, node). It holds the manager's CRITICAL_SECTION (at manager + 0x20) while it
// edits node links.
constexpr uintptr_t kUnregisterOffset = 0x14083C1F0;
// Game helper that removes `node` from `other`'s +0x50 list (swap with last), a no-op when it is not there.
constexpr uintptr_t kRemoveLinkOffset = 0x14083F6B0;

constexpr uintptr_t kManagerNodesBegin = 0x0;
constexpr uintptr_t kManagerNodesEnd = 0x8;
constexpr uintptr_t kManagerLock = 0x20;
constexpr uintptr_t kNodeLinksEnd = 0x58;
constexpr uintptr_t kNodeKind = 0x88;
// Only kind-3 nodes get one-way links from other nodes (node insert, 0x14083AF40).
constexpr int kLinkedKind = 3;

using RemoveLinkFn = void (*)(void* other, void* node);

// Reads a pointer-sized field at `base + offset`.
uintptr_t Field(uintptr_t base, uintptr_t offset)
{
    return *reinterpret_cast<uintptr_t*>(base + offset);
}

// Removes `node` from the +0x50 list of every node still registered with `manager`; returns how many lists held it.
int UnlinkFromOthers(uintptr_t manager, uintptr_t node)
{
    const auto removeLink = reinterpret_cast<RemoveLinkFn>(kRemoveLinkOffset);
    int removed = 0;
    for (uintptr_t slot = Field(manager, kManagerNodesBegin); slot < Field(manager, kManagerNodesEnd); slot += sizeof(uintptr_t))
    {
        const uintptr_t other = *reinterpret_cast<uintptr_t*>(slot);
        if (other == 0 || other == node)
        {
            continue;
        }
        const uintptr_t endBefore = Field(other, kNodeLinksEnd);
        removeLink(reinterpret_cast<void*>(other), reinterpret_cast<void*>(node));
        if (Field(other, kNodeLinksEnd) != endBefore)
        {
            ++removed;
        }
    }
    return removed;
}

// Hook on the unregister: under the manager's lock, runs it, then drops the one-way links the game leaves to a kind-3 node.
void UnregisterNodeHk(void* manager, void* node)
{
    static auto trampoline = HookManager::Call(UnregisterNodeHk);
    if (manager == nullptr || node == nullptr)
    {
        trampoline(manager, node);
        return;
    }
    const auto managerAddress = reinterpret_cast<uintptr_t>(manager);
    const auto nodeAddress = reinterpret_cast<uintptr_t>(node);
    const bool linkedKind = *reinterpret_cast<int*>(nodeAddress + kNodeKind) == kLinkedKind;
    // The section is recursive, so the unregister's own lock nests inside this one.
    auto* lock = reinterpret_cast<CRITICAL_SECTION*>(managerAddress + kManagerLock);
    EnterCriticalSection(lock);
    trampoline(manager, node);
    const int removed = linkedKind ? UnlinkFromOthers(managerAddress, nodeAddress) : 0;
    LeaveCriticalSection(lock);
    if (removed > 0)
    {
        KYBER_LOG(Info, "[StaleListenerFix] removed node 0x" << std::hex << nodeAddress << std::dec << " from " << removed
                                                              << " other node(s) it was about to be freed from");
    }
}
} // namespace

// Hooks the listener-node unregister.
void StaleListenerFix::Install()
{
    HookManager::CreateHook(HOOK_OFFSET(kUnregisterOffset), UnregisterNodeHk);
    Hook::ApplyQueuedActions();
    KYBER_LOG(Info, "[StaleListenerFix] hooked the listener-node unregister");
}
} // namespace Kyber
