#include "coop/work/blocking_pool.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <sched.h>

#include "coop/topology.h"

namespace coop
{
namespace work
{

namespace
{

void ConfigureBlockingWorkerThread(char const* prefix, size_t workerIndex) noexcept
{
    char threadName[16]{};
    char const* base = (prefix && prefix[0] != '\0') ? prefix : "coop-bg";
    // Format "<prefix>-<idx>" truncated cleanly to Linux's 15-byte TASK_COMM_LEN limit.
    //
    char suffix[16]{};
    int const suffixLen = std::snprintf(suffix, sizeof(suffix), "-%zu", workerIndex);
    if (suffixLen > 0 && static_cast<size_t>(suffixLen) < sizeof(threadName))
    {
        size_t const maxBase = sizeof(threadName) - 1 - static_cast<size_t>(suffixLen);
        size_t const baseLen = std::min(std::strlen(base), maxBase);
        std::memcpy(threadName, base, baseLen);
        std::memcpy(threadName + baseLen, suffix, static_cast<size_t>(suffixLen));
        threadName[baseLen + static_cast<size_t>(suffixLen)] = '\0';
    }
    else
    {
        std::snprintf(threadName, sizeof(threadName), "coop-bg-%zu", workerIndex);
    }
    (void)pthread_setname_np(pthread_self(), threadName);

    // If BlockingPool was constructed from inside a pinned Cooperator thread, pthread_create
    // inherited that single-CPU affinity mask. Restore the process-wide allowed CPU set cached by
    // GetTopology() so blocking workers never compete exclusively with the spawning Cooperator.
    //
    Topology const& topo = GetTopology();
    if (topo.cpus.size() > 1)
    {
        cpu_set_t mask;
        CPU_ZERO(&mask);
        bool anySet = false;
        for (CpuInfo const& cpu : topo.cpus)
        {
            if (cpu.cpu_id >= 0 && cpu.cpu_id < CPU_SETSIZE)
            {
                CPU_SET(cpu.cpu_id, &mask);
                anySet = true;
            }
        }
        if (anySet)
        {
            (void)pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask);
        }
    }
}

} // end anonymous namespace

BlockingPool::BlockingPool(size_t numThreads, char const* namePrefix)
: m_numThreads(std::max<size_t>(1, numThreads))
{
    char const* src = (namePrefix && namePrefix[0] != '\0') ? namePrefix : "coop-bg";
    std::strncpy(m_namePrefix, src, sizeof(m_namePrefix) - 1);
    m_namePrefix[sizeof(m_namePrefix) - 1] = '\0';

    // Sample process topology before spawning threads in case GetTopology() has not been called yet
    // and we are currently on an unpinned startup thread.
    //
    (void)GetTopology();

    m_threads = std::make_unique<std::thread[]>(m_numThreads);
    size_t started = 0;
    try
    {
        for (; started < m_numThreads; ++started)
        {
            m_threads[started] = std::thread([this, started]() noexcept
            {
                WorkerLoop(started);
            });
        }
    }
    catch (...)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_accepting.store(false, std::memory_order_release);
        }
        m_cv.notify_all();
        for (size_t i = 0; i < started; ++i)
        {
            if (m_threads[i].joinable())
            {
                m_threads[i].join();
            }
        }
        throw;
    }
}

BlockingPool::~BlockingPool()
{
    Shutdown();
}

void BlockingPool::Shutdown() noexcept
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_accepting.store(false, std::memory_order_release);
    }
    m_cv.notify_all();

    std::lock_guard<std::mutex> joinLock(m_joinMutex);
    if (m_joined)
    {
        return;
    }
    m_joined = true;

    std::thread::id const selfId = std::this_thread::get_id();
    for (size_t i = 0; i < m_numThreads; ++i)
    {
        if (m_threads[i].joinable())
        {
            if (m_threads[i].get_id() == selfId)
            {
                m_threads[i].detach();
            }
            else
            {
                m_threads[i].join();
            }
        }
    }
}

size_t BlockingPool::QueuedTasks() const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_queuedCount;
}

bool BlockingPool::TryEnqueue(detail::BlockingJobNode* node) noexcept
{
    assert(node != nullptr && node->m_execute != nullptr && !node->m_enqueued);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_accepting.load(std::memory_order_relaxed))
        {
            return false;
        }

        node->m_prev = m_tail;
        node->m_next = nullptr;
        node->m_enqueued = true;
        node->m_state.store(detail::BlockingJobState::Queued, std::memory_order_relaxed);

        if (m_tail != nullptr)
        {
            m_tail->m_next = node;
        }
        else
        {
            m_head = node;
        }
        m_tail = node;
        ++m_queuedCount;
    }

    m_cv.notify_one();
    return true;
}

bool BlockingPool::TryCancel(detail::BlockingJobNode* node) noexcept
{
    assert(node != nullptr);
    if (node->m_state.load(std::memory_order_acquire) != detail::BlockingJobState::Queued)
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!node->m_enqueued)
    {
        return false;
    }

    if (node->m_prev != nullptr)
    {
        node->m_prev->m_next = node->m_next;
    }
    else
    {
        m_head = node->m_next;
    }

    if (node->m_next != nullptr)
    {
        node->m_next->m_prev = node->m_prev;
    }
    else
    {
        m_tail = node->m_prev;
    }

    node->m_prev = nullptr;
    node->m_next = nullptr;
    node->m_enqueued = false;
    --m_queuedCount;
    node->m_state.store(detail::BlockingJobState::Cancelled, std::memory_order_release);
    return true;
}

void BlockingPool::WorkerLoop(size_t workerIndex) noexcept
{
    assert(Cooperator::thread_cooperator == nullptr);
    ConfigureBlockingWorkerThread(m_namePrefix, workerIndex);

    for (;;)
    {
        detail::BlockingJobNode* job = nullptr;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this]() noexcept
            {
                return m_head != nullptr || !m_accepting.load(std::memory_order_relaxed);
            });

            if (m_head == nullptr)
            {
                return;
            }

            job = m_head;
            m_head = job->m_next;
            if (m_head != nullptr)
            {
                m_head->m_prev = nullptr;
            }
            else
            {
                m_tail = nullptr;
            }

            job->m_prev = nullptr;
            job->m_next = nullptr;
            job->m_enqueued = false;
            --m_queuedCount;
            job->m_state.store(detail::BlockingJobState::Running, std::memory_order_release);
        }

        auto const exec = job->m_execute;
        // `exec(job)` runs the user callable, updates CompletedTasks(), and signals the job's
        // completion latch as its final memory touch. Do not dereference `job` after `exec(job)`.
        //
        exec(job);
    }
}

} // end namespace work
} // end namespace coop
