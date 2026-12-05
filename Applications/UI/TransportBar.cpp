#include "TransportBar.h"
#include "TempoMap.h"

TransportBar::TransportBar (Session& session)
    : m_session (session)
{
    for (auto* c : std::initializer_list<juce::Component*> { &m_browserToggle, &m_editorToggle, &m_mixerToggle, &m_play, &m_stop, &m_metronome, &m_songTitle, &m_songCaption, &m_mixBus,
                                                              &m_position, &m_time, &m_tempo, &m_signature,
                                                              &m_positionCaption, &m_timeCaption, &m_tempoCaption, &m_signatureCaption,
                                                              &m_save, &m_banks, &m_audio, &m_tuner, &m_analysis })
        addAndMakeVisible (c);

    for (auto* caption : { &m_positionCaption, &m_timeCaption, &m_tempoCaption, &m_signatureCaption })
        caption->setJustificationType (juce::Justification::centred);

    m_mixBus.setJustificationType (juce::Justification::centredRight);
    m_mixBus.setTooltip ("The mix bus the mixer shows and edits");

    m_browserToggle.setTooltip ("Show / hide the playlists (A or Cmd-1)");
    m_editorToggle.setTooltip ("Show / hide the editor (D or Cmd-2)");
    m_mixerToggle.setTooltip ("Show / hide the mixer and submixes (X or Cmd-3)");
    m_browserToggle.onClick = [this] { if (onToggleBrowser != nullptr) onToggleBrowser(); };
    m_editorToggle.onClick = [this] { if (onToggleEditor != nullptr) onToggleEditor(); };
    m_mixerToggle.onClick = [this] { if (onToggleMixer != nullptr) onToggleMixer(); };

    m_play.setTooltip ("Play from the edit cursor / pause / resume (space); Ctrl-Space restarts from the edit cursor");
    m_stop.setTooltip ("Stop (S); the next play starts again from the edit cursor");
    m_metronome.setTooltip ("Metronome on/off for this song (the count-in only setting is in the Song editor)");
    m_save.setTooltip ("Changes are saved automatically about a second later; this saves at once (Cmd-S)");
    m_banks.setTooltip ("Edit the banks and their effect chains");
    m_audio.setTooltip ("Choose the audio device");
    m_tuner.setTooltip ("Tuner: the chosen input goes to the tuner only while it is open");

    m_play.onClick = [this] { togglePlayPause(); };
    m_stop.onClick = [this] { stop(); };
    m_metronome.onClick = [this]
    {
        const auto on = m_metronome.getToggleState();

        if (m_session.setMetronomeState (on ? MetronomeState::On : MetronomeState::Off).failed())
            sessionChanged();   // put the button back
    };

    m_save.onClick  = [this] { m_session.saveAll(); };
    m_banks.onClick = [this] { if (onShowBanks != nullptr) onShowBanks(); };
    m_audio.onClick = [this] { if (onShowAudioDevice != nullptr) onShowAudioDevice(); };
    m_tuner.onClick = [this]
    {
        m_tuner.setToggleState (! m_tuner.getToggleState(), juce::dontSendNotification);   // the tuner sets it

        if (onToggleTuner != nullptr)
            onToggleTuner();
    };

    m_analysis.setTooltip ("Analysis: measure a range of the song. The red cursor is the start; drag in the ruler to set the end, "
                           "then play. Stop ends it early and keeps what was captured.");
    m_analysis.onClick = [this]
    {
        const auto wanted = m_analysis.getToggleState();
        m_analysis.setToggleState (m_session.isAnalysisMode(), juce::dontSendNotification);   // the session sets it

        if (wanted && ! m_session.isAnalysisMode())
            m_session.setAnalysisMode (true);
        else if (! wanted && m_session.isAnalysisMode())
            leaveAnalysisMode();
    };

    m_session.addListener (this);
    sessionChanged();
    startTimerHz (30);
}

TransportBar::~TransportBar()
{
    m_session.removeListener (this);
}

void TransportBar::setPanelsShown (bool browser, bool editor, bool mixer)
{
    m_mixerToggle.setToggleState (mixer, juce::dontSendNotification);
    m_browserToggle.setToggleState (browser, juce::dontSendNotification);
    m_editorToggle.setToggleState (editor, juce::dontSendNotification);
}

void TransportBar::setTunerShown (bool shown)
{
    m_tuner.setToggleState (shown, juce::dontSendNotification);
}

void TransportBar::togglePlayPause()
{
    // In analysis mode: play starts the analysis; nothing pauses it
    if (m_session.isAnalysisMode())
    {
        if (! m_session.isAnalysisBusy())
            m_session.play();

        return;
    }

    if (m_session.isPlaying())
        m_session.pause();
    else
        m_session.play();
}

void TransportBar::stop()
{
    m_session.stop();
}

void TransportBar::leaveAnalysisMode()
{
    if (! m_session.isAnalysisCapturing())
    {
        m_session.setAnalysisMode (false);
        return;
    }

    const auto options = juce::MessageBoxOptions().withIconType (juce::MessageBoxIconType::QuestionIcon)
                                                  .withTitle ("Stop the analysis?")
                                                  .withMessage ("The results captured so far are kept.")
                                                  .withButton ("Stop", 1)
                                                  .withButton ("Continue", 0)
                                                  .withAssociatedComponent (this);
    juce::AlertWindow::showAsync (options, [safe = juce::Component::SafePointer<TransportBar> (this)] (int result)
    {
        if (safe != nullptr && result == 1)
            safe->m_session.setAnalysisMode (false);
    });
}

TransportBar::WarmToggle::WarmToggle (const juce::String& text, ui::Button::Variant variant, bool isToggle)
    : ui::Button (text, variant, isToggle)
{
    setColour (buttonOnColourId, ui::getTheme (*this).getPalette().accentWarm);
}

void TransportBar::WarmToggle::lookAndFeelChanged()
{
    ui::Button::lookAndFeelChanged();
    setColour (buttonOnColourId, ui::getTheme (*this).getPalette().accentWarm);
}

void TransportBar::paint (juce::Graphics& g)
{
    const auto& palette = ui::getTheme (*this).getPalette();
    const auto area = getLocalBounds().toFloat();

    g.setGradientFill (juce::ColourGradient (palette.bgTop.brighter (0.06f), 0.0f, 0.0f,
                                             palette.panelFill, 0.0f, area.getBottom(), false));
    g.fillRect (area);
    g.setColour (juce::Colours::black.withAlpha (0.6f));
    g.fillRect (area.withTop (area.getBottom() - 1.0f));
}

void TransportBar::resized()
{
    auto area = getLocalBounds().reduced (14, 10);

    m_browserToggle.setBounds (area.removeFromLeft (48));
    area.removeFromLeft (16);
    m_editorToggle.setBounds (area.removeFromRight (48));
    area.removeFromRight (8);
    m_mixerToggle.setBounds (area.removeFromRight (48));
    area.removeFromRight (16);

    m_play.setBounds (area.removeFromLeft (64));
    area.removeFromLeft (6);
    m_stop.setBounds (area.removeFromLeft (52));
    area.removeFromLeft (16);

    auto actions = area.removeFromRight (5 * 78 + 4 * 6);
    for (auto* b : std::initializer_list<juce::Component*> { &m_save, &m_banks, &m_audio, &m_tuner, &m_analysis })
    {
        b->setBounds (actions.removeFromLeft (78));
        actions.removeFromLeft (6);
    }

    area.removeFromRight (16);
    m_metronome.setBounds (area.removeFromRight (52));
    area.removeFromRight (16);

    // Readouts in the centre, captions underneath.
    const int readoutWidths[] { 130, 110, 110, 80 };
    const auto readoutsWidth = 130 + 110 + 110 + 80 + 3 * 8;
    auto readouts = area.removeFromRight (readoutsWidth);
    area.removeFromRight (16);

    juce::Component* values[] { &m_position, &m_time, &m_tempo, &m_signature };
    juce::Component* captions[] { &m_positionCaption, &m_timeCaption, &m_tempoCaption, &m_signatureCaption };

    for (int i = 0; i < 4; ++i)
    {
        auto column = readouts.removeFromLeft (readoutWidths[i]);
        readouts.removeFromLeft (8);
        captions[i]->setBounds (column.removeFromBottom (14));
        values[i]->setBounds (column.reduced (0, 2));
    }

    auto titleRow = area.removeFromTop (area.getHeight() * 3 / 5);
    m_mixBus.setBounds (titleRow.removeFromRight (juce::jmin (240, titleRow.getWidth() / 2)));
    m_songTitle.setBounds (titleRow);
    m_songCaption.setBounds (area);
}

//==============================================================================
void TransportBar::sessionChanged()
{
    auto* song = m_session.getSelectedSong();

    m_mixBus.setText ("Submix: " + m_session.getSelectedMixBus().getName(), juce::dontSendNotification);

    if (song != nullptr)
    {
        m_songTitle.setText (song->getName(), juce::dontSendNotification);
        m_songCaption.setText (m_session.getSelectedPlaylistName() + "  |  " + juce::String ((int) song->getTracks().size())
                                   + " track(s), " + juce::String (song->getTotalBar()) + " bars"
                                   + (m_session.isSelectionLoaded() ? juce::String() : juce::String ("  |  loading...")),
                               juce::dontSendNotification);
        m_metronome.setToggleState (song->getMetronomeState() != MetronomeState::Off, juce::dontSendNotification);
    }
    else
    {
        m_songTitle.setText ("No song selected", juce::dontSendNotification);
        m_songCaption.setText ("Create or select a song in the playlist browser", juce::dontSendNotification);
    }

    if (m_session.isAnalysisMode() && song != nullptr)
        m_songCaption.setText (analysisCaption(), juce::dontSendNotification);

    m_metronome.setEnabled (song != nullptr);
    updateButtons();
    updateReadouts();
}

// Which transport buttons work: in analysis mode Play only starts the analysis (once its end
// is set), Stop only ends a running capture, and pause is never offered
void TransportBar::updateButtons()
{
    const auto hasSong = m_session.getSelectedSong() != nullptr;
    const auto mode = m_session.isAnalysisMode();
    const auto busy = m_session.isAnalysisBusy();

    m_analysis.setToggleState (mode, juce::dontSendNotification);
    m_analysis.setEnabled (mode ? ! busy || m_session.isAnalysisCapturing() : m_session.getAnalysisModeBlocker().isEmpty());
    m_analysis.setTooltip (mode || m_session.getAnalysisModeBlocker().isEmpty()
                               ? "Analysis: measure a range of the song. The red cursor is the start; drag in the ruler to set the end, "
                                 "then play. Stop ends it early and keeps what was captured."
                               : "Analysis: " + m_session.getAnalysisModeBlocker());

    m_play.setVariant (mode ? ui::Button::Variant::Warm : ui::Button::Variant::Accent);
    m_play.setEnabled (hasSong && (! mode || m_session.canStartAnalysis()));
    m_stop.setEnabled (hasSong && (! mode || m_session.isAnalysisCapturing()));
    m_tuner.setEnabled (! mode);
    m_play.setTooltip (mode ? "Start the analysis (space): the count-in, then the range from the red start to the end"
                            : "Play from the edit cursor / pause / resume (space); Ctrl-Space restarts from the edit cursor");
    m_stop.setTooltip (mode ? "End the analysis now (S): what was captured is kept"
                            : "Stop (S); the next play starts again from the edit cursor");
}

juce::String TransportBar::analysisCaption() const
{
    const auto& progress = m_session.getAnalysisProgress();
    const auto percent = [] (double p) { return juce::String (juce::roundToInt (p * 100.0)) + "%"; };
    const auto start = m_session.getAnalysisStart();
    const auto& end = m_session.getAnalysisEnd();
    const auto range = "bars " + juce::String (start.m_bar) + (end.has_value() ? " to " + juce::String (end->m_bar) : juce::String (" to ..."));

    switch (m_session.getAnalysisState())
    {
        case MBoxAnalysisState::Preparing:
        case MBoxAnalysisState::Ready:
        case MBoxAnalysisState::Capturing:
            return "Analysing " + range + "...  " + percent (progress.m_playbackProgress);

        case MBoxAnalysisState::Draining:
        case MBoxAnalysisState::Finalizing:
        case MBoxAnalysisState::Persisting:
            return "Saving results...  " + percent (progress.m_processingProgress);

        case MBoxAnalysisState::Idle:
        case MBoxAnalysisState::Completed:
        case MBoxAnalysisState::Cancelled:
        case MBoxAnalysisState::Failed:
            break;
    }

    return end.has_value() ? "Analysis " + range + "  |  play to start" : "Analysis from bar " + juce::String (start.m_bar) + "  |  drag in the ruler to set the end";
}

void TransportBar::timerCallback()
{
    updateReadouts();

    // The progress moves between events
    if (m_session.isAnalysisMode() && m_session.getSelectedSong() != nullptr)
        m_songCaption.setText (analysisCaption(), juce::dontSendNotification);
}

void TransportBar::updateReadouts()
{
    auto* song = m_session.getSelectedSong();
    const auto playhead = m_session.getPlayheadFrames();

    m_play.setIcon (m_session.isPlaying() && ! m_session.isAnalysisMode() ? ui::IconButton::Icon::Pause : ui::IconButton::Icon::Play);

    if (song == nullptr)
        return;

    const TempoMap tempoMap (*song);
    const auto& timeline = tempoMap.getTimeline();

    // Playing or paused: the playhead. Stopped: the edit cursor.
    auto position = m_session.getCursor();
    auto seconds = tempoMap.toSeconds (position);

    if (playhead.has_value())
    {
        position = timeline.framesToBar (*playhead);
        seconds = (double) *playhead / timeline.getSampleRate();
    }

    // Before the left locator while playing: the count-in, counted down to beat 1
    if (const auto leftFrame = timeline.barToFrames (song->getLeftLocator());
        playhead.has_value() && *playhead < leftFrame && song->getMetronomeState() != MetronomeState::Off)
    {
        const auto beatLength = timeline.getBeatUnitLengthInFrames (timeline.barToTicks (song->getLeftLocator()));
        const auto beatsLeft = (int) std::ceil ((double) (leftFrame - *playhead) / juce::jmax (1.0, beatLength));
        m_position.setMessage ("Count-in " + juce::String (juce::jlimit (1, countInBeats, countInBeats + 1 - beatsLeft)));
    }
    else
        m_position.setPosition (position);

    m_time.setText (UIHelpers::timeText (seconds), juce::dontSendNotification);
    m_tempo.setText (juce::String (tempoMap.tempoAt (position)) + " BPM", juce::dontSendNotification);
    m_signature.setText (UIHelpers::signatureText (tempoMap.signatureAt (position.m_bar)), juce::dontSendNotification);
}

//==============================================================================
void TransportBar::PositionReadout::setPosition (const Bar& bar)
{
    if (m_bar == bar)
        return;

    m_bar = bar;
    setText ({}, juce::dontSendNotification);   // the fields are drawn in paint()
    repaint();
}

void TransportBar::PositionReadout::setMessage (const juce::String& message)
{
    m_bar.reset();
    setText (message, juce::dontSendNotification);
}

void TransportBar::PositionReadout::paint (juce::Graphics& g)
{
    ui::Label::paint (g);   // the recessed box (and the message, if any)

    if (! m_bar.has_value())
        return;

    auto& theme = ui::getTheme (*this);
    const auto font = theme.getLabelFont (*this);
    g.setFont (font);
    g.setColour (findColour (juce::Label::textColourId).withMultipliedAlpha (isEnabled() ? 1.0f : 0.5f));

    // Widest values: bar 999, beat 99 (up to 99/x signatures), division 4, tick 239.
    const juce::String fields[] { juce::String (m_bar->m_bar), juce::String (m_bar->m_beat), juce::String (m_bar->m_division), juce::String (m_bar->m_tick) };
    const char* widest[] { "000", "00", "0", "000" };
    const auto gap = juce::GlyphArrangement::getStringWidth (font, " ") * 1.6f;

    float slots[4], total = 3.0f * gap;

    for (int i = 0; i < 4; ++i)
        total += (slots[i] = juce::GlyphArrangement::getStringWidth (font, widest[i]));

    auto x = ((float) getWidth() - total) * 0.5f;

    for (int i = 0; i < 4; ++i)
    {
        g.drawText (fields[i], juce::Rectangle<float> (x, 0.0f, slots[i], (float) getHeight()), juce::Justification::centred, false);
        x += slots[i] + gap;
    }
}
