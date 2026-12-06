#include "MainComponent.h"
#include "AudioDevicePanel.h"
#include "BanksEditor.h"
#include "InputMetersPanel.h"
#include "TunerPanel.h"
#include "AnalysisProfilesWindow.h"
#include "AnalysisResultsWindow.h"

namespace
{
    constexpr int transportHeight = 64;
    constexpr int statusHeight = 26;
    constexpr int browserWidth = 240;
    constexpr int editorWidth = 400;
    constexpr int minArrangementHeight = 160;
    constexpr int gap = 8;
}

MainComponent::MainComponent (Session& session)
    : m_session (session), m_transport (session), m_browser (session), m_arrangement (session), m_editor (session), m_mixer (session, m_pluginWindows), m_submixes (session)
{
    for (auto* c : std::initializer_list<juce::Component*> { &m_transport, &m_browser, &m_arrangement, &m_editor, &m_mixer, &m_submixes })
        addAndMakeVisible (c);

    addChildComponent (m_loadingOverlay);   // last: on top

    m_transport.onShowAudioDevice = [this] { showAudioDevice(); };
    m_transport.onShowBanks = [this] { showBanks(); };
    m_transport.onToggleTuner = [this] { toggleTuner(); };
    m_submixes.onShowMeters = [this] { setInputMetersShown (true); };
    m_transport.onToggleBrowser = [this] { setBrowserShown (! m_browserShown); };
    m_transport.onToggleEditor = [this] { setEditorShown (! m_editorShown); };
    m_transport.onToggleMixer = [this] { setMixerShown (! m_mixerShown); };
    m_transport.setPanelsShown (m_browserShown, m_editorShown, m_mixerShown);

    setWantsKeyboardFocus (true);
    m_session.addListener (this);
    updateLatencyText();
}

MainComponent::~MainComponent()
{
    m_session.removeListener (this);
}

void MainComponent::paint (juce::Graphics& g)
{
    const auto& palette = ui::getTheme (*this).getPalette();

    // Status bar
    auto status = getLocalBounds().removeFromBottom (statusHeight);
    g.setColour (palette.panelFill.darker (0.2f));
    g.fillRect (status);
    g.setColour (juce::Colours::black.withAlpha (0.6f));
    g.fillRect (status.removeFromTop (1));

    status.reduce (14, 0);
    g.setFont (ui::LookAndFeel::makeFont (12.0f));
    g.setColour (palette.textDim.brighter (0.2f));
    const auto font = ui::LookAndFeel::makeFont (12.0f);

    m_latencyBounds = {};

    if (m_latencyText.isNotEmpty())
    {
        const auto width = juce::roundToInt (juce::GlyphArrangement::getStringWidth (font, m_latencyText)) + 4;
        m_latencyBounds = status.removeFromRight (width);

        if (m_latencyWarning)
            g.setColour (palette.accentWarm.brighter (0.2f));

        g.drawText (m_latencyText, m_latencyBounds, juce::Justification::centredRight, false);
        g.setColour (palette.textDim.brighter (0.2f));
        status.removeFromRight (16);
    }

    const auto path = m_session.getDataDirectory().getFullPathName();
    const auto pathWidth = juce::jmin (status.getWidth() / 3, juce::roundToInt (juce::GlyphArrangement::getStringWidth (font, path)) + 4);
    g.drawText (path, status.removeFromRight (pathWidth), juce::Justification::centredRight, true);

    const auto message = m_session.getStatus();

    if (message.isNotEmpty())
    {
        auto dot = status.removeFromLeft (10).toFloat().withSizeKeepingCentre (7.0f, 7.0f);
        g.setColour (m_session.isStatusError() ? palette.accentWarm : palette.accent);
        g.fillEllipse (dot);
        status.removeFromLeft (8);
        g.setColour (m_session.isStatusError() ? palette.accentWarm.brighter (0.2f) : palette.text);
        g.drawText (message, status.withTrimmedRight (status.getWidth() / 3), juce::Justification::centredLeft, true);
    }

    // Recessed frame around the arrangement, matching the panels
    const auto frame = m_arrangement.getBounds().toFloat().expanded (1.0f);
    g.setColour (palette.panelBorder);
    g.drawRoundedRectangle (frame, 4.0f, 1.0f);
}

void MainComponent::resized()
{
    m_loadingOverlay.setBounds (getLocalBounds());

    auto area = getLocalBounds();
    m_transport.setBounds (area.removeFromTop (transportHeight));
    area.removeFromBottom (statusHeight);
    area.reduce (gap, gap);

    m_browser.setVisible (m_browserShown);
    m_editor.setVisible (m_editorShown);
    m_mixer.setVisible (m_mixerShown);
    m_submixes.setVisible (m_mixerShown);

    if (m_browserShown)
    {
        m_browser.setBounds (area.removeFromLeft (browserWidth));
        area.removeFromLeft (gap);
    }

    // The editor takes the full height on the right; the mixer and submixes
    // only span the arrangement's width, below it.
    if (m_editorShown)
    {
        m_editor.setBounds (area.removeFromRight (editorWidth));
        area.removeFromRight (gap);
    }

    if (m_mixerShown)
    {
        auto mixerRow = area.removeFromBottom (juce::jlimit (0, MixerPanel::getPreferredHeight(), area.getHeight() - minArrangementHeight - gap));
        m_submixes.setBounds (mixerRow.removeFromRight (SubmixPanel::preferredWidth));
        mixerRow.removeFromRight (gap);
        m_mixer.setBounds (mixerRow);
        area.removeFromBottom (gap);
    }

    m_arrangement.setBounds (area.reduced (1));
}

bool MainComponent::keyPressed (const juce::KeyPress& key)
{
    // Space: play / pause (a paused song resumes where it paused). Ctrl + Space: (re)start from the
    // edit cursor, whether stopped, playing or paused.
    if (key == juce::KeyPress (juce::KeyPress::spaceKey, juce::ModifierKeys::ctrlModifier, 0))
    {
        m_session.playFromCursor();
        return true;
    }

    if (key == juce::KeyPress::spaceKey)
    {
        m_transport.togglePlayPause();
        return true;
    }

    if (key.getTextCharacter() == 's' && ! key.getModifiers().isCommandDown())
    {
        m_transport.stop();
        return true;
    }

    if (key == juce::KeyPress ('s', juce::ModifierKeys::commandModifier, 0))
    {
        m_session.saveAll();
        return true;
    }

    // Escape: stop, while playing or paused (otherwise it is left to whoever else wants it)
    if (key == juce::KeyPress::escapeKey && (m_session.isPlaying() || m_session.isPaused()))
    {
        m_transport.stop();
        return true;
    }

    // Single letters (no modifier) show / hide the panels
    if (! key.getModifiers().isAnyModifierKeyDown())
    {
        switch (juce::CharacterFunctions::toLowerCase (key.getTextCharacter()))
        {
            case 'a': setBrowserShown (! m_browserShown); return true;
            case 'd': setEditorShown (! m_editorShown); return true;
            case 'x': setMixerShown (! m_mixerShown); return true;
            case 'g': m_arrangement.setGlobalLanesShown (! m_arrangement.areGlobalLanesShown()); return true;
            default: break;
        }
    }

    // Copy / paste a playlist: the selected playlist row (not a song's)
    if (key == juce::KeyPress ('c', juce::ModifierKeys::commandModifier, 0))
    {
        if (m_session.getSelectedSongName().isEmpty() && m_session.getSelectedPlaylistName().isNotEmpty())
            m_session.copyPlaylist (m_session.getSelectedPlaylistName());

        return true;
    }

    if (key == juce::KeyPress ('v', juce::ModifierKeys::commandModifier, 0))
    {
        if (m_session.canPastePlaylist())
            m_session.pastePlaylist();

        return true;
    }

    if (key == juce::KeyPress ('1', juce::ModifierKeys::commandModifier, 0))
    {
        setBrowserShown (! m_browserShown);
        return true;
    }

    if (key == juce::KeyPress ('2', juce::ModifierKeys::commandModifier, 0))
    {
        setEditorShown (! m_editorShown);
        return true;
    }

    if (key == juce::KeyPress ('3', juce::ModifierKeys::commandModifier, 0))
    {
        setMixerShown (! m_mixerShown);
        return true;
    }

    return false;
}

void MainComponent::sessionChanged()
{
    updateLatencyText();
    repaint (getLocalBounds().removeFromBottom (statusHeight));
}

// Physical input to output on the selected mix bus, for the slowest live input: the device's
// latency (one buffer each way included) plus that input's bank slot chain, inserts and the
// bus's master chain (recorded material is read ahead: it adds nothing)
void MainComponent::updateLatencyText()
{
    const auto latency = m_session.getCore().getLatency();
    const auto bus = m_session.getSelectedBus();
    m_latencyDetails = {};
    m_latencyWarning = false;

    if (latency.m_sampleRate <= 0.0)
    {
        m_latencyText = {};
        return;
    }

    const auto plugins = latency.getTotalSamples (bus) - latency.m_deviceInput - latency.m_deviceOutput;
    m_latencyWarning = ! latency.m_warnings.empty();
    m_latencyText = "In > Out (slowest) " + juce::String (latency.getTotalMilliseconds (bus), 1) + " ms ("
                    + juce::String (latency.getTotalSamples (bus)) + " smp: device "
                    + juce::String (latency.m_deviceInput) + " + " + juce::String (latency.m_deviceOutput)
                    + ", plugins " + (latency.m_playlistLoaded ? juce::String (plugins) : juce::String ("-")) + ")"
                    + (m_latencyWarning ? "  !" : "");

    // The tooltip: each live input on this bus, then the warnings
    auto& details = m_latencyDetails;
    const auto b = (size_t) bus - 1;
    details << "Input to output on " << m_session.getSelectedMixBus().getName() << " (device "
            << latency.m_deviceInput << " + " << latency.m_deviceOutput << " samples";

    if (b < latency.m_liveBypassesMaster.size() && latency.m_liveBypassesMaster[b])
        details << "; live inputs bypass its master";
    else if (b < latency.m_masterChains.size())
        details << ", master " << latency.m_masterChains[b];

    details << ")";

    for (size_t i = 0; i < latency.m_liveInputs.size(); ++i)
    {
        const auto& live = latency.m_liveInputs[i];
        details << "\n" << juce::String (live.m_name) << " (input " << live.m_input + 1 << "): "
                << juce::String (latency.getInputTotalMilliseconds (i, bus), 1) << " ms, "
                << latency.getInputTotalSamples (i, bus) << " smp = slot " << live.m_slotChain
                << " + inserts " << (b < live.m_inserts.size() ? live.m_inserts[b] : 0);

        if (live.m_alignmentGroup != 0)
            details << " + alignment " << (b < live.m_alignmentPadding.size() ? live.m_alignmentPadding[b] : 0)
                    << " (group " << live.m_alignmentGroup << ")";
    }

    if (latency.m_liveInputs.empty())
        details << "\nNo live input in the loaded playlist";

    for (const auto& warning : latency.m_warnings)
    {
        details << "\nWarning: ";

        switch (warning.m_kind)
        {
            case MBoxLatencyInfo::Warning::Kind::SlotChain: details << "bankslot " << juce::String (warning.m_name); break;
            case MBoxLatencyInfo::Warning::Kind::Insert:    details << juce::String (warning.m_name) << "'s inserts on mix " << warning.m_bus
                                                                    << " in " << juce::String (warning.m_song); break;
            case MBoxLatencyInfo::Warning::Kind::Master:    details << "the master of " << juce::String (warning.m_name); break;
        }

        details << ": " << warning.m_latency << " samples (above " << latency.m_warningThreshold << ")";
    }
}

juce::String MainComponent::getTooltip()
{
    return m_latencyBounds.contains (getMouseXYRelative()) ? m_latencyDetails : juce::String();
}

void MainComponent::showInList (Session::ListTab, const Bar&)
{
    // The editor panel switches tab itself; it just has to be visible to show it.
    setEditorShown (true);
}

void MainComponent::setBrowserShown (bool shouldShow)
{
    if (shouldShow == m_browserShown)
        return;

    m_browserShown = shouldShow;
    m_transport.setPanelsShown (m_browserShown, m_editorShown, m_mixerShown);
    resized();
    repaint();
}

void MainComponent::setEditorShown (bool shouldShow)
{
    if (shouldShow == m_editorShown)
        return;

    m_editorShown = shouldShow;
    m_transport.setPanelsShown (m_browserShown, m_editorShown, m_mixerShown);
    resized();
    repaint();
}

void MainComponent::setMixerShown (bool shouldShow)
{
    if (shouldShow == m_mixerShown)
        return;

    m_mixerShown = shouldShow;
    m_transport.setPanelsShown (m_browserShown, m_editorShown, m_mixerShown);
    resized();
    repaint();
}

//==============================================================================
void MainComponent::showBanks()
{
    if (m_banksWindow == nullptr)
    {
        m_banksWindow = std::make_unique<ui::Window> ("Banks", true, true);
        m_banksWindow->setContent (std::make_unique<BanksEditor> (m_session, m_pluginWindows), 980, 660);
        m_banksWindow->onCloseButtonPressed = [this] { m_banksWindow->setVisible (false); };
    }

    m_banksWindow->setVisible (true);
    m_banksWindow->toFront (true);
}

void MainComponent::showAudioDevice()
{
    if (m_audioWindow == nullptr)
    {
        m_audioWindow = std::make_unique<ui::Window> ("Audio device", false, true);
        m_audioWindow->setContent (std::make_unique<AudioDevicePanel> (m_session), 580, 660);
        m_audioWindow->onCloseButtonPressed = [this] { m_audioWindow->setVisible (false); };
    }
    else if (auto* panel = dynamic_cast<AudioDevicePanel*> (m_audioWindow->getContent()))
    {
        panel->refresh();
    }

    m_audioWindow->setVisible (true);
    m_audioWindow->toFront (true);
}

void MainComponent::toggleTuner()
{
    m_session.setTunerOn (! m_session.isTunerOn());
}

void MainComponent::setInputMetersShown (bool shouldShow)
{
    // The panel polls the meters for as long as it lives, so a hidden window is deleted. Later,
    // not here: this may run inside the window's own close button callback.
    if (shouldShow)
    {
        if (m_metersWindow == nullptr)
        {
            auto panel = std::make_unique<InputMetersPanel> (m_session);
            panel->onKeyPressed = [this] (const juce::KeyPress& key) { return keyPressed (key); };
            const auto width = panel->getPreferredWidth();
            m_metersWindow = std::make_unique<ui::Window> ("Input meters", true, true);
            m_metersWindow->setContent (std::move (panel), width, 360);
            m_metersWindow->setResizeLimits (240, 220, 2000, 1200);
            m_metersWindow->onCloseButtonPressed = [this] { setInputMetersShown (false); };
        }

        // Without taking the focus: the transport shortcuts keep working in the main window
        m_metersWindow->setVisible (true);
        m_metersWindow->toFront (false);
    }
    else if (m_metersWindow != nullptr)
    {
        m_metersWindow->setVisible (false);

        juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<MainComponent> (this)]
        {
            if (safe != nullptr && safe->m_metersWindow != nullptr && ! safe->m_metersWindow->isVisible())
                safe->m_metersWindow.reset();
        });
    }

    m_submixes.setMetersShown (shouldShow);
}

void MainComponent::sessionTunerChanged()
{
    const auto on = m_session.isTunerOn();

    if (on && m_tunerWindow == nullptr)
    {
        m_tunerWindow = std::make_unique<ui::Window> ("Tuner", false, true);
        m_tunerWindow->setContent (std::make_unique<TunerPanel> (m_session), 460, 340);
        m_tunerWindow->onCloseButtonPressed = [this] { m_session.setTunerOn (false); };
    }

    if (m_tunerWindow != nullptr && on != m_tunerWindow->isVisible())
    {
        m_tunerWindow->setVisible (on);

        if (on)
            m_tunerWindow->toFront (true);
    }

    m_transport.setTunerShown (on);
}

//==============================================================================
void MainComponent::sessionAnalysisCompleted (std::int64_t sessionId)
{
    const auto info = m_session.getCore().getAnalysisSession (sessionId);

    if (info.has_value() && juce::String (info->m_songName) == m_session.getSelectedSongName()
        && juce::String (info->m_playlistName) == m_session.getSelectedPlaylistName())
        showAnalysisResults (sessionId);
}

void MainComponent::showAnalysisResults (std::int64_t sessionId)
{
    if (m_resultsWindow == nullptr)
    {
        m_resultsWindow = std::make_unique<ui::Window> ("Analysis results", true, true);
        m_resultsWindow->setContent (std::make_unique<AnalysisResultsPanel> (m_session), 1180, 720);
        m_resultsWindow->setResizeLimits (760, 480, 4000, 3000);
        m_resultsWindow->onCloseButtonPressed = [this] { m_resultsWindow->setVisible (false); };
    }

    if (auto* panel = dynamic_cast<AnalysisResultsPanel*> (m_resultsWindow->getContent()))
        panel->showSession (sessionId);

    m_resultsWindow->setVisible (true);
    m_resultsWindow->toFront (true);
}

void MainComponent::showAnalysisProfile (std::int64_t profileId)
{
    if (m_profilesWindow == nullptr)
    {
        m_profilesWindow = std::make_unique<ui::Window> ("Analysis profiles", true, true);
        m_profilesWindow->setContent (std::make_unique<AnalysisProfilesPanel> (m_session), 980, 640);
        m_profilesWindow->setResizeLimits (720, 480, 4000, 3000);
        m_profilesWindow->onCloseButtonPressed = [this] { m_profilesWindow->setVisible (false); };
    }

    if (auto* panel = dynamic_cast<AnalysisProfilesPanel*> (m_profilesWindow->getContent()))
        panel->showProfile (profileId);

    m_profilesWindow->setVisible (true);
    m_profilesWindow->toFront (true);
}
