#include "MBoxRenderScenario.h"
#include "MBoxCoreAudio.h"

#include <chrono>
#include <thread>

using namespace MBoxRenderScenario;

//==============================================================================
// Pre-rendering (MBoxRenderer.h, "Pre-rendering"; MBoxPreRenderer): the recorded tracks rendered
// ahead by workers, against the inline path. OnDemand runs (the audio thread renders exactly what
// it reads) must give the inline output bit for bit; Manual runs (pumpPreRender between blocks)
// show the workers' behaviour deterministically: read-ahead, underruns, generations, rebuilds;
// a Threads run soaks the real workers.
//==============================================================================
namespace
{
    using Mode = MBoxRenderer::PreRenderMode;

   #if defined (__SANITIZE_THREAD__) || defined (__SANITIZE_ADDRESS__)
    constexpr bool sanitized = true;
   #elif defined (__has_feature)
    #if __has_feature (thread_sanitizer) || __has_feature (address_sanitizer)
    constexpr bool sanitized = true;
    #else
    constexpr bool sanitized = false;
    #endif
   #else
    constexpr bool sanitized = false;
   #endif

    MBoxRenderer::PreRenderOptions preRender (Mode mode, double aheadSeconds = 0.04, int workers = 1)
    {
        MBoxRenderer::PreRenderOptions options;
        options.m_mode = mode;
        options.m_aheadSeconds = aheadSeconds;
        options.m_workers = workers;
        return options;
    }

    // Runs a scenario through a renderer: render (numFrames) processes blocks (sizes cycling
    // through m_blockSizes), keeping every output sample, then (m_meters) every meter.
    // m_beforeBlock (when set) runs before each block: a pump in Manual mode.
    struct Run
    {
        Run (const ScenarioOptions& options, const MBoxRenderer::PreRenderOptions& preRenderOptions,
             std::vector<int> blockSizes = { 64, 100, 1, 128, 37, 256, 300, 63, 512, 2, 127 })
            : m_blockSizes (std::move (blockSizes)), m_input (3 * 44100)
        {
            m_renderer.setPreRender (preRenderOptions);
            m_scenario = buildScenario (m_renderer, options);

            if (preRenderOptions.m_mode == Mode::Manual)
                m_beforeBlock = [] (MBoxRenderer& renderer) { renderer.pumpPreRender(); };
        }

        void render (int numFrames)
        {
            while (numFrames > 0)
            {
                const auto length = juce::jmin (numFrames, m_blockSizes[m_blockIndex++ % m_blockSizes.size()]);
                m_outputs.clear();

                if (m_beforeBlock)
                    m_beforeBlock (m_renderer);

                m_renderer.process (m_input.at (m_frame, length), numInputs, m_outputs.getArrayOfWritePointers(), numOutputs, length);

                for (int i = 0; i < length; ++i)
                    for (int ch = 0; ch < numOutputs; ++ch)
                        m_data.push_back (m_outputs.getSample (ch, i));

                m_frame += length;
                numFrames -= length;
            }

            if (! m_meters)
                return;

            for (int bus = 1; bus <= numberOfMixBus; ++bus)
            {
                m_data.push_back (m_renderer.takeMasterPeak (bus));
                m_data.push_back (m_renderer.takeMetronomePeak (bus));
            }

            for (auto& song : m_scenario->m_player->m_songs)
                for (auto& track : song->m_tracks)
                    for (auto& mix : track.m_mix)
                        m_data.push_back (mix->takePeak());
        }

        MBoxSongPlayer& song (int index)  { return *m_scenario->m_player->m_songs[(size_t) index]; }

        MBoxSongPlayer::Track& wav (int songIndex, int index)
        {
            for (auto& track : song (songIndex).m_tracks)
                if (track.m_type == TrackType::Audio && index-- == 0)
                    return track;

            return song (songIndex).m_tracks.front();
        }

        MBoxRenderer m_renderer;
        std::unique_ptr<Scenario> m_scenario;
        std::vector<int> m_blockSizes;
        size_t m_blockIndex { 0 };
        InputSignal m_input;
        juce::AudioBuffer<float> m_outputs { numOutputs, 512 };
        std::vector<float> m_data;
        std::int64_t m_frame { 0 };
        bool m_meters { true };
        std::function<void (MBoxRenderer&)> m_beforeBlock;
    };

    // The first value from 'from' where two runs differ, as text (empty when they are the same)
    juce::String firstDifference (const std::vector<float>& a, const std::vector<float>& b, size_t from = 0)
    {
        if (a.size() != b.size())
            return "sizes " + juce::String ((int) a.size()) + " and " + juce::String ((int) b.size());

        for (size_t i = from; i < a.size(); ++i)
            if (! juce::exactlyEqual (a[i], b[i]))
                return "value " + juce::String ((int) i) + ": " + juce::String (a[i], 9) + " and " + juce::String (b[i], 9);

        return {};
    }

    // A published playlist of one song (bars 1 to 5, metronome off, no plugin), with an audio
    // track at bar 1 per generator (frame -> left, right), each file numFrames long
    struct WavSong
    {
        MBoxTest::TemporaryDirectory m_temp;
        MBoxAudioClipCache m_clips;
        MBoxPlaylistPlayer* m_player { nullptr };
    };

    std::unique_ptr<WavSong> publishWavSong (MBoxRenderer& renderer,
                                             const std::vector<std::function<std::pair<float, float> (std::int64_t)>>& generators,
                                             std::int64_t numFrames)
    {
        auto result = std::make_unique<WavSong>();
        MBoxPlaylist playlist ("P");
        playlist.addSong ("A");
        auto& song = *playlist.getSongInstance ("A");

        for (size_t i = 0; i < generators.size(); ++i)
        {
            const auto file = result->m_temp.m_directory.getChildFile ("wav" + juce::String ((int) i) + ".wav");
            MBoxTest::writeWav (file, numFrames, generators[i]);
            int id = 0;
            song.addTrack (std::make_unique<MBoxAudioTrack> (0, "Wav " + juce::String ((int) i)), &id);
            song.setAudioFile (id, file);
            song.setAudioStart (id, { 1, 1, 1, 0 });
        }

        song.setLeftLocator ({ 1, 1, 1, 0 });
        song.setRightLocator ({ 5, 1, 1, 0 });
        song.setMetronomeState (MetronomeState::Off);

        const auto banks = createDefaultBanks();
        const MBoxRig rig;
        const MBoxPlayerBuildContext context { result->m_clips, nullptr, banks, rig, sampleRate, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
        juce::String error;
        auto player = buildPlaylistPlayer (playlist, context, error);

        if (player == nullptr)
            return nullptr;

        result->m_player = player.get();
        renderer.publish (std::move (player));
        return result;
    }

    // Renders a block (silent inputs) into outputs
    void processBlock (MBoxRenderer& renderer, juce::AudioBuffer<float>& outputs, int numFrames = 64)
    {
        static const juce::AudioBuffer<float> silence = []
        {
            juce::AudioBuffer<float> buffer (numInputs, 512);
            buffer.clear();
            return buffer;
        }();

        outputs.clear();
        renderer.process (silence.getArrayOfReadPointers(), numInputs, outputs.getArrayOfWritePointers(), outputs.getNumChannels(), numFrames);
    }
}

//==============================================================================
class MBoxPreRenderTests final : public juce::UnitTest
{
public:
    MBoxPreRenderTests() : juce::UnitTest ("MBoxPreRender", "MBox") {}

    void runTest() override
    {
        testOnDemandEquivalence();
        testReadAhead();
        testMixMoves();
        testUnderrun();
        testGenerations();
        testRebuilds();
        testThreads();
        testMappedFiles();
        testCoreShutdown();
    }

private:
    // Runs the same script inline and pre-rendered on demand, and expects the same output
    void expectSameAsInline (const juce::String& what, const ScenarioOptions& options, const std::function<void (Run&)>& script)
    {
        Run inlineRun (options, {});
        Run onDemandRun (options, preRender (Mode::OnDemand));
        script (inlineRun);
        script (onDemandRun);
        const auto difference = firstDifference (inlineRun.m_data, onDemandRun.m_data);
        expect (difference.isEmpty(), what + ": " + difference);
        expectEquals ((int) onDemandRun.m_renderer.getStemUnderruns(), 0, what + ": underruns");
    }

    // Play, mix moves, pause and resume, a jump while playing, the end of song A continuing to
    // song B, a stop (and its flush), song selections, a play stopped while it primes
    static void transportScript (Run& run)
    {
        auto& renderer = run.m_renderer;
        run.render (1000);
        renderer.play();
        run.render (bar / 2);
        run.wav (0, 1).m_mix[0]->m_gain = 0.5f;
        run.wav (0, 0).m_mix[1]->m_balance = -0.5f;
        run.render (3000);
        renderer.pause();
        run.render (5000);
        renderer.play();
        run.render (3000);
        renderer.playFrom (bar + 123);
        run.render (bar / 2);

        // Song A ends at bar 7: continue to song B
        renderer.playFrom (6 * bar - 20000);
        run.render (20000 + 3 * 44100 + bar / 2);
        jassert (renderer.getStatus().m_songIndex == 1);

        renderer.stop();
        run.render (30000);
        renderer.selectSong (0);
        run.render (1000);
        renderer.play();
        run.render (bar / 4);
        renderer.selectSong (1);
        run.render (2000);
        renderer.play();
        run.render (300);
        renderer.stop();
        run.render (2000);
        renderer.playFrom (bar);
        run.render (5000);
    }

    void testOnDemandEquivalence()
    {
        beginTest ("Pre-rendered on demand, the output is the inline one bit for bit");

        ScenarioOptions simple;
        simple.m_liveInputs = 0;
        simple.m_wavTracks = 1;
        simple.m_wavInserts = false;
        simple.m_infoMidiDmx = false;
        simple.m_metronome = false;
        simple.m_masters = false;
        simple.m_insertBudget = 100;

        expectSameAsInline ("one WAV, padded", simple, [] (Run& run)
        {
            run.render (1000);
            run.m_renderer.play();
            run.render (3 * 44100);
        });

        // Latent inserts differing per bus, a latent master on bus 1, count-in, no end delay
        ScenarioOptions full;
        full.m_secondSong = true;
        expectSameAsInline ("full playlist", full, transportScript);

        // An end delay longer than the read-ahead, no count-in, a larger insert budget
        ScenarioOptions delayed = full;
        delayed.m_endDelaySeconds = 1;
        delayed.m_metronome = false;
        delayed.m_insertBudget = 500;
        expectSameAsInline ("end delay, no count-in, budget", delayed, transportScript);

        // No latency anywhere: nothing read ahead
        ScenarioOptions plain = full;
        plain.m_masters = false;
        plain.m_wavInserts = false;
        plain.m_slotPlugins = false;
        plain.m_liveInserts = false;
        expectSameAsInline ("no latency", plain, transportScript);

        // An alignment group and the master bypass switched while playing
        ScenarioOptions grouped = full;
        grouped.m_alignmentGroup = true;
        expectSameAsInline ("alignment group, master bypass", grouped, [] (Run& run)
        {
            run.render (1000);
            run.m_renderer.play();
            run.render (bar / 2);
            run.m_renderer.setLiveBypassesMaster (1, true);
            run.render (5000);
            run.m_renderer.setLiveBypassesMaster (1, false);
            run.m_renderer.setLiveBypassesMaster (2, true);
            run.render (bar / 2);
        });
    }

    // Manual mode, the workers pumped before each block: the start waits one block for them
    // (the pump comes before the block that starts), then the output is the inline one a block
    // later (the plugins only delay, and nothing but the recorded material and the clicks plays),
    // the rings filled ahead, nothing running dry
    void testReadAhead()
    {
        beginTest ("Pumped between blocks, the stems are read ahead and nothing runs dry");

        ScenarioOptions options;
        options.m_liveInputs = 0;
        options.m_pluginStages = 0;
        options.m_secondSong = true;

        Run inlineRun (options, {}, { 64 });
        Run manualRun (options, preRender (Mode::Manual), { 64 });

        for (auto* run : { &inlineRun, &manualRun })
        {
            run->m_meters = false;
            run->render (1024);
            run->m_renderer.play();
        }

        inlineRun.render (4 * 44100);
        manualRun.render (4 * 44100 + 64);

        bool same = true;
        const auto shift = (size_t) (64 * numOutputs);

        for (size_t i = 1024 * numOutputs; i < inlineRun.m_data.size(); ++i)
            same = same && juce::exactlyEqual (inlineRun.m_data[i], manualRun.m_data[i + shift]);

        expect (same, "the pumped output is the inline one, a block later");
        expectEquals ((int) manualRun.m_renderer.getStemUnderruns(), 0);
    }

    // A fader, a pan, a mute: heard from the next block, not after the read-ahead
    void testMixMoves()
    {
        beginTest ("Mix moves take effect on the next block, not after the read-ahead");

        ScenarioOptions options;
        options.m_liveInputs = 0;
        options.m_wavTracks = 2;
        options.m_infoMidiDmx = false;
        options.m_metronome = false;
        options.m_masters = false;

        for (const auto move : { 0, 1, 2 })
        {
            Run reference (options, preRender (Mode::Manual, 0.2), { 64 });
            Run moved (options, preRender (Mode::Manual, 0.2), { 64 });

            for (auto* run : { &reference, &moved })
            {
                run->m_meters = false;
                run->m_renderer.play();
                run->render (2 * 44100);
            }

            const auto before = moved.m_data.size();
            auto& mix = *moved.wav (0, 0).m_mix[0];

            if (move == 0)       mix.m_gain = 0.25f;
            else if (move == 1)  mix.m_balance = 1.0f;
            else                 mix.m_mute = true;

            reference.render (64);
            moved.render (64);

            bool differs = false;

            for (size_t i = before; i < moved.m_data.size(); ++i)
                differs = differs || ! juce::exactlyEqual (reference.m_data[i], moved.m_data[i]);

            expect (differs, "the move changes the very next block (" + juce::String (move) + ")");

            // A mute is complete after the 10 ms fade, though 200 ms are rendered ahead
            if (move == 2)
            {
                moved.render (512);
                mix.takePeak();
                moved.render (64);
                expectEquals (mix.takePeak(), 0.0f);
            }
        }
    }

    // The pump withheld: the stems run dry (silent, counted), the live inputs and the metronome
    // go on, nothing waits; pumped again, the stems rejoin on the right frames
    void testUnderrun()
    {
        beginTest ("A stem that runs dry is silent and counted; it rejoins on the right frames");

        ScenarioOptions options;
        options.m_liveInputs = 1;
        options.m_slotPlugins = false;
        options.m_liveInserts = false;
        options.m_diOutputs = false;
        options.m_wavTracks = 2;
        options.m_wavInserts = false;
        options.m_infoMidiDmx = false;
        options.m_masters = false;

        Run reference (options, preRender (Mode::Manual), { 64 });
        Run starved (options, preRender (Mode::Manual), { 64 });
        constexpr int withheldFrom = 3 * 44100, withheldTo = withheldFrom + 30000;

        starved.m_beforeBlock = [&starved] (MBoxRenderer& renderer)
        {
            if (starved.m_frame < withheldFrom || starved.m_frame >= withheldTo)
                renderer.pumpPreRender();
        };

        for (auto* run : { &reference, &starved })
        {
            run->m_meters = false;
            run->m_renderer.play();
            run->render (withheldFrom);
        }

        expectEquals ((int) starved.m_renderer.getStemUnderruns(), 0);

        // Withheld: past what was rendered ahead (40 ms), the WAVs fall silent; the live input
        // and the metronome don't
        auto& wavMix = *starved.wav (0, 0).m_mix[0];
        auto& liveMix = *starved.song (0).m_tracks.front().m_mix[0];
        float wavPeak = 0.0f, livePeak = 0.0f, metronomePeak = 0.0f;
        reference.render (4096);
        starved.render (4096);
        wavMix.takePeak();
        liveMix.takePeak();

        while (starved.m_frame < withheldTo)
        {
            reference.render (64);
            starved.render (64);
            wavPeak = juce::jmax (wavPeak, wavMix.takePeak());
            livePeak = juce::jmax (livePeak, liveMix.takePeak());
            metronomePeak = juce::jmax (metronomePeak, starved.m_renderer.takeMetronomePeak (1));
        }

        expectEquals (wavPeak, 0.0f, "the WAV is silent once its rings are empty");
        expectGreaterThan (livePeak, 0.05f, "the live input goes on");
        expectGreaterThan (metronomePeak, 0.05f, "the metronome goes on");
        expectGreaterThan ((int) starved.m_renderer.getStemUnderruns(), 0, "the underruns are counted");

        // Pumped again: the stems start a block after the read position, on the right frames
        reference.render (4096);
        starved.render (4096);
        const auto underruns = starved.m_renderer.getStemUnderruns();
        reference.render (44100);
        starved.render (44100);
        expectEquals (starved.m_renderer.getStemUnderruns(), underruns, "no more underruns");

        const auto from = starved.m_data.size() - (size_t) (44100 * numOutputs);
        expect (firstDifference (reference.m_data, starved.m_data, from).isEmpty(), "after rejoining, the output is the one that never ran dry");
    }

    // A jump: what the rings hold for the old target is never heard, even when the workers don't
    // render the new one in time
    void testGenerations()
    {
        beginTest ("Audio rendered for an old target is never heard after a jump");

        // Bar 1 is +0.5, bars 2 and later -0.5: a positive sample after jumping to bar 2 would
        // come from the old target
        MBoxRenderer renderer;
        renderer.setPreRender (preRender (Mode::Manual, 0.2));
        const auto song = publishWavSong (renderer, { [] (std::int64_t frame) { return frame < bar ? std::pair { 0.5f, 0.5f } : std::pair { -0.5f, -0.5f }; } },
                                          4 * bar);
        expect (song != nullptr);

        if (song == nullptr)
            return;

        juce::AudioBuffer<float> outputs (numOutputs, 512);
        renderer.play();

        for (int i = 0; i < 400; ++i)
        {
            renderer.pumpPreRender();
            processBlock (renderer, outputs);
        }

        expectGreaterThan (outputs.getSample (0, 10), 0.4f, "bar 1 plays");

        // The jump, the workers not pumped for longer than the start waits for them
        renderer.playFrom (bar + 1000);
        bool jumped = false, positive = false, negative = false;

        for (int i = 0; i < 400; ++i)
        {
            if (i >= 150)
                renderer.pumpPreRender();

            const auto wasJumped = jumped;
            processBlock (renderer, outputs);
            jumped = jumped || renderer.getStatus().m_position >= bar;

            if (! wasJumped)
                continue;

            for (int ch = 0; ch < 2; ++ch)
            {
                for (int s = 0; s < 64; ++s)
                {
                    positive = positive || outputs.getSample (ch, s) > 1.0e-6f;
                    negative = negative || outputs.getSample (ch, s) < -0.4f;
                }
            }
        }

        expect (jumped);
        expect (! positive, "nothing of the old target is heard");
        expect (negative, "the new target is heard once rendered");
        expectGreaterThan ((int) renderer.getStemUnderruns(), 0, "the start that couldn't wait any longer counted");
    }

    // A single-song rebuild (shared rings: the stems carry on) and a full build (new rings:
    // rendered again) while playing; the old player is freed only once the workers moved on
    void testRebuilds()
    {
        beginTest ("Rebuilds while playing: the stems carry on or start again; players are freed after the workers");

        // (No slot plugins: the scenario adds the slot changes to the runtime player only, so a
        // rebuild from the model would switch the live inputs to their dry chain)
        ScenarioOptions options;
        options.m_liveInputs = 2;
        options.m_slotPlugins = false;
        options.m_infoMidiDmx = false;
        options.m_pluginStages = 0;

        const auto banks = createDefaultBanks();
        MBoxRig rig;
        rig.m_insertLatencyBudget = options.m_insertBudget;

        auto contextFor = [&] (Scenario& scenario)
        {
            return MBoxPlayerBuildContext { scenario.m_clips, nullptr, banks, rig, sampleRate, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
        };

        // A silent track added to the song playing: the other stems carry on through the swap,
        // so the output is the one without the rebuild
        {
            Run reference (options, preRender (Mode::Manual), { 64 });
            Run rebuilt (options, preRender (Mode::Manual), { 64 });

            for (auto* run : { &reference, &rebuilt })
            {
                run->m_meters = false;
                run->m_renderer.play();
                run->render (2 * 44100);
            }

            auto& playlist = *rebuilt.m_scenario->m_playlist;
            auto& model = *playlist.getSongInstance ("A");
            const auto silent = rebuilt.m_scenario->m_temp.m_directory.getChildFile ("silent.wav");
            MBoxTest::writeWav (silent, 44100, [] (auto) { return std::pair { 0.0f, 0.0f }; });
            int id = 0;
            model.addTrack (std::make_unique<MBoxAudioTrack> (0, "Silent"), &id);
            model.setAudioFile (id, silent);

            juce::String error;
            auto player = rebuildSongPlayer (playlist, "A", MBoxPlaylistPlayer (*rebuilt.m_scenario->m_player), contextFor (*rebuilt.m_scenario), error);
            expect (player != nullptr, error);

            if (player != nullptr)
            {
                const auto* rings = rebuilt.m_scenario->m_player->m_stemRings.get();
                rebuilt.m_scenario->m_player = player.get();
                rebuilt.m_renderer.publish (std::move (player));
                expect (rebuilt.m_renderer.getPublishedPlayer()->m_stemRings.get() == rings, "the rings are shared");

                reference.render (44100);
                rebuilt.render (44100);
                const auto difference = firstDifference (reference.m_data, rebuilt.m_data);
                expect (difference.isEmpty(), "the stems carried on through the swap: " + difference);
                expectEquals ((int) rebuilt.m_renderer.getStemUnderruns(), 0);
            }
        }

        // A full build: new chains and rings, swapped at the fade's silence; the old player lives
        // until the workers have seen the new one
        {
            Run run (options, preRender (Mode::Manual), { 64 });
            run.m_meters = false;
            run.m_renderer.play();
            run.render (2 * 44100);

            std::weak_ptr<MBoxSongPlayer> oldSong = run.m_scenario->m_player->m_songs[0];
            juce::String error;
            auto player = buildPlaylistPlayer (*run.m_scenario->m_playlist, contextFor (*run.m_scenario), error);
            expect (player != nullptr, error);

            if (player != nullptr)
            {
                auto* published = player.get();
                run.m_scenario->m_player = published;
                run.m_renderer.publish (std::move (player));

                // Swapped in (the fade out takes 10 ms), the workers not pumped since
                run.m_beforeBlock = nullptr;
                run.render (2048);
                run.m_renderer.collectGarbage();
                expect (! oldSong.expired(), "kept while a worker may use it");

                run.m_beforeBlock = [] (MBoxRenderer& renderer) { renderer.pumpPreRender(); };
                run.render (64);
                run.m_renderer.collectGarbage();
                expect (oldSong.expired(), "freed once the workers moved on");

                // The new player's stems sound
                auto& wavMix = *published->m_songs[0]->m_tracks[(size_t) options.m_liveInputs].m_mix[0];
                run.render (22050);
                wavMix.takePeak();
                run.render (4096);
                expectGreaterThan (wavMix.takePeak(), 0.01f);
            }
        }
    }

    // The real workers: a paced audio thread at 64 frames, the message thread jumping, pausing,
    // moving the mix and rebuilding meanwhile; then the renderer destroyed while playing
    void testThreads()
    {
        beginTest ("Real workers: a paced 64-frame audio thread through jumps, pauses, mix moves and rebuilds");

        ScenarioOptions options;
        options.m_liveInputs = 4;
        options.m_wavTracks = 6;
        options.m_pluginStages = 1;
        options.m_secondSong = true;

        const auto banks = createDefaultBanks();
        MBoxRig rig;

        auto renderer = std::make_unique<MBoxRenderer>();
        renderer->setPreRender (preRender (Mode::Threads, 0.04, 2));
        const auto scenario = buildScenario (*renderer, options);
        expect (scenario != nullptr);

        if (scenario == nullptr)
            return;

        std::atomic<bool> running { true };
        std::atomic<int> lateBlocks { 0 };

        std::thread audio ([&]
        {
            juce::AudioBuffer<float> outputs (numOutputs, 64);
            InputSignal input (44100);
            std::int64_t frame = 0;
            const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration> (std::chrono::duration<double> (64.0 / sampleRate));
            auto deadline = std::chrono::steady_clock::now();

            while (running.load())
            {
                outputs.clear();
                renderer->process (input.at (frame, 64), numInputs, outputs.getArrayOfWritePointers(), numOutputs, 64);
                frame += 64;
                deadline += period;

                if (std::chrono::steady_clock::now() > deadline)
                {
                    lateBlocks.fetch_add (1);
                    deadline = std::chrono::steady_clock::now();
                }
                else
                {
                    std::this_thread::sleep_until (deadline);
                }
            }
        });

        juce::Random random (42);
        renderer->play();

        for (int step = 0; step < 20; ++step)
        {
            std::this_thread::sleep_for (std::chrono::milliseconds (150));
            renderer->collectGarbage();
            auto* player = renderer->getPublishedPlayer();

            switch (step % 5)
            {
                case 0:  renderer->playFrom ((std::int64_t) random.nextInt (5 * bar)); break;
                case 1:  player->m_songs[0]->m_tracks[(size_t) options.m_liveInputs].m_mix[0]->m_gain = random.nextFloat(); break;
                case 2:  renderer->pause(); std::this_thread::sleep_for (std::chrono::milliseconds (50)); renderer->play(); break;
                case 3:
                {
                    juce::String error;
                    const MBoxPlayerBuildContext context { scenario->m_clips, nullptr, banks, rig, sampleRate, MBoxRenderer::maxChunkSize,
                                                           0.0, {}, {}, {} };
                    auto rebuilt = step % 10 == 3 ? buildPlaylistPlayer (*scenario->m_playlist, context, error)
                                                  : rebuildSongPlayer (*scenario->m_playlist, "A", MBoxPlaylistPlayer (*player), context, error);

                    if (rebuilt != nullptr)
                        renderer->publish (std::move (rebuilt));
                    break;
                }
                default: renderer->setLiveBypassesMaster (1 + step % 2, step % 3 == 0); break;
            }
        }

        // Steady playing for a while, then the renderer destroyed while the workers run
        const auto underrunsBefore = renderer->getStemUnderruns();
        std::this_thread::sleep_for (std::chrono::milliseconds (500));
        const auto steadyUnderruns = renderer->getStemUnderruns() - underrunsBefore;
        const auto workerSeconds = renderer->getPreRenderWorkerSeconds();
        running = false;
        audio.join();
        renderer->collectGarbage();

        logMessage ("Threads: " + juce::String ((int) renderer->getStemUnderruns()) + " underruns in all, "
                    + juce::String ((int) steadyUnderruns) + " in steady play, " + juce::String (lateBlocks.load()) + " late blocks, "
                    + juce::String (workerSeconds, 3) + " s of worker time");

        expectGreaterThan (workerSeconds, 0.0);

        // A machine too slow for real time (a sanitizer build) starves the workers too
        if (! sanitized && lateBlocks.load() < 20)
        {
            expectEquals ((int) steadyUnderruns, 0, "no underrun in steady play");
            expectEquals ((int) renderer->getStemUnderruns(), 0, "no underrun at all");
        }

        renderer.reset();
    }

    // Memory-mapped WAVs: the same output as decoded ones, while the cache holds none of their
    // samples; a missing or truncated file fails to load
    void testMappedFiles()
    {
        beginTest ("Memory-mapped WAVs play as decoded ones while the cache holds none of their audio");

        ScenarioOptions decoded;
        decoded.m_secondSong = true;
        ScenarioOptions mapped = decoded;
        mapped.m_mapFiles = true;

        Run decodedRun (decoded, preRender (Mode::OnDemand));
        Run mappedOnDemand (mapped, preRender (Mode::OnDemand));

        for (auto* run : { &decodedRun, &mappedOnDemand })
            transportScript (*run);

        expect (firstDifference (decodedRun.m_data, mappedOnDemand.m_data).isEmpty(), "mapped samples render as decoded ones");

        const auto& clips = mappedOnDemand.m_scenario->m_clips;
        const auto& decodedClips = decodedRun.m_scenario->m_clips;
        expectEquals ((int) clips.getTotalSizeInBytes(), 0, "nothing held in memory");
        expectEquals ((int) clips.getMappedSizeInBytes(), (int) decodedClips.getTotalSizeInBytes(), "every WAV mapped");
        expectGreaterThan ((int) clips.getMappedSizeInBytes(), 40 * 44100 * 4 / 1000 * 100, "far more than the read-ahead");

        // Missing, then truncated
        MBoxTest::TemporaryDirectory temp;
        MBoxAudioClipCache cache (true);
        juce::String error;
        expect (cache.getOrLoad (temp.m_directory.getChildFile ("missing.wav"), error) == nullptr);
        expect (error.isNotEmpty());

        const auto whole = temp.m_directory.getChildFile ("whole.wav");
        expect (MBoxTest::writeWav (whole, 44100, [] (auto) { return std::pair { 0.5f, -0.5f }; }).wasOk());
        juce::MemoryBlock bytes;
        expect (whole.loadFileAsData (bytes));
        const auto truncated = temp.m_directory.getChildFile ("truncated.wav");
        expect (truncated.replaceWithData (bytes.getData(), bytes.getSize() / 2));

        error.clear();
        const auto clip = cache.getOrLoad (truncated, error);
        // (JUCE's reader takes the length the file holds: the clip is shorter, never mapped past the end)
        expect (clip != nullptr ? (std::int64_t) clip->getMappedSizeInBytes() <= truncated.getSize() && clip->m_numFrames < 44100
                                : error.isNotEmpty(), "a truncated file loads what it holds, or fails: " + error);

        error.clear();
        const auto good = cache.getOrLoad (whole, error);
        expect (good != nullptr && good->isMapped() && good->m_numFrames == 44100, error);

        if (good != nullptr && good->isMapped())
        {
            expectEquals ((int) good->getSamples()[0], 16384);
            expectEquals ((int) good->getSamples()[2 * 44099 + 1], -16384);
        }
    }

    // MBoxCoreAudio pre-renders by default: its recorded tracks are heard through the null
    // device, and destroying it while playing joins the workers
    void testCoreShutdown()
    {
        beginTest ("MBoxCoreAudio pre-renders by default and shuts down while playing");

        MBoxTest::TemporaryDirectory temp;
        MBoxCoreOptions options;
        options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
        options.m_tcpPort = 0;
        options.m_openAudioDevice = false;

        MBoxCoreAudio core (options);
        expect (core.addPlaylist ("Set").wasOk());
        expect (core.addSong ("Set", "Song").wasOk());
        auto* song = core.getSongInstance ("Set", "Song");
        int trackIds[2] {};
        const auto source = temp.m_directory.getChildFile ("source.wav");
        expect (MBoxTest::writeWav (source, 8 * 44100, [] (auto) { return std::pair { 0.25f, 0.25f }; }).wasOk());

        for (auto& id : trackIds)
        {
            expect (song->addTrack (std::make_unique<MBoxAudioTrack> (0, song->makeUniqueTrackName ("Backing")), &id).wasOk());
            expect (core.importAudioFile ("Set", "Song", id, source.getFullPathName().toStdString()).wasOk());
        }

        expect (core.selectSong ("Set", "Song").wasOk());
        expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "Song"; }));
        expect (core.play().wasOk());

        float peak = 0.0f;
        expect (MBoxTest::waitUntil ([&] { peak = juce::jmax (peak, core.takeTrackPeak (1, trackIds[1])); return peak > 0.2f; }, 5000));
        expectWithinAbsoluteError (peak, 0.25f, 0.01f);
        MBoxTest::waitUntil ([] { return false; }, 300);
        expectEquals ((int) core.getPerformance().m_stemUnderruns, 0);
        expectEquals (core.getTransportInfo().m_state, std::string ("playing"));
        // (destroyed here, playing)
    }
};

static MBoxPreRenderTests preRenderTests;
