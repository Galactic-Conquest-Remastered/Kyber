// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Diagnostic frame timing for the server and client pre-frame hooks.

#define _WINSOCKAPI_
#include <Misc/Diagnostics/TickStats.h>

#include <Base/Log.h>

#include <Windows.h>
#include <DbgHelp.h>
#include <Psapi.h>
#include <TlHelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#pragma comment(lib, "dbghelp.lib")

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace Kyber
{
namespace TickStats
{
namespace
{
const char* const kSectionNames[Section_Count] = { "game", "entities", "listeners", "heartbeat", "executor", "events", "api", "lua", "generic" };

// One side's window: frame count, longest gap, and per-section totals.
struct Side
{
    uint64_t last = 0;
    uint64_t frames = 0;
    uint64_t maxGap = 0;
    std::atomic<uint64_t> sections[Section_Count] = {};
};

Side s_sides[2];

const char* const kProbeNames[Probe_Count] = { "createTrace", "create", "created", "starQuery", "starEvent", "starFilterMiss", "starSkipped", "starFilter", "starTick", "badge", "kitLim", "kitLimCreate", "teamCapture", "chatIn" };

// One probe's window: total ticks, calls, and longest call.
struct ProbeTotals
{
    std::atomic<uint64_t> ticks{ 0 };
    std::atomic<uint64_t> calls{ 0 };
    std::atomic<uint64_t> worst{ 0 };
};

ProbeTotals s_probes[Probe_Count];
uint64_t s_windowStart = 0;
std::mutex s_mutex;

// Milliseconds in a QPC tick count.
double Ms(uint64_t ticks)
{
    static const double perMs = []() {
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        return static_cast<double>(freq.QuadPart) / 1e3;
    }();
    return static_cast<double>(ticks) / perMs;
}

// One side's summary line fragment, resetting its window.
std::string Summary(const char* name, Side& side, double seconds)
{
    std::stringstream out;
    out << name << " fps=" << side.frames / seconds << " maxGapMs=" << Ms(side.maxGap);
    for (int i = 0; i < Section_Count; i++)
    {
        out << " " << kSectionNames[i] << "Ms=" << Ms(side.sections[i].exchange(0)) / (std::max)(side.frames, uint64_t{ 1 });
    }
    side.frames = 0;
    side.maxGap = 0;
    return out.str();
}

constexpr int kStackDepth = 24;
constexpr double kStallMs = 100.0;       // A pre-frame later than this counts as a stall.
constexpr int kSampleEveryMs = 20;       // Stall check and sample period.
constexpr double kGapLogMs = 300.0;      // Frame gaps at least this long are logged one by one.
using Stack = std::vector<uint64_t>;

// Captures one stack of a thread by suspending it; no allocation while it is suspended.
int CaptureStack(HANDLE thread, uint64_t (&frames)[kStackDepth])
{
    if (SuspendThread(thread) == static_cast<DWORD>(-1))
    {
        return 0;
    }
    CONTEXT context{};
    context.ContextFlags = CONTEXT_FULL;
    int count = 0;
    if (GetThreadContext(thread, &context))
    {
        while (count < kStackDepth && context.Rip != 0)
        {
            frames[count++] = context.Rip;
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
            if (function == nullptr)
            {
                context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
                context.Rsp += sizeof(DWORD64);
                continue;
            }
            PVOID handlerData = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip, function, &context, &handlerData, &establisher, nullptr);
        }
    }
    ResumeThread(thread);
    return count;
}

// "module!symbol+0x.." or "module+0x.." for one address.
std::string Symbolize(uint64_t address)
{
    char buffer[sizeof(SYMBOL_INFO) + 256] = {};
    SYMBOL_INFO* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
    symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
    symbol->MaxNameLen = 255;
    HMODULE module = nullptr;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(address), &module))
    {
        GetModuleFileNameA(module, path, MAX_PATH);
    }
    const char* name = std::strrchr(path, '\\') != nullptr ? std::strrchr(path, '\\') + 1 : path;
    std::stringstream out;
    DWORD64 displacement = 0;
    if (SymFromAddr(GetCurrentProcess(), address, &displacement, symbol))
    {
        out << name << "!" << symbol->Name << "+0x" << std::hex << displacement;
    }
    else
    {
        out << name << "+0x" << std::hex << (address - reinterpret_cast<uint64_t>(module));
    }
    return out.str();
}

// Stack samples grouped by stack, plus a count of each sample's top frame.
struct SampleSet
{
    const char* label;
    std::map<Stack, int> stacks;
    std::map<uint64_t, int> tops;
    int samples = 0;
};

// Adds one stack of thread to set (no-op when the capture fails).
void Sample(HANDLE thread, SampleSet& set)
{
    uint64_t frames[kStackDepth] = {};
    const int count = thread != nullptr ? CaptureStack(thread, frames) : 0;
    if (count > 0)
    {
        set.stacks[Stack(frames, frames + count)]++;
        set.tops[frames[0]]++;
        set.samples++;
    }
}

// Logs the three most common stacks and six most common top frames of a set, then empties it.
void Report(SampleSet& set)
{
    if (set.samples == 0)
    {
        return;
    }
    std::vector<std::pair<int, Stack>> sorted;
    for (const auto& [stack, hits] : set.stacks)
    {
        sorted.push_back({ hits, stack });
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    KYBER_LOG(Info, "[GCTick] " << set.label << " samples=" << set.samples << " distinctStacks=" << sorted.size());
    for (size_t i = 0; i < sorted.size() && i < 3; i++)
    {
        std::stringstream line;
        for (uint64_t frame : sorted[i].second)
        {
            line << " < " << Symbolize(frame);
        }
        KYBER_LOG(Info, "[GCTick] " << set.label << " stack " << sorted[i].first << "/" << set.samples << line.str());
    }
    std::vector<std::pair<int, uint64_t>> topSorted;
    for (const auto& [frame, hits] : set.tops)
    {
        topSorted.push_back({ hits, frame });
    }
    std::sort(topSorted.begin(), topSorted.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::stringstream line;
    for (size_t i = 0; i < topSorted.size() && i < 6; i++)
    {
        line << " " << topSorted[i].first << "x " << Symbolize(topSorted[i].second);
    }
    KYBER_LOG(Info, "[GCTick] " << set.label << " top frames" << line.str());
    set.stacks.clear();
    set.tops.clear();
    set.samples = 0;
}

std::atomic<DWORD> s_threadIds[2] = {};
std::atomic<uint64_t> s_lastFrame[2] = {};

// Opens the frame thread for stack capture once its id is known, reopening if it changes.
HANDLE FrameThread(DWORD& openedId, HANDLE& handle)
{
    const DWORD id = s_threadIds[0].load(std::memory_order_relaxed);
    if (id != 0 && id != openedId)
    {
        if (handle != nullptr)
        {
            CloseHandle(handle);
        }
        handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, id);
        openedId = id;
    }
    return handle;
}

// True when a side has framed before and its current frame is later than kStallMs.
bool Stalled(int side, uint64_t now)
{
    const uint64_t last = s_lastFrame[side].load(std::memory_order_relaxed);
    return last != 0 && Ms(now - last) > kStallMs;
}

// Entry points of the ntdll/win32u calls a blocked thread sits in, so idle threads can be skipped.
std::vector<uint64_t> WaitEntryPoints()
{
    std::vector<uint64_t> entries;
    const char* ntdll[] = { "NtWaitForSingleObject", "NtWaitForMultipleObjects", "ZwWaitForAlertByThreadId", "NtDelayExecution",
        "NtRemoveIoCompletion", "NtRemoveIoCompletionEx", "NtWaitForWorkViaWorkerFactory", "NtSignalAndWaitForSingleObject" };
    if (HMODULE module = GetModuleHandleA("ntdll.dll"))
    {
        for (const char* name : ntdll)
        {
            if (FARPROC proc = GetProcAddress(module, name))
            {
                entries.push_back(reinterpret_cast<uint64_t>(proc));
            }
        }
    }
    if (HMODULE module = GetModuleHandleA("win32u.dll"))
    {
        if (FARPROC proc = GetProcAddress(module, "NtUserMsgWaitForMultipleObjectsEx"))
        {
            entries.push_back(reinterpret_cast<uint64_t>(proc));
        }
    }
    return entries;
}

// True when a stack's top frame is inside one of the wait syscalls.
bool IsWaiting(uint64_t top, const std::vector<uint64_t>& waits)
{
    for (uint64_t entry : waits)
    {
        if (top >= entry && top < entry + 0x20)
        {
            return true;
        }
    }
    return false;
}

// Every thread of this process except the caller, opened for stack capture.
std::vector<HANDLE> OpenProcessThreads()
{
    std::vector<HANDLE> threads;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
    {
        return threads;
    }
    THREADENTRY32 entry{ sizeof(entry) };
    for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry))
    {
        if (entry.th32OwnerProcessID == GetCurrentProcessId() && entry.th32ThreadID != GetCurrentThreadId())
        {
            if (HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, entry.th32ThreadID))
            {
                threads.push_back(thread);
            }
        }
    }
    CloseHandle(snapshot);
    return threads;
}

// Running-thread samples that contain Kyber.dll, tallied by the first Kyber.dll function on the stack.
struct KyberShare
{
    int running = 0;
    int withKyber = 0;
    std::map<uint64_t, int> firstKyberFrame;
};

// Samples every non-idle thread once into running, and tallies Kyber.dll presence into share.
void SampleRunning(const std::vector<HANDLE>& threads, const std::vector<uint64_t>& waits, uint64_t kyberBase, uint64_t kyberEnd,
    SampleSet& running, KyberShare& share)
{
    for (HANDLE thread : threads)
    {
        uint64_t frames[kStackDepth] = {};
        const int count = CaptureStack(thread, frames);
        if (count == 0 || IsWaiting(frames[0], waits))
        {
            continue;
        }
        const int kept = (std::min)(count, 8);
        running.stacks[Stack(frames, frames + kept)]++;
        running.tops[frames[0]]++;
        running.samples++;
        share.running++;
        for (int i = 0; i < count; i++)
        {
            if (frames[i] >= kyberBase && frames[i] < kyberEnd)
            {
                share.withKyber++;
                share.firstKyberFrame[frames[i]]++;
                break;
            }
        }
    }
}

// Logs the Kyber.dll share of running samples and the Kyber.dll functions they were in, then empties it.
void ReportShare(const char* label, KyberShare& share)
{
    std::map<std::string, int> byFunction;
    for (const auto& [frame, hits] : share.firstKyberFrame)
    {
        std::string name = Symbolize(frame);
        const size_t plus = name.rfind("+0x");
        byFunction[plus != std::string::npos ? name.substr(0, plus) : name] += hits;
    }
    std::vector<std::pair<int, std::string>> sorted;
    for (const auto& [name, hits] : byFunction)
    {
        sorted.push_back({ hits, name });
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::stringstream line;
    for (size_t i = 0; i < sorted.size() && i < 8; i++)
    {
        line << " " << sorted[i].first << "x " << sorted[i].second;
    }
    KYBER_LOG(Info, "[GCTick] share " << label << " runningSamples=" << share.running << " withKyber=" << share.withKyber << line.str());
    share = KyberShare{};
}

// Every 20 ms samples every running thread (and the frame thread while it is stalled); reports every 10 s.
void SamplerLoop()
{
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
    const bool symbols = SymInitialize(GetCurrentProcess(), nullptr, TRUE) != FALSE;
    KYBER_LOG(Info, "[GCTick] stall sampler started symbols=" << symbols << " stallMs=" << kStallMs);
    const std::vector<uint64_t> waits = WaitEntryPoints();
    MODULEINFO kyber{};
    GetModuleInformation(GetCurrentProcess(), reinterpret_cast<HMODULE>(&__ImageBase), &kyber, sizeof(kyber));
    const uint64_t kyberBase = reinterpret_cast<uint64_t>(kyber.lpBaseOfDll);
    const uint64_t kyberEnd = kyberBase + kyber.SizeOfImage;
    SampleSet frameStalled{ "stall frame-thread" };
    SampleSet runningStalled{ "stall running-threads" };
    SampleSet runningAll{ "all running-threads" };
    KyberShare shareStalled;
    KyberShare shareAll;
    DWORD openedId = 0;
    HANDLE frame = nullptr;
    std::vector<HANDLE> threads;
    auto refreshAt = std::chrono::steady_clock::now();
    auto reportAt = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (;;)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(kSampleEveryMs));
        if (std::chrono::steady_clock::now() >= refreshAt)
        {
            for (HANDLE thread : threads)
            {
                CloseHandle(thread);
            }
            threads = OpenProcessThreads();
            refreshAt = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        }
        const uint64_t now = Now();
        if (Stalled(0, now))
        {
            Sample(FrameThread(openedId, frame), frameStalled);
            SampleRunning(threads, waits, kyberBase, kyberEnd, runningStalled, shareStalled);
        }
        else
        {
            SampleRunning(threads, waits, kyberBase, kyberEnd, runningAll, shareAll);
        }
        if (std::chrono::steady_clock::now() >= reportAt)
        {
            Report(frameStalled);
            Report(runningStalled);
            ReportShare("stall", shareStalled);
            ReportShare("no-stall", shareAll);
            runningAll = SampleSet{ "all running-threads" };
            reportAt = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        }
    }
}
} // namespace

bool Enabled()
{
    static const bool enabled = []() {
        const char* value = std::getenv("GC_TICK_STATS");
        return value != nullptr && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

uint64_t Now()
{
    if (!Enabled())
    {
        return 0;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<uint64_t>(now.QuadPart);
}

uint64_t Add(bool server, Section section, uint64_t start)
{
    if (!Enabled())
    {
        return 0;
    }
    const uint64_t now = Now();
    s_sides[server ? 0 : 1].sections[section].fetch_add(now - start, std::memory_order_relaxed);
    return now;
}

void Frame(bool server)
{
    if (!Enabled())
    {
        return;
    }
    static std::once_flag samplerOnce;
    std::call_once(samplerOnce, []() { std::thread(SamplerLoop).detach(); });
    std::lock_guard<std::mutex> lock(s_mutex);
    const uint64_t now = Now();
    const int index = server ? 0 : 1;
    Side& side = s_sides[index];
    s_threadIds[index].store(GetCurrentThreadId(), std::memory_order_relaxed);
    s_lastFrame[index].store(now, std::memory_order_relaxed);
    if (side.last != 0)
    {
        side.frames++;
        side.maxGap = (std::max)(side.maxGap, now - side.last);
        if (Ms(now - side.last) >= kGapLogMs)
        {
            KYBER_LOG(Info, "[GCTick] gap " << (server ? "server" : "client") << " ms=" << Ms(now - side.last));
        }
    }
    side.last = now;
    if (s_windowStart == 0)
    {
        s_windowStart = now;
        return;
    }
    if (Ms(now - s_windowStart) < 10000.0)
    {
        return;
    }
    const double seconds = Ms(now - s_windowStart) / 1e3;
    KYBER_LOG(Info, "[GCTick] " << Summary("server", s_sides[0], seconds) << " | " << Summary("client", s_sides[1], seconds));
    std::stringstream probes;
    for (int i = 0; i < Probe_Count; i++)
    {
        const uint64_t calls = s_probes[i].calls.exchange(0);
        const double total = Ms(s_probes[i].ticks.exchange(0));
        const double worst = Ms(s_probes[i].worst.exchange(0));
        probes << " " << kProbeNames[i] << "=" << total << "ms/" << calls << "/max" << worst;
    }
    KYBER_LOG(Info, "[GCTick] probes per 10s (total/calls/max ms)" << probes.str());
    s_windowStart = now;
}

void AddProbe(Probe probe, uint64_t ticks)
{
    ProbeTotals& totals = s_probes[probe];
    totals.ticks.fetch_add(ticks, std::memory_order_relaxed);
    totals.calls.fetch_add(1, std::memory_order_relaxed);
    uint64_t worst = totals.worst.load(std::memory_order_relaxed);
    while (ticks > worst && !totals.worst.compare_exchange_weak(worst, ticks, std::memory_order_relaxed))
    {
    }
}

ProbeScope::ProbeScope(Probe probe)
    : m_probe(probe)
    , m_start(Now())
{}

ProbeScope::~ProbeScope()
{
    if (m_start != 0)
    {
        AddProbe(m_probe, Now() - m_start);
    }
}
} // namespace TickStats
} // namespace Kyber
