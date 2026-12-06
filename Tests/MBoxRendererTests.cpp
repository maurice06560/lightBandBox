#include "MBoxTestUtilities.h"
#include "Plugins/MBoxPluginHost.h"
#include "MBoxCoreAudio.h"

#include <thread>

namespace
{
    // A plugin for the tests: a pure delay of delayFrames held in its own ring (its internal
    // state, which a stop should empty), reporting a settable latency and tail, and counting
    // its tail queries
    class TestDelayPlugin final : public juce::AudioPluginInstance
    {
    public:
        TestDelayPlugin (int delayFrames, double tailSeconds)
            : AudioPluginInstance (BusesProperties().withInput ("In", juce::AudioChannelSet::stereo())
                                                    .withOutput ("Out", juce::AudioChannelSet::stereo())),
              m_delayFrames (delayFrames), m_tailSeconds (tailSeconds)
        {
        }

        void changeLatency (int samples)  { setLatencySamples (samples); }
        void setTail (double seconds)     { m_tailSeconds = seconds; }
        int getTailQueries() const        { return m_tailQueries.load(); }

        void fillInPluginDescription (juce::PluginDescription& description) const override  { description.name = getName(); }
        const juce::String getName() const override  { return "TestDelay"; }

        bool isBusesLayoutSupported (const BusesLayout& layouts) const override
        {
            const auto in = layouts.getMainInputChannelSet();
            return in == layouts.getMainOutputChannelSet() && (in == juce::AudioChannelSet::mono() || in == juce::AudioChannelSet::stereo());
        }

        void prepareToPlay (double, int) override
        {
            m_ring.setSize (2, m_delayFrames);
            m_ring.clear();
            m_position = 0;
        }

        void releaseResources() override {}

        void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
        {
            const auto numChannels = juce::jmin (2, buffer.getNumChannels());
            auto position = m_position;

            for (int ch = 0; ch < numChannels; ++ch)
            {
                auto* ring = m_ring.getWritePointer (ch);
                auto* samples = buffer.getWritePointer (ch);
                position = m_position;

                for (int i = 0; i < buffer.getNumSamples(); ++i)
                {
                    std::swap (ring[position], samples[i]);
                    position = (position + 1) % m_delayFrames;
                }
            }

            m_position = position;
        }

        double getTailLengthSeconds() const override  { ++m_tailQueries; return m_tailSeconds; }
        bool acceptsMidi() const override  { return false; }
        bool producesMidi() const override  { return false; }
        juce::AudioProcessorEditor* createEditor() override  { return nullptr; }
        bool hasEditor() const override  { return false; }
        int getNumPrograms() override  { return 1; }
        int getCurrentProgram() override  { return 0; }
        void setCurrentProgram (int) override {}
        const juce::String getProgramName (int) override  { return {}; }
        void changeProgramName (int, const juce::String&) override {}
        void getStateInformation (juce::MemoryBlock&) override {}
        void setStateInformation (const void*, int) override {}

    private:
        const int m_delayFrames;
        double m_tailSeconds;
        mutable std::atomic<int> m_tailQueries { 0 };
        juce::AudioBuffer<float> m_ring;
        int m_position { 0 };
    };

    // A prepared chain holding one TestDelayPlugin, padded to totalLatency
    std::shared_ptr<MBoxEffectChain> makeDelayChain (int numChannels, int delayFrames, double tailSeconds, int totalLatency,
                                                     TestDelayPlugin** plugin = nullptr)
    {
        auto chain = std::make_shared<MBoxEffectChain> (numChannels);
        auto instance = std::make_unique<TestDelayPlugin> (delayFrames, tailSeconds);

        if (plugin != nullptr)
            *plugin = instance.get();

        chain->addPlugin (std::move (instance), false);
        chain->prepare (44100.0, MBoxRenderer::maxChunkSize);
        chain->setCompensatedLatency (totalLatency);
        return chain;
    }

    // A prepared chain holding one TestDelayPlugin that delays by latency and reports it, unpadded
    std::unique_ptr<MBoxEffectChain> makeLatentChainUnique (int numChannels, int latency, TestDelayPlugin** plugin = nullptr)
    {
        auto chain = std::make_unique<MBoxEffectChain> (numChannels);
        auto instance = std::make_unique<TestDelayPlugin> (latency, 0.0);
        instance->changeLatency (latency);

        if (plugin != nullptr)
            *plugin = instance.get();

        chain->addPlugin (std::move (instance), false);
        chain->prepare (44100.0, MBoxRenderer::maxChunkSize);
        return chain;
    }

    std::shared_ptr<MBoxEffectChain> makeLatentChain (int numChannels, int latency, TestDelayPlugin** plugin = nullptr)
    {
        return makeLatentChainUnique (numChannels, latency, plugin);
    }

    // The runtime track of a song that plays a strip
    MBoxSongPlayer::Track* findStripTrack (MBoxSongPlayer& song, const MBoxPlayerStrip& strip)
    {
        for (auto& track : song.m_tracks)
            if (track.m_strip == &strip)
                return &track;

        return nullptr;
    }

    // Renders numFrames in blocks of 128 with a single 1.0 sample at frame at of one device input
    // (of numInputs, at most 4), every other input sample silent
    juce::AudioBuffer<float> renderImpulse (MBoxRenderer& renderer, int inputChannel, int at, int numFrames, int numInputs = 2)
    {
        constexpr int maxInputs = 4, numOutputs = 8;
        numInputs = juce::jlimit (1, maxInputs, numInputs);
        juce::AudioBuffer<float> inputs (numInputs, numFrames), outputs (numOutputs, numFrames);
        inputs.clear();
        inputs.setSample (inputChannel, at, 1.0f);

        for (int start = 0; start < numFrames; start += 128)
        {
            const auto length = juce::jmin (128, numFrames - start);
            std::array<const float*, maxInputs> in {};
            std::array<float*, numOutputs> out;

            for (int ch = 0; ch < numInputs; ++ch)
                in[(size_t) ch] = inputs.getReadPointer (ch, start);

            for (int ch = 0; ch < numOutputs; ++ch)
                out[(size_t) ch] = outputs.getWritePointer (ch, start);

            renderer.process (in.data(), numInputs, out.data(), numOutputs, length);
        }

        return outputs;
    }

    float largestStep (const juce::AudioBuffer<float>& buffer, int channel)
    {
        float step = 0.0f;

        for (int i = 1; i < buffer.getNumSamples(); ++i)
            step = juce::jmax (step, std::abs (buffer.getSample (channel, i) - buffer.getSample (channel, i - 1)));

        return step;
    }
}

//==============================================================================
// The audio path, rendered offline: clicks, WAVs, locators, fades, song changes, mixing,
// live inputs, routing, latency padding and slot switching. Frames are checked exactly.
//==============================================================================
class MBoxRendererTests final : public juce::UnitTest
{
public:
    MBoxRendererTests() : juce::UnitTest ("MBoxRenderer", "MBox") {}

    void runTest() override
    {
        beginTest ("Test WAVs");   // expect() needs an open test group
        MBoxTest::TemporaryDirectory temp;
        const auto wav = temp.m_directory.getChildFile ("dc.wav");
        expect (MBoxTest::writeWav (wav, 4 * 44100, [] (auto) { return std::pair { 0.5f, -0.25f }; }).wasOk());
        const auto quarter = temp.m_directory.getChildFile ("quarter.wav");
        expect (MBoxTest::writeWav (quarter, 8 * 44100, [] (auto) { return std::pair { 0.25f, 0.25f }; }).wasOk());

        constexpr int beat = 22050;  // a quarter note at 120 BPM
        constexpr int bar = 4 * beat;
        constexpr int fade = 441;

        beginTest ("Count-in and metronome clicks land on exact frames");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Click");
            playlist.getSongInstance ("Click")->setMetronomeState (MetronomeState::On);
            MBoxRenderer renderer;
            load (renderer, playlist);

            renderer.play();
            const auto output = MBoxTest::render (renderer, 6 * beat + 100);

            // Silent right up to each click's frame, sounding just after it. (The first click
            // is also under the 10 ms play fade-in, so it's checked by its presence only.)
            expectGreaterThan (peak (output, 0, 2000), 0.0f);

            for (int click = 1; click < 6; ++click)
            {
                expectEquals (peak (output, click * beat - 1000, 1000), 0.0f, "before click " + juce::String (click));
                expectGreaterThan (peak (output, click * beat, 30), 0.0f, "click " + juce::String (click));
            }

            // Beat 1 of bar 1 is accented, beat 2 isn't
            expectGreaterThan (peak (output, 4 * beat, 2000), peak (output, 5 * beat, 2000) * 1.2f);
        }

        beginTest ("The metronome state changes live, without a rebuild");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Click");
            MBoxRenderer renderer;
            load (renderer, playlist);
            auto& song = *renderer.getPublishedPlayer()->m_songs[0];

            // Off: no count-in, no clicks
            renderer.play();
            expectEquals (peak (MBoxTest::render (renderer, 2 * beat), 0, 2 * beat), 0.0f);

            // On while playing: the beats click from the next block (at 2 and 3 beats)
            song.m_metronomeState = MetronomeState::On;
            const auto on = MBoxTest::render (renderer, beat + 100);
            expectGreaterThan (peak (on, 0, 30), 0.0f);
            expectEquals (peak (on, 3000, beat - 4000), 0.0f);
            expectGreaterThan (peak (on, beat, 30), 0.0f);

            // Off again: silent
            song.m_metronomeState = MetronomeState::Off;
            expectEquals (peak (MBoxTest::render (renderer, 2 * beat), 0, 2 * beat), 0.0f);
        }

        beginTest ("WAVs start on their exact frame and are cut outside the locators");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto& song = *playlist.getSongInstance ("Song");
            addAudioTrack (song, wav, { 2, 1, 1, 0 });
            MBoxRenderer renderer;
            load (renderer, playlist);

            renderer.play();
            const auto output = MBoxTest::render (renderer, bar + 1000);
            expectEquals (MBoxTest::findOnset (output, 0), bar);
            expectEquals (output.getSample (0, bar + 500), 0.5f);
            expectEquals (output.getSample (1, bar + 500), -0.25f);

            // Starting inside the WAV fades in over 10 ms
            expect (song.setLeftLocator ({ 2, 3, 1, 0 }).wasOk());
            MBoxRenderer fromLocator;
            load (fromLocator, playlist);
            fromLocator.play();
            const auto fromMiddle = MBoxTest::render (fromLocator, 1000);
            expectLessThan (std::abs (fromMiddle.getSample (0, 1)), 0.01f);
            expectEquals (fromMiddle.getSample (0, fade + 10), 0.5f);
        }

        beginTest ("Read ahead, a song's faded end is heard before the next one, and a start plays no stale audio");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("A");
            playlist.addSong ("B");
            auto& a = *playlist.getSongInstance ("A");
            addAudioTrack (a, wav, { 1, 1, 1, 0 });
            expect (a.setRightLocator ({ 2, 1, 1, 0 }).wasOk());   // inside the WAV: it's cut there
            a.setEndSongAction (EndSongAction::Continue);
            a.setEndSongDelay (0);

            // Recorded tracks read 1000 frames ahead, as a latent insert somewhere would make it.
            // A start primes the chains for that long first (the position holds), so position p
            // is heard at output frame p + latency.
            constexpr int latency = 1000;
            const auto banks = createDefaultBanks();
            const MBoxRig rig;
            const MBoxPlayerBuildContext context { m_clips, nullptr, banks, rig, 44100.0, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
            juce::String error;
            auto player = buildPlaylistPlayer (playlist, context, error);
            expect (player != nullptr, error);
            player->m_recordedReadAhead = latency;

            for (auto& song : player->m_songs)
                for (auto& track : song->m_tracks)
                    for (auto& inserts : track.m_inserts)
                        inserts->setCompensatedLatency (latency);

            MBoxRenderer renderer;
            renderer.publish (std::move (player));
            MBoxTest::render (renderer, 1);

            renderer.play();
            const auto output = MBoxTest::render (renderer, bar + latency + 2000);

            // Heard after the priming, faded out up to the right locator (the end read ahead is
            // all heard), then song B (no end delay: primed for the read-ahead, silent)
            expectEquals (output.getSample (0, latency + 1000), 0.5f);
            expectEquals (output.getSample (0, bar + latency - 500), 0.5f, "the end still in the delay is heard");
            expectLessThan (std::abs (output.getSample (0, bar + latency - 1)), 0.01f);
            expectEquals (peak (output, bar + latency, 2000), 0.0f);
            expectEquals (renderer.getStatus().m_songIndex, 1);

            float largestStep = 0.0f;

            for (int i = 1; i < output.getNumSamples(); ++i)
                largestStep = juce::jmax (largestStep, std::abs (output.getSample (0, i) - output.getSample (0, i - 1)));

            expectLessThan (largestStep, 0.01f, "no jump in the signal");

            // Stopped in the middle of A, then played again: the delays held A's audio
            renderer.stop();
            MBoxTest::render (renderer, 2000);
            renderer.selectSong (0);
            MBoxTest::render (renderer, 1);
            expectEquals (renderer.getStatus().m_songIndex, 0);
            renderer.play();
            expectEquals (MBoxTest::render (renderer, bar / 2).getSample (0, bar / 2 - 1), 0.5f);
            renderer.stop();
            MBoxTest::render (renderer, 2000);
            renderer.play();
            const auto restart = MBoxTest::render (renderer, latency + 1000);
            expectLessThan (peak (restart, 0, latency), 0.01f, "no stale audio at the start");
        }

        beginTest ("Pause fades out and keeps the position; play resumes from it");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            addAudioTrack (*playlist.getSongInstance ("Song"), wav, { 1, 1, 1, 0 });
            MBoxRenderer renderer;
            load (renderer, playlist);

            renderer.play();
            MBoxTest::render (renderer, beat);
            renderer.pause();
            const auto fadingOut = MBoxTest::render (renderer, 1024);
            expectEquals (fadingOut.getSample (0, fade + 5), 0.0f);
            expect (renderer.getStatus().m_state == TransportState::Paused);

            const auto pausedAt = renderer.getStatus().m_position;
            MBoxTest::render (renderer, 1024);
            expectEquals (renderer.getStatus().m_position, pausedAt);

            renderer.play();
            const auto resumed = MBoxTest::render (renderer, 1024);
            expectEquals (resumed.getSample (0, fade + 5), 0.5f);
            expectEquals (renderer.getStatus().m_position, pausedAt + 1024);
        }

        beginTest ("Stop returns to the left locator");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            playlist.getSongInstance ("Song")->setLeftLocator ({ 3, 1, 1, 0 });
            MBoxRenderer renderer;
            load (renderer, playlist);

            renderer.play();
            MBoxTest::render (renderer, beat);
            renderer.stop();
            MBoxTest::render (renderer, 1024);
            expect (renderer.getStatus().m_state == TransportState::Stopped);
            expectEquals (renderer.getStatus().m_position, (std::int64_t) 2 * bar);
        }

        beginTest ("A song ending with Stop stops at its right locator");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Short");
            playlist.addSong ("Next");
            expect (playlist.getSongInstance ("Short")->setRightLocator ({ 2, 1, 1, 0 }).wasOk());
            MBoxRenderer renderer;
            load (renderer, playlist);

            renderer.play();
            MBoxTest::render (renderer, bar + 1024);
            expect (renderer.getStatus().m_state == TransportState::Stopped);
            expectEquals (renderer.getStatus().m_songIndex, 0);
            expectEquals (renderer.getStatus().m_position, (std::int64_t) 0);
        }

        beginTest ("Continue: end delay, then the next song's count-in, then silence");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("A");
            playlist.addSong ("B");
            auto& a = *playlist.getSongInstance ("A");
            expect (a.setRightLocator ({ 2, 1, 1, 0 }).wasOk());
            a.setEndSongAction (EndSongAction::Continue);
            a.setEndSongDelay (1);
            playlist.getSongInstance ("B")->setMetronomeState (MetronomeState::FourCountdownOnly);
            MBoxRenderer renderer;
            load (renderer, playlist);

            renderer.play();
            const auto output = MBoxTest::render (renderer, bar + 44100 + bar + beat);
            const auto countInStart = bar + 44100;

            expectEquals (MBoxTest::findOnset (output, 0), countInStart + 1);
            expectEquals (renderer.getStatus().m_songIndex, 1);
            expect (renderer.getStatus().m_state == TransportState::Playing);

            for (int click = 1; click < 4; ++click)
                expectGreaterThan (peak (output, countInStart + click * beat, 2000), 0.01f);

            // FourCountdownOnly: no clicks once the song has started
            expectEquals (peak (output, countInStart + bar + 2300, beat - 2400), 0.0f);
        }

        beginTest ("Volume, mute and solo are smooth and per bus");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto& song = *playlist.getSongInstance ("Song");
            addAudioTrack (song, quarter, { 1, 1, 1, 0 });
            addAudioTrack (song, quarter, { 1, 1, 1, 0 });
            MBoxRenderer renderer;
            auto* player = load (renderer, playlist);
            auto& first = player->m_songs[0]->m_tracks[0];
            auto& second = player->m_songs[0]->m_tracks[1];

            renderer.play();
            expectEquals (MBoxTest::render (renderer, 1024).getSample (0, 1000), 0.5f);

            first.m_mix[0]->m_solo = true;
            auto output = MBoxTest::render (renderer, 1024);
            expectEquals (output.getSample (0, 1000), 0.25f);
            // Smooth: no jump in the first samples
            expectGreaterThan (output.getSample (0, 0), 0.45f);
            // Other buses aren't affected
            expectEquals (output.getSample (2, 1000), 0.5f);

            first.m_mix[0]->m_mute = true;
            expectEquals (MBoxTest::render (renderer, 1024).getSample (0, 1000), 0.0f);

            first.m_mix[0]->m_mute = false;
            first.m_mix[0]->m_solo = false;
            second.m_mix[0]->m_gain = volumeDbToGain (-6.0206);
            expectWithinAbsoluteError (MBoxTest::render (renderer, 1024).getSample (0, 1000), 0.375f, 1.0e-4f);
        }

        beginTest ("playFrom starts anywhere, with the count-in only at the left locator, and jumps while playing");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto& song = *playlist.getSongInstance ("Song");
            song.setMetronomeState (MetronomeState::FourCountdownOnly);
            addAudioTrack (song, wav, { 2, 1, 1, 0 });
            MBoxRenderer renderer;
            load (renderer, playlist);

            // Inside the WAV: sound at once (after the 10 ms fade-in), no count-in
            renderer.playFrom (bar + beat);
            auto output = MBoxTest::render (renderer, 2000);
            expectEquals (output.getSample (0, fade + 10), 0.5f);
            expectEquals (renderer.getStatus().m_position, (std::int64_t) (bar + beat + 2000));

            // While playing: fades out, then jumps back to bar 1 (before the WAV: silence)
            renderer.playFrom (bar / 2);
            output = MBoxTest::render (renderer, 2 * fade);
            expectLessThan (std::abs (output.getSample (0, fade + 10)), 0.01f);
            expect (renderer.getStatus().m_state == TransportState::Playing);
            expectLessThan (renderer.getStatus().m_position, (std::int64_t) bar);

            // From the left locator: the count-in plays first
            renderer.stop();
            MBoxTest::render (renderer, 1024);
            renderer.playFrom (0);
            MBoxTest::render (renderer, 100);
            expectLessThan (renderer.getStatus().m_position, (std::int64_t) 0);
        }

        beginTest ("Meters: track, master and metronome peaks, reset when taken; the click per bus");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto& song = *playlist.getSongInstance ("Song");
            song.setMetronomeState (MetronomeState::On);
            addAudioTrack (song, quarter, { 1, 1, 1, 0 });
            MBoxRenderer renderer;
            auto* player = load (renderer, playlist);
            auto& mix = *player->m_songs[0]->m_tracks[0].m_mix[0];

            expectEquals (renderer.takeMasterPeak (1), 0.0f);
            renderer.play();
            MBoxTest::render (renderer, 4 * beat + 2048);
            expectWithinAbsoluteError (mix.takePeak(), 0.25f, 1.0e-4f);
            expectEquals (mix.takePeak(), 0.0f);
            expectGreaterThan (renderer.takeMasterPeak (1), 0.25f);
            expectGreaterThan (renderer.takeMetronomePeak (1), 0.0f);
            expectEquals (renderer.takeMetronomePeak (1), 0.0f);

            // The click switched off in bus 1 only
            renderer.setBus (1, { 0, 1 }, 0.0, 0.0, 0.0, false);
            mix.m_mute = true;
            for (int bus = 1; bus <= numberOfMixBus; ++bus)
                renderer.takeMetronomePeak (bus);

            const auto output = MBoxTest::render (renderer, 2 * bar);
            expectEquals (renderer.takeMetronomePeak (1), 0.0f);
            expectGreaterThan (renderer.takeMetronomePeak (2), 0.0f);
            expectGreaterThan (peak (output, 0, 2 * bar), -1.0f);
            expectEquals (output.getMagnitude (0, 1024, 2 * bar - 1024), 0.0f);   // bus 1: muted track, no click
        }

        beginTest ("The rig's insert latency budget sizes the read-ahead; the bankslot budget does nothing");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            addAudioTrack (*playlist.getSongInstance ("Song"), wav, { 2, 1, 1, 0 });

            const auto banks = createDefaultBanks();
            MBoxRig rig;
            rig.m_insertLatencyBudget = 128;
            const MBoxPlayerBuildContext context { m_clips, nullptr, banks, rig, 44100.0, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
            juce::String error;
            auto player = buildPlaylistPlayer (playlist, context, error);
            expect (player != nullptr, error);
            expectEquals (player->m_recordedReadAhead, 128);
            expectEquals (player->getReadAheadFrames(), 128);

            // Heard on its frame: the start primes for 128 frames, then position p is output p + 128
            MBoxRenderer renderer;
            renderer.publish (std::move (player));
            MBoxTest::render (renderer, 1);
            renderer.play();
            expectEquals (MBoxTest::findOnset (MBoxTest::render (renderer, bar + 1000), 0), bar + 128);

            // The bankslot budget no longer pads anything
            rig.m_insertLatencyBudget = 0;
            rig.m_slotLatencyBudget = 64;
            player = buildPlaylistPlayer (playlist, context, error);
            expectEquals (player->m_recordedReadAhead, 0);
            expectEquals (player->getReadAheadFrames(), 0);
            rig.m_slotLatencyBudget = 0;

            // Out of range: clamped
            rig.m_insertLatencyBudget = -5;
            expectEquals (buildPlaylistPlayer (playlist, context, error)->m_recordedReadAhead, 0);
            rig.m_insertLatencyBudget = 1 << 20;
            expectEquals (buildPlaylistPlayer (playlist, context, error)->m_recordedReadAhead, MBoxRig::maxInsertLatencyBudget);
        }

        beginTest ("Input meters: raw device input peaks, stopped or playing, reset when taken, kept for the tuner's input");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            MBoxRenderer renderer;
            load (renderer, playlist);

            expectEquals (renderer.takeInputPeak (0), 0.0f);

            // Stopped, nothing processes the inputs, yet they are metered
            MBoxTest::render (renderer, 512, 8, -0.5f, 3);
            expectWithinAbsoluteError (renderer.takeInputPeak (0), 0.5f, 1.0e-6f);
            expectWithinAbsoluteError (renderer.takeInputPeak (2), 0.5f, 1.0e-6f);
            expectEquals (renderer.takeInputPeak (0), 0.0f);
            expectWithinAbsoluteError (renderer.takeInputPeak (1), 0.5f, 1.0e-6f);
            expectEquals (renderer.takeInputPeak (3), 0.0f);    // the device has 3 inputs
            expectEquals (renderer.takeInputPeak (-1), 0.0f);
            expectEquals (renderer.takeInputPeak (1000), 0.0f);

            // The tuner hides its input from the tracks, not from the meters
            renderer.setTunerInput (1);
            renderer.play();
            MBoxTest::render (renderer, 512, 8, 0.25f, 3);
            expectWithinAbsoluteError (renderer.takeInputPeak (1), 0.25f, 1.0e-6f);
        }

        beginTest ("A single-song rebuild shares all but the edited song, and keeps its running parts");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("A");
            playlist.addSong ("B");
            auto& a = *playlist.getSongInstance ("A");
            addAudioTrack (a, wav, { 1, 1, 1, 0 });
            auto physical = std::make_unique<MBoxPhysicalTrack> (0, "Guitar");
            physical->setPhysicalInput (1);
            physical->setBankSlotChange ({ 1, 1, 1, 0 }, { 1, 1 });
            int guitarId = 0;
            expect (a.addTrack (std::move (physical), &guitarId).wasOk());
            applyEdit (playlist, a);
            expect (playlist.getSongInstance ("B")->findTrack ("Guitar") != nullptr);  // a player of every song

            MBoxRenderer renderer;
            auto* running = load (renderer, playlist);
            const auto banks = createDefaultBanks();
            const MBoxRig rig;
            const MBoxPlayerBuildContext context { m_clips, nullptr, banks, rig, 44100.0, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
            juce::String error;

            // A cue track added to A
            auto cues = std::make_unique<MBoxInfoTrack> (0, "Cues");
            cues->addInfoClick ({ 2, 1, 1, 0 });
            int cuesId = 0;
            expect (a.addTrack (std::move (cues), &cuesId).wasOk());

            auto rebuilt = rebuildSongPlayer (playlist, "A", *running, context, error);
            expect (rebuilt != nullptr, error);
            expect (rebuilt->m_songs[1] == running->m_songs[1]);
            expect (rebuilt->m_songs[0] != running->m_songs[0]);
            expect (rebuilt->m_strips == running->m_strips);
            expect (rebuilt->m_masterChains == running->m_masterChains);

            const auto& before = *running->m_songs[0];
            auto& after = *rebuilt->m_songs[0];
            expectEquals ((int) after.m_tracks.size(), 3);
            expect (after.m_tracks[0].m_inserts[0] == before.m_tracks[0].m_inserts[0]);
            expect (after.m_tracks[0].m_mix[0] == before.m_tracks[0].m_mix[0]);
            expect (after.m_tracks[1].m_strip == before.m_tracks[1].m_strip);
            expectEquals ((int) after.findTrack (cuesId)->m_infoClicks.size(), 4);

            // It plays
            renderer.publish (std::move (rebuilt));
            renderer.play();
            MBoxTest::render (renderer, 1024);
            renderer.collectGarbage();
            running = renderer.getPublishedPlayer();

            // A cue moved, and a track removed: also rebuilt alone
            dynamic_cast<MBoxInfoTrack*> (a.getTrack (cuesId))->addInfoClick ({ 3, 1, 1, 0 });
            expect (a.removeTrack (after.m_tracks[0].m_trackId).wasOk());
            rebuilt = rebuildSongPlayer (playlist, "A", *running, context, error);
            expect (rebuilt != nullptr, error);
            expectEquals ((int) rebuilt->m_songs[0]->m_tracks.size(), 2);
            expectEquals ((int) rebuilt->m_songs[0]->findTrack (cuesId)->m_infoClicks.size(), 8);

            // A slot the player's strip doesn't run yet: its chain is added to the running strip
            auto& strip = running->m_songs[0]->findTrack (guitarId)->m_strip->m_liveInput;
            expect (strip.getSlotChain ({ 1, 2 }) == nullptr);
            dynamic_cast<MBoxPhysicalTrack*> (a.getTrack (guitarId))->setBankSlotChange ({ 2, 1, 1, 0 }, { 1, 2 });
            rebuilt = rebuildSongPlayer (playlist, "A", *running, context, error);
            expect (rebuilt != nullptr, error);
            expect (rebuilt->m_strips == running->m_strips);
            expect (strip.getSlotChain ({ 1, 2 }) != nullptr);
            expectEquals ((int) strip.getAllChains().size(), 3);   // dry, 1-1, 1-2

            // Rebuilding again adds nothing: the strip already runs it
            rebuilt = rebuildSongPlayer (playlist, "A", *running, context, error);
            expect (rebuilt != nullptr, error);
            expectEquals ((int) strip.getAllChains().size(), 3);

            // A new song: only a full build can
            playlist.addSong ("C");
            expect (rebuildSongPlayer (playlist, "A", *running, context, error) == nullptr);
            expect (error.isEmpty(), error);
        }

        beginTest ("Live inputs: pan, DI output, mono bus, master volume, silent when stopped");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto& song = *playlist.getSongInstance ("Song");
            auto physical = std::make_unique<MBoxPhysicalTrack> (0, "Guitar");
            physical->setPhysicalInput (1);
            physical->setDIOutput (6);
            song.addTrack (std::move (physical));
            applyEdit (playlist, song);

            MBoxRenderer renderer;
            load (renderer, playlist);
            renderer.setBus (1, { 0, 1 }, -6.0206, 0.0, 0.0);
            renderer.setBus (2, { 2, -1 }, 0.0, 0.0, 0.0);

            expectEquals (peak (MBoxTest::render (renderer, 1024, 8, 0.5f), 0, 1024), 0.0f);

            renderer.play();
            const auto output = MBoxTest::render (renderer, 1024, 8, 0.5f);
            const auto centre = 0.5f * 0.70710678f;
            expectWithinAbsoluteError (output.getSample (0, 1000), centre * 0.5f, 1.0e-4f);   // master volume
            expectWithinAbsoluteError (output.getSample (1, 1000), centre * 0.5f, 1.0e-4f);
            expectWithinAbsoluteError (output.getSample (2, 1000), 0.5f, 1.0e-5f);   // mono bus
            expectEquals (output.getSample (3, 1000), 0.0f);
            expectEquals (output.getSample (6, 1000), 0.5f);                          // DI
        }

        beginTest ("Input monitoring: heard while stopped and paused, unbroken by play and stop, switched live");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto& song = *playlist.getSongInstance ("Song");
            auto physical = std::make_unique<MBoxPhysicalTrack> (0, "Guitar");
            physical->setPhysicalInput (1);
            physical->setDIOutput (6);
            physical->setMonitored (true);
            song.addTrack (std::move (physical));
            applyEdit (playlist, song);

            MBoxRenderer renderer;
            load (renderer, playlist);
            const auto centre = 0.5f * 0.70710678f;

            // Stopped: it fades in over 10 ms, then sounds on the bus and the DI
            auto output = MBoxTest::render (renderer, 1024, 8, 0.5f);
            expectWithinAbsoluteError (output.getSample (0, 1000), centre, 1.0e-5f);
            expectWithinAbsoluteError (output.getSample (6, 1000), 0.5f, 1.0e-5f);

            // No dip through play, pause, play and stop: the transport fade doesn't apply
            auto expectSteady = [&] (const juce::String& what)
            {
                const auto steady = MBoxTest::render (renderer, 2048, 8, 0.5f);
                const auto range = steady.findMinMax (0, 0, steady.getNumSamples());
                expectWithinAbsoluteError (range.getStart(), centre, 1.0e-5f, what);
                expectWithinAbsoluteError (range.getEnd(), centre, 1.0e-5f, what);
            };

            renderer.play();   expectSteady ("play");
            renderer.pause();  expectSteady ("pause");
            renderer.play();   expectSteady ("resume");
            renderer.stop();   expectSteady ("stop");

            // Switched off live: it fades out, and the stopped transport is silent again
            auto& monitor = renderer.getPublishedPlayer()->m_songs[0]->m_tracks[0].m_strip->m_monitor;
            monitor.m_on = false;
            output = MBoxTest::render (renderer, 1024, 8, 0.5f);
            expectGreaterThan (output.getSample (0, 0), 0.0f);
            expectEquals (peak (output, 600, 424), 0.0f);
            expectEquals (output.getMagnitude (6, 600, 424), 0.0f);

            // Off, it still sounds while playing, faded with the transport
            renderer.play();
            output = MBoxTest::render (renderer, 1024, 8, 0.5f);
            expectWithinAbsoluteError (output.getSample (0, 1000), centre, 1.0e-5f);

            // The tuner takes the input from monitoring too
            renderer.stop();
            monitor.m_on = true;
            renderer.setTunerInput (1);
            MBoxTest::render (renderer, 1024, 8, 0.5f);
            expectEquals (peak (MBoxTest::render (renderer, 1024, 8, 0.5f), 0, 1024), 0.0f);
        }

        beginTest ("Players: input and DI output switched live for every song, with a crossfade");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("A");
            playlist.addSong ("B");
            MBoxPlaylistTrack settings;
            settings.m_name = "Maurice";
            settings.m_physicalInput = 1;
            settings.m_DIOutput = 6;
            int playerId = 0;
            expect (playlist.addPlayer (settings, &playerId).wasOk());

            MBoxRenderer renderer;
            auto* player = load (renderer, playlist);
            auto& strip = *player->m_strips.at (playerId);
            expect (player->m_songs[0]->m_tracks[0].m_strip == &strip);
            expect (player->m_songs[1]->m_tracks[0].m_strip == &strip);

            // Each input carries its own level: input n is 0.1 * (n + 1)
            auto renderInputs = [&renderer] (int numFrames)
            {
                constexpr int numInputs = 4, numOutputs = 8;
                juce::AudioBuffer<float> inputs (numInputs, numFrames), outputs (numOutputs, numFrames);

                for (int ch = 0; ch < numInputs; ++ch)
                    juce::FloatVectorOperations::fill (inputs.getWritePointer (ch), 0.1f * (float) (ch + 1), numFrames);

                for (int start = 0; start < numFrames; start += 128)
                {
                    const auto length = juce::jmin (128, numFrames - start);
                    std::array<const float*, numInputs> in;
                    std::array<float*, numOutputs> out;

                    for (int ch = 0; ch < numInputs; ++ch)
                        in[(size_t) ch] = inputs.getReadPointer (ch, start);

                    for (int ch = 0; ch < numOutputs; ++ch)
                        out[(size_t) ch] = outputs.getWritePointer (ch, start);

                    renderer.process (in.data(), numInputs, out.data(), numOutputs, length);
                }

                return outputs;
            };

            renderer.play();
            auto output = renderInputs (2048);
            expectWithinAbsoluteError (output.getSample (6, 2000), 0.2f, 1.0e-5f);

            // To input 4: the same strip, faded over 10 ms from 0.2 to 0.4, no step
            const auto generation = renderer.getPublishedPlayer()->m_generation;
            strip.m_input = 3;
            output = renderInputs (2048);
            expectEquals (renderer.getPublishedPlayer()->m_generation, generation);
            expectGreaterThan (output.getSample (6, fade / 2), 0.2f);
            expectLessThan (output.getSample (6, fade / 2), 0.4f);
            expectWithinAbsoluteError (output.getSample (6, 2000), 0.4f, 1.0e-5f);

            for (int i = 1; i < 2048; ++i)
                expectLessThan (std::abs (output.getSample (6, i) - output.getSample (6, i - 1)), 0.01f);

            // DI to output 8: output 7 fades out as output 8 fades in
            strip.m_diOutput = 7;
            output = renderInputs (2048);
            expectGreaterThan (output.getSample (6, fade / 2), 0.0f);
            expectGreaterThan (output.getSample (7, fade / 2), 0.0f);
            expectWithinAbsoluteError (output.getSample (6, fade / 2) + output.getSample (7, fade / 2), 0.4f, 1.0e-5f);
            expectEquals (output.getSample (6, 2000), 0.0f);
            expectWithinAbsoluteError (output.getSample (7, 2000), 0.4f, 1.0e-5f);

            // No DI
            strip.m_diOutput = -1;
            output = renderInputs (2048);
            expectEquals (output.getMagnitude (7, 1000, 1048), 0.0f);
        }

        beginTest ("Players: added and removed by a rebuild of every song, sharing the running strips");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("A");
            playlist.addSong ("B");
            MBoxPlaylistTrack guitar;
            guitar.m_name = "Guitar";
            int guitarId = 0;
            expect (playlist.addPlayer (guitar, &guitarId).wasOk());
            playlist.getPlayerTrack (*playlist.getSongInstance ("A"), guitarId)->setBankSlotChange ({ 1, 1, 1, 0 }, { 1, 1 });

            MBoxRenderer renderer;
            auto* running = load (renderer, playlist);
            const auto banks = createDefaultBanks();
            const MBoxRig rig;
            const MBoxPlayerBuildContext context { m_clips, nullptr, banks, rig, 44100.0, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
            juce::String error;

            // Added in song B: every song gets it, and it needs no plugin
            auto& b = *playlist.getSongInstance ("B");
            auto maurice = std::make_unique<MBoxPhysicalTrack> (0, "Maurice");
            maurice->setPhysicalInput (1);
            expect (b.addTrack (std::move (maurice)).wasOk());
            bool playersChanged = false;
            expect (playlist.applySongEdit (b, playersChanged).wasOk());
            expect (playersChanged);
            expectEquals ((int) playlist.getPlayers().size(), 2);
            expect (playlist.getSongInstance ("A")->findTrack ("Maurice") != nullptr);

            auto rebuilt = rebuildSongPlayers (playlist, {}, *running, context, error);
            expect (rebuilt != nullptr, error);
            expectEquals ((int) rebuilt->m_strips.size(), 2);
            expect (rebuilt->m_strips.at (guitarId) == running->m_strips.at (guitarId));
            expectEquals ((int) rebuilt->m_songs[0]->m_tracks.size(), 2);
            expectEquals ((int) rebuilt->m_songs[1]->m_tracks.size(), 2);

            renderer.publish (std::move (rebuilt));
            renderer.play();
            MBoxTest::render (renderer, 1024, 8, 0.5f);
            renderer.collectGarbage();
            running = renderer.getPublishedPlayer();

            // Removed from song A: gone from every song, and its strip goes
            auto& a = *playlist.getSongInstance ("A");
            expect (a.removeTrack (a.findTrack ("Maurice")->getId()).wasOk());
            expect (playlist.applySongEdit (a, playersChanged).wasOk());
            expect (playersChanged);
            expect (b.findTrack ("Maurice") == nullptr);

            expect (rebuildSongPlayer (playlist, "A", *running, context, error) == nullptr);  // B still points at it
            rebuilt = rebuildSongPlayers (playlist, {}, *running, context, error);
            expect (rebuilt != nullptr, error);
            expectEquals ((int) rebuilt->m_strips.size(), 1);
            expect (rebuilt->m_strips.at (guitarId) == running->m_strips.at (guitarId));
        }

        beginTest ("Unloading while playing stops and silences");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            addAudioTrack (*playlist.getSongInstance ("Song"), wav, { 1, 1, 1, 0 });
            MBoxRenderer renderer;
            load (renderer, playlist);

            renderer.play();
            expectEquals (MBoxTest::render (renderer, 1024).getSample (0, 1000), 0.5f);

            // Faded out over 10 ms (no click), then the empty player is taken: silent, stopped
            renderer.publish (nullptr);
            const auto output = MBoxTest::render (renderer, 1024);
            expectLessThan (largestStep (output, 0), 0.01f);
            expectEquals (peak (output, fade + 1, 1024 - fade - 1), 0.0f);
            expect (renderer.getStatus().m_state == TransportState::Stopped);
            renderer.collectGarbage();
            expect (renderer.getPublishedPlayer() != nullptr && renderer.getPublishedPlayer()->m_songs.empty());
        }

        beginTest ("A full rebuild swapped in while playing fades out and back in; a single-song rebuild doesn't");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            addAudioTrack (*playlist.getSongInstance ("Song"), wav, { 1, 1, 1, 0 });
            MBoxRenderer renderer;
            auto* running = load (renderer, playlist);

            renderer.play();
            MBoxTest::render (renderer, 4096);
            const auto before = renderer.getStatus().m_position;

            renderer.publish (buildPlayer (playlist));
            auto output = MBoxTest::render (renderer, 2048);
            expectLessThan (output.findMinMax (0, 0, 2048).getStart(), 0.01f, "a dip to silence");
            expectLessThan (largestStep (output, 0), 0.01f, "no click");
            expectEquals (output.getSample (0, 2047), 0.5f);
            expect (renderer.getStatus().m_state == TransportState::Playing);
            expectEquals (renderer.getStatus().m_position, before + 2048);
            renderer.collectGarbage();
            running = renderer.getPublishedPlayer();

            // Sharing the strips and master chains: swapped at once, no dip
            const auto context = makeContext();
            juce::String error;
            auto rebuilt = rebuildSongPlayer (playlist, "Song", *running, context, error);
            expect (rebuilt != nullptr, error);
            renderer.publish (std::move (rebuilt));
            output = MBoxTest::render (renderer, 2048);
            expectEquals (output.findMinMax (0, 0, 2048).getStart(), 0.5f);

            // Stopped, nothing sounds: a full build is swapped in at once
            renderer.stop();
            MBoxTest::render (renderer, 1024);
            renderer.publish (buildPlayer (playlist));
            MBoxTest::render (renderer, 1);
            renderer.collectGarbage();
            expect (renderer.getStatus().m_state == TransportState::Stopped);
        }

        beginTest ("A monitored input dips too when a full build is swapped in");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto& song = *playlist.getSongInstance ("Song");
            auto physical = std::make_unique<MBoxPhysicalTrack> (0, "Guitar");
            physical->setPhysicalInput (1);
            physical->setDIOutput (6);
            physical->setMonitored (true);
            song.addTrack (std::move (physical));
            applyEdit (playlist, song);

            MBoxRenderer renderer;
            load (renderer, playlist);
            MBoxTest::render (renderer, 1024, 8, 0.5f);

            renderer.publish (buildPlayer (playlist));
            const auto output = MBoxTest::render (renderer, 2048, 8, 0.5f);
            expectLessThan (output.findMinMax (0, 0, 2048).getStart(), 0.01f);
            expectLessThan (output.findMinMax (6, 0, 2048).getStart(), 0.01f, "the DI too");
            expectLessThan (largestStep (output, 6), 0.01f);
            expectWithinAbsoluteError (output.getSample (6, 2047), 0.5f, 1.0e-5f);
        }

        beginTest ("After a stop, the inserts run on silence so a plugin's state isn't heard at the next play; a pause keeps it");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            addAudioTrack (*playlist.getSongInstance ("Song"), wav, { 1, 1, 1, 0 });
            constexpr int delay = 2000;

            auto player = buildPlayer (playlist);
            auto& track = player->m_songs[0]->m_tracks[0];
            track.m_inserts[0] = makeDelayChain (2, delay, 0.01, player->m_recordedReadAhead);
            MBoxRenderer renderer;
            renderer.publish (std::move (player));

            renderer.play();
            auto output = MBoxTest::render (renderer, 10000);
            expectEquals (peak (output, 0, delay - 1), 0.0f);
            expectEquals (output.getSample (0, 9000), 0.5f);

            // Pause, then play: resumes with what the plugin held
            renderer.pause();
            MBoxTest::render (renderer, 2048);
            renderer.play();
            output = MBoxTest::render (renderer, delay);
            expectEquals (output.getSample (0, delay / 2), 0.5f);

            // Stop: silent while the plugin is flushed (1 s at least), then the next play
            // starts from an empty plugin
            renderer.stop();
            output = MBoxTest::render (renderer, 44100 + 2048);
            expectEquals (peak (output, fade + 1, output.getNumSamples() - fade - 1), 0.0f);
            renderer.play();
            output = MBoxTest::render (renderer, delay + 1000);
            expectEquals (peak (output, 0, delay - 1), 0.0f, "no stale plugin audio");
            expectGreaterThan (output.getSample (0, delay + 500), 0.4f);

            // A play during the flush ends it (the plugin keeps part of its state then)
            renderer.stop();
            MBoxTest::render (renderer, 1024);
            renderer.play();
            output = MBoxTest::render (renderer, 1024);
            expect (renderer.getStatus().m_state == TransportState::Playing);
        }

        beginTest ("Plugin latency changes are noticed once; tails are cached off the audio thread");
        {
            TestDelayPlugin* plugin = nullptr;
            auto chain = makeDelayChain (1, 100, 0.5, 0, &plugin);
            expect (! chain->takeLatencyChange());

            plugin->changeLatency (64);
            expect (chain->takeLatencyChange());
            expect (! chain->takeLatencyChange(), "reported once");
            plugin->changeLatency (64);
            expect (! chain->takeLatencyChange(), "the same latency isn't a change");

            // Padded again (as a build does): no change pending
            plugin->changeLatency (32);
            chain->setCompensatedLatency (128);
            expect (! chain->takeLatencyChange());

            // The tail: cached by prepare(), read without asking the plugin
            const auto queries = plugin->getTailQueries();
            expectEquals (chain->getTailLengthSeconds(), 0.5);
            expectEquals (plugin->getTailQueries(), queries);
            plugin->setTail (2.0);
            chain->updateTailLength();
            expectEquals (chain->getTailLengthSeconds(), 2.0);

            // A slot switch reads the cached tail
            MBoxLiveInput input;
            TestDelayPlugin* slotPlugin = nullptr;
            auto slotChain = std::make_unique<MBoxEffectChain> (1);
            auto instance = std::make_unique<TestDelayPlugin> (100, 1.5);
            slotPlugin = instance.get();
            slotChain->addPlugin (std::move (instance), false);
            slotChain->prepare (44100.0, 256);
            input.addSlotChain ({ 1, 1 }, std::move (slotChain));
            input.addSlotChain ({ 1, 2 }, std::make_unique<MBoxEffectChain> (1));
            input.prepare (44100.0, 256);
            const auto slotQueries = slotPlugin->getTailQueries();
            std::vector<float> samples (256, 0.0f);
            input.process (samples.data(), 256, MBoxSlotRef { 1, 1 });
            input.process (samples.data(), 256, MBoxSlotRef { 1, 2 });
            expectEquals (slotPlugin->getTailQueries(), slotQueries);

            // A player reports any of its chains, once
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto player = buildPlayer (playlist);
            TestDelayPlugin* masterPlugin = nullptr;
            player->m_masterChains[1] = makeDelayChain (2, 100, 0.0, 0, &masterPlugin);
            expect (! player->takeLatencyChange());
            masterPlugin->changeLatency (10);
            expect (player->takeLatencyChange());
            expect (! player->takeLatencyChange());
        }

        beginTest ("A warm-up stops when cancelled");
        {
            auto chain = makeDelayChain (2, 100, 0.0, 0);
            expect (chain->warmUp (0.1));

            int checks = 0;
            const auto started = juce::Time::getMillisecondCounterHiRes();
            expect (! chain->warmUp (3600.0, [&] { return ++checks >= 3; }));
            expectEquals (checks, 3);
            expectLessThan (juce::Time::getMillisecondCounterHiRes() - started, 2000.0);

            MBoxLiveInput input;
            input.addSlotChain ({ 1, 1 }, std::make_unique<MBoxEffectChain> (1));
            input.prepare (44100.0, 256);
            expect (! input.warmUp (1.0, [] { return true; }));
        }

        beginTest ("Transport commands report a full queue");
        {
            MBoxRenderer renderer;
            int queued = 0;

            for (int i = 0; i < 100; ++i)
                queued += renderer.play() ? 1 : 0;

            expectEquals (queued, 63);
            expect (! renderer.stop());
            MBoxTest::render (renderer, 1);
            expect (renderer.stop());
        }

        beginTest ("The master balance is smoothed");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            addAudioTrack (*playlist.getSongInstance ("Song"), wav, { 1, 1, 1, 0 });
            MBoxRenderer renderer;
            load (renderer, playlist);
            renderer.play();
            MBoxTest::render (renderer, 4096);

            renderer.setBus (1, { 0, 1 }, 0.0, 1.0, 0.0);
            const auto output = MBoxTest::render (renderer, 2048);
            expectGreaterThan (output.getSample (0, 0), 0.45f);
            expectLessThan (largestStep (output, 0), 0.01f);
            expectEquals (output.getSample (0, 1000), 0.0f);
            expectEquals (output.getSample (1, 1000), -0.25f);
        }

        beginTest ("The status is never torn between a song index and a position");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("A");
            playlist.addSong ("B");
            auto& a = *playlist.getSongInstance ("A");
            expect (a.setRightLocator ({ 2, 1, 1, 0 }).wasOk());
            a.setEndSongAction (EndSongAction::Continue);
            a.setEndSongDelay (0);
            auto& b = *playlist.getSongInstance ("B");
            expect (b.setRightLocator ({ 30, 1, 1, 0 }).wasOk());
            expect (b.setLeftLocator ({ 20, 1, 1, 0 }).wasOk());
            MBoxRenderer renderer;
            load (renderer, playlist);

            std::atomic<bool> done { false };
            std::thread audio ([&]
            {
                for (int cycle = 0; cycle < 20; ++cycle)
                {
                    renderer.play();
                    MBoxTest::render (renderer, bar + 4096, 2, 0.0f, 2, 64);
                    renderer.selectSong (0);
                    MBoxTest::render (renderer, 2048, 2, 0.0f, 2, 64);
                }

                done = true;
            });

            int torn = 0, reads = 0;

            while (! done)
            {
                const auto status = renderer.getStatus();
                ++reads;

                if ((status.m_songIndex == 0) != (status.m_position < 10 * bar))
                    ++torn;
            }

            audio.join();
            expectGreaterThan (reads, 0);
            expectEquals (torn, 0);
        }

        beginTest ("Effect chains pad themselves to a common latency");
        {
            MBoxEffectChain chain (1);
            chain.prepare (44100.0, 256);
            chain.setCompensatedLatency (100);

            juce::AudioBuffer<float> buffer (1, 256);
            buffer.clear();
            buffer.setSample (0, 0, 1.0f);
            chain.process (buffer.getArrayOfWritePointers(), 64);
            expectEquals (peak (buffer, 0, 64), 0.0f);

            buffer.clear();
            chain.process (buffer.getArrayOfWritePointers(), 64);
            expectEquals (buffer.getSample (0, 36), 1.0f);
        }

        beginTest ("Switching slots crossfades without a level change");
        {
            MBoxLiveInput input;
            input.addSlotChain ({ 1, 1 }, std::make_unique<MBoxEffectChain> (1));
            input.addSlotChain ({ 1, 2 }, std::make_unique<MBoxEffectChain> (1));
            input.prepare (44100.0, 256);

            std::vector<float> samples (256);
            float minimum = 1.0f, maximum = 0.0f;

            for (int block = 0; block < 20; ++block)
            {
                std::fill (samples.begin(), samples.end(), 1.0f);
                input.process (samples.data(), 256, MBoxSlotRef { 1, block < 10 ? 1 : 2 });
                minimum = juce::jmin (minimum, *std::min_element (samples.begin(), samples.end()));
                maximum = juce::jmax (maximum, *std::max_element (samples.begin(), samples.end()));
            }

            expectWithinAbsoluteError (minimum, 1.0f, 1.0e-5f);
            expectWithinAbsoluteError (maximum, 1.0f, 1.0e-5f);
        }

        //======================================================================
        // Latency: live inputs carry only their own; recorded material is read ahead
        //======================================================================
        const auto impulseWav = temp.m_directory.getChildFile ("impulse.wav");
        expect (MBoxTest::writeWav (impulseWav, 44100, [] (auto frame) { return frame == 1000 ? std::pair { 0.5f, 0.5f } : std::pair { 0.0f, 0.0f }; }).wasOk());
        const auto sineWav = temp.m_directory.getChildFile ("sine.wav");
        expect (MBoxTest::writeWav (sineWav, 8 * 44100, [] (auto frame)
        {
            const auto v = 0.4f * (float) std::sin (2.0 * juce::MathConstants<double>::pi * 331.0 * (double) frame / 44100.0);
            return std::pair { v, -v };
        }).wasOk());

        beginTest ("A live input is delayed by its own chains only (+ its bus's master), whatever the other paths and budgets");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("A");
            playlist.addSong ("B");
            int guitarId = 0, bassId = 0;
            MBoxPlaylistTrack guitar;
            guitar.m_name = "Guitar";
            guitar.m_physicalInput = 0;
            guitar.m_DIOutput = 6;
            expect (playlist.addPlayer (guitar, &guitarId).wasOk());
            MBoxPlaylistTrack bass;
            bass.m_name = "Bass";
            bass.m_physicalInput = 1;
            bass.m_DIOutput = 7;
            expect (playlist.addPlayer (bass, &bassId).wasOk());
            addAudioTrack (*playlist.getSongInstance ("A"), wav, { 3, 1, 1, 0 });
            addAudioTrack (*playlist.getSongInstance ("B"), wav, { 3, 1, 1, 0 });

            auto player = buildPlayer (playlist);
            auto& a = *player->m_songs[0];
            auto& guitarTrack = *findStripTrack (a, *player->m_strips.at (guitarId));
            auto& bassTrack = *findStripTrack (a, *player->m_strips.at (bassId));

            // Latency everywhere but on the guitar's path: a WAV's insert in this song and in
            // another, the bass's slot chain and insert, a master on bus 2 only, the budgets
            for (auto& track : a.m_tracks)
                if (track.m_type == TrackType::Audio)
                    track.m_inserts[0] = makeLatentChain (2, 500);

            for (auto& track : player->m_songs[1]->m_tracks)
                if (track.m_type == TrackType::Audio)
                    track.m_inserts[1] = makeLatentChain (2, 700);

            auto& bassInput = player->m_strips.at (bassId)->m_liveInput;
            bassInput.addSlotChain ({ 1, 1 }, makeLatentChainUnique (1, 400));
            bassInput.prepare (44100.0, MBoxRenderer::maxChunkSize);
            bassTrack.m_slotChanges = { { 0, MBoxSlotRef { 1, 1 } } };
            bassTrack.m_inserts[0] = makeLatentChain (1, 32);
            player->m_masterChains[1] = makeLatentChain (2, 64);
            padPlaylistPlayer (*player, 300, 44100.0, MBoxRenderer::maxChunkSize);
            expectEquals (player->m_recordedReadAhead, 700);
            expectEquals (player->m_maxMasterLatency, 64);
            expect (guitarTrack.m_strip != nullptr);

            MBoxRenderer renderer;
            renderer.publish (std::move (player));
            MBoxTest::render (renderer, 1);
            renderer.play();
            MBoxTest::render (renderer, 4000);   // primed and faded in

            // The guitar: on time on bus 1 and its DI; bus 2 only adds its own master
            auto output = renderImpulse (renderer, 0, 1000, 3000);
            expectEquals (MBoxTest::findOnset (output, 0), 1000, "guitar, bus 1");
            expectEquals (MBoxTest::findOnset (output, 6), 1000, "guitar, DI");
            expectEquals (MBoxTest::findOnset (output, 2), 1000 + 64, "guitar, bus 2 (its master)");
            expectEquals (output.getSample (7, 1400), 0.0f);

            // The bass: its slot chain, its insert on bus 1, the master on bus 2
            output = renderImpulse (renderer, 1, 1000, 3000);
            expectEquals (MBoxTest::findOnset (output, 7), 1000 + 400, "bass, DI");
            expectEquals (MBoxTest::findOnset (output, 0), 1000 + 400 + 32, "bass, bus 1");
            expectEquals (MBoxTest::findOnset (output, 2), 1000 + 400 + 64, "bass, bus 2");
        }

        beginTest ("A WAV is heard on its exact transport frame on every bus, with latent inserts, masters and a budget");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            addAudioTrack (*playlist.getSongInstance ("Song"), impulseWav, { 2, 1, 1, 0 });
            constexpr int impulse = bar + 1000;

            auto player = buildPlayer (playlist);
            auto& track = player->m_songs[0]->m_tracks[0];
            track.m_inserts[0] = makeLatentChain (2, 300);
            track.m_inserts[1] = makeLatentChain (2, 100);
            player->m_masterChains[1] = makeLatentChain (2, 80);
            padPlaylistPlayer (*player, 400, 44100.0, MBoxRenderer::maxChunkSize);
            expectEquals (player->m_recordedReadAhead, 400);
            expectEquals (player->getReadAheadFrames(), 480);

            MBoxRenderer renderer;
            renderer.publish (std::move (player));
            MBoxTest::render (renderer, 1);
            renderer.play();

            // Primed for 480 frames from position 0, then position p is output frame p + 480
            const auto output = MBoxTest::render (renderer, impulse + 3000);
            expectEquals (renderer.getStatus().m_position, (std::int64_t) (impulse + 3000 - 480));

            for (const auto channel : { 0, 1, 2, 3 })
                expectEquals (MBoxTest::findOnset (output, channel), impulse + 480, "output " + juce::String (channel));
        }

        beginTest ("Read ahead, everything comes out as without latency, after the priming: count-in, clicks, cues, Continue, the song end");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("A");
            playlist.addSong ("B");
            auto& a = *playlist.getSongInstance ("A");
            a.setMetronomeState (MetronomeState::On);
            addAudioTrack (a, sineWav, { 1, 3, 1, 0 });
            auto cues = std::make_unique<MBoxInfoTrack> (0, "Cues");
            cues->addInfoClick ({ 2, 1, 1, 0 });
            expect (a.addTrack (std::move (cues)).wasOk());
            expect (a.setRightLocator ({ 4, 1, 1, 0 }).wasOk());
            a.setEndSongAction (EndSongAction::Continue);
            a.setEndSongDelay (1);
            auto& b = *playlist.getSongInstance ("B");
            b.setMetronomeState (MetronomeState::FourCountdownOnly);
            addAudioTrack (b, sineWav, { 1, 1, 1, 0 });
            expect (b.setRightLocator ({ 3, 1, 1, 0 }).wasOk());   // inside the WAV: its end is cut there

            auto reference = buildPlayer (playlist);
            auto latent = buildPlayer (playlist);
            auto& la = *latent->m_songs[0];
            la.m_tracks[0].m_inserts[0] = makeLatentChain (2, 300);
            la.m_tracks[0].m_inserts[1] = makeLatentChain (2, 100);
            la.m_tracks[1].m_inserts[0] = makeLatentChain (1, 200);
            latent->m_songs[1]->m_tracks[0].m_inserts[0] = makeLatentChain (2, 250);
            latent->m_masterChains[1] = makeLatentChain (2, 80);
            padPlaylistPlayer (*latent, 50, 44100.0, MBoxRenderer::maxChunkSize);
            const auto readAhead = latent->getReadAheadFrames();
            expectEquals (readAhead, 380);

            MBoxRenderer referenceRenderer, latentRenderer;
            referenceRenderer.publish (std::move (reference));
            latentRenderer.publish (std::move (latent));
            MBoxTest::render (referenceRenderer, 1);
            MBoxTest::render (latentRenderer, 1);
            referenceRenderer.play();
            latentRenderer.play();

            constexpr int length = 7 * bar + 44100 + 4000;
            const auto expected = MBoxTest::render (referenceRenderer, length);
            const auto actual = MBoxTest::render (latentRenderer, length + readAhead);
            expect (referenceRenderer.getStatus().m_state == TransportState::Stopped);
            expect (latentRenderer.getStatus().m_state == TransportState::Stopped);
            expectEquals (latentRenderer.getStatus().m_songIndex, 1);

            for (int ch = 0; ch < 8; ++ch)
            {
                expectEquals (actual.getMagnitude (ch, 0, readAhead), 0.0f, "nothing while priming");
                float difference = 0.0f;

                for (int i = 0; i < length; ++i)
                    difference = juce::jmax (difference, std::abs (actual.getSample (ch, readAhead + i) - expected.getSample (ch, i)));

                expectEquals (difference, 0.0f, "output " + juce::String (ch));
            }

            // The first count-in click is there, and B's end is heard up to its right locator
            expectGreaterThan (peak (actual, readAhead, 2000), 0.01f);
            expectGreaterThan (peak (expected, length - 4000 - 1000, 500), 0.1f);
        }

        beginTest ("Read ahead, play from a locator and a jump while playing start on the right frame, with nothing stale");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto& song = *playlist.getSongInstance ("Song");
            addAudioTrack (song, sineWav, { 1, 1, 1, 0 });
            expect (song.setLeftLocator ({ 2, 1, 1, 0 }).wasOk());

            auto reference = buildPlayer (playlist);
            auto latent = buildPlayer (playlist);
            latent->m_songs[0]->m_tracks[0].m_inserts[0] = makeLatentChain (2, 300);
            padPlaylistPlayer (*latent, 0, 44100.0, MBoxRenderer::maxChunkSize);
            constexpr int readAhead = 300;

            MBoxRenderer referenceRenderer, latentRenderer;
            referenceRenderer.publish (std::move (reference));
            latentRenderer.publish (std::move (latent));
            MBoxTest::render (referenceRenderer, 1);
            MBoxTest::render (latentRenderer, 1);

            auto expectSame = [&] (const juce::AudioBuffer<float>& expected, int expectedStart, const juce::AudioBuffer<float>& actual,
                                   int actualStart, int length, const juce::String& what)
            {
                float difference = 0.0f;

                for (int ch = 0; ch < 2; ++ch)
                    for (int i = 0; i < length; ++i)
                        difference = juce::jmax (difference, std::abs (actual.getSample (ch, actualStart + i) - expected.getSample (ch, expectedStart + i)));

                expectEquals (difference, 0.0f, what);
            };

            // From the left locator (inside the WAV): primed, then the same fade-in on the same frames
            referenceRenderer.play();
            latentRenderer.play();
            auto expected = MBoxTest::render (referenceRenderer, 20000);
            auto actual = MBoxTest::render (latentRenderer, 20000 + readAhead);
            expectEquals (peak (actual, 0, readAhead), 0.0f);
            expectSame (expected, 0, actual, readAhead, 20000, "play from the left locator");
            expectEquals (latentRenderer.getStatus().m_position, referenceRenderer.getStatus().m_position);

            // A jump while playing: the same fade-out, silence while priming, then the new place
            referenceRenderer.playFrom (3 * bar + 5000);
            latentRenderer.playFrom (3 * bar + 5000);
            expected = MBoxTest::render (referenceRenderer, 20000);
            actual = MBoxTest::render (latentRenderer, 20000 + readAhead);
            const auto jump = 512;   // the fade-out (441 frames) ends with the block it ends in
            expectSame (expected, 0, actual, 0, jump, "fade-out");
            expectEquals (actual.getMagnitude (0, jump, readAhead), 0.0f, "no stale audio");
            expectSame (expected, jump, actual, jump + readAhead, 20000 - jump, "after the jump");
            expectEquals (latentRenderer.getStatus().m_position, referenceRenderer.getStatus().m_position);
        }

        beginTest ("Read ahead, MIDI and DMX go out on their transport frames");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto& song = *playlist.getSongInstance ("Song");
            addAudioTrack (song, wav, { 1, 1, 1, 0 });
            auto midi = std::make_unique<MBoxMidiTrack> (0, "Keys");
            midi->addEvent ({ 2, 1, 1, 0 }, juce::MidiMessage::noteOn (1, 60, (std::uint8_t) 100));
            song.addTrack (std::move (midi));
            auto lights = std::make_unique<MBoxDMXTrack> (0, "Lights");
            MBoxDmxCue cue;
            cue.m_start = { 1, 1, 1, 0 };
            cue.m_end = { 2, 1, 1, 0 };
            cue.m_universe = 1;
            cue.m_channel = 1;
            cue.m_startValue = 0;
            cue.m_endValue = 255;
            lights->addCue (cue);
            song.addTrack (std::move (lights));

            auto player = buildPlayer (playlist);
            player->m_songs[0]->m_tracks[0].m_inserts[0] = makeLatentChain (2, 300);
            player->m_masterChains[0] = makeLatentChain (2, 80);
            padPlaylistPlayer (*player, 0, 44100.0, MBoxRenderer::maxChunkSize);
            const auto readAhead = player->getReadAheadFrames();
            MBoxRenderer renderer;
            renderer.publish (std::move (player));
            MBoxTest::render (renderer, 1);

            auto drainAll = [&renderer]
            {
                std::vector<MBoxRenderer::MidiOut> sent;
                renderer.drainMidi ([&] (const MBoxRenderer::MidiOut& m) { sent.push_back (m); });
                return sent;
            };

            // The note at bar 2: not one frame early, on its frame
            renderer.play();
            MBoxTest::render (renderer, readAhead + bar - 1);
            expectEquals (renderer.getStatus().m_position, (std::int64_t) bar - 1);
            auto sent = drainAll();
            expect (std::none_of (sent.begin(), sent.end(), [] (const auto& m) { return (m.m_bytes[0] & 0xf0) == 0x90 && m.m_port >= 0; }));
            MBoxTest::render (renderer, 1, 8, 0.0f, 2, 1);   // position bar - 1
            expect (drainAll().empty(), "not one frame early");
            MBoxTest::render (renderer, 1, 8, 0.0f, 2, 1);   // position bar
            sent = drainAll();
            expectEquals ((int) sent.size(), 1);
            expect (! sent.empty() && sent[0].m_bytes[0] == 0x90);

            // DMX at the position, at once after a jump; the position holds while priming
            MBoxRenderer::DmxFrame frame;
            renderer.playFrom (bar / 2);
            MBoxTest::render (renderer, 600);   // the fade-out
            MBoxTest::render (renderer, 1, 8, 0.0f, 2, 1);
            renderer.takeDmxFrame (frame);
            expectEquals ((int) frame.m_values[0], 128);
            expectEquals (renderer.getStatus().m_position, (std::int64_t) bar / 2);
        }

        beginTest ("A rebuild within the insert budget stays aligned; latency changes rebuild only for recorded paths");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto& song = *playlist.getSongInstance ("Song");
            addAudioTrack (song, impulseWav, { 2, 1, 1, 0 });
            int playerId = 0;
            MBoxPlaylistTrack guitar;
            guitar.m_name = "Guitar";
            expect (playlist.addPlayer (guitar, &playerId).wasOk());

            MBoxRig rig;
            rig.m_insertLatencyBudget = 256;
            const auto banks = createDefaultBanks();
            const MBoxPlayerBuildContext context { m_clips, nullptr, banks, rig, 44100.0, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
            juce::String error;
            auto player = buildPlaylistPlayer (playlist, context, error);
            expect (player != nullptr, error);
            expectEquals (player->m_recordedReadAhead, 256);

            // A WAV added: rebuilt alone, its new inserts padded to the read-ahead
            addAudioTrack (song, impulseWav, { 3, 1, 1, 0 });
            auto rebuilt = rebuildSongPlayer (playlist, "Song", *player, context, error);
            expect (rebuilt != nullptr, error);
            MBoxRenderer renderer;
            renderer.publish (std::move (rebuilt));
            MBoxTest::render (renderer, 1);
            renderer.play();
            const auto output = MBoxTest::render (renderer, 2 * bar + 3000);
            expectEquals (MBoxTest::findOnset (output, 0), bar + 1000 + 256);
            expectEquals (MBoxTest::findOnset (output, 0, bar + 2000), 2 * bar + 1000 + 256);

            // Latency changes: a live input's chains need no rebuild, a recorded insert or a master does
            auto changing = buildPlayer (playlist);
            auto& tracks = changing->m_songs[0]->m_tracks;
            auto* physical = findStripTrack (*changing->m_songs[0], *changing->m_strips.at (playerId));
            TestDelayPlugin *slotPlugin = nullptr, *liveInsert = nullptr, *recordedInsert = nullptr, *masterPlugin = nullptr;
            auto& liveInput = changing->m_strips.at (playerId)->m_liveInput;
            liveInput.addSlotChain ({ 1, 3 }, makeLatentChainUnique (1, 10, &slotPlugin));
            physical->m_inserts[0] = makeLatentChain (1, 10, &liveInsert);
            tracks[0].m_inserts[0] = makeLatentChain (2, 10, &recordedInsert);
            changing->m_masterChains[1] = makeLatentChain (2, 10, &masterPlugin);
            padPlaylistPlayer (*changing, 0, 44100.0, MBoxRenderer::maxChunkSize);
            bool live = false;
            expect (! changing->takeLatencyChange (&live));
            expect (! live);

            slotPlugin->changeLatency (20);
            expect (! changing->takeLatencyChange (&live), "a slot chain: no rebuild");
            expect (live);
            liveInsert->changeLatency (20);
            expect (! changing->takeLatencyChange (&live), "a physical track's insert: no rebuild");
            expect (live);
            recordedInsert->changeLatency (20);
            expect (changing->takeLatencyChange (&live), "a WAV's insert: rebuild");
            expect (! live);
            masterPlugin->changeLatency (20);
            expect (changing->takeLatencyChange(), "a master: rebuild");
        }

        beginTest ("Switching between slot chains of different latencies crossfades in line at the output");
        {
            for (const auto toSlower : { false, true })
            {
                MBoxLiveInput input;
                input.addSlotChain ({ 1, 1 }, makeLatentChainUnique (1, 100));
                input.addSlotChain ({ 1, 2 }, std::make_unique<MBoxEffectChain> (1));
                input.getSlotChain ({ 1, 2 })->prepare (44100.0, 256);
                input.prepare (44100.0, 256);

                const MBoxSlotRef first { 1, toSlower ? 2 : 1 }, second { 1, toSlower ? 1 : 2 };
                std::vector<float> samples (256);
                float minimum = 1.0f, maximum = 0.0f;

                for (int block = 0; block < 20; ++block)
                {
                    std::fill (samples.begin(), samples.end(), 1.0f);
                    input.process (samples.data(), 256, block < 10 ? first : second);

                    if (block >= 2)
                    {
                        minimum = juce::jmin (minimum, *std::min_element (samples.begin(), samples.end()));
                        maximum = juce::jmax (maximum, *std::max_element (samples.begin(), samples.end()));
                    }
                }

                expectWithinAbsoluteError (minimum, 1.0f, 1.0e-5f, toSlower ? "to the slower chain" : "to the faster chain");
                expectWithinAbsoluteError (maximum, 1.0f, 1.0e-5f, toSlower ? "to the slower chain" : "to the faster chain");
            }
        }

        beginTest ("Read ahead, analysis taps with the analyzer's offsets all see a WAV impulse on its song frame");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            addAudioTrack (*playlist.getSongInstance ("Song"), impulseWav, { 2, 1, 1, 0 });
            constexpr std::int64_t impulse = bar + 1000, start = bar + 37, end = bar + 30001;

            auto player = buildPlayer (playlist);
            auto& track = player->m_songs[0]->m_tracks[0];
            track.m_inserts[0] = makeLatentChain (2, 300);
            track.m_inserts[1] = makeLatentChain (2, 100);
            player->m_masterChains[1] = makeLatentChain (2, 80);
            padPlaylistPlayer (*player, 0, 44100.0, MBoxRenderer::maxChunkSize);
            const std::int64_t readAhead = player->getReadAheadFrames(), masterLatency = player->m_maxMasterLatency;
            expectEquals ((int) readAhead, 380);

            // MBoxAnalyzer's offsets: a WAV source -(R + Mmax), a recorded track after its inserts -Mmax, a master 0
            auto makeTap = [&] (std::int64_t offset)
            {
                return std::make_unique<MBoxAnalysisTap> (MBoxAnalysisTapConfiguration(), 2, offset, start, end, 88200);
            };

            auto source = makeTap (-readAhead), inserts1 = makeTap (-masterLatency), inserts2 = makeTap (-masterLatency);
            auto master1 = makeTap (0), master2 = makeTap (0);
            const auto* published = player.get();
            MBoxRenderer renderer;
            renderer.publish (std::move (player));
            MBoxTest::render (renderer, 1);

            MBoxAnalysisCapturePlan plan;
            plan.m_playerGeneration = published->m_generation;
            plan.m_songIndex = 0;
            plan.m_tracks.resize (1);
            plan.m_tracks[0].m_wavSource = source.get();
            plan.m_tracks[0].m_postInserts[0] = inserts1.get();
            plan.m_tracks[0].m_postInserts[1] = inserts2.get();
            plan.m_masters[0] = master1.get();
            plan.m_masters[1] = master2.get();
            plan.m_playStartFrame = start - 441;
            plan.m_stopFrame = end;
            plan.m_returnFrame = start;

            renderer.setCapturePlan (&plan);
            renderer.playAnalysis();
            MBoxTest::render (renderer, 128 * 260);
            expect (plan.m_finished.load());
            expectEquals (plan.m_interruption.load(), (int) MBoxAnalysisCapturePlan::None);

            for (auto* tap : { source.get(), inserts1.get(), inserts2.get(), master1.get(), master2.get() })
            {
                expectEquals ((int) tap->getCapturedSamples(), (int) (end - start));

                std::vector<float> left (MBoxRenderer::maxChunkSize), right (MBoxRenderer::maxChunkSize);
                float* out[] = { left.data(), right.data() };
                MBoxCaptureBlock block;
                std::int64_t found = -1, expected = start;

                while (tap->getBuffer().tryPop (block, out))
                {
                    expectEquals (block.m_songSample, expected, "contiguous");
                    expected += block.m_numFrames;

                    for (int i = 0; i < block.m_numFrames && found < 0; ++i)
                        if (std::abs (left[(size_t) i]) > 0.1f)
                            found = block.m_songSample + i;
                }

                expectEquals (found, impulse);
            }

            renderer.setCapturePlan (nullptr);
            MBoxTest::render (renderer, 128);
        }

        beginTest ("getLatency() reports each live input's own figures");
        {
            MBoxTest::TemporaryDirectory coreTemp;
            MBoxCoreOptions options;
            options.m_dataDirectory = coreTemp.m_directory.getFullPathName().toStdString();
            options.m_tcpPort = 0;
            options.m_openAudioDevice = false;
            MBoxCoreAudio core (options);
            expect (core.getInitialisationResult().wasOk(), core.getInitialisationResult().m_message);

            expect (! core.getLatency().m_playlistLoaded);
            expectEquals (core.getLatency().getTotalSamples (1), 0);
            expect (core.addPlaylist ("Set").wasOk());
            expect (core.addSong ("Set", "First").wasOk());
            auto physical = std::make_unique<MBoxPhysicalTrack> (0, "Guitar");
            physical->setPhysicalInput (1);
            int trackId = 0;
            expect (core.getSongInstance ("Set", "First")->addTrack (std::move (physical), &trackId).wasOk());
            expect (core.songChanged ("Set", "First").wasOk());
            core.getRig()->m_insertLatencyBudget = 64;
            expect (core.rigChanged().wasOk());
            expect (core.selectSong ("Set", "First").wasOk());
            expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getLatency().m_playlistLoaded
                                                     && core.getLatency().m_recordedReadAhead == 64; }));

            const auto latency = core.getLatency();
            expectEquals (latency.m_masterAlignment, 0);
            expectEquals ((int) latency.m_masterChains.size(), numberOfMixBus);
            expectEquals ((int) latency.m_liveInputs.size(), 1);

            if (latency.m_liveInputs.size() == 1)
            {
                const auto& live = latency.m_liveInputs[0];
                expectEquals (live.m_trackId, trackId);
                expectEquals (juce::String (live.m_name), juce::String ("Guitar"));
                expectEquals (live.m_input, 1);
                expectEquals (live.m_slotChain, 0);
                expectEquals ((int) live.m_inserts.size(), numberOfMixBus);
                expectEquals (latency.getInputTotalSamples (0, 1), latency.m_deviceInput + latency.m_deviceOutput,
                              "the read-ahead costs it nothing");
                expectEquals (latency.getTotalSamples (2), latency.getInputTotalSamples (0, 2));
            }
        }

        //======================================================================
        // Latency policy: live inputs bypassing the master, alignment groups
        //======================================================================
        beginTest ("Live inputs bypassing a latent master: no master delay nor processing; a WAV stays on its frame on every bus");
        {
            struct Case { int m_master1, m_master2; bool m_bypass1, m_bypass2; };

            for (const auto& c : { Case { 0, 80, false, true },      // a latent master on one bus, bypassed
                                   Case { 80, 80, true, true },      // on both, both bypassed
                                   Case { 50, 120, false, true },    // different latencies, the longer bypassed
                                   Case { 50, 120, true, false } })  // the shorter bypassed
            {
                const auto name = juce::String (c.m_master1) + "/" + juce::String (c.m_master2) + " bypass "
                                + juce::String ((int) c.m_bypass1) + juce::String ((int) c.m_bypass2) + ": ";
                MBoxPlaylist playlist ("P");
                playlist.addSong ("Song");
                addAudioTrack (*playlist.getSongInstance ("Song"), impulseWav, { 2, 1, 1, 0 });
                MBoxPlaylistTrack guitar;
                guitar.m_name = "Guitar";
                expect (playlist.addPlayer (guitar).wasOk());

                auto player = buildPlayer (playlist);

                if (c.m_master1 > 0)  player->m_masterChains[0] = makeLatentChain (2, c.m_master1);
                if (c.m_master2 > 0)  player->m_masterChains[1] = makeLatentChain (2, c.m_master2);

                padPlaylistPlayer (*player, 0, 44100.0, MBoxRenderer::maxChunkSize);
                const auto readAhead = player->getReadAheadFrames();
                expectEquals (readAhead, juce::jmax (c.m_master1, c.m_master2));

                MBoxRenderer renderer;
                renderer.setLiveBypassesMaster (1, c.m_bypass1);
                renderer.setLiveBypassesMaster (2, c.m_bypass2);
                renderer.publish (std::move (player));
                MBoxTest::render (renderer, 1);
                renderer.play();
                MBoxTest::render (renderer, 4000);   // primed, faded in, the routing settled

                // The live impulse: a bypassed bus hears it at once, and nothing of it comes
                // through the master (which would delay it by its latency)
                const auto output = renderImpulse (renderer, 0, 1000, 3000);
                const int masters[] = { c.m_master1, c.m_master2 };
                const bool bypasses[] = { c.m_bypass1, c.m_bypass2 };

                for (int bus = 0; bus < 2; ++bus)
                {
                    const auto channel = bus * 2;
                    expectEquals (MBoxTest::findOnset (output, channel), 1000 + (bypasses[bus] ? 0 : masters[bus]),
                                  name + "live, bus " + juce::String (bus + 1));

                    if (bypasses[bus] && masters[bus] > 0)
                        expectEquals (output.getMagnitude (channel, 1001, 2000), 0.0f, name + "nothing through the master");
                }

                // The WAV impulse: heard on its transport frame on both buses, through the masters
                const auto position = renderer.getStatus().m_position;
                constexpr std::int64_t impulse = bar + 1000;
                const auto wavOutput = MBoxTest::render (renderer, (int) (impulse - position) + 2000);

                for (const auto channel : { 0, 1, 2, 3 })
                    expectEquals (MBoxTest::findOnset (wavOutput, channel), (int) (impulse - position),
                                  name + "WAV, output " + juce::String (channel));
            }
        }

        beginTest ("Switching the master bypass while audio runs crossfades without a discontinuity");
        {
            for (const auto masterLatency : { 0, 100 })
            {
                MBoxPlaylist playlist ("P");
                playlist.addSong ("Song");
                MBoxPlaylistTrack guitar;
                guitar.m_name = "Guitar";
                expect (playlist.addPlayer (guitar).wasOk());

                auto player = buildPlayer (playlist);

                if (masterLatency > 0)
                    player->m_masterChains[0] = makeLatentChain (2, masterLatency);

                padPlaylistPlayer (*player, 0, 44100.0, MBoxRenderer::maxChunkSize);
                MBoxRenderer renderer;
                renderer.publish (std::move (player));
                MBoxTest::render (renderer, 1);
                renderer.play();

                // A steady live signal: its level on bus 1 must not move through either switch
                MBoxTest::render (renderer, 4000, 8, 0.5f);
                const auto before = MBoxTest::render (renderer, 256, 8, 0.5f);
                const auto steady = before.getSample (0, 255);
                renderer.setLiveBypassesMaster (1, true);
                const auto on = MBoxTest::render (renderer, 2000, 8, 0.5f);
                renderer.setLiveBypassesMaster (1, false);
                const auto off = MBoxTest::render (renderer, 2000, 8, 0.5f);

                const auto name = "master latency " + juce::String (masterLatency);
                expect (steady > 0.3f, name);

                for (const auto* buffer : { &on, &off })
                {
                    const auto range = juce::FloatVectorOperations::findMinAndMax (buffer->getReadPointer (0), buffer->getNumSamples());
                    expectWithinAbsoluteError (range.getStart(), steady, 1.0e-4f, name);
                    expectWithinAbsoluteError (range.getEnd(), steady, 1.0e-4f, name);
                    expect (largestStep (*buffer, 0) < 1.0e-4f, name + ": no step");
                }
            }
        }

        beginTest ("Back to no bypass, the output is bit-identical to a renderer that never bypassed");
        {
            auto makePlayer = [&]
            {
                MBoxPlaylist playlist ("P");
                playlist.addSong ("Song");
                addAudioTrack (*playlist.getSongInstance ("Song"), sineWav, { 1, 1, 1, 0 });
                MBoxPlaylistTrack guitar;
                guitar.m_name = "Guitar";
                expect (playlist.addPlayer (guitar).wasOk());
                auto player = buildPlayer (playlist);
                player->m_masterChains[0] = makeLatentChain (2, 64);
                player->m_songs[0]->m_tracks[0].m_inserts[1] = makeLatentChain (2, 32);
                padPlaylistPlayer (*player, 0, 44100.0, MBoxRenderer::maxChunkSize);
                return player;
            };

            MBoxRenderer reference, toggled;
            reference.publish (makePlayer());
            toggled.publish (makePlayer());

            for (auto* r : { &reference, &toggled })
            {
                MBoxTest::render (*r, 1);
                r->play();
            }

            MBoxTest::render (reference, 3000, 8, 0.25f);
            toggled.setLiveBypassesMaster (1, true);
            MBoxTest::render (toggled, 1500, 8, 0.25f);
            toggled.setLiveBypassesMaster (1, false);
            MBoxTest::render (toggled, 1500, 8, 0.25f);

            const auto expected = MBoxTest::render (reference, 4096, 8, 0.25f);
            const auto actual = MBoxTest::render (toggled, 4096, 8, 0.25f);
            bool identical = true;

            for (int channel = 0; channel < 4; ++channel)
                for (int i = 0; i < expected.getNumSamples(); ++i)
                    identical = identical && juce::exactlyEqual (expected.getSample (channel, i), actual.getSample (channel, i));

            expect (identical);
        }

        beginTest ("Alignment groups: members stay aligned on each bus, whatever their slots; others keep their own latency");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            int micId = 0, diId = 0, otherId = 0;
            MBoxPlaylistTrack mic, di, other;
            mic.m_name = "Mic";
            mic.m_physicalInput = 0;
            mic.m_alignmentGroup = 1;
            di.m_name = "DI";
            di.m_physicalInput = 1;
            di.m_alignmentGroup = 1;
            other.m_name = "Other";
            other.m_physicalInput = 2;
            expect (playlist.addPlayer (mic, &micId).wasOk());
            expect (playlist.addPlayer (di, &diId).wasOk());
            expect (playlist.addPlayer (other, &otherId).wasOk());

            auto player = buildPlayer (playlist);
            auto& song = *player->m_songs[0];
            auto& micStrip = *player->m_strips.at (micId);
            auto& diStrip = *player->m_strips.at (diId);
            auto& otherStrip = *player->m_strips.at (otherId);
            expectEquals (micStrip.m_alignmentGroup, 1);
            expectEquals (otherStrip.m_alignmentGroup, 0);

            // The mic: no slot chain, a 50-sample insert on bus 1. The DI: a 100-sample slot
            // (then a dry one), a 30-sample insert on bus 2. The other input: a 40-sample slot.
            auto& micTrack = *findStripTrack (song, micStrip);
            auto& diTrack = *findStripTrack (song, diStrip);
            auto& otherTrack = *findStripTrack (song, otherStrip);
            micTrack.m_inserts[0] = makeLatentChain (1, 50);
            diStrip.m_liveInput.addSlotChain ({ 1, 1 }, makeLatentChainUnique (1, 100));
            diStrip.m_liveInput.addSlotChain ({ 1, 2 }, std::make_unique<MBoxEffectChain> (1));
            diStrip.m_liveInput.getSlotChain ({ 1, 2 })->prepare (44100.0, MBoxRenderer::maxChunkSize);
            diStrip.m_liveInput.prepare (44100.0, MBoxRenderer::maxChunkSize);
            diTrack.m_slotChanges = { { 0, MBoxSlotRef { 1, 1 } }, { 20000, MBoxSlotRef { 1, 2 } } };
            diTrack.m_inserts[1] = makeLatentChain (1, 30);
            otherStrip.m_liveInput.addSlotChain ({ 2, 1 }, makeLatentChainUnique (1, 40));
            otherStrip.m_liveInput.prepare (44100.0, MBoxRenderer::maxChunkSize);
            otherTrack.m_slotChanges = { { 0, MBoxSlotRef { 2, 1 } } };
            padPlaylistPlayer (*player, 0, 44100.0, MBoxRenderer::maxChunkSize);

            // Bus 1: max (0 + 50, 100 + 0) = 100; bus 2: max (0 + 0, 100 + 30) = 130
            expectEquals (diStrip.m_liveInput.getLatencySamples (MBoxSlotRef { 1, 2 }), 100, "the dry slot padded to the longest");
            expectEquals (micStrip.m_liveInput.getLatencySamples (std::nullopt) + micTrack.m_inserts[0]->getTotalLatencySamples(), 100,
                          "the analyzer's figures for the mic on bus 1");
            expectEquals (diStrip.m_liveInput.getLatencySamples (MBoxSlotRef { 1, 1 }) + diTrack.m_inserts[1]->getTotalLatencySamples(), 130,
                          "the analyzer's figures for the DI on bus 2");
            expectEquals (otherStrip.m_liveInput.getLatencySamples (MBoxSlotRef { 2, 1 }), 40);

            MBoxRenderer renderer;
            renderer.publish (std::move (player));
            MBoxTest::render (renderer, 1);
            renderer.play();
            MBoxTest::render (renderer, 4000, 8, 0.0f, 3);

            auto check = [&] (const juce::String& when)
            {
                for (const auto& [input, bus1, bus2] : { std::tuple { 0, 100, 130 }, std::tuple { 1, 100, 130 }, std::tuple { 2, 40, 40 } })
                {
                    const auto output = renderImpulse (renderer, input, 1000, 3000, 3);
                    const auto name = when + ", input " + juce::String (input + 1);
                    expectEquals (MBoxTest::findOnset (output, 0), 1000 + bus1, name + ", bus 1");
                    expectEquals (MBoxTest::findOnset (output, 2), 1000 + bus2, name + ", bus 2");
                }
            };

            check ("on the DI's latent slot");

            // The DI switches to its dry slot at frame 20000: its timing doesn't move
            MBoxTest::render (renderer, 20000 - (int) renderer.getStatus().m_position + 2000, 8, 0.0f, 3);
            expect (renderer.getStatus().m_position > 20000);
            check ("after the DI's slot switch");
        }

        beginTest ("Alignment groups: a change of group or of a member's latency takes a full build");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            int micId = 0, diId = 0;
            MBoxPlaylistTrack mic, di;
            mic.m_name = "Mic";
            di.m_name = "DI";
            di.m_alignmentGroup = 2;
            expect (playlist.addPlayer (mic, &micId).wasOk());
            expect (playlist.addPlayer (di, &diId).wasOk());

            auto player = buildPlayer (playlist);
            juce::String error;
            expect (rebuildSongPlayer (playlist, "Song", *player, makeContext(), error) != nullptr, "nothing changed: a song rebuild");
            expect (playlist.setPlayerAlignmentGroup (micId, 2).wasOk());
            expect (rebuildSongPlayer (playlist, "Song", *player, makeContext(), error) == nullptr, "a group changed");
            expect (error.isEmpty());

            // A member's slot chain changing its latency: a rebuild (not for a player of no group)
            TestDelayPlugin *memberPlugin = nullptr, *otherPlugin = nullptr;
            player->m_strips.at (diId)->m_liveInput.addSlotChain ({ 1, 1 }, makeLatentChainUnique (1, 10, &memberPlugin));
            player->m_strips.at (micId)->m_liveInput.addSlotChain ({ 1, 1 }, makeLatentChainUnique (1, 10, &otherPlugin));
            padPlaylistPlayer (*player, 0, 44100.0, MBoxRenderer::maxChunkSize);
            bool live = false;
            expect (! player->takeLatencyChange (&live));
            otherPlugin->changeLatency (20);
            expect (! player->takeLatencyChange (&live), "outside a group: no rebuild");
            expect (live);
            memberPlugin->changeLatency (20);
            expect (player->takeLatencyChange (&live), "a group member: rebuild");
        }

       #if JUCE_MAC
        beginTest ("Hosting a real plugin (Apple AUDelay) in a mono chain");
        {
            MBoxTest::TemporaryDirectory pluginTemp;
            MBoxPluginHost host (pluginTemp.m_directory.getChildFile ("plugins.xml"));
            MBoxEffect delay;
            delay.m_name = "AUDelay";
            delay.m_format = "AudioUnit";
            delay.m_manufacturer = "Apple";
            delay.m_identifier = "AudioUnit:Effects/aufx,dely,appl";

            juce::String error;
            auto chain = host.createChain ({ delay }, 1, 44100.0, 256, error);
            expect (chain != nullptr, error);

            if (chain != nullptr)
            {
                chain->prepare (44100.0, 256);
                chain->setCompensatedLatency (chain->getLatencySamples());
                chain->warmUp (0.5);

                juce::AudioBuffer<float> buffer (1, 256);
                float energy = 0.0f;

                for (int block = 0; block < 200; ++block)
                {
                    buffer.clear();

                    if (block == 0)
                        buffer.setSample (0, 0, 1.0f);

                    chain->process (buffer.getArrayOfWritePointers(), 256);
                    energy += buffer.getMagnitude (0, 0, 256);
                }

                expectGreaterThan (energy, 0.0f);
            }

            // A song switches a running player to a bankslot holding the plugin: the chain is
            // added to the running strip while the audio thread renders, then used
            auto banks = createDefaultBanks();
            banks[0].m_bankSlots[1].m_effectChain = { delay };
            const MBoxRig rig;   // no budget needed: a slot chain isn't padded, whatever its latency
            const MBoxPlayerBuildContext context { m_clips, &host, banks, rig, 44100.0, MBoxRenderer::maxChunkSize, 0.1, {}, {}, {} };

            MBoxPlaylist playlist ("P");
            playlist.addSong ("A");
            MBoxPlaylistTrack guitar;
            guitar.m_name = "Guitar";
            guitar.m_physicalInput = 1;
            int playerId = 0;
            expect (playlist.addPlayer (guitar, &playerId).wasOk());
            auto& song = *playlist.getSongInstance ("A");
            playlist.getPlayerTrack (song, playerId)->setBankSlotChange ({ 1, 1, 1, 0 }, { 1, 1 });

            MBoxRenderer renderer;
            auto player = buildPlaylistPlayer (playlist, context, error);
            expect (player != nullptr, error);
            auto* running = player.get();
            auto& liveInput = running->m_strips.at (playerId)->m_liveInput;
            renderer.publish (std::move (player));
            renderer.play();

            std::atomic<bool> stopAudio { false };
            std::atomic<int> blocks { 0 };
            std::thread audio ([&]
            {
                while (! stopAudio)
                {
                    MBoxTest::render (renderer, 512, 8, 0.25f);
                    ++blocks;
                }
            });

            playlist.getPlayerTrack (song, playerId)->setBankSlotChange ({ 1, 1, 1, 0 }, { 1, 2 });
            auto rebuilt = rebuildSongPlayer (playlist, "A", *running, context, error);
            expect (rebuilt != nullptr, error);
            expect (liveInput.getSlotChain ({ 1, 2 }) != nullptr);
            renderer.publish (std::move (rebuilt));

            const auto before = blocks.load();
            expect (MBoxTest::waitUntil ([&] { return blocks.load() > before + 20; }, 5000));
            stopAudio = true;
            audio.join();
            renderer.collectGarbage();
        }
       #endif
    }

private:
    MBoxPlayerBuildContext makeContext()
    {
        return { m_clips, nullptr, m_banks, m_rig, 44100.0, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
    }

    // Builds a playlist player (no plugins)
    std::unique_ptr<MBoxPlaylistPlayer> buildPlayer (const MBoxPlaylist& playlist)
    {
        juce::String error;
        auto player = buildPlaylistPlayer (playlist, makeContext(), error);
        expect (player != nullptr, error);
        return player;
    }

    // Builds a playlist player (no plugins) and hands it to the renderer
    MBoxPlaylistPlayer* load (MBoxRenderer& renderer, const MBoxPlaylist& playlist)
    {
        const auto banks = createDefaultBanks();
        const MBoxRig rig;
        const MBoxPlayerBuildContext context { m_clips, nullptr, banks, rig, 44100.0, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
        juce::String error;
        auto player = buildPlaylistPlayer (playlist, context, error);
        expect (player != nullptr, error);

        auto* raw = player.get();
        renderer.publish (std::move (player));
        MBoxTest::render (renderer, 1);  // the audio thread takes the player at the start of a block
        renderer.collectGarbage();
        return raw;
    }

    // After adding or changing physical tracks directly, as MBoxCoreAudio::songChanged does
    void applyEdit (MBoxPlaylist& playlist, MBoxSong& song)
    {
        bool playersChanged = false;
        expect (playlist.applySongEdit (song, playersChanged).wasOk());
    }

    void addAudioTrack (MBoxSong& song, const juce::File& file, const Bar& start)
    {
        int id = 0;
        expect (song.addTrack (std::make_unique<MBoxAudioTrack> (0, song.makeUniqueTrackName ("Backing")), &id).wasOk());
        expect (song.setAudioFile (id, file).wasOk());
        expect (song.setAudioStart (id, start).wasOk());
    }

    static float peak (const juce::AudioBuffer<float>& buffer, int start, int length)
    {
        return buffer.getMagnitude (0, start, juce::jmin (length, buffer.getNumSamples() - start));
    }

    MBoxAudioClipCache m_clips;
    const MBoxBanks m_banks = createDefaultBanks();
    const MBoxRig m_rig;
};

static MBoxRendererTests rendererTests;
