#ifndef __D3_WORKER_POOL_H__
#define __D3_WORKER_POOL_H__

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

#include <qray/qray.h>

/// Persistent pool of N worker threads for bounded per-frame parallel loops.
/// Each worker receives its deterministic index `0..WorkerCount()-1` so callers
/// can bind per-worker scratch buffers and SDK upload lanes without locking.
class D3ParallelWorkerPool
{
public:
    D3ParallelWorkerPool() = default;
    ~D3ParallelWorkerPool() { Stop(); }

    D3ParallelWorkerPool(const D3ParallelWorkerPool &) = delete;
    D3ParallelWorkerPool &operator=(const D3ParallelWorkerPool &) = delete;

    void Start(size_t requestedWorkers = 0)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_workers.empty())
        {
            return;
        }
        size_t count = requestedWorkers;
        if (count == 0)
        {
            const unsigned hc = std::thread::hardware_concurrency();
            count = (hc >= 4u) ? std::min<size_t>(4u, static_cast<size_t>(hc) - 1u) : 2u;
        }
        count = std::clamp<size_t>(count, 1u, 6u);

        m_stop = false;
        m_generation = 0u;
        m_activeWorkers = 0u;
        m_workers.reserve(count);
        for (size_t i = 0; i < count; ++i)
        {
            m_workers.emplace_back(&D3ParallelWorkerPool::WorkerLoop, this, i);
        }
    }

    void Stop()
    {
        std::vector<std::thread> toJoin;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_workers.empty())
            {
                return;
            }
            m_stop = true;
            ++m_generation;
            m_workCv.notify_all();
            toJoin.swap(m_workers);
        }
        for (std::thread &t : toJoin)
        {
            if (t.joinable())
            {
                t.join();
            }
        }
    }

    size_t WorkerCount() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_workers.size();
    }

    bool IsRunning() const { return WorkerCount() > 0; }

    /// Chunked range fetcher passed to ParallelForWorkers bodies.
    struct RangeFetcher
    {
        std::atomic<size_t> *nextIndex = nullptr;
        size_t itemCount = 0u;
        size_t chunkSize = 1u;

        bool Next(size_t &outBegin, size_t &outEnd) const
        {
            if (!nextIndex || itemCount == 0u)
            {
                return false;
            }
            const size_t start = nextIndex->fetch_add(chunkSize, std::memory_order_relaxed);
            if (start >= itemCount)
            {
                return false;
            }
            outBegin = start;
            outEnd = std::min(start + chunkSize, itemCount);
            return true;
        }
    };

    /// Runs `fn(workerIdx, itemIdx)` across `[0, itemCount)` and blocks until all items complete.
    /// Uses chunked work-stealing and stack-allocated dispatch (no per-call heap allocation).
    /// Falls back inline on the caller thread (`workerIdx = 0`) when unstarted or `itemCount < minParallelItems`.
    template <typename Fn>
    void ParallelFor(size_t itemCount, Fn &&fn, size_t minParallelItems = 2u)
    {
        ParallelForWorkers(
            itemCount,
            [&](size_t workerIdx, const RangeFetcher &ranges) {
                size_t begin = 0u;
                size_t end = 0u;
                while (ranges.Next(begin, end))
                {
                    for (size_t idx = begin; idx < end; ++idx)
                    {
                        fn(workerIdx, idx);
                    }
                }
            },
            minParallelItems);
    }

    /// Runs `workerBody(workerIdx, const RangeFetcher &)` once per active worker (including inline
    /// fallback on worker 0) and blocks until all workers finish. Used to hold RAII per-worker
    /// state (SDK upload lane, deferred light slot) across a worker's whole chunk loop.
    template <typename WorkerBodyFn>
    void ParallelForWorkers(size_t itemCount, WorkerBodyFn &&workerBody,
                            size_t minParallelItems = 2u)
    {
        if (itemCount == 0u)
        {
            return;
        }
        size_t workerCount = 0u;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            workerCount = m_workers.size();
        }
        if (workerCount <= 1u || itemCount < minParallelItems)
        {
            std::atomic<size_t> inlineNext{ 0u };
            const RangeFetcher inlineRanges{ &inlineNext, itemCount, itemCount };
            workerBody(static_cast<size_t>(0u), inlineRanges);
            return;
        }

        const size_t activeCount = std::min(workerCount, itemCount);
        const size_t targetChunks = activeCount * 4u;
        const size_t chunkSize = std::max<size_t>(1u, (itemCount + targetChunks - 1u) / targetChunks);
        using BodyT = std::remove_reference_t<WorkerBodyFn>;

        struct TaskState
        {
            BodyT *body = nullptr;
            size_t itemCount = 0u;
            size_t chunkSize = 1u;
            size_t activeCount = 0u;
            std::atomic<size_t> nextIndex{ 0u };
        };

        TaskState state{};
        state.body = &workerBody;
        state.itemCount = itemCount;
        state.chunkSize = chunkSize;
        state.activeCount = activeCount;
        state.nextIndex.store(0u, std::memory_order_relaxed);

        auto invoke = +[](void *raw, size_t workerIdx) {
            TaskState *s = static_cast<TaskState *>(raw);
            if (workerIdx >= s->activeCount)
            {
                return;
            }
            const RangeFetcher ranges{ &s->nextIndex, s->itemCount, s->chunkSize };
            (*s->body)(workerIdx, ranges);
        };

        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_workers.empty())
        {
            lock.unlock();
            std::atomic<size_t> inlineNext{ 0u };
            const RangeFetcher inlineRanges{ &inlineNext, itemCount, itemCount };
            workerBody(static_cast<size_t>(0u), inlineRanges);
            return;
        }
        m_taskInvoke = invoke;
        m_taskState = &state;
        m_activeWorkers = m_workers.size();
        ++m_generation;
        m_workCv.notify_all();

        m_doneCv.wait(lock, [this]() { return m_activeWorkers == 0u; });
        m_taskInvoke = nullptr;
        m_taskState = nullptr;
    }

private:

    void WorkerLoop(size_t workerIdx)
    {
        uint64_t seenGen = 0u;
        for (;;)
        {
            TaskInvokeFn taskInvoke = nullptr;
            void *taskState = nullptr;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_workCv.wait(lock, [this, &seenGen]() {
                    return m_stop || m_generation != seenGen;
                });
                if (m_stop)
                {
                    return;
                }
                seenGen = m_generation;
                taskInvoke = m_taskInvoke;
                taskState = m_taskState;
            }

            if (taskInvoke)
            {
                try
                {
                    taskInvoke(taskState, workerIdx);
                }
                catch (...)
                {
                }
            }

            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_activeWorkers > 0u)
                {
                    --m_activeWorkers;
                    if (m_activeWorkers == 0u)
                    {
                        m_doneCv.notify_all();
                    }
                }
            }
        }
    }

    using TaskInvokeFn = void (*)(void *, size_t);

    mutable std::mutex m_mutex;
    std::condition_variable m_workCv;
    std::condition_variable m_doneCv;
    std::vector<std::thread> m_workers;
    TaskInvokeFn m_taskInvoke = nullptr;
    void *m_taskState = nullptr;
    uint64_t m_generation = 0u;
    size_t m_activeWorkers = 0u;
    bool m_stop = false;
};

/// Single-thread latest-wins background scheduler (coalesces stale requests).
/// Used by QrayAudio to offload room ray probing off the main thread while allowing
/// synchronous invalidation/draining across map transitions.
class D3LatestJobWorker
{
public:
    D3LatestJobWorker() = default;
    ~D3LatestJobWorker() { Stop(); }

    D3LatestJobWorker(const D3LatestJobWorker &) = delete;
    D3LatestJobWorker &operator=(const D3LatestJobWorker &) = delete;

    void Start(std::function<void(uint64_t generation)> jobFn)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_running)
        {
            return;
        }
        m_jobFn = std::move(jobFn);
        m_stop = false;
        m_hasPending = false;
        m_inFlight = false;
        m_paused = false;
        m_running = true;
        m_thread = std::thread(&D3LatestJobWorker::RunLoop, this);
    }

    void Stop()
    {
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_running)
            {
                return;
            }
            m_stop = true;
            m_hasPending = false;
            ++m_generation;
            m_cv.notify_all();
            toJoin = std::move(m_thread);
            m_running = false;
        }
        if (toJoin.joinable())
        {
            toJoin.join();
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobFn = nullptr;
        m_inFlight = false;
    }

    bool IsRunning() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_running;
    }

    void Request()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_running || m_paused)
        {
            return;
        }
        m_hasPending = true;
        m_cv.notify_one();
    }

    /// Blocks until any active job completes, clears pending work, and bumps generation.
    uint64_t InvalidateAndWait(bool pauseAfter = false)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        ++m_generation;
        m_hasPending = false;
        if (pauseAfter)
        {
            m_paused = true;
        }
        m_doneCv.wait(lock, [this]() { return !m_inFlight; });
        return m_generation;
    }

    void Resume()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_paused = false;
    }

    uint64_t CurrentGeneration() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_generation;
    }

private:
    void RunLoop()
    {
        for (;;)
        {
            std::function<void(uint64_t)> fn;
            uint64_t gen = 0u;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this]() {
                    return m_stop || (m_hasPending && !m_paused);
                });
                if (m_stop)
                {
                    return;
                }
                m_hasPending = false;
                m_inFlight = true;
                gen = m_generation;
                fn = m_jobFn;
            }

            if (fn)
            {
                try
                {
                    fn(gen);
                }
                catch (...)
                {
                }
            }

            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_inFlight = false;
                m_doneCv.notify_all();
            }
        }
    }

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::condition_variable m_doneCv;
    std::thread m_thread;
    std::function<void(uint64_t)> m_jobFn;
    uint64_t m_generation = 1u;
    bool m_running = false;
    bool m_stop = false;
    bool m_hasPending = false;
    bool m_inFlight = false;
    bool m_paused = false;
};

/// Deterministically merges per-task output chunks in task order while enforcing a global budget.
template <typename Item, typename FadeFn>
inline uint32_t MergeD3BudgetedChunks(const std::vector<std::vector<Item>> &chunks,
                                        const std::vector<float> &fades,
                                        int32_t &budgetRemaining,
                                        std::vector<Item> &outItems,
                                        FadeFn &&applyFade)
{
    uint32_t totalEmitted = 0u;
    const size_t n = chunks.size();
    for (size_t i = 0; i < n; ++i)
    {
        const std::vector<Item> &chunk = chunks[i];
        if (chunk.empty() || budgetRemaining <= 0)
        {
            continue;
        }
        const float fade = (i < fades.size()) ? fades[i] : 1.0f;
        if (fade <= 0.0f)
        {
            continue;
        }
        const size_t take = std::min(chunk.size(), static_cast<size_t>(budgetRemaining));
        const size_t base = outItems.size();
        outItems.insert(outItems.end(), chunk.begin(), chunk.begin() + static_cast<ptrdiff_t>(take));
        budgetRemaining -= static_cast<int32_t>(take);
        totalEmitted += static_cast<uint32_t>(take);
        if (fade < 1.0f)
        {
            for (size_t k = 0; k < take; ++k)
            {
                applyFade(outItems[base + k], fade);
            }
        }
    }
    return totalEmitted;
}

template <typename Item, typename FadeFn>
inline uint32_t MergeD3PrioritizedBudgetedChunks(const std::vector<std::vector<Item>> &chunks,
                                                   const std::vector<float> &fades,
                                                   const std::vector<size_t> &order,
                                                   int32_t &budgetRemaining,
                                                   std::vector<Item> &outItems,
                                                   FadeFn &&applyFade)
{
    uint32_t totalEmitted = 0u;
    for (size_t i : order)
    {
        if (i >= chunks.size())
        {
            continue;
        }
        const std::vector<Item> &chunk = chunks[i];
        if (chunk.empty() || budgetRemaining <= 0)
        {
            continue;
        }
        const float fade = (i < fades.size()) ? fades[i] : 1.0f;
        if (fade <= 0.0f)
        {
            continue;
        }
        const size_t take = std::min(chunk.size(), static_cast<size_t>(budgetRemaining));
        const size_t base = outItems.size();
        outItems.insert(outItems.end(), chunk.begin(), chunk.begin() + static_cast<ptrdiff_t>(take));
        budgetRemaining -= static_cast<int32_t>(take);
        totalEmitted += static_cast<uint32_t>(take);
        if (fade < 1.0f)
        {
            for (size_t k = 0; k < take; ++k)
            {
                applyFade(outItems[base + k], fade);
            }
        }
    }
    return totalEmitted;
}

/// RAII guard pairing qrUploadLanePush/qrUploadLanePop on a pooled worker task.
/// Must be scope-bound on the worker thread before returning to the pool (docs/concurrency.md §5.1).
class D3ScopedUploadLane
{
public:
    D3ScopedUploadLane(QrInstance instance, uint32_t lane)
        : m_instance(instance),
          m_active(instance != nullptr && qrUploadLanePush(instance, lane) == QR_SUCCESS)
    {
    }
    ~D3ScopedUploadLane()
    {
        if (m_active)
        {
            qrUploadLanePop(m_instance);
        }
    }
    D3ScopedUploadLane(const D3ScopedUploadLane &) = delete;
    D3ScopedUploadLane &operator=(const D3ScopedUploadLane &) = delete;
    bool Active() const { return m_active; }

private:
    QrInstance m_instance = nullptr;
    bool m_active = false;
};

/// RAII guard binding one deferred light upload slot [0, QR_MAX_DEFERRED_LIGHT_UPLOAD_SLOTS-1]
/// to the calling worker thread until scope exit (docs/concurrency.md §5.2).
class D3ScopedDeferredLightSlot
{
public:
    D3ScopedDeferredLightSlot(QrInstance instance, uint32_t slot)
        : m_instance(instance),
          m_active(instance != nullptr && slot < QR_MAX_DEFERRED_LIGHT_UPLOAD_SLOTS &&
                   qrBeginDeferredLightUploads(instance, slot) == QR_SUCCESS)
    {
    }
    ~D3ScopedDeferredLightSlot()
    {
        if (m_active)
        {
            qrEndDeferredLightUploads(m_instance);
        }
    }
    D3ScopedDeferredLightSlot(const D3ScopedDeferredLightSlot &) = delete;
    D3ScopedDeferredLightSlot &operator=(const D3ScopedDeferredLightSlot &) = delete;
    bool Active() const { return m_active; }

private:
    QrInstance m_instance = nullptr;
    bool m_active = false;
};

#endif // __D3_WORKER_POOL_H__
