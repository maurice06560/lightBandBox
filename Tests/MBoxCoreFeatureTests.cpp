#include "MBoxTestUtilities.h"
#include "TCPServer/MBoxServer.h"
#include "Audio/MBoxAudioEngine.h"
#include "Plugins/MBoxPluginHost.h"

#include <thread>

//==============================================================================
// The API added for the UI (UIPortPlan step 4), through MBoxCoreAudio with the null device:
// channel names, the click per mix, playlist copies, playFrom, meters, effectChanged, and
// their TCP methods
//==============================================================================
class MBoxCoreFeatureTests final : public juce::UnitTest
{
public:
    MBoxCoreFeatureTests() : juce::UnitTest ("MBoxCoreFeatures", "MBox") {}

    void runTest() override
    {
        MBoxTest::TemporaryDirectory temp;
        MBoxCoreOptions options;
        options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
        options.m_tcpPort = 0;
        options.m_openAudioDevice = false;

        {
            MBoxCoreAudio core (options);

            beginTest ("The device reports its channel counts and names");
            {
                expect (core.getInitialisationResult().wasOk(), core.getInitialisationResult().m_message);
                const auto device = core.getCurrentDevice();
                expectEquals (device.m_numInputs, 2);
                expectEquals (device.m_numOutputs, numberOfMixBus * 2);
                expectEquals (juce::String (device.m_outputNames[1]), juce::String ("Output 2"));
            }

            beginTest ("The click can be switched off per mix bus");
            {
                expect (core.setMetronomeInMix (2, false).wasOk());
                expect (! core.getRig()->m_mixBuses[1].isClickOn());
                expect (core.getRig()->m_mixBuses[0].isClickOn());
                expect (! core.setMetronomeInMix (3, false).wasOk());
            }

            beginTest ("A playlist copy is independent, files included");
            {
                expect (core.addPlaylist ("Set").wasOk());
                expect (core.addSong ("Set", "First").wasOk());
                auto* song = core.getSongInstance ("Set", "First");
                int trackId = 0;
                expect (song->addTrack (std::make_unique<MBoxAudioTrack> (0, "Backing"), &trackId).wasOk());
                song->setMetronomeState (MetronomeState::On);

                const auto source = temp.m_directory.getChildFile ("source.wav");
                expect (MBoxTest::writeWav (source, 4 * 44100, [] (auto) { return std::pair { 0.25f, 0.25f }; }).wasOk());
                expect (core.importAudioFile ("Set", "First", trackId, source.getFullPathName().toStdString()).wasOk());

                expect (core.copyPlaylist ("Set", "Set copy").wasOk());
                expect (core.getPlaylistNames() == std::vector<std::string> { "Set", "Set copy" });
                expect (! core.copyPlaylist ("Set", "set COPY").wasOk());
                expect (! core.copyPlaylist ("Missing", "Other").wasOk());

                auto* copied = dynamic_cast<MBoxAudioTrack*> (core.getSongInstance ("Set copy", "First")->getTrack (trackId));
                auto* original = dynamic_cast<MBoxAudioTrack*> (core.getSongInstance ("Set", "First")->getTrack (trackId));
                expect (copied != nullptr && original != nullptr);
                expect (copied->getFilename().existsAsFile());
                expect (copied->getFilename().getFullPathName().contains ("Set copy"));
                expect (original->getFilename().getFullPathName().contains ("/Set/"));

                // Changing the copy leaves the original alone
                copied->setName ("Changed");
                expectEquals (original->getName(), juce::String ("Backing"));
            }

            beginTest ("playFrom plays from a position; meters move while playing");
            {
                expect (! core.playFrom ("2.1.1.0").wasOk());   // nothing loaded yet
                expect (core.selectSong ("Set", "First").wasOk());
                expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "First"; }));

                expect (! core.playFrom ("nonsense").wasOk());
                expect (! core.playFrom ("1.9.1.0").wasOk());
                expect (core.playFrom ("1.2.1.0").wasOk());
                expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "playing"; }));

                // The null device renders in real time: give it a few blocks
                const auto trackId = core.getSongInstance ("Set", "First")->getTracks().front()->getId();
                float trackPeak = 0.0f, masterPeak = 0.0f;
                expect (MBoxTest::waitUntil ([&]
                {
                    trackPeak = juce::jmax (trackPeak, core.takeTrackPeak (1, trackId));
                    masterPeak = juce::jmax (masterPeak, core.takeMasterPeak (1));
                    return trackPeak > 0.2f && masterPeak > 0.2f;
                }, 3000));
                expectWithinAbsoluteError (trackPeak, 0.25f, 0.01f);
                expectEquals (core.takeTrackPeak (1, 999), 0.0f);
                expectEquals (core.takeTrackPeak (9, trackId), 0.0f);
                expectEquals (core.takeInputPeak (0), 0.0f);      // inputs are 1-based
                expectEquals (core.takeInputPeak (1000), 0.0f);

                expect (core.stop().wasOk());
                expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "stopped"; }));
            }

            beginTest ("Each song plays its own metronome state when switching songs in a playlist");
            {
                expect (core.addPlaylist ("Clicks").wasOk());
                expect (core.addSong ("Clicks", "A").wasOk());
                expect (core.addSong ("Clicks", "B").wasOk());
                core.getSongInstance ("Clicks", "A")->setMetronomeState (MetronomeState::On);
                expect (core.metronomeChanged ("Clicks", "A").wasOk());

                // The click's peak over a while of playback from the left locator of a song
                const auto playAndMeasure = [&] (const std::string& song)
                {
                    expect (core.selectSong ("Clicks", song).wasOk());
                    expect (MBoxTest::waitUntil ([&]
                    {
                        const auto info = core.getTransportInfo();
                        return ! info.m_loading && info.m_song == song && info.m_state == "stopped";
                    }));
                    expect (core.playFrom ("1.1.1.0").wasOk());
                    expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "playing"; }));
                    core.takeMetronomePeak (1);

                    float peak = 0.0f;
                    MBoxTest::waitUntil ([&] { peak = juce::jmax (peak, core.takeMetronomePeak (1)); return false; }, 1200);
                    return peak;
                };

                expectGreaterThan (playAndMeasure ("A"), 0.0f, "A is On");
                expectEquals (playAndMeasure ("B"), 0.0f, "B is Off");
                expectGreaterThan (playAndMeasure ("A"), 0.0f, "A is On again");

                // Toggled live on B, then back Off
                core.getSongInstance ("Clicks", "B")->setMetronomeState (MetronomeState::On);
                expect (core.metronomeChanged ("Clicks", "B").wasOk());
                core.getSongInstance ("Clicks", "B")->setMetronomeState (MetronomeState::Off);
                expect (core.metronomeChanged ("Clicks", "B").wasOk());
                expectEquals (playAndMeasure ("B"), 0.0f, "B is Off after toggling");

                // Switched off on A while it plays, then A again
                expectGreaterThan (playAndMeasure ("A"), 0.0f);
                core.getSongInstance ("Clicks", "A")->setMetronomeState (MetronomeState::Off);
                expect (core.metronomeChanged ("Clicks", "A").wasOk());
                expectEquals (playAndMeasure ("B"), 0.0f, "B still Off");
                expectEquals (playAndMeasure ("A"), 0.0f, "A now Off");

                // Another playlist with the same song names: loading it keeps its own states,
                // not those of the playlist loaded before
                expect (core.addPlaylist ("Clicks 2").wasOk());
                expect (core.addSong ("Clicks 2", "A").wasOk());
                core.getSongInstance ("Clicks 2", "A")->setMetronomeState (MetronomeState::On);
                expect (core.metronomeChanged ("Clicks 2", "A").wasOk());
                expect (core.selectSong ("Clicks 2", "A").wasOk());
                expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_playlist == "Clicks 2"; }));
                expect (core.playFrom ("1.1.1.0").wasOk());
                expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "playing"; }));
                float peak = 0.0f;
                MBoxTest::waitUntil ([&] { peak = juce::jmax (peak, core.takeMetronomePeak (1)); return false; }, 1200);
                expectGreaterThan (peak, 0.0f, "A of Clicks 2 is On");

                expect (core.stop().wasOk());
                expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "stopped"; }));
            }

            beginTest ("effectChanged: needs an existing effect, then marks it for saving");
            {
                MBoxEffectTarget slot;
                slot.m_bank = 1;
                slot.m_slot = 1;
                expect (! core.effectChanged (slot, 0).wasOk());
                expect (core.getRunningPlugins (slot, 0).empty());

                MBoxEffect effect;
                effect.m_name = "Some plugin";
                effect.m_state.append ("abc", 3);
                core.getBanks()[0].m_bankSlots[0].m_effectChain.push_back (effect);
                expect (core.effectChanged (slot, 0).wasOk());
                expect (core.save().wasOk());
            }

            beginTest ("TCP: playFrom and setMetronomeInMix");
            {
                MBoxServer server (core);
                bool hello = true;
                auto request = [&] (const juce::String& line) { return juce::JSON::parse (server.handleRequestLine (line, hello)); };

                expectEquals ((int) request ("{\"id\":1,\"method\":\"setMetronomeInMix\",\"params\":{\"bus\":2}}")["error"]["code"],
                              (int) MBoxComAPI::badParameters);
                expect (request ("{\"id\":2,\"method\":\"setMetronomeInMix\",\"params\":{\"bus\":2,\"on\":true}}").hasProperty ("result"));
                expect (core.getRig()->m_mixBuses[1].isClickOn());
                expect (request ("{\"id\":3,\"method\":\"setMetronomeInMix\",\"params\":{\"bus\":1,\"on\":false}}").hasProperty ("result"));
                expect (request ("{\"id\":6,\"method\":\"setMetronomeInMix\",\"params\":{\"bus\":3,\"on\":false}}")["error"].isObject());

                expectEquals ((int) request ("{\"id\":4,\"method\":\"playFrom\",\"params\":{}}")["error"]["code"], (int) MBoxComAPI::badParameters);
                expect (request ("{\"id\":5,\"method\":\"playFrom\",\"params\":{\"position\":\"1.3.1.0\"}}").hasProperty ("result"));
                expect (core.stop().wasOk());
            }

            beginTest ("Players: an input or DI switch is live in every song, a new player keeps the running strips");
            {
                expect (core.addPlaylist ("Band").wasOk());
                expect (core.addSong ("Band", "One").wasOk());
                expect (core.addSong ("Band", "Two").wasOk());

                // Added in song One: song Two gets it too
                auto* one = core.getSongInstance ("Band", "One");
                auto guitar = std::make_unique<MBoxPhysicalTrack> (0, "Guitar");
                guitar->setPhysicalInput (1);
                int guitarTrack = 0;
                expect (one->addTrack (std::move (guitar), &guitarTrack).wasOk());
                expect (core.songChanged ("Band", "One").wasOk());
                auto* two = dynamic_cast<MBoxPhysicalTrack*> (core.getSongInstance ("Band", "Two")->findTrack ("Guitar"));
                expect (two != nullptr);

                expect (core.selectSong ("Band", "One").wasOk());
                expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "One"; }));
                auto& renderer = core.getAudioEngine()->getRenderer();
                auto* loaded = renderer.getPublishedPlayer();
                expect (loaded != nullptr);
                expectEquals ((int) loaded->m_strips.size(), 1);
                auto strip = loaded->m_strips.begin()->second;

                // Switched live: the same player stays published
                expect (core.setTrackInput (guitarTrack, 2).wasOk());
                expect (core.setTrackDIOutput (guitarTrack, 7).wasOk());
                expect (! core.setTrackInput (guitarTrack, 0).wasOk());
                expect (! core.setTrackInput (999, 1).wasOk());
                expectEquals (strip->m_input.load(), 1);
                expectEquals (strip->m_diOutput.load(), 6);
                expectEquals (two->getPhysicalInput(), 1);
                expectEquals (two->getDIOutput(), 6);
                juce::MessageManager::getInstance()->runDispatchLoopUntil (200);
                expect (renderer.getPublishedPlayer() == loaded);
                expect (! core.getTransportInfo().m_loading);

                const auto mix = juce::JSON::parse (core.getMixJson (1));
                expectEquals ((int) mix[0]["input"], 2);
                expectEquals ((int) mix[0]["diOutput"], 7);

                // Over TCP too
                MBoxServer server (core);
                bool hello = true;
                auto request = [&] (const juce::String& line) { return juce::JSON::parse (server.handleRequestLine (line, hello)); };
                expect (request ("{\"id\":7,\"method\":\"setTrackInput\",\"params\":{\"track\":" + juce::String (guitarTrack) + ",\"input\":1}}").hasProperty ("result"));
                expect (request ("{\"id\":8,\"method\":\"setTrackDIOutput\",\"params\":{\"track\":" + juce::String (guitarTrack) + ",\"output\":0}}").hasProperty ("result"));
                expectEquals (strip->m_input.load(), 0);
                expectEquals (strip->m_diOutput.load(), -1);

                // A new player: every song is rebuilt on the running player, keeping its strip
                expect (core.getSongInstance ("Band", "Two")->addTrack (std::make_unique<MBoxPhysicalTrack> (0, "Bass")).wasOk());
                expect (core.songChanged ("Band", "Two").wasOk());
                expect (one->findTrack ("Bass") != nullptr);
                expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && renderer.getPublishedPlayer() != loaded; }));
                auto* rebuilt = renderer.getPublishedPlayer();
                expectEquals ((int) rebuilt->m_strips.size(), 2);
                expect (rebuilt->m_strips.count (strip->m_playerId) == 1 && rebuilt->m_strips.at (strip->m_playerId) == strip);

                // The same name as another song's track can't be a player
                expect (one->addTrack (std::make_unique<MBoxAudioTrack> (0, "Loop")).wasOk());
                expect (core.songChanged ("Band", "One").wasOk());
                expect (core.getSongInstance ("Band", "Two")->addTrack (std::make_unique<MBoxPhysicalTrack> (0, "loop")).wasOk());
                expect (! core.songChanged ("Band", "Two").wasOk());
                expect (core.getSongInstance ("Band", "Two")->findTrack ("loop") == nullptr);
                expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading; }));
            }

            beginTest ("Removing the selected song selects one that stays");
            {
                expect (core.addPlaylist ("Order").wasOk());

                for (const auto* name : { "A", "B", "C" })
                    expect (core.addSong ("Order", name).wasOk());

                expect (core.selectSong ("Order", "A").wasOk());
                expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "A"; }));

                // The first song: the next one is selected at once, before the rebuild
                expect (core.removeSong ("Order", "A").wasOk());
                expect (core.setMetronomeState ("on").wasOk());
                expect (core.getSongInstance ("Order", "B")->getMetronomeState() == MetronomeState::On);
                expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "B"; }));

                // The last song: the previous one
                expect (core.selectSong ("Order", "C").wasOk());
                expect (core.removeSong ("Order", "C").wasOk());
                expect (core.setMetronomeState ("fourCountdownOnly").wasOk());
                expect (core.getSongInstance ("Order", "B")->getMetronomeState() == MetronomeState::FourCountdownOnly);
                expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "B"; }));

                // The only song: none
                expect (core.removeSong ("Order", "B").wasOk());
                expect (! core.setMetronomeState ("on").wasOk());
                expect (core.removePlaylist ("Order").wasOk());
            }

            beginTest ("A lost device: the null device runs, deviceLost is emitted, device calls stay coherent");
            {
                std::vector<MBoxEvent> events;
                const auto listener = core.addEventListener ([&] (const MBoxEvent& event) { events.push_back (event); });
                auto& engine = *core.getAudioEngine();
                expect (! engine.isDeviceLost());

                engine.handleDeviceLost ("Test: unplugged");
                expect (engine.isDeviceLost());
                expect (engine.isRunningWithoutDevice());

                const auto lost = std::find_if (events.begin(), events.end(), [] (const auto& e) { return e.m_name == MBoxComAPI::Event::deviceLost; });
                expect (lost != events.end());
                if (lost != events.end())
                    expectEquals (juce::JSON::parse (lost->m_json)["message"].toString(), juce::String ("Test: unplugged"));

                const auto device = core.getCurrentDevice();
                expectEquals (device.m_numInputs, 2);
                expectEquals (device.m_numOutputs, numberOfMixBus * 2);
                expectEquals (device.m_sampleRate, supportedSampleRate);
                expect (device.m_outputDevice.empty());
                expectEquals (core.getLatency().m_deviceInput, 0);
                expectEquals (core.getLatency().m_deviceOutput, 0);
                expect (core.getAvailableBufferSizes().empty());

                // Changes that fail never leave the engine without audio
                expect (! core.setBufferSize (64).wasOk());
                expect (! core.setAudioDevice ("No such device type", "", "").wasOk());
                expect (engine.isRunningWithoutDevice());

                // The transport still moves (the null device consumes its commands)
                expect (core.selectSong ("Set", "First").wasOk());
                expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "First"; }));
                expect (core.play().wasOk());
                expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "playing"; }));
                expect (core.stop().wasOk());
                expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "stopped"; }));

                core.removeEventListener (listener);
            }

            beginTest ("The API refuses calls from another thread, except the documented ones");
            {
                MBoxResult result;
                float peak = -1.0f;
                std::thread other ([&]
                {
                    result = core.addPlaylist ("From another thread");
                    peak = core.takeMasterPeak (1);
                });
                other.join();

                expect (! result.wasOk());
                expect (juce::String (result.m_message).contains ("thread that created MBoxCoreAudio"), result.m_message);
                expect (peak >= 0.0f);
                const auto names = core.getPlaylistNames();
                expect (std::find (names.begin(), names.end(), "From another thread") == names.end());
            }

            beginTest ("A loader waiting for plugins gives up when its build is cancelled");
            {
                MBoxEffect effect;
                effect.m_name = "Not installed";
                effect.m_format = "VST3";
                std::atomic<bool> cancel { false };
                std::unique_ptr<MBoxEffectChain> chain;
                juce::String error;
                auto* host = core.getPluginHost();

                std::thread loader ([&]
                {
                    chain = host->createChainFromLoaderThread ({ effect }, 2, supportedSampleRate, 512, error,
                                                               [&] { return cancel.load(); });
                });

                // This thread doesn't serve messages meanwhile, as when it's in MBoxCoreAudio's destructor
                juce::Thread::sleep (100);
                cancel = true;
                const auto start = juce::Time::getMillisecondCounterHiRes();
                loader.join();
                expectLessThan (juce::Time::getMillisecondCounterHiRes() - start, 1000.0);
                expect (chain == nullptr);
                expectEquals (error, juce::String ("Cancelled"));

                // The abandoned job runs now and creates nothing
                juce::MessageManager::getInstance()->runDispatchLoopUntil (50);
            }
        }

        beginTest ("The click per mix and edited effect states are saved");
        {
            MBoxCoreAudio core (options);
            expect (core.getInitialisationResult().wasOk(), core.getInitialisationResult().m_message);
            expect (core.getRig()->m_mixBuses[1].isClickOn());
            expect (! core.getRig()->m_mixBuses[0].isClickOn());
            expectEquals ((int) core.getBanks()[0].m_bankSlots[0].m_effectChain.front().m_state.getSize(), 3);
            expect (core.getPlaylistNames() == std::vector<std::string> { "Set", "Set copy", "Clicks", "Clicks 2", "Band" });

            // The players come back from the songs' physical tracks
            for (const auto* songName : { "One", "Two" })
            {
                auto* song = core.getSongInstance ("Band", songName);
                auto* guitar = dynamic_cast<MBoxPhysicalTrack*> (song->findTrack ("Guitar"));
                expect (guitar != nullptr && guitar->getPlayerId() != 0);
                expectEquals (guitar->getPhysicalInput(), 0);
                expect (song->findTrack ("Bass") != nullptr);
            }
        }

        beginTest ("Destroying the library while a playlist waits for its plugins is quick");
        {
            MBoxTest::TemporaryDirectory loadTemp;
            auto loadOptions = options;
            loadOptions.m_dataDirectory = loadTemp.m_directory.getFullPathName().toStdString();
            auto core = std::make_unique<MBoxCoreAudio> (loadOptions);
            expect (core->getInitialisationResult().wasOk(), core->getInitialisationResult().m_message);

            expect (core->addPlaylist ("Load").wasOk());
            expect (core->addSong ("Load", "Song").wasOk());
            MBoxEffect effect;
            effect.m_name = "Not installed";
            effect.m_format = "VST3";
            core->getRig()->m_mixBuses[0].getMasterEffectChain().push_back (effect);

            // The loader asks this thread to create the plugin, and this thread doesn't answer
            expect (core->selectSong ("Load", "Song").wasOk());
            juce::Thread::sleep (300);
            expect (core->getTransportInfo().m_loading);

            const auto start = juce::Time::getMillisecondCounterHiRes();
            core.reset();
            expectLessThan (juce::Time::getMillisecondCounterHiRes() - start, 5000.0);
        }
    }
};

static MBoxCoreFeatureTests coreFeatureTests;
