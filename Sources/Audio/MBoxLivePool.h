#pragma once

#include "MBoxPreRenderer.h"
#include "../MBoxRealtime.h"

#include <juce_audio_basics/juce_audio_basics.h>

#include <atomic>
#include <memory>
#include <vector>

//==============================================================================
// A small real-time thread pool for the renderer's live strips (see MBoxRenderer.h, "Live
// strips in parallel"): N - 1 worker threads, plus the thread that calls run() (the audio
// thread), which takes jobs too.
//
// run() hands out the jobs [0, numJobs) through one atomic word (the block's epoch, its job
// count and the next job), which every thread claims from with a compare-and-swap: no lock and
// no allocation. Each job runs exactly once. The caller takes jobs until none is left, then
// spins until the jobs the workers took have finished: it never waits for a worker that hasn't
// taken a job (a sleeping or late worker finds nothing left and goes back to waiting). When
// run() returns, no job of that call is running or will run.
//
// Workers idle by spinning (spinMicros, with a CPU pause instruction), then sleep on their own
// MBoxWakeSignal; run() signals only the sleeping ones (one semaphore post each, at most once
// per call). They keep nothing from one call to the next: a worker reads the job function and
// its context only after it claimed a job of the current call, while the caller waits for it.
//
// Threads (start()): real-time when asked (a device runs) and permitted, otherwise high priority.
// - macOS: Thread::startRealtimeThread with the buffer's period (a time-constraint policy), then
//   each worker joins the device's audio workgroup (when given) from its own thread, and leaves
//   it when it stops.
// - Windows: highest priority, then MMCSS "Pro Audio" (avrt.dll) from the worker itself. (JUCE's
//   real-time threads raise the whole process to REALTIME_PRIORITY_CLASS there: not used.)
// - Linux: SCHED_RR through Thread::startRealtimeThread; without the rights (no rtprio limit),
//   high priority, with a log line.
// The workers flush denormals to zero, as the audio thread does while it renders.
//==============================================================================
class MBoxLivePool
{
public:
    static constexpr int maxThreads = 8;
    static constexpr int maxJobs = 0xffff;
    static constexpr int defaultSpinMicros = 80;

    using JobFunction = void (*) (void* context, int job) noexcept;

    struct Options
    {
        int m_threads { 2 };                 // the calling thread included: 2 to maxThreads (fewer: no worker)
        bool m_realtime { false };           // real-time threads (a device runs), otherwise high priority
        int m_bufferSize { 256 };            // the device's buffer, for the real-time period
        double m_sampleRate { 44100.0 };
        juce::AudioWorkgroup m_workgroup;    // the device's (macOS), joined by every worker; may be empty
        int m_spinMicros { defaultSpinMicros };
    };

    MBoxLivePool();
    ~MBoxLivePool();

    // Starts the workers (stopping any first). Not on the audio thread, and not while run() runs.
    void start (const Options& options);
    // Stops and joins the workers (they leave the workgroup). Same threads as start().
    void stop();

    // The threads run() uses, the caller included: 1 when no worker runs. Any thread.
    int getNumThreads() const noexcept  { return m_numThreads.load (std::memory_order_relaxed); }
    // How many workers joined an audio workgroup, and how many run at real-time priority (their
    // own report, once started). Any thread.
    int getWorkgroupMembers() const noexcept  { return m_workgroupMembers.load (std::memory_order_relaxed); }
    int getRealtimeWorkers() const noexcept   { return m_realtimeWorkers.load (std::memory_order_relaxed); }

    //==========================================================================
    // The calling thread (the audio thread): runs function (context, job) for every job in
    // [0, numJobs) (at most maxJobs), each exactly once, on this thread and the workers, and
    // returns once all have finished. Returns how many jobs this thread ran.
    int run (JobFunction function, void* context, int numJobs) noexcept MBOX_NONBLOCKING;

    //==========================================================================
    // Test hooks (any thread): workers that never take a job, and a worker (0-based) that spins
    // for some microseconds before each job it takes (-1: none)
    void setWorkersIgnoreJobs (bool ignore) noexcept           { m_ignoreJobs.store (ignore, std::memory_order_relaxed); }
    void setWorkerDelay (int worker, int micros) noexcept;

    // The worker threads (private, MBoxLivePool.cpp)
    struct Worker;

private:
    class WorkerThread;

    static std::uint64_t pack (std::uint32_t epoch, int numJobs, int next) noexcept
    {
        return ((std::uint64_t) epoch << 32) | ((std::uint64_t) (std::uint32_t) numJobs << 16) | (std::uint64_t) (std::uint32_t) next;
    }

    int claim (std::uint32_t epoch) noexcept;
    void workerLoop (Worker& worker) noexcept;
    void runJobs (Worker& worker, std::uint32_t epoch) noexcept;

    // The current call: the epoch (bits 63-32), its job count (31-16) and the next job (15-0)
    std::atomic<std::uint64_t> m_state { 0 };
    std::atomic<int> m_done { 0 };      // jobs the workers finished in the current call
    JobFunction m_function { nullptr }; // read by a worker only after it claimed a job
    void* m_context { nullptr };
    std::uint32_t m_epoch { 0 };        // the caller's

    Options m_options;
    std::vector<std::unique_ptr<Worker>> m_workers;
    std::atomic<int> m_numThreads { 1 };
    std::atomic<int> m_workgroupMembers { 0 }, m_realtimeWorkers { 0 };
    std::atomic<bool> m_ignoreJobs { false };
    std::atomic<int> m_delayedWorker { -1 }, m_delayMicros { 0 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxLivePool)
};
