#include "MBoxRenderScenario.h"
#include "MBoxCoreAudio.h"
#include "Audio/MBoxAudioEngine.h"

#include <chrono>
#include <thread>

//==============================================================================
// The live strips' pool (MBoxLivePool, MBoxRenderer::setLiveThreads): the pool's mechanics on
// their own, the renderer's output with the pool bit for bit the serial one (whatever thread ran
// which strip, with workers delayed or never taking a job), players replaced and unloaded while
// it runs, and MBoxCoreAudio destroyed while playing with it.
//==============================================================================
using namespace MBoxRenderScenario;

namespace
{
    // Sanitized builds run several times slower: fewer repetitions there
    constexpr bool isSanitized()
    {
       #if defined (__has_feature)
        #if __has_feature (thread_sanitizer) || __has_feature (address_sanitizer) || __has_feature (realtime_sanitizer)
         return true;
        #endif
       #endif
       #if defined (__SANITIZE_THREAD__) || defined (__SANITIZE_ADDRESS__)
        return true;
       #else
        return false;
       #endif
    }

    constexpr int maxTestJobs = 64;

    // What the pool tests' jobs record: how often each job ran, how many run now, and a little
    // work each (a spin of spinNanos)
    struct JobRecord
    {
        std::array<std::atomic<int>, maxTestJobs> m_counts {};
        std::atomic<int> m_inFlight { 0 };
        std::atomic<int> m_spinNanos { 0 };

        void reset()
        {
            for (auto& count : m_counts)
                count.store (0);
        }

        static void job (void* context, int index) noexcept
        {
            auto& record = *static_cast<JobRecord*> (context);
            record.m_inFlight.fetch_add (1);
            record.m_counts[(size_t) index].fetch_add (1);

            if (const auto nanos = record.m_spinNanos.load(); nanos > 0)
            {
                const auto end = std::chrono::steady_clock::now() + std::chrono::nanoseconds (nanos);

                while (std::chrono::steady_clock::now() < end) {}
            }

            record.m_inFlight.fetch_sub (1);
        }
    };

    MBoxLivePool::Options poolOptions (int threads, bool realtime = false)
    {
        MBoxLivePool::Options options;
        options.m_threads = threads;
        options.m_realtime = realtime;
        options.m_bufferSize = 64;
        return options;
    }

    // The renderer set up with the pool (no threshold: parallel whenever 2 strips or more work)
    std::function<void (MBoxRenderer&)> withPool (int threads, float thresholdUs = 0.0f,
                                                  std::function<void (MBoxLivePool&)> hook = {})
    {
        return [=] (MBoxRenderer& renderer)
        {
            renderer.setLiveThreads ({ threads, thresholdUs });
            renderer.startLivePool (64, sampleRate, {}, false);

            if (hook)
                hook (renderer.getLivePool());
        };
    }
}

class MBoxLivePoolTests final : public juce::UnitTest
{
public:
    MBoxLivePoolTests() : juce::UnitTest ("MBoxLivePool", "MBox") {}

    void runTest() override
    {
        testMechanics();
        testWorkersThatDontHelp();
        testStartStop();
        testRealtimeThreads();
        testBitIdentity();
        testLifetime();
        testCoreShutdown();
    }

private:
    // Runs random calls on a pool and checks each job ran exactly once, and none ran after the
    // call returned. Returns the jobs the workers took.
    int runRandomCalls (MBoxLivePool& pool, JobRecord& record, int numCalls, juce::Random& random, bool& correct)
    {
        int workerJobs = 0;

        for (int call = 0; call < numCalls; ++call)
        {
            const auto numJobs = random.nextInt (maxTestJobs + 1);
            record.reset();
            const auto ran = pool.run (&JobRecord::job, &record, numJobs);
            workerJobs += numJobs - ran;
            correct = correct && ran >= 0 && ran <= numJobs && record.m_inFlight.load() == 0;

            for (int job = 0; job < maxTestJobs; ++job)
                correct = correct && record.m_counts[(size_t) job].load() == (job < numJobs ? 1 : 0);

            // Now and then the workers fall asleep between calls (the wake-up path)
            if (call % 97 == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (1));
        }

        // Nothing runs after the last call returned
        std::array<int, maxTestJobs> counts {};

        for (int job = 0; job < maxTestJobs; ++job)
            counts[(size_t) job] = record.m_counts[(size_t) job].load();

        std::this_thread::sleep_for (std::chrono::milliseconds (5));

        for (int job = 0; job < maxTestJobs; ++job)
            correct = correct && record.m_counts[(size_t) job].load() == counts[(size_t) job];

        return workerJobs;
    }

    //==========================================================================
    void testMechanics()
    {
        beginTest ("Every job runs exactly once per call, and none after it returns");

        juce::Random random (42);
        JobRecord record;
        const auto numCalls = isSanitized() ? 300 : 3000;

        for (const auto threads : { 2, 3, 4, 8 })
        {
            MBoxLivePool pool;
            pool.start (poolOptions (threads));
            expectEquals (pool.getNumThreads(), threads);

            bool correct = true;
            record.m_spinNanos = 0;
            runRandomCalls (pool, record, numCalls, random, correct);

            // Jobs with some work: the workers take their share
            record.m_spinNanos = 3000;
            const auto workerJobs = runRandomCalls (pool, record, numCalls / 10, random, correct);
            expect (correct, juce::String (threads) + " threads");
            expectGreaterThan (workerJobs, 0, juce::String (threads) + " threads: the workers took jobs");
        }

        // Zero jobs, and one: nothing to share
        MBoxLivePool pool;
        pool.start (poolOptions (4));
        record.reset();
        expectEquals (pool.run (&JobRecord::job, &record, 0), 0);
        expectEquals (pool.run (&JobRecord::job, &record, 1), 1);
        expectEquals (record.m_counts[0].load(), 1);
        expectEquals (record.m_counts[1].load(), 0);
    }

    //==========================================================================
    void testWorkersThatDontHelp()
    {
        beginTest ("A worker that never takes a job, or takes one late, doesn't stall a call");

        juce::Random random (7);
        JobRecord record;
        record.m_spinNanos = 1000;
        MBoxLivePool pool;
        pool.start (poolOptions (4));

        // Never: the caller runs everything
        pool.setWorkersIgnoreJobs (true);
        bool correct = true;
        expectEquals (runRandomCalls (pool, record, 200, random, correct), 0);
        expect (correct, "workers ignoring the jobs");
        pool.setWorkersIgnoreJobs (false);

        // One worker waits 200 us before each job it takes: the call waits for that job only
        pool.setWorkerDelay (0, 200);
        runRandomCalls (pool, record, 200, random, correct);
        expect (correct, "a delayed worker");
        pool.setWorkerDelay (-1, 0);
    }

    //==========================================================================
    void testStartStop()
    {
        beginTest ("The pool starts, stops and starts again; stopped, the caller runs every job");

        JobRecord record;
        MBoxLivePool pool;
        expectEquals (pool.getNumThreads(), 1);
        record.reset();
        expectEquals (pool.run (&JobRecord::job, &record, 10), 10);

        for (int round = 0; round < 5; ++round)
        {
            pool.start (poolOptions (2 + round % 3));
            expectEquals (pool.getNumThreads(), 2 + round % 3);
            record.reset();
            pool.run (&JobRecord::job, &record, 12);
            expectEquals (record.m_counts[11].load(), 1);

            if (round % 2 == 0)
            {
                pool.stop();
                expectEquals (pool.getNumThreads(), 1);
                record.reset();
                expectEquals (pool.run (&JobRecord::job, &record, 5), 5);
            }
        }

        // One thread is no pool
        pool.start (poolOptions (1));
        expectEquals (pool.getNumThreads(), 1);
    }

    //==========================================================================
    void testRealtimeThreads()
    {
        beginTest ("Real-time workers start (macOS: a time-constraint policy; elsewhere where permitted)");

        MBoxLivePool pool;
        pool.start (poolOptions (3, true));
        expectEquals (pool.getNumThreads(), 3);

        JobRecord record;
        juce::Random random (3);
        bool correct = true;
        runRandomCalls (pool, record, 300, random, correct);
        expect (correct);

       #if JUCE_MAC || JUCE_WINDOWS
        // (Windows: MMCSS. Linux may refuse SCHED_RR to an unprivileged process: high priority then.)
        expect (MBoxTest::waitUntil ([&] { return pool.getRealtimeWorkers() == 2; }, 2000), "real-time workers");
       #endif
    }

    //==========================================================================
    // The golden scenario (every part of the renderer: slot switches with their crossfades and
    // holds, an alignment group, the master bypass, DI outputs, monitoring, the flush after a
    // stop, odd block sizes from 1 to 512) with the pool at 2, 3 and 4 threads, several times
    // (the scheduling varies), with perturbed workers and with pre-rendering: always the serial
    // output, bit for bit
    void testBitIdentity()
    {
        beginTest ("The output with the pool is the serial one, bit for bit");

        const auto serial = renderGoldenScenario ({});
        expect (! serial.empty(), "the scenario rendered");

        MBoxRenderer::LiveStats stats;
        const auto keepStats = [&stats] (MBoxRenderer& renderer) { stats = renderer.getLiveStats(); };
        const auto repetitions = isSanitized() ? 1 : 3;

        for (int repetition = 0; repetition < repetitions; ++repetition)
        {
            for (const auto threads : { 2, 3, 4 })
            {
                const auto output = renderGoldenScenario ({}, keepStats, withPool (threads));
                expect (output == serial, juce::String (threads) + " threads, run " + juce::String (repetition + 1));
                expectGreaterThan ((int) stats.m_parallelStages, 0, "the pool ran the strips");
                expectGreaterThan ((int) stats.m_workerJobs, 0, "the workers took strips");
            }
        }

        // The automatic serial rule switching between the two as the load moves
        expect (renderGoldenScenario ({}, keepStats, withPool (3, 5.0f)) == serial, "with the automatic serial rule");

        // Workers that never take a job: the audio thread runs every strip
        expect (renderGoldenScenario ({}, keepStats, withPool (3, 0.0f, [] (MBoxLivePool& pool) { pool.setWorkersIgnoreJobs (true); })) == serial,
                "workers ignoring the jobs");
        expectEquals ((int) stats.m_workerJobs, 0);

        // A worker taking its jobs late: the join order holds
        expect (renderGoldenScenario ({}, keepStats, withPool (4, 0.0f, [] (MBoxLivePool& pool) { pool.setWorkerDelay (0, 40); })) == serial,
                "a delayed worker");

        // Pre-rendered (on demand: bit-identical to the inline path) with the pool
        MBoxRenderer::PreRenderOptions onDemand;
        onDemand.m_mode = MBoxRenderer::PreRenderMode::OnDemand;
        expect (renderGoldenScenario (onDemand, keepStats, withPool (3)) == serial, "pre-rendered, with the pool");
    }

    //==========================================================================
    // An audio thread renders 64-frame blocks as fast as it can while this (message) thread
    // replaces the player (full builds, single-song rebuilds), unloads it, changes songs and
    // moves the transport: the pool's workers never touch a freed player (ThreadSanitizer and
    // AddressSanitizer runs check it)
    void testLifetime()
    {
        beginTest ("Players replaced and unloaded while the pool runs at 64 frames");

        MBoxRenderer renderer;
        renderer.setLiveThreads ({ 3, 0.0f });
        renderer.startLivePool (64, sampleRate, {}, false);

        ScenarioOptions options;
        options.m_secondSong = true;
        options.m_wavTracks = 2;
        options.m_liveInputs = 6;
        options.m_infoMidiDmx = false;
        options.m_slotSwitches = true;

        std::vector<std::unique_ptr<Scenario>> scenarios;
        scenarios.push_back (buildScenario (renderer, options));
        expect (scenarios.back() != nullptr);

        if (scenarios.back() == nullptr)
            return;

        renderer.play();

        std::atomic<bool> stopAudio { false };
        std::atomic<std::int64_t> renderedFrames { 0 };

        std::thread audio ([&]
        {
            InputSignal input (44100);
            juce::AudioBuffer<float> outputs (numOutputs, 64);

            while (! stopAudio.load())
            {
                const auto frame = renderedFrames.load();
                renderer.process (input.at (frame, 64), numInputs, outputs.getArrayOfWritePointers(), numOutputs, 64);
                renderedFrames.store (frame + 64);

                // About 4 times real time: several seconds of audio in a couple of seconds
                std::this_thread::sleep_for (std::chrono::microseconds (300));
            }
        });

        const auto banks = createDefaultBanks();
        MBoxRig rig;
        rig.m_insertLatencyBudget = options.m_insertBudget;
        const auto runSteps = isSanitized() ? 30 : 60;
        int rebuilt = 0, built = 1, unloaded = 0;

        for (int step = 0; step < runSteps; ++step)
        {
            auto& scenario = *scenarios.back();
            const auto* published = renderer.getPublishedPlayer();
            const bool loaded = published != nullptr && ! published->m_songs.empty();

            switch (step % 8)
            {
                case 0:  renderer.play(); break;
                case 1:
                    if (loaded)
                    {
                        const MBoxPlayerBuildContext context { scenario.m_clips, nullptr, banks, rig, sampleRate, MBoxRenderer::maxChunkSize,
                                                               0.0, {}, {}, {} };
                        juce::String error;

                        if (auto player = rebuildSongPlayer (*scenario.m_playlist, "A", *published, context, error))
                        {
                            renderer.publish (std::move (player));
                            ++rebuilt;
                        }
                    }
                    break;
                case 2:  renderer.selectSong (1); renderer.play(); break;
                case 3:  renderer.playFrom (bar + 17 * step); break;
                case 4:
                    scenarios.push_back (buildScenario (renderer, options));
                    ++built;
                    break;
                case 5:  renderer.selectSong (0); renderer.play(); break;
                case 6:
                    if (step % 16 == 6)
                    {
                        renderer.publish (nullptr);
                        ++unloaded;
                    }
                    else
                    {
                        renderer.stop();
                    }
                    break;
                case 7:
                    if (! loaded)
                    {
                        scenarios.push_back (buildScenario (renderer, options));
                        ++built;
                    }
                    renderer.play();
                    break;
                default: break;
            }

            std::this_thread::sleep_for (std::chrono::milliseconds (20));
            renderer.collectGarbage();
        }

        stopAudio = true;
        audio.join();

        const auto stats = renderer.getLiveStats();
        std::printf ("\nMBoxLivePool lifetime: %.1f s of audio, %d full builds, %d rebuilds, %d unloads, %llu stages (%llu parallel), %llu worker jobs\n",
                     (double) renderedFrames.load() / sampleRate, built, rebuilt, unloaded, (unsigned long long) stats.m_stages,
                     (unsigned long long) stats.m_parallelStages, (unsigned long long) stats.m_workerJobs);
        expectGreaterThan (rebuilt, 0);
        expectGreaterThan (unloaded, 0);
        expectGreaterThan ((int) stats.m_workerJobs, 0);
        expectGreaterThan ((double) renderedFrames.load(), 2.0 * sampleRate);
    }

    //==========================================================================
    // MBoxCoreAudio runs the pool with its (null) device, reports it, and shuts down while
    // playing: the device thread stops, then the pool
    void testCoreShutdown()
    {
        beginTest ("MBoxCoreAudio runs the live pool, reports it, and shuts down while playing");

        MBoxTest::TemporaryDirectory temp;
        MBoxCoreOptions options;
        options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
        options.m_tcpPort = 0;
        options.m_openAudioDevice = false;
        options.m_liveThreads = 3;

        MBoxCoreAudio core (options);
        expect (core.addPlaylist ("Set").wasOk());
        expect (core.addSong ("Set", "Song").wasOk());
        auto* song = core.getSongInstance ("Set", "Song");

        for (int i = 0; i < 4; ++i)
        {
            auto live = std::make_unique<MBoxPhysicalTrack> (0, "Live " + juce::String (i + 1));
            live->setPhysicalInput (1 + i % 2);
            expect (song->addTrack (std::move (live)).wasOk());
        }

        expect (core.songChanged ("Set", "Song").wasOk());
        expect (core.selectSong ("Set", "Song").wasOk());
        expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "Song"; }));

        // The dry strips are light: the automatic serial rule would keep them on the audio thread
        auto& renderer = core.getAudioEngine()->getRenderer();
        renderer.setLiveThreads ({ 3, 0.0f });
        expect (core.play().wasOk());

        expect (MBoxTest::waitUntil ([&] { const auto info = core.getPerformance(); return info.m_windowValid && info.m_liveParallel; }, 5000),
                "a window ran parallel");
        const auto info = core.getPerformance();
        expectEquals (info.m_liveThreads, 3);
        expectEquals (info.m_liveWorkgroupThreads, 0);
        expectGreaterThan (info.m_liveParallelShare, 0.5);
        expectGreaterOrEqual (info.m_liveWorkerShare, 0.0);
        expectLessOrEqual (info.m_liveWorkerShare, 1.0);
        expectEquals (core.getTransportInfo().m_state, std::string ("playing"));
        // (destroyed here, playing)
    }
};

static MBoxLivePoolTests livePoolTests;

//==============================================================================
// A manual check on a real device (run only when named; it opens the default audio device and
// plays silence): the live pool's workers start real-time and, on macOS, join the device's
// audio workgroup. Prints what MBoxCoreAudio reports.
//==============================================================================
class MBoxLivePoolDeviceTests final : public juce::UnitTest
{
public:
    MBoxLivePoolDeviceTests() : juce::UnitTest ("MBoxLivePoolDevice", "MBoxManual") {}

    void runTest() override
    {
        beginTest ("The live pool on the default device");

        MBoxTest::TemporaryDirectory temp;
        MBoxCoreOptions options;
        options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
        options.m_tcpPort = 0;
        options.m_liveThreads = 3;

        MBoxCoreAudio core (options);
        MBoxTest::waitUntil ([&] { return core.getPerformance().m_windowValid; }, 3000);
        const auto info = core.getPerformance();
        std::printf ("\nMBoxLivePoolDevice: device %d, buffer %d, live threads %d, in the workgroup %d, real-time workers %d\n",
                     (int) info.m_device, info.m_bufferSize, info.m_liveThreads, info.m_liveWorkgroupThreads,
                     core.getAudioEngine()->getRenderer().getLivePool().getRealtimeWorkers());

        expect (info.m_device, "a device opened");

        if (! info.m_device)
            return;

        expectEquals (info.m_liveThreads, 3);
        expectEquals (core.getAudioEngine()->getRenderer().getLivePool().getRealtimeWorkers(), 2);

       #if JUCE_MAC
        expectEquals (info.m_liveWorkgroupThreads, 2);
       #endif

        measureOnDevice (core);
    }

private:
    // The benchmark's amp-slot scenarios rendered by the device (its outputs unrouted: silent),
    // the recorded tracks pre-rendered by the core's worker, at each buffer size and thread
    // count: the callback's mean and maximum from MBoxCoreAudio's telemetry, over 3 windows
    void measureOnDevice (MBoxCoreAudio& core)
    {
        auto& engine = *core.getAudioEngine();
        auto& renderer = engine.getRenderer();

        ScenarioOptions fullAmps;
        fullAmps.m_ampSlots = true;
        fullAmps.m_diOutputs = false;
        ScenarioOptions liveAmps = fullAmps;
        liveAmps.m_wavTracks = 0;
        liveAmps.m_liveInserts = false;
        liveAmps.m_infoMidiDmx = false;
        liveAmps.m_metronome = false;
        liveAmps.m_masters = false;

        const std::pair<const char*, ScenarioOptions> variants[] { { "full playlist, amp slots, pre-rendered", fullAmps },
                                                                   { "8 live inputs, amp slots", liveAmps } };

        std::printf ("\n%-40s %6s %7s %10s %10s %8s %9s %9s %9s\n", "on the device (callback)", "block", "threads", "mean us", "max us",
                     "load %", "overruns", "parallel", "workers");

        for (const auto& [name, options] : variants)
        {
            for (int bus = 1; bus <= numberOfMixBus; ++bus)
                renderer.setBus (bus, { -1, -1 }, 0.0, 0.0, 0.0);   // nothing reaches the outputs

            const auto scenario = buildScenario (renderer, options);
            renderer.play();

            for (const auto threads : { 1, 2, 3, 4 })
            {
                renderer.setLiveThreads ({ threads, 0.0f });

                for (const auto block : { 32, 64, 128 })
                {
                    // (A new buffer size restarts the device, and the pool with the new options)
                    if (! engine.setBufferSize (block).wasOk())
                        continue;

                    // From the start each time (the song lasts 22 s), then the restart and the start settled
                    renderer.playFrom (0);
                    MBoxTest::waitUntil ([] { return false; }, 1500);
                    core.resetPerformance();
                    double mean = 0.0, maximum = 0.0, parallel = 0.0, workers = 0.0;
                    int windows = 0;
                    std::int64_t lastBlocks = -1;

                    while (windows < 3)
                    {
                        MBoxTest::waitUntil ([] { return false; }, 1100);
                        const auto info = core.getPerformance();

                        if (! info.m_windowValid || info.m_blocks == lastBlocks)
                            continue;

                        lastBlocks = info.m_blocks;
                        mean += info.m_callbackMeanUs;
                        maximum = juce::jmax (maximum, info.m_callbackMaxUs);
                        parallel += info.m_liveParallelShare;
                        workers += info.m_liveWorkerShare;
                        ++windows;
                    }

                    const auto info = core.getPerformance();
                    const auto periodUs = 1.0e6 * block / sampleRate;
                    expect (renderer.getStatus().m_state == TransportState::Playing, "still playing");
                    std::printf ("%-40s %6d %7d %10.2f %10.2f %8.2f %9d %9.2f %9.2f\n", name, info.m_bufferSize, info.m_liveThreads,
                                 mean / windows, maximum, 100.0 * mean / windows / periodUs, (int) info.m_overruns,
                                 parallel / windows, workers / windows);
                }
            }

            renderer.stop();
            MBoxTest::waitUntil ([] { return false; }, 300);
            renderer.publish (nullptr);
            MBoxTest::waitUntil ([&] { renderer.collectGarbage(); return false; }, 500);
        }
    }
};

static MBoxLivePoolDeviceTests livePoolDeviceTests;
