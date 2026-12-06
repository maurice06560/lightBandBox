#pragma once

#include "MBoxTestUtilities.h"

//==============================================================================
// The render scenario shared by the render path tests (MBoxBenchmark, MBoxGoldenOutput,
// MBoxFastPaths) and the pre-render tests (MBoxPreRender): a test plugin with real per-sample
// work, a playlist built through buildPlaylistPlayer then given those plugins, and a
// deterministic input signal.
//==============================================================================
namespace MBoxRenderScenario
{
    constexpr double sampleRate = 44100.0;
    constexpr int numInputs = 8;
    constexpr int numOutputs = 8;

    //==========================================================================
    // A test plugin with real per-sample work: a few one-pole low-pass stages with a soft clip
    // per channel, then a delay of its reported latency. Its layout is one of:
    // - Same: mono/mono or stereo/stereo (whatever the chain gives)
    // - MonoToStereo: mono in, stereo out (an amp simulator); the right side filtered differently
    // - StereoOnly: stereo/stereo only
    // - MonoOnly: mono/mono only (a stereo chain averages into it)
    // Bypassed, it only delays by its latency.
    //==========================================================================
    class WorkPlugin final : public juce::AudioPluginInstance
    {
    public:
        enum class Layout { Same, MonoToStereo, StereoOnly, MonoOnly };

        WorkPlugin (Layout layout, int latency, float coefficient, int stages = 4)
            : AudioPluginInstance (makeBuses (layout)),
              m_layout (layout), m_latency (latency), m_coefficient (coefficient), m_stages (stages)
        {
            setLatencySamples (latency);
        }

        static BusesProperties makeBuses (Layout layout)
        {
            const auto in = layout == Layout::MonoToStereo || layout == Layout::MonoOnly ? juce::AudioChannelSet::mono()
                                                                                          : juce::AudioChannelSet::stereo();
            const auto out = layout == Layout::MonoOnly ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo();
            return BusesProperties().withInput ("In", in).withOutput ("Out", out);
        }

        void fillInPluginDescription (juce::PluginDescription& description) const override  { description.name = getName(); }
        const juce::String getName() const override  { return "Work"; }

        bool isBusesLayoutSupported (const BusesLayout& layouts) const override
        {
            const auto in = layouts.getMainInputChannelSet();
            const auto out = layouts.getMainOutputChannelSet();
            const auto mono = juce::AudioChannelSet::mono();
            const auto stereo = juce::AudioChannelSet::stereo();

            switch (m_layout)
            {
                case Layout::Same:          return in == out && (in == mono || in == stereo);
                case Layout::MonoToStereo:  return in == mono && out == stereo;
                case Layout::StereoOnly:    return in == stereo && out == stereo;
                case Layout::MonoOnly:      return in == mono && out == mono;
            }

            return false;
        }

        void prepareToPlay (double, int) override
        {
            m_ring.setSize (2, juce::jmax (1, m_latency));
            m_ring.clear();
            m_position = 0;
            m_state.fill (0.0f);
        }

        void releaseResources() override {}

        void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
        {
            const auto numIn = getTotalNumInputChannels();
            const auto numOut = juce::jmin (2, getTotalNumOutputChannels(), buffer.getNumChannels());
            const auto numFrames = buffer.getNumSamples();

            // From the last channel down, so a mono input feeds the right side before it's overwritten
            for (int ch = numOut - 1; ch >= 0; --ch)
            {
                const auto* in = buffer.getReadPointer (juce::jmin (ch, numIn - 1));
                auto* out = buffer.getWritePointer (ch);
                const auto coefficient = m_coefficient * (ch == 0 ? 1.0f : 0.8f);

                for (int i = 0; i < numFrames; ++i)
                {
                    auto y = in[i];

                    for (int stage = 0; stage < m_stages; ++stage)
                    {
                        auto& state = m_state[(size_t) (ch * maxStages + stage)];
                        state += coefficient * (y - state);
                        y = juce::jlimit (-1.0f, 1.0f, state * 1.2f);
                        y = y * (1.5f - 0.5f * y * y);
                    }

                    out[i] = y;
                }
            }

            delay (buffer, numOut);
        }

        void processBlockBypassed (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
        {
            const auto numIn = getTotalNumInputChannels();
            const auto numOut = juce::jmin (2, getTotalNumOutputChannels(), buffer.getNumChannels());

            if (numOut > numIn)
                buffer.copyFrom (1, 0, buffer, 0, 0, buffer.getNumSamples());

            delay (buffer, numOut);
        }

        double getTailLengthSeconds() const override  { return 0.05; }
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
        static constexpr int maxStages = 16;

        void delay (juce::AudioBuffer<float>& buffer, int numChannels)
        {
            if (m_latency <= 0)
                return;

            auto position = m_position;

            for (int ch = 0; ch < numChannels; ++ch)
            {
                auto* ring = m_ring.getWritePointer (ch);
                auto* samples = buffer.getWritePointer (ch);
                position = m_position;

                for (int i = 0; i < buffer.getNumSamples(); ++i)
                {
                    std::swap (ring[position], samples[i]);
                    position = (position + 1) % m_latency;
                }
            }

            m_position = position;
        }

        const Layout m_layout;
        const int m_latency;
        const float m_coefficient;
        const int m_stages;
        std::array<float, 2 * maxStages> m_state {};
        juce::AudioBuffer<float> m_ring;
        int m_position { 0 };
    };

    //==========================================================================
    // A heavier test plugin, shaped like an amp simulator (mono or stereo, the same layout in and
    // out): a pre-EQ of biquads, oversampling by 2 around a cascade of waveshapers and tone
    // biquads, then a cabinet FIR. Deterministic. Its cost is about the order of a light amp
    // simulator's (a few tens of microseconds per 64 frames).
    //==========================================================================
    class AmpPlugin final : public juce::AudioPluginInstance
    {
    public:
        AmpPlugin (float drive, int cabinetTaps = 384)
            : AudioPluginInstance (BusesProperties().withInput ("In", juce::AudioChannelSet::mono())
                                                    .withOutput ("Out", juce::AudioChannelSet::mono())),
              m_drive (drive), m_cabinet ((size_t) cabinetTaps)
        {
            // A decaying, sign-alternating cabinet response (deterministic)
            for (size_t i = 0; i < m_cabinet.size(); ++i)
                m_cabinet[i] = (float) (std::exp (-0.012 * (double) i) * std::cos (0.37 * (double) i) * 0.25);
        }

        void fillInPluginDescription (juce::PluginDescription& description) const override  { description.name = getName(); }
        const juce::String getName() const override  { return "Amp"; }

        bool isBusesLayoutSupported (const BusesLayout& layouts) const override
        {
            const auto in = layouts.getMainInputChannelSet();
            return in == layouts.getMainOutputChannelSet() && (in == juce::AudioChannelSet::mono() || in == juce::AudioChannelSet::stereo());
        }

        void prepareToPlay (double, int) override
        {
            for (auto& channel : m_channels)
                channel = {};
        }

        void releaseResources() override {}

        void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
        {
            const auto numFrames = buffer.getNumSamples();

            for (int ch = 0; ch < juce::jmin (2, buffer.getNumChannels()); ++ch)
            {
                auto& state = m_channels[(size_t) ch];
                auto* samples = buffer.getWritePointer (ch);

                for (int i = 0; i < numFrames; ++i)
                {
                    auto x = samples[i] * m_drive;

                    for (size_t b = 0; b < numPreEq; ++b)
                        x = state.m_preEq[b].process (x, preEq[b]);

                    // Two oversampled frames: the input held, through the shapers and tone filters,
                    // then the anti-aliasing filter; the second one is kept
                    float y = 0.0f;

                    for (int phase = 0; phase < 2; ++phase)
                    {
                        auto z = x;

                        for (size_t s = 0; s < numShapers; ++s)
                        {
                            z = shape (z * 1.8f);
                            z = state.m_tone[s].process (z, tone[s]);
                        }

                        y = state.m_antiAlias[1].process (state.m_antiAlias[0].process (z, antiAlias), antiAlias);
                    }

                    // The cabinet: a direct-form FIR over a history ring (written twice, so the
                    // taps read one contiguous run)
                    const auto taps = m_cabinet.size();
                    state.m_position = state.m_position == 0 ? taps - 1 : state.m_position - 1;
                    state.m_history[state.m_position] = state.m_history[state.m_position + taps] = y;
                    const auto* history = state.m_history.data() + state.m_position;
                    float sum = 0.0f;

                    for (size_t t = 0; t < taps; ++t)
                        sum += history[t] * m_cabinet[t];

                    samples[i] = sum;
                }
            }
        }

        double getTailLengthSeconds() const override  { return 0.01; }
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
        struct Coefficients { float b0, b1, b2, a1, a2; };

        struct Biquad
        {
            float m_z1 { 0.0f }, m_z2 { 0.0f };

            float process (float x, const Coefficients& c) noexcept
            {
                const auto y = c.b0 * x + m_z1;
                m_z1 = c.b1 * x - c.a1 * y + m_z2;
                m_z2 = c.b2 * x - c.a2 * y;
                return y;
            }
        };

        // A soft clip (rational, cheap and deterministic)
        static float shape (float x) noexcept
        {
            x = juce::jlimit (-3.0f, 3.0f, x);
            return x * (27.0f + x * x) / (27.0f + 9.0f * x * x);
        }

        static constexpr size_t numPreEq = 4, numShapers = 4, maxTaps = 2048;
        static constexpr Coefficients preEq[numPreEq] { { 0.98f, -1.9f, 0.93f, -1.9f, 0.91f }, { 1.02f, -1.7f, 0.75f, -1.7f, 0.77f },
                                                        { 0.95f, -1.2f, 0.4f, -1.2f, 0.35f }, { 0.9f, 0.4f, 0.1f, 0.3f, 0.1f } };
        static constexpr Coefficients tone[numShapers] { { 0.2f, 0.4f, 0.2f, -0.6f, 0.2f }, { 0.3f, 0.3f, 0.1f, -0.5f, 0.2f },
                                                         { 0.25f, 0.35f, 0.15f, -0.55f, 0.3f }, { 0.22f, 0.44f, 0.22f, -0.4f, 0.28f } };
        static constexpr Coefficients antiAlias { 0.0675f, 0.135f, 0.0675f, -1.143f, 0.413f };

        struct ChannelState
        {
            std::array<Biquad, numPreEq> m_preEq {};
            std::array<Biquad, numShapers> m_tone {};
            std::array<Biquad, 2> m_antiAlias {};
            std::array<float, 2 * maxTaps> m_history {};
            size_t m_position { 0 };
        };

        const float m_drive;
        std::vector<float> m_cabinet;
        std::array<ChannelState, 2> m_channels {};
    };

    struct PluginSpec
    {
        WorkPlugin::Layout m_layout { WorkPlugin::Layout::Same };
        int m_latency { 0 };
        float m_coefficient { 0.3f };
        bool m_bypassed { false };
        int m_stages { 4 };
    };

    // A prepared chain of WorkPlugins (unpadded: padPlaylistPlayer pads it). stages >= 0
    // overrides every plugin's number of stages.
    inline std::unique_ptr<MBoxEffectChain> makeChain (int numChannels, const std::vector<PluginSpec>& plugins, int stages = -1)
    {
        auto chain = std::make_unique<MBoxEffectChain> (numChannels);

        for (const auto& spec : plugins)
            chain->addPlugin (std::make_unique<WorkPlugin> (spec.m_layout, spec.m_latency, spec.m_coefficient,
                                                            stages >= 0 ? stages : spec.m_stages),
                              spec.m_bypassed);

        chain->prepare (sampleRate, MBoxRenderer::maxChunkSize);
        return chain;
    }

    //==========================================================================
    // The scenario: a playlist built through buildPlaylistPlayer, then given test plugins
    //==========================================================================
    struct ScenarioOptions
    {
        int m_liveInputs { 8 };
        bool m_slotPlugins { true };    // slot chains with plugins (otherwise the dry chain)
        bool m_slotSwitches { false };  // slot changes during the song
        bool m_liveInserts { true };
        int m_wavTracks { 8 };
        bool m_wavInserts { true };     // one latent: every recorded insert is padded
        int m_insertBudget { 0 };       // the read-ahead without latent inserts
        bool m_infoMidiDmx { true };    // an info track, a MIDI track, a DMX track
        bool m_metronome { true };
        bool m_masters { true };        // master chains (bus 1 latent: alignment delays)
        bool m_secondSong { false };    // song A continues to song B
        bool m_alignmentGroup { false };
        bool m_diOutputs { true };
        int m_pluginStages { -1 };      // >= 0: every plugin does that many stages (0: only its delay)
        int m_endDelaySeconds { 0 };       // song A's end delay before it continues to song B
        bool m_mapFiles { false };         // the WAVs memory-mapped (MBoxAudioClipCache::setMapFiles)
        bool m_ampSlots { false };         // each live input's first slot chain starts with an AmpPlugin
    };

    struct Scenario
    {
        MBoxTest::TemporaryDirectory m_temp;
        MBoxAudioClipCache m_clips;
        std::unique_ptr<MBoxPlaylist> m_playlist;
        std::vector<int> m_playerIds;
        MBoxPlaylistPlayer* m_player { nullptr };   // published
    };

    constexpr int beat = 22050;
    constexpr int bar = 4 * beat;

    inline juce::File writeTestWav (const juce::File& folder, int index)
    {
        const auto file = folder.getChildFile ("wav" + juce::String (index) + ".wav");

        if (! file.existsAsFile())
        {
            juce::Random random (100 + index);
            const auto frequency = 110.0 * (index + 1);
            MBoxTest::writeWav (file, 6 * 44100, [&] (std::int64_t frame)
            {
                const auto phase = juce::MathConstants<double>::twoPi * frequency * (double) frame / sampleRate;
                const auto noise = random.nextFloat() * 0.1f - 0.05f;
                return std::pair { (float) std::sin (phase) * 0.4f + noise, (float) std::cos (phase * 1.01) * 0.35f - noise };
            });
        }

        return file;
    }

    inline void addSongContent (MBoxSong& song, const ScenarioOptions& options, const juce::File& folder, int songIndex)
    {
        for (int i = 0; i < options.m_wavTracks; ++i)
        {
            int id = 0;
            song.addTrack (std::make_unique<MBoxAudioTrack> (0, song.makeUniqueTrackName ("Wav")), &id);
            song.setAudioFile (id, writeTestWav (folder, (i + songIndex) % 4));
            song.setAudioStart (id, { 1 + (i % 3), 1 + (i % 4), 1, 0 });
        }

        if (options.m_infoMidiDmx)
        {
            auto info = std::make_unique<MBoxInfoTrack> (0, "Cues");

            for (int b = 1; b <= 8; b += 2)
                info->addInfoClick ({ b, 1, 1, 0 });

            song.addTrack (std::move (info));

            auto midi = std::make_unique<MBoxMidiTrack> (0, "Keys");

            for (int b = 1; b <= 8; ++b)
            {
                midi->addEvent ({ b, 1, 1, 0 }, juce::MidiMessage::noteOn (1, 60 + b, (std::uint8_t) 100));
                midi->addEvent ({ b, 3, 1, 0 }, juce::MidiMessage::noteOff (1, 60 + b));
                midi->addEvent ({ b, 2, 1, 0 }, juce::MidiMessage::controllerEvent (1, 7, 10 * b));
            }

            song.addTrack (std::move (midi));

            auto dmx = std::make_unique<MBoxDMXTrack> (0, "Lights");
            MBoxDmxCue cue;
            cue.m_start = { 1, 1, 1, 0 };
            cue.m_end = { 3, 1, 1, 0 };
            cue.m_channel = 5;
            cue.m_startValue = 0;
            cue.m_endValue = 255;
            dmx->addCue (cue);
            song.addTrack (std::move (dmx));
        }

        song.setMetronomeState (options.m_metronome ? MetronomeState::On : MetronomeState::Off);
    }

    // Builds and publishes the scenario's player in renderer. Returns the scenario (owning the
    // files and clips the player uses).
    inline std::unique_ptr<Scenario> buildScenario (MBoxRenderer& renderer, const ScenarioOptions& options)
    {
        auto scenario = std::make_unique<Scenario>();
        scenario->m_clips.setMapFiles (options.m_mapFiles);
        scenario->m_playlist = std::make_unique<MBoxPlaylist> ("Bench");
        auto& playlist = *scenario->m_playlist;
        const auto folder = scenario->m_temp.m_directory;

        playlist.addSong ("A");

        if (options.m_secondSong)
            playlist.addSong ("B");

        for (int i = 0; i < options.m_liveInputs; ++i)
        {
            MBoxPlaylistTrack player;
            player.m_name = "Live " + juce::String (i + 1);
            player.m_physicalInput = i;
            player.m_DIOutput = options.m_diOutputs && i % 2 == 0 ? 4 + i / 2 : -1;
            player.m_alignmentGroup = options.m_alignmentGroup && i < 2 ? 1 : 0;
            int id = 0;
            playlist.addPlayer (player, &id);
            scenario->m_playerIds.push_back (id);
        }

        for (int s = 0; s < (options.m_secondSong ? 2 : 1); ++s)
        {
            auto& song = *playlist.getSongInstance (s == 0 ? "A" : "B");
            addSongContent (song, options, folder, s);
            song.setLeftLocator ({ 1, 1, 1, 0 });
            song.setRightLocator ({ s == 0 && options.m_secondSong ? 7 : 12, 1, 1, 0 });
            song.setEndSongAction (EndSongAction::Continue);
            song.setEndSongDelay (s == 0 ? options.m_endDelaySeconds : 0);
        }

        const auto banks = createDefaultBanks();
        MBoxRig rig;
        rig.m_insertLatencyBudget = options.m_insertBudget;
        const MBoxPlayerBuildContext context { scenario->m_clips, nullptr, banks, rig, sampleRate, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
        juce::String error;
        auto player = buildPlaylistPlayer (playlist, context, error);
        jassert (player != nullptr);

        if (player == nullptr)
            return nullptr;

        using L = WorkPlugin::Layout;
        const auto stages = options.m_pluginStages;

        // Slot chains: input i on slot (1, i % 5 + 1), every other one switching later
        for (int i = 0; i < options.m_liveInputs; ++i)
        {
            auto& strip = *player->m_strips.at (scenario->m_playerIds[(size_t) i]);

            if (options.m_slotPlugins)
            {
                const auto latency = i % 3 == 0 ? 0 : 16 * i;
                auto chain = std::make_unique<MBoxEffectChain> (1);

                if (options.m_ampSlots)
                    chain->addPlugin (std::make_unique<AmpPlugin> (1.5f + 0.25f * (float) i), false);

                chain->addPlugin (std::make_unique<WorkPlugin> (i % 2 == 0 ? L::Same : L::MonoToStereo, latency, 0.2f + 0.05f * (float) i,
                                                                stages >= 0 ? stages : 8), false);
                chain->addPlugin (std::make_unique<WorkPlugin> (L::Same, 0, 0.5f, stages >= 0 ? stages : 4), false);
                chain->prepare (sampleRate, MBoxRenderer::maxChunkSize);
                strip.m_liveInput.addSlotChain ({ 1, 1 + i % 5 }, std::move (chain));
                strip.m_liveInput.addSlotChain ({ 2, 1 + i % 5 }, makeChain (1, { { L::Same, 7 * i, 0.4f } }, stages));
            }

            strip.m_liveInput.prepare (sampleRate, MBoxRenderer::maxChunkSize);
        }

        for (size_t songIndex = 0; songIndex < player->m_songs.size(); ++songIndex)
        {
            auto& song = *player->m_songs[songIndex];
            int wav = 0;

            for (auto& track : song.m_tracks)
            {
                if (track.m_strip != nullptr)
                {
                    const auto i = (int) std::distance (scenario->m_playerIds.begin(),
                                                        std::find (scenario->m_playerIds.begin(), scenario->m_playerIds.end(),
                                                                   track.m_strip->m_playerId));

                    if (options.m_slotPlugins)
                    {
                        track.m_slotChanges = { { 0, MBoxSlotRef { 1, 1 + i % 5 } } };

                        if (options.m_slotSwitches && i % 2 == 1)
                            track.m_slotChanges.push_back ({ 2 * bar + 1000 * i, MBoxSlotRef { 2, 1 + i % 5 } });

                        if (options.m_slotSwitches && i == 3)
                            track.m_slotChanges.push_back ({ 3 * bar, MBoxSlotRef { 4, 4 } });   // no chain: the dry one
                    }

                    if (options.m_liveInserts)
                    {
                        if (i % 2 == 0)
                            track.m_inserts[0] = makeChain (1, { { L::Same, 0, 0.6f } }, stages);

                        if (i % 3 == 1)
                            track.m_inserts[1] = makeChain (1, { { L::MonoToStereo, 12, 0.3f }, { L::Same, 0, 0.7f, i == 4 } }, stages);
                    }
                }
                else if (track.m_type == TrackType::Audio)
                {
                    if (options.m_wavInserts)
                    {
                        if (wav == 0)
                            track.m_inserts[0] = makeChain (2, { { L::StereoOnly, 100, 0.5f } }, stages);
                        else if (wav == 2)
                            track.m_inserts[1] = makeChain (2, { { L::MonoOnly, 0, 0.4f } }, stages);
                        else if (wav == 4)
                            track.m_inserts[0] = makeChain (2, { { L::Same, 30, 0.45f, true }, { L::Same, 0, 0.35f } }, stages);
                    }

                    ++wav;
                }
            }
        }

        if (options.m_masters)
        {
            player->m_masterChains[0] = makeChain (2, { { L::Same, 64, 0.8f } }, stages);
            player->m_masterChains[1] = makeChain (2, { { L::StereoOnly, 0, 0.9f } }, stages);
        }

        padPlaylistPlayer (*player, options.m_insertBudget, sampleRate, MBoxRenderer::maxChunkSize);

        scenario->m_player = player.get();
        renderer.publish (std::move (player));
        return scenario;
    }

    //==========================================================================
    // Inputs: a deterministic signal per device input (a sine plus noise), any length
    //==========================================================================
    struct InputSignal
    {
        explicit InputSignal (int numFrames)
            : m_buffer (numInputs, numFrames)
        {
            juce::Random random (7);

            for (int ch = 0; ch < numInputs; ++ch)
                for (int i = 0; i < numFrames; ++i)
                    m_buffer.setSample (ch, i, 0.3f * (float) std::sin (0.01 * (ch + 1) * i) + random.nextFloat() * 0.02f - 0.01f);
        }

        // The input pointers for a block starting at frame (wrapping round the signal)
        const float* const* at (std::int64_t frame, int numFrames)
        {
            auto start = (int) (frame % (m_buffer.getNumSamples() - numFrames));

            for (int ch = 0; ch < numInputs; ++ch)
                m_pointers[(size_t) ch] = m_buffer.getReadPointer (ch, start);

            return m_pointers.data();
        }

        juce::AudioBuffer<float> m_buffer;
        std::array<const float*, numInputs> m_pointers {};
    };

    //==========================================================================
    // The golden scenario (MBoxGoldenOutput, MBoxPreRender): a long run through every part of
    // the renderer, every output sample and meter kept after each step. preRender: how the
    // renderer pre-renders (Off: the inline path). beforeBlock, when set, runs before each block
    // (a pump in Manual mode); setup, when set, once before the scenario is built (the live pool).
    // Returns nothing when the scenario couldn't be built.
    //==========================================================================
    constexpr int goldenScenarioFrames = 692650;

    inline std::vector<float> renderGoldenScenario (const MBoxRenderer::PreRenderOptions& preRender,
                                                    const std::function<void (MBoxRenderer&)>& beforeBlock = {},
                                                    const std::function<void (MBoxRenderer&)>& setup = {})
    {
        MBoxRenderer renderer;
        renderer.setPreRender (preRender);

        if (setup)
            setup (renderer);

        ScenarioOptions options;
        options.m_secondSong = true;
        options.m_alignmentGroup = true;
        options.m_slotSwitches = true;
        options.m_insertBudget = 32;

        const auto scenario = buildScenario (renderer, options);

        if (scenario == nullptr)
            return {};

        auto& player = *scenario->m_player;
        auto& songA = *player.m_songs[0];
        auto& songB = *player.m_songs[1];
        InputSignal input (3 * 44100);

        auto trackOf = [&] (MBoxSongPlayer& song, int liveIndex) -> MBoxSongPlayer::Track&
        {
            for (auto& track : song.m_tracks)
                if (track.m_strip != nullptr && track.m_strip->m_playerId == scenario->m_playerIds[(size_t) liveIndex])
                    return track;

            return song.m_tracks.front();
        };

        auto wavOf = [&] (MBoxSongPlayer& song, int index) -> MBoxSongPlayer::Track&
        {
            for (auto& track : song.m_tracks)
                if (track.m_type == TrackType::Audio && index-- == 0)
                    return track;

            return song.m_tracks.front();
        };

        auto strip = [&] (int liveIndex) -> MBoxPlayerStrip& { return *player.m_strips.at (scenario->m_playerIds[(size_t) liveIndex]); };

        // Every track at its own volume and pan on each bus (moving there over the first
        // blocks), the masters off unity: no product in the mix is exact by chance
        for (auto* song : { &songA, &songB })
        {
            int index = 0;

            for (auto& track : song->m_tracks)
            {
                for (size_t bus = 0; bus < track.m_mix.size(); ++bus, ++index)
                {
                    track.m_mix[bus]->m_gain = 0.55f + 0.037f * (float) (index % 13);
                    track.m_mix[bus]->m_balance = -0.6f + 0.13f * (float) (index % 10);
                }
            }
        }

        renderer.setBus (1, { 0, 1 }, -1.5, 0.15, -2.0);
        renderer.setBus (2, { 2, 3 }, -0.7, -0.25, -4.5);

        // Rendering: block sizes cycle through odd values, every output and meter is kept
        const int blockSizes[] { 64, 100, 1, 128, 37, 256, 300, 63, 512, 2, 127 };
        size_t blockIndex = 0;
        std::int64_t frame = 0;
        std::vector<float> data;
        juce::AudioBuffer<float> outputs (numOutputs, 512);

        auto render = [&] (int numFrames)
        {
            while (numFrames > 0)
            {
                const auto length = juce::jmin (numFrames, blockSizes[blockIndex++ % std::size (blockSizes)]);
                outputs.clear();
                if (beforeBlock)
                    beforeBlock (renderer);

                renderer.process (input.at (frame, length), numInputs, outputs.getArrayOfWritePointers(), numOutputs, length);

                for (int i = 0; i < length; ++i)
                    for (int ch = 0; ch < numOutputs; ++ch)
                        data.push_back (outputs.getSample (ch, i));

                frame += length;
                numFrames -= length;
            }

            // The meters, after each step
            for (int bus = 1; bus <= numberOfMixBus; ++bus)
            {
                data.push_back (renderer.takeMasterPeak (bus));
                data.push_back (renderer.takeMetronomePeak (bus));
            }

            for (auto* song : { &songA, &songB })
                for (auto& track : song->m_tracks)
                    for (auto& mix : track.m_mix)
                        data.push_back (mix->takePeak());
        };

        render (1000);
        renderer.play();
        render (2 * bar);

        // Mix moves: a fader, a pan, a mute, a solo, then back
        wavOf (songA, 1).m_mix[0]->m_gain = 0.5f;
        trackOf (songA, 3).m_mix[1]->m_balance = -0.7f;
        wavOf (songA, 0).m_mix[1]->m_balance = 0.4f;
        wavOf (songA, 2).m_mix[0]->m_mute = true;
        render (3000);
        trackOf (songA, 4).m_mix[0]->m_solo = true;
        render (5000);
        trackOf (songA, 4).m_mix[0]->m_solo = false;
        wavOf (songA, 2).m_mix[0]->m_mute = false;
        wavOf (songA, 1).m_mix[0]->m_gain = 1.2f;
        render (4000);

        // A plugin bypassed and back; the master bypass on bus 1 then bus 2
        player.m_masterChains[1]->setBypassed (0, true);
        trackOf (songA, 1).m_inserts[1]->setBypassed (0, true);
        render (3000);
        player.m_masterChains[1]->setBypassed (0, false);
        renderer.setLiveBypassesMaster (1, true);
        render (2000);
        renderer.setLiveBypassesMaster (2, true);
        render (3000);
        renderer.setLiveBypassesMaster (1, false);
        render (3000);
        renderer.setLiveBypassesMaster (2, false);

        // The master's volume and balance move
        renderer.setBus (1, { 0, 1 }, -6.0, 0.3, -3.0);
        renderer.setBus (2, { 2, -1 }, 2.0, 0.0, 0.0);   // mono output
        render (6000);
        renderer.setBus (2, { 2, 3 }, 0.0, -0.5, 0.0, false);
        render (3000);

        // Monitoring, pause, play
        strip (5).m_monitor.m_on = true;
        render (2000);
        renderer.pause();
        render (8000);
        renderer.play();
        render (bar / 2);

        // A jump while playing (the slot switches and the end of song A follow), then Continue
        renderer.playFrom (5 * bar + 7);
        render (2 * bar + 20000);
        jassert (renderer.getStatus().m_songIndex == 1);   // Continue moved on to song B

        // Mix moves in song B
        wavOf (songB, 3).m_mix[1]->m_gain = 0.0f;
        trackOf (songB, 2).m_mix[0]->m_mute = true;
        render (5000);

        // Stop (the flush runs), monitoring off, then on again while stopped
        renderer.stop();
        render (20000);
        strip (5).m_monitor.m_on = false;
        render (3000);
        strip (6).m_monitor.m_on = true;
        render (3000);

        // Play from the stop, select song A while playing, play it from its start, stop
        renderer.play();
        render (bar);
        renderer.selectSong (0);
        render (3000);
        renderer.play();
        render (bar + 5000);
        renderer.stop();
        render (10000);

        // A play from the stop then a stop during the priming and the fade-in
        renderer.play();
        render (50);
        renderer.stop();
        render (2000);
        renderer.play();
        render (300);
        renderer.pause();
        render (2000);
        renderer.playFrom (bar);
        render (3000);

        jassert (frame == goldenScenarioFrames);
        return data;
    }
}
