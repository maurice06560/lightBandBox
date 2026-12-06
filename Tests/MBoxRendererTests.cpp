#include "MBoxTestUtilities.h"
#include "Plugins/MBoxPluginHost.h"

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

        beginTest ("With latency, a song's faded end is heard before the next one, and a start plays no stale audio");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("A");
            playlist.addSong ("B");
            auto& a = *playlist.getSongInstance ("A");
            addAudioTrack (a, wav, { 1, 1, 1, 0 });
            expect (a.setRightLocator ({ 2, 1, 1, 0 }).wasOk());   // inside the WAV: it's cut there
            a.setEndSongAction (EndSongAction::Continue);
            a.setEndSongDelay (0);

            // A playlist padded to 1000 frames, as a latent plugin somewhere would make it
            constexpr int latency = 1000;
            const auto banks = createDefaultBanks();
            const MBoxRig rig;
            const MBoxPlayerBuildContext context { m_clips, nullptr, banks, rig, 44100.0, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
            juce::String error;
            auto player = buildPlaylistPlayer (playlist, context, error);
            expect (player != nullptr, error);
            player->m_totalLatency = latency;

            for (auto& song : player->m_songs)
                for (auto& track : song->m_tracks)
                    for (auto& inserts : track.m_inserts)
                        inserts->setCompensatedLatency (latency);

            MBoxRenderer renderer;
            renderer.publish (std::move (player));
            MBoxTest::render (renderer, 1);

            renderer.play();
            const auto output = MBoxTest::render (renderer, bar + latency + 2000);

            // Heard latency frames late, faded out up to the right locator, then song B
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

        beginTest ("The rig's insert latency budget pads the playlist, even without a latent plugin");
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
            expectEquals (player->m_maxInsertLatency, 128);
            expectEquals (player->m_totalLatency, 128);

            MBoxRenderer renderer;
            renderer.publish (std::move (player));
            MBoxTest::render (renderer, 1);
            renderer.play();
            expectEquals (MBoxTest::findOnset (MBoxTest::render (renderer, bar + 1000), 0), bar + 128);

            // The bankslot budget pads the slot chains, and so every path, the same way
            rig.m_insertLatencyBudget = 0;
            rig.m_slotLatencyBudget = 64;
            player = buildPlaylistPlayer (playlist, context, error);
            expectEquals (player->m_maxSlotLatency, 64);
            expectEquals (player->m_totalLatency, 64);
            rig.m_slotLatencyBudget = 1 << 20;
            expectEquals (buildPlaylistPlayer (playlist, context, error)->m_maxSlotLatency, MBoxRig::maxSlotLatencyBudget);
            rig.m_slotLatencyBudget = 0;

            // Out of range: clamped
            rig.m_insertLatencyBudget = -5;
            expectEquals (buildPlaylistPlayer (playlist, context, error)->m_maxInsertLatency, 0);
            rig.m_insertLatencyBudget = 1 << 20;
            expectEquals (buildPlaylistPlayer (playlist, context, error)->m_maxInsertLatency, MBoxRig::maxInsertLatencyBudget);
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
            track.m_inserts[0] = makeDelayChain (2, delay, 0.01, player->m_totalLatency);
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
            input.prepare (44100.0, 256, 0);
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
            input.prepare (44100.0, 256, 0);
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
            input.prepare (44100.0, 256, 0);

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
            MBoxRig rig;
            rig.m_slotLatencyBudget = 512;   // room for the plugin's latency, if any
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
