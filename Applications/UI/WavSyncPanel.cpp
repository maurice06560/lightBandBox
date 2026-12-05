#include "WavSyncPanel.h"

namespace
{
    constexpr double showAfterMs = 100.0;   // quicker analyses go straight to the results

    juce::String songKeyOf (const Session& session)
    {
        return session.getSelectedPlaylistName() + "/" + session.getSelectedSongName();
    }

    juce::String msText (double ms)
    {
        return (ms > 0.0 ? "+" : "") + juce::String (ms, 1) + " ms";
    }
}

//==============================================================================
WavSyncPanel::WavSyncPanel (Session& session, WavSync::Request request)
    : m_session (session),
      m_songKey (songKeyOf (session)),
      m_signature (request.m_timeline.getSignatureAtBar (request.m_cursor.m_bar)),
      m_job (std::make_shared<Job>())
{
    addAndMakeVisible (m_title);
    addAndMakeVisible (m_left);
    addAndMakeVisible (m_right);
    m_left.onClick = [this] { close(); };   // Cancel (stops a running analysis) or Keep
    m_right.onClick = [this] { m_state == State::Applied ? revert() : apply(); };

    if (auto* song = session.getSelectedSong())
        m_originalRightLocator = song->getRightLocator();

    setVisible (false);   // until 100 ms have passed, or the results are in
    setSize (width, headerHeight + 40 + footerHeight);
    updateButtons();
    m_session.addListener (this);

    m_startedMs = juce::Time::getMillisecondCounterHiRes();
    startTimer (20);

    juce::Thread::launch ([job = m_job, toAnalyse = std::move (request), safe = juce::Component::SafePointer<WavSyncPanel> (this)]
    {
        auto analysed = WavSync::analyse (toAnalyse, &job->m_cancelled);

        if (job->m_cancelled.load())
            return;

        juce::MessageManager::callAsync ([safe, job, results = std::move (analysed)]() mutable
        {
            if (safe != nullptr && ! job->m_cancelled.load())
                safe->finished (std::move (results));
        });
    });
}

WavSyncPanel::~WavSyncPanel()
{
    m_job->m_cancelled = true;
    m_session.removeListener (this);
}

//==============================================================================
juce::Rectangle<int> WavSyncPanel::getPreferredBounds() const
{
    const auto rows = m_state == State::Computing ? 2 : juce::jmax (1, (int) m_results.size());
    return { getX(), getY(), width, headerHeight + rows * rowHeight + 8 + footerHeight };
}

void WavSyncPanel::timerCallback()
{
    if (m_state == State::Computing && ! isVisible()
        && juce::Time::getMillisecondCounterHiRes() - m_startedMs >= showAfterMs)
        setVisible (true);

    if (m_state == State::Computing)
        repaint();   // the dots
    else
        stopTimer();
}

void WavSyncPanel::finished (std::vector<WavSync::TrackResult> results)
{
    m_results = std::move (results);
    m_state = State::Results;
    stopTimer();

    const auto toMove = std::count_if (m_results.begin(), m_results.end(), [] (const auto& r) { return r.shouldMove(); });

    if (m_results.empty())
        setMessage ("No audible WAV to analyse.", false);
    else if (toMove == 0)
        setMessage ("Nothing to move: the WAVs that could be measured are on the grid.", false);
    else
        setMessage ("Apply moves " + juce::String ((int) toMove) + " WAV(s); you can play before keeping or reverting.", false);

    setBounds (getPreferredBounds());
    updateButtons();
    setVisible (true);
    toFront (false);
}

//==============================================================================
bool WavSyncPanel::startsUnchanged() const
{
    auto* song = const_cast<Session&> (m_session).getSelectedSong();

    if (song == nullptr)
        return false;

    for (const auto& r : m_results)
    {
        const auto* audio = dynamic_cast<const MBoxAudioTrack*> (song->getTrack (r.m_trackId));

        if (audio == nullptr || audio->getAudioStart() != r.m_originalStart)
            return false;
    }

    return true;
}

void WavSyncPanel::apply()
{
    if (! startsUnchanged())
    {
        setMessage ("The WAVs changed since the analysis: close and sync again.", true);
        return;
    }

    std::vector<std::pair<int, Bar>> newStarts, originals;

    for (const auto& r : m_results)
        if (r.shouldMove())
        {
            newStarts.emplace_back (r.m_trackId, *r.m_newStart);
            originals.emplace_back (r.m_trackId, r.m_originalStart);
        }

    if (auto* song = m_session.getSelectedSong())
        m_originalRightLocator = song->getRightLocator();

    const auto result = m_session.moveWavs (newStarts, std::nullopt, "WAV sync: " + juce::String ((int) newStarts.size()) + " WAV(s) moved");

    if (result.failed())
    {
        setMessage (result.getErrorMessage(), true);
        return;
    }

    m_originalStarts = std::move (originals);
    m_state = State::Applied;
    setMessage ("Applied. Play to check, then Keep or Revert.", false);
    updateButtons();
}

void WavSyncPanel::revert()
{
    const auto result = m_session.moveWavs (m_originalStarts, m_originalRightLocator, "WAV sync reverted");

    if (result.failed())
    {
        setMessage (result.getErrorMessage(), true);
        return;
    }

    close();
}

void WavSyncPanel::close()
{
    if (m_closing)
        return;

    m_closing = true;
    m_job->m_cancelled = true;
    setVisible (false);

    juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<WavSyncPanel> (this)]
    {
        if (safe != nullptr && safe->onClose)
            safe->onClose();
    });
}

void WavSyncPanel::sessionChanged()
{
    // Another song: the results (and Revert) are about the previous one
    if (songKeyOf (m_session) != m_songKey || m_session.getSelectedSong() == nullptr)
        close();
}

//==============================================================================
void WavSyncPanel::setMessage (const juce::String& text, bool isError)
{
    m_message = text;
    m_messageIsError = isError;
    repaint();
}

void WavSyncPanel::updateButtons()
{
    switch (m_state)
    {
        case State::Computing:
            m_left.setButtonText ("Cancel");
            m_right.setButtonText ("Apply");
            m_right.setEnabled (false);
            break;

        case State::Results:
            m_left.setButtonText ("Cancel");
            m_right.setButtonText ("Apply");
            m_right.setEnabled (std::any_of (m_results.begin(), m_results.end(), [] (const auto& r) { return r.shouldMove(); }));
            break;

        case State::Applied:
            m_left.setButtonText ("Keep");
            m_right.setButtonText ("Revert");
            m_right.setVariant (ui::Button::Variant::Warm);
            m_right.setEnabled (true);
            break;
    }
}

//==============================================================================
void WavSyncPanel::mouseDown (const juce::MouseEvent& e)
{
    m_dragger.startDraggingComponent (this, e);
}

void WavSyncPanel::mouseDrag (const juce::MouseEvent& e)
{
    m_dragger.dragComponent (this, e, nullptr);

    // Keep it inside the arrangement
    if (auto* parent = getParentComponent())
        setTopLeftPosition (juce::jlimit (0, juce::jmax (0, parent->getWidth() - getWidth()), getX()),
                            juce::jlimit (0, juce::jmax (0, parent->getHeight() - getHeight()), getY()));
}

void WavSyncPanel::resized()
{
    auto area = getLocalBounds().reduced (20, 14);
    m_title.setBounds (area.removeFromTop (28));

    auto buttons = getLocalBounds().reduced (20, 14).removeFromBottom (32);
    m_right.setBounds (buttons.removeFromRight (110));
    buttons.removeFromRight (10);
    m_left.setBounds (buttons.removeFromRight (110));
}

void WavSyncPanel::paint (juce::Graphics& g)
{
    auto& theme = ui::getTheme (*this);
    const auto& palette = theme.getPalette();
    const auto card = getLocalBounds().toFloat();

    // A shadow-like rim, the card, its border
    g.setColour (juce::Colours::black.withAlpha (0.35f));
    g.fillRoundedRectangle (card, 8.0f);
    theme.drawBackground (g, card.reduced (2.0f));
    g.setColour (palette.accent.withAlpha (0.6f));
    g.drawRoundedRectangle (card.reduced (2.0f), 6.0f, 1.0f);

    auto area = getLocalBounds().reduced (20, 14);
    area.removeFromTop (28);

    g.setFont (juce::FontOptions (13.0f));
    g.setColour (palette.textDim);
    g.drawText ("Unmuted WAVs, 2 bars each way from the edit cursor, against the metronome grid",
                area.removeFromTop (20), juce::Justification::centredLeft);
    area.removeFromTop (8);

    if (m_state == State::Computing)
    {
        const auto dots = (int) (juce::Time::getMillisecondCounter() / 300) % 4;
        g.setFont (juce::FontOptions (16.0f));
        g.setColour (palette.text);
        g.drawText ("Wait a minute" + juce::String::repeatedString (".", dots), area.removeFromTop (rowHeight * 2),
                    juce::Justification::centred);
        return;
    }

    // Columns
    auto columns = [] (juce::Rectangle<int> row)
    {
        std::array<juce::Rectangle<int>, 5> c;
        c[0] = row.removeFromLeft (170);   // track
        c[1] = row.removeFromLeft (70);    // transients
        c[2] = row.removeFromLeft (64);    // on grid
        c[3] = row.removeFromLeft (100);   // move
        c[4] = row;                        // ms or note
        return c;
    };

    {
        const auto c = columns (area.removeFromTop (rowHeight));
        g.setFont (juce::FontOptions (11.0f, juce::Font::bold));
        g.setColour (palette.textDim);
        g.drawText ("TRACK", c[0], juce::Justification::centredLeft);
        g.drawText ("HITS", c[1], juce::Justification::centredLeft);
        g.drawText ("ON GRID", c[2], juce::Justification::centredLeft);
        g.drawText ("MOVE", c[3], juce::Justification::centredLeft);
        g.drawText (m_state == State::Applied ? "STATUS" : "", c[4], juce::Justification::centredLeft);
        g.setColour (palette.panelBorder);
        g.drawHorizontalLine (c[0].getBottom() - 1, (float) area.getX(), (float) area.getRight());
    }

    for (const auto& r : m_results)
    {
        const auto c = columns (area.removeFromTop (rowHeight));
        const auto moves = r.shouldMove();
        const auto measured = r.m_newStart.has_value();

        g.setFont (juce::FontOptions (13.0f));
        g.setColour (measured ? palette.text : palette.textDim);
        g.drawFittedText (r.m_name, c[0].withTrimmedRight (8), juce::Justification::centredLeft, 1);
        g.drawText (juce::String (r.m_numTransients), c[1], juce::Justification::centredLeft);
        g.drawText (r.m_numTransients > 0 && r.m_onGrid > 0.0 ? juce::String (juce::roundToInt (r.m_onGrid * 100.0)) + "%" : "-",
                    c[2], juce::Justification::centredLeft);

        if (measured)
        {
            g.setFont (juce::FontOptions (juce::Font::getDefaultMonospacedFontName(), 13.0f, juce::Font::bold));
            g.setColour (moves ? palette.accent : palette.textDim);
            g.drawText (moves ? WavSync::deltaText (r.m_deltaTicks, m_signature) : juce::String ("0 0 0 0"), c[3], juce::Justification::centredLeft);
        }

        g.setFont (juce::FontOptions (12.0f));
        g.setColour (palette.textDim);
        juce::String detail;

        if (m_state == State::Applied && moves)
            detail = "moved " + msText (r.m_deltaMs);
        else if (moves)
            detail = msText (r.m_deltaMs);
        else if (measured)
            detail = "aligned";

        if (r.m_note.isNotEmpty())
            detail = detail.isEmpty() ? r.m_note : detail + " (" + r.m_note + ")";

        g.drawFittedText (detail, c[4], juce::Justification::centredLeft, 1);
    }

    // The message line, above the buttons
    auto footer = getLocalBounds().reduced (20, 14).removeFromBottom (32);
    footer.removeFromRight (240);
    g.setFont (juce::FontOptions (12.0f));
    g.setColour (m_messageIsError ? palette.accentWarm : palette.textDim);
    g.drawFittedText (m_message, footer, juce::Justification::centredLeft, 2);
}
