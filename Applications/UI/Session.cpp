#include "Session.h"

#include <Audio/MBoxAudioEngine.h>
#include <Persistence/MBoxStorage.h>
#include <TCPServer/MBoxComAPI.h>

namespace
{
    juce::Result toResult (const MBoxResult& result)
    {
        return result.wasOk() ? juce::Result::ok() : juce::Result::fail (juce::String (result.m_message));
    }

    juce::StringArray toStringArray (const std::vector<std::string>& names)
    {
        juce::StringArray array;

        for (const auto& name : names)
            array.add (juce::String (name));

        return array;
    }

    std::string str (const juce::String& text)  { return text.toStdString(); }

    juce::String positionText (const Bar& bar)
    {
        return juce::String (bar.m_bar) + " " + juce::String (bar.m_beat) + " " + juce::String (bar.m_division) + " " + juce::String (bar.m_tick);
    }
}

//==============================================================================
Session::Session (MBoxCoreAudio& core)
    : m_core (core)
{
    m_transport = m_core.getTransportInfo();
    m_eventListenerId = m_core.addEventListener ([this] (const MBoxEvent& event) { handleEvent (event); });
}

Session::~Session()
{
    m_core.removeEventListener (m_eventListenerId);
}

//==============================================================================
void Session::changed()
{
    validateSelection();
    m_listeners.call ([] (Listener& l) { l.sessionChanged(); });
}

void Session::showInList (ListTab tab, const Bar& position)
{
    m_listeners.call ([&] (Listener& l) { l.showInList (tab, position); });
}

//==============================================================================
// Library events (message thread)
//==============================================================================
void Session::handleEvent (const MBoxEvent& event)
{
    const auto data = juce::JSON::parse (juce::String (event.m_json));
    const auto& name = event.m_name;

    if (name == MBoxComAPI::Event::transport)
    {
        const auto wasLocked = isEditLocked();
        m_transport = m_core.getTransportInfo();

        // Starting or stopping locks or unlocks the editors
        if (isEditLocked() != wasLocked)
            changed();

        m_listeners.call ([] (Listener& l) { l.sessionTransportChanged(); });
    }
    else if (name == MBoxComAPI::Event::playlistLoading)
    {
        m_transport = m_core.getTransportInfo();
        const auto percent = juce::roundToInt ((double) data["progress"] * 100.0);
        setStatus ("Loading " + data["playlist"].toString() + "... " + juce::String (percent) + "%");
    }
    else if (name == MBoxComAPI::Event::playlistLoaded)
    {
        m_transport = m_core.getTransportInfo();
        m_listeners.call ([] (Listener& l) { l.sessionPlayerReplaced(); });

        if (data["playlist"].toString().isEmpty())
            changed();
        else if ((bool) data["ok"])
            setStatus (data["playlist"].toString() + " is ready");
        else
            setStatus ("Loading " + data["playlist"].toString() + " failed: " + data["error"].toString(), true);
    }
    else if (name == MBoxComAPI::Event::songChanged)
    {
        const auto playlist = data["playlist"].toString();
        const auto song = data["song"].toString();
        m_transport = m_core.getTransportInfo();

        if (m_pendingPlaylist.isNotEmpty())
        {
            // Waiting for our own selection: other songs are the previous playlist moving on
            if (! playlist.equalsIgnoreCase (m_pendingPlaylist) || ! song.equalsIgnoreCase (m_pendingSong))
                return;

            m_pendingPlaylist.clear();
            m_pendingSong.clear();
        }

        // The playlist moved on to its next song (Continue), or a TCP client selected one
        if (song.isNotEmpty() && (playlist != m_playlist || song != m_song))
        {
            m_playlist = playlist;
            m_song = song;
            m_trackId = 0;
            m_extraTrackIds.clear();
            m_rangeAnchorTrackId = 0;
            m_cursor = songStartCursor();
            changed();
        }
    }
    else if (name == MBoxComAPI::Event::mixChanged)
    {
        m_listeners.call ([] (Listener& l) { l.sessionMixChanged(); });
    }
    else if (name == MBoxComAPI::Event::deviceChanged)
    {
        changed();
    }
    else if (name == MBoxComAPI::Event::latency)
    {
        m_listeners.call ([] (Listener& l) { l.sessionLatencyChanged(); });
    }
    else if (name == MBoxComAPI::Event::tunerChanged)
    {
        m_listeners.call ([] (Listener& l) { l.sessionTunerChanged(); });
    }
    else if (name == MBoxComAPI::Event::tuner)
    {
        const auto frequency = (double) data["frequency"];
        const auto reading = frequency > 0.0 ? std::optional<double> (frequency) : std::nullopt;
        m_listeners.call ([&] (Listener& l) { l.sessionTunerReading (reading); });
    }
    else if (name == MBoxComAPI::Event::error)
    {
        setStatus (data["message"].toString(), true);
    }
    else if (name == MBoxComAPI::Event::analysisState || name == MBoxComAPI::Event::analysisProgress
             || name == MBoxComAPI::Event::analysisCompleted)
    {
        handleAnalysisEvent (juce::String (name), data);
    }
}

void Session::handleAnalysisEvent (const juce::String& name, const juce::var& data)
{
    m_analysisProgress = m_core.getAnalysisProgress();

    if (name == MBoxComAPI::Event::analysisCompleted)
    {
        const auto sessionId = (std::int64_t) (juce::int64) data["sessionId"];
        m_listeners.call ([sessionId] (Listener& l) { l.sessionAnalysisCompleted (sessionId); });
        return;
    }

    if (name == MBoxComAPI::Event::analysisState)
    {
        auto state = MBoxAnalysisState::Idle;
        fromString (data["state"].toString().toStdString(), state);
        m_analysisState = state;
        const auto error = data["error"].toString();

        switch (state)
        {
            case MBoxAnalysisState::Completed:
            {
                const auto info = m_core.getAnalysisSession ((std::int64_t) (juce::int64) data["sessionId"]);
                setStatus (info.has_value() && info->m_quality == MBoxAnalysisQuality::Incomplete
                               ? "Analysis stopped early: what was captured is saved" : "Analysis saved");
            }
                endAnalysisMode();
                return;

            case MBoxAnalysisState::Cancelled:
                setStatus ("Analysis cancelled" + (error.isNotEmpty() ? ": " + error : juce::String()), true);
                endAnalysisMode();
                return;

            case MBoxAnalysisState::Failed:
                setStatus ("Analysis failed" + (error.isNotEmpty() ? ": " + error : juce::String()), true);
                endAnalysisMode();
                return;

            case MBoxAnalysisState::Draining:
            case MBoxAnalysisState::Finalizing:
            case MBoxAnalysisState::Persisting:
                setStatus ("Saving the analysis results...");
                break;

            case MBoxAnalysisState::Idle:
            case MBoxAnalysisState::Preparing:
            case MBoxAnalysisState::Ready:
            case MBoxAnalysisState::Capturing:
                break;
        }

        changed();   // the transport bar and the editors follow the state
    }

    m_listeners.call ([] (Listener& l) { l.sessionAnalysisChanged(); });
}

void Session::endAnalysisMode()
{
    if (m_analysisMode)
    {
        m_analysisMode = false;
        m_analysisEnd.reset();

        if (isSelectionLoaded())
            m_core.setAnalysisEnabled (false);
    }

    changed();
    m_listeners.call ([] (Listener& l) { l.sessionAnalysisChanged(); });
}

//==============================================================================
// Playlists, songs and selection
//==============================================================================
juce::StringArray Session::getPlaylistNames() const
{
    return toStringArray (m_core.getPlaylistNames());
}

juce::StringArray Session::getSongNames (const juce::String& playlist) const
{
    return toStringArray (m_core.getSongNames (str (playlist)));
}

MBoxSong* Session::getSelectedSong()
{
    return m_song.isNotEmpty() ? m_core.getSongInstance (str (m_playlist), str (m_song)) : nullptr;
}

MBoxTrack* Session::getSelectedTrack()
{
    auto* song = getSelectedSong();
    return song != nullptr ? song->getTrack (m_trackId) : nullptr;
}

void Session::selectPlaylist (const juce::String& playlist)
{
    if (playlist == m_playlist)
        return;

    m_playlist = playlist;
    m_song = {};
    m_trackId = 0;
    m_extraTrackIds.clear();
    m_rangeAnchorTrackId = 0;
    m_cursor = {};
    changed();
}

void Session::selectSong (const juce::String& playlist, const juce::String& song)
{
    if (playlist == m_playlist && song == m_song)
        return;

    // The mode belongs to the song (disarm it while it is still the library's selection)
    if (m_analysisMode)
        setAnalysisMode (false);

    m_playlist = playlist;
    m_song = song;
    m_trackId = 0;
    m_extraTrackIds.clear();
    m_rangeAnchorTrackId = 0;
    m_cursor = songStartCursor();

    // Set first: selecting within the loaded playlist reports songChanged at once
    m_pendingPlaylist = playlist;
    m_pendingSong = song;

    if (const auto result = m_core.selectSong (str (playlist), str (song)); ! result.wasOk())
    {
        m_pendingPlaylist.clear();
        m_pendingSong.clear();
        reportQuietly (toResult (result));
    }

    m_transport = m_core.getTransportInfo();

    if (m_transport.m_loading)
        m_listeners.call ([] (Listener& l) { l.sessionLoadStarted(); });

    changed();
}

void Session::selectTrack (int trackId)
{
    m_rangeAnchorTrackId = trackId;   // a later Shift-click selects the range from here

    if (trackId == m_trackId && m_extraTrackIds.empty())
        return;

    m_trackId = trackId;
    m_extraTrackIds.clear();
    changed();
}

void Session::toggleTrackSelection (int trackId)
{
    if (trackId == 0)
        return;

    if (! isTrackSelected (trackId))
    {
        if (m_trackId != 0)
            m_extraTrackIds.insert (m_trackId);

        m_extraTrackIds.erase (trackId);
        m_trackId = trackId;
        m_rangeAnchorTrackId = trackId;
        changed();
        return;
    }

    // Taking a track out: never the last one
    const auto selected = getSelectedTrackIds();

    if (selected.size() <= 1)
        return;

    m_extraTrackIds.erase (trackId);

    if (trackId == m_trackId)
    {
        m_trackId = selected.front() != trackId ? selected.front() : selected[1];
        m_extraTrackIds.erase (m_trackId);
    }

    changed();
}

void Session::extendTrackSelection (int trackId)
{
    const auto* song = m_core.getSongInstance (str (m_playlist), str (m_song));

    if (song == nullptr || song->getTrack (trackId) == nullptr)
        return;

    // The range starts at the last clicked track; without one (or once removed), at the primary
    if (m_rangeAnchorTrackId == 0 || song->getTrack (m_rangeAnchorTrackId) == nullptr)
        m_rangeAnchorTrackId = m_trackId;

    if (m_rangeAnchorTrackId == 0 || song->getTrack (m_rangeAnchorTrackId) == nullptr)
    {
        selectTrack (trackId);
        return;
    }

    // Every track from the anchor to the clicked one, whichever comes first
    bool inRange = false;

    for (const auto& track : song->getTracks())
    {
        const auto id = track->getId();
        const auto isEnd = id == m_rangeAnchorTrackId || id == trackId;

        if (isEnd || inRange)
            m_extraTrackIds.insert (id);

        if (isEnd && m_rangeAnchorTrackId != trackId)
            inRange = ! inRange;
    }

    if (m_trackId != 0)
        m_extraTrackIds.insert (m_trackId);

    m_trackId = trackId;
    m_extraTrackIds.erase (trackId);
    changed();
}

void Session::clickTrack (int trackId, const juce::ModifierKeys& mods)
{
    if (mods.isShiftDown())
        extendTrackSelection (trackId);
    else if (mods.isCommandDown())
        toggleTrackSelection (trackId);
    else
        selectTrack (trackId);
}

std::vector<int> Session::getSelectedTrackIds() const
{
    std::vector<int> ids;

    if (const auto* song = m_core.getSongInstance (str (m_playlist), str (m_song)))
        for (const auto& track : song->getTracks())
            if (track->getId() == m_trackId || m_extraTrackIds.count (track->getId()) > 0)
                ids.push_back (track->getId());

    return ids;
}

bool Session::isTrackSelected (int trackId) const
{
    if (trackId == 0)
        return false;

    if (trackId == m_trackId)
        return true;

    if (m_extraTrackIds.count (trackId) == 0)
        return false;

    const auto* song = m_core.getSongInstance (str (m_playlist), str (m_song));
    return song != nullptr && song->getTrack (trackId) != nullptr;
}

void Session::selectFirstSong()
{
    const auto info = m_core.getTransportInfo();

    if (! info.m_song.empty())
    {
        // Already loaded (a TCP client, or the previous session's selection): just show it
        m_playlist = juce::String (info.m_playlist);
        m_song = juce::String (info.m_song);
        m_trackId = 0;
        m_extraTrackIds.clear();
        m_rangeAnchorTrackId = 0;
        m_cursor = songStartCursor();
        changed();
        return;
    }

    const auto [playlist, song] = findFirstSong();

    if (song.isNotEmpty())
        selectSong (playlist, song);
    else
        selectPlaylist (playlist);
}

std::pair<juce::String, juce::String> Session::findFirstSong() const
{
    const auto playlists = getPlaylistNames();

    for (const auto& playlist : playlists)
        if (const auto songs = getSongNames (playlist); ! songs.isEmpty())
            return { playlist, songs[0] };

    return { playlists.isEmpty() ? juce::String() : playlists[0], {} };
}

bool Session::isSelectionLoaded() const
{
    return m_song.isNotEmpty() && ! m_transport.m_loading
        && juce::String (m_transport.m_playlist) == m_playlist && juce::String (m_transport.m_song) == m_song;
}

void Session::validateSelection()
{
    if (m_playlist.isNotEmpty() && ! getPlaylistNames().contains (m_playlist))
    {
        m_playlist = {};
        m_song = {};
    }

    if (m_song.isNotEmpty() && ! getSongNames (m_playlist).contains (m_song))
        m_song = {};

    if (auto* song = getSelectedSong())
    {
        // A removed primary track hands over to another selected one, else to the first track
        if (song->getTrack (m_trackId) == nullptr)
        {
            m_trackId = 0;

            for (const auto& track : song->getTracks())
            {
                if (m_extraTrackIds.count (track->getId()) > 0)
                {
                    m_trackId = track->getId();
                    break;
                }
            }

            if (m_trackId == 0 && ! song->getTracks().empty())
                m_trackId = song->getTracks().front()->getId();
        }

        std::erase_if (m_extraTrackIds, [song, this] (int id) { return id == m_trackId || song->getTrack (id) == nullptr; });

        if (m_cursor.m_bar > song->getTotalBar())
            m_cursor = songStartCursor();
    }
    else
    {
        m_trackId = 0;
        m_extraTrackIds.clear();
        m_rangeAnchorTrackId = 0;
    }
}

//==============================================================================
// Mix bus
//==============================================================================
void Session::selectBus (int bus)
{
    if (bus == m_bus || bus < 1 || bus > numberOfMixBus)
        return;

    m_bus = bus;
    setStatus ("Showing " + getSelectedMixBus().getName());
}

MBoxMixBus& Session::getSelectedMixBus()
{
    return getRig().m_mixBuses[(size_t) m_bus - 1];
}

MBoxTrackMix* Session::getTrackMix (int trackId)
{
    auto* song = getSelectedSong();
    return song != nullptr ? song->getTrackMix (m_bus, trackId) : nullptr;
}

//==============================================================================
// Cursor
//==============================================================================
void Session::setCursor (const Bar& position)
{
    // The cursor is the analysis start: it stays put while an analysis runs
    if (m_analysisMode && isAnalysisBusy())
        return;

    m_cursor = position;

    // In analysis mode, an end no longer at least a bar after the start is cleared
    if (m_analysisMode && m_analysisEnd.has_value())
    {
        const auto end = *m_analysisEnd;

        if (const auto valid = constrainAnalysisEnd (end); ! valid.has_value() || *valid != end)
            setAnalysisEnd (std::nullopt);
        else
            setAnalysisEnd (end);   // the range follows the new start
    }

    changed();
}

Bar Session::songStartCursor()
{
    auto* song = getSelectedSong();
    return song != nullptr ? song->getLeftLocator() : Bar {};
}

//==============================================================================
// Status
//==============================================================================
void Session::setStatus (const juce::String& message, bool isError)
{
    m_status = message;
    m_statusIsError = isError;
    changed();
}

bool Session::report (const juce::Result& result, const juce::String& successMessage)
{
    if (result.failed())
        setStatus (result.getErrorMessage(), true);
    else if (successMessage.isNotEmpty())
        setStatus (successMessage);

    return result.wasOk();
}

juce::Result Session::fail (const juce::String& message)
{
    const auto result = juce::Result::fail (message);
    report (result);
    return result;
}

void Session::reportQuietly (const juce::Result& result, const juce::String& successMessage)
{
    if (result.failed())
    {
        m_status = result.getErrorMessage();
        m_statusIsError = true;
    }
    else if (successMessage.isNotEmpty())
    {
        m_status = successMessage;
        m_statusIsError = false;
    }
}

//==============================================================================
// Editing
//==============================================================================
bool Session::canEdit()
{
    if (! isEditLocked())
        return true;

    setStatus (m_analysisMode ? "Leave analysis mode to edit (the mix changes live)."
                              : "Stop playback to edit (the mix, the metronome and the song end change live).", true);
    return false;
}

bool Session::isEditLocked() const
{
    return m_previewLocked || m_analysisMode || m_transport.m_state != "stopped";
}

juce::Result Session::editSong (const std::function<juce::Result (MBoxSong&)>& edit, const juce::String& successMessage)
{
    auto* song = getSelectedSong();

    if (song == nullptr)
        return juce::Result::fail ("No song selected");

    if (! canEdit())
        return juce::Result::fail ("Playback is active");

    auto result = edit (*song);

    if (result.wasOk())
        result = toResult (m_core.songChanged (str (m_playlist), str (m_song)));

    reportQuietly (result, successMessage);
    changed();
    return result;
}

juce::Result Session::editTrack (const std::function<juce::Result (MBoxTrack&)>& edit, const juce::String& successMessage)
{
    const auto trackId = m_trackId;

    return editSong ([&] (MBoxSong& song)
                     {
                         auto* track = song.getTrack (trackId);
                         return track != nullptr ? edit (*track) : juce::Result::fail ("No track selected");
                     },
                     successMessage);
}

juce::Result Session::editRig (const std::function<juce::Result (MBoxRig&)>& edit, const juce::String& successMessage)
{
    if (! canEdit())
        return juce::Result::fail ("Playback is active");

    auto result = edit (getRig());

    if (result.wasOk())
        result = toResult (m_core.rigChanged());

    reportQuietly (result, successMessage);
    changed();
    return result;
}

juce::Result Session::editBanks (const std::function<juce::Result (std::span<MBoxBank>)>& edit, const juce::String& successMessage)
{
    if (! canEdit())
        return juce::Result::fail ("Playback is active");

    auto result = edit (getBanks());

    if (result.wasOk())
        result = toResult (m_core.banksChanged());

    reportQuietly (result, successMessage);
    changed();
    return result;
}

MBoxRig& Session::getRig()
{
    return *m_core.getRig();
}

std::span<MBoxBank> Session::getBanks()
{
    return { m_core.getBanks(), (size_t) numberOfBanks };
}

std::vector<MBoxEffect>* Session::getInserts (int stripId)
{
    if (stripId == masterStrip)
        return &getSelectedMixBus().getMasterEffectChain();

    auto* trackMix = getTrackMix (stripId);
    return trackMix != nullptr ? &trackMix->m_inserts : nullptr;
}

juce::Result Session::editInserts (int stripId, const std::function<juce::Result (std::vector<MBoxEffect>&)>& edit,
                                   const juce::String& successMessage)
{
    if (stripId == masterStrip)
    {
        const auto bus = m_bus;
        return editRig ([&] (MBoxRig& rig) { return edit (rig.m_mixBuses[(size_t) bus - 1].getMasterEffectChain()); },
                        successMessage);
    }

    return editSong ([&] (MBoxSong&)
                     {
                         auto* inserts = getInserts (stripId);
                         return inserts != nullptr ? edit (*inserts) : juce::Result::fail ("That mixer strip no longer exists");
                     },
                     successMessage);
}

//==============================================================================
// Live mixing
//==============================================================================
juce::Result Session::liveMix (const MBoxResult& result)
{
    // On success the library's mixChanged event notifies the listeners
    if (! result.wasOk())
        report (toResult (result));

    return toResult (result);
}

juce::Result Session::setTrackVolume (int trackId, double volumeDb)
{
    if (! isSelectionLoaded())
        return liveMix (MBoxResult::fail ("Wait for " + str (m_song) + " to finish loading"));

    return liveMix (m_core.setTrackVolume (m_bus, trackId, volumeDb));
}

juce::Result Session::setTrackBalance (int trackId, double balance)
{
    if (! isSelectionLoaded())
        return liveMix (MBoxResult::fail ("Wait for " + str (m_song) + " to finish loading"));

    return liveMix (m_core.setTrackBalance (m_bus, trackId, balance));
}

juce::Result Session::setTrackMute (int trackId, bool mute)
{
    if (! isSelectionLoaded())
        return liveMix (MBoxResult::fail ("Wait for " + str (m_song) + " to finish loading"));

    return liveMix (m_core.setTrackMute (m_bus, trackId, mute));
}

juce::Result Session::setTrackSolo (int trackId, bool solo)
{
    if (! isSelectionLoaded())
        return liveMix (MBoxResult::fail ("Wait for " + str (m_song) + " to finish loading"));

    return liveMix (m_core.setTrackSolo (m_bus, trackId, solo));
}

juce::Result Session::setTrackMonitor (int trackId, bool on)
{
    if (! isSelectionLoaded())
        return liveMix (MBoxResult::fail ("Wait for " + str (m_song) + " to finish loading"));

    const auto result = liveMix (m_core.setTrackMonitor (trackId, on));

    if (result.wasOk())
        setStatus (on ? "Input monitoring on: the input is heard while stopped too"
                      : "Input monitoring off: the input is heard only while playing");

    return result;
}

juce::Result Session::setTrackInput (int trackId, int input)
{
    const auto message = "Input " + juce::String (input + 1) + ", in every song of the playlist";

    if (! isSelectionLoaded())
        return editSong ([&] (MBoxSong& song)
                         {
                             auto* physical = dynamic_cast<MBoxPhysicalTrack*> (song.getTrack (trackId));
                             return physical != nullptr ? (physical->setPhysicalInput (input), juce::Result::ok())
                                                        : juce::Result::fail ("Not a physical track");
                         },
                         message);

    const auto result = liveMix (m_core.setTrackInput (trackId, input + 1));

    if (result.wasOk())
        setStatus (message);

    changed();
    return result;
}

juce::Result Session::setTrackDIOutput (int trackId, int output)
{
    const auto message = (output < 0 ? juce::String ("DI output off") : "DI output " + juce::String (output + 1))
                       + ", in every song of the playlist";

    if (! isSelectionLoaded())
        return editSong ([&] (MBoxSong& song)
                         {
                             auto* physical = dynamic_cast<MBoxPhysicalTrack*> (song.getTrack (trackId));
                             return physical != nullptr ? (physical->setDIOutput (output), juce::Result::ok())
                                                        : juce::Result::fail ("Not a physical track");
                         },
                         message);

    const auto result = liveMix (m_core.setTrackDIOutput (trackId, output + 1));

    if (result.wasOk())
        setStatus (message);

    changed();
    return result;
}

juce::Result Session::setTrackAlignmentGroup (int trackId, int group)
{
    const auto message = (group == 0 ? juce::String ("No alignment group") : "Alignment group " + juce::String (group))
                       + ", in every song of the playlist";

    if (! isSelectionLoaded())
        return editSong ([&] (MBoxSong& song)
                         {
                             auto* physical = dynamic_cast<MBoxPhysicalTrack*> (song.getTrack (trackId));
                             return physical != nullptr ? (physical->setAlignmentGroup (group), juce::Result::ok())
                                                        : juce::Result::fail ("Not a physical track");
                         },
                         message);

    const auto result = liveMix (m_core.setTrackAlignmentGroup (trackId, group));

    if (result.wasOk())
        setStatus (message + ": rebuilding");

    changed();
    return result;
}

juce::Result Session::setLiveBypassesMaster (bool bypass)
{
    const auto result = liveMix (m_core.setLiveBypassesMaster (m_bus, bypass));

    if (result.wasOk())
        setStatus (bypass ? "Live inputs bypass the master plugins of " + getSelectedMixBus().getName()
                          : "Live inputs go through the master plugins of " + getSelectedMixBus().getName());

    return result;
}

juce::Result Session::setMetronomeInMix (bool on)
{
    const auto result = liveMix (m_core.setMetronomeInMix (m_bus, on));

    if (result.wasOk())
        setStatus ((on ? "The click plays in " : "No click in ") + getSelectedMixBus().getName());

    return result;
}

// The bus settings are rack-wide: they don't need a loaded song
juce::Result Session::setMasterVolume (double volumeDb)     { return liveMix (m_core.setBusVolume (m_bus, volumeDb)); }
juce::Result Session::setMasterBalance (double balance)     { return liveMix (m_core.setBusBalance (m_bus, balance)); }
juce::Result Session::setMetronomeVolume (double volumeDb)  { return liveMix (m_core.setMetronomeVolume (m_bus, volumeDb)); }

juce::Result Session::setMetronomeState (MetronomeState state)
{
    auto* song = getSelectedSong();

    if (song == nullptr)
        return juce::Result::fail ("No song selected");

    song->setMetronomeState (state);
    const auto result = toResult (m_core.metronomeChanged (str (m_playlist), str (m_song)));

    const auto text = state == MetronomeState::Off               ? juce::String ("off")
                    : state == MetronomeState::FourCountdownOnly ? juce::String ("count-in only")
                                                                 : juce::String ("on");
    report (result, "Metronome " + text + " for " + m_song);
    return result;
}

juce::Result Session::setSongEnd (const juce::String& playlist, const juce::String& songName, EndSongAction action, int delaySeconds)
{
    auto* song = m_core.getSongInstance (str (playlist), str (songName));

    if (song == nullptr)
        return juce::Result::fail ("Song " + songName + " does not exist");

    if (delaySeconds < 0 || delaySeconds > maxEndSongDelaySeconds)
        return juce::Result::fail ("The delay goes from 0 to " + juce::String (maxEndSongDelaySeconds) + " seconds");

    song->setEndSongAction (action);
    song->setEndSongDelay (delaySeconds);
    const auto result = toResult (m_core.songChanged (str (playlist), str (songName)));

    report (result, songName + (action == EndSongAction::Stop ? ": stops at its end"
                                                              : ": plays the next song " + juce::String (delaySeconds) + " s after its end"));
    return result;
}

//==============================================================================
// Structure
//==============================================================================
juce::Result Session::createPlaylist (const juce::String& name)
{
    const auto result = toResult (m_core.addPlaylist (str (name)));

    reportQuietly (result, "Playlist " + name + " created");

    if (result.wasOk())
        selectPlaylist (name);

    changed();
    return result;
}

juce::Result Session::renamePlaylist (const juce::String& oldName, const juce::String& newName)
{
    if (! canEdit())
        return juce::Result::fail ("Playback is active");

    const auto result = toResult (m_core.renamePlaylist (str (oldName), str (newName)));

    // Follow the rename before notifying: the listeners validate the selection
    if (result.wasOk() && m_playlist.equalsIgnoreCase (oldName))
        m_playlist = newName;

    if (result.wasOk() && m_copiedPlaylist.equalsIgnoreCase (oldName))
        m_copiedPlaylist = newName;

    reportQuietly (result, "Playlist renamed to " + newName);
    changed();
    return result;
}

juce::Result Session::deletePlaylist (const juce::String& name)
{
    if (! canEdit())
        return juce::Result::fail ("Playback is active");

    const auto result = toResult (m_core.removePlaylist (str (name)));

    if (result.wasOk() && m_copiedPlaylist.equalsIgnoreCase (name))
        m_copiedPlaylist.clear();

    reportQuietly (result, "Playlist " + name + " moved to the trash");
    changed();
    return result;
}

void Session::copyPlaylist (const juce::String& name)
{
    if (! getPlaylistNames().contains (name))
        return;

    m_copiedPlaylist = name;
    setStatus ("Playlist " + name + " copied: paste it to make an independent copy (songs, mixes and WAVs)");
}

bool Session::canPastePlaylist() const
{
    return m_copiedPlaylist.isNotEmpty() && getPlaylistNames().contains (m_copiedPlaylist) && ! isEditLocked();
}

juce::Result Session::pastePlaylist()
{
    if (m_copiedPlaylist.isEmpty() || ! getPlaylistNames().contains (m_copiedPlaylist))
        return fail ("Copy a playlist first");

    if (! canEdit())
        return juce::Result::fail ("Playback is active");

    // "<name> copy", then "<name> copy 2"...
    const auto names = getPlaylistNames();
    auto name = m_copiedPlaylist + " copy";

    for (int n = 2; names.contains (name, true); ++n)
        name = m_copiedPlaylist + " copy " + juce::String (n);

    const auto result = toResult (m_core.copyPlaylist (str (m_copiedPlaylist), str (name)));
    reportQuietly (result, "Playlist " + m_copiedPlaylist + " pasted as " + name);

    if (result.wasOk())
        selectPlaylist (name);

    changed();
    return result;
}

//==============================================================================
juce::Result Session::copyMix (const juce::String& playlist, const juce::String& song)
{
    const auto* source = m_core.getSongInstance (str (playlist), str (song));

    if (source == nullptr)
        return fail ("No song " + song + " in playlist " + playlist);

    // Plugin settings changed in an editor are only copied into the model at the next save:
    // save now, so the copied inserts carry their current settings.
    m_core.save();

    const auto& rig = getRig();
    std::array<CopiedBusMix, numberOfMixBus> copied;

    for (int bus = 1; bus <= numberOfMixBus; ++bus)
    {
        auto& busMix = copied[(size_t) bus - 1];

        for (const auto& track : source->getTracks())
            if (const auto* mix = source->getTrackMix (bus, track->getId()))
                busMix.m_tracks.push_back ({ track->getName(), { mix->m_volume, mix->m_balance, mix->m_inserts } });

        const auto& mixBus = rig.m_mixBuses[(size_t) bus - 1];
        busMix.m_master = { mixBus.getMasterVolume(), mixBus.getMasterBalance(), mixBus.getMasterEffectChain() };
    }

    m_copiedMix = std::move (copied);
    m_copiedMixSong = song;
    setStatus ("Mix of " + song + " copied: paste it on other songs");
    changed();
    return juce::Result::ok();
}

bool Session::canPasteMix() const
{
    return m_copiedMix.has_value() && ! isEditLocked();
}

juce::Result Session::pasteMix (const juce::String& playlist, const juce::String& song, const std::array<bool, numberOfMixBus>& buses)
{
    if (! m_copiedMix.has_value())
        return fail ("Copy a mix first");

    if (std::none_of (buses.begin(), buses.end(), [] (bool b) { return b; }))
        return fail ("No mix bus chosen: nothing pasted");

    if (! canEdit())
        return juce::Result::fail ("Playback is active");

    auto* target = m_core.getSongInstance (str (playlist), str (song));

    if (target == nullptr)
        return fail ("No song " + song + " in playlist " + playlist);

    // Captures the running plugins' edited settings into the model first: otherwise the next
    // save would write them over the pasted inserts.
    m_core.save();

    auto& rig = getRig();
    int matched = 0;

    for (int bus = 1; bus <= numberOfMixBus; ++bus)
    {
        if (! buses[(size_t) bus - 1])
            continue;

        const auto& copied = (*m_copiedMix)[(size_t) bus - 1];

        for (const auto& track : target->getTracks())
        {
            const auto source = std::find_if (copied.m_tracks.begin(), copied.m_tracks.end(),
                                              [&] (const auto& entry) { return entry.first == track->getName(); });
            auto* mix = target->getTrackMix (bus, track->getId());

            if (source == copied.m_tracks.end() || mix == nullptr)
                continue;

            mix->m_volume = source->second.m_volume;
            mix->m_balance = source->second.m_balance;
            mix->m_inserts = source->second.m_inserts;
            ++matched;
        }

        auto& mixBus = rig.m_mixBuses[(size_t) bus - 1];
        mixBus.setMasterVolume (copied.m_master.m_volume);
        mixBus.setMasterBalance (copied.m_master.m_balance);
        mixBus.getMasterEffectChain() = copied.m_master.m_inserts;
    }

    // The masters are in the rig: rigChanged() saves and rebuilds the whole loaded playlist,
    // which picks up this song's new track mixes too (songChanged would only rebuild it twice)
    const auto result = toResult (m_core.rigChanged());

    juce::StringArray busNames;

    for (int bus = 1; bus <= numberOfMixBus; ++bus)
        if (buses[(size_t) bus - 1])
            busNames.add (rig.m_mixBuses[(size_t) bus - 1].getName());

    reportQuietly (result, "Mix of " + m_copiedMixSong + " pasted on " + song + " (" + busNames.joinIntoString (", ") + "): "
                               + juce::String (matched) + " track strip(s) and the master");
    changed();
    return result;
}

juce::Result Session::createSong (const juce::String& playlist, const juce::String& name)
{
    const auto result = toResult (m_core.addSong (str (playlist), str (name)));

    reportQuietly (result, "Song " + name + " created");

    if (result.wasOk())
        selectSong (playlist, name);

    changed();
    return result;
}

juce::Result Session::renameSong (const juce::String& playlist, const juce::String& oldName, const juce::String& newName)
{
    if (! canEdit())
        return juce::Result::fail ("Playback is active");

    const auto result = toResult (m_core.renameSong (str (playlist), str (oldName), str (newName)));

    if (result.wasOk() && m_playlist.equalsIgnoreCase (playlist) && m_song.equalsIgnoreCase (oldName))
        m_song = newName;

    reportQuietly (result, "Song renamed to " + newName);
    changed();
    return result;
}

juce::Result Session::deleteSong (const juce::String& playlist, const juce::String& name)
{
    if (! canEdit())
        return juce::Result::fail ("Playback is active");

    const auto result = toResult (m_core.removeSong (str (playlist), str (name)));

    reportQuietly (result, "Song " + name + " moved to the trash");
    changed();
    return result;
}

juce::Result Session::importWav (int trackId, const Bar& start, const juce::File& file)
{
    auto* song = getSelectedSong();

    if (song == nullptr)
        return juce::Result::fail ("No song selected");

    if (! canEdit())
        return juce::Result::fail ("Playback is active");

    auto* track = dynamic_cast<MBoxAudioTrack*> (song->getTrack (trackId));

    if (track == nullptr)
        return fail ("Track " + juce::String (trackId) + " is not an audio track");

    const auto previousStart = track->getAudioStart();
    const auto locatorBefore = song->getRightLocator();
    auto result = song->setAudioStart (trackId, start);

    if (result.wasOk())
        result = toResult (m_core.importAudioFile (str (m_playlist), str (m_song), trackId, str (file.getFullPathName())));

    if (result.failed())
        song->setAudioStart (trackId, previousStart);

    const auto locatorAfter = song->getRightLocator();
    reportQuietly (result, file.getFileName() + " placed at " + juce::String (start.toString())
                               + (locatorAfter != locatorBefore ? ", right locator moved to " + juce::String (locatorAfter.toString())
                                                                : juce::String()));
    changed();
    return result;
}

juce::Result Session::moveWav (int trackId, const Bar& start)
{
    auto* song = getSelectedSong();
    const auto locatorBefore = song != nullptr ? song->getRightLocator() : Bar {};
    const auto result = editSong ([&] (MBoxSong& s) { return s.setAudioStart (trackId, start); });

    if (result.wasOk())
        setStatus ("WAV moved to " + juce::String (start.toString())
                   + (song->getRightLocator() != locatorBefore ? ", right locator moved to " + juce::String (song->getRightLocator().toString())
                                                               : juce::String()));
    return result;
}

juce::Result Session::moveWavs (const std::vector<std::pair<int, Bar>>& starts, std::optional<Bar> rightLocator,
                                const juce::String& successMessage)
{
    return editSong ([&] (MBoxSong& song)
                     {
                         // Remembered first, so a failure leaves the song as it was
                         std::vector<std::pair<int, Bar>> previous;
                         const auto previousLocator = song.getRightLocator();

                         auto restore = [&]
                         {
                             for (const auto& [id, start] : previous)
                                 song.setAudioStart (id, start);

                             song.setRightLocator (previousLocator);
                         };

                         for (const auto& [trackId, start] : starts)
                         {
                             const auto* audio = dynamic_cast<const MBoxAudioTrack*> (song.getTrack (trackId));

                             if (audio == nullptr)
                             {
                                 restore();
                                 return juce::Result::fail ("No audio track " + juce::String (trackId));
                             }

                             previous.emplace_back (trackId, audio->getAudioStart());

                             if (auto result = song.setAudioStart (trackId, start); result.failed())
                             {
                                 restore();
                                 return result;
                             }
                         }

                         if (rightLocator.has_value())
                         {
                             if (auto result = song.setRightLocator (*rightLocator); result.failed())
                             {
                                 restore();
                                 return result;
                             }

                             song.extendRightLocatorToAudio();   // never before the end of a WAV
                         }

                         return juce::Result::ok();
                     },
                     successMessage);
}

juce::Result Session::saveAll()
{
    const auto result = toResult (m_core.save());
    report (result, "Saved");
    return result;
}

//==============================================================================
// Transport
//==============================================================================
juce::Result Session::play()
{
    if (getSelectedSong() == nullptr)
        return fail ("No song selected");

    if (! isSelectionLoaded())
        return fail ("Wait for " + m_song + " to finish loading");

    // In analysis mode, play only starts the analysis (pause and resume are refused)
    if (m_analysisMode)
    {
        if (! canStartAnalysis())
            return fail (isAnalysisBusy() ? "The analysis is running: Stop (S) ends it and keeps what was captured"
                                          : "Set the analysis end first: drag in the ruler from the red start");

        auto result = toResult (m_core.setAnalysisRange (str (m_playlist), str (m_song), m_cursor.toString(), m_analysisEnd->toString()));

        if (result.wasOk())
            result = toResult (m_core.setAnalysisEnabled (true));

        if (result.wasOk())
            result = toResult (m_core.startAnalysis());

        m_transport = m_core.getTransportInfo();
        m_analysisProgress = m_core.getAnalysisProgress();
        report (result, "Analysing bars " + juce::String (m_cursor.m_bar) + " to " + juce::String (m_analysisEnd->m_bar) + "...");
        changed();
        m_listeners.call ([] (Listener& l) { l.sessionAnalysisChanged(); });
        return result;
    }

    // Stopped: from the edit cursor. Paused: resume.
    const auto result = toResult (m_transport.m_state == "stopped" ? m_core.playFrom (m_cursor.toString()) : m_core.play());
    m_transport = m_core.getTransportInfo();
    report (result);
    changed();
    return result;
}

juce::Result Session::playFromCursor()
{
    if (m_analysisMode)
        return isAnalysisBusy() ? juce::Result::ok() : play();

    if (getSelectedSong() == nullptr)
        return fail ("No song selected");

    if (! isSelectionLoaded())
        return fail ("Wait for " + m_song + " to finish loading");

    const auto result = toResult (m_core.playFrom (m_cursor.toString()));
    m_transport = m_core.getTransportInfo();
    report (result);
    changed();
    return result;
}

void Session::pause()
{
    if (m_analysisMode)
    {
        setStatus ("Pause isn't available during an analysis: Stop (S) ends it and keeps what was captured", true);
        return;
    }

    m_core.pause();
    m_transport = m_core.getTransportInfo();
    changed();
}

void Session::stop()
{
    m_core.stop();
    m_transport = m_core.getTransportInfo();
    changed();
}

//==============================================================================
// Analysis
//==============================================================================
juce::String Session::getAnalysisModeBlocker() const
{
    if (m_song.isEmpty())
        return "Select a song first";

    if (m_transport.m_loading || ! isSelectionLoaded())
        return "Wait for " + m_song + " to finish loading";

    if (m_transport.m_state != "stopped")
        return "Stop playback first";

    if (m_core.isTunerOn())
        return "Close the tuner first: it silences its input";

    if (isAnalysisBusy())
        return "The previous analysis is still being saved";

    return {};
}

juce::Result Session::setAnalysisMode (bool on)
{
    if (on == m_analysisMode)
        return juce::Result::ok();

    if (on)
    {
        if (const auto blocker = getAnalysisModeBlocker(); blocker.isNotEmpty())
            return fail (blocker);

        if (const auto result = toResult (m_core.resetAnalysisConfiguration (str (m_playlist), str (m_song))); result.failed())
            return fail ("Analysis unavailable: " + result.getErrorMessage());

        m_analysisMode = true;
        m_analysisEnd.reset();
        setStatus ("Analysis: the red cursor is the start; drag in the ruler to set the end, then play");
    }
    else
    {
        // Leaving during the capture stops it: what was captured is kept
        if (isAnalysisCapturing())
            m_core.stop();

        m_analysisMode = false;
        m_analysisEnd.reset();

        if (isSelectionLoaded())
            m_core.setAnalysisEnabled (false);

        m_transport = m_core.getTransportInfo();
        setStatus (isAnalysisBusy() ? "Analysis stopped: saving what was captured..." : "Left analysis mode");
    }

    m_listeners.call ([] (Listener& l) { l.sessionAnalysisChanged(); });
    return juce::Result::ok();
}

std::optional<Bar> Session::constrainAnalysisEnd (const Bar& wanted)
{
    auto* song = getSelectedSong();

    if (song == nullptr)
        return std::nullopt;

    const auto timeline = song->getTimeline();
    const auto startTicks = timeline.barToTicks (m_cursor);
    const auto barLength = timeline.barToTicks (Bar { m_cursor.m_bar + 1, 1, 1, 0 }) - timeline.barToTicks (Bar { m_cursor.m_bar, 1, 1, 0 });
    const auto minTicks = startTicks + barLength;
    const auto maxTicks = timeline.barToTicks (song->getRightLocator());

    if (startTicks < timeline.barToTicks (song->getLeftLocator()) || minTicks > maxTicks || ! timeline.isValidPosition (wanted))
        return std::nullopt;

    const auto ticks = timeline.barToTicks (wanted);

    if (ticks < minTicks)
        return timeline.ticksToBar (minTicks);

    if (ticks > maxTicks)
        return song->getRightLocator();

    return wanted;
}

juce::Result Session::setAnalysisEnd (std::optional<Bar> end)
{
    if (! m_analysisMode)
        return fail ("Not in analysis mode");

    if (isAnalysisBusy())
        return fail ("The analysis is running");

    if (! end.has_value())
    {
        m_analysisEnd.reset();
        m_core.setAnalysisEnabled (false);
    }
    else
    {
        const auto valid = constrainAnalysisEnd (*end);

        if (! valid.has_value() || *valid != *end)
            return fail ("The analysis needs at least a bar between its start and end, inside the song's locators");

        if (const auto result = toResult (m_core.setAnalysisRange (str (m_playlist), str (m_song), m_cursor.toString(), end->toString()));
            result.failed())
            return fail (result.getErrorMessage());

        m_core.setAnalysisEnabled (true);
        m_analysisEnd = end;
        setStatus ("Analysis from " + positionText (m_cursor) + " to " + positionText (*end) + ": play to start");
    }

    m_listeners.call ([] (Listener& l) { l.sessionAnalysisChanged(); });
    changed();
    return juce::Result::ok();
}

bool Session::canStartAnalysis() const
{
    return m_analysisMode && m_analysisEnd.has_value() && m_transport.m_state == "stopped" && ! isAnalysisBusy();
}

bool Session::isAnalysisCapturing() const noexcept
{
    return m_analysisState == MBoxAnalysisState::Preparing || m_analysisState == MBoxAnalysisState::Ready
        || m_analysisState == MBoxAnalysisState::Capturing;
}

bool Session::isAnalysisBusy() const noexcept
{
    return isAnalysisCapturing() || m_analysisState == MBoxAnalysisState::Draining
        || m_analysisState == MBoxAnalysisState::Finalizing || m_analysisState == MBoxAnalysisState::Persisting;
}

juce::Result Session::setTrackInstrument (int trackId, MBoxInstrumentType instrument)
{
    if (! canEdit())
        return juce::Result::fail ("Playback is active");

    const auto result = toResult (m_core.setTrackInstrument (trackId, instrument));
    report (result);
    return result;
}

void Session::showAnalysisResults (std::int64_t sessionId)
{
    m_listeners.call ([sessionId] (Listener& l) { l.showAnalysisResults (sessionId); });
}

void Session::showAnalysisProfile (std::int64_t profileId)
{
    m_listeners.call ([profileId] (Listener& l) { l.showAnalysisProfile (profileId); });
}

bool Session::isPlaying() const
{
    return m_transport.m_state == "playing";
}

bool Session::isPaused() const
{
    return m_transport.m_state == "paused";
}

std::optional<std::int64_t> Session::getPlayheadFrames() const
{
    if (! isSelectionLoaded() || m_transport.m_state == "stopped")
        return std::nullopt;

    auto* engine = m_core.getAudioEngine();

    if (engine == nullptr)
        return std::nullopt;

    const auto status = engine->getRenderer().getStatus();

    if (status.m_state == TransportState::Stopped)
        return std::nullopt;

    return status.m_position;
}

//==============================================================================
// Tuner
//==============================================================================
juce::Result Session::setTunerOn (bool on)
{
    const auto result = toResult (on ? m_core.setTunerOn() : m_core.setTunerOff());

    if (result.failed())
        report (result);
    else if (on)
        setStatus ("Tuner on input " + juce::String (getTunerInput()) + ": it is muted on every output until the tuner closes");
    else
        setStatus ("Tuner closed: input " + juce::String (getTunerInput()) + " is back on its outputs");

    return result;
}

juce::Result Session::selectTunerInput (int input)
{
    const auto result = toResult (m_core.selectTunerInput (input));
    report (result, "Tuner on input " + juce::String (input) + ": it is muted on every output until the tuner closes");
    return result;
}

bool Session::isTunerOn() const    { return m_core.isTunerOn(); }
int Session::getTunerInput() const { return m_core.getTunerInput(); }

juce::File Session::getDataDirectory() const
{
    return MBoxStorage::getDefaultDataDirectory();
}
