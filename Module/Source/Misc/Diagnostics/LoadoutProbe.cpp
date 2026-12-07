// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Research probe: dumps the decrypted exe and watches heap copies of the Assault star card slot keys.

#include <Misc/Diagnostics/LoadoutProbe.h>

#include <Base/Log.h>
#include <Utilities/PlatformUtils.h>

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace Kyber
{
namespace LoadoutProbe
{
namespace
{
constexpr int kMaxKeys = 4;
constexpr int kSlots = 64;
constexpr int kFrames = 24;
constexpr uint32_t kMaxHits = 200000;
constexpr const char kKey[] = "c39CB4F82_as";

// First hit of one instruction that touched a watched key.
struct Hit
{
    std::atomic<uint64_t> rip{ 0 };
    std::atomic<uint32_t> count{ 0 };
    std::atomic<bool> ready{ false };
    uint64_t address = 0;
    uint32_t tid = 0;
    uint64_t regs[16] = {};
    void* frames[kFrames] = {};
    uint16_t frameCount = 0;
    uint32_t logged = 0;
};

Hit s_hits[kSlots];
std::atomic<uint32_t> s_total{ 0 };
uint64_t s_keys[kMaxKeys] = {};
std::atomic<bool> s_armed{ false };
thread_local uint64_t t_rearmPage = 0;

// Copies committed readable bytes; never throws.
bool ReadMem(const void* src, void* dst, SIZE_T n)
{
    MEMORY_BASIC_INFORMATION info = {};
    if (VirtualQuery(src, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT || (info.Protect & PAGE_GUARD) != 0)
    {
        return false;
    }
    const DWORD protect = info.Protect & 0xff;
    if (protect == PAGE_NOACCESS || protect == PAGE_EXECUTE)
    {
        return false;
    }
    __try
    {
        memcpy(dst, src, n);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// Path under %APPDATA%\ArmchairDevelopers\Kyber\Logs.
std::string LogPath(const char* name)
{
    char appdata[MAX_PATH] = {};
    GetEnvironmentVariableA("APPDATA", appdata, MAX_PATH);
    return std::string(appdata) + "\\ArmchairDevelopers\\Kyber\\Logs\\" + name;
}

// Writes the whole decrypted exe image (in-memory layout, RVA == file offset) to exe-full.bin.
void DumpImage()
{
    const uintptr_t exe = PlatformUtils::BaseAddress();
    IMAGE_DOS_HEADER dos = {};
    IMAGE_NT_HEADERS64 nt = {};
    if (!ReadMem(reinterpret_cast<const void*>(exe), &dos, sizeof(dos)) ||
        !ReadMem(reinterpret_cast<const void*>(exe + dos.e_lfanew), &nt, sizeof(nt)))
    {
        KYBER_LOG(Info, "[GCLoadout] image headers unreadable");
        return;
    }
    const uint32_t size = nt.OptionalHeader.SizeOfImage;
    const std::string path = LogPath("exe-full.bin");
    FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr)
    {
        KYBER_LOG(Info, "[GCLoadout] cannot write " << path);
        return;
    }
    std::vector<uint8_t> page(0x1000);
    uint32_t unreadable = 0;
    for (uint32_t offset = 0; offset < size; offset += 0x1000)
    {
        if (!ReadMem(reinterpret_cast<const void*>(exe + offset), page.data(), page.size()))
        {
            std::memset(page.data(), 0, page.size());
            unreadable++;
        }
        std::fwrite(page.data(), 1, page.size(), file);
    }
    std::fclose(file);
    KYBER_LOG(Info, "[GCLoadout] dumped image size=0x" << std::hex << size << " unreadablePages=" << std::dec << unreadable << " to " << path);
}

// Hex of n bytes at p.
std::string Hex(const uint8_t* p, size_t n)
{
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (size_t i = 0; i < n; i++)
    {
        out << std::setw(2) << static_cast<int>(p[i]) << (i % 8 == 7 ? " " : "");
    }
    return out.str();
}

// Logs every private read-write heap copy of the Assault slot key prefix with the bytes around it; keeps the first kMaxKeys.
void ScanHeap()
{
    const size_t keyLen = sizeof(kKey) - 1;
    int found = 0;
    int kept = 0;
    uint8_t* address = nullptr;
    MEMORY_BASIC_INFORMATION mbi = {};
    std::vector<uint8_t> region;
    while (VirtualQuery(address, &mbi, sizeof(mbi)) != 0)
    {
        uint8_t* next = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && (mbi.Protect & 0xff) == PAGE_READWRITE && (mbi.Protect & PAGE_GUARD) == 0 &&
            mbi.RegionSize <= (256ull << 20))
        {
            region.resize(mbi.RegionSize);
            if (ReadMem(mbi.BaseAddress, region.data(), mbi.RegionSize))
            {
                for (size_t i = 0; i + keyLen + 0x80 < region.size() && found < 60; i++)
                {
                    if (region[i] != 'c' || std::memcmp(region.data() + i, kKey, keyLen) != 0)
                    {
                        continue;
                    }
                    const uint64_t hit = reinterpret_cast<uint64_t>(mbi.BaseAddress) + i;
                    const size_t from = i >= 0x40 ? i - 0x40 : 0;
                    KYBER_LOG(Info, "[GCLoadout] key at 0x" << std::hex << hit << " '" << reinterpret_cast<const char*>(region.data() + i)
                                                            << "' before=" << Hex(region.data() + from, i - from)
                                                            << " after=" << Hex(region.data() + i, 0x80));
                    if (kept < kMaxKeys && region[i + keyLen] == '0')
                    {
                        s_keys[kept++] = hit;
                    }
                    found++;
                }
            }
        }
        address = next;
    }
    KYBER_LOG(Info, "[GCLoadout] heap scan found=" << found << " kept=" << kept);
}

// Page base of an address.
uint64_t PageOf(uint64_t address)
{
    return address & ~0xFFFull;
}

// True when a page holds a watched key.
bool WatchedPage(uint64_t page)
{
    for (uint64_t key : s_keys)
    {
        if (key != 0 && PageOf(key) == page)
        {
            return true;
        }
    }
    return false;
}

// Adds PAGE_GUARD to a page.
void Guard(uint64_t page)
{
    MEMORY_BASIC_INFORMATION mbi{};
    DWORD old = 0;
    if (VirtualQuery(reinterpret_cast<void*>(page), &mbi, sizeof(mbi)) != 0)
    {
        VirtualProtect(reinterpret_cast<void*>(page), 0x1000, (mbi.Protect & ~PAGE_GUARD) | PAGE_GUARD, &old);
    }
}

// Records the instruction behind a watched key access; re-guards the page after one single step.
LONG CALLBACK OnException(EXCEPTION_POINTERS* info)
{
    CONTEXT* ctx = info->ContextRecord;
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_SINGLE_STEP && t_rearmPage != 0)
    {
        if (s_total.load() <= kMaxHits)
        {
            Guard(t_rearmPage);
        }
        t_rearmPage = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != STATUS_GUARD_PAGE_VIOLATION || info->ExceptionRecord->NumberParameters < 2)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const uint64_t address = info->ExceptionRecord->ExceptionInformation[1];
    if (!WatchedPage(PageOf(address)))
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    t_rearmPage = PageOf(address);
    ctx->EFlags |= 0x100;
    bool onKey = false;
    for (uint64_t key : s_keys)
    {
        onKey = onKey || (key != 0 && address >= key - 0x20 && address < key + 0x40);
    }
    if (!onKey || s_total.fetch_add(1) > kMaxHits)
    {
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    const uint64_t rip = ctx->Rip;
    for (Hit& hit : s_hits)
    {
        uint64_t current = hit.rip.load();
        if (current == rip)
        {
            hit.count.fetch_add(1);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (current == 0 && hit.rip.compare_exchange_strong(current, rip))
        {
            hit.address = address;
            hit.tid = GetCurrentThreadId();
            const DWORD64 regs[16] = { ctx->Rax, ctx->Rbx, ctx->Rcx, ctx->Rdx, ctx->Rsi, ctx->Rdi, ctx->Rbp, ctx->Rsp,
                                       ctx->R8,  ctx->R9,  ctx->R10, ctx->R11, ctx->R12, ctx->R13, ctx->R14, ctx->R15 };
            std::memcpy(hit.regs, regs, sizeof(regs));
            hit.frameCount = RtlCaptureStackBackTrace(0, kFrames, hit.frames, nullptr);
            hit.count.fetch_add(1);
            hit.ready.store(true);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

// Address as exe+offset or module text.
std::string Where(uint64_t address)
{
    const uint64_t exe = PlatformUtils::BaseAddress();
    std::ostringstream out;
    if (address >= exe && address < exe + 0x10000000)
    {
        out << "exe+0x" << std::hex << (address - exe);
        return out.str();
    }
    HMODULE module = nullptr;
    char path[MAX_PATH] = {};
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(address), &module) &&
        GetModuleFileNameA(module, path, MAX_PATH) != 0)
    {
        const char* name = std::strrchr(path, '\\');
        out << (name != nullptr ? name + 1 : path) << "+0x" << std::hex << (address - reinterpret_cast<uint64_t>(module));
        return out.str();
    }
    out << "0x" << std::hex << address;
    return out.str();
}

// Logs hits not yet logged and updated counts.
void LogHits()
{
    for (Hit& hit : s_hits)
    {
        if (!hit.ready.load())
        {
            continue;
        }
        const uint32_t count = hit.count.load();
        if (hit.logged == 0)
        {
            std::ostringstream line;
            line << "[GCLoadout] hit addr=0x" << std::hex << hit.address << " rip=" << Where(hit.rip.load()) << " tid=" << std::dec << hit.tid
                 << " count=" << count << " regs=" << std::hex;
            const char* names[16] = { "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };
            for (int i = 0; i < 16; i++)
            {
                line << " " << names[i] << "=" << hit.regs[i];
            }
            line << " stack=";
            for (uint16_t i = 0; i < hit.frameCount; i++)
            {
                line << " " << Where(reinterpret_cast<uint64_t>(hit.frames[i]));
            }
            KYBER_LOG(Info, line.str());
        }
        else if (count != hit.logged)
        {
            KYBER_LOG(Info, "[GCLoadout] count rip=" << Where(hit.rip.load()) << " count=" << std::dec << count);
        }
        hit.logged = count;
    }
}

// One-shot: image dump, heap scan, then guards the kept key pages.
void Arm()
{
    if (PlatformUtils::GetEnv("GC_LOADOUT_DUMP", "0") == "1")
    {
        DumpImage();
    }
    ScanHeap();
    if (s_keys[0] == 0)
    {
        return;
    }
    AddVectoredExceptionHandler(1, OnException);
    for (uint64_t key : s_keys)
    {
        if (key != 0)
        {
            Guard(PageOf(key));
        }
    }
    s_armed.store(true);
    KYBER_LOG(Info, "[GCLoadout] watching key pages");
}
} // namespace

void Poll()
{
    static const bool enabled = PlatformUtils::GetEnv("GC_LOADOUT_PROBE", "0") == "1";
    if (!enabled)
    {
        return;
    }
    static const uint64_t firstPoll = GetTickCount64();
    static bool started = false;
    static uint64_t lastLog = 0;
    const uint64_t now = GetTickCount64();
    if (!started && now - firstPoll > 20000)
    {
        started = true;
        std::thread(Arm).detach();
    }
    if (s_armed.load() && now - lastLog > 5000)
    {
        lastLog = now;
        LogHits();
    }
}
} // namespace LoadoutProbe
} // namespace Kyber
