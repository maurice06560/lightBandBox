#include "AnalysisResultsWindow.h"
#include "AnalysisHelpers.h"

AnalysisResultsPanel::AnalysisResultsPanel (Session& session)
    : m_session (session), m_model (std::make_unique<AnalysisResultsModel> (session, 0))
{
    m_overview = std::make_unique<AnalysisOverviewView> (*m_model, m_selection);
    m_timeline = std::make_unique<AnalysisTimelineView> (*m_model, m_selection);
    m_spectrum = std::make_unique<AnalysisSpectrumView> (*m_model, m_selection);
    m_masking = std::make_unique<AnalysisMaskingView> (*m_model, m_selection);
    m_views = { m_overview.get(), m_timeline.get(), m_spectrum.get(), m_masking.get() };

    for (auto* view : m_views)
        addChildComponent (view);

    for (auto* c : std::initializer_list<juce::Component*> { &m_sessionPicker, &m_banner, &m_tabs, &m_sources, &m_inputs, &m_slots, &m_inserts, &m_wav, &m_none })
        addAndMakeVisible (c);

    m_banner.setColour (juce::Label::textColourId, ui::LookAndFeel::getShared().getPalette().accentWarm);
    m_sources.setRowHeight (24);
    m_sources.setColour (juce::ListBox::backgroundColourId, ui::LookAndFeel::getShared().getPalette().arcTrack.withAlpha (0.6f));

    m_sessionPicker.setTooltip ("This song's analyses, newest first");
    m_sessionPicker.onChange = [this]
    {
        const auto index = m_sessionPicker.getSelectedItemIndex();

        if (juce::isPositiveAndBelow (index, (int) m_pickerSessions.size()) && m_pickerSessions[(size_t) index] != getSessionId())
            showSession (m_pickerSessions[(size_t) index]);
    };

    m_tabs.onChange = [this] (int index) { showTab (index); };

    m_inputs.setTooltip ("Check only the physical tracks' inputs, before their bank slots");
    m_slots.setTooltip ("Check only the physical tracks after their bank slots");
    m_inserts.setTooltip ("Check only each track after its inserts, and the masters: what the mix hears");
    m_wav.setTooltip ("Check only the audio tracks' WAVs as played, before their inserts");
    m_none.setTooltip ("Uncheck every source");
    m_inputs.onClick = [this] { setChecked ([] (const auto& s) { return s.m_point == MBoxAnalysisPoint::DIInput; }); };
    m_slots.onClick = [this] { setChecked ([] (const auto& s) { return s.m_point == MBoxAnalysisPoint::PostBankSlot; }); };
    m_inserts.onClick = [this] { setChecked ([] (const auto& s) { return s.m_point == MBoxAnalysisPoint::PostTrackInserts
                                                                       || s.m_point == MBoxAnalysisPoint::PostMasterInserts; }); };
    m_wav.onClick = [this] { setChecked ([] (const auto& s) { return s.m_point == MBoxAnalysisPoint::WAVSource; }); };
    m_none.onClick = [this] { setChecked ([] (const auto&) { return false; }); };

    m_selection.onChange = [this] { refreshViews(); };
    m_session.addListener (this);
    showTab (0);
}

AnalysisResultsPanel::~AnalysisResultsPanel()
{
    m_session.removeListener (this);
    m_sources.setModel (nullptr);
}

//==============================================================================
void AnalysisResultsPanel::showSession (std::int64_t sessionId)
{
    auto model = std::make_unique<AnalysisResultsModel> (m_session, sessionId);

    // The views point at the model: hand them the new one before the old goes
    for (auto* view : m_views)
        view->setModel (*model);

    m_model = std::move (model);
    m_selection.m_frameStart.reset();
    m_selection.m_pair.reset();

    m_banner.setText (m_model->getBanner(), juce::dontSendNotification);
    fillSessionPicker();
    rebuildSourceRows();
    refreshViews();
    resized();
}

void AnalysisResultsPanel::showTab (int index)
{
    m_tabs.setSelectedIndex (index, juce::dontSendNotification);

    for (size_t i = 0; i < m_views.size(); ++i)
        m_views[i]->setVisible ((int) i == index);
}

void AnalysisResultsPanel::fillSessionPicker()
{
    m_sessionPicker.clear (juce::dontSendNotification);
    m_pickerSessions.clear();

    if (! m_model->isValid())
        return;

    const auto& info = m_model->getInfo();
    const auto* song = m_session.getCore().getSongInstance (info.m_playlistName, info.m_songName);

    for (const auto& session : m_session.getCore().getAnalysisSessions (info.m_playlistName, info.m_songName))
    {
        if (session.m_state != MBoxAnalysisState::Completed)
            continue;

        juce::String range;

        if (song != nullptr)
        {
            const auto timeline = song->getTimeline();
            range = "   bars " + juce::String (timeline.ticksToBar (session.m_startTick).m_bar) + " to "
                  + juce::String (timeline.ticksToBar (session.m_endTick).m_bar);
        }

        m_pickerSessions.push_back (session.m_sessionId);
        m_sessionPicker.addItem (juce::String (session.m_songName) + "   " + AnalysisHelpers::dateText (session.m_createdAt) + range
                                     + (session.m_quality == MBoxAnalysisQuality::Incomplete ? "   (stopped early)" : ""),
                                 (int) m_pickerSessions.size());

        if (session.m_sessionId == m_model->getSessionId())
            m_sessionPicker.setSelectedId ((int) m_pickerSessions.size(), juce::dontSendNotification);
    }
}

void AnalysisResultsPanel::rebuildSourceRows()
{
    m_rows.clear();
    const auto& sources = m_model->getSources();
    juce::String group;

    for (size_t i = 0; i < sources.size(); ++i)
    {
        const auto& source = sources[i];
        const auto master = source.m_type == MBoxAnalysisSourceType::Master;
        const auto name = master ? juce::String ("Masters") : source.m_name;

        if (name != group)
        {
            group = name;
            m_rows.push_back ({ true, i, name, master || source.m_instrument == MBoxInstrumentType::Unknown
                                                   ? juce::String() : AnalysisHelpers::instrumentName (source.m_instrument) });
        }

        m_rows.push_back ({ false, i, master ? source.m_name : AnalysisHelpers::pointName (source.m_point), source.m_profileName });
    }

    m_sources.updateContent();
    m_sources.repaint();
}

void AnalysisResultsPanel::refreshViews()
{
    for (auto* view : m_views)
        view->refresh();

    m_sources.repaint();
}

void AnalysisResultsPanel::setChecked (const std::function<bool (const AnalysisResultsModel::Source&)>& predicate)
{
    for (auto& source : m_model->getSources())
        source.m_checked = predicate (source);

    refreshViews();
}

//==============================================================================
void AnalysisResultsPanel::paintListBoxItem (int row, juce::Graphics& g, int width, int height, bool)
{
    if (! juce::isPositiveAndBelow (row, (int) m_rows.size()))
        return;

    const auto& p = ui::LookAndFeel::getShared().getPalette();
    const auto& item = m_rows[(size_t) row];
    auto area = juce::Rectangle<int> (width, height).reduced (8, 0);

    if (item.m_header)
    {
        g.setColour (p.text.brighter (0.3f));
        g.setFont (ui::LookAndFeel::makeFont (12.5f, true));
        g.drawText (item.m_text, area, juce::Justification::centredLeft, true);
        g.setColour (p.textDim.brighter (0.3f));
        g.setFont (ui::LookAndFeel::makeFont (11.0f));
        g.drawText (item.m_detail, area, juce::Justification::centredRight, true);
        return;
    }

    const auto& source = m_model->getSources()[item.m_source];
    area.removeFromLeft (8);

    // Checkbox in the source's colour
    const auto box = area.removeFromLeft (14).toFloat().withSizeKeepingCentre (12.0f, 12.0f);
    g.setColour (source.m_checked ? source.m_colour : p.capBottom);
    g.fillRoundedRectangle (box, 2.5f);
    g.setColour (source.m_checked ? source.m_colour.brighter (0.3f) : p.panelBorder.brighter (0.3f));
    g.drawRoundedRectangle (box, 2.5f, 1.0f);

    if (source.m_checked)
    {
        juce::Path tick;
        tick.startNewSubPath (box.getX() + 2.5f, box.getCentreY());
        tick.lineTo (box.getX() + 5.0f, box.getBottom() - 3.0f);
        tick.lineTo (box.getRight() - 2.5f, box.getY() + 3.0f);
        g.setColour (p.textOnAccent);
        g.strokePath (tick, juce::PathStrokeType (1.6f));
    }

    area.removeFromLeft (8);
    g.setColour (source.m_checked ? p.text : p.textDim.brighter (0.2f));
    g.setFont (ui::LookAndFeel::makeFont (12.0f));
    g.drawText (item.m_text, area, juce::Justification::centredLeft, true);
    g.setColour (p.textDim);
    g.setFont (ui::LookAndFeel::makeFont (10.5f));
    g.drawText (item.m_detail, area, juce::Justification::centredRight, true);
}

void AnalysisResultsPanel::listBoxItemClicked (int row, const juce::MouseEvent&)
{
    if (! juce::isPositiveAndBelow (row, (int) m_rows.size()))
        return;

    const auto& item = m_rows[(size_t) row];
    auto& sources = m_model->getSources();

    if (item.m_header)
    {
        // A track's heading toggles all its points
        const auto name = item.m_text;
        const auto master = name == "Masters";
        bool anyChecked = false;

        for (const auto& s : sources)
            if ((master ? s.m_type == MBoxAnalysisSourceType::Master : (s.m_name == name && s.m_type != MBoxAnalysisSourceType::Master)))
                anyChecked = anyChecked || s.m_checked;

        for (auto& s : sources)
            if ((master ? s.m_type == MBoxAnalysisSourceType::Master : (s.m_name == name && s.m_type != MBoxAnalysisSourceType::Master)))
                s.m_checked = ! anyChecked;
    }
    else
    {
        sources[item.m_source].m_checked = ! sources[item.m_source].m_checked;
    }

    refreshViews();
}

//==============================================================================
void AnalysisResultsPanel::paint (juce::Graphics& g)
{
    g.fillAll (ui::LookAndFeel::getShared().getPalette().bgBottom);
}

void AnalysisResultsPanel::resized()
{
    auto area = getLocalBounds().reduced (12);
    auto top = area.removeFromTop (30);
    m_tabs.setBounds (top.removeFromRight (380).reduced (0, 1));
    top.removeFromRight (12);
    m_sessionPicker.setBounds (top.removeFromLeft (juce::jmin (480, top.getWidth())).reduced (0, 2));
    area.removeFromTop (6);

    m_banner.setVisible (m_banner.getText().isNotEmpty());

    if (m_banner.isVisible())
        m_banner.setBounds (area.removeFromTop (22));

    area.removeFromTop (6);

    auto left = area.removeFromLeft (280);
    auto buttons = left.removeFromBottom (28);
    left.removeFromBottom (6);
    m_sources.setBounds (left);

    const std::array<ui::Button*, 5> pointButtons { &m_inputs, &m_slots, &m_inserts, &m_wav, &m_none };
    const auto buttonWidth = buttons.getWidth() / (int) pointButtons.size();

    for (auto* button : pointButtons)
        button->setBounds (buttons.removeFromLeft (buttonWidth).reduced (2, 0));

    area.removeFromLeft (12);

    for (auto* view : m_views)
        view->setBounds (area);
}
