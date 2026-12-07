// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Names the stale listener behind crash 0x14083BFF9: remembers every listener the notify function sees alive and logs
// the stack of a destructor that leaves its object on an owner's list.

#include <Misc/Diagnostics/ListenerWatch.h>

#include <Base/Log.h>
#include <Hook/HookManager.h>
#include <Misc/ReflectDump.h>
#include <SDK/SDK.h>
#include <Utilities/PlatformUtils.h>

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <intrin.h>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>

namespace Kyber
{
namespace
{
// The notify function: calls owner->vfunc(0x48), then listener->vfunc(0x80)(listener, owner) over the lists below.
constexpr uintptr_t kNotifyOffset = 0x14083BF70;
// Begin offsets of the owner's three listener lists, in the order the function walks them (end is 8 bytes later).
constexpr uintptr_t kListOffsets[] = { 0x30, 0x10, 0x50 };
constexpr uintptr_t kEntrySize = 0x10;
constexpr uintptr_t kCalledSlot = 0x80;
constexpr uintptr_t kMaxEntries = 4096;
// The listener class seen in the crash (owner and listener alike): its vtable and its deleting destructor.
constexpr uintptr_t kListenerVtable = 0x142F02308;
constexpr uintptr_t kDestroyOffset = 0x140837D30;
constexpr uintptr_t kPreferredBase = 0x140000000;

// What a listener looked like the last time it was seen alive.
struct Alive
{
    uintptr_t vtable = 0;
    uintptr_t slot = 0;
    uintptr_t owner = 0;
    uintptr_t ownerVtable = 0;
    uintptr_t listOffset = 0;
    uintptr_t tag = 0;
    long long seenMs = 0;
    std::string sniff;
    std::set<uintptr_t> owners;
};

std::mutex g_mutex;
std::unordered_map<uintptr_t, Alive> g_alive;
std::unordered_map<uintptr_t, bool> g_reported;
std::set<uintptr_t> g_namedVtables;
unsigned long long g_destroyed = 0;

// Reads one pointer-sized value, 0 when unreadable.
static uintptr_t ReadPtr(uintptr_t src)
{
    uintptr_t value = 0;
    return src >= 0x10000 && Reflect::SafeRead(reinterpret_cast<const void*>(src), &value, sizeof(value)) ? value : 0;
}

// The exe's image range, read once from its PE header, so most lookups skip the loader.
static std::pair<uintptr_t, uintptr_t> ExeRange()
{
    static const std::pair<uintptr_t, uintptr_t> range = [] {
        const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        return std::make_pair(base, base + nt->OptionalHeader.SizeOfImage);
    }();
    return range;
}

// Base of the module holding the address, 0 outside any module.
static uintptr_t ModuleOf(uintptr_t address)
{
    const auto exe = ExeRange();
    if (address >= exe.first && address < exe.second)
    {
        return exe.first;
    }
    HMODULE module = nullptr;
    if (address == 0 ||
        !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(address), &module))
    {
        return 0;
    }
    return reinterpret_cast<uintptr_t>(module);
}

// "module+0xoffset" for an address, or the bare address outside any module.
static std::string Where(uintptr_t address)
{
    std::ostringstream out;
    const uintptr_t module = ModuleOf(address);
    char path[MAX_PATH] = {};
    if (module != 0 && GetModuleFileNameA(reinterpret_cast<HMODULE>(module), path, MAX_PATH) != 0)
    {
        const char* name = strrchr(path, '\\');
        out << (name ? name + 1 : path) << "+0x" << std::hex << (address - module);
    }
    else
    {
        out << "0x" << std::hex << address;
    }
    return out.str();
}

// Milliseconds on a steady clock, for "last seen" ages.
static long long NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// True when GC_LISTENER_WATCH is "1"; read once.
static bool Enabled()
{
    static const bool enabled = PlatformUtils::GetEnv("GC_LISTENER_WATCH", "0") == "1";
    return enabled;
}

// A listener is callable when its vtable and the called slot both sit in a loaded module.
static bool Callable(uintptr_t vtable, uintptr_t slot)
{
    return ModuleOf(vtable) != 0 && slot != 0 && ModuleOf(slot) != 0;
}

// Logs a listener about to be called through a dead vtable, with what it was when last seen alive.
static void ReportDead(uintptr_t owner, uintptr_t listOffset, uintptr_t index, uintptr_t listener, uintptr_t tag, uintptr_t vtable,
                       uintptr_t slot)
{
    const uintptr_t ownerVtable = ReadPtr(owner);
    KYBER_LOG(Info, "[ListenerWatch] DEAD listener=0x" << std::hex << listener << " list 0x" << listOffset << " #" << std::dec << index
                    << " tag=0x" << std::hex << tag << " vt=" << Where(vtable) << " slot80=" << Where(slot) << " owner=0x" << owner
                    << " owner vt=" << Where(ownerVtable) << " owner " << Reflect::Sniff(reinterpret_cast<const void*>(owner), 12, 0));
    auto found = g_alive.find(listener);
    if (found == g_alive.end())
    {
        KYBER_LOG(Info, "[ListenerWatch] DEAD listener=0x" << std::hex << listener << " was never seen alive");
        return;
    }
    const Alive& alive = found->second;
    KYBER_LOG(Info, "[ListenerWatch] DEAD listener=0x" << std::hex << listener << " was vt=" << Where(alive.vtable)
                    << " slot80=" << Where(alive.slot) << " tag=0x" << alive.tag << " on owner=0x" << alive.owner
                    << " owner vt=" << Where(alive.ownerVtable) << " list 0x" << alive.listOffset << ", " << std::dec
                    << (NowMs() - alive.seenMs) << " ms ago; fields " << alive.sniff);
}

// The exe address the game was built for, moved to where the exe is loaded.
static uintptr_t Rebased(uintptr_t preferred)
{
    return ExeRange().first + (preferred - kPreferredBase);
}

// Calls a typed object's getType (vtable slot 0) under SEH; null when it faults.
static const TypeInfo* CallGetType(uintptr_t object, uintptr_t function)
{
    using GetTypeFn = const TypeInfo* (*)(const void*);
    __try
    {
        return reinterpret_cast<GetTypeFn>(function)(reinterpret_cast<const void*>(object));
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

// Logs the Frostbite type name of the listener class once, through its getType slot.
static void NameClass(uintptr_t object, uintptr_t vtable)
{
    if (vtable != Rebased(kListenerVtable) || !g_namedVtables.insert(vtable).second)
    {
        return;
    }
    const TypeInfo* type = CallGetType(object, ReadPtr(vtable));
    KYBER_LOG(Info, "[ListenerWatch] class vt=" << Where(vtable) << " getType=0x" << std::hex << reinterpret_cast<uintptr_t>(type)
                    << " name=" << (type ? Reflect::TypeName(type) : "?"));
}

// True when the owner, still of the listener class, holds the object on one of its lists; sets the list offset.
static bool StillListed(uintptr_t owner, uintptr_t object, uintptr_t& listOffsetOut)
{
    if (ReadPtr(owner) != Rebased(kListenerVtable))
    {
        return false;
    }
    for (uintptr_t listOffset : kListOffsets)
    {
        const uintptr_t begin = ReadPtr(owner + listOffset);
        const uintptr_t end = ReadPtr(owner + listOffset + sizeof(uintptr_t));
        if (begin == 0 || end < begin || (end - begin) % kEntrySize != 0 || (end - begin) / kEntrySize > kMaxEntries)
        {
            continue;
        }
        for (uintptr_t entry = begin; entry < end; entry += kEntrySize)
        {
            if (ReadPtr(entry) == object)
            {
                listOffsetOut = listOffset;
                return true;
            }
        }
    }
    return false;
}

// Return addresses into the exe or Kyber.dll found on the stack above `from`: survives frames without unwind data.
static std::string StackScan(const void* from)
{
    std::ostringstream out;
    const uintptr_t start = reinterpret_cast<uintptr_t>(from);
    int found = 0;
    for (uintptr_t offset = 0; offset < 0x800 && found < 24; offset += sizeof(uintptr_t))
    {
        const uintptr_t value = ReadPtr(start + offset);
        if (value == 0 || ModuleOf(value) == 0)
        {
            continue;
        }
        const uintptr_t module = ModuleOf(value);
        const auto exe = ExeRange();
        const bool kyber = module == ModuleOf(reinterpret_cast<uintptr_t>(&StackScan));
        if (module != exe.first && !kyber)
        {
            continue;
        }
        out << " " << Where(value);
        found++;
    }
    return out.str();
}

// After a listener-class destructor ran: logs, with the freeing stack, each owner whose list still holds the object.
static void AfterDestroy(uintptr_t object, const void* stackTop)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_destroyed++;
    auto found = g_alive.find(object);
    if (found == g_alive.end())
    {
        return;
    }
    for (uintptr_t owner : found->second.owners)
    {
        uintptr_t listOffset = 0;
        if (owner != object && StillListed(owner, object, listOffset))
        {
            KYBER_LOG(Info, "[ListenerWatch] FREED WHILE LISTED obj=0x" << std::hex << object << " on owner=0x" << owner << " list 0x"
                            << listOffset << " (destroy #" << std::dec << g_destroyed << "); stack:" << StackScan(stackTop));
        }
    }
    g_alive.erase(found);
    g_reported.erase(object);
}

// Walks the owner's lists before the original runs: remembers live listeners, reports dead ones once.
static void Scan(uintptr_t owner)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const uintptr_t ownerVtable = ReadPtr(owner);
    for (uintptr_t listOffset : kListOffsets)
    {
        const uintptr_t begin = ReadPtr(owner + listOffset);
        const uintptr_t end = ReadPtr(owner + listOffset + sizeof(uintptr_t));
        if (begin == 0 || end < begin || (end - begin) % kEntrySize != 0 || (end - begin) / kEntrySize > kMaxEntries)
        {
            continue;
        }
        for (uintptr_t entry = begin; entry < end; entry += kEntrySize)
        {
            const uintptr_t listener = ReadPtr(entry);
            const uintptr_t tag = ReadPtr(entry + sizeof(uintptr_t));
            const uintptr_t vtable = ReadPtr(listener);
            const uintptr_t slot = vtable ? ReadPtr(vtable + kCalledSlot) : 0;
            if (!Callable(vtable, slot))
            {
                if (!g_reported[listener])
                {
                    g_reported[listener] = true;
                    ReportDead(owner, listOffset, (entry - begin) / kEntrySize, listener, tag, vtable, slot);
                }
                continue;
            }
            g_reported.erase(listener);
            NameClass(listener, vtable);
            Alive& alive = g_alive[listener];
            if (alive.vtable != vtable || alive.owner != owner)
            {
                alive.sniff = Reflect::Sniff(reinterpret_cast<const void*>(listener), 8, 0);
            }
            alive.vtable = vtable;
            alive.slot = slot;
            alive.owner = owner;
            alive.ownerVtable = ownerVtable;
            alive.listOffset = listOffset;
            alive.tag = tag;
            alive.seenMs = NowMs();
            alive.owners.insert(owner);
        }
    }
}

// Logs the faulting listener's last live sighting when the notify loop crashes; never handles the fault.
static LONG CALLBACK CrashHandler(EXCEPTION_POINTERS* info)
{
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const CONTEXT* context = info->ContextRecord;
    const uintptr_t exe = ExeRange().first;
    const uintptr_t callSites[] = { exe + 0x83BF99, exe + 0x83BFC9, exe + 0x83BFF9 };
    const uintptr_t returnAddress = ReadPtr(context->Rsp);
    bool inLoop = false;
    for (uintptr_t site : callSites)
    {
        inLoop = inLoop || context->Rip == site || returnAddress == site + 6;
    }
    if (!inLoop)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const uintptr_t listener = context->Rcx;
    KYBER_LOG(Info, "[ListenerWatch] CRASH in notify loop: listener=0x" << std::hex << listener << " owner=0x" << context->Rdx
                    << " entry=0x" << context->Rdi << " vt=" << Where(context->Rax));
    std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock())
    {
        KYBER_LOG(Info, "[ListenerWatch] CRASH: table busy, no lookup");
        return EXCEPTION_CONTINUE_SEARCH;
    }
    auto found = g_alive.find(listener);
    if (found == g_alive.end())
    {
        KYBER_LOG(Info, "[ListenerWatch] CRASH: listener was never seen alive");
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const Alive& alive = found->second;
    KYBER_LOG(Info, "[ListenerWatch] CRASH: listener was vt=" << Where(alive.vtable) << " slot80=" << Where(alive.slot) << " tag=0x"
                    << std::hex << alive.tag << " on owner=0x" << alive.owner << " owner vt=" << Where(alive.ownerVtable) << " list 0x"
                    << alive.listOffset << ", " << std::dec << (NowMs() - alive.seenMs) << " ms ago; fields " << alive.sniff);
    return EXCEPTION_CONTINUE_SEARCH;
}

// Hook on the listener class's deleting destructor: runs it, then checks the owners it was seen on.
__int64 DestroyListenerHk(void* self, unsigned int flags)
{
    static auto trampoline = HookManager::Call(DestroyListenerHk);
    const __int64 result = trampoline(self, flags);
    AfterDestroy(reinterpret_cast<uintptr_t>(self), _AddressOfReturnAddress());
    return result;
}

// Hook on the notify function: scans the owner's listeners, then runs the original.
__int64 NotifyListenersHk(void* self, void* owner)
{
    static auto trampoline = HookManager::Call(NotifyListenersHk);
    Scan(reinterpret_cast<uintptr_t>(owner));
    return trampoline(self, owner);
}
} // namespace

// Hooks the notify function when GC_LISTENER_WATCH=1.
void ListenerWatch::Install()
{
    if (!Enabled())
    {
        return;
    }
    AddVectoredExceptionHandler(1, CrashHandler);
    HookManager::CreateHook(HOOK_OFFSET(kNotifyOffset), NotifyListenersHk);
    HookManager::CreateHook(HOOK_OFFSET(kDestroyOffset), DestroyListenerHk);
    Hook::ApplyQueuedActions();
    KYBER_LOG(Info, "[ListenerWatch] hooked the listener notify function and destructor");
}
} // namespace Kyber
