#include "MBoxTestUtilities.h"
#include "Audio/MBoxDmxSender.h"
#include "MBoxCoreAudio.h"
#include "Persistence/MBoxStorage.h"

//==============================================================================
// MIDI and DMX tracks: the model, storage, the renderer's MIDI queue (exact frames, chase,
// note release) and DMX evaluation (curves, HTP merge, stop policy), and Art-Net packets
//==============================================================================
class MBoxMidiDmxTests final : public juce::UnitTest
{
public:
    MBoxMidiDmxTests() : juce::UnitTest ("MBoxMidiDmx", "MBox") {}

    void runTest() override
    {
        constexpr int bar = 88200;  // 4/4 at 120 BPM

        beginTest ("MIDI tracks keep short messages sorted, in the order added at a position");
        {
            MBoxMidiTrack midi (1, "Keys");
            expect (midi.addEvent ({ 2, 1, 1, 0 }, juce::MidiMessage::noteOn (1, 60, (std::uint8_t) 100)).wasOk());
            expect (midi.addEvent ({ 1, 1, 1, 0 }, juce::MidiMessage::programChange (1, 5)).wasOk());
            expect (midi.addEvent ({ 1, 1, 1, 0 }, juce::MidiMessage::controllerEvent (1, 7, 90)).wasOk());
            expect (! midi.addEvent ({ 1, 1, 1, 0 }, juce::MidiMessage::createSysExMessage ("ab", 2)).wasOk());
            expect (! midi.addEvent ({ 1, 1, 1, 0 }, juce::MidiMessage::tempoMetaEvent (500000)).wasOk());

            expectEquals ((int) midi.getEvents().size(), 3);
            expect (midi.getEvents()[0].m_message.isProgramChange());
            expect (midi.getEvents()[1].m_message.isController());
            expect (midi.getEvents()[2].m_message.isNoteOn());

            // Replacing in place keeps the order at a position; moving goes after the others
            expect (midi.replaceEvent (0, { 1, 1, 1, 0 }, juce::MidiMessage::programChange (2, 6)).wasOk());
            expectEquals (midi.getEvents()[0].m_message.getChannel(), 2);
            expect (midi.replaceEvent (0, { 2, 1, 1, 0 }, juce::MidiMessage::programChange (2, 6)).wasOk());
            expect (midi.getEvents()[2].m_message.isProgramChange());
            expect (! midi.replaceEvent (5, { 1, 1, 1, 0 }, juce::MidiMessage::programChange (1, 1)).wasOk());
            expect (! midi.replaceEvent (0, { 1, 1, 1, 0 }, juce::MidiMessage::createSysExMessage ("ab", 2)).wasOk());
            expect (midi.removeEvent (2));
            expect (! midi.removeEvent (2));
            expectEquals (midi.removeEventsAt ({ 1, 1, 1, 0 }), 1);
        }

        beginTest ("DMX cues are checked and kept sorted");
        {
            MBoxDMXTrack dmx (1, "Lights");
            expect (dmx.addCue (cue ({ 3, 1, 1, 0 }, { 3, 1, 1, 0 }, 1, 1, 0, 255)).wasOk());
            expect (dmx.addCue (cue ({ 1, 1, 1, 0 }, { 2, 1, 1, 0 }, 1, 2, 0, 255)).wasOk());
            expect (! dmx.addCue (cue ({ 2, 1, 1, 0 }, { 1, 1, 1, 0 }, 1, 1, 0, 255)).wasOk());   // ends before it starts
            expect (! dmx.addCue (cue ({ 1, 1, 1, 0 }, { 1, 1, 1, 0 }, 1, 513, 0, 255)).wasOk());
            expect (! dmx.addCue (cue ({ 1, 1, 1, 0 }, { 1, 1, 1, 0 }, maxDmxUniverses + 1, 1, 0, 255)).wasOk());
            expectEquals (dmx.getCues().front().m_channel, 2);
            expectEquals (dmx.removeCuesAt ({ 3, 1, 1, 0 }, 1, 1), 1);
            expectEquals ((int) dmx.getCues().size(), 1);

            // An invalid replacement leaves the cue as it was
            expect (! dmx.replaceCue (0, cue ({ 4, 1, 1, 0 }, { 3, 1, 1, 0 }, 1, 2, 0, 255)).wasOk());
            expect (! dmx.replaceCue (0, cue ({ 1, 1, 1, 0 }, { 2, 1, 1, 0 }, 1, 0, 0, 255)).wasOk());
            expect (dmx.getCues()[0].m_start == Bar { 1, 1, 1, 0 } && dmx.getCues()[0].m_channel == 2);
            expect (dmx.replaceCue (0, cue ({ 2, 1, 1, 0 }, { 3, 1, 1, 0 }, 1, 9, 0, 255)).wasOk());
            expectEquals (dmx.getCues()[0].m_channel, 9);
            expect (dmx.removeCue (0));
            expect (dmx.getCues().empty());
        }

        beginTest ("MIDI and DMX tracks and the DMX settings are saved and loaded");
        {
            MBoxSong song ("Show");
            auto midi = std::make_unique<MBoxMidiTrack> (0, "Keys");
            midi->setMidiOutput ("Some Synth");
            midi->addEvent ({ 2, 3, 1, 120 }, juce::MidiMessage::pitchWheel (3, 9000));
            midi->addEvent ({ 1, 1, 1, 0 }, juce::MidiMessage::programChange (2, 17));
            song.addTrack (std::move (midi));

            auto dmx = std::make_unique<MBoxDMXTrack> (0, "Lights");
            auto smooth = cue ({ 1, 1, 1, 0 }, { 2, 1, 1, 0 }, 2, 10, 5, 250);
            smooth.m_curve = MBoxDmxCue::Curve::Smooth;
            dmx->addCue (smooth);
            song.addTrack (std::move (dmx));

            const auto tracksJson = MBoxStorage::tracksToJson (song, {});
            MBoxSong loaded ("Show");
            const auto result = MBoxStorage::tracksFromJson (juce::JSON::parse (juce::JSON::toString (tracksJson)), loaded, {});
            expect (result.wasOk(), result.getErrorMessage());
            expectEquals (juce::JSON::toString (MBoxStorage::tracksToJson (loaded, {})), juce::JSON::toString (tracksJson));

            const auto* loadedMidi = dynamic_cast<const MBoxMidiTrack*> (loaded.getTracks()[0].get());
            expect (loadedMidi != nullptr && loadedMidi->getMidiOutput() == "Some Synth");
            expect (loadedMidi != nullptr && loadedMidi->getEvents()[1].m_message.getPitchWheelValue() == 9000);

            MBoxRig rig;
            rig.m_dmx.m_blackoutOnStop = true;
            rig.m_dmx.m_artNetAddress = "2.255.255.255";
            MBoxRig loadedRig;
            expect (MBoxStorage::rigFromJson (juce::JSON::parse (juce::JSON::toString (MBoxStorage::rigToJson (rig))), loadedRig).wasOk());
            expect (loadedRig.m_dmx.m_blackoutOnStop);
            expectEquals (loadedRig.m_dmx.m_artNetAddress, juce::String ("2.255.255.255"));
        }

        beginTest ("MIDI goes out on its exact frame; stop releases the notes; a jump chases the controllers");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto midi = std::make_unique<MBoxMidiTrack> (0, "Keys");
            midi->addEvent ({ 1, 1, 1, 0 }, juce::MidiMessage::programChange (1, 10));
            midi->addEvent ({ 2, 1, 1, 0 }, juce::MidiMessage::controllerEvent (1, 7, 64));
            midi->addEvent ({ 3, 1, 1, 0 }, juce::MidiMessage::noteOn (1, 60, (std::uint8_t) 100));
            midi->addEvent ({ 3, 2, 1, 0 }, juce::MidiMessage::noteOff (1, 60));
            midi->addEvent ({ 4, 1, 1, 0 }, juce::MidiMessage::noteOn (1, 64, (std::uint8_t) 100));
            playlist.getSongInstance ("Song")->addTrack (std::move (midi));

            MBoxRenderer renderer;
            load (renderer, playlist);
            renderer.play();

            // The play: a release, then the program at frame 0 and the controller at bar 2
            MBoxTest::render (renderer, 2 * bar);
            auto sent = drain (renderer);
            expectEquals ((int) sent.size(), 3);
            expectEquals (sent[0].m_port, (int) MBoxRenderer::allNotesOff);
            expectEquals ((int) sent[1].m_bytes[0], 0xc0);
            expectEquals ((int) sent[2].m_bytes[0], 0xb0);

            // Bar 3: the note and its release; then the note of bar 4 on its frame, not one before
            MBoxTest::render (renderer, bar - 1, 8, 0.0f, 2, 1);
            sent = drain (renderer);
            expectEquals ((int) sent.size(), 2);
            MBoxTest::render (renderer, 1, 8, 0.0f, 2, 1);
            expect (drain (renderer).empty());
            MBoxTest::render (renderer, 1, 8, 0.0f, 2, 1);
            sent = drain (renderer);
            expectEquals ((int) sent.size(), 1);

            if (sent.size() == 1)
            {
                expectEquals ((int) sent[0].m_bytes[0], 0x90);
                expectEquals ((int) sent[0].m_bytes[1], 64);
            }

            // A jump to bar 4 beat 2: a release, the program and the controller, no note
            renderer.playFrom (3 * bar + bar / 4);
            MBoxTest::render (renderer, bar / 2);
            sent = drain (renderer);
            expect (std::any_of (sent.begin(), sent.end(), [] (const auto& m) { return m.m_port == MBoxRenderer::allNotesOff; }));
            expect (std::none_of (sent.begin(), sent.end(), [] (const auto& m) { return (m.m_bytes[0] & 0xf0) == 0x90 && m.m_port >= 0; }));
            expectEquals ((int) std::count_if (sent.begin(), sent.end(), [] (const auto& m) { return m.m_bytes[0] == 0xc0 && m.m_bytes[1] == 10; }), 1);
            expectEquals ((int) std::count_if (sent.begin(), sent.end(), [] (const auto& m) { return m.m_bytes[0] == 0xb0 && m.m_bytes[2] == 64; }), 1);

            renderer.stop();
            MBoxTest::render (renderer, 2048);
            sent = drain (renderer);
            expect (! sent.empty() && sent.back().m_port == MBoxRenderer::allNotesOff);
        }

        beginTest ("A chase on a dense track replays from checkpoints: the same messages as a full scan");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto midi = std::make_unique<MBoxMidiTrack> (0, "Dense");

            for (int i = 0; i < 3000; ++i)
            {
                const auto channel = 1 + i % 16;
                const Bar position { 1 + i / 400, 1 + (i / 100) % 4, 1, (i % 100) * 2 };
                juce::MidiMessage message;

                switch (i % 7)
                {
                    case 0:  message = juce::MidiMessage::programChange (channel, i % 128); break;
                    case 5:  message = juce::MidiMessage::pitchWheel (channel, (i * 37) % 16384); break;
                    case 6:  message = juce::MidiMessage::noteOn (channel, 60, (std::uint8_t) 100); break;
                    default: message = juce::MidiMessage::controllerEvent (channel, (i * 13) % 128, i % 128); break;
                }

                expect (midi->addEvent (position, message).wasOk());
            }

            playlist.getSongInstance ("Song")->addTrack (std::move (midi));
            MBoxRenderer renderer;
            load (renderer, playlist);
            const auto& track = renderer.getPublishedPlayer()->m_songs[0]->m_tracks[0];
            expectEquals ((int) track.m_midiCheckpoints.size(), 3000 / MBoxSongPlayer::Track::midiCheckpointInterval + 1);

            // What the full scan of every event before the frame sends, then the events on it
            auto expected = [&] (std::int64_t frame)
            {
                std::array<int, 16> programs, bends;
                std::array<int, 16 * 128> controllers;
                programs.fill (-1);
                bends.fill (-1);
                controllers.fill (-1);
                std::vector<std::vector<int>> out { { MBoxRenderer::allNotesOff } };

                for (const auto& event : track.m_midiEvents)
                {
                    if (event.m_frame >= frame)
                        break;

                    const auto status = event.m_bytes[0] & 0xf0;
                    const auto channel = (size_t) (event.m_bytes[0] & 0x0f);

                    if (status == 0xc0)
                        programs[channel] = event.m_bytes[1];
                    else if (status == 0xb0 && event.m_bytes[1] < 120)
                        controllers[channel * 128 + event.m_bytes[1]] = event.m_bytes[2];
                    else if (status == 0xe0)
                        bends[channel] = event.m_bytes[1] | (event.m_bytes[2] << 7);
                }

                for (size_t channel = 0; channel < 16; ++channel)
                {
                    if (programs[channel] >= 0)
                        out.push_back ({ 0, (int) (0xc0 | channel), programs[channel] });

                    for (size_t controller = 0; controller < 128; ++controller)
                        if (controllers[channel * 128 + controller] >= 0)
                            out.push_back ({ 0, (int) (0xb0 | channel), (int) controller, controllers[channel * 128 + controller] });

                    if (bends[channel] >= 0)
                        out.push_back ({ 0, (int) (0xe0 | channel), bends[channel] & 0x7f, bends[channel] >> 7 });
                }

                for (const auto& event : track.m_midiEvents)
                {
                    if (event.m_frame != frame)
                        continue;

                    std::vector<int> message { 0 };

                    for (int i = 0; i < event.m_size; ++i)
                        message.push_back (event.m_bytes[(size_t) i]);

                    out.push_back (message);
                }

                return out;
            };

            auto asLists = [] (const std::vector<MBoxRenderer::MidiOut>& messages)
            {
                std::vector<std::vector<int>> out;

                for (const auto& m : messages)
                {
                    std::vector<int> message { m.m_port };

                    for (int i = 0; i < m.m_size; ++i)
                        message.push_back (m.m_bytes[(size_t) i]);

                    out.push_back (message);
                }

                return out;
            };

            for (const auto index : { 0, 1, 255, 256, 257, 700, 1500, 2999 })
            {
                const auto frame = track.m_midiEvents[(size_t) index].m_frame + (index % 2);
                renderer.stop();
                MBoxTest::render (renderer, 2048);
                drain (renderer);

                renderer.playFrom (frame);
                MBoxTest::render (renderer, 1, 8, 0.0f, 2, 1);
                expect (asLists (drain (renderer)) == expected (frame), "event " + juce::String (index));
            }

            expectEquals ((int) renderer.getDroppedMidiCount(), 0);
        }

        beginTest ("DMX: curves, the latest cue wins, tracks merge by highest value, evaluated at once after a jump");
        {
            MBoxPlaylist playlist ("P");
            playlist.addSong ("Song");
            auto& song = *playlist.getSongInstance ("Song");

            auto lights = std::make_unique<MBoxDMXTrack> (0, "Lights");
            lights->addCue (cue ({ 1, 1, 1, 0 }, { 2, 1, 1, 0 }, 1, 1, 0, 255));      // linear fade up over bar 1
            auto step = cue ({ 1, 1, 1, 0 }, { 2, 1, 1, 0 }, 1, 2, 10, 200);
            step.m_curve = MBoxDmxCue::Curve::Step;
            lights->addCue (step);
            lights->addCue (cue ({ 3, 1, 1, 0 }, { 3, 1, 1, 0 }, 1, 1, 0, 30));       // a later cue: snaps to 30
            lights->addCue (cue ({ 1, 1, 1, 0 }, { 1, 1, 1, 0 }, 2, 512, 0, 77));
            song.addTrack (std::move (lights));

            auto wash = std::make_unique<MBoxDMXTrack> (0, "Wash");
            wash->addCue (cue ({ 1, 1, 1, 0 }, { 1, 1, 1, 0 }, 1, 1, 0, 50));
            song.addTrack (std::move (wash));

            MBoxRenderer renderer;
            load (renderer, playlist);
            MBoxRenderer::DmxFrame frame;

            auto valuesAt = [&] (std::int64_t position)
            {
                renderer.playFrom (position);
                MBoxTest::render (renderer, 1, 8, 0.0f, 2, 1);
                expect (renderer.takeDmxFrame (frame));
                return std::array<int, 3> { frame.m_values[0], frame.m_values[1], frame.m_values[(size_t) dmxChannelsPerUniverse + 511] };
            };

            expect (valuesAt (bar / 2) == std::array<int, 3> { 128, 10, 77 });   // halfway: 127.5, rounded up
            expectEquals (frame.m_universes, 2);
            expect (valuesAt (bar / 8) == std::array<int, 3> { 50, 10, 77 });    // the wash is higher early in the fade
            expect (valuesAt (bar + 10) == std::array<int, 3> { 255, 200, 77 });
            expect (valuesAt (2 * bar + 10) == std::array<int, 3> { 50, 200, 77 });  // 30 from the later cue, 50 from the wash

            // While playing: about dmxRefreshRate frames per second
            MBoxTest::render (renderer, 44100);
            int published = 0;
            while (renderer.takeDmxFrame (frame)) ++published;
            expectEquals (published, 1);   // the reader only sees the latest

            // Stopped: holds by default (nothing new), black out when set
            renderer.stop();
            MBoxTest::render (renderer, 4096);
            renderer.takeDmxFrame (frame);
            MBoxTest::render (renderer, 4096);
            expect (! renderer.takeDmxFrame (frame));

            renderer.setDmxBlackoutOnStop (true);
            renderer.playFrom (bar + 10);
            MBoxTest::render (renderer, 4096);
            renderer.stop();
            MBoxTest::render (renderer, 4096);
            expect (renderer.takeDmxFrame (frame));
            expect (std::all_of (frame.m_values.begin(), frame.m_values.end(), [] (auto v) { return v == 0; }));
        }

        beginTest ("Art-Net: an ArtDmx packet per universe, over UDP");
        {
            std::array<std::uint8_t, dmxChannelsPerUniverse> values {};
            values[0] = 255;
            values[511] = 7;
            const auto packet = MBoxArtNetOutput::makePacket (3, values.data(), 9);
            const auto* bytes = static_cast<const std::uint8_t*> (packet.getData());
            expectEquals ((int) packet.getSize(), 18 + dmxChannelsPerUniverse);
            expectEquals (juce::String ((const char*) bytes), juce::String ("Art-Net"));
            expectEquals ((int) bytes[8] | (bytes[9] << 8), 0x5000);
            expectEquals ((int) bytes[11], 14);
            expectEquals ((int) bytes[12], 9);
            expectEquals ((int) bytes[14], 2);   // universe 3 is port-address 2
            expectEquals (((int) bytes[16] << 8) | bytes[17], 512);
            expectEquals ((int) bytes[18], 255);
            expectEquals ((int) bytes[18 + 511], 7);

            juce::DatagramSocket receiver;
            expect (receiver.bindToPort (0, "127.0.0.1"));
            MBoxArtNetOutput output ("127.0.0.1", receiver.getBoundPort());
            output.send (1, values.data());
            expectEquals (receiver.waitUntilReady (true, 2000), 1);
            std::array<std::uint8_t, 600> received {};
            expectEquals (receiver.read (received.data(), (int) received.size(), false), 18 + dmxChannelsPerUniverse);
            expectEquals ((int) received[14], 0);
            expectEquals ((int) received[18], 255);
        }

        beginTest ("The library sends the lighting state and lists the MIDI outputs");
        {
            MBoxTest::TemporaryDirectory temp;
            MBoxCoreOptions options;
            options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
            options.m_tcpPort = 0;
            options.m_openAudioDevice = false;
            MBoxCoreAudio core (options);

            expect (core.getDmxUniverse (0).empty());
            expectEquals ((int) core.getDmxUniverse (1).size(), dmxChannelsPerUniverse);
            core.getMidiOutputNames();

            expect (core.addPlaylist ("Show").wasOk());
            expect (core.addSong ("Show", "Song").wasOk());
            auto dmx = std::make_unique<MBoxDMXTrack> (0, "Lights");
            dmx->addCue (cue ({ 1, 1, 1, 0 }, { 1, 1, 1, 0 }, 1, 4, 0, 99));
            expect (core.getSongInstance ("Show", "Song")->addTrack (std::move (dmx)).wasOk());
            auto midi = std::make_unique<MBoxMidiTrack> (0, "Keys");
            midi->setMidiOutput ("No such device");
            expect (core.getSongInstance ("Show", "Song")->addTrack (std::move (midi)).wasOk());
            expect (core.songChanged ("Show", "Song").wasOk());

            expect (core.selectSong ("Show", "Song").wasOk());
            expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "Song"; }));
            expect (core.playFrom ("1.2.1.0").wasOk());
            expect (MBoxTest::waitUntil ([&] { return core.getDmxUniverse (1)[3] == 99; }, 3000));
            expect (core.stop().wasOk());
        }
    }

private:
    static MBoxDmxCue cue (const Bar& start, const Bar& end, int universe, int channel, int from, int to)
    {
        MBoxDmxCue c;
        c.m_start = start;
        c.m_end = end;
        c.m_universe = universe;
        c.m_channel = channel;
        c.m_startValue = (std::uint8_t) from;
        c.m_endValue = (std::uint8_t) to;
        return c;
    }

    static std::vector<MBoxRenderer::MidiOut> drain (MBoxRenderer& renderer)
    {
        std::vector<MBoxRenderer::MidiOut> messages;
        renderer.drainMidi ([&] (const MBoxRenderer::MidiOut& m) { messages.push_back (m); });
        return messages;
    }

    void load (MBoxRenderer& renderer, const MBoxPlaylist& playlist)
    {
        const auto banks = createDefaultBanks();
        const MBoxRig rig;
        const MBoxPlayerBuildContext context { m_clips, nullptr, banks, rig, 44100.0, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
        juce::String error;
        auto player = buildPlaylistPlayer (playlist, context, error);
        expect (player != nullptr, error);
        renderer.publish (std::move (player));
        MBoxTest::render (renderer, 1);
        renderer.collectGarbage();
    }

    MBoxAudioClipCache m_clips;
};

static MBoxMidiDmxTests midiDmxTests;
