#include "MBoxTestUtilities.h"
#include "Model/MBoxPlaylist.h"

//==============================================================================
// The model's rules: names, track limits and ids, mixes, signature clamping, locators
//==============================================================================
class MBoxModelTests final : public juce::UnitTest
{
public:
    MBoxModelTests() : juce::UnitTest ("MBoxModel", "MBox") {}

    void runTest() override
    {
        beginTest ("Names must be valid folder names");
        {
            expect (validateItemName ("Set list 1").wasOk());
            expect (validateItemName ("").failed());
            expect (validateItemName (" padded").failed());
            expect (validateItemName ("ends with dot.").failed());
            expect (validateItemName ("a/b").failed());
            expect (validateItemName ("what?").failed());
            expect (validateItemName ("CON").failed());
            expect (validateItemName ("con.txt").failed());
            expect (validateItemName (juce::String::repeatedString ("x", 65)).failed());
        }

        beginTest ("Playlist: unique song names ignoring case, moves, renames");
        {
            MBoxPlaylist playlist ("Live");
            expect (playlist.addSong ("Intro").wasOk());
            expect (playlist.addSong ("Outro").wasOk());
            expect (playlist.addSong ("intro").failed());
            expect (playlist.moveSong ("Outro", 0).wasOk());
            expectEquals (playlist.getSongNames().joinIntoString (","), juce::String ("Outro,Intro"));
            expect (playlist.moveSong ("Outro", 2).failed());
            expect (playlist.renameSong ("Intro", "Outro").failed());
            expect (playlist.renameSong ("Intro", "INTRO").wasOk());  // case only
            expect (playlist.getSongInstance ("intro") != nullptr);
            expect (playlist.removeSong ("Nope").failed());
        }

        beginTest ("Tracks: ids, the 16-track limit and one mix per bus");
        {
            MBoxSong song ("Song");
            int id = 0;

            for (int i = 0; i < maxNumberOfTrackPerSong; ++i)
                expect (song.addTrack (std::make_unique<MBoxInfoTrack> (0, "Info " + juce::String (i + 1)), &id).wasOk());

            expectEquals (id, maxNumberOfTrackPerSong);
            expect (song.addTrack (std::make_unique<MBoxInfoTrack> (0, "One too many")).failed());

            for (int bus = 1; bus <= numberOfMixBus; ++bus)
                expectEquals ((int) song.getMix (bus).size(), maxNumberOfTrackPerSong);

            expect (song.removeTrack (3).wasOk());
            expect (song.getTrackMix (1, 3) == nullptr);
            expectEquals ((int) song.getMix (2).size(), maxNumberOfTrackPerSong - 1);

            // Ids are never reused while a higher one exists
            expect (song.addTrack (std::make_unique<MBoxInfoTrack> (0, "New"), &id).wasOk());
            expectEquals (id, maxNumberOfTrackPerSong + 1);
        }

        beginTest ("Grids: bar 1 entries are required, signatures only at bar starts");
        {
            MBoxSong song ("Song");
            expect (song.removeTempo (Bar {}).failed());
            expect (song.removeSignature (Bar {}).failed());
            expect (song.addTempo ({ { 5, 1, 1, 0 }, 10 }).failed());
            expect (song.addTempo ({ { 5, 2, 3, 100 }, 140 }).wasOk());
            expect (song.addSignature ({ { 5, 2, 1, 0 }, { 3, 4 } }).failed());
            expect (song.addSignature ({ { 5, 1, 1, 0 }, { 5, 3 } }).failed());
            expect (song.addSignature ({ { 9, 1, 1, 0 }, { 6, 8 } }).wasOk());
            expectEquals ((int) song.getSignatureGrid().size(), 2);
        }

        beginTest ("A signature change clamps positions that no longer exist");
        {
            MBoxSong song ("Song");
            int infoId = 0;
            song.addTrack (std::make_unique<MBoxInfoTrack> (0, "Cues"), &infoId);
            dynamic_cast<MBoxInfoTrack*> (song.getTrack (infoId))->addInfoClick ({ 3, 4, 1, 0 });
            expect (song.addTempo ({ { 3, 4, 2, 0 }, 90 }).wasOk());

            expect (song.addSignature ({ { 3, 1, 1, 0 }, { 3, 4 } }).wasOk());

            const auto& clicks = dynamic_cast<MBoxInfoTrack*> (song.getTrack (infoId))->getInfoClicks();
            expect (clicks.front() == Bar { 3, 3, 1, 0 });
            expect (song.getTempoGrid().back().first == Bar { 3, 3, 2, 0 });
        }

        beginTest ("Locators");
        {
            MBoxSong song ("Song");
            expect (song.getRightLocator() == Bar { defaultTotalBar, 1, 1, 0 });
            expect (song.setLeftLocator ({ 40, 1, 1, 0 }).failed());
            expect (song.setLeftLocator ({ 2, 5, 1, 0 }).failed());
            expect (song.setLeftLocator ({ 2, 1, 1, 0 }).wasOk());
            expect (song.setRightLocator ({ 2, 1, 1, 0 }).failed());
            expect (song.setRightLocator ({ 50, 1, 1, 0 }).wasOk());
            expectEquals (song.getTotalBar(), 50);
            song.setEndSongDelay (99);
            expectEquals (song.getEndSongDelay(), maxEndSongDelaySeconds);
        }

        beginTest ("The right locator follows the end of the WAVs, never moving earlier");
        {
            MBoxTest::TemporaryDirectory temp;
            const auto wav = temp.m_directory.getChildFile ("four-seconds.wav");
            expect (MBoxTest::writeWav (wav, 4 * 44100, [] (auto) { return std::pair { 0.1f, 0.1f }; }).wasOk());

            MBoxSong song ("Song");
            int id = 0;
            song.addTrack (std::make_unique<MBoxAudioTrack> (0, "Backing"), &id);
            expect (song.setAudioStart (id, { 31, 1, 1, 0 }).wasOk());
            expect (song.setAudioFile (id, wav).wasOk());

            // 4 s at 120 BPM in 4/4 is 2 bars
            expect (song.getRightLocator() == Bar { 33, 1, 1, 0 }, song.getRightLocator().toString());
            expectEquals (song.getTotalBar(), 33);

            // Twice as fast: the WAV now spans 4 bars
            expect (song.addTempo ({ Bar {}, 240 }).wasOk());
            expect (song.getRightLocator() == Bar { 35, 1, 1, 0 }, song.getRightLocator().toString());

            // Slower again: the locator stays
            expect (song.addTempo ({ Bar {}, 120 }).wasOk());
            expect (song.getRightLocator() == Bar { 35, 1, 1, 0 });
        }

        beginTest ("Only 44100 Hz, 16-bit stereo WAVs are accepted");
        {
            MBoxTest::TemporaryDirectory temp;
            auto silence = [] (auto) { return std::pair { 0.0f, 0.0f }; };
            const auto at48k = temp.m_directory.getChildFile ("48k.wav");
            const auto in24bits = temp.m_directory.getChildFile ("24.wav");
            const auto inMono = temp.m_directory.getChildFile ("mono.wav");
            MBoxTest::writeWav (at48k, 100, silence, 48000.0);
            MBoxTest::writeWav (in24bits, 100, silence, 44100.0, 24);
            MBoxTest::writeWav (inMono, 100, silence, 44100.0, 16, 1);

            std::int64_t length = 0;
            expect (readSupportedWavLength (at48k, length).failed());
            expect (readSupportedWavLength (in24bits, length).failed());
            expect (readSupportedWavLength (inMono, length).failed());
            expect (readSupportedWavLength (temp.m_directory.getChildFile ("missing.wav"), length).failed());
        }

        beginTest ("Slot automation: the first slot applies before the first change");
        {
            MBoxPhysicalTrack track (1, "Guitar");
            expect (! track.getSlotAt (Bar {}).has_value());
            track.setBankSlotChange ({ 9, 1, 1, 0 }, { 2, 3 });
            track.setBankSlotChange ({ 5, 1, 1, 0 }, { 1, 1 });
            expect (*track.getSlotAt ({ 1, 1, 1, 0 }) == MBoxSlotRef { 1, 1 });
            expect (*track.getSlotAt ({ 8, 4, 4, 239 }) == MBoxSlotRef { 1, 1 });
            expect (*track.getSlotAt ({ 9, 1, 1, 0 }) == MBoxSlotRef { 2, 3 });
            track.setBankSlotChange ({ 9, 1, 1, 0 }, { 4, 4 });
            expectEquals ((int) track.getBankSlotChanges().size(), 2);
        }

        beginTest ("Copies are deep");
        {
            MBoxPlaylist playlist ("Live");
            playlist.addSong ("A");
            playlist.getSongInstance ("A")->addTrack (std::make_unique<MBoxPhysicalTrack> (0, "Guitar"));

            const MBoxPlaylist copy (playlist);
            playlist.getSongInstance ("A")->getTrack (1)->setName ("Changed");
            expectEquals (copy.getSongInstance ("A")->getTrack (1)->getName(), juce::String ("Guitar"));
        }

        beginTest ("Track names are unique within a song, ignoring case");
        {
            MBoxSong song ("Song");
            int bassId = 0, keysId = 0;
            expect (song.addTrack (std::make_unique<MBoxAudioTrack> (0, "Bass"), &bassId).wasOk());
            expect (song.addTrack (std::make_unique<MBoxAudioTrack> (0, "bass")).failed());
            expect (song.addTrack (std::make_unique<MBoxAudioTrack> (0, " ")).failed());
            expect (song.addTrack (std::make_unique<MBoxAudioTrack> (0, "Keys"), &keysId).wasOk());
            expect (song.renameTrack (keysId, "BASS").failed());
            expect (song.renameTrack (bassId, "BASS").wasOk());  // only the case changes
            expectEquals (song.makeUniqueTrackName ("Keys"), juce::String ("Keys 2"));
            expectEquals (song.makeUniqueTrackName ("Pad"), juce::String ("Pad"));

            // Older files may have duplicates: they get a suffix when loaded
            MBoxSong loaded ("Loaded");
            loaded.addTrackForStorage (std::make_unique<MBoxAudioTrack> (1, "Gtr"));
            loaded.addTrackForStorage (std::make_unique<MBoxAudioTrack> (2, "Gtr"));
            expect (loaded.validateAfterLoad().wasOk());
            expectEquals (loaded.getTrack (2)->getName(), juce::String ("Gtr 2"));
        }

        beginTest ("Players: one physical track in every song, set for the whole playlist");
        {
            MBoxPlaylist playlist ("Live");
            playlist.addSong ("A");
            playlist.addSong ("B");

            MBoxPlaylistTrack settings;
            settings.m_name = "Maurice";
            settings.m_physicalInput = 1;
            settings.m_DIOutput = 1;
            int maurice = 0;
            expect (playlist.addPlayer (settings, &maurice).wasOk());
            expect (playlist.addPlayer (settings).failed());   // the name is taken

            for (const auto& song : playlist.getSongs())
            {
                auto* track = MBoxPlaylist::getPlayerTrack (*song, maurice);
                expect (track != nullptr);
                expectEquals (track->getName(), juce::String ("Maurice"));
                expectEquals (track->getPhysicalInput(), 1);
                expectEquals (track->getDIOutput(), 1);
            }

            // Set once, changed in every song
            expect (playlist.setPlayerInput (maurice, 0).wasOk());
            expect (playlist.setPlayerDIOutput (maurice, -1).wasOk());
            expect (playlist.setPlayerMonitored (maurice, true).wasOk());
            expectEquals (MBoxPlaylist::getPlayerTrack (*playlist.getSongInstance ("B"), maurice)->getPhysicalInput(), 0);
            expectEquals (MBoxPlaylist::getPlayerTrack (*playlist.getSongInstance ("B"), maurice)->getDIOutput(), -1);
            expect (MBoxPlaylist::getPlayerTrack (*playlist.getSongInstance ("B"), maurice)->isMonitored());

            // Slot automation stays per song
            MBoxPlaylist::getPlayerTrack (*playlist.getSongInstance ("A"), maurice)->setBankSlotChange ({ 1, 1, 1, 0 }, { 1, 2 });
            expect (MBoxPlaylist::getPlayerTrack (*playlist.getSongInstance ("B"), maurice)->getBankSlotChanges().empty());

            // A new song gets the players
            expect (playlist.addSong ("C").wasOk());
            expect (MBoxPlaylist::getPlayerTrack (*playlist.getSongInstance ("C"), maurice) != nullptr);

            // A name another song's track has can't be the player's
            expect (playlist.getSongInstance ("C")->addTrack (std::make_unique<MBoxAudioTrack> (0, "Loop")).wasOk());
            expect (playlist.renamePlayer (maurice, "loop").failed());
            expect (playlist.renamePlayer (maurice, "Momo").wasOk());
            expect (playlist.getSongInstance ("A")->findTrack ("Momo") != nullptr);

            // Edits made in a song apply to the playlist
            auto& a = *playlist.getSongInstance ("A");
            bool playersChanged = false;
            MBoxPlaylist::getPlayerTrack (a, maurice)->setPhysicalInput (5);
            expect (playlist.applySongEdit (a, playersChanged).wasOk());
            expect (! playersChanged);
            expectEquals (playlist.getPlayer (maurice)->m_physicalInput, 5);
            expectEquals (MBoxPlaylist::getPlayerTrack (*playlist.getSongInstance ("C"), maurice)->getPhysicalInput(), 5);

            auto bass = std::make_unique<MBoxPhysicalTrack> (0, "Bass");
            bass->setPhysicalInput (2);
            expect (a.addTrack (std::move (bass)).wasOk());
            expect (playlist.applySongEdit (a, playersChanged).wasOk());
            expect (playersChanged);
            expectEquals ((int) playlist.getPlayers().size(), 2);
            expectEquals (dynamic_cast<MBoxPhysicalTrack*> (playlist.getSongInstance ("B")->findTrack ("Bass"))->getPhysicalInput(), 2);

            // One that can't be added everywhere is undone
            auto loop = std::make_unique<MBoxPhysicalTrack> (0, "Loop");
            expect (a.addTrack (std::move (loop)).wasOk());
            expect (playlist.applySongEdit (a, playersChanged).failed());
            expect (a.findTrack ("Loop") == nullptr);

            // A rename to a name another song uses is undone too
            MBoxPlaylist::getPlayerTrack (a, maurice)->setName ("Loop");
            expect (playlist.applySongEdit (a, playersChanged).failed());
            expectEquals (MBoxPlaylist::getPlayerTrack (a, maurice)->getName(), juce::String ("Momo"));

            // The alignment group: none by default, set once for every song, edited in a song too
            expectEquals (playlist.getPlayer (maurice)->m_alignmentGroup, 0);
            expect (playlist.setPlayerAlignmentGroup (maurice, 2).wasOk());
            expect (playlist.setPlayerAlignmentGroup (maurice, maxAlignmentGroups + 1).failed());
            expect (playlist.setPlayerAlignmentGroup (maurice, -1).failed());
            expectEquals (MBoxPlaylist::getPlayerTrack (*playlist.getSongInstance ("C"), maurice)->getAlignmentGroup(), 2);
            MBoxPlaylist::getPlayerTrack (a, maurice)->setAlignmentGroup (4);
            expect (playlist.applySongEdit (a, playersChanged).wasOk());
            expectEquals (playlist.getPlayer (maurice)->m_alignmentGroup, 4);
            expectEquals (MBoxPlaylist::getPlayerTrack (*playlist.getSongInstance ("B"), maurice)->getAlignmentGroup(), 4);
            MBoxPlaylist::getPlayerTrack (a, maurice)->setAlignmentGroup (99);
            expectEquals (MBoxPlaylist::getPlayerTrack (a, maurice)->getAlignmentGroup(), maxAlignmentGroups, "clamped");
            MBoxPlaylist::getPlayerTrack (a, maurice)->setAlignmentGroup (4);

            // The rig's latency policy defaults: warn above 32 samples, no master bypass
            const MBoxRig rig;
            expectEquals (rig.m_liveLatencyWarningSamples, 32);
            expect (! rig.m_mixBuses[0].doesLiveBypassMaster() && ! rig.m_mixBuses[1].doesLiveBypassMaster());

            // Removed from one song: removed from all
            expect (a.removeTrack (a.findTrack ("Bass")->getId()).wasOk());
            expect (playlist.applySongEdit (a, playersChanged).wasOk());
            expect (playersChanged);
            expect (playlist.getSongInstance ("C")->findTrack ("Bass") == nullptr);
            expectEquals ((int) playlist.getPlayers().size(), 1);
        }

        beginTest ("Players: songs loaded with differing settings take the most common one");
        {
            MBoxPlaylist playlist ("Live");

            for (const auto* name : { "A", "B", "C" })
            {
                auto song = std::make_unique<MBoxSong> (name);
                auto guitar = std::make_unique<MBoxPhysicalTrack> (1, juce::String (name) == "A" ? "guitar" : "Guitar");
                guitar->setPhysicalInput (juce::String (name) == "B" ? 3 : 1);
                guitar->setDIOutput (juce::String (name) == "C" ? 4 : -1);
                song->addTrackForStorage (std::move (guitar));

                if (juce::String (name) == "C")
                    song->addTrackForStorage (std::make_unique<MBoxPhysicalTrack> (2, "Vocal"));

                expect (song->validateAfterLoad().wasOk());
                expect (playlist.addSong (std::move (song)).wasOk());
            }

            expectEquals ((int) playlist.getPlayers().size(), 2);
            const auto& guitar = playlist.getPlayers()[0];
            expectEquals (guitar.m_physicalInput, 1);  // 2 songs out of 3
            expectEquals (guitar.m_DIOutput, -1);

            for (const auto& song : playlist.getSongs())
            {
                expectEquals ((int) song->getTracks().size(), 2);
                expectEquals (MBoxPlaylist::getPlayerTrack (*song, guitar.m_id)->getPhysicalInput(), 1);
                expectEquals (MBoxPlaylist::getPlayerTrack (*song, guitar.m_id)->getName(), juce::String ("guitar"));
                expect (song->findTrack ("Vocal") != nullptr);
            }
        }
    }
};

static MBoxModelTests modelTests;
