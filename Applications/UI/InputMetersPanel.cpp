#include "InputMetersPanel.h"

#include <map>

namespace
{
    constexpr float minDb = -60.0f;
    constexpr float floorDb = -96.0f;
    constexpr float clipGain = 0.999f;          // -0.01 dBFS: a full-scale sample
    constexpr int meterWidth = 64, scaleWidth = 30, margin = 12;

    // 0 at the top (0 dB) .. 1 at the bottom (minDb)
    float proportionFor (float db)
    {
        return juce::jlimit (0.0f, 1.0f, db / minDb);
    }

    juce::String dbText (float db)
    {
        return db <= minDb ? juce::String (juce::CharPointer_UTF8 ("\xe2\x80\x93")) : juce::String (db, 1);
    }
}

//==============================================================================
InputMetersPanel::InputMetersPanel (Session& session)
    : m_session (session)
{
    refreshInputs();
    setSize (getPreferredWidth(), 360);
    setWantsKeyboardFocus (true);
    m_session.addListener (this);

    // What accumulated while the window was closed isn't news
    for (const auto& meter : m_meters)
        m_session.getCore().takeInputPeak (meter.m_input);

    startTimerHz (30);
}

InputMetersPanel::~InputMetersPanel()
{
    m_session.removeListener (this);
}

int InputMetersPanel::getPreferredWidth() const
{
    return juce::jmax (280, 2 * margin + scaleWidth + (int) juce::jmax ((size_t) 1, m_meters.size()) * meterWidth);
}

//==============================================================================
void InputMetersPanel::sessionChanged()
{
    refreshInputs();
}

void InputMetersPanel::refreshInputs()
{
    auto* song = m_session.getSelectedSong();
    const auto songName = song != nullptr ? m_session.getSelectedSongName() : juce::String();
    std::map<int, juce::StringArray> inputs;

    if (song != nullptr)
        for (const auto& track : song->getTracks())
            if (auto* physical = dynamic_cast<const MBoxPhysicalTrack*> (track.get()))
                inputs[physical->getPhysicalInput() + 1].add (physical->getName());

    const auto deviceInputs = (int) m_session.getCore().getCurrentDevice().m_inputNames.size();

    // Unchanged: keep the meters (and their clip lights)
    auto same = songName == m_songName && inputs.size() == m_meters.size();

    if (same)
    {
        size_t i = 0;

        for (const auto& [input, tracks] : inputs)
        {
            const auto& meter = m_meters[i++];
            same = same && meter.m_input == input && meter.m_tracks == tracks && meter.m_onDevice == (input <= deviceInputs);
        }
    }

    if (same)
        return;

    m_songName = songName;
    m_meters.clear();

    for (const auto& [input, tracks] : inputs)
    {
        Meter meter;
        meter.m_input = input;
        meter.m_tracks = tracks;
        meter.m_onDevice = input <= deviceInputs;
        m_meters.push_back (meter);
    }

    resized();
    repaint();
}

//==============================================================================
void InputMetersPanel::updateFloating()
{
    // Always on top only while the app is active: otherwise it would float over other apps too
    auto* window = getTopLevelComponent();
    const auto front = juce::Process::isForegroundProcess();

    if (window != nullptr && window != this && window->isOnDesktop() && window->isAlwaysOnTop() != front)
        window->setAlwaysOnTop (front);
}

void InputMetersPanel::timerCallback()
{
    updateFloating();

    auto& core = m_session.getCore();
    const auto now = juce::Time::getMillisecondCounterHiRes();

    for (auto& meter : m_meters)
    {
        // Same ballistics as the mixer: instant attack, ~25 dB/s release, peak hold for 1.5 s
        const auto peak = meter.m_onDevice ? core.takeInputPeak (meter.m_input) : 0.0f;
        const auto db = juce::Decibels::gainToDecibels (peak, floorDb);
        const auto elapsed = meter.m_lastUpdate > 0.0 ? (float) ((now - meter.m_lastUpdate) / 1000.0) : 0.0f;
        meter.m_level = juce::jmax (db, meter.m_level - 25.0f * elapsed);

        if (db >= meter.m_peakHold || now - meter.m_peakTime > 1500.0)
        {
            meter.m_peakHold = juce::jmax (db, meter.m_level);
            meter.m_peakTime = now;
        }

        meter.m_maxPeak = juce::jmax (meter.m_maxPeak, db);
        meter.m_clipped = meter.m_clipped || peak >= clipGain;
        meter.m_lastUpdate = now;
    }

    if (! m_meters.empty())
        repaint();
}

bool InputMetersPanel::keyPressed (const juce::KeyPress& key)
{
    return onKeyPressed != nullptr && onKeyPressed (key);
}

void InputMetersPanel::mouseDown (const juce::MouseEvent&)
{
    // A click anywhere resets the clip lights and the peak readouts
    for (auto& meter : m_meters)
    {
        meter.m_clipped = false;
        meter.m_maxPeak = floorDb;
    }

    repaint();
}

//==============================================================================
void InputMetersPanel::resized()
{
    auto area = getLocalBounds().reduced (margin);

    if (m_meters.empty())
        return;

    auto labels = area.removeFromBottom (36);
    area.removeFromBottom (6);
    auto top = area.removeFromTop (34);   // clip light, then the peak readout
    area.removeFromTop (4);

    m_scale = area.removeFromLeft (scaleWidth);
    labels.removeFromLeft (scaleWidth);
    top.removeFromLeft (scaleWidth);

    const auto width = juce::jmin (meterWidth * 2, area.getWidth() / (int) m_meters.size());

    for (auto& meter : m_meters)
    {
        const auto column = area.removeFromLeft (width);
        auto head = top.removeFromLeft (width);
        meter.m_bar = column.withSizeKeepingCentre (juce::jmin (22, width - 12), column.getHeight());
        meter.m_clipLight = head.removeFromTop (12).withSizeKeepingCentre (meter.m_bar.getWidth(), 12);
        head.removeFromTop (4);
        meter.m_readout = head;
        meter.m_label = labels.removeFromLeft (width).reduced (2, 0);
    }
}

void InputMetersPanel::paint (juce::Graphics& g)
{
    const auto& palette = ui::getTheme (*this).getPalette();

    if (m_meters.empty())
    {
        g.setColour (palette.textDim);
        g.setFont (ui::LookAndFeel::makeFont (13.0f));
        g.drawFittedText (m_songName.isEmpty() ? "No song selected"
                                               : m_songName + " has no physical input",
                          getLocalBounds().reduced (margin), juce::Justification::centred, 2);
        return;
    }

    // The dB scale, beside the first meter
    if (! m_scale.isEmpty())
    {
        const auto scale = m_scale.toFloat();
        g.setFont (ui::LookAndFeel::makeFont (10.0f));

        for (int db = 0; db <= 60; db += (db < 24 ? 6 : 12))
        {
            const auto y = scale.getY() + proportionFor ((float) -db) * scale.getHeight();
            g.setColour (db == 0 ? palette.text : palette.textDim.brighter (0.25f));
            g.drawText (juce::String (db), juce::Rectangle<float> (scale.getX(), y - 6.0f, scale.getWidth() - 8.0f, 12.0f),
                        juce::Justification::centredRight, false);
            g.setColour (palette.textDim);
            g.fillRect (scale.getRight() - 5.0f, y - 0.5f, 4.0f, 1.0f);
        }
    }

    for (const auto& meter : m_meters)
    {
        const auto bar = meter.m_bar.toFloat();
        auto yFor = [&bar] (float db) { return bar.getY() + proportionFor (db) * bar.getHeight(); };

        // Body
        g.setColour (palette.arcTrack);
        g.fillRoundedRectangle (bar.expanded (0.0f, 2.0f), 2.0f);
        g.setColour (palette.panelBorder);
        g.drawRoundedRectangle (bar.expanded (0.0f, 2.0f), 2.0f, 1.0f);

        // Level: blue, brighter from -18 dB, warm near full scale (as the mixer's meters)
        if (meter.m_level > minDb)
        {
            juce::ColourGradient gradient (palette.accentWarm, 0.0f, bar.getY(), palette.accent.darker (0.5f), 0.0f, bar.getBottom(), false);
            gradient.addColour (proportionFor (-6.0f), palette.accent.brighter (0.3f));
            gradient.addColour (proportionFor (-18.0f), palette.accent);
            g.setGradientFill (gradient);
            g.fillRect (bar.reduced (2.0f, 0.0f).withTop (yFor (meter.m_level)));
        }

        if (meter.m_peakHold > minDb)
        {
            g.setColour (meter.m_peakHold > -6.0f ? palette.accentWarm : palette.text);
            g.fillRect (bar.getX() + 2.0f, yFor (meter.m_peakHold) - 1.0f, bar.getWidth() - 4.0f, 2.0f);
        }

        // Clip light
        const auto clip = meter.m_clipLight.toFloat();
        g.setColour (meter.m_clipped ? juce::Colour (0xffe5483f) : palette.arcTrack);
        g.fillRoundedRectangle (clip, 2.0f);
        g.setColour (palette.panelBorder);
        g.drawRoundedRectangle (clip, 2.0f, 1.0f);

        // Highest peak since the last reset
        g.setFont (ui::LookAndFeel::makeFont (11.0f, true));
        g.setColour (meter.m_clipped ? juce::Colour (0xffe5483f) : palette.text);
        g.drawText (dbText (meter.m_maxPeak), meter.m_readout, juce::Justification::centred, false);

        // Input number, then its tracks
        auto label = meter.m_label;
        g.setFont (ui::LookAndFeel::makeFont (12.0f, true));
        g.setColour (meter.m_onDevice ? palette.text : palette.textDim);
        g.drawText ("In " + juce::String (meter.m_input), label.removeFromTop (16), juce::Justification::centred, false);
        g.setFont (ui::LookAndFeel::makeFont (10.0f));
        g.setColour (palette.textDim.brighter (0.3f));
        g.drawFittedText (meter.m_onDevice ? meter.m_tracks.joinIntoString (", ") : "not on device",
                          label, juce::Justification::centredTop, 2, 0.8f);
    }
}
