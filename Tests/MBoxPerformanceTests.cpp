#include "MBoxTestUtilities.h"
#include "Audio/MBoxAudioEngine.h"
#include "Audio/MBoxLoopbackProbe.h"
#include "TCPServer/MBoxServer.h"

//==============================================================================
// Measurement: the loopback delay detection (synthetic captures), the probe the audio
// callback runs (through a simulated cable), and the callback telemetry with its API, event
// and TCP methods (null device)
//==============================================================================
class MBoxPerformanceTests final : public juce::UnitTest
{
public:
    MBoxPerformanceTests() : juce::UnitTest ("MBoxPerformance", "MBox") {}

    void runTest() override
    {
        using namespace MBoxLoopback;
        const auto& burst = getBurst();

        beginTest ("The burst peaks at about -12 dBFS");
        {
            expectEquals ((int) burst.size(), burstLength);
            float peak = 0.0f;

            for (const auto sample : burst)
                peak = juce::jmax (peak, std::abs (sample));

            expectWithinAbsoluteError (juce::Decibels::gainToDecibels (peak), -12.0f, 0.1f);
        }

        beginTest ("The delay of an attenuated, noisy burst train is found to the sample");
        {
            for (const auto delay : { 0, 1, 37, 573, 2048, period - burstLength })
            {
                const auto capture = makeCapture (delay, 0.3f, 0.02f, (juce::int64) delay + 1);
                const auto detection = findDelay (capture.data(), (int) capture.size(), burst.data(), burstLength, period, numRepetitions);
                expect (detection.m_found, "delay " + juce::String (delay));
                expectEquals (detection.m_delaySamples, delay);
                expectEquals (detection.m_repetitionsAgreeing, numRepetitions);
                expectGreaterOrEqual (detection.m_peakToNoiseDb, minPeakToNoiseDb);
            }
        }

        beginTest ("An inverted polarity is found too");
        {
            const auto capture = makeCapture (300, -0.5f, 0.01f, 7);
            const auto detection = findDelay (capture.data(), (int) capture.size(), burst.data(), burstLength, period, numRepetitions);
            expect (detection.m_found);
            expectEquals (detection.m_delaySamples, 300);
        }

        beginTest ("Silence, noise alone and a buried burst are refused");
        {
            const std::vector<float> silence ((size_t) captureLength, 0.0f);
            auto detection = findDelay (silence.data(), (int) silence.size(), burst.data(), burstLength, period, numRepetitions);
            expect (! detection.m_found);
            expectEquals (detection.m_peakToNoiseDb, 0.0);

            const auto noise = makeCapture (-1, 0.0f, 0.1f, 11);
            detection = findDelay (noise.data(), (int) noise.size(), burst.data(), burstLength, period, numRepetitions);
            expect (! detection.m_found);
            expectLessThan (detection.m_peakToNoiseDb, minPeakToNoiseDb);

            const auto buried = makeCapture (500, 0.002f, 0.5f, 13);
            detection = findDelay (buried.data(), (int) buried.size(), burst.data(), burstLength, period, numRepetitions);
            expect (! detection.m_found);

            // Too short a capture
            detection = findDelay (silence.data(), period, burst.data(), burstLength, period, numRepetitions);
            expect (! detection.m_found);
        }

        beginTest ("The probe the callback runs: through a simulated cable, the round trip is found");
        {
            for (const auto blockSize : { 64, 256, 100 })
            {
                const auto delay = 2 * blockSize + 157;   // two buffers plus the converters and the cable
                MBoxLoopbackProbe probe;
                expect (! probe.isBusy());
                expect (probe.start (2, 1));
                expect (! probe.start (0, 0), "one measurement at a time");

                const auto result = runThroughCable (probe, blockSize, delay, 2, 1);
                expect (result.m_otherOutputsUntouched);
                expect (result.m_captured);

                const auto detection = probe.analyse();
                expect (detection.m_found);
                expectEquals (detection.m_delaySamples, delay, "block size " + juce::String (blockSize));
                expectEquals (detection.m_repetitionsAgreeing, numRepetitions);
                expect (! probe.isBusy());
            }
        }

        beginTest ("The probe: no cable is no signal; a cancelled measurement frees it");
        {
            MBoxLoopbackProbe probe;
            expect (probe.start (0, 1));
            const auto result = runThroughCable (probe, 64, 300, 0, -1);   // nothing comes back
            expect (result.m_captured);
            expect (! probe.analyse().m_found);

            expect (probe.start (0, 1));
            probe.cancel();
            expect (! probe.isBusy());
            expect (! probe.analyse().m_found);

            // A channel the device doesn't have: skipped, never written
            expect (probe.start (99, 99));
            juce::AudioBuffer<float> inputs (2, 64), outputs (2, 64);
            inputs.clear();
            outputs.clear();
            probe.process (inputs.getArrayOfReadPointers(), 2, outputs.getArrayOfWritePointers(), 2, 64);
            expectEquals (outputs.getMagnitude (0, 64), 0.0f);
            probe.cancel();
        }

        runCoreTests();
    }

private:
    // A capture holding the burst at the start of each period, delayed and scaled (delay < 0:
    // none), plus uniform noise of the given amplitude
    static std::vector<float> makeCapture (int delay, float gain, float noise, juce::int64 seed)
    {
        using namespace MBoxLoopback;
        std::vector<float> capture ((size_t) captureLength, 0.0f);
        juce::Random random (seed);

        for (auto& sample : capture)
            sample = (random.nextFloat() * 2.0f - 1.0f) * noise;

        if (delay >= 0)
            for (int repetition = 0; repetition < numRepetitions; ++repetition)
                for (int i = 0; i < burstLength; ++i)
                    capture[(size_t) (repetition * period + delay + i)] += gain * getBurst()[(size_t) i];

        return capture;
    }

    struct CableRun
    {
        bool m_captured { false };
        bool m_otherOutputsUntouched { true };
    };

    // Runs the probe as the device callback does (after the renderer, whose output it finds in
    // the buffers), block by block, with a cable from output channel `from` back to input
    // channel `to` (-1: no cable) delayed by `delay` samples, attenuated, with a little noise
    static CableRun runThroughCable (MBoxLoopbackProbe& probe, int blockSize, int delay, int from, int to)
    {
        constexpr int numInputs = 2, numOutputs = 4;
        constexpr float rendered = 0.1f;   // what the renderer left in every output
        juce::AudioBuffer<float> inputs (numInputs, blockSize), outputs (numOutputs, blockSize);
        std::vector<float> played;   // everything played on `from`
        juce::Random random (42);
        CableRun run;

        for (int start = 0; start < MBoxLoopback::captureLength + 4 * blockSize && ! probe.isCaptured(); start += blockSize)
        {
            inputs.clear();

            for (int i = 0; i < blockSize; ++i)
            {
                const auto source = start + i - delay;

                if (to >= 0)
                    inputs.setSample (to, i, (source >= 0 && source < (int) played.size() ? 0.5f * played[(size_t) source] : 0.0f)
                                                 + (random.nextFloat() * 2.0f - 1.0f) * 0.001f);
            }

            for (int channel = 0; channel < numOutputs; ++channel)
                juce::FloatVectorOperations::fill (outputs.getWritePointer (channel), rendered, blockSize);

            probe.process (inputs.getArrayOfReadPointers(), numInputs, outputs.getArrayOfWritePointers(), numOutputs, blockSize);

            for (int channel = 0; channel < numOutputs; ++channel)
                if (channel != from)
                    for (int i = 0; i < blockSize; ++i)
                        run.m_otherOutputsUntouched = run.m_otherOutputsUntouched && juce::exactlyEqual (outputs.getSample (channel, i), rendered);

            for (int i = 0; i < blockSize; ++i)
                played.push_back (outputs.getSample (from, i));
        }

        run.m_captured = probe.isCaptured();
        return run;
    }

    // Through the library, with the null device
    void runCoreTests()
    {
        MBoxTest::TemporaryDirectory temp;
        MBoxCoreOptions options;
        options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
        options.m_tcpPort = 0;
        options.m_openAudioDevice = false;
        options.m_lockMemory = true;   // a no-op (logged) except on Linux
        MBoxCoreAudio core (options);

        beginTest ("The null device's blocks are timed");
        {
            expect (core.getInitialisationResult().wasOk(), core.getInitialisationResult().m_message);
            expect (MBoxTest::waitUntil ([&] { return core.getPerformance().m_windowValid; }, 5000));

            const auto info = core.getPerformance();
            expect (! info.m_device);
            expectEquals (info.m_sampleRate, supportedSampleRate);
            expectEquals (info.m_bufferSize, MBoxRenderer::maxChunkSize);
            expectEquals (info.m_requestedBufferSize, 0);
            expectEquals (info.m_inputLatencySamples, 0);
            expect (! info.m_driverXruns.has_value());
            expectEquals (info.m_juceXruns, 0);
            expectGreaterThan (info.m_blocks, (std::int64_t) 100);
            expectGreaterThan (info.m_callbackMeanUs, 0.0);
            expectGreaterOrEqual (info.m_callbackMaxUs, info.m_callbackMeanUs);
            expectGreaterOrEqual (info.m_allTimeMaxUs, info.m_callbackMaxUs);
            expect (info.m_load > 0.0 && info.m_load < 1.0, juce::String (info.m_load));
            expectGreaterOrEqual (info.m_peakLoad, info.m_load);

            expect (core.resetPerformance().wasOk());
            expectLessThan (core.getPerformance().m_blocks, info.m_blocks);
        }

        beginTest ("performance events arrive about once a second");
        {
            std::vector<MBoxEvent> events;
            const auto listener = core.addEventListener ([&] (const MBoxEvent& event)
            {
                if (event.m_name == MBoxComAPI::Event::performance)
                    events.push_back (event);
            });

            juce::MessageManager::getInstance()->runDispatchLoopUntil (2600);
            core.removeEventListener (listener);
            expect (events.size() >= 2 && events.size() <= 4, juce::String ((int) events.size()));

            if (! events.empty())
            {
                const auto data = juce::JSON::parse (juce::String (events.back().m_json));
                expect (! (bool) data["device"]);
                expectEquals ((int) data["bufferSize"], MBoxRenderer::maxChunkSize);
                expect (data["driverXruns"].isVoid());
                expect (data.hasProperty ("callbackMeanUs") && data.hasProperty ("load") && data.hasProperty ("overruns"));
            }
        }

        beginTest ("The loopback measurement needs a real device and a stopped transport");
        {
            bool called = false;
            const auto result = core.measureLoopbackLatency (1, 1, [&] (const MBoxLoopbackResult&) { called = true; });
            expect (! result.wasOk());
            expect (juce::String (result.m_message).contains ("No audio device"), result.m_message);
            expect (! core.isMeasuringLoopbackLatency());
            juce::MessageManager::getInstance()->runDispatchLoopUntil (100);
            expect (! called);
        }

        beginTest ("TCP: getPerformance, resetPerformance, measureLoopbackLatency");
        {
            MBoxServer server (core);
            bool hello = true;
            auto request = [&] (const juce::String& line) { return juce::JSON::parse (server.handleRequestLine (line, hello)); };

            const auto performance = request ("{\"id\":1,\"method\":\"getPerformance\"}")["result"];
            expect (performance.isObject());
            expectEquals ((double) performance["sampleRate"], supportedSampleRate);
            expect (performance["driverXruns"].isVoid());
            expect (performance.hasProperty ("allTimeMaxUs") && performance.hasProperty ("inputLatencyMs")
                    && performance.hasProperty ("requestedBufferSize") && performance.hasProperty ("cpuUsage"));
            expect (performance.hasProperty ("droppedMidi"));
            expectEquals ((int) performance["droppedMidi"], 0);
            expectEquals ((int) core.getPerformance().m_droppedMidi, 0);
            expect (performance.hasProperty ("stemUnderruns"));
            expectEquals ((int) performance["stemUnderruns"], 0);

            // The live pool: the automatic thread count by default (nothing loaded: nothing ran in parallel)
            expectEquals ((int) performance["liveThreads"], MBoxRenderer::getAutomaticLiveThreads());
            expectEquals ((int) performance["liveWorkgroupThreads"], 0);
            expect (performance.hasProperty ("liveParallel") && performance.hasProperty ("liveParallelShare")
                    && performance.hasProperty ("liveWorkerShare"));
            expect (! (bool) performance["liveParallel"]);

            expect (request ("{\"id\":2,\"method\":\"resetPerformance\"}")["result"].isObject());

            expectEquals ((int) request ("{\"id\":3,\"method\":\"measureLoopbackLatency\",\"params\":{\"output\":1}}")["error"]["code"],
                          (int) MBoxComAPI::badParameters);
            expectEquals ((int) request ("{\"id\":4,\"method\":\"measureLoopbackLatency\",\"params\":{\"output\":1,\"input\":1}}")["error"]["code"],
                          (int) MBoxComAPI::rejected);
        }

        beginTest ("The loopback result's JSON: measured figures are null on failure");
        {
            MBoxLoopbackResult result;
            result.m_ok = false;
            result.m_message = "No signal found";
            result.m_outputChannel = 3;
            result.m_inputChannel = 1;
            result.m_reportedSamples = 300;
            auto json = MBoxServer::toJson (result);
            expect (! (bool) json["ok"]);
            expect (json["measuredSamples"].isVoid() && json["differenceMs"].isVoid());
            expectEquals ((int) json["output"], 3);
            expectEquals ((int) json["reportedSamples"], 300);

            result.m_ok = true;
            result.m_measuredSamples = 320;
            result.m_differenceSamples = 20;
            json = MBoxServer::toJson (result);
            expectEquals ((int) json["measuredSamples"], 320);
            expectEquals ((int) json["differenceSamples"], 20);
        }
    }
};

static MBoxPerformanceTests performanceTests;
