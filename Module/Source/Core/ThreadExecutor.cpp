// Copyright Armchair Developers. Licensed under GPLv3.

#include <Core/Memory.h>
#include <Core/ThreadExecutor.h>
#include <Base/Log.h>

#include <utility>
#include <vector>

namespace Kyber
{
ThreadExecutor* g_threadExecutor;

void ThreadExecutor::QueueDelayTicks(GameThread thread, uint32_t delayTicks, Func func)
{
    auto dataGuard = m_threadData[thread].Lock();
    dataGuard->delayedFuncs.push_back({dataGuard->tickCount + delayTicks, func});
}

void ThreadExecutor::QueueDelaySecs(GameThread thread, float delaySeconds, Func func)
{
    QueueDelayTicks(thread, static_cast<uint32_t>(delaySeconds * 30.0f), func);
}

// Runs the functions that are due. They run after the lock is released: a due function may queue more work (a failed
// Server::Register queues its own retry), and taking the non-recursive lock again on this thread throws
// resource_deadlock_would_occur, which ended the game.
void ThreadExecutor::Process(GameThread thread)
{
    std::vector<Func> due;
    {
        auto dataGuard = m_threadData[thread].Lock();
        auto& delayedFuncs = dataGuard->delayedFuncs;
        const uint64_t tickCount = dataGuard->tickCount;
        delayedFuncs.erase(eastl::remove_if(delayedFuncs.begin(), delayedFuncs.end(),
            [tickCount, &due](DelayedFunc& delayedFunc) {
                if (tickCount >= delayedFunc.targetTicks)
                {
                    due.push_back(std::move(delayedFunc.func));
                    return true;
                }

                return false;
            }), delayedFuncs.end());
        dataGuard->tickCount++;
    }

    for (Func& func : due)
    {
        func();
    }
}

void ThreadExecutor::StaticInit()
{
    static ThreadExecutor staticThreadExecutor;
    g_threadExecutor = &staticThreadExecutor;
}
} // namespace Kyber