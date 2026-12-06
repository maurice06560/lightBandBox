#include "MBoxLivePool.h"

#include <chrono>

#if defined (__x86_64__) || defined (_M_X64) || defined (__i386__) || defined (_M_IX86)
 #include <immintrin.h>
#elif defined (_M_ARM64) || defined (_M_ARM)
 #include <intrin.h>
#endif

#if JUCE_WINDOWS
 #include <windows.h>
#endif

namespace
{
    constexpr int sleepTimeoutMs = 100;   // a sleeping worker also checks for its stop this often
    constexpr int realtimePriority = 8;   // Thread::RealtimeOptions, 0 to 10 (Linux: SCHED_RR)

    // Tells the CPU this thread is spinning (cheaper for the sibling hyper-thread, less power)
    inline void cpuPause() noexcept
    {
       #if defined (__x86_64__) || defined (_M_X64) || defined (__i386__) || defined (_M_IX86)
        _mm_pause();
       #elif defined (_M_ARM64) || defined (_M_ARM)
        __yield();
       #elif defined (__aarch64__) || defined (__arm__)
        __asm__ __volatile__ ("yield");
       #endif
    }

    inline std::uint32_t epochOf (std::uint64_t state) noexcept  { return (std::uint32_t) (state >> 32); }
    inline int numJobsOf (std::uint64_t state) noexcept          { return (int) ((state >> 16) & 0xffff); }
    inline int nextOf (std::uint64_t state) noexcept             { return (int) (state & 0xffff); }

    // Spins for a number of microseconds (a test hook: no system call)
    void spinFor (int micros) noexcept
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds (micros);

        while (std::chrono::steady_clock::now() < end)
            cpuPause();
    }

   #if JUCE_WINDOWS
    // MMCSS "Pro Audio" for the calling thread, through avrt.dll (loaded at run time, as JUCE's
    // WASAPI device does); reverted when destroyed
    struct ScopedMmcss
    {
        ScopedMmcss()
        {
            m_library = LoadLibraryW (L"avrt.dll");

            if (m_library == nullptr)
                return;

            using SetFunction = HANDLE (WINAPI*) (LPCWSTR, LPDWORD);
            m_revert = (RevertFunction) (void*) GetProcAddress (m_library, "AvRevertMmThreadCharacteristics");

            if (auto set = (SetFunction) (void*) GetProcAddress (m_library, "AvSetMmThreadCharacteristicsW"))
            {
                DWORD taskIndex = 0;
                m_task = set (L"Pro Audio", &taskIndex);
            }
        }

        ~ScopedMmcss()
        {
            if (m_task != nullptr && m_revert != nullptr)
                m_revert (m_task);

            if (m_library != nullptr)
                FreeLibrary (m_library);
        }

        bool isActive() const noexcept  { return m_task != nullptr; }

        using RevertFunction = BOOL (WINAPI*) (HANDLE);
        HMODULE m_library { nullptr };
        HANDLE m_task { nullptr };
        RevertFunction m_revert { nullptr };
    };
   #endif
}

//==============================================================================
struct MBoxLivePool::Worker
{
    int m_index { 0 };
    std::atomic<bool> m_exit { false };
    std::atomic<bool> m_sleeping { false };
    MBoxWakeSignal m_wake;
    std::unique_ptr<WorkerThread> m_thread;
};

class MBoxLivePool::WorkerThread final : public juce::Thread
{
public:
    WorkerThread (MBoxLivePool& owner, Worker& worker)
        : juce::Thread ("MBox live " + juce::String (worker.m_index + 1)), m_owner (owner), m_worker (worker)
    {
    }

    ~WorkerThread() override
    {
        m_worker.m_exit.store (true);
        m_worker.m_wake.signal();
        stopThread (5000);
    }

private:
    void run() override
    {
        // The audio thread renders with denormals flushed (ScopedNoDenormals): the jobs must too,
        // or their output would differ (and be slow on x86)
        juce::FloatVectorOperations::disableDenormalisedNumberSupport (true);

        if (isRealtime())
            m_owner.m_realtimeWorkers.fetch_add (1);

       #if JUCE_WINDOWS
        const ScopedMmcss mmcss;

        if (mmcss.isActive())
            m_owner.m_realtimeWorkers.fetch_add (1);
       #endif

        // Joined from this thread, left when the token goes (at the end of run, on this thread)
        juce::WorkgroupToken token;

        if (m_owner.m_options.m_workgroup)
        {
            m_owner.m_options.m_workgroup.join (token);

            if (token)
                m_owner.m_workgroupMembers.fetch_add (1);
        }

        m_owner.workerLoop (m_worker);
    }

    MBoxLivePool& m_owner;
    Worker& m_worker;
};

//==============================================================================
MBoxLivePool::MBoxLivePool() = default;

MBoxLivePool::~MBoxLivePool()
{
    stop();
}

void MBoxLivePool::start (const Options& options)
{
    stop();

    m_options = options;
    m_options.m_threads = juce::jlimit (1, maxThreads, options.m_threads);
    m_workgroupMembers = 0;
    m_realtimeWorkers = 0;
    const auto periodMs = 1000.0 * juce::jmax (1, options.m_bufferSize) / juce::jmax (1.0, options.m_sampleRate);
    bool loggedFallback = false;

    for (int i = 0; i < m_options.m_threads - 1; ++i)
    {
        auto worker = std::make_unique<Worker>();
        worker->m_index = i;
        worker->m_thread = std::make_unique<WorkerThread> (*this, *worker);
        bool started = false;

        if (m_options.m_realtime)
        {
           #if JUCE_WINDOWS
            started = worker->m_thread->startThread (juce::Thread::Priority::highest);   // + MMCSS, from the worker
           #else
            started = worker->m_thread->startRealtimeThread (juce::Thread::RealtimeOptions {}
                                                                 .withPriority (realtimePriority)
                                                                 .withPeriodMs (periodMs)
                                                                 .withApproximateAudioProcessingTime (juce::jmax (1, options.m_bufferSize),
                                                                                                      juce::jmax (1.0, options.m_sampleRate)));

            if (! started && ! loggedFallback)
            {
                juce::Logger::writeToLog ("MBoxLivePool: real-time scheduling refused (no permission?): the live threads run at high priority");
                loggedFallback = true;
            }
           #endif
        }

        if (! started)
            started = worker->m_thread->startThread (m_options.m_realtime ? juce::Thread::Priority::highest : juce::Thread::Priority::high);

        if (! started)
        {
            juce::Logger::writeToLog ("MBoxLivePool: a live thread couldn't start");
            break;
        }

        m_workers.push_back (std::move (worker));
    }

    m_numThreads.store ((int) m_workers.size() + 1);
}

void MBoxLivePool::stop()
{
    m_numThreads.store (1);

    for (auto& worker : m_workers)
        worker->m_thread.reset();   // signals, stops and joins it

    m_workers.clear();
}

void MBoxLivePool::setWorkerDelay (int worker, int micros) noexcept
{
    m_delayMicros.store (micros, std::memory_order_relaxed);
    m_delayedWorker.store (worker, std::memory_order_relaxed);
}

//==============================================================================
// Any thread taking jobs: the next job of the call with this epoch, -1 when none is left (or
// the call has ended)
int MBoxLivePool::claim (std::uint32_t epoch) noexcept
{
    auto state = m_state.load (std::memory_order_acquire);

    for (;;)
    {
        if (epochOf (state) != epoch || nextOf (state) >= numJobsOf (state))
            return -1;

        if (m_state.compare_exchange_weak (state, state + 1, std::memory_order_acq_rel, std::memory_order_acquire))
            return nextOf (state);
    }
}

int MBoxLivePool::run (JobFunction function, void* context, int numJobs) noexcept MBOX_NONBLOCKING
{
    numJobs = juce::jlimit (0, maxJobs, numJobs);

    if (numJobs == 0)
        return 0;

    if (m_workers.empty() || numJobs == 1)
    {
        for (int job = 0; job < numJobs; ++job)
            function (context, job);

        return numJobs;
    }

    // Published by the state store (sequentially consistent, so a worker that announced it is
    // going to sleep either sees this call or is seen sleeping and signalled below)
    m_function = function;
    m_context = context;
    m_done.store (0, std::memory_order_relaxed);
    const auto epoch = ++m_epoch;
    m_state.store (pack (epoch, numJobs, 0), std::memory_order_seq_cst);

    for (auto& worker : m_workers)
        if (worker->m_sleeping.load (std::memory_order_seq_cst))
            worker->m_wake.signal();

    int ran = 0;

    for (auto job = claim (epoch); job >= 0; job = claim (epoch))
    {
        function (context, job);
        ++ran;
    }

    // Only the jobs the workers took are left: wait for those to finish
    while (m_done.load (std::memory_order_acquire) != numJobs - ran)
        cpuPause();

    return ran;
}

//==============================================================================
// Worker threads
//==============================================================================
void MBoxLivePool::workerLoop (Worker& worker) noexcept
{
    using Clock = std::chrono::steady_clock;
    const auto spin = std::chrono::microseconds (juce::jmax (0, m_options.m_spinMicros));
    auto seen = epochOf (m_state.load (std::memory_order_acquire));
    auto spinStart = Clock::now();

    while (! worker.m_exit.load (std::memory_order_relaxed))
    {
        for (int i = 0; i < 64; ++i)
        {
            if (const auto epoch = epochOf (m_state.load (std::memory_order_acquire)); epoch != seen)
            {
                seen = epoch;

                if (! m_ignoreJobs.load (std::memory_order_relaxed))
                    runJobs (worker, epoch);

                spinStart = Clock::now();
                break;
            }

            cpuPause();
        }

        if (Clock::now() - spinStart < spin)
            continue;

        // Nothing for a while: sleep until the next call signals (or the timeout)
        worker.m_sleeping.store (true, std::memory_order_seq_cst);

        if (epochOf (m_state.load (std::memory_order_seq_cst)) == seen && ! worker.m_exit.load())
            worker.m_wake.wait (sleepTimeoutMs);

        worker.m_sleeping.store (false, std::memory_order_relaxed);
        spinStart = Clock::now();
    }
}

void MBoxLivePool::runJobs (Worker& worker, std::uint32_t epoch) noexcept
{
    for (auto job = claim (epoch); job >= 0; job = claim (epoch))
    {
        if (m_delayedWorker.load (std::memory_order_relaxed) == worker.m_index)
            spinFor (m_delayMicros.load (std::memory_order_relaxed));

        // The call can't end before this job is done: its function and context hold until then
        m_function (m_context, job);
        m_done.fetch_add (1, std::memory_order_release);
    }
}
