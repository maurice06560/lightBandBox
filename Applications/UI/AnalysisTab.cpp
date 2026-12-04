#include "AnalysisTab.h"
#include "AnalysisHelpers.h"

namespace
{
    juce::String aggregationText (const MBoxAnalysisAggregationConfiguration& a)
    {
        juce::String text;

        switch (a.m_mode)
        {
            case MBoxAnalysisAggregationMode::TimeInterval:
                text = a.m_interval < 1.0 ? juce::String (juce::roundToInt (a.m_interval * 1000.0)) + " ms" : juce::String (a.m_interval, 1) + " s";
                break;
            case MBoxAnalysisAggregationMode::TickInterval: text = juce::String ((int) a.m_interval) + " ticks"; break;
            case MBoxAnalysisAggregationMode::Beat:         text = a.m_interval <= 1.0 ? juce::String ("per beat") : "every " + juce::String ((int) a.m_interval) + " beats"; break;
            case MBoxAnalysisAggregationMode::Measure:      text = a.m_interval <= 1.0 ? juce::String ("per bar") : "every " + juce::String ((int) a.m_interval) + " bars"; break;
            case MBoxAnalysisAggregationMode::SongSection:  text = "per section"; break;
            case MBoxAnalysisAggregationMode::CompleteRange: text = "whole range"; break;
        }

        return a.m_storeFullSpectrum ? text + " (with spectrum)" : text;
    }

    // "17" at a bar's start, "17.3" on a beat, the full position otherwise
    juce::String shortPosition (const Bar& bar)
    {
        if (bar.m_beat == 1 && bar.m_division == 1 && bar.m_tick == 0)
            return juce::String (bar.m_bar);

        if (bar.m_division == 1 && bar.m_tick == 0)
            return juce::String (bar.m_bar) + "." + juce::String (bar.m_beat);

        return UIHelpers::positionText (bar);
    }
}

//==============================================================================
AnalysisTab::AnalysisTab (Session& session)
    : m_session (session)
{
    for (auto* c : std::initializer_list<juce::Component*> { &m_configurationTitle, &m_summary, &m_taps, &m_profiles,
                                                              &m_sessionsTitle, &m_sessions, &m_open, &m_delete, &m_deleteAll })
        addAndMakeVisible (c);

    addChildComponent (m_placeholder);
    m_summary.setJustificationType (juce::Justification::topLeft);
    m_summary.setMinimumHorizontalScale (1.0f);
    m_summary.setColour (juce::Label::textColourId, ui::LookAndFeel::getShared().getPalette().text);

    m_taps.setEmptyText ("No capture points");
    m_taps.onCellClicked = [this] (int row, int column)
    {
        if (column == 3 && juce::isPositiveAndBelow (row, (int) m_tapProfiles.size()) && m_tapProfiles[(size_t) row] > 0)
            m_session.showAnalysisProfile (m_tapProfiles[(size_t) row]);
    };

    m_profiles.setTooltip ("The instrument profiles: what each measures, its bands and settings");
    m_profiles.onClick = [this] { m_session.showAnalysisProfile (0); };

    m_sessions.setEmptyText ("No analysis yet. Use the Analysis button in the top bar.");
    m_sessions.onRowDoubleClicked = [this] (int) { openSelected(); };
    m_sessions.onSelectionChanged = [this] (int row)
    {
        const auto& rows = m_sessions.getRows();
        const auto ok = juce::isPositiveAndBelow (row, (int) rows.size());
        m_open.setEnabled (ok && rows[(size_t) row].m_highlighted);   // completed sessions are marked
        m_delete.setEnabled (ok && ! m_session.isAnalysisBusy());
    };

    m_open.setTooltip ("Show the selected session's results (or double-click it)");
    m_delete.setTooltip ("Delete the selected session and its results");
    m_deleteAll.setTooltip ("Delete every analysis session of this song");
    m_open.onClick = [this] { openSelected(); };
    m_delete.onClick = [this] { deleteSelected(); };
    m_deleteAll.onClick = [this] { deleteAll(); };
    m_open.setEnabled (false);
    m_delete.setEnabled (false);

    m_session.addListener (this);
}

AnalysisTab::~AnalysisTab()
{
    m_session.removeListener (this);
}

//==============================================================================
void AnalysisTab::sessionChanged()
{
    // Only what this tab shows: another song, or the analysis moving on
    if (m_session.getSelectedPlaylistName() != m_shownPlaylist || m_session.getSelectedSongName() != m_shownSong)
        markDirty();
}

void AnalysisTab::sessionAnalysisChanged()
{
    if (m_session.getAnalysisState() != m_shownState)
        markDirty();
}

void AnalysisTab::sessionAnalysisCompleted (std::int64_t)
{
    markDirty();
}

void AnalysisTab::markDirty()
{
    m_dirty = true;

    if (isShowing())
        refresh();
}

void AnalysisTab::visibilityChanged()
{
    if (isVisible() && m_dirty)
        refresh();
}

//==============================================================================
void AnalysisTab::refresh()
{
    m_dirty = false;
    m_shownPlaylist = m_session.getSelectedPlaylistName();
    m_shownSong = m_session.getSelectedSongName();
    m_shownState = m_session.getAnalysisState();

    auto& core = m_session.getCore();
    auto* song = m_session.getSelectedSong();

    for (int i = 0; i < getNumChildComponents(); ++i)
        getChildComponent (i)->setVisible (song != nullptr);

    m_placeholder.setVisible (song == nullptr);

    if (song == nullptr)
        return;

    const auto playlist = m_shownPlaylist.toStdString();
    const auto songName = m_shownSong.toStdString();
    const auto configuration = core.getAnalysisConfiguration (playlist, songName);

    if (configuration.m_configurationId == 0 && configuration.m_taps.empty())
    {
        m_summary.setText ("Analysis is unavailable: the analysis database couldn't be opened.", juce::dontSendNotification);
        m_taps.setRows ({});
        m_sessions.setRows ({});
        return;
    }

    // Summary
    Bar start, end;
    juce::String range = "not set";

    if (m_session.isAnalysisMode())
        range = UIHelpers::positionText (m_session.getAnalysisStart()) + "  to  "
              + (m_session.getAnalysisEnd().has_value() ? UIHelpers::positionText (*m_session.getAnalysisEnd()) : juce::String ("(drag in the ruler)"));
    else if (Bar::fromString (configuration.m_start, start) && Bar::fromString (configuration.m_end, end))
        range = UIHelpers::positionText (start) + " to " + UIHelpers::positionText (end);

    juce::StringArray aggregations;

    for (const auto& a : configuration.m_aggregations)
        aggregations.add (aggregationText (a));

    m_summary.setText ("Range: " + range + "\nFrames: " + aggregations.joinIntoString (", ") + "\nMasking: "
                           + juce::String ((int) configuration.m_crossTrack.size()) + " pairs of tracks after inserts (bus 1)",
                       juce::dontSendNotification);
    m_summary.setTooltip ("Instruments are set per track in the Track tab. Click a profile to see it.");

    // Taps, grouped by track as configured (masters last)
    std::map<std::int64_t, juce::String> profileNames;

    for (const auto& profile : core.getAnalysisProfiles())
        profileNames[profile.m_profileId] = juce::String (profile.m_name);

    std::vector<AnalysisTable::Row> tapRows;
    m_tapProfiles.clear();

    for (const auto& tap : configuration.m_taps)
    {
        if (! tap.m_enabled)
            continue;

        AnalysisTable::Row row;
        const auto profileName = profileNames.count (tap.m_profileId) > 0 ? profileNames[tap.m_profileId] : juce::String ("#") + juce::String (tap.m_profileId);
        row.m_cells = { { juce::String (tap.m_sourceName) },
                        { AnalysisHelpers::pointName (tap.m_analysisPoint), {}, "Measures " + AnalysisHelpers::pointDescription (tap.m_analysisPoint) },
                        { AnalysisHelpers::instrumentName (tap.m_instrumentType) },
                        { profileName, {}, "Show the " + profileName + " profile", {}, true },
                        { juce::String (tap.m_bus) } };
        tapRows.push_back (std::move (row));
        m_tapProfiles.push_back (tap.m_profileId);
    }

    m_taps.setRows (std::move (tapRows));

    // Sessions, newest first
    const auto& palette = ui::LookAndFeel::getShared().getPalette();
    const auto timeline = song->getTimeline();
    const auto progress = m_session.getAnalysisProgress();
    std::vector<AnalysisTable::Row> sessionRows;

    for (const auto& info : core.getAnalysisSessions (playlist, songName))
    {
        juce::String state;
        juce::Colour colour = palette.text;
        const auto running = m_session.isAnalysisBusy() && progress.m_sessionId == info.m_sessionId;

        switch (info.m_state)
        {
            case MBoxAnalysisState::Completed:
                state = info.m_quality == MBoxAnalysisQuality::Incomplete    ? "Stopped early"
                      : info.m_quality == MBoxAnalysisQuality::Discontinuous ? "Done, with dropouts"
                                                                             : "Done";
                break;
            case MBoxAnalysisState::Cancelled: state = "Cancelled"; colour = palette.textDim; break;
            case MBoxAnalysisState::Failed:    state = "Failed"; colour = palette.accentWarm; break;
            case MBoxAnalysisState::Idle:
            case MBoxAnalysisState::Preparing:
            case MBoxAnalysisState::Ready:
            case MBoxAnalysisState::Capturing:
            case MBoxAnalysisState::Draining:
            case MBoxAnalysisState::Finalizing:
            case MBoxAnalysisState::Persisting:
                state = running ? "Running" : "Interrupted";
                colour = running ? palette.accentWarm : palette.textDim;
                break;
        }

        const auto bars = shortPosition (timeline.ticksToBar (info.m_startTick)) + " - " + shortPosition (timeline.ticksToBar (info.m_endTick));

        AnalysisTable::Row row;
        row.m_id = info.m_sessionId;
        row.m_highlighted = info.m_state == MBoxAnalysisState::Completed;
        row.m_marker = palette.accent;
        row.m_cells = { { AnalysisHelpers::dateText (info.m_createdAt) },
                        { bars },
                        { state, colour, juce::String (info.m_errorMessage) } };
        sessionRows.push_back (std::move (row));
    }

    m_sessions.setRows (std::move (sessionRows));
    m_open.setEnabled (false);
    m_delete.setEnabled (false);
    m_deleteAll.setEnabled (! m_sessions.getRows().empty() && ! m_session.isAnalysisBusy());
    resized();
}

//==============================================================================
void AnalysisTab::openSelected()
{
    const auto row = m_sessions.getSelectedRow();
    const auto& rows = m_sessions.getRows();

    if (juce::isPositiveAndBelow (row, (int) rows.size()) && rows[(size_t) row].m_highlighted)
        m_session.showAnalysisResults (rows[(size_t) row].m_id);
}

void AnalysisTab::deleteSelected()
{
    const auto row = m_sessions.getSelectedRow();
    const auto& rows = m_sessions.getRows();

    if (! juce::isPositiveAndBelow (row, (int) rows.size()))
        return;

    const auto sessionId = rows[(size_t) row].m_id;
    const auto options = juce::MessageBoxOptions().withIconType (juce::MessageBoxIconType::WarningIcon)
                                                  .withTitle ("Delete this analysis?")
                                                  .withMessage ("Its results are deleted too. This can't be undone.")
                                                  .withButton ("Delete", 1)
                                                  .withButton ("Cancel", 0)
                                                  .withAssociatedComponent (this);

    juce::AlertWindow::showAsync (options, [safe = juce::Component::SafePointer<AnalysisTab> (this), sessionId] (int result)
    {
        if (safe == nullptr || result != 1)
            return;

        const auto outcome = safe->m_session.getCore().deleteAnalysisSession (sessionId);
        safe->m_session.report (outcome.wasOk() ? juce::Result::ok() : juce::Result::fail (juce::String (outcome.m_message)), "Analysis deleted");
        safe->markDirty();
    });
}

void AnalysisTab::deleteAll()
{
    std::vector<std::int64_t> ids;

    for (const auto& row : m_sessions.getRows())
        ids.push_back (row.m_id);

    if (ids.empty())
        return;

    const auto options = juce::MessageBoxOptions().withIconType (juce::MessageBoxIconType::WarningIcon)
                                                  .withTitle ("Delete every analysis of " + m_shownSong + "?")
                                                  .withMessage (juce::String ((int) ids.size()) + " session(s) and their results are deleted. This can't be undone.")
                                                  .withButton ("Delete all", 1)
                                                  .withButton ("Cancel", 0)
                                                  .withAssociatedComponent (this);

    juce::AlertWindow::showAsync (options, [safe = juce::Component::SafePointer<AnalysisTab> (this), ids] (int result)
    {
        if (safe == nullptr || result != 1)
            return;

        for (auto id : ids)
            safe->m_session.getCore().deleteAnalysisSession (id);

        safe->m_session.setStatus ("Analysis sessions deleted");
        safe->markDirty();
    });
}

//==============================================================================
void AnalysisTab::resized()
{
    auto area = getLocalBounds();
    m_placeholder.setBounds (area.withHeight (60));

    auto titleRow = area.removeFromTop (26);
    m_profiles.setBounds (titleRow.removeFromRight (100).reduced (0, 1));
    m_configurationTitle.setBounds (titleRow);
    m_summary.setBounds (area.removeFromTop (46));
    area.removeFromTop (4);

    // The taps and the sessions share what's left (the taps up to what they need)
    const auto fixed = 10 + 20 + 6 + 32;
    const auto tables = juce::jmax (180, area.getHeight() - fixed);
    const auto tapsNeed = 26 + 24 * (int) m_taps.getRows().size() + 4;
    m_taps.setBounds (area.removeFromTop (juce::jlimit (90, juce::jmax (90, tables - 100), juce::jmin (tapsNeed, tables * 6 / 10))));
    area.removeFromTop (10);

    m_sessionsTitle.setBounds (area.removeFromTop (20));
    auto buttons = area.removeFromBottom (32);
    area.removeFromBottom (6);
    m_sessions.setBounds (area);

    m_open.setBounds (buttons.removeFromLeft (80).reduced (0, 2));
    buttons.removeFromLeft (6);
    m_delete.setBounds (buttons.removeFromLeft (80).reduced (0, 2));
    m_deleteAll.setBounds (buttons.removeFromRight (90).reduced (0, 2));
}
