#include "MBoxTestUtilities.h"
#include "Audio/MBoxAudioEngine.h"
#include "Audio/MBoxTuner.h"
#include "TCPServer/MBoxServer.h"

//==============================================================================
// The tuner: pitch detection on sines, the held reading, the renderer's input capture (and
// muting), and the API and TCP methods with the null device
//==============================================================================
class MBoxTunerTests final : public juce::UnitTest
{
public:
    MBoxTunerTests() : juce::UnitTest ("MBoxTuner", "MBox") {}

    void runTest() override
    {
        beginTest ("Pitch detection finds a sine's frequency within a cent, from a bass's low B to a high E");
        {
            for (const auto frequency : { 30.87, 41.20, 82.41, 110.0, 329.63, 440.0, 1318.5 })
            {
                MBoxPitchDetector detector;
                detector.prepare (44100.0);
                const auto samples = sine (frequency, 44100);
                detector.push (samples.data(), (int) samples.size());

                const auto detected = detector.detect();
                expect (detected.has_value(), "No pitch at " + juce::String (frequency) + " Hz");

                if (detected.has_value())
                    expectWithinAbsoluteError (1200.0 * std::log2 (*detected / frequency), 0.0, 1.0,
                                               "at " + juce::String (frequency) + " Hz");
            }
        }

        beginTest ("Silence and a half-filled window have no pitch");
        {
            MBoxPitchDetector detector;
            detector.prepare (44100.0);
            const auto samples = sine (440.0, 1000);
            detector.push (samples.data(), (int) samples.size());
            expect (! detector.detect().has_value());

            const std::vector<float> silence (44100, 0.0f);
            detector.push (silence.data(), (int) silence.size());
            expect (! detector.detect().has_value());
        }

        beginTest ("Notes: name, octave and cents");
        {
            const auto a = MBoxPitchDetector::noteFor (440.0);
            expectEquals (a.m_name, juce::String ("A"));
            expectEquals (a.m_octave, 4);
            expectEquals (a.m_midi, 69);
            expectWithinAbsoluteError (a.m_cents, 0.0, 1.0e-9);

            const auto e = MBoxPitchDetector::noteFor (82.41 * std::pow (2.0, 10.0 / 1200.0));
            expectEquals (e.m_name, juce::String ("E"));
            expectEquals (e.m_octave, 2);
            expectWithinAbsoluteError (e.m_cents, 10.0, 0.1);

            expectEquals (MBoxPitchDetector::noteFor (261.63).m_name + juce::String (MBoxPitchDetector::noteFor (261.63).m_octave),
                          juce::String ("C4"));
        }

        beginTest ("A reading is held a little after the pitch is lost");
        {
            MBoxTuner tuner;
            tuner.reset (44100.0);
            expect (tuner.update (0.0) == MBoxTuner::Update::None);

            const auto samples = sine (196.0, 44100 / 2);
            tuner.push (samples.data(), (int) samples.size());
            expect (tuner.update (1000.0) == MBoxTuner::Update::Reading);
            expect (tuner.getFrequency().has_value());

            const std::vector<float> silence (44100 / 2, 0.0f);
            tuner.push (silence.data(), (int) silence.size());
            expect (tuner.update (1000.0 + MBoxTuner::holdMs - 100.0) == MBoxTuner::Update::None);
            expect (tuner.getFrequency().has_value());
            expect (tuner.update (1000.0 + MBoxTuner::holdMs + 100.0) == MBoxTuner::Update::Lost);
            expect (! tuner.getFrequency().has_value());
            expect (tuner.update (3000.0) == MBoxTuner::Update::None);
        }

        beginTest ("The renderer captures the tuner's input and silences it for the tracks");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto physical = std::make_unique<MBoxPhysicalTrack> (0, "Guitar");
            physical->setPhysicalInput (1);
            physical->setDIOutput (6);
            playlist.getSongInstance ("Song")->addTrack (std::move (physical));
            bool playersChanged = false;
            expect (playlist.applySongEdit (*playlist.getSongInstance ("Song"), playersChanged).wasOk());

            MBoxAudioClipCache clips;
            const auto banks = createDefaultBanks();
            const MBoxRig rig;
            const MBoxPlayerBuildContext context { clips, nullptr, banks, rig, 44100.0, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
            juce::String error;
            auto player = buildPlaylistPlayer (playlist, context, error);
            expect (player != nullptr, error);

            MBoxRenderer renderer;
            renderer.publish (std::move (player));
            renderer.play();

            auto captured = [&]
            {
                std::vector<float> samples;
                renderer.drainTuner ([&] (const float* s, int n) { samples.insert (samples.end(), s, s + n); });
                return samples;
            };

            expectEquals (MBoxTest::render (renderer, 1024, 8, 0.5f).getSample (6, 1000), 0.5f);
            expect (captured().empty());

            // Another input: the guitar's input still sounds
            renderer.setTunerInput (0);
            expectEquals (MBoxTest::render (renderer, 1024, 8, 0.5f).getSample (6, 1000), 0.5f);
            expectEquals ((int) captured().size(), 1024);

            // The guitar's input: captured, and silent on its DI output
            renderer.setTunerInput (1);
            expectEquals (MBoxTest::render (renderer, 1024, 8, 0.5f).getSample (6, 1000), 0.0f);
            const auto samples = captured();
            expectEquals ((int) samples.size(), 1024);
            expectEquals (samples.back(), 0.5f);

            // Off: back on its output, nothing captured
            renderer.setTunerInput (-1);
            expectEquals (MBoxTest::render (renderer, 1024, 8, 0.5f).getSample (6, 1000), 0.5f);
            expect (captured().empty());

            // An input the device doesn't have is ignored
            renderer.setTunerInput (5);
            expectEquals (MBoxTest::render (renderer, 1024, 8, 0.5f).getSample (6, 1000), 0.5f);
            expect (captured().empty());
        }

        beginTest ("API and TCP: on, off, the input, and tunerChanged events");
        {
            MBoxTest::TemporaryDirectory temp;
            MBoxCoreOptions options;
            options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
            options.m_tcpPort = 0;
            options.m_openAudioDevice = false;
            MBoxCoreAudio core (options);

            juce::Array<juce::var> changes;
            core.addEventListener ([&] (const MBoxEvent& event)
            {
                if (event.m_name == MBoxComAPI::Event::tunerChanged)
                    changes.add (juce::JSON::parse (juce::String (event.m_json)));
            });

            expect (! core.isTunerOn());
            expectEquals (core.getTunerInput(), 1);
            expect (! core.selectTunerInput (2).wasOk());   // off

            expect (core.setTunerOn().wasOk());
            expect (core.isTunerOn());
            expectEquals (core.getAudioEngine()->getRenderer().getTunerInput(), 0);
            expect (core.selectTunerInput (2).wasOk());
            expectEquals (core.getAudioEngine()->getRenderer().getTunerInput(), 1);
            expect (! core.selectTunerInput (3).wasOk());   // the null device has 2 inputs
            expect (! core.selectTunerInput (0).wasOk());
            expectEquals (core.getTunerInput(), 2);

            expect (core.setTunerOff().wasOk());
            expectEquals (core.getAudioEngine()->getRenderer().getTunerInput(), -1);
            expectEquals (core.getTunerInput(), 2);   // kept for the next setTunerOn

            expectEquals (changes.size(), 3);
            expect ((bool) changes[0]["on"]);
            expectEquals ((int) changes[1]["input"], 2);
            expect (! (bool) changes[2]["on"]);

            MBoxServer server (core);
            bool hello = true;
            auto request = [&] (const juce::String& line) { return juce::JSON::parse (server.handleRequestLine (line, hello)); };

            expectEquals ((int) request ("{\"id\":1,\"method\":\"selectTunerInput\",\"params\":{\"input\":1}}")["error"]["code"],
                          (int) MBoxComAPI::rejected);
            const auto on = request ("{\"id\":2,\"method\":\"setTunerOn\"}");
            expect ((bool) on["result"]["on"]);
            expectEquals ((int) on["result"]["input"], 2);
            expectEquals ((int) request ("{\"id\":3,\"method\":\"selectTunerInput\",\"params\":{}}")["error"]["code"],
                          (int) MBoxComAPI::badParameters);
            expectEquals ((int) request ("{\"id\":4,\"method\":\"selectTunerInput\",\"params\":{\"input\":1}}")["result"]["input"], 1);
            expect (! (bool) request ("{\"id\":5,\"method\":\"setTunerOff\"}")["result"]["on"]);
            expect (! core.isTunerOn());
        }
    }

private:
    static std::vector<float> sine (double frequency, int numSamples)
    {
        std::vector<float> samples ((size_t) numSamples);

        for (int i = 0; i < numSamples; ++i)
            samples[(size_t) i] = 0.5f * (float) std::sin (juce::MathConstants<double>::twoPi * frequency * i / 44100.0);

        return samples;
    }
};

static MBoxTunerTests tunerTests;
