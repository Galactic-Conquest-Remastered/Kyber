// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Guarded memory copies through structured exception handling.

#include <Misc/SafeMemory.h>

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <cstdint>
#include <cstring>

namespace Kyber
{
namespace
{
// Lowest address a valid object can have; the first 64 KB are never mapped.
constexpr uintptr_t kLowestValidAddress = 0x10000;

// Exception filter for GuardedCopy: handles access violations, and re-arms a guard page the copy touched so the
// thread that owns it (usually a stack) still gets its guard exception.
int GuardedCopyFilter(DWORD code, const EXCEPTION_POINTERS* info)
{
    if (code == EXCEPTION_ACCESS_VIOLATION)
    {
        return EXCEPTION_EXECUTE_HANDLER;
    }
    if (code != STATUS_GUARD_PAGE_VIOLATION)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    void* address = reinterpret_cast<void*>(info->ExceptionRecord->ExceptionInformation[1]);
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(address, &mbi, sizeof(mbi)) == sizeof(mbi))
    {
        DWORD previous = 0;
        VirtualProtect(address, 1, mbi.Protect | PAGE_GUARD, &previous);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

// Copies size bytes, returning false instead of crashing when a byte faults. No system call on success, unlike a
// VirtualQuery per access, which costs hundreds of microseconds while the driver churns video memory.
bool GuardedCopy(void* dst, const void* src, size_t size)
{
    __try
    {
        std::memcpy(dst, src, size);
        return true;
    }
    __except (GuardedCopyFilter(GetExceptionCode(), GetExceptionInformation()))
    {
        return false;
    }
}
} // namespace

bool SafeReadMemory(const void* ptr, void* out, size_t size)
{
    if (size == 0)
    {
        return true;
    }
    if (ptr == nullptr || out == nullptr || reinterpret_cast<uintptr_t>(ptr) < kLowestValidAddress)
    {
        return false;
    }
    return GuardedCopy(out, ptr, size);
}

bool SafeWriteMemory(void* dst, const void* src, size_t size)
{
    if (dst == nullptr || src == nullptr || size == 0 || reinterpret_cast<uintptr_t>(dst) < kLowestValidAddress)
    {
        return false;
    }
    return GuardedCopy(dst, src, size);
}
} // namespace Kyber
