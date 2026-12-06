#include "ListEditorPanel.h"
#include "AnalysisHelpers.h"
#include "AnalysisTab.h"
#include "TempoMap.h"

#include <set>

namespace
{
    /** "Field name" + control rows used by the Song and Track pages. */
    struct FormRow
    {
        std::unique_ptr<ui::Label> caption;
        juce::Component* control;
        int height;
    };

    /** Lays out the rows whose control is visible, from the top; returns the height used. */
    int layoutForm (std::vector<FormRow>& rows, juce::Rectangle<int> area, int captionWidth)
    {
        const auto top = area.getY();

        for (auto& row : rows)
        {
            if (row.control != nullptr && ! row.control->isVisible())
                continue;

            auto line = area.removeFromTop (row.height);
            area.removeFromTop (8);

            if (row.caption != nullptr)
                row.caption->setBounds (line.removeFromLeft (captionWidth));

            if (row.control != nullptr)
                row.control->setBounds (line);
        }

        return area.getY() - top;
    }

    /** Shows or hides a row (its caption too). */
    void showRow (std::vector<FormRow>& rows, juce::Component& control, bool shouldShow)
    {
        for (auto& row : rows)
        {
            if (row.control != &control)
                continue;

            control.setVisible (shouldShow);

            if (row.caption != nullptr)
                row.caption->setVisible (shouldShow);
        }
    }

    std::unique_ptr<ui::Label> caption (const juce::String& text)
    {
        return std::make_unique<ui::Label> (text, ui::Label::Style::Caption);
    }

    /** A Value label the user edits by double-clicking. */
    void makeEditable (ui::Label& label, std::function<void (const juce::String&)> onCommit)
    {
        label.setEditable (false, true);
        label.setTooltip ("Double-click to edit");
        label.onTextChange = [&label, commit = std::move (onCommit)] { commit (label.getText()); };
    }

    /** Parses a position typed by the user and checks it against the song's signatures. */
    juce::Result parseSongPosition (const MBoxSong& song, const juce::String& text, Bar& result)
    {
        const auto position = UIHelpers::parsePosition (text);

        if (! position.has_value())
            return juce::Result::fail ("Invalid position \"" + text + "\" (e.g. 5 or 5 2 1 0)");

        if (! song.getTimeline().isValidPosition (*position))
            return juce::Result::fail ("Position " + UIHelpers::positionText (*position) + " doesn't exist in this song's signatures");

        result = *position;
        return juce::Result::ok();
    }
}

//==============================================================================
int ListEditorPanel::idForOutputs (Outputs outputs)
{
    const auto [first, second] = outputs;

    if (first < 0)
        return noOutputsId;

    return second < 0 ? 2000 + first + 1 : 1000 + (first + 1) * 100 + second + 1;
}

ListEditorPanel::Outputs ListEditorPanel::outputsForId (int id)
{
    if (id >= 2000)
        return { id - 2000 - 1, -1 };

    if (id >= 1000)
        return { (id - 1000) / 100 - 1, (id - 1000) % 100 - 1 };

    return noOutputs;
}

juce::String ListEditorPanel::outputsText (Outputs outputs)
{
    const auto [first, second] = outputs;

    if (first < 0)
        return "N/A";

    return second < 0 ? juce::String (first + 1) + " mono" : juce::String (first + 1) + "/" + juce::String (second + 1);
}

juce::PopupMenu ListEditorPanel::outputsMenu (const std::vector<std::string>& outputNames, Outputs current, const juce::String& noneText)
{
    juce::PopupMenu menu;
    const auto count = juce::jmax (2, (int) outputNames.size());
    auto name = [&] (int channel) { return channel < (int) outputNames.size() ? juce::String (outputNames[(size_t) channel]) : juce::String(); };
    const auto currentId = idForOutputs (current);
    auto found = false;

    auto add = [&] (int id, const juce::String& text)
    {
        found = found || id == currentId;
        menu.addItem (id, text, true, id == currentId);
    };

    add (noOutputsId, noneText);
    menu.addSectionHeader ("Stereo");

    for (int left = 0; left + 1 < count; left += 2)
        add (idForOutputs ({ left, left + 1 }), juce::String (left + 1) + "/" + juce::String (left + 2) + "   "
                                                    + name (left) + (name (left).isNotEmpty() ? " + " : "") + name (left + 1));

    menu.addSectionHeader ("Mono");

    for (int channel = 0; channel < count; ++channel)
        add (idForOutputs ({ channel, -1 }), juce::String (channel + 1) + "   " + name (channel));

    // Outputs the current device doesn't have (e.g. saved with another device) stay listed
    if (! found)
        menu.addItem (currentId, outputsText (current), true, true);

    return menu;
}

//==============================================================================
/** The selected song's settings, and its metronome. */
class SongPage final : public juce::Component
{
public:
    explicit SongPage (Session& session) : m_session (session)
    {
        makeEditable (m_name, [this] (const juce::String& text)
        {
            if (text.trim() != m_session.getSelectedSongName())
                m_session.renameSong (m_session.getSelectedPlaylistName(), m_session.getSelectedSongName(), text.trim());
            else
                refresh();
        });

        makeEditable (m_leftLocator, [this] (const juce::String& text) { setLocator (text, true); });
        makeEditable (m_rightLocator, [this] (const juce::String& text) { setLocator (text, false); });

        makeEditable (m_totalBars, [this] (const juce::String& text)
        {
            const auto bars = text.trim().getIntValue();

            if (bars < 1)
            {
                m_session.setStatus ("A song has at least one bar", true);
                refresh();
                return;
            }

            m_session.editSong ([bars] (MBoxSong& s)
                                {
                                    s.setTotalBar (bars);
                                    return s.getTotalBar() == bars ? juce::Result::ok()
                                                                   : juce::Result::fail ("The song can't end before its right locator: move it first");
                                },
                                "The song has " + juce::String (bars) + " bars");
        });

        m_metronome.addItem ("Off", offId);
        m_metronome.addItem ("Count-in only", countInId);
        m_metronome.addItem ("On", onId);
        m_metronome.setTooltip ("Count-in only: the " + juce::String (countInBeats) + "-beat count-in plays, then the click stays silent");
        m_metronome.onChange = [this]
        {
            const auto id = m_metronome.getSelectedId();
            m_session.setMetronomeState (id == offId ? MetronomeState::Off : id == countInId ? MetronomeState::FourCountdownOnly : MetronomeState::On);
        };

        m_volume.setRange (-60.0, maxVolumeDb, 0.5);
        m_volume.setTextValueSuffix (" dB");
        m_volume.setTooltip ("The click's level in the mix shown in the mixer, for every song");
        m_volume.onValueChange = [this]
        {
            m_session.setMetronomeVolume (m_volume.getValue());
            m_volumeValue.setText (UIHelpers::volumeText (m_volume.getValue()), juce::dontSendNotification);
        };
        m_volumeRow.addAndMakeVisible (m_volume);
        m_volumeRow.addAndMakeVisible (m_volumeValue);

        m_rows.push_back ({ caption ("Name"), &m_name, 30 });
        m_rows.push_back ({ caption ("Left locator"), &m_leftLocator, 30 });
        m_rows.push_back ({ caption ("Right locator"), &m_rightLocator, 30 });
        m_rows.push_back ({ caption ("Bars"), &m_totalBars, 30 });
        m_rows.push_back ({ caption ("Length"), &m_length, 30 });
        m_rows.push_back ({ nullptr, &m_metronomeHeading, 30 });
        m_rows.push_back ({ caption ("Click"), &m_metronome, 34 });
        m_rows.push_back ({ caption ("Level"), &m_volumeRow, 30 });

        for (auto& row : m_rows)
        {
            if (row.caption != nullptr)
                addAndMakeVisible (*row.caption);

            addAndMakeVisible (row.control);
        }

        addAndMakeVisible (m_placeholder);
        refresh();
    }

    void refresh()
    {
        auto* song = m_session.getSelectedSong();
        const auto hasSong = song != nullptr;

        for (int i = 0; i < getNumChildComponents(); ++i)
            getChildComponent (i)->setVisible (hasSong);

        m_placeholder.setVisible (! hasSong);

        if (! hasSong)
            return;

        m_name.setText (song->getName(), juce::dontSendNotification);
        m_leftLocator.setText (UIHelpers::positionText (song->getLeftLocator()), juce::dontSendNotification);
        m_rightLocator.setText (UIHelpers::positionText (song->getRightLocator()), juce::dontSendNotification);
        m_totalBars.setText (juce::String (song->getTotalBar()), juce::dontSendNotification);

        // The metronome stays editable while playing or paused; the song's structure doesn't
        const auto unlocked = ! m_session.isEditLocked();

        for (auto* label : { &m_name, &m_leftLocator, &m_rightLocator, &m_totalBars })
            label->setEnabled (unlocked);

        // What plays: from the left locator to the right one
        const TempoMap tempoMap (*song);
        m_length.setText (UIHelpers::timeText (tempoMap.toSeconds (song->getRightLocator()) - tempoMap.toSeconds (song->getLeftLocator())),
                          juce::dontSendNotification);

        const auto state = song->getMetronomeState();
        m_metronome.setSelectedId (state == MetronomeState::Off ? offId : state == MetronomeState::FourCountdownOnly ? countInId : onId,
                                   juce::dontSendNotification);

        const auto& bus = m_session.getSelectedMixBus();

        if (! m_volume.isMouseButtonDown())
            m_volume.setValue (bus.getClickVolume(), juce::dontSendNotification);

        m_volumeValue.setText (UIHelpers::volumeText (bus.getClickVolume()) + " in " + bus.getName(), juce::dontSendNotification);
    }

    void resized() override
    {
        auto area = getLocalBounds();
        m_placeholder.setBounds (area.withHeight (60));

        layoutForm (m_rows, area, 100);

        auto volume = m_volumeRow.getLocalBounds();
        m_volumeValue.setBounds (volume.removeFromRight (volume.getWidth() * 2 / 5));
        m_volume.setBounds (volume.reduced (0, 4));
    }

private:
    void setLocator (const juce::String& text, bool left)
    {
        auto* song = m_session.getSelectedSong();
        Bar position;

        if (song == nullptr)
            return;

        if (const auto result = parseSongPosition (*song, text, position); result.failed())
        {
            m_session.report (result);
            refresh();
            return;
        }

        m_session.editSong ([position, left] (MBoxSong& s) { return left ? s.setLeftLocator (position) : s.setRightLocator (position); },
                            (left ? "Left locator at " : "Right locator at ") + UIHelpers::positionText (position));
    }

    Session& m_session;
    std::vector<FormRow> m_rows;

    static constexpr int offId = 1, countInId = 2, onId = 3;

    ui::Label m_name { {}, ui::Label::Style::Value };
    ui::Label m_leftLocator { {}, ui::Label::Style::Value };
    ui::Label m_rightLocator { {}, ui::Label::Style::Value };
    ui::Label m_totalBars { {}, ui::Label::Style::Value };
    ui::Label m_length { {}, ui::Label::Style::Body };
    ui::Label m_metronomeHeading { "Metronome", ui::Label::Style::Heading };
    juce::ComboBox m_metronome;
    juce::Component m_volumeRow;
    ui::Fader m_volume { ui::Fader::Orientation::Horizontal };
    ui::Label m_volumeValue { {}, ui::Label::Style::Caption };
    ui::Label m_placeholder { "No song selected", ui::Label::Style::Caption };
};

//==============================================================================
/** A Position | value | ... list with + and - buttons, editable in place (double-click a cell). */
class EventTable : public juce::Component,
                   public juce::TableListBoxModel
{
public:
    struct Column
    {
        juce::String name;
        int width;
        bool editable;
    };

    EventTable (Session& session, std::vector<Column> columns) : m_session (session), m_columns (std::move (columns))
    {
        for (size_t i = 0; i < m_columns.size(); ++i)
            m_table.getHeader().addColumn (m_columns[i].name, (int) i + 1, m_columns[i].width, 30, -1,
                                           juce::TableHeaderComponent::notSortable | (i + 1 == m_columns.size() ? juce::TableHeaderComponent::defaultFlags : 0));

        m_table.getHeader().setStretchToFitActive (true);
        m_table.setHeaderHeight (28);
        m_table.setRowHeight (28);
        m_table.setColour (juce::ListBox::backgroundColourId, ui::LookAndFeel::getShared().getPalette().arcTrack.withAlpha (0.6f));

        m_add.onClick = [this] { m_session.report (addRow()); };
        m_remove.onClick = [this]
        {
            const auto row = m_table.getSelectedRow();

            if (row < 0)
                m_session.setStatus ("Select a row to delete", true);
            else
                m_session.report (deleteRow (row));
        };

        m_add.setTooltip ("Add an entry at the edit cursor");
        m_remove.setTooltip ("Delete the selected entry");

        for (auto* c : std::initializer_list<juce::Component*> { &m_add, &m_remove, &m_caption, &m_table, &m_hint })
            addAndMakeVisible (c);
    }

    ~EventTable() override
    {
        // By now the derived table is gone, so the list must not call back into getNumRows() & co.
        m_table.setModel (nullptr);
    }

    void refresh()
    {
        // The model is attached here rather than in the constructor: the table queries it straight away,
        // and the row methods are pure virtual until the derived class is fully constructed.
        if (m_table.getTableListBoxModel() == nullptr)
            m_table.setModel (this);

        m_table.updateContent();
        m_table.repaint();
        m_caption.setText (getCaption(), juce::dontSendNotification);
        m_hint.setText (getHint(), juce::dontSendNotification);
        m_add.setEnabled (canAdd() && ! m_session.isEditLocked());
        // Same rule as adding (no song, or an audio track for the bankslots: nothing to edit), and something to delete.
        m_remove.setEnabled (canAdd() && getNumRows() > 0 && ! m_session.isEditLocked());
    }

    void selectRow (int row)
    {
        if (row >= 0)
        {
            m_table.selectRow (row);
            m_table.scrollToEnsureRowIsOnscreen (row);
        }
    }

    virtual int rowForPosition (const Bar&) = 0;

    void resized() override
    {
        auto area = getLocalBounds();
        auto toolbar = area.removeFromTop (34);
        m_add.setBounds (toolbar.removeFromLeft (40));
        toolbar.removeFromLeft (4);
        m_remove.setBounds (toolbar.removeFromLeft (40));
        toolbar.removeFromLeft (10);
        m_caption.setBounds (toolbar);
        area.removeFromTop (8);
        m_hint.setBounds (getHint().isNotEmpty() ? area.removeFromBottom (40) : juce::Rectangle<int>());
        m_table.setBounds (area);
    }

    //==============================================================================
    void paintRowBackground (juce::Graphics& g, int row, int width, int height, bool selected) override
    {
        const auto& palette = ui::LookAndFeel::getShared().getPalette();
        g.setColour (row % 2 == 0 ? palette.panelFill.brighter (0.03f) : palette.panelFill.darker (0.1f));
        g.fillRect (0, 0, width, height);

        if (selected)
        {
            g.setColour (palette.accent.withAlpha (0.35f));
            g.fillRect (0, 0, width, height);
            g.setColour (palette.accent);
            g.fillRect (0, 0, 3, height);
        }
    }

    void paintCell (juce::Graphics& g, int row, int columnId, int width, int height, bool) override
    {
        // The list can paint before refresh() catches up with a new song or track selection (the loading
        // overlay forces a repaint inside Session::selectSong), so its row count may be stale.
        if (row >= getNumRows())
            return;

        if (isCellEditable (row, columnId) || hasCustomCell (columnId))
            return;   // a component draws it

        const auto& palette = ui::LookAndFeel::getShared().getPalette();
        g.setColour (columnId == 1 && row == 0 ? palette.textDim.brighter (0.3f) : palette.text);
        g.setFont (ui::LookAndFeel::makeFont (13.0f));
        g.drawText (getCellText (row, columnId), juce::Rectangle<int> (width, height).reduced (8, 0),
                    columnId == 1 ? juce::Justification::centredRight : juce::Justification::centredLeft, true);
    }

    juce::Component* refreshComponentForCell (int row, int columnId, bool, juce::Component* existing) override
    {
        if (row >= getNumRows())   // stale row count, as in paintCell()
        {
            delete existing;
            return nullptr;
        }

        if (hasCustomCell (columnId))
            return createCustomCell (row, columnId, existing);

        if (! isCellEditable (row, columnId))
        {
            delete existing;
            return nullptr;
        }

        auto* cell = dynamic_cast<EditableCell*> (existing);

        if (cell == nullptr)
        {
            delete existing;
            cell = new EditableCell (*this);
        }

        cell->setCell (row, columnId, getCellText (row, columnId));
        cell->setEnabled (! m_session.isEditLocked());
        return cell;
    }

    void cellClicked (int row, int, const juce::MouseEvent&) override
    {
        m_table.selectRow (row);
    }

    void deleteKeyPressed (int row) override
    {
        m_session.report (deleteRow (row));
    }

    void commitCell (int row, int columnId, const juce::String& text)
    {
        if (row >= getNumRows())
            return;

        if (const auto result = setCellText (row, columnId, text); result.failed())
        {
            m_session.report (result);
            refresh();
        }
    }

protected:
    virtual juce::String getCaption() = 0;
    virtual juce::String getHint() = 0;
    virtual bool canAdd() = 0;
    virtual juce::String getCellText (int row, int columnId) = 0;
    virtual bool isCellEditable (int row, int columnId) = 0;
    virtual juce::Result setCellText (int row, int columnId, const juce::String& text) = 0;
    virtual juce::Result addRow() = 0;
    virtual juce::Result deleteRow (int row) = 0;
    virtual bool hasCustomCell (int) { return false; }
    virtual juce::Component* createCustomCell (int, int, juce::Component* existing) { delete existing; return nullptr; }

    Session& m_session;
    juce::TableListBox m_table;

private:
    /** A table cell edited in place by double-clicking. */
    class EditableCell final : public juce::Label
    {
    public:
        explicit EditableCell (EventTable& owner) : m_owner (owner)
        {
            setEditable (false, true);
            setJustificationType (juce::Justification::centredLeft);
            setColour (juce::Label::textColourId, ui::LookAndFeel::getShared().getPalette().text.brighter (0.2f));
            setFont (ui::LookAndFeel::makeFont (13.0f));
            setBorderSize ({ 1, 8, 1, 8 });
            // Committing refreshes the table, which may rebuild this very cell, so it runs after the callback returns.
            onTextChange = [this]
            {
                juce::MessageManager::callAsync ([table = juce::Component::SafePointer<EventTable> (&m_owner),
                                                  row = m_row, column = m_column, text = getText()]
                {
                    if (table != nullptr)
                        table->commitCell (row, column, text);
                });
            };
        }

        void setCell (int row, int column, const juce::String& text)
        {
            m_row = row;
            m_column = column;
            setJustificationType (column == 1 ? juce::Justification::centredRight : juce::Justification::centredLeft);
            setText (text, juce::dontSendNotification);
        }

        void mouseDown (const juce::MouseEvent& e) override
        {
            m_owner.m_table.selectRow (m_row);
            juce::Label::mouseDown (e);
        }

    private:
        EventTable& m_owner;
        int m_row = 0, m_column = 0;
    };

    std::vector<Column> m_columns;
    ui::IconButton m_add { ui::IconButton::Icon::Plus };
    ui::IconButton m_remove { ui::IconButton::Icon::Minus };
    ui::Label m_caption { {}, ui::Label::Style::Heading };
    ui::Label m_hint { {}, ui::Label::Style::Caption };
};

//==============================================================================
class TempoTable final : public EventTable
{
public:
    explicit TempoTable (Session& session)
        : EventTable (session, { { "Position", 110, true }, { "Tempo", 90, true }, { "Time", 90, false } })
    {
    }

    int getNumRows() override
    {
        auto* song = m_session.getSelectedSong();
        return song != nullptr ? (int) song->getTempoGrid().size() : 0;
    }

    int rowForPosition (const Bar& position) override
    {
        auto* song = m_session.getSelectedSong();

        if (song == nullptr)
            return -1;

        const auto& grid = song->getTempoGrid();

        for (size_t i = 0; i < grid.size(); ++i)
            if (grid[i].first == position)
                return (int) i;

        return -1;
    }

protected:
    juce::String getCaption() override { return "Tempo changes"; }
    juce::String getHint() override    { return "Double-click a cell to edit. Positions are bar beat division tick. The first tempo can be changed, not deleted."; }
    bool canAdd() override             { return m_session.getSelectedSong() != nullptr; }

    juce::String getCellText (int row, int columnId) override
    {
        auto* song = m_session.getSelectedSong();
        const auto& [bar, bpm] = song->getTempoGrid()[(size_t) row];

        switch (columnId)
        {
            case 1:  return UIHelpers::positionText (bar);
            case 2:  return juce::String (bpm) + " BPM";
            default: return UIHelpers::timeText (TempoMap (*song).toSeconds (bar));
        }
    }

    bool isCellEditable (int row, int columnId) override { return columnId == 2 || (columnId == 1 && row > 0); }

    juce::Result setCellText (int row, int columnId, const juce::String& text) override
    {
        auto* song = m_session.getSelectedSong();
        const auto [bar, bpm] = song->getTempoGrid()[(size_t) row];

        if (columnId == 2)
        {
            const auto value = text.getIntValue();
            return m_session.editSong ([&] (MBoxSong& s) { return s.addTempo ({ bar, value }); }, juce::String (value) + " BPM at " + UIHelpers::positionText (bar));
        }

        Bar position;

        if (auto r = parseSongPosition (*song, text, position); r.failed())
            return r;

        return m_session.editSong ([&] (MBoxSong& s)
                                   {
                                       s.removeTempo (bar);

                                       if (auto r = s.addTempo ({ position, bpm }); r.failed())
                                       {
                                           s.addTempo ({ bar, bpm });
                                           return r;
                                       }

                                       return juce::Result::ok();
                                   },
                                   "Tempo moved to " + UIHelpers::positionText (position));
    }

    juce::Result addRow() override
    {
        auto* song = m_session.getSelectedSong();
        const auto position = m_session.getCursor();

        if (rowForPosition (position) >= 0)
            return juce::Result::fail ("There is already a tempo at " + UIHelpers::positionText (position) + ": move the edit cursor first");

        int bpm = song->getTempoGrid().front().second;

        for (const auto& [bar, tempo] : song->getTempoGrid())
            if (! (position < bar))
                bpm = tempo;

        const auto result = m_session.editSong ([&] (MBoxSong& s) { return s.addTempo ({ position, bpm }); },
                                                "Tempo added at " + UIHelpers::positionText (position));
        selectRow (rowForPosition (position));
        return result;
    }

    juce::Result deleteRow (int row) override
    {
        auto* song = m_session.getSelectedSong();
        const auto bar = song->getTempoGrid()[(size_t) row].first;
        return m_session.editSong ([&] (MBoxSong& s) { return s.removeTempo (bar); }, "Tempo at " + UIHelpers::positionText (bar) + " deleted");
    }
};

//==============================================================================
class SignatureTable final : public EventTable
{
public:
    explicit SignatureTable (Session& session)
        : EventTable (session, { { "Bar", 80, true }, { "Signature", 110, true }, { "Beats", 80, false } })
    {
    }

    int getNumRows() override
    {
        auto* song = m_session.getSelectedSong();
        return song != nullptr ? (int) song->getSignatureGrid().size() : 0;
    }

    int rowForPosition (const Bar& position) override
    {
        auto* song = m_session.getSelectedSong();

        if (song == nullptr)
            return -1;

        const auto& grid = song->getSignatureGrid();

        for (size_t i = 0; i < grid.size(); ++i)
            if (grid[i].first.m_bar == position.m_bar)
                return (int) i;

        return -1;
    }

protected:
    juce::String getCaption() override { return "Time signatures"; }
    juce::String getHint() override    { return "Signatures change at the start of a bar. Type values like 7/8. The first one can be changed, not deleted."; }
    bool canAdd() override             { return m_session.getSelectedSong() != nullptr; }

    juce::String getCellText (int row, int columnId) override
    {
        const auto& [bar, signature] = m_session.getSelectedSong()->getSignatureGrid()[(size_t) row];

        switch (columnId)
        {
            case 1:  return juce::String (bar.m_bar);
            case 2:  return UIHelpers::signatureText (signature);
            default: return juce::String (signature.m_numerator) + " per bar";
        }
    }

    bool isCellEditable (int row, int columnId) override { return columnId == 2 || (columnId == 1 && row > 0); }

    juce::Result setCellText (int row, int columnId, const juce::String& text) override
    {
        const auto [bar, signature] = m_session.getSelectedSong()->getSignatureGrid()[(size_t) row];

        if (columnId == 2)
        {
            const auto parsed = UIHelpers::parseSignature (text);

            if (! parsed.has_value())
                return juce::Result::fail ("Invalid signature \"" + text + "\": numerator 1-32, denominator 2, 4, 8 or 16");

            return m_session.editSong ([&] (MBoxSong& s) { return s.addSignature ({ bar, *parsed }); },
                                       UIHelpers::signatureText (*parsed) + " from bar " + juce::String (bar.m_bar));
        }

        const auto newBar = text.trim().getIntValue();

        if (newBar < 2)
            return juce::Result::fail ("Signature changes go at bar 2 or later (bar 1 always has one)");

        return m_session.editSong ([&] (MBoxSong& s)
                                   {
                                       s.removeSignature (bar);

                                       if (auto r = s.addSignature ({ Bar { newBar, 1, 1, 0 }, signature }); r.failed())
                                       {
                                           s.addSignature ({ bar, signature });
                                           return r;
                                       }

                                       return juce::Result::ok();
                                   },
                                   "Signature moved to bar " + juce::String (newBar));
    }

    juce::Result addRow() override
    {
        auto* song = m_session.getSelectedSong();
        const auto position = Bar { m_session.getCursor().m_bar, 1, 1, 0 };

        if (song == nullptr)
            return juce::Result::fail ("No song selected");

        if (rowForPosition (position) >= 0)
            return juce::Result::fail ("Bar " + juce::String (position.m_bar) + " already has a signature: move the edit cursor first");

        const auto signature = song->getTimeline().getSignatureAtBar (position.m_bar);
        const auto result = m_session.editSong ([&] (MBoxSong& s) { return s.addSignature ({ position, signature }); },
                                                "Signature added at bar " + juce::String (position.m_bar) + ": double-click it to change it");
        selectRow (rowForPosition (position));
        return result;
    }

    juce::Result deleteRow (int row) override
    {
        const auto bar = m_session.getSelectedSong()->getSignatureGrid()[(size_t) row].first;
        return m_session.editSong ([&] (MBoxSong& s) { return s.removeSignature (bar); }, "Signature at bar " + juce::String (bar.m_bar) + " deleted");
    }
};

//==============================================================================
class BankslotTable final : public EventTable
{
public:
    explicit BankslotTable (Session& session)
        : EventTable (session, { { "Position", 100, true }, { "Bank / Slot", 150, false }, { "Effects", 120, false } })
    {
    }

    int getNumRows() override
    {
        auto* track = physicalTrack();
        return track != nullptr ? (int) track->getBankSlotChanges().size() : 0;
    }

    int rowForPosition (const Bar& position) override
    {
        auto* track = physicalTrack();

        if (track == nullptr)
            return -1;

        const auto& grid = track->getBankSlotChanges();

        for (size_t i = 0; i < grid.size(); ++i)
            if (grid[i].first == position)
                return (int) i;

        return -1;
    }

protected:
    MBoxPhysicalTrack* physicalTrack()
    {
        return dynamic_cast<MBoxPhysicalTrack*> (m_session.getSelectedTrack());
    }

    juce::String getCaption() override
    {
        auto* track = m_session.getSelectedTrack();

        if (track == nullptr)
            return "No track selected";

        return track->getName() + (physicalTrack() != nullptr ? " bankslots" : " is not a physical track");
    }

    juce::String getHint() override
    {
        return physicalTrack() != nullptr ? "From each position the track's input plays through that bankslot's effects, until the next switch."
                                          : "Bankslots apply to Physical tracks: select one in the arrangement.";
    }

    bool canAdd() override { return physicalTrack() != nullptr; }

    bool hasCustomCell (int columnId) override { return columnId == 2; }

    static int idFor (MBoxSlotRef ref)        { return (ref.m_bank - 1) * numberOfSlotsPerBanks + ref.m_slot; }
    static MBoxSlotRef refFor (int id)        { return { (id - 1) / numberOfSlotsPerBanks + 1, (id - 1) % numberOfSlotsPerBanks + 1 }; }

    juce::Component* createCustomCell (int row, int, juce::Component* existing) override
    {
        auto* box = dynamic_cast<juce::ComboBox*> (existing);

        if (box == nullptr)
        {
            delete existing;
            box = new juce::ComboBox();
        }

        box->clear (juce::dontSendNotification);
        const auto banks = m_session.getBanks();

        for (int b = 1; b <= numberOfBanks; ++b)
        {
            box->addSectionHeading (banks[(size_t) b - 1].m_name);

            for (int slot = 1; slot <= numberOfSlotsPerBanks; ++slot)
                box->addItem (UIHelpers::bankSlotName (banks, { b, slot }), idFor ({ b, slot }));
        }

        const auto ref = physicalTrack()->getBankSlotChanges()[(size_t) row].second;
        box->setSelectedId (idFor (ref), juce::dontSendNotification);
        box->setEnabled (! m_session.isEditLocked());
        box->setColour (juce::ComboBox::backgroundColourId, UIHelpers::bankColour (ref.m_bank).withAlpha (0.35f).darker (0.4f));
        box->onChange = [this, row, box]
        {
            // As with text cells: apply after the callback, since the edit rebuilds this combo box
            juce::MessageManager::callAsync ([table = juce::Component::SafePointer<BankslotTable> (this), row, id = box->getSelectedId()]
            {
                if (table != nullptr && id > 0)
                    table->setBankslot (row, refFor (id));
            });
        };

        return box;
    }

    /** Applies an edit to the selected physical track. */
    juce::Result editPhysical (const std::function<juce::Result (MBoxPhysicalTrack&)>& edit, const juce::String& message)
    {
        return m_session.editTrack ([&edit] (MBoxTrack& t)
                                    {
                                        auto* physical = dynamic_cast<MBoxPhysicalTrack*> (&t);
                                        return physical != nullptr ? edit (*physical) : juce::Result::fail ("Not a physical track");
                                    },
                                    message);
    }

    void setBankslot (int row, MBoxSlotRef newRef)
    {
        auto* track = physicalTrack();

        if (track == nullptr || row >= (int) track->getBankSlotChanges().size())
            return;

        const auto position = track->getBankSlotChanges()[(size_t) row].first;

        editPhysical ([&] (MBoxPhysicalTrack& t) { t.setBankSlotChange (position, newRef); return juce::Result::ok(); },
                      UIHelpers::bankSlotName (m_session.getBanks(), newRef) + " from " + UIHelpers::positionText (position));
    }

    juce::String getCellText (int row, int columnId) override
    {
        const auto& [bar, ref] = physicalTrack()->getBankSlotChanges()[(size_t) row];

        if (columnId == 1)
            return UIHelpers::positionText (bar);

        return UIHelpers::bankSlotEffects (m_session.getBanks(), ref);
    }

    bool isCellEditable (int, int columnId) override { return columnId == 1; }

    juce::Result setCellText (int row, int, const juce::String& text) override
    {
        auto* song = m_session.getSelectedSong();
        Bar position;

        if (auto r = parseSongPosition (*song, text, position); r.failed())
            return r;

        const auto [bar, ref] = physicalTrack()->getBankSlotChanges()[(size_t) row];

        if (rowForPosition (position) >= 0 && position != bar)
            return juce::Result::fail ("There is already a switch at " + UIHelpers::positionText (position));

        return editPhysical ([bar, ref, position] (MBoxPhysicalTrack& t)
                             {
                                 t.removeBankSlotChange (bar);
                                 t.setBankSlotChange (position, ref);
                                 return juce::Result::ok();
                             },
                             "Bankslot switch moved to " + UIHelpers::positionText (position));
    }

    juce::Result addRow() override
    {
        auto* track = physicalTrack();

        if (track == nullptr)
            return juce::Result::fail ("Select a Physical track first");

        const auto position = Bar { m_session.getCursor().m_bar, 1, 1, 0 };

        if (rowForPosition (position) >= 0)
            return juce::Result::fail ("There is already a switch at bar " + juce::String (position.m_bar) + ": move the edit cursor first");

        // Continue with the bankslot already active there, or Bank 1 / Slot 1
        const auto ref = track->getSlotAt (position).value_or (MBoxSlotRef {});
        const auto result = editPhysical ([&] (MBoxPhysicalTrack& t) { t.setBankSlotChange (position, ref); return juce::Result::ok(); },
                                          "Bankslot switch added at bar " + juce::String (position.m_bar));
        selectRow (rowForPosition (position));
        return result;
    }

    juce::Result deleteRow (int row) override
    {
        const auto position = physicalTrack()->getBankSlotChanges()[(size_t) row].first;
        return editPhysical ([position] (MBoxPhysicalTrack& t)
                             {
                                 return t.removeBankSlotChange (position) ? juce::Result::ok() : juce::Result::fail ("No switch there");
                             },
                             "Bankslot switch deleted");
    }
};

//==============================================================================
/** The cue clicks of the selected Info track: where each group of clicks starts. */
class CueTable final : public EventTable
{
public:
    explicit CueTable (Session& session)
        : EventTable (session, { { "Position", 110, true }, { "Clicks", 70, false }, { "Time", 90, false } })
    {
    }

    int getNumRows() override
    {
        auto* track = infoTrack();
        return track != nullptr ? (int) track->getInfoClicks().size() : 0;
    }

    int rowForPosition (const Bar& position) override
    {
        auto* track = infoTrack();

        if (track == nullptr)
            return -1;

        const auto& cues = track->getInfoClicks();

        for (size_t i = 0; i < cues.size(); ++i)
            if (cues[i] == position)
                return (int) i;

        return -1;
    }

protected:
    MBoxInfoTrack* infoTrack()
    {
        return dynamic_cast<MBoxInfoTrack*> (m_session.getSelectedTrack());
    }

    juce::String getCaption() override { return "Cues"; }
    juce::String getHint() override    { return {}; }   // the track page explains them
    bool canAdd() override             { return infoTrack() != nullptr; }

    juce::String getCellText (int row, int columnId) override
    {
        auto* song = m_session.getSelectedSong();
        const auto position = infoTrack()->getInfoClicks()[(size_t) row];

        switch (columnId)
        {
            case 1:  return UIHelpers::positionText (position);
            case 2:  return juce::String (song->getTimeline().getSignatureAtBar (position.m_bar).m_numerator);
            default: return UIHelpers::timeText (TempoMap (*song).toSeconds (position));
        }
    }

    bool isCellEditable (int, int columnId) override { return columnId == 1; }

    /** Applies an edit to the selected info track. */
    juce::Result editInfo (const std::function<juce::Result (MBoxInfoTrack&)>& edit, const juce::String& message)
    {
        return m_session.editTrack ([&edit] (MBoxTrack& t)
                                    {
                                        auto* info = dynamic_cast<MBoxInfoTrack*> (&t);
                                        return info != nullptr ? edit (*info) : juce::Result::fail ("Not an info track");
                                    },
                                    message);
    }

    juce::Result setCellText (int row, int, const juce::String& text) override
    {
        auto* song = m_session.getSelectedSong();
        Bar position;

        if (auto r = parseSongPosition (*song, text, position); r.failed())
            return r;

        const auto old = infoTrack()->getInfoClicks()[(size_t) row];

        if (rowForPosition (position) >= 0 && position != old)
            return juce::Result::fail ("There is already a cue at " + UIHelpers::positionText (position));

        const auto result = editInfo ([old, position] (MBoxInfoTrack& t)
                                      {
                                          t.removeInfoClick (old);
                                          t.addInfoClick (position);
                                          return juce::Result::ok();
                                      },
                                      "Cue moved to " + UIHelpers::positionText (position));
        selectRow (rowForPosition (position));
        return result;
    }

    juce::Result addRow() override
    {
        if (infoTrack() == nullptr)
            return juce::Result::fail ("Select an Info track first");

        const auto position = m_session.getCursor();

        if (rowForPosition (position) >= 0)
            return juce::Result::fail ("There is already a cue at " + UIHelpers::positionText (position) + ": move the edit cursor first");

        const auto result = editInfo ([position] (MBoxInfoTrack& t) { t.addInfoClick (position); return juce::Result::ok(); },
                                      "Cue clicks added at " + UIHelpers::positionText (position));
        selectRow (rowForPosition (position));
        return result;
    }

    juce::Result deleteRow (int row) override
    {
        const auto position = infoTrack()->getInfoClicks()[(size_t) row];
        return editInfo ([position] (MBoxInfoTrack& t)
                         {
                             return t.removeInfoClick (position) ? juce::Result::ok() : juce::Result::fail ("No cue there");
                         },
                         "Cue at " + UIHelpers::positionText (position) + " deleted");
    }
};

//==============================================================================
/** The events of the selected MIDI track: position, kind, channel and values. */
class MidiEventTable final : public EventTable
{
public:
    explicit MidiEventTable (Session& session)
        : EventTable (session, { { "Position", 90, true }, { "Type", 110, false }, { "Ch", 40, true },
                                 { "Value 1", 70, true }, { "Value 2", 60, true } })
    {
    }

    int getNumRows() override
    {
        auto* track = midiTrack();
        return track != nullptr ? (int) track->getEvents().size() : 0;
    }

    int rowForPosition (const Bar& position) override
    {
        auto* track = midiTrack();

        if (track == nullptr)
            return -1;

        const auto& events = track->getEvents();

        for (size_t i = 0; i < events.size(); ++i)
            if (events[i].m_position == position)
                return (int) i;

        return -1;
    }

protected:
    MBoxMidiTrack* midiTrack()
    {
        return dynamic_cast<MBoxMidiTrack*> (m_session.getSelectedTrack());
    }

    juce::String getCaption() override { return "Events"; }
    juce::String getHint() override    { return {}; }   // the track page explains them
    bool canAdd() override             { return midiTrack() != nullptr; }

    bool hasCustomCell (int columnId) override { return columnId == 2; }

    juce::Component* createCustomCell (int row, int, juce::Component* existing) override
    {
        auto* box = dynamic_cast<juce::ComboBox*> (existing);

        if (box == nullptr)
        {
            delete existing;
            box = new juce::ComboBox();
        }

        box->clear (juce::dontSendNotification);
        box->addItemList (UIHelpers::midiKindNames(), 1);
        const auto& message = midiTrack()->getEvents()[(size_t) row].m_message;
        box->setSelectedId ((int) UIHelpers::midiKind (message) + 1, juce::dontSendNotification);
        box->setEnabled (! m_session.isEditLocked());
        box->onChange = [this, row, box]
        {
            // As with text cells: apply after the callback, since the edit rebuilds this combo box
            juce::MessageManager::callAsync ([table = juce::Component::SafePointer<MidiEventTable> (this), row, id = box->getSelectedId()]
            {
                if (table != nullptr && id > 0)
                    table->setKind (row, (UIHelpers::MidiKind) (id - 1));
            });
        };

        return box;
    }

    juce::String getCellText (int row, int columnId) override
    {
        const auto& event = midiTrack()->getEvents()[(size_t) row];

        switch (columnId)
        {
            case 1:  return UIHelpers::positionText (event.m_position);
            case 3:  return juce::String (event.m_message.getChannel());
            case 4:  return UIHelpers::midiFirstValueText (event.m_message);
            case 5:  return UIHelpers::midiSecondValueText (event.m_message);
            default: return {};
        }
    }

    bool isCellEditable (int row, int columnId) override
    {
        if (columnId != 5)
            return columnId != 2;

        auto* track = midiTrack();
        return track != nullptr && row < (int) track->getEvents().size()
            && UIHelpers::midiHasSecondValue (UIHelpers::midiKind (track->getEvents()[(size_t) row].m_message));
    }

    /** Applies an edit to the selected MIDI track. */
    juce::Result editMidi (const std::function<juce::Result (MBoxMidiTrack&)>& edit, const juce::String& message)
    {
        return m_session.editTrack ([&edit] (MBoxTrack& t)
                                    {
                                        auto* midi = dynamic_cast<MBoxMidiTrack*> (&t);
                                        return midi != nullptr ? edit (*midi) : juce::Result::fail ("Not a MIDI track");
                                    },
                                    message);
    }

    /** Replaces an event and selects it where it went. */
    juce::Result replace (int row, const Bar& position, const juce::MidiMessage& message, const juce::String& status)
    {
        const auto result = editMidi ([&] (MBoxMidiTrack& t) { return t.replaceEvent (row, position, message); }, status);

        if (result.wasOk())
            selectRow (lastRowAt (position, message));

        return result;
    }

    int lastRowAt (const Bar& position, const juce::MidiMessage& message)
    {
        const auto& events = midiTrack()->getEvents();

        for (auto i = (int) events.size() - 1; i >= 0; --i)
            if (events[(size_t) i].m_position == position && events[(size_t) i].m_message.getDescription() == message.getDescription())
                return i;

        return -1;
    }

    void setKind (int row, UIHelpers::MidiKind kind)
    {
        auto* track = midiTrack();

        if (track == nullptr || row >= (int) track->getEvents().size())
            return;

        const auto& event = track->getEvents()[(size_t) row];
        auto [first, second] = UIHelpers::midiValues (event.m_message);

        // Keep the values where they mean the same; otherwise start from sensible ones
        const auto wasNote = UIHelpers::midiIsNoteKind (UIHelpers::midiKind (event.m_message));

        if (UIHelpers::midiIsNoteKind (kind) && ! wasNote)
            first = 60;

        if (kind == UIHelpers::MidiKind::PitchBend || UIHelpers::midiKind (event.m_message) == UIHelpers::MidiKind::PitchBend)
            first = 0;

        if (kind == UIHelpers::MidiKind::NoteOn && second == 0)
            second = 100;

        const auto message = UIHelpers::makeMidi (kind, event.m_message.getChannel(), first, second);
        replace (row, event.m_position, message, UIHelpers::midiKindNames()[(int) kind] + " at " + UIHelpers::positionText (event.m_position));
    }

    juce::Result setCellText (int row, int columnId, const juce::String& text) override
    {
        auto* song = m_session.getSelectedSong();
        const auto event = midiTrack()->getEvents()[(size_t) row];
        const auto kind = UIHelpers::midiKind (event.m_message);
        auto channel = event.m_message.getChannel();
        auto [first, second] = UIHelpers::midiValues (event.m_message);
        auto position = event.m_position;
        const auto number = text.trim();
        const auto isNumber = number.isNotEmpty() && number.trimCharactersAtStart ("-").containsOnly ("0123456789");

        switch (columnId)
        {
            case 1:
                if (auto r = parseSongPosition (*song, text, position); r.failed())
                    return r;
                break;

            case 3:
                if (! isNumber || number.getIntValue() < 1 || number.getIntValue() > 16)
                    return juce::Result::fail ("A MIDI channel is 1 to 16");
                channel = number.getIntValue();
                break;

            case 4:
                if (UIHelpers::midiIsNoteKind (kind))
                {
                    const auto note = UIHelpers::parseNote (text.upToFirstOccurrenceOf ("(", false, false));

                    if (! note.has_value())
                        return juce::Result::fail ("Invalid note \"" + text + "\" (e.g. 60, C4 or F#2)");

                    first = *note;
                }
                else if (kind == UIHelpers::MidiKind::PitchBend)
                {
                    if (! isNumber || number.getIntValue() < -8192 || number.getIntValue() > 8191)
                        return juce::Result::fail ("A pitch bend is -8192 to 8191 (0 is the centre)");

                    first = number.getIntValue();
                }
                else
                {
                    if (! isNumber || ! juce::isPositiveAndBelow (number.getIntValue(), 128))
                        return juce::Result::fail ("A MIDI value is 0 to 127");

                    first = number.getIntValue();
                }
                break;

            default:
                if (! isNumber || ! juce::isPositiveAndBelow (number.getIntValue(), 128))
                    return juce::Result::fail ("A MIDI value is 0 to 127");

                second = number.getIntValue();

                if (kind == UIHelpers::MidiKind::NoteOn && second == 0)
                    return juce::Result::fail ("A note on needs a velocity of 1 to 127 (use a note off to end a note)");
                break;
        }

        return replace (row, position, UIHelpers::makeMidi (kind, channel, first, second),
                        UIHelpers::midiKindNames()[(int) kind] + " at " + UIHelpers::positionText (position));
    }

    juce::Result addRow() override
    {
        auto* song = m_session.getSelectedSong();

        if (midiTrack() == nullptr || song == nullptr)
            return juce::Result::fail ("Select a MIDI track first");

        const auto position = m_session.getCursor();
        const auto result = editMidi ([&] (MBoxMidiTrack& t) { return addNote (*song, t, position); },
                                      "Note C4 added at " + UIHelpers::positionText (position) + ", one beat long");
        selectRow (lastRowAt (position, juce::MidiMessage::noteOn (1, 60, (std::uint8_t) 100)));
        return result;
    }

    juce::Result deleteRow (int row) override
    {
        return editMidi ([row] (MBoxMidiTrack& t) { return t.removeEvent (row) ? juce::Result::ok() : juce::Result::fail ("No event there"); },
                         "MIDI event deleted");
    }

public:
    /** Adds a C4 note at a position: a note on, and its note off one beat-unit later. */
    static juce::Result addNote (const MBoxSong& song, MBoxMidiTrack& track, const Bar& position)
    {
        const auto timeline = song.getTimeline();
        const auto ticks = timeline.barToTicks (position);
        const auto end = timeline.ticksToBar (ticks + timeline.getSignatureAtBar (position.m_bar).ticksPerBeatUnit());

        if (auto result = track.addEvent (position, juce::MidiMessage::noteOn (1, 60, (std::uint8_t) 100)); result.failed())
            return result;

        return track.addEvent (end, juce::MidiMessage::noteOff (1, 60));
    }
};

//==============================================================================
/** The cues of the selected DMX track: when, which channel, from what value to what value. */
class DmxCueTable final : public EventTable
{
public:
    explicit DmxCueTable (Session& session)
        : EventTable (session, { { "Start", 70, true }, { "End", 70, true }, { "Univ", 34, true }, { "Ch", 36, true },
                                 { "From", 40, true }, { "To", 36, true }, { "Curve", 96, false } })
    {
    }

    int getNumRows() override
    {
        auto* track = dmxTrack();
        return track != nullptr ? (int) track->getCues().size() : 0;
    }

    int rowForPosition (const Bar& position) override
    {
        auto* track = dmxTrack();

        if (track == nullptr)
            return -1;

        const auto& cues = track->getCues();

        for (size_t i = 0; i < cues.size(); ++i)
            if (cues[i].m_start == position)
                return (int) i;

        return -1;
    }

protected:
    MBoxDMXTrack* dmxTrack()
    {
        return dynamic_cast<MBoxDMXTrack*> (m_session.getSelectedTrack());
    }

    juce::String getCaption() override { return "Cues"; }
    juce::String getHint() override    { return {}; }   // the track page explains them
    bool canAdd() override             { return dmxTrack() != nullptr; }

    bool hasCustomCell (int columnId) override { return columnId == 7; }

    juce::Component* createCustomCell (int row, int, juce::Component* existing) override
    {
        auto* box = dynamic_cast<juce::ComboBox*> (existing);

        if (box == nullptr)
        {
            delete existing;
            box = new juce::ComboBox();
        }

        box->clear (juce::dontSendNotification);
        box->addItemList (UIHelpers::dmxCurveNames(), 1);
        const auto& cue = dmxTrack()->getCues()[(size_t) row];
        box->setSelectedId ((int) cue.m_curve + 1, juce::dontSendNotification);
        box->setEnabled (! m_session.isEditLocked());
        box->setColour (juce::ComboBox::backgroundColourId, UIHelpers::dmxChannelColour (cue.m_universe, cue.m_channel).withAlpha (0.3f).darker (0.5f));
        box->onChange = [this, row, box]
        {
            juce::MessageManager::callAsync ([table = juce::Component::SafePointer<DmxCueTable> (this), row, id = box->getSelectedId()]
            {
                if (table == nullptr || id <= 0 || table->dmxTrack() == nullptr || row >= table->getNumRows())
                    return;

                auto edited = table->dmxTrack()->getCues()[(size_t) row];
                edited.m_curve = (MBoxDmxCue::Curve) (id - 1);
                table->m_session.report (table->replace (row, edited));
            });
        };

        return box;
    }

    juce::String getCellText (int row, int columnId) override
    {
        const auto& cue = dmxTrack()->getCues()[(size_t) row];

        switch (columnId)
        {
            case 1:  return UIHelpers::positionText (cue.m_start);
            case 2:  return UIHelpers::positionText (cue.m_end);
            case 3:  return juce::String (cue.m_universe);
            case 4:  return juce::String (cue.m_channel);
            case 5:  return juce::String ((int) cue.m_startValue);
            case 6:  return juce::String ((int) cue.m_endValue);
            default: return {};
        }
    }

    bool isCellEditable (int, int columnId) override { return columnId != 7; }

    /** Replaces a cue and selects it where it went. */
    juce::Result replace (int row, const MBoxDmxCue& cue)
    {
        const auto result = m_session.editTrack ([&] (MBoxTrack& t)
                                                 {
                                                     auto* dmx = dynamic_cast<MBoxDMXTrack*> (&t);
                                                     return dmx != nullptr ? dmx->replaceCue (row, cue) : juce::Result::fail ("Not a DMX track");
                                                 },
                                                 UIHelpers::dmxChannelText (cue.m_universe, cue.m_channel) + " cue at "
                                                     + UIHelpers::positionText (cue.m_start));

        if (result.wasOk())
            selectRow (lastRowOf (cue));

        return result;
    }

    int lastRowOf (const MBoxDmxCue& cue)
    {
        const auto& cues = dmxTrack()->getCues();

        for (auto i = (int) cues.size() - 1; i >= 0; --i)
        {
            const auto& c = cues[(size_t) i];

            if (c.m_start == cue.m_start && c.m_end == cue.m_end && c.m_universe == cue.m_universe && c.m_channel == cue.m_channel)
                return i;
        }

        return -1;
    }

    juce::Result setCellText (int row, int columnId, const juce::String& text) override
    {
        auto* song = m_session.getSelectedSong();
        auto cue = dmxTrack()->getCues()[(size_t) row];
        const auto number = text.trim();
        const auto isNumber = number.isNotEmpty() && number.containsOnly ("0123456789");

        auto value = [&] (int low, int high, const juce::String& what, int& result)
        {
            if (! isNumber || number.getIntValue() < low || number.getIntValue() > high)
                return juce::Result::fail (what + " is " + juce::String (low) + " to " + juce::String (high));

            result = number.getIntValue();
            return juce::Result::ok();
        };

        juce::Result result = juce::Result::ok();
        int v = 0;

        switch (columnId)
        {
            case 1:
            {
                Bar start;

                if (result = parseSongPosition (*song, text, start); result.failed())
                    return result;

                // Moving the start keeps the cue's length
                const auto timeline = song->getTimeline();
                const auto length = timeline.barToTicks (cue.m_end) - timeline.barToTicks (cue.m_start);
                cue.m_start = start;
                cue.m_end = timeline.ticksToBar (timeline.barToTicks (start) + length);
                break;
            }

            case 2:
                if (result = parseSongPosition (*song, text, cue.m_end); result.failed())
                    return result;

                if (cue.m_end < cue.m_start)
                    return juce::Result::fail ("A cue can't end before it starts (" + UIHelpers::positionText (cue.m_start) + ")");
                break;

            case 3: result = value (1, maxDmxUniverses, "A universe", cue.m_universe); break;
            case 4: result = value (1, dmxChannelsPerUniverse, "A DMX channel", cue.m_channel); break;
            case 5: result = value (0, 255, "A DMX value", v); cue.m_startValue = (std::uint8_t) v; break;
            default: result = value (0, 255, "A DMX value", v); cue.m_endValue = (std::uint8_t) v; break;
        }

        return result.failed() ? result : replace (row, cue);
    }

    juce::Result addRow() override
    {
        auto* track = dmxTrack();
        auto* song = m_session.getSelectedSong();

        if (track == nullptr || song == nullptr)
            return juce::Result::fail ("Select a DMX track first");

        const auto cue = makeCue (*song, *track, m_session.getCursor());
        const auto result = m_session.editTrack ([&cue] (MBoxTrack& t) { return dynamic_cast<MBoxDMXTrack&> (t).addCue (cue); },
                                                 UIHelpers::dmxChannelText (cue.m_universe, cue.m_channel) + " cue added at "
                                                     + UIHelpers::positionText (cue.m_start));
        selectRow (lastRowOf (cue));
        return result;
    }

    juce::Result deleteRow (int row) override
    {
        return m_session.editTrack ([row] (MBoxTrack& t)
                                    {
                                        auto* dmx = dynamic_cast<MBoxDMXTrack*> (&t);
                                        return dmx != nullptr && dmx->removeCue (row) ? juce::Result::ok() : juce::Result::fail ("No cue there");
                                    },
                                    "DMX cue deleted");
    }

public:
    /** A new cue at a position: a one-beat fade up to full, on the channel of the track's last cue (or channel 1). */
    static MBoxDmxCue makeCue (const MBoxSong& song, const MBoxDMXTrack& track, const Bar& position)
    {
        const auto timeline = song.getTimeline();
        MBoxDmxCue cue;
        cue.m_start = position;
        cue.m_end = timeline.ticksToBar (timeline.barToTicks (position) + timeline.getSignatureAtBar (position.m_bar).ticksPerBeatUnit());
        cue.m_startValue = 0;
        cue.m_endValue = 255;

        if (! track.getCues().empty())
        {
            cue.m_universe = track.getCues().back().m_universe;
            cue.m_channel = track.getCues().back().m_channel;
        }

        return cue;
    }
};

//==============================================================================
/** The selected track: name, type, input, DI output and alignment group (physical), WAV (audio), its cues (info),
    its output and events (MIDI), its cues (DMX), and its volume and mute / solo in the selected
    mix bus (not for MIDI and DMX, which have nothing to mix).
*/
class TrackPage final : public juce::Component
{
public:
    explicit TrackPage (Session& session) : m_session (session)
    {
        m_input.onChange = [this]
        {
            const auto channel = m_input.getSelectedId() - 1;
            m_session.setTrackInput (m_session.getSelectedTrackId(), channel);
        };

        m_diOutput.setTooltip ("Sends this track's own sound (after its bankslot effects) straight to an output, before any mix");
        m_diOutput.onChange = [this]
        {
            const auto id = m_diOutput.getSelectedId();

            if (id == 0)
                return;

            const auto output = id == noneId ? -1 : id - 2;

            // Deferred: the edit refreshes this page, which refills the box
            juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<TrackPage> (this), output]
            {
                if (safe != nullptr)
                    safe->m_session.setTrackDIOutput (safe->m_session.getSelectedTrackId(), output);
            });
        };

        m_alignment.setTooltip ("Alignment group: live inputs in one group stay sample-aligned with each other on every mix "
                                "(two microphones on one source, a DI and a microphone). Each member is delayed to the "
                                "group's slowest bankslot + inserts, so it costs the faster ones latency. Rebuilds the playlist.");
        m_alignment.onChange = [this]
        {
            const auto id = m_alignment.getSelectedId();

            if (id == 0)
                return;

            // Deferred: the edit refreshes this page, which refills the box
            juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<TrackPage> (this), group = id - 1]
            {
                if (safe != nullptr)
                    safe->m_session.setTrackAlignmentGroup (safe->m_session.getSelectedTrackId(), group);
            });
        };

        m_midiOutput.setTooltip ("The MIDI device this track plays to");
        m_midiOutput.onChange = [this]
        {
            const auto id = m_midiOutput.getSelectedId();

            if (id == 0)
                return;

            const auto name = id == firstOutputId ? juce::String() : m_midiOutput.getItemText (m_midiOutput.indexOfItemId (id))
                                                                                         .upToLastOccurrenceOf (notConnected, false, false);

            // Deferred: the edit refreshes this page, which refills the box
            juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<TrackPage> (this), name]
            {
                if (safe != nullptr)
                    safe->m_session.editTrack ([name] (MBoxTrack& t)
                                               {
                                                   auto* midi = dynamic_cast<MBoxMidiTrack*> (&t);

                                                   if (midi == nullptr)
                                                       return juce::Result::fail ("Not a MIDI track");

                                                   midi->setMidiOutput (name);
                                                   return juce::Result::ok();
                                               },
                                               "MIDI output: " + (name.isEmpty() ? juce::String ("the first available") : name));
            });
        };

        // The instrument, for the analysis: it picks the profile of each capture point
        m_instrumentRow.addAndMakeVisible (m_instrument);
        m_instrumentRow.addChildComponent (m_suggest);
        m_instrument.onChange = [this]
        {
            const auto id = m_instrument.getSelectedId();

            if (id == 0)
                return;

            const auto type = (MBoxInstrumentType) (id - 1);

            // Deferred: the change refreshes this page, which refills the box
            juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<TrackPage> (this), type]
            {
                if (safe != nullptr)
                    safe->setInstrument (type);
            });
        };

        m_suggest.onClick = [this]
        {
            if (auto* track = m_session.getSelectedTrack())
                setInstrument (suggestInstrumentType (track->getName().toStdString()));
        };

        makeEditable (m_start, [this] (const juce::String& text)
        {
            auto* song = m_session.getSelectedSong();
            Bar position;

            if (song == nullptr)
                return;

            if (const auto result = parseSongPosition (*song, text, position); result.failed())
            {
                m_session.report (result);
                refresh();
                return;
            }

            m_session.moveWav (m_session.getSelectedTrackId(), position);
        });

        makeEditable (m_name, [this] (const juce::String& text)
        {
            const auto name = text.trim();
            const auto trackId = m_session.getSelectedTrackId();
            m_session.editSong ([name, trackId] (MBoxSong& s) { return s.renameTrack (trackId, name); },
                                "Track renamed to " + name);
        });

        makeEditable (m_volume, [this] (const juce::String& text)
        {
            const auto silent = text.containsIgnoreCase ("inf");
            const auto value = silent ? minVolumeDb : (double) text.upToFirstOccurrenceOf ("dB", false, true).getFloatValue();
            m_session.setTrackVolume (m_session.getSelectedTrackId(), value);
        });

        m_choose.onClick = [this] { chooseWav(); };
        m_clear.onClick = [this]
        {
            m_session.editTrack ([] (MBoxTrack& t)
                                 {
                                     auto* audio = dynamic_cast<MBoxAudioTrack*> (&t);

                                     if (audio == nullptr)
                                         return juce::Result::fail ("Not an audio track");

                                     audio->setFilename ({}, 0);
                                     return juce::Result::ok();
                                 },
                                 "WAV removed from the track (the file stays in the song's media folder)");
        };

        // Live, like volume: never greyed by playback
        m_mute.onClick = [this] { m_session.setTrackMute (m_session.getSelectedTrackId(), m_mute.getToggleState()); };
        m_solo.onClick = [this] { m_session.setTrackSolo (m_session.getSelectedTrackId(), m_solo.getToggleState()); };
        m_mute.setTooltip ("Mute this track");
        m_solo.setTooltip ("Solo: only soloed tracks play");
        m_muteSolo.addAndMakeVisible (m_mute);
        m_muteSolo.addAndMakeVisible (m_solo);

        m_rows.push_back ({ nullptr, &m_title, 30 });
        m_rows.push_back ({ caption ("Name"), &m_name, 30 });
        m_rows.push_back ({ caption ("Type"), &m_type, 30 });
        m_rows.push_back ({ caption ("Instrument"), &m_instrumentRow, 28 });
        m_rows.push_back ({ caption ("Input"), &m_input, 28 });
        m_rows.push_back ({ caption ("DI output"), &m_diOutput, 28 });
        m_rows.push_back ({ caption ("Align group"), &m_alignment, 28 });
        m_rows.push_back ({ caption ("MIDI output"), &m_midiOutput, 28 });
        m_rows.push_back ({ caption ("WAV"), &m_file, 30 });
        m_rows.push_back ({ nullptr, &m_wavButtons, 32 });
        m_rows.push_back ({ caption ("Starts at"), &m_start, 30 });
        m_rows.push_back ({ caption ("Mix"), &m_mix, 30 });
        m_rows.push_back ({ caption ("Volume"), &m_volume, 30 });
        m_rows.push_back ({ caption ("Mute / Solo"), &m_muteSolo, 30 });

        for (auto& row : m_rows)
        {
            if (row.caption != nullptr)
                addAndMakeVisible (*row.caption);

            addAndMakeVisible (row.control);
        }

        m_wavButtons.addAndMakeVisible (m_choose);
        m_wavButtons.addAndMakeVisible (m_clear);
        addAndMakeVisible (m_placeholder);
        addAndMakeVisible (m_hint);
        addAndMakeVisible (m_cues);
        addAndMakeVisible (m_midiEvents);
        addAndMakeVisible (m_dmxCues);
        refresh();
    }

    /** Selects the selected track's entry at a position in its list (cues, events). */
    void selectEntry (const Bar& position)
    {
        for (auto* table : std::initializer_list<EventTable*> { &m_cues, &m_midiEvents, &m_dmxCues })
        {
            if (table->isVisible())
            {
                table->refresh();
                table->selectRow (table->rowForPosition (position));
            }
        }
    }

    void refresh()
    {
        auto* track = m_session.getSelectedTrack();

        for (int i = 0; i < getNumChildComponents(); ++i)
            getChildComponent (i)->setVisible (track != nullptr);

        m_placeholder.setVisible (track == nullptr);

        if (track == nullptr)
            return;

        auto* audio = dynamic_cast<MBoxAudioTrack*> (track);
        auto* physical = dynamic_cast<MBoxPhysicalTrack*> (track);
        auto* midi = dynamic_cast<MBoxMidiTrack*> (track);
        auto* dmx = dynamic_cast<MBoxDMXTrack*> (track);
        const auto hasFile = audio != nullptr && audio->getFilename() != juce::File();

        m_title.setText ("Track " + juce::String (track->getId()), juce::dontSendNotification);
        m_name.setText (track->getName(), juce::dontSendNotification);
        m_type.setText (UIHelpers::trackTypeName (track->getType()), juce::dontSendNotification);

        // The mix changes live; the rest of the track waits for playback to stop
        const auto unlocked = ! m_session.isEditLocked();
        m_name.setEnabled (unlocked);

        const auto device = m_session.getCore().getCurrentDevice();

        // Input: the device's input channels (or 1..8 when no device is open)
        m_input.clear (juce::dontSendNotification);

        for (int channel = 0; channel < juce::jmax (8, device.m_numInputs); ++channel)
            m_input.addItem (juce::String (channel + 1) + "   " + (channel < device.m_numInputs ? juce::String (device.m_inputNames[(size_t) channel])
                                                                                               : "Input " + juce::String (channel + 1)),
                             channel + 1);

        refreshInstrument (*track, unlocked);

        m_input.setSelectedId (physical != nullptr ? physical->getPhysicalInput() + 1 : 0, juce::dontSendNotification);
        m_input.setEnabled (physical != nullptr && unlocked);

        // DI output: none, or one of the device's outputs
        m_diOutput.clear (juce::dontSendNotification);
        m_diOutput.addItem ("None", noneId);

        for (int channel = 0; channel < juce::jmax (2, device.m_numOutputs); ++channel)
            m_diOutput.addItem (juce::String (channel + 1) + "   " + (channel < device.m_numOutputs ? juce::String (device.m_outputNames[(size_t) channel])
                                                                                                  : "Output " + juce::String (channel + 1)),
                                channel + 2);

        const auto di = physical != nullptr ? physical->getDIOutput() : -1;
        m_diOutput.setSelectedId (di < 0 ? noneId : di + 2, juce::dontSendNotification);
        m_diOutput.setEnabled (physical != nullptr && unlocked);

        // Alignment group: none, or 1 to maxAlignmentGroups (ids are group + 1)
        m_alignment.clear (juce::dontSendNotification);
        m_alignment.addItem ("None", 1);

        for (int group = 1; group <= maxAlignmentGroups; ++group)
            m_alignment.addItem ("Group " + juce::String (group), group + 1);

        m_alignment.setSelectedId (physical != nullptr ? physical->getAlignmentGroup() + 1 : 0, juce::dontSendNotification);
        m_alignment.setEnabled (physical != nullptr && unlocked);

        // MIDI output: the first available, the connected devices, and the saved one if it isn't connected
        m_midiOutput.clear (juce::dontSendNotification);
        m_midiOutput.addItem ("First available output", firstOutputId);
        const auto devices = m_session.getCore().getMidiOutputNames();
        auto selectedId = firstOutputId;

        for (size_t i = 0; i < devices.size(); ++i)
        {
            m_midiOutput.addItem (juce::String (devices[i]), (int) i + firstOutputId + 1);

            if (midi != nullptr && juce::String (devices[i]) == midi->getMidiOutput())
                selectedId = (int) i + firstOutputId + 1;
        }

        if (midi != nullptr && midi->getMidiOutput().isNotEmpty() && selectedId == firstOutputId)
        {
            selectedId = (int) devices.size() + firstOutputId + 1;
            m_midiOutput.addItem (midi->getMidiOutput() + notConnected, selectedId);
        }

        m_midiOutput.setSelectedId (selectedId, juce::dontSendNotification);
        m_midiOutput.setEnabled (midi != nullptr && unlocked);

        m_file.setText (hasFile ? audio->getFilename().getFileName() : juce::String (audio != nullptr ? "None" : "-"), juce::dontSendNotification);
        m_start.setText (hasFile ? UIHelpers::positionText (audio->getAudioStart()) : juce::String ("-"), juce::dontSendNotification);
        m_choose.setEnabled (audio != nullptr && unlocked);
        m_clear.setEnabled (hasFile && unlocked);
        m_start.setEnabled (hasFile && unlocked);
        m_file.setEnabled (audio != nullptr);

        // Volume and mute / solo belong to the bus shown in the mixer
        const auto* trackMix = m_session.getTrackMix (track->getId());
        m_mix.setText (m_session.getSelectedMixBus().getName(), juce::dontSendNotification);
        m_volume.setText (trackMix != nullptr ? UIHelpers::volumeText (trackMix->m_volume) : juce::String ("-"), juce::dontSendNotification);
        m_mute.setToggleState (trackMix != nullptr && trackMix->m_mute, juce::dontSendNotification);
        m_solo.setToggleState (trackMix != nullptr && trackMix->m_solo, juce::dontSendNotification);

        // Only the rows of this kind of track
        for (auto* control : std::initializer_list<juce::Component*> { &m_input, &m_diOutput, &m_alignment })
            showRow (m_rows, *control, physical != nullptr);

        showRow (m_rows, m_instrumentRow, physical != nullptr || audio != nullptr);

        for (auto* control : std::initializer_list<juce::Component*> { &m_file, &m_wavButtons, &m_start })
            showRow (m_rows, *control, audio != nullptr);

        showRow (m_rows, m_midiOutput, midi != nullptr);

        // An info track's mix is in the mixer and its header, and MIDI and DMX tracks have nothing
        // to mix: the room goes to their lists
        const auto isInfo = dynamic_cast<MBoxInfoTrack*> (track) != nullptr;

        for (auto* control : std::initializer_list<juce::Component*> { &m_mix, &m_volume, &m_muteSolo })
            showRow (m_rows, *control, ! isInfo && UIHelpers::hasMix (track->getType()));

        m_cues.setVisible (isInfo);
        m_midiEvents.setVisible (midi != nullptr);
        m_dmxCues.setVisible (dmx != nullptr);

        for (auto* table : std::initializer_list<EventTable*> { &m_cues, &m_midiEvents, &m_dmxCues })
            table->refresh();

        resized();

        m_hint.setText (audio != nullptr    ? "The WAV starts at its position and plays to its end; the right locator follows it if it ends later."
                        : physical != nullptr ? "Plays the input live through the bankslots set in the Bankslots list."
                        : midi != nullptr ? "Sends each event as it is heard. Stopping releases the notes; playing from anywhere first "
                                            "sends the programs and controllers set before. Notes take a C4 or a number."
                        : dmx != nullptr ? "Each cue fades a channel from one value to another (0-255), then holds it until the "
                                           "channel's next cue. The highest value wins between tracks. Outputs: Audio window."
                                              : "Each cue clicks once per beat of its bar's signature, the first one accented. Add one at the "
                                                "edit cursor with +, or click in the arrangement; double-click a position to move it.",
                        juce::dontSendNotification);
    }

    void resized() override
    {
        auto area = getLocalBounds();
        m_placeholder.setBounds (area.withHeight (60));
        area.removeFromTop (layoutForm (m_rows, area, 90));

        auto muteSolo = m_muteSolo.getLocalBounds();
        m_mute.setBounds (muteSolo.removeFromLeft (muteSolo.getWidth() / 2).reduced (2, 0));
        m_solo.setBounds (muteSolo.reduced (2, 0));
        m_hint.setBounds (area.removeFromTop (44));
        for (auto* table : std::initializer_list<juce::Component*> { &m_cues, &m_midiEvents, &m_dmxCues })
            table->setBounds (area.withTrimmedTop (4));

        auto buttons = m_wavButtons.getLocalBounds().withTrimmedLeft (90);
        m_choose.setBounds (buttons.removeFromLeft (buttons.getWidth() / 2).reduced (2, 0));
        m_clear.setBounds (buttons.reduced (2, 0));

        auto instrument = m_instrumentRow.getLocalBounds();

        if (m_suggest.isVisible())
        {
            m_suggest.setBounds (instrument.removeFromRight (juce::jmin (130, instrument.getWidth() / 2)).reduced (0, 1));
            instrument.removeFromRight (6);
        }

        m_instrument.setBounds (instrument);
    }

private:
    // Generic first, then the instruments that have a profile, under their group's heading.
    // Item ids are the instrument's value + 1.
    void refreshInstrument (const MBoxTrack& track, bool unlocked)
    {
        if (m_instrumentTypes.empty())
        {
            std::set<MBoxInstrumentType> withProfile;

            for (const auto& profile : m_session.getCore().getAnalysisProfiles())
                withProfile.insert (profile.m_instrumentType);

            for (const auto& group : AnalysisHelpers::instrumentGroups())
                for (auto type : group.m_types)
                    if (withProfile.count (type) > 0)
                        m_instrumentTypes.insert (type);
        }

        m_instrument.clear (juce::dontSendNotification);
        m_instrument.addItem (AnalysisHelpers::instrumentName (MBoxInstrumentType::Unknown), (int) MBoxInstrumentType::Unknown + 1);

        for (const auto& group : AnalysisHelpers::instrumentGroups())
        {
            bool headed = false;

            for (auto type : group.m_types)
            {
                if (m_instrumentTypes.count (type) == 0)
                    continue;

                if (! headed)
                {
                    m_instrument.addSectionHeading (group.m_name);
                    headed = true;
                }

                m_instrument.addItem (AnalysisHelpers::instrumentName (type), (int) type + 1);
            }
        }

        const auto type = track.getInstrumentType();
        m_instrument.setSelectedId ((int) type + 1, juce::dontSendNotification);
        m_instrument.setEnabled (unlocked);

        // Which profile each capture point gets with it (read again only when that can change)
        const auto key = m_session.getSelectedPlaylistName() + "/" + m_session.getSelectedSongName() + "/"
                       + juce::String (track.getId()) + "/" + juce::String ((int) type);

        if (key != m_instrumentTooltipKey)
            m_instrumentTooltipKey = key;
        else
            return refreshSuggestion (track, type, unlocked);

        juce::StringArray uses;

        for (const auto& tap : m_session.getCore().getAvailableAnalysisTaps (m_session.getSelectedPlaylistName().toStdString(),
                                                                             m_session.getSelectedSongName().toStdString()))
        {
            if (tap.m_trackId != track.getId() || tap.m_bus != 1)
                continue;

            const auto profile = m_session.getCore().getAnalysisProfile (tap.m_profileId);
            uses.add (AnalysisHelpers::pointName (tap.m_analysisPoint) + ": " + (profile.has_value() ? juce::String (profile->m_name) : juce::String ("?")));
        }

        m_instrument.setTooltip ("What the track plays, for the analysis: it picks the profile measuring each capture point.\n"
                                 + uses.joinIntoString ("  |  "));
        refreshSuggestion (track, type, unlocked);
    }

    // A name-based suggestion, while the instrument is generic
    void refreshSuggestion (const MBoxTrack& track, MBoxInstrumentType type, bool unlocked)
    {
        const auto suggestion = suggestInstrumentType (track.getName().toStdString());
        const auto showSuggestion = type == MBoxInstrumentType::Unknown && suggestion != MBoxInstrumentType::Unknown
                                    && m_instrumentTypes.count (suggestion) > 0 && unlocked;
        m_suggest.setButtonText ("Use " + AnalysisHelpers::instrumentName (suggestion));
        m_suggest.setTooltip ("Suggested by the track's name: \"" + track.getName() + "\"");

        if (showSuggestion != m_suggest.isVisible())
        {
            m_suggest.setVisible (showSuggestion);
            resized();
        }
    }

    void setInstrument (MBoxInstrumentType type)
    {
        const auto trackId = m_session.getSelectedTrackId();

        if (m_session.setTrackInstrument (trackId, type).wasOk())
            m_session.setStatus ("Instrument: " + AnalysisHelpers::instrumentName (type) + " (the analysis measures it with that profile)");

        refresh();
    }

    static constexpr int noneId = 1;
    static constexpr int firstOutputId = 1;
    static constexpr const char* notConnected = "  (not connected)";


    void chooseWav()
    {
        auto* audio = dynamic_cast<MBoxAudioTrack*> (m_session.getSelectedTrack());

        if (audio == nullptr || ! m_session.canEdit())
            return;

        const auto trackId = audio->getId();
        const auto start = audio->getFilename() != juce::File() ? audio->getAudioStart() : m_session.getCursor();

        m_chooser = std::make_unique<juce::FileChooser> ("Choose a WAV (PCM 16-bit, 44.1 kHz, stereo)",
                                                         juce::File::getSpecialLocation (juce::File::userMusicDirectory), "*.wav");
        m_chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                                [this, trackId, start] (const juce::FileChooser& chooser)
                                {
                                    if (const auto file = chooser.getResult(); file.existsAsFile())
                                        m_session.importWav (trackId, start, file);
                                });
    }

    Session& m_session;
    std::vector<FormRow> m_rows;

    ui::Label m_title { {}, ui::Label::Style::Heading };
    ui::Label m_name { {}, ui::Label::Style::Value };
    ui::Label m_type { {}, ui::Label::Style::Body };
    juce::Component m_instrumentRow;
    juce::ComboBox m_instrument;
    ui::Button m_suggest { "Use" };
    std::set<MBoxInstrumentType> m_instrumentTypes;   // those with a profile, read once
    juce::String m_instrumentTooltipKey;               // what the tooltip was made for
    juce::ComboBox m_input;
    juce::ComboBox m_diOutput;
    juce::ComboBox m_alignment;
    juce::ComboBox m_midiOutput;
    ui::Label m_mix { {}, ui::Label::Style::Body };
    ui::Label m_file { {}, ui::Label::Style::Body };
    juce::Component m_wavButtons;
    ui::Button m_choose { "Choose..." };
    ui::Button m_clear { "Clear" };
    ui::Label m_start { {}, ui::Label::Style::Value };
    ui::Label m_volume { {}, ui::Label::Style::Value };
    juce::Component m_muteSolo;
    ui::Button m_mute { "Mute", ui::Button::Variant::Mute, true };
    ui::Button m_solo { "Solo", ui::Button::Variant::Solo, true };
    ui::Label m_hint { {}, ui::Label::Style::Caption };
    ui::Label m_placeholder { "No track selected", ui::Label::Style::Caption };
    CueTable m_cues { m_session };
    MidiEventTable m_midiEvents { m_session };
    DmxCueTable m_dmxCues { m_session };
    std::unique_ptr<juce::FileChooser> m_chooser;
};

//==============================================================================
ListEditorPanel::ListEditorPanel (Session& session)
    : ui::Panel ("Editor"), m_session (session)
{
    addAndMakeVisible (m_tabs);
    addChildComponent (m_lockedNote);
    m_lockedNote.setJustificationType (juce::Justification::centred);

    m_pages.push_back (std::make_unique<SongPage> (session));
    m_pages.push_back (std::make_unique<TrackPage> (session));
    m_pages.push_back (std::make_unique<TempoTable> (session));
    m_pages.push_back (std::make_unique<SignatureTable> (session));
    m_pages.push_back (std::make_unique<BankslotTable> (session));
    m_pages.push_back (std::make_unique<AnalysisTab> (session));

    for (auto& page : m_pages)
        addChildComponent (*page);

    m_tabs.onChange = [this] (int index)
    {
        for (size_t i = 0; i < m_pages.size(); ++i)
            m_pages[i]->setVisible ((int) i == index);
    };

    m_tabs.setSelectedIndex (2, juce::dontSendNotification);
    m_pages[2]->setVisible (true);

    m_session.addListener (this);
    sessionChanged();
}

ListEditorPanel::~ListEditorPanel()
{
    m_session.removeListener (this);
}

void ListEditorPanel::showTab (Session::ListTab tab)
{
    m_tabs.setSelectedIndex ((int) tab);
}

void ListEditorPanel::resized()
{
    auto area = getContentBounds();
    m_tabs.setBounds (area.removeFromTop (32));
    area.removeFromTop (8);

    if (m_lockedNote.isVisible())
        m_lockedNote.setBounds (area.removeFromTop (20));

    area.removeFromTop (6);

    for (auto& page : m_pages)
        page->setBounds (area);
}

void ListEditorPanel::sessionChanged()
{
    const auto locked = m_session.isEditLocked();

    if (locked != m_lockedNote.isVisible())
    {
        m_lockedNote.setVisible (locked);
        resized();
    }

    dynamic_cast<SongPage&> (*m_pages[0]).refresh();
    dynamic_cast<TrackPage&> (*m_pages[1]).refresh();

    for (size_t i = 2; i < m_pages.size(); ++i)
        if (auto* table = dynamic_cast<EventTable*> (m_pages[i].get()))
            table->refresh();
}

void ListEditorPanel::showInList (Session::ListTab tab, const Bar& position)
{
    showTab (tab);

    if (tab == Session::ListTab::Track)
        dynamic_cast<TrackPage&> (*m_pages[1]).selectEntry (position);

    if (auto* table = (int) tab >= 2 ? dynamic_cast<EventTable*> (m_pages[(size_t) tab].get()) : nullptr)
    {
        table->refresh();
        table->selectRow (table->rowForPosition (position));
    }
}
