#include "MBoxTestUtilities.h"

#include "../Applications/UI/Session.h"

//==============================================================================
// The UI's analysis mode (Docs/AnalysisUIPlan.md §2) against a real MBoxCoreAudio (null audio
// device): entering and leaving, the range rules, the transport rules, and a whole analysis
// through play() with its completion
//==============================================================================
class UIAnalysisSessionTests final : public juce::UnitTest
{
public:
    UIAnalysisSessionTests() : juce::UnitTest ("UIAnalysisSession", "MBox") {}

    void runTest() override
    {
        MBoxTest::TemporaryDirectory temp;
        MBoxCoreOptions options;
        options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
        options.m_tcpPort = 0;
        options.m_openAudioDevice = false;

        MBoxCoreAudio core (options);
        Session session (core);
        Listener listener;
        session.addListener (&listener);

        // A song with a WAV, metronome off (no count-in: quicker)
        beginTest ("Setup");
        expect (session.createPlaylist ("Set").wasOk());
        expect (session.createSong ("Set", "Song").wasOk());
        expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && session.isSelectionLoaded(); }));
        int trackId = 0;
        expect (session.editSong ([&] (MBoxSong& song) { return song.addTrack (std::make_unique<MBoxAudioTrack> (0, "Kick In"), &trackId); }).wasOk());
        const auto wav = temp.m_directory.getChildFile ("source.wav");
        expect (MBoxTest::writeWav (wav, 8 * 44100, [] (auto) { return std::pair { 0.5f, -0.25f }; }).wasOk());
        expect (session.importWav (trackId, { 1, 1, 1, 0 }, wav).wasOk());
        expect (session.setMetronomeState (MetronomeState::Off).wasOk());
        expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && session.isSelectionLoaded(); }));

        beginTest ("Analysis mode is entered only when stopped, and locks editing");
        {
            expect (session.getAnalysisModeBlocker().isEmpty(), session.getAnalysisModeBlocker());
            expect (session.setTrackInstrument (trackId, MBoxInstrumentType::Kick).wasOk());
            session.setCursor ({ 2, 1, 1, 0 });
            expect (session.setAnalysisMode (true).wasOk());
            expect (session.isAnalysisMode());
            expect (session.isEditLocked());
            expect (! session.canEdit());
            expect (! session.setTrackInstrument (trackId, MBoxInstrumentType::Snare).wasOk());
            expect (! session.canStartAnalysis());
            expect (! session.play().wasOk());   // no end yet

            // The configuration was reset with the track's instrument
            for (const auto& tap : core.getAnalysisConfiguration ("Set", "Song").m_taps)
                if (tap.m_trackId == trackId)
                    expect (tap.m_instrumentType == MBoxInstrumentType::Kick);
        }

        beginTest ("The end is at least a bar after the start, inside the locators");
        {
            expect (! session.setAnalysisEnd (Bar { 2, 3, 1, 0 }).wasOk());   // half a bar
            expect (! session.setAnalysisEnd (Bar { 1, 1, 1, 0 }).wasOk());   // before the start
            expect (! session.getAnalysisEnd().has_value());

            expect (session.constrainAnalysisEnd (Bar { 2, 2, 1, 0 }) == Bar (3, 1, 1, 0));
            expect (session.constrainAnalysisEnd (Bar { 4, 2, 1, 0 }) == Bar (4, 2, 1, 0));

            expect (session.setAnalysisEnd (Bar { 3, 1, 1, 0 }).wasOk());
            expect (session.getAnalysisEnd() == Bar (3, 1, 1, 0));
            expect (core.isAnalysisEnabled());
            expect (session.canStartAnalysis());

            // Moving the start past the end clears the end (and disarms)
            session.setCursor ({ 3, 1, 1, 0 });
            expect (! session.getAnalysisEnd().has_value());
            expect (! core.isAnalysisEnabled());

            session.setCursor ({ 2, 1, 1, 0 });
            expect (session.setAnalysisEnd (Bar { 3, 1, 1, 0 }).wasOk());
        }

        beginTest ("Play runs the analysis; pause is refused; the mode ends when it's saved");
        {
            expect (session.play().wasOk());
            expect (session.isAnalysisBusy() || listener.m_completed.size() == 1);
            session.pause();
            expect (session.isStatusError());
            expect (session.getTransport().m_state != "paused" || ! session.isAnalysisMode());

            expect (MBoxTest::waitUntil ([&] { return ! listener.m_completed.empty(); }, 15000));
            expect (MBoxTest::waitUntil ([&] { return ! session.isAnalysisMode(); }, 5000));
            expect (session.getAnalysisState() == MBoxAnalysisState::Completed);
            expect (! session.isEditLocked() || session.getTransport().m_state != "stopped");
            expect (! core.isAnalysisEnabled());
            expectGreaterThan (listener.m_analysisChanges, 0);

            const auto info = core.getAnalysisSession (listener.m_completed.front());
            expect (info.has_value() && info->m_quality == MBoxAnalysisQuality::Valid);
            expectEquals ((int) (info->m_endSample - info->m_startSample), 2 * 44100);   // a 4/4 bar at 120 BPM
        }

        beginTest ("Stop during the analysis keeps what was captured");
        {
            session.stop();
            expect (MBoxTest::waitUntil ([&] { return session.getTransport().m_state == "stopped"; }));
            session.setCursor ({ 2, 1, 1, 0 });
            expect (session.setAnalysisMode (true).wasOk());
            expect (session.setAnalysisEnd (Bar { 5, 1, 1, 0 }).wasOk());
            listener.m_completed.clear();
            expect (session.play().wasOk());
            expect (MBoxTest::waitUntil ([&] { return session.getAnalysisProgress().m_playbackProgress > 0.2; }, 10000));
            session.stop();

            expect (MBoxTest::waitUntil ([&] { return ! listener.m_completed.empty(); }, 15000));
            const auto info = core.getAnalysisSession (listener.m_completed.front());
            expect (info.has_value() && info->m_quality == MBoxAnalysisQuality::Incomplete);
            expect (MBoxTest::waitUntil ([&] { return ! session.isAnalysisMode(); }, 5000));
        }

        beginTest ("Selecting another song leaves the mode and disarms");
        {
            expect (MBoxTest::waitUntil ([&] { return session.getTransport().m_state == "stopped" && ! session.isAnalysisBusy(); }));
            expect (session.createSong ("Set", "Other").wasOk());
            expect (MBoxTest::waitUntil ([&] { return session.isSelectionLoaded(); }));
            session.selectSong ("Set", "Song");
            expect (MBoxTest::waitUntil ([&] { return session.isSelectionLoaded(); }));
            session.setCursor ({ 2, 1, 1, 0 });
            expect (session.setAnalysisMode (true).wasOk());
            expect (session.setAnalysisEnd (Bar { 3, 1, 1, 0 }).wasOk());
            session.selectSong ("Set", "Other");
            expect (! session.isAnalysisMode());
            expect (! core.getAnalysisConfiguration ("Set", "Song").m_enabled);
        }

        session.removeListener (&listener);
    }

private:
    struct Listener final : Session::Listener
    {
        void sessionChanged() override {}
        void sessionAnalysisChanged() override  { ++m_analysisChanges; }
        void sessionAnalysisCompleted (std::int64_t sessionId) override  { m_completed.push_back (sessionId); }

        int m_analysisChanges { 0 };
        std::vector<std::int64_t> m_completed;
    };
};

static UIAnalysisSessionTests uiAnalysisSessionTests;
