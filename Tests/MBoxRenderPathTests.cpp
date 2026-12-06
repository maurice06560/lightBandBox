#include "MBoxRenderScenario.h"

#include <chrono>

//==============================================================================
// The renderer's per-block cost (MBoxBenchmark: run only when named, it prints timings) and
// its golden output (MBoxGoldenOutput: a long, varied scenario whose whole output is hashed).
//
// Golden output, the manual procedure: run `MBoxCoreTests MBoxGoldenOutput` with the
// environment variable MBOX_GOLDEN_OUTPUT set to a file path: the test writes every output
// sample (raw 32-bit floats, channel-interleaved per block) and the meters to that file. Do it
// before and after a change to the audio path and compare the two files with `cmp`: they must
// be identical when the change is meant to leave the output alone. The test also checks the
// hash against goldenHash, but only on macOS on ARM (where it was recorded): elsewhere the
// maths library (pan law) and the vector routines (fused multiply-add or not) round
// differently, so the hash is only printed there. A change that is meant to alter the output
// must update goldenHash. The test also renders the scenario pre-rendered on demand
// (MBoxRenderer::PreRenderMode::OnDemand) and expects the very same output. The benchmark's
// "pre-rendered" variants pump the workers between blocks (Manual mode) and time them apart.
//==============================================================================
using namespace MBoxRenderScenario;

//==============================================================================
// Benchmark: the time MBoxRenderer::process takes per block, offline, for a representative
// playlist and for variants isolating one part each. Prints a table; checks nothing.
//==============================================================================
class MBoxBenchmarkTests final : public juce::UnitTest
{
public:
    MBoxBenchmarkTests() : juce::UnitTest ("MBoxBenchmark", "MBoxBenchmark") {}

    void runTest() override
    {
        beginTest ("Renderer cost per block");

        // MBOX_BENCH_POOL_ONLY=1: only the live pool's table
        const auto poolOnly = juce::SystemStats::getEnvironmentVariable ("MBOX_BENCH_POOL_ONLY", {}).getIntValue() != 0;

        struct Variant
        {
            const char* m_name;
            ScenarioOptions m_options;
            bool m_preRendered { false };   // the recorded tracks rendered by a worker (pumped, timed apart)
        };

        ScenarioOptions full;
        ScenarioOptions fullLight;
        fullLight.m_pluginStages = 0;
        ScenarioOptions wavsPlain;
        wavsPlain.m_liveInputs = 0;
        wavsPlain.m_wavInserts = false;
        wavsPlain.m_infoMidiDmx = false;
        wavsPlain.m_metronome = false;
        wavsPlain.m_masters = false;
        ScenarioOptions wavsPadded = wavsPlain;
        wavsPadded.m_insertBudget = 256;
        ScenarioOptions liveDry;
        liveDry.m_wavTracks = 0;
        liveDry.m_slotPlugins = false;
        liveDry.m_liveInserts = false;
        liveDry.m_infoMidiDmx = false;
        liveDry.m_metronome = false;
        liveDry.m_masters = false;
        liveDry.m_diOutputs = false;
        ScenarioOptions liveSlots = liveDry;
        liveSlots.m_slotPlugins = true;
        ScenarioOptions empty = liveDry;
        empty.m_liveInputs = 0;

        const Variant variants[] { { "full playlist", full },
                                   { "full playlist, pre-rendered", full, true },
                                   { "full playlist, plugins only delay", fullLight },
                                   { "full, plugins only delay, pre-rendered", fullLight, true },
                                   { "8 WAVs, no insert, no read-ahead", wavsPlain },
                                   { "8 WAVs, no insert, padded to 256", wavsPadded },
                                   { "8 WAVs, padded to 256, pre-rendered", wavsPadded, true },
                                   { "8 live inputs, dry slot, settled", liveDry },
                                   { "8 live inputs, plugin slots, settled", liveSlots },
                                   { "empty song (buses and masters only)", empty } };

        if (! poolOnly)
        {
            std::printf ("\n%-40s %6s %10s %10s %8s %12s\n", "variant", "block", "mean us", "max us", "load %", "worker us");

            for (const auto& variant : variants)
                for (const auto blockSize : { 32, 64, 128 })
                    measure (variant.m_name, variant.m_options, blockSize, variant.m_preRendered);

            measureChains();
        }

        measureLivePool (full, liveSlots, liveDry);
    }

private:
    static constexpr int repetitions = 3;
    static constexpr int framesPerRun = 6 * 44100;

    // The best of a few runs (the lowest mean, and the lowest maximum). Pre-rendered: the
    // workers' work is pumped before each block (Manual mode, 40 ms ahead) and timed apart: the
    // audio thread's cost, then the workers' per block of audio.
    void measure (const char* name, const ScenarioOptions& options, int blockSize, bool preRendered)
    {
        double bestMean = 1.0e9, bestMax = 1.0e9, bestWorker = 1.0e9;
        InputSignal input (44100);
        std::vector<float> outputData ((size_t) (numOutputs * blockSize));
        std::array<float*, numOutputs> outputs {};

        for (int ch = 0; ch < numOutputs; ++ch)
            outputs[(size_t) ch] = outputData.data() + ch * blockSize;

        for (int run = 0; run < repetitions; ++run)
        {
            MBoxRenderer renderer;

            if (preRendered)
            {
                MBoxRenderer::PreRenderOptions manual;
                manual.m_mode = MBoxRenderer::PreRenderMode::Manual;
                renderer.setPreRender (manual);
            }

            const auto scenario = buildScenario (renderer, options);
            renderer.play();
            std::int64_t frame = 0;

            // Past the start (the priming, the fade-in) before timing
            for (; frame < 8192; frame += blockSize)
            {
                renderer.pumpPreRender();
                renderer.process (input.at (frame, blockSize), numInputs, outputs.data(), numOutputs, blockSize);
            }

            double total = 0.0, maximum = 0.0, worker = 0.0;
            const auto numBlocks = framesPerRun / blockSize;

            for (int block = 0; block < numBlocks; ++block, frame += blockSize)
            {
                const auto* in = input.at (frame, blockSize);
                const auto pumpStart = std::chrono::steady_clock::now();
                renderer.pumpPreRender();
                worker += std::chrono::duration<double, std::micro> (std::chrono::steady_clock::now() - pumpStart).count();
                const auto start = std::chrono::steady_clock::now();
                renderer.process (in, numInputs, outputs.data(), numOutputs, blockSize);
                const auto micros = std::chrono::duration<double, std::micro> (std::chrono::steady_clock::now() - start).count();
                total += micros;
                maximum = juce::jmax (maximum, micros);
            }

            bestMean = juce::jmin (bestMean, total / numBlocks);
            bestMax = juce::jmin (bestMax, maximum);
            bestWorker = juce::jmin (bestWorker, worker / numBlocks);
        }

        const auto period = 1.0e6 * blockSize / sampleRate;

        if (preRendered)
            std::printf ("%-40s %6d %10.2f %10.2f %8.2f %12.2f\n", name, blockSize, bestMean, bestMax, 100.0 * bestMean / period, bestWorker);
        else
            std::printf ("%-40s %6d %10.2f %10.2f %8.2f %12s\n", name, blockSize, bestMean, bestMax, 100.0 * bestMean / period, "-");
    }

    //==========================================================================
    // The live pool (MBoxRenderer::setLiveThreads): live inputs whose first slot plugin is an
    // amp simulator (AmpPlugin), at 1 (serial), 2, 3 and 4 threads. Each run renders on a real-time
    // thread, one block per buffer period as a device calls back (the pool's workers are real-time
    // too, and fall asleep between blocks as they would), and times process() alone. Light strips
    // show the automatic serial rule: with it (auto) and without it (forced). MBOX_BENCH_REALTIME=0
    // runs every thread at the highest normal priority instead (there is no audio workgroup here:
    // see MBoxLivePoolDevice for a real device).
    void measureLivePool (const ScenarioOptions& full, const ScenarioOptions& liveSlots, const ScenarioOptions& liveDry)
    {
        struct PoolVariant
        {
            const char* m_name;
            ScenarioOptions m_options;
            bool m_preRendered;
            std::vector<int> m_threads;
            float m_thresholdUs;
        };

        auto fullAmps = full;
        fullAmps.m_ampSlots = true;
        auto liveAmps = liveSlots;
        liveAmps.m_ampSlots = true;

        const PoolVariant variants[] {
            { "full playlist, amp slots, pre-rendered", fullAmps, true, { 1, 2, 3, 4 }, 0.0f },
            { "8 live inputs, amp slots", liveAmps, false, { 1, 2, 3, 4 }, 0.0f },
            { "8 live inputs, dry slot (auto)", liveDry, false, { 3 }, MBoxRenderer::defaultParallelThresholdUs },
            { "8 live inputs, dry slot (forced)", liveDry, false, { 1, 3 }, 0.0f },
        };

        std::printf ("\n%-40s %6s %7s %10s %10s %8s %9s %9s\n", "live pool (paced, real-time)", "block", "threads", "mean us", "max us",
                     "load %", "parallel", "workers");

        for (const auto& variant : variants)
            for (const auto blockSize : { 32, 64, 128 })
                for (const auto threads : variant.m_threads)
                    measurePooled (variant.m_name, variant.m_options, variant.m_preRendered, blockSize, threads, variant.m_thresholdUs);
    }

    void measurePooled (const char* name, const ScenarioOptions& options, bool preRendered, int blockSize, int threads, float thresholdUs)
    {
        constexpr int framesPerPooledRun = 2 * 44100;
        const auto periodUs = 1.0e6 * blockSize / sampleRate;
        double bestMean = 1.0e9, bestMax = 1.0e9, parallelShare = 0.0, workerShare = 0.0;

        // Runs a function on a real-time thread with the block's period, and waits for it
        struct RealtimeRun final : public juce::Thread
        {
            explicit RealtimeRun (std::function<void()> work) : juce::Thread ("MBox benchmark"), m_work (std::move (work)) {}
            void run() override  { m_work(); }
            std::function<void()> m_work;
        };

        for (int run = 0; run < repetitions; ++run)
        {
            MBoxRenderer renderer;

            if (preRendered)
            {
                MBoxRenderer::PreRenderOptions manual;
                manual.m_mode = MBoxRenderer::PreRenderMode::Manual;
                renderer.setPreRender (manual);
            }

            const auto realtime = juce::SystemStats::getEnvironmentVariable ("MBOX_BENCH_REALTIME", "1").getIntValue() != 0;
            renderer.setLiveThreads ({ threads, thresholdUs });
            renderer.startLivePool (blockSize, sampleRate, {}, realtime);
            const auto scenario = buildScenario (renderer, options);
            renderer.play();

            double total = 0.0, maximum = 0.0;
            const auto numBlocks = framesPerPooledRun / blockSize;
            MBoxRenderer::LiveStats before;

            RealtimeRun thread ([&]
            {
                InputSignal input (44100);
                std::vector<float> outputData ((size_t) (numOutputs * blockSize));
                std::array<float*, numOutputs> outputs {};

                for (int ch = 0; ch < numOutputs; ++ch)
                    outputs[(size_t) ch] = outputData.data() + ch * blockSize;

                using Clock = std::chrono::steady_clock;
                const auto period = std::chrono::duration_cast<Clock::duration> (std::chrono::duration<double, std::micro> (periodUs));
                auto deadline = Clock::now();
                std::int64_t frame = 0;

                for (int block = -8192 / blockSize; block < numBlocks; ++block, frame += blockSize)
                {
                    if (block == 0)
                        before = renderer.getLiveStats();

                    renderer.pumpPreRender();
                    const auto* in = input.at (frame, blockSize);
                    const auto start = Clock::now();
                    renderer.process (in, numInputs, outputs.data(), numOutputs, blockSize);
                    const auto end = Clock::now();

                    if (block >= 0)
                    {
                        const auto micros = std::chrono::duration<double, std::micro> (end - start).count();
                        total += micros;
                        maximum = juce::jmax (maximum, micros);
                    }

                    // The next callback: one period after this one (sleep, then spin the last bit)
                    deadline = juce::jmax (deadline + period, end);

                    if (const auto left = deadline - Clock::now(); left > std::chrono::microseconds (400))
                        std::this_thread::sleep_for (left - std::chrono::microseconds (250));

                    while (Clock::now() < deadline) {}
                }
            });

            if (! realtime || ! thread.startRealtimeThread (juce::Thread::RealtimeOptions {}.withPeriodMs (periodUs / 1000.0)
                                                                                            .withApproximateAudioProcessingTime (blockSize, sampleRate)))
                thread.startThread (juce::Thread::Priority::highest);

            while (thread.isThreadRunning())
                std::this_thread::sleep_for (std::chrono::milliseconds (5));

            const auto after = renderer.getLiveStats();
            const auto stages = (double) (after.m_stages - before.m_stages);
            const auto jobs = (double) (after.m_jobs - before.m_jobs);

            if (total / numBlocks < bestMean)
            {
                bestMean = total / numBlocks;
                parallelShare = stages > 0.0 ? (double) (after.m_parallelStages - before.m_parallelStages) / stages : 0.0;
                workerShare = jobs > 0.0 ? (double) (after.m_workerJobs - before.m_workerJobs) / jobs : 0.0;
            }

            bestMax = juce::jmin (bestMax, maximum);
        }

        std::printf ("%-40s %6d %7d %10.2f %10.2f %8.2f %9.2f %9.2f\n", name, blockSize, threads, bestMean, bestMax,
                     100.0 * bestMean / periodUs, parallelShare, workerShare);
    }

    // MBoxEffectChain::process alone: an empty chain, a plain delay, a chain of two plugins
    void measureChains()
    {
        using L = WorkPlugin::Layout;
        std::printf ("\n%-40s %6s %10s\n", "chain (stereo)", "block", "mean ns");

        struct ChainCase
        {
            const char* m_name;
            std::function<std::unique_ptr<MBoxEffectChain>()> m_make;
        };

        const ChainCase cases[] {
            { "no plugin, no delay", [] { return makeChain (2, {}); } },
            { "no plugin, delay 300", [] { auto c = makeChain (2, {}); c->setCompensatedLatency (300); return c; } },
            { "no plugin, delay 17", [] { auto c = makeChain (2, {}); c->setCompensatedLatency (17); return c; } },
            { "no plugin, delay 3", [] { auto c = makeChain (2, {}); c->setCompensatedLatency (3); return c; } },
            { "no plugin, delay 40", [] { auto c = makeChain (2, {}); c->setCompensatedLatency (40); return c; } },
            { "2 plugins (1 stage), same layout", [] { return makeChain (2, { { L::Same, 0, 0.3f, false, 1 }, { L::Same, 0, 0.4f, false, 1 } }); } },
        };

        for (const auto& chainCase : cases)
        {
            for (const auto blockSize : { 32, 64, 128 })
            {
                double best = 1.0e9;

                for (int run = 0; run < repetitions; ++run)
                {
                    auto chain = chainCase.m_make();
                    juce::AudioBuffer<float> buffer (2, blockSize);
                    buffer.clear();
                    constexpr int numBlocks = 20000;
                    const auto start = std::chrono::steady_clock::now();

                    for (int block = 0; block < numBlocks; ++block)
                    {
                        buffer.setSample (0, 0, (float) block);
                        chain->process (buffer.getArrayOfWritePointers(), blockSize);
                    }

                    const auto nanos = std::chrono::duration<double, std::nano> (std::chrono::steady_clock::now() - start).count();
                    best = juce::jmin (best, nanos / numBlocks);
                }

                std::printf ("%-40s %6d %10.1f\n", chainCase.m_name, blockSize, best);
            }
        }
    }
};

static MBoxBenchmarkTests benchmarkTests;

//==============================================================================
// Golden output: a long scenario through every part of the renderer (latent and plain chains,
// mono and stereo plugins, slot switches, mix moves, monitoring, every transport command, a
// song continuing to the next, the master bypass, an alignment group, odd block sizes),
// hashed. See the comment at the top of the file.
//==============================================================================
class MBoxGoldenOutputTests final : public juce::UnitTest
{
public:
    MBoxGoldenOutputTests() : juce::UnitTest ("MBoxGoldenOutput", "MBox") {}

    // FNV-1a over the output and meter bytes, recorded on macOS ARM (see the top of the file)
    static constexpr std::uint64_t goldenHash = 0x41a1cfc2d132cde4ull;

    void runTest() override
    {
        beginTest ("The rendered output matches the recorded one");

        const auto data = renderGoldenScenario ({});
        expect (! data.empty(), "the scenario rendered");
        const auto frame = goldenScenarioFrames;

        const auto* bytes = reinterpret_cast<const std::uint8_t*> (data.data());
        const auto size = data.size() * sizeof (float);
        std::uint64_t hash = 14695981039346656037ull;

        for (size_t i = 0; i < size; ++i)
            hash = (hash ^ bytes[i]) * 1099511628211ull;

        std::printf ("\nMBoxGoldenOutput: %d frames, %d values, hash 0x%016llx\n", (int) frame, (int) data.size(), (unsigned long long) hash);

        if (const auto path = juce::SystemStats::getEnvironmentVariable ("MBOX_GOLDEN_OUTPUT", {}); path.isNotEmpty())
            expect (juce::File (path).replaceWithData (data.data(), size), "writing " + path);

        // Something sounded on every bus output and on a DI output
        float loudest = 0.0f;

        for (auto value : data)
            loudest = juce::jmax (loudest, std::abs (value));

        expectGreaterThan (loudest, 0.1f);

       #if JUCE_MAC && JUCE_ARM
        if (goldenHash != 0)
            expect (hash == goldenHash, "the output changed: see the top of MBoxRenderPathTests.cpp");
       #endif

        // The pre-render path, its workers' work done on demand by the audio thread (the plugins
        // then see the same audio in the same blocks): the very same output
        beginTest ("The pre-rendered output is the inline one, bit for bit");

        MBoxRenderer::PreRenderOptions onDemand;
        onDemand.m_mode = MBoxRenderer::PreRenderMode::OnDemand;
        const auto preRendered = renderGoldenScenario (onDemand);
        expect (preRendered == data, "the pre-rendered output differs from the inline one");
    }
};

static MBoxGoldenOutputTests goldenOutputTests;

//==============================================================================
// The renderer's fast paths against straightforward references written here: the compensation
// delay in blocks, plugins processing in place, a live input moving between its settled path
// and its crossfades, settled and moving volumes and pans, and a WAV's edges and fades.
//==============================================================================
namespace
{
    // The compensation delay sample by sample, as MBoxEffectChain did it
    struct ReferenceDelay
    {
        ReferenceDelay (int numChannels, int length)
            : m_length (length), m_ring ((size_t) numChannels, std::vector<float> ((size_t) juce::jmax (1, length), 0.0f))
        {
        }

        void process (float* const* channels, int numFrames)
        {
            if (m_length == 0)
                return;

            auto position = m_position;

            for (size_t ch = 0; ch < m_ring.size(); ++ch)
            {
                position = m_position;

                for (int i = 0; i < numFrames; ++i)
                {
                    std::swap (m_ring[ch][(size_t) position], channels[ch][i]);
                    position = (position + 1) % m_length;
                }
            }

            m_position = position;
        }

        void clear()
        {
            for (auto& ring : m_ring)
                std::fill (ring.begin(), ring.end(), 0.0f);

            m_position = 0;
        }

        int m_length, m_position { 0 };
        std::vector<std::vector<float>> m_ring;
    };

    // A plugin chain as MBoxEffectChain processed it before it worked in place: every plugin
    // through a scratch buffer as wide as the widest plugin, channels copied in and out
    struct ReferenceChain
    {
        ReferenceChain (int numChannels, const std::vector<PluginSpec>& specs)
            : m_numChannels (numChannels)
        {
            const auto mono = juce::AudioChannelSet::mono();
            const auto stereo = juce::AudioChannelSet::stereo();
            int widest = numChannels;

            for (const auto& spec : specs)
            {
                auto plugin = std::make_unique<WorkPlugin> (spec.m_layout, spec.m_latency, spec.m_coefficient, spec.m_stages);
                const std::vector<std::pair<juce::AudioChannelSet, juce::AudioChannelSet>> candidates
                    = numChannels == 1 ? std::vector<std::pair<juce::AudioChannelSet, juce::AudioChannelSet>> { { mono, mono }, { mono, stereo }, { stereo, stereo } }
                                       : std::vector<std::pair<juce::AudioChannelSet, juce::AudioChannelSet>> { { stereo, stereo }, { mono, stereo }, { mono, mono } };

                for (const auto& [input, output] : candidates)
                {
                    auto layout = plugin->getBusesLayout();
                    layout.inputBuses.getReference (0) = input;
                    layout.outputBuses.getReference (0) = output;

                    if (plugin->checkBusesLayoutSupported (layout) && plugin->setBusesLayout (layout))
                        break;
                }

                plugin->prepareToPlay (sampleRate, MBoxRenderer::maxChunkSize);
                widest = juce::jmax (widest, plugin->getTotalNumInputChannels(), plugin->getTotalNumOutputChannels());
                m_bypassed.push_back (spec.m_bypassed);
                m_plugins.push_back (std::move (plugin));
            }

            m_scratch.setSize (widest, MBoxRenderer::maxChunkSize);
        }

        void process (float* const* channels, int numFrames)
        {
            for (size_t p = 0; p < m_plugins.size(); ++p)
            {
                auto& plugin = *m_plugins[p];
                const auto pluginInputs = plugin.getTotalNumInputChannels();
                const auto pluginOutputs = plugin.getTotalNumOutputChannels();
                juce::AudioBuffer<float> buffer (m_scratch.getArrayOfWritePointers(), m_scratch.getNumChannels(), numFrames);
                buffer.clear();

                if (m_numChannels == 2 && pluginInputs == 1)
                {
                    buffer.copyFrom (0, 0, channels[0], numFrames, 0.5f);
                    buffer.addFrom (0, 0, channels[1], numFrames, 0.5f);
                }
                else
                {
                    for (int ch = 0; ch < pluginInputs; ++ch)
                        buffer.copyFrom (ch, 0, channels[juce::jmin (ch, m_numChannels - 1)], numFrames);
                }

                juce::MidiBuffer midi;

                if (m_bypassed[p])
                    plugin.processBlockBypassed (buffer, midi);
                else
                    plugin.processBlock (buffer, midi);

                if (m_numChannels == 1 && pluginOutputs >= 2)
                {
                    juce::FloatVectorOperations::copyWithMultiply (channels[0], buffer.getReadPointer (0), 0.5f, numFrames);
                    juce::FloatVectorOperations::addWithMultiply (channels[0], buffer.getReadPointer (1), 0.5f, numFrames);
                }
                else
                {
                    for (int ch = 0; ch < m_numChannels; ++ch)
                        juce::FloatVectorOperations::copy (channels[ch], buffer.getReadPointer (juce::jmin (ch, pluginOutputs - 1)), numFrames);
                }
            }
        }

        const int m_numChannels;
        std::vector<std::unique_ptr<WorkPlugin>> m_plugins;
        std::vector<bool> m_bypassed;
        juce::AudioBuffer<float> m_scratch;
    };

    // MBoxLiveInput::process as it was, every block through the crossfading path
    struct ReferenceLiveInput
    {
        struct Entry
        {
            std::optional<MBoxSlotRef> m_slot;
            std::unique_ptr<MBoxEffectChain> m_chain;
            float m_inputGain { 0.0f }, m_targetInputGain { 0.0f };
            int m_tailRemaining { 0 }, m_holdFrames { 0 };
        };

        ReferenceLiveInput()
        {
            m_entries.push_back ({ std::nullopt, makeChain (1, {}) });
        }

        void add (MBoxSlotRef slot, std::unique_ptr<MBoxEffectChain> chain)
        {
            chain->setCompensatedLatency (0);
            m_entries.push_back ({ slot, std::move (chain) });
        }

        int find (const std::optional<MBoxSlotRef>& slot) const
        {
            for (size_t i = 1; i < m_entries.size(); ++i)
                if (slot.has_value() && m_entries[i].m_slot == slot)
                    return (int) i;

            return 0;
        }

        void process (float* samples, int numFrames, const std::optional<MBoxSlotRef>& slot)
        {
            const auto wanted = find (slot);

            if (wanted != m_active)
            {
                auto& next = m_entries[(size_t) wanted];
                next.m_holdFrames = 0;

                if (m_active < 0)
                {
                    next.m_inputGain = 1.0f;
                }
                else
                {
                    auto& previous = m_entries[(size_t) m_active];
                    const auto previousLatency = previous.m_chain->getTotalLatencySamples();
                    const auto difference = next.m_chain->getTotalLatencySamples() - previousLatency;
                    previous.m_holdFrames = juce::jmax (0, difference);
                    next.m_holdFrames = juce::jmax (0, -difference);
                    previous.m_targetInputGain = 0.0f;
                    const auto tail = juce::jmax (1.0, previous.m_chain->getTailLengthSeconds());
                    previous.m_tailRemaining = previous.m_holdFrames + m_fadeFrames + previousLatency + (int) (tail * sampleRate);
                }

                next.m_targetInputGain = 1.0f;
                next.m_tailRemaining = 0;
                m_active = wanted;
            }

            std::vector<float> output ((size_t) numFrames, 0.0f), input ((size_t) numFrames);
            const auto step = 1.0f / (float) m_fadeFrames;

            for (int index = 0; index < (int) m_entries.size(); ++index)
            {
                auto& entry = m_entries[(size_t) index];
                const bool isActive = index == m_active;

                if (! isActive && entry.m_tailRemaining <= 0)
                    continue;

                auto gain = entry.m_inputGain;

                for (int i = 0; i < numFrames; ++i)
                {
                    if (entry.m_holdFrames > 0)
                        --entry.m_holdFrames;
                    else
                        gain = entry.m_targetInputGain > gain ? juce::jmin (entry.m_targetInputGain, gain + step)
                                                              : juce::jmax (entry.m_targetInputGain, gain - step);

                    input[(size_t) i] = samples[i] * gain;
                }

                entry.m_inputGain = gain;
                float* channels[] = { input.data() };
                entry.m_chain->process (channels, numFrames);

                for (int i = 0; i < numFrames; ++i)
                    output[(size_t) i] += input[(size_t) i];

                if (! isActive)
                    entry.m_tailRemaining -= numFrames;
            }

            std::copy (output.begin(), output.end(), samples);
        }

        void processSilence (int numFrames)
        {
            std::vector<float> input ((size_t) numFrames);

            for (int index = 0; index < (int) m_entries.size(); ++index)
            {
                auto& entry = m_entries[(size_t) index];
                const bool isActive = index == m_active;

                if (! isActive && entry.m_tailRemaining <= 0)
                    continue;

                std::fill (input.begin(), input.end(), 0.0f);
                float* channels[] = { input.data() };
                entry.m_chain->process (channels, numFrames);

                if (! isActive)
                    entry.m_tailRemaining -= numFrames;
            }
        }

        std::vector<Entry> m_entries;
        int m_active { -1 };
        const int m_fadeFrames { juce::jmax (1, (int) (transportFadeSeconds * sampleRate)) };
    };

    // The renderer's mixing formulas, as they were (one chunk with its start and end values)
    float approachValue (float current, float target, float maxStep)
    {
        return current < target ? juce::jmin (target, current + maxStep) : juce::jmax (target, current - maxStep);
    }

    std::pair<float, float> referencePan (float balance, bool mono)
    {
        if (! mono)
            return { balance > 0.0f ? 1.0f - balance : 1.0f, balance < 0.0f ? 1.0f + balance : 1.0f };

        const auto angle = (balance + 1.0f) * juce::MathConstants<float>::pi * 0.25f;
        return { std::cos (angle), std::sin (angle) };
    }

    struct ReferenceMix
    {
        float m_gain { 1.0f }, m_balance { 0.0f };   // current
        float m_targetGain { 1.0f }, m_targetBalance { 0.0f };

        // Adds a chunk of a source (left, right: the same for a mono one) to out
        void mix (const float* left, const float* right, bool mono, float* outLeft, float* outRight, int numFrames, int fadeFrames)
        {
            const auto maxStep = (float) numFrames / (float) fadeFrames;
            const auto startGain = m_gain, endGain = approachValue (startGain, m_targetGain, maxStep);
            const auto startBalance = m_balance, endBalance = approachValue (startBalance, m_targetBalance, maxStep);
            m_gain = endGain;
            m_balance = endBalance;

            if (startGain == 0.0f && endGain == 0.0f)
                return;

            const auto [startLeft, startRight] = referencePan (startBalance, mono);
            const auto [endLeft, endRight] = referencePan (endBalance, mono);

            for (int i = 0; i < numFrames; ++i)
            {
                const auto t = (float) i / (float) numFrames;
                const auto gain = (startGain + (endGain - startGain) * t) * 1.0f;
                const auto l = left[i]  * gain * (startLeft + (endLeft - startLeft) * t);
                const auto r = right[i] * gain * (startRight + (endRight - startRight) * t);
                outLeft[i]  += l;
                outRight[i] += r;
            }
        }
    };
}

class MBoxFastPathTests final : public juce::UnitTest
{
public:
    MBoxFastPathTests() : juce::UnitTest ("MBoxFastPaths", "MBox") {}

    void runTest() override
    {
        testDelay();
        testInPlaceChains();
        testLiveInput();
        testMixRamps();
        testClipEdges();
    }

private:
    static constexpr int blockSizes[] { 64, 63, 1, 65, 256, 17, 128, 200, 2, 191 };

    //==========================================================================
    void testDelay()
    {
        beginTest ("The compensation delay in blocks matches the sample-by-sample one");

        constexpr int block = 64;

        for (const auto length : { 0, 1, 3, block - 1, block, block + 1, 4 * block - 1, 4 * block, 4 * block + 1, 3 * block + 5, 10 * block, 1000 })
        {
            auto chain = makeChain (2, {});
            chain->setCompensatedLatency (length);
            expect (chain->isPassThrough() == (length == 0));
            expectEquals (chain->getTotalLatencySamples(), length);
            ReferenceDelay reference (2, length);
            juce::Random random (length);
            juce::AudioBuffer<float> actual (2, 256), expected (2, 256);
            bool same = true;

            for (int blockIndex = 0; blockIndex < 400; ++blockIndex)
            {
                const auto numFrames = blockSizes[(size_t) blockIndex % std::size (blockSizes)];

                for (int ch = 0; ch < 2; ++ch)
                    for (int i = 0; i < numFrames; ++i)
                        actual.setSample (ch, i, random.nextFloat() - 0.5f);

                expected.makeCopyOf (actual);
                chain->process (actual.getArrayOfWritePointers(), numFrames);
                reference.process (expected.getArrayOfWritePointers(), numFrames);

                for (int ch = 0; ch < 2; ++ch)
                    for (int i = 0; i < numFrames; ++i)
                        same = same && juce::exactlyEqual (actual.getSample (ch, i), expected.getSample (ch, i));

                // A jump empties it mid-run
                if (blockIndex == 200)
                {
                    chain->clearDelay();
                    reference.clear();
                }
            }

            expect (same, "delay " + juce::String (length));
        }
    }

    //==========================================================================
    void testInPlaceChains()
    {
        beginTest ("Plugins processing in place give what the copies in and out gave, bypass included");

        using L = WorkPlugin::Layout;
        const std::vector<std::pair<int, std::vector<PluginSpec>>> chains {
            { 1, { { L::Same, 0, 0.3f }, { L::MonoToStereo, 7, 0.4f }, { L::Same, 0, 0.5f, true }, { L::StereoOnly, 3, 0.2f } } },
            { 2, { { L::Same, 5, 0.3f }, { L::MonoOnly, 0, 0.4f }, { L::StereoOnly, 0, 0.6f, true }, { L::MonoToStereo, 9, 0.7f } } },
            { 1, { { L::Same, 0, 0.35f } } },
            { 2, { { L::StereoOnly, 12, 0.25f }, { L::Same, 0, 0.45f } } },
        };

        for (size_t c = 0; c < chains.size(); ++c)
        {
            const auto& [numChannels, specs] = chains[c];
            auto chain = makeChain (numChannels, specs);
            ReferenceChain reference (numChannels, specs);
            juce::Random random ((juce::int64) c);
            juce::AudioBuffer<float> actual (numChannels, 256), expected (numChannels, 256);
            bool same = true;

            for (int blockIndex = 0; blockIndex < 300; ++blockIndex)
            {
                // The bypasses switch during the run
                if (blockIndex == 100 || blockIndex == 200)
                {
                    for (size_t p = 0; p < specs.size(); ++p)
                    {
                        const bool bypassed = specs[p].m_bypassed != (blockIndex == 100);
                        chain->setBypassed ((int) p, bypassed);
                        reference.m_bypassed[p] = bypassed;
                    }
                }

                const auto numFrames = blockSizes[(size_t) blockIndex % std::size (blockSizes)];

                for (int ch = 0; ch < numChannels; ++ch)
                    for (int i = 0; i < numFrames; ++i)
                        actual.setSample (ch, i, random.nextFloat() * 1.6f - 0.8f);

                expected.makeCopyOf (actual);
                chain->process (actual.getArrayOfWritePointers(), numFrames);
                reference.process (expected.getArrayOfWritePointers(), numFrames);

                for (int ch = 0; ch < numChannels; ++ch)
                    for (int i = 0; i < numFrames; ++i)
                        same = same && juce::exactlyEqual (actual.getSample (ch, i), expected.getSample (ch, i));
            }

            expect (same, "chain " + juce::String ((int) c + 1));
        }
    }

    //==========================================================================
    void testLiveInput()
    {
        beginTest ("A live input moves between its settled path and its crossfades as before");

        using L = WorkPlugin::Layout;
        const std::vector<std::pair<MBoxSlotRef, std::vector<PluginSpec>>> slots {
            { { 1, 1 }, { { L::Same, 0, 0.3f } } },
            { { 1, 2 }, { { L::MonoToStereo, 40, 0.5f }, { L::Same, 0, 0.6f } } },
            { { 1, 3 }, {} },   // a slot without plugins
        };

        MBoxLiveInput input;
        ReferenceLiveInput reference;

        for (const auto& [slot, specs] : slots)
        {
            input.addSlotChain (slot, makeChain (1, specs));
            reference.add (slot, makeChain (1, specs));
        }

        input.getSlotChain ({ 1, 3 })->prepare (sampleRate, MBoxRenderer::maxChunkSize);
        input.prepare (sampleRate, MBoxRenderer::maxChunkSize);

        // Each step: the slot, frames, and whether the input runs on silence (unheard) meanwhile
        struct Step { std::optional<MBoxSlotRef> m_slot; int m_frames; bool m_silence; };
        const Step steps[] {
            { MBoxSlotRef { 1, 1 }, 3000, false },     // first use: settled at once
            { MBoxSlotRef { 1, 2 }, 6000, false },     // to a slower chain: hold, crossfade, tail
            { MBoxSlotRef { 1, 2 }, 60000, false },    // the tail ends: settled again
            { MBoxSlotRef { 1, 1 }, 500, false },      // back to the faster one, mid-tail...
            { std::nullopt, 3000, false },             // ...then to the dry chain at once
            { std::nullopt, 50000, false },
            { MBoxSlotRef { 9, 9 }, 2000, true },      // no chain here: the dry one; unheard
            { MBoxSlotRef { 1, 3 }, 4000, false },     // a pass-through slot chain
            { MBoxSlotRef { 1, 3 }, 50000, false },
            { MBoxSlotRef { 1, 2 }, 70000, false },
        };

        std::int64_t frame = 0;
        size_t blockIndex = 0;
        bool same = true;
        std::vector<float> actual (256), expected (256);

        for (const auto& step : steps)
        {
            for (int done = 0; done < step.m_frames;)
            {
                const auto numFrames = juce::jmin (step.m_frames - done, blockSizes[blockIndex++ % std::size (blockSizes)]);

                if (step.m_silence)
                {
                    input.processSilence (numFrames);
                    reference.processSilence (numFrames);
                }
                else
                {
                    for (int i = 0; i < numFrames; ++i)
                        actual[(size_t) i] = 0.5f * (float) std::sin (0.013 * (double) (frame + i));

                    std::copy (actual.begin(), actual.begin() + numFrames, expected.begin());
                    input.process (actual.data(), numFrames, step.m_slot);
                    reference.process (expected.data(), numFrames, step.m_slot);

                    for (int i = 0; i < numFrames; ++i)
                        same = same && juce::exactlyEqual (actual[(size_t) i], expected[(size_t) i]);
                }

                done += numFrames;
                frame += numFrames;
            }
        }

        expect (same);
    }

    //==========================================================================
    // Settled and moving volumes and pans: a live input (mono, on bus 1) and a WAV (stereo, on
    // bus 2), each moved at chosen frames, against the original ramp formulas chunk by chunk
    void testMixRamps()
    {
        beginTest ("Settled and moving volumes and pans mix as the per-sample ramps did");

        MBoxTest::TemporaryDirectory temp;
        const auto wav = writeTestWav (temp.m_directory, 1);
        MBoxPlaylist playlist ("P");
        playlist.addSong ("S");
        auto& song = *playlist.getSongInstance ("S");
        MBoxPlaylistTrack live;
        live.m_name = "Live";
        live.m_physicalInput = 0;
        playlist.addPlayer (live);
        int wavId = 0;
        song.addTrack (std::make_unique<MBoxAudioTrack> (0, "Wav"), &wavId);
        song.setAudioFile (wavId, wav);
        song.setAudioStart (wavId, { 1, 1, 1, 0 });
        song.setRightLocator ({ 3, 1, 1, 0 });

        MBoxAudioClipCache clips;
        const auto banks = createDefaultBanks();
        const MBoxRig rig;
        const MBoxPlayerBuildContext context { clips, nullptr, banks, rig, sampleRate, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
        juce::String error;
        auto player = buildPlaylistPlayer (playlist, context, error);
        expect (player != nullptr, error);

        if (player == nullptr)
            return;

        auto& runtime = *player->m_songs[0];
        auto* liveTrack = &runtime.m_tracks[0];
        auto* wavTrack = &runtime.m_tracks[1];

        if (liveTrack->m_type != TrackType::Physical)
            std::swap (liveTrack, wavTrack);

        // The live input on bus 1 only, the WAV on bus 2 only
        liveTrack->m_mix[1]->m_mute = true;
        liveTrack->m_mix[1]->m_currentGain = 0.0f;
        wavTrack->m_mix[0]->m_mute = true;
        wavTrack->m_mix[0]->m_currentGain = 0.0f;

        const auto* clip = wavTrack->m_clip.get();
        MBoxRenderer renderer;
        renderer.publish (std::move (player));
        renderer.play();

        const auto fadeFrames = juce::jmax (1, (int) std::lround (transportFadeSeconds * sampleRate));
        ReferenceMix liveMix, wavMix;
        auto& liveState = *liveTrack->m_mix[0];
        auto& wavState = *wavTrack->m_mix[1];

        // Moves: the frame, then what changes (a target set on both the renderer and the reference)
        struct Move { int m_frame; std::function<void()> m_apply; };
        const Move moves[] {
            { 5000,  [&] { liveState.m_gain = liveMix.m_targetGain = 0.3f; } },
            { 5200,  [&] { liveState.m_balance = liveMix.m_targetBalance = 0.8f; } },          // during the gain move
            { 6000,  [&] { wavState.m_balance = wavMix.m_targetBalance = -0.5f; } },
            { 7000,  [&] { wavState.m_gain = wavMix.m_targetGain = 1.7f; } },
            { 9000,  [&] { liveState.m_mute = true; liveMix.m_targetGain = 0.0f; } },
            { 12000, [&] { liveState.m_mute = false; liveMix.m_targetGain = 0.3f; } },
            { 12001, [&] { wavState.m_gain = wavMix.m_targetGain = 0.61f; wavState.m_balance = wavMix.m_targetBalance = 0.33f; } },
            { 15000, [&] { liveState.m_balance = liveMix.m_targetBalance = -1.0f; } },
        };

        constexpr int numFrames = 20000, startCompare = 2000;
        juce::AudioBuffer<float> inputs (1, numFrames), outputs (4, numFrames), expected (4, numFrames);
        inputs.clear();
        outputs.clear();
        expected.clear();

        for (int i = 0; i < numFrames; ++i)
            inputs.setSample (0, i, 0.001f * (float) (i % 997) - 0.45f);

        std::vector<float> wavLeft (MBoxRenderer::maxChunkSize), wavRight (MBoxRenderer::maxChunkSize);
        size_t blockIndex = 0, nextMove = 0;
        constexpr int mixBlocks[] { 64, 100, 1, 37, 300, 128, 13, 441, 2 };

        for (int start = 0; start < numFrames;)
        {
            while (nextMove < std::size (moves) && moves[nextMove].m_frame <= start)
                moves[nextMove++].m_apply();

            auto length = juce::jmin (numFrames - start, mixBlocks[blockIndex++ % std::size (mixBlocks)]);

            if (nextMove < std::size (moves))
                length = juce::jmin (length, moves[nextMove].m_frame - start);

            const float* in[] = { inputs.getReadPointer (0, start) };
            float* out[] = { outputs.getWritePointer (0, start), outputs.getWritePointer (1, start),
                             outputs.getWritePointer (2, start), outputs.getWritePointer (3, start) };
            renderer.process (in, 1, out, 4, length);

            // The reference, chunk by chunk as the renderer splits a block
            for (int offset = 0; offset < length;)
            {
                const auto chunk = juce::jmin (MBoxRenderer::maxChunkSize, length - offset);
                const auto frame = start + offset;

                for (int i = 0; i < chunk; ++i)
                {
                    const auto envelope = juce::jmin (1.0f, (float) (frame + i) / (float) fadeFrames);
                    wavLeft[(size_t) i] = clip->m_samples[(size_t) (frame + i) * 2] * (1.0f / 32768.0f) * envelope;
                    wavRight[(size_t) i] = clip->m_samples[(size_t) (frame + i) * 2 + 1] * (1.0f / 32768.0f) * envelope;
                }

                const auto* liveSource = inputs.getReadPointer (0, frame);
                liveMix.mix (liveSource, liveSource, true, expected.getWritePointer (0, frame), expected.getWritePointer (1, frame), chunk, fadeFrames);
                wavMix.mix (wavLeft.data(), wavRight.data(), false, expected.getWritePointer (2, frame), expected.getWritePointer (3, frame),
                            chunk, fadeFrames);
                offset += chunk;
            }

            start += length;
        }

        // After the start (the transport and the recorded fade-in, which aren't modelled here)
        int mismatches = 0;

        for (int ch = 0; ch < 4; ++ch)
            for (int i = startCompare; i < numFrames; ++i)
                mismatches += juce::exactlyEqual (outputs.getSample (ch, i), expected.getSample (ch, i)) ? 0 : 1;

        expectEquals (mismatches, 0);
        expectGreaterThan (outputs.getMagnitude (0, startCompare, numFrames - startCompare), 0.1f);
        expectGreaterThan (outputs.getMagnitude (2, startCompare, numFrames - startCompare), 0.1f);
    }

    //==========================================================================
    // A WAV starting before the left locator (its fade-in) and ending inside the song, another
    // starting inside it and running past the right locator (its fade-out), rendered in odd
    // blocks: every frame against the original per-frame formula
    void testClipEdges()
    {
        beginTest ("A WAV's start, end and fades render as the per-frame formula did");

        MBoxTest::TemporaryDirectory temp;
        MBoxPlaylist playlist ("P");
        playlist.addSong ("S");
        auto& song = *playlist.getSongInstance ("S");
        song.setMetronomeState (MetronomeState::On);   // a count-in: the play starts before the left locator

        for (int i = 0; i < 2; ++i)
        {
            int id = 0;
            song.addTrack (std::make_unique<MBoxAudioTrack> (0, song.makeUniqueTrackName ("Wav")), &id);
            song.setAudioFile (id, writeTestWav (temp.m_directory, i + 2));
        }

        song.setLeftLocator ({ 2, 1, 1, 0 });
        song.setRightLocator ({ 4, 1, 1, 0 });

        MBoxAudioClipCache clips;
        const auto banks = createDefaultBanks();
        const MBoxRig rig;
        const MBoxPlayerBuildContext context { clips, nullptr, banks, rig, sampleRate, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
        juce::String error;
        auto player = buildPlaylistPlayer (playlist, context, error);
        expect (player != nullptr, error);

        if (player == nullptr)
            return;

        // The runtime song: the left locator at bar 2 (the count-in from frame 0), the right one
        // at bar 4; the first WAV from frame 0 (cut at 5 s), the second from just after bar 3
        auto& runtime = *player->m_songs[0];
        runtime.m_leftFrame = bar;
        runtime.m_rightFrame = 3 * bar;
        expectEquals ((int) (runtime.m_leftFrame - runtime.getPreRollFrames()), 0);
        auto& first = runtime.m_tracks[0];
        auto& second = runtime.m_tracks[1];
        first.m_startFrame = 0;
        second.m_startFrame = 2 * bar + 5;
        auto shortClip = std::make_shared<MBoxAudioClip> (*first.m_clip);
        shortClip->m_numFrames = 5 * 44100;
        shortClip->m_samples.resize ((size_t) shortClip->m_numFrames * 2);
        first.m_clip = shortClip;

        MBoxRenderer renderer;
        renderer.setBus (1, { 0, 1 }, 0.0, 0.0, 0.0, false);   // the count-in clicks silent
        renderer.publish (std::move (player));
        renderer.play();

        const auto fadeFrames = juce::jmax (1, (int) std::lround (transportFadeSeconds * sampleRate));
        const auto expectedAt = [&] (const MBoxSongPlayer::Track& track, std::int64_t frame, int channel)
        {
            const auto clipFrame = frame - track.m_startFrame;

            if (frame < runtime.m_leftFrame || frame >= runtime.m_rightFrame || clipFrame < 0 || clipFrame >= track.m_clip->m_numFrames)
                return 0.0f;

            const auto envelope = juce::jmin (1.0f,
                                              (float) (frame - runtime.m_leftFrame) / (float) fadeFrames,
                                              (float) (runtime.m_rightFrame - 1 - frame) / (float) fadeFrames);
            return track.m_clip->m_samples[(size_t) (clipFrame * 2 + channel)] * (1.0f / 32768.0f) * envelope;
        };

        constexpr int numFrames = 3 * bar + 4000;
        constexpr int clipBlocks[] { 100, 1, 441, 37, 256, 300, 64, 3 };
        juce::AudioBuffer<float> outputs (2, numFrames);
        outputs.clear();
        size_t blockIndex = 0;

        for (int start = 0; start < numFrames;)
        {
            const auto length = juce::jmin (numFrames - start, clipBlocks[blockIndex++ % std::size (clipBlocks)]);
            float* out[] = { outputs.getWritePointer (0, start), outputs.getWritePointer (1, start) };
            renderer.process (nullptr, 0, out, 2, length);
            start += length;
        }

        int mismatches = 0;

        for (int ch = 0; ch < 2; ++ch)
        {
            for (int i = 0; i < numFrames; ++i)
            {
                const auto expected = (0.0f + expectedAt (first, i, ch)) + expectedAt (second, i, ch);
                mismatches += juce::exactlyEqual (outputs.getSample (ch, i), expected) ? 0 : 1;
            }
        }

        expectEquals (mismatches, 0);

        // The edges are there: silent before the left locator, the fade-in, the first WAV's
        // abrupt end, the second's abrupt start, the fade-out, silence after
        expectEquals (outputs.getMagnitude (0, 0, bar), 0.0f);
        expectLessThan (std::abs (outputs.getSample (0, bar)), 1.0e-6f);
        expectGreaterThan (outputs.getMagnitude (0, bar + 500, 1000), 0.1f);
        expectEquals (outputs.getSample (0, 2 * bar + 4), expectedAt (first, 2 * bar + 4, 0));
        expectEquals (outputs.getMagnitude (0, 3 * bar, 4000), 0.0f);
    }
};

static MBoxFastPathTests fastPathTests;
