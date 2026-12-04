#include "AnalysisProfilesWindow.h"
#include "AnalysisHelpers.h"

namespace
{
    const ui::LookAndFeel::Palette& palette()  { return ui::LookAndFeel::getShared().getPalette(); }

    juce::String algorithmName (MBoxAnalysisAlgorithmType type)
    {
        switch (type)
        {
            case MBoxAnalysisAlgorithmType::Level:         return "Level";
            case MBoxAnalysisAlgorithmType::TruePeak:      return "True peak";
            case MBoxAnalysisAlgorithmType::FFT:           return "FFT";
            case MBoxAnalysisAlgorithmType::FrequencyBand: return "Frequency bands";
            case MBoxAnalysisAlgorithmType::Loudness:      return "Loudness";
            case MBoxAnalysisAlgorithmType::DynamicRange:  return "Dynamic range";
            case MBoxAnalysisAlgorithmType::Pitch:         return "Pitch";
            case MBoxAnalysisAlgorithmType::Transient:     return "Transients";
            case MBoxAnalysisAlgorithmType::Harmonic:      return "Harmonics";
            case MBoxAnalysisAlgorithmType::Spectral:      return "Spectral shape";
            case MBoxAnalysisAlgorithmType::Stereo:        return "Stereo";
            case MBoxAnalysisAlgorithmType::NoiseFloor:    return "Noise floor";
            case MBoxAnalysisAlgorithmType::CrossTrack:    return "Cross-track";
        }

        return {};
    }

    juce::String windowName (MBoxAnalysisWindowFunction window)
    {
        switch (window)
        {
            case MBoxAnalysisWindowFunction::Rectangular: return "Rectangular";
            case MBoxAnalysisWindowFunction::Hann:        return "Hann";
            case MBoxAnalysisWindowFunction::Hamming:     return "Hamming";
            case MBoxAnalysisWindowFunction::Blackman:    return "Blackman";
        }

        return {};
    }

    juce::String seconds (double s)  { return s < 1.0 ? juce::String (juce::roundToInt (s * 1000.0)) + " ms" : juce::String (s, 1) + " s"; }

    // Only the parameters this algorithm uses
    juce::String parametersText (const MBoxAnalysisAlgorithmConfiguration& a)
    {
        const auto& p = a.m_parameters;

        switch (a.m_algorithmType)
        {
            case MBoxAnalysisAlgorithmType::Level:        return "clip at " + juce::String (p.m_clipThresholdDbfs, 2) + " dBFS";
            case MBoxAnalysisAlgorithmType::TruePeak:     return juce::String (p.m_truePeakOversampling) + "x oversampling";
            case MBoxAnalysisAlgorithmType::FFT:          return "overlap " + juce::String (juce::roundToInt (p.m_fftOverlap * 100.0)) + "%";
            case MBoxAnalysisAlgorithmType::FrequencyBand: return juce::String ((int) a.m_frequencyBands.size()) + " bands";
            case MBoxAnalysisAlgorithmType::Pitch:
                return juce::String ((int) p.m_pitchMinHz) + " - " + juce::String ((int) p.m_pitchMaxHz) + " Hz, confidence "
                       + juce::String (p.m_pitchConfidence, 2);
            case MBoxAnalysisAlgorithmType::Harmonic:
                return juce::String ((int) p.m_pitchMinHz) + " - " + juce::String ((int) p.m_pitchMaxHz) + " Hz, "
                       + juce::String (p.m_harmonicCount) + " harmonics";
            case MBoxAnalysisAlgorithmType::Transient:
                return "sensitivity " + juce::String (p.m_transientSensitivity, 2) + ", " + seconds (p.m_transientMinSeparation) + " apart";
            case MBoxAnalysisAlgorithmType::NoiseFloor:
                return "quiet below " + juce::String ((int) p.m_silenceThresholdDbfs) + " dBFS for " + seconds (p.m_minQuietSeconds);
            case MBoxAnalysisAlgorithmType::Spectral:     return "rolloff at " + juce::String (juce::roundToInt (p.m_rolloffFraction * 100.0)) + "%";
            case MBoxAnalysisAlgorithmType::Loudness:     return "BS.1770-4, EBU R128";
            case MBoxAnalysisAlgorithmType::DynamicRange:
            case MBoxAnalysisAlgorithmType::Stereo:
            case MBoxAnalysisAlgorithmType::CrossTrack:   break;
        }

        return {};
    }
}

//==============================================================================
AnalysisProfilesPanel::AnalysisProfilesPanel (Session& session)
    : m_session (session)
{
    for (auto* c : std::initializer_list<juce::Component*> { &m_list, &m_name, &m_details, &m_description, &m_version, &m_bandsTitle,
                                                              &m_algorithmsTitle, &m_algorithms, &m_usedBy, &m_readOnly })
        addAndMakeVisible (c);

    m_list.setRowHeight (24);
    m_list.setColour (juce::ListBox::backgroundColourId, palette().arcTrack.withAlpha (0.6f));
    m_description.setJustificationType (juce::Justification::topLeft);
    m_description.setColour (juce::Label::textColourId, palette().text);
    m_details.setJustificationType (juce::Justification::topLeft);
    m_usedBy.setJustificationType (juce::Justification::topLeft);
    m_version.setTooltip ("Editing a profile makes a new version; sessions keep the version they used");
    m_version.onChange = [this]
    {
        if (m_profile.has_value() && m_version.getSelectedId() > 0 && m_version.getSelectedId() != m_profile->m_version)
            showVersion (m_profile->m_profileId, m_version.getSelectedId());
    };

    // By instrument, in the Track tab's groups; then generic and mix bus, then user profiles
    const auto profiles = m_session.getCore().getAnalysisProfiles();
    auto addGroup = [&] (const juce::String& name, const std::function<bool (const MBoxAnalysisProfile&)>& predicate)
    {
        bool headed = false;

        for (const auto& profile : profiles)
        {
            if (! predicate (profile))
                continue;

            if (! headed)
            {
                m_rows.push_back ({ true, name });
                headed = true;
            }

            m_rows.push_back ({ false, juce::String (profile.m_name), profile.m_profileId, profile.m_builtIn });
        }
    };

    for (const auto& group : AnalysisHelpers::instrumentGroups())
        addGroup (group.m_name, [&] (const auto& p)
        {
            return p.m_builtIn && std::find (group.m_types.begin(), group.m_types.end(), p.m_instrumentType) != group.m_types.end();
        });

    addGroup ("Generic and mix", [] (const auto& p)
    {
        return p.m_builtIn && (p.m_instrumentType == MBoxInstrumentType::Unknown || p.m_instrumentType == MBoxInstrumentType::MixBus);
    });

    addGroup ("User", [] (const auto& p) { return ! p.m_builtIn; });
    m_list.updateContent();
}

AnalysisProfilesPanel::~AnalysisProfilesPanel()
{
    m_list.setModel (nullptr);
}

void AnalysisProfilesPanel::showProfile (std::int64_t profileId)
{
    if (profileId == 0)
    {
        if (m_profile.has_value())
            return;

        for (const auto& row : m_rows)
            if (! row.m_header)
            {
                profileId = row.m_profileId;
                break;
            }
    }

    for (size_t i = 0; i < m_rows.size(); ++i)
    {
        if (! m_rows[i].m_header && m_rows[i].m_profileId == profileId)
        {
            m_list.selectRow ((int) i);   // shows it (selectedRowsChanged)
            m_list.scrollToEnsureRowIsOnscreen ((int) i);
            return;
        }
    }
}

void AnalysisProfilesPanel::selectedRowsChanged (int row)
{
    if (! juce::isPositiveAndBelow (row, (int) m_rows.size()) || m_rows[(size_t) row].m_header)
        return;

    showVersion (m_rows[(size_t) row].m_profileId, 0);
}

void AnalysisProfilesPanel::showVersion (std::int64_t profileId, int version)
{
    auto& core = m_session.getCore();
    m_profile = core.getAnalysisProfile (profileId, version);

    if (! m_profile.has_value())
        return;

    const auto& profile = *m_profile;

    // The versions, newest first (a profile's versions are 1..latest)
    const auto latest = core.getAnalysisProfile (profileId, 0);
    m_version.clear (juce::dontSendNotification);

    for (int v = latest.has_value() ? latest->m_version : profile.m_version; v >= 1; --v)
        m_version.addItem ("Version " + juce::String (v), v);

    m_version.setSelectedId (profile.m_version, juce::dontSendNotification);
    m_version.setVisible (m_version.getNumItems() > 1);

    m_name.setText (juce::String (profile.m_name) + (profile.m_builtIn ? juce::String ("  (built-in)") : juce::String()), juce::dontSendNotification);

    juce::StringArray points;

    for (auto point : profile.m_applicableAnalysisPoints)
        points.add (AnalysisHelpers::pointName (point));

    m_details.setText (juce::String (profile.m_key) + "   |   " + AnalysisHelpers::instrumentName (profile.m_instrumentType)
                           + "   |   applies at: " + points.joinIntoString (", "),
                       juce::dontSendNotification);
    m_description.setText (juce::String (profile.m_description), juce::dontSendNotification);

    // Algorithms
    std::vector<AnalysisTable::Row> rows;

    for (const auto& a : profile.m_algorithmConfigurations)
    {
        AnalysisTable::Row row;
        const auto window = a.m_windowSeconds > 0.0 ? seconds (a.m_windowSeconds) + (a.m_hopSeconds > 0.0 ? " / " + seconds (a.m_hopSeconds) : juce::String())
                                                    : juce::String ("default");
        const auto usesFft = a.m_algorithmType == MBoxAnalysisAlgorithmType::FFT || a.m_algorithmType == MBoxAnalysisAlgorithmType::FrequencyBand
                          || a.m_algorithmType == MBoxAnalysisAlgorithmType::Spectral;
        const auto colour = a.m_enabled ? std::optional<juce::Colour>() : std::optional<juce::Colour> (palette().textDim);
        row.m_cells = { { algorithmName (a.m_algorithmType), colour },
                        { a.m_enabled ? "yes" : "no", colour },
                        { usesFft ? juce::String ("-") : window, colour },
                        { usesFft ? (a.m_fftSize > 0 ? juce::String (a.m_fftSize) : juce::String ("first")) : juce::String ("-"), colour },
                        { a.m_algorithmType == MBoxAnalysisAlgorithmType::FFT ? windowName (a.m_windowFunction) : juce::String ("-"), colour },
                        { parametersText (a), colour, parametersText (a) } };
        rows.push_back (std::move (row));
    }

    m_algorithms.setRows (std::move (rows));

    // The selected song's taps using it
    juce::StringArray users;

    if (m_session.getSelectedSong() != nullptr)
        for (const auto& tap : core.getAnalysisConfiguration (m_session.getSelectedPlaylistName().toStdString(), m_session.getSelectedSongName().toStdString()).m_taps)
            if (tap.m_profileId == profile.m_profileId && tap.m_enabled)
                users.add (juce::String (tap.m_sourceName) + " (" + AnalysisHelpers::pointName (tap.m_analysisPoint) + ")");

    m_usedBy.setText (m_session.getSelectedSong() == nullptr ? juce::String()
                      : users.isEmpty() ? "Not used in " + m_session.getSelectedSongName()
                                        : "Used in " + m_session.getSelectedSongName() + " by: " + users.joinIntoString (", "),
                      juce::dontSendNotification);
    m_readOnly.setVisible (profile.m_builtIn);
    resized();
    repaint();
}

//==============================================================================
void AnalysisProfilesPanel::paintListBoxItem (int row, juce::Graphics& g, int width, int height, bool selected)
{
    if (! juce::isPositiveAndBelow (row, (int) m_rows.size()))
        return;

    const auto& p = palette();
    const auto& item = m_rows[(size_t) row];
    auto area = juce::Rectangle<int> (width, height).reduced (8, 0);

    if (item.m_header)
    {
        g.setColour (p.textDim.brighter (0.4f));
        g.setFont (ui::LookAndFeel::makeFont (11.0f, true).withExtraKerningFactor (0.08f));
        g.drawText (item.m_text.toUpperCase(), area, juce::Justification::bottomLeft, true);
        return;
    }

    if (selected)
    {
        g.setColour (p.accent.withAlpha (0.3f));
        g.fillRect (0, 0, width, height);
        g.setColour (p.accent);
        g.fillRect (0, 0, 3, height);
    }

    g.setColour (p.text);
    g.setFont (ui::LookAndFeel::makeFont (12.5f));
    g.drawText (item.m_text, area.withTrimmedLeft (8), juce::Justification::centredLeft, true);

    if (item.m_builtIn)
    {
        g.setColour (p.textDim);
        g.setFont (ui::LookAndFeel::makeFont (10.0f));
        g.drawText ("built-in", area, juce::Justification::centredRight, false);
    }
}

void AnalysisProfilesPanel::paint (juce::Graphics& g)
{
    g.fillAll (palette().bgBottom);

    if (m_profile.has_value())
        paintBands (g, m_bandsArea);
}

void AnalysisProfilesPanel::paintBands (juce::Graphics& g, juce::Rectangle<int> area)
{
    const auto& p = palette();
    g.setColour (p.arcTrack.withAlpha (0.7f));
    g.fillRoundedRectangle (area.toFloat(), 4.0f);

    std::vector<MBoxFrequencyBand> bands;

    for (const auto& a : m_profile->m_algorithmConfigurations)
        if (a.m_algorithmType == MBoxAnalysisAlgorithmType::FrequencyBand && a.m_enabled)
            bands.insert (bands.end(), a.m_frequencyBands.begin(), a.m_frequencyBands.end());

    auto plot = area.reduced (10, 8);
    auto axis = plot.removeFromBottom (16);
    constexpr double lo = 20.0, hi = 20000.0;
    auto xFor = [&] (double hz)
    {
        return (float) plot.getX() + (float) ((std::log (juce::jlimit (lo, hi, hz)) - std::log (lo)) / (std::log (hi) - std::log (lo))) * (float) plot.getWidth();
    };

    g.setFont (ui::LookAndFeel::makeFont (10.0f));

    for (const auto hz : { 20.0, 50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0, 20000.0 })
    {
        const auto x = xFor (hz);
        g.setColour (juce::Colours::white.withAlpha (0.06f));
        g.fillRect (juce::Rectangle<float> (x, (float) plot.getY(), 1.0f, (float) plot.getHeight()));
        g.setColour (p.textDim.brighter (0.3f));
        g.drawText (hz >= 1000.0 ? juce::String ((int) (hz / 1000.0)) + "k" : juce::String ((int) hz),
                    juce::Rectangle<float> (x - 18.0f, (float) axis.getY() + 2.0f, 36.0f, 12.0f), juce::Justification::centred, false);
    }

    if (bands.empty())
    {
        g.setColour (p.textDim);
        g.setFont (ui::LookAndFeel::makeFont (12.0f));
        g.drawText ("No frequency bands in this profile", plot, juce::Justification::centred, false);
        return;
    }

    // Overlapping bands go on the next row
    std::vector<double> rowEnds;
    std::vector<int> rowOf;

    for (const auto& band : bands)
    {
        size_t row = 0;

        while (row < rowEnds.size() && rowEnds[row] > band.m_minFrequency + 0.001)
            ++row;

        if (row == rowEnds.size())
            rowEnds.push_back (0.0);

        rowEnds[row] = band.m_maxFrequency;
        rowOf.push_back ((int) row);
    }

    const auto rowHeight = juce::jmin (30.0f, (float) plot.getHeight() / (float) juce::jmax<size_t> (1, rowEnds.size()));

    for (size_t i = 0; i < bands.size(); ++i)
    {
        const auto& band = bands[i];
        const auto x0 = xFor (band.m_minFrequency), x1 = xFor (band.m_maxFrequency);
        const auto r = juce::Rectangle<float> (x0 + 1.0f, (float) plot.getY() + rowHeight * (float) rowOf[i] + 2.0f, x1 - x0 - 2.0f, rowHeight - 4.0f);
        const auto colour = AnalysisHelpers::sourceColour ((int) i);
        g.setColour (colour.withAlpha (0.3f));
        g.fillRoundedRectangle (r, 3.0f);
        g.setColour (colour);
        g.drawRoundedRectangle (r, 3.0f, 1.0f);
        g.setColour (p.text);
        g.setFont (ui::LookAndFeel::makeFont (11.0f));
        g.drawFittedText (juce::String (band.m_name) + "\n" + juce::String ((int) band.m_minFrequency) + "-" + juce::String ((int) band.m_maxFrequency),
                          r.toNearestInt().reduced (2, 0), juce::Justification::centred, 2, 0.7f);
    }
}

void AnalysisProfilesPanel::resized()
{
    auto area = getLocalBounds().reduced (12);
    m_list.setBounds (area.removeFromLeft (220));
    area.removeFromLeft (14);

    auto header = area.removeFromTop (34);
    m_version.setBounds (header.removeFromRight (130).reduced (0, 4));
    m_name.setBounds (header);
    m_details.setBounds (area.removeFromTop (20));
    m_description.setBounds (area.removeFromTop (38));
    area.removeFromTop (4);

    m_bandsTitle.setBounds (area.removeFromTop (20));
    m_bandsArea = area.removeFromTop (110);
    area.removeFromTop (10);

    m_readOnly.setBounds (area.removeFromBottom (20));
    m_usedBy.setBounds (area.removeFromBottom (36));
    area.removeFromBottom (6);
    m_algorithmsTitle.setBounds (area.removeFromTop (20));
    m_algorithms.setBounds (area);
}
