#pragma once

#include "UIHelpers.h"

//==============================================================================
/** A read-only table of text cells in the app's style, for the analysis views: the Analysis
    tab's taps and sessions, the results' Overview, the Profiles window's algorithms.

    Rows are set as a whole. A cell can have its own colour (warnings) and tooltip; a column can
    be sortable (by its sort keys, numbers when given, text otherwise) and a cell can be marked
    as a link (drawn underlined in the accent colour; onCellClicked tells which).
*/
class AnalysisTable final : public juce::Component,
                            private juce::TableListBoxModel
{
public:
    struct Column
    {
        juce::String m_name;
        int m_width { 100 };
        bool m_rightAligned { false };
    };

    struct Cell
    {
        Cell() = default;
        Cell (juce::String text, std::optional<juce::Colour> colour = {}, juce::String tooltip = {},
              std::optional<double> sortValue = {}, bool link = false)
            : m_text (std::move (text)), m_colour (colour), m_tooltip (std::move (tooltip)), m_sortValue (sortValue), m_link (link) {}

        juce::String m_text;
        std::optional<juce::Colour> m_colour;
        juce::String m_tooltip;
        std::optional<double> m_sortValue;   // numeric sort; text sort otherwise
        bool m_link { false };
    };

    struct Row
    {
        std::vector<Cell> m_cells;
        bool m_highlighted { false };   // drawn with a coloured marker
        juce::Colour m_marker;
        std::int64_t m_id { 0 };        // the caller's (a session id, a result id...)
    };

    AnalysisTable (std::vector<Column> columns, bool sortable)
        : m_columns (std::move (columns))
    {
        for (size_t i = 0; i < m_columns.size(); ++i)
            m_table.getHeader().addColumn (m_columns[i].m_name, (int) i + 1, m_columns[i].m_width, 30, -1,
                                           sortable ? juce::TableHeaderComponent::defaultFlags
                                                    : juce::TableHeaderComponent::notSortable | juce::TableHeaderComponent::visible);

        m_table.getHeader().setStretchToFitActive (true);
        m_table.setHeaderHeight (26);
        m_table.setRowHeight (24);
        m_table.setColour (juce::ListBox::backgroundColourId, ui::LookAndFeel::getShared().getPalette().arcTrack.withAlpha (0.6f));
        m_table.setModel (this);
        addAndMakeVisible (m_table);
    }

    ~AnalysisTable() override  { m_table.setModel (nullptr); }

    void setRows (std::vector<Row> rows)
    {
        m_rows = std::move (rows);
        sortRows();
        m_table.updateContent();
        m_table.repaint();
    }

    const std::vector<Row>& getRows() const noexcept  { return m_rows; }
    int getSelectedRow() const  { return m_table.getSelectedRow(); }
    void selectRow (int row)  { m_table.selectRow (row); }
    void setEmptyText (const juce::String& text)  { m_emptyText = text; repaint(); }

    /** A cell was clicked (row in getRows() order, column from 0). */
    std::function<void (int row, int column)> onCellClicked;
    std::function<void (int row)> onRowDoubleClicked;
    std::function<void (int row)> onSelectionChanged;

    void resized() override  { m_table.setBounds (getLocalBounds()); }

    void paintOverChildren (juce::Graphics& g) override
    {
        if (! m_rows.empty() || m_emptyText.isEmpty())
            return;

        g.setColour (ui::LookAndFeel::getShared().getPalette().textDim);
        g.setFont (ui::LookAndFeel::makeFont (13.0f));
        g.drawFittedText (m_emptyText, getLocalBounds().withTrimmedTop (m_table.getHeaderHeight()).reduced (12),
                          juce::Justification::centred, 3);
    }

private:
    int getNumRows() override  { return (int) m_rows.size(); }

    void paintRowBackground (juce::Graphics& g, int row, int width, int height, bool selected) override
    {
        const auto& palette = ui::LookAndFeel::getShared().getPalette();
        g.setColour (row % 2 == 0 ? palette.panelFill.brighter (0.03f) : palette.panelFill.darker (0.1f));
        g.fillRect (0, 0, width, height);

        if (juce::isPositiveAndBelow (row, (int) m_rows.size()) && m_rows[(size_t) row].m_highlighted)
        {
            g.setColour (m_rows[(size_t) row].m_marker);
            g.fillRect (0, 0, 4, height);
        }

        if (selected)
        {
            g.setColour (palette.accent.withAlpha (0.3f));
            g.fillRect (0, 0, width, height);
        }
    }

    void paintCell (juce::Graphics& g, int row, int columnId, int width, int height, bool) override
    {
        if (! juce::isPositiveAndBelow (row, (int) m_rows.size()))
            return;

        const auto& cells = m_rows[(size_t) row].m_cells;
        const auto index = (size_t) columnId - 1;

        if (index >= cells.size())
            return;

        const auto& cell = cells[index];
        const auto& palette = ui::LookAndFeel::getShared().getPalette();
        auto font = ui::LookAndFeel::makeFont (12.5f);

        if (cell.m_link)
            font = font.withStyle (juce::Font::underlined);

        g.setFont (font);
        g.setColour (cell.m_colour.value_or (cell.m_link ? palette.accent : palette.text));
        g.drawText (cell.m_text, juce::Rectangle<int> (width, height).reduced (8, 0),
                    index < m_columns.size() && m_columns[index].m_rightAligned ? juce::Justification::centredRight
                                                                                : juce::Justification::centredLeft, true);
    }

    juce::String getCellTooltip (int row, int columnId) override
    {
        if (! juce::isPositiveAndBelow (row, (int) m_rows.size()))
            return {};

        const auto& cells = m_rows[(size_t) row].m_cells;
        const auto index = (size_t) columnId - 1;
        return index < cells.size() ? cells[index].m_tooltip : juce::String();
    }

    void cellClicked (int row, int columnId, const juce::MouseEvent&) override
    {
        if (onCellClicked != nullptr && juce::isPositiveAndBelow (row, (int) m_rows.size()))
            onCellClicked (row, columnId - 1);
    }

    void cellDoubleClicked (int row, int, const juce::MouseEvent&) override
    {
        if (onRowDoubleClicked != nullptr && juce::isPositiveAndBelow (row, (int) m_rows.size()))
            onRowDoubleClicked (row);
    }

    void selectedRowsChanged (int row) override
    {
        if (onSelectionChanged != nullptr)
            onSelectionChanged (row);
    }

    void sortOrderChanged (int columnId, bool forwards) override
    {
        m_sortColumn = columnId - 1;
        m_sortForwards = forwards;
        sortRows();
        m_table.updateContent();
        m_table.repaint();
    }

    void sortRows()
    {
        if (m_sortColumn < 0)
            return;

        const auto column = (size_t) m_sortColumn;
        std::stable_sort (m_rows.begin(), m_rows.end(), [&] (const Row& a, const Row& b)
        {
            if (column >= a.m_cells.size() || column >= b.m_cells.size())
                return false;

            const auto& x = a.m_cells[column];
            const auto& y = b.m_cells[column];
            bool less;

            if (x.m_sortValue.has_value() || y.m_sortValue.has_value())
            {
                // Missing values last, whatever the direction
                if (! x.m_sortValue.has_value())  return false;
                if (! y.m_sortValue.has_value())  return true;
                less = *x.m_sortValue < *y.m_sortValue;
                return m_sortForwards ? less : *y.m_sortValue < *x.m_sortValue;
            }

            less = x.m_text.compareNatural (y.m_text) < 0;
            return m_sortForwards ? less : y.m_text.compareNatural (x.m_text) < 0;
        });
    }

    std::vector<Column> m_columns;
    std::vector<Row> m_rows;
    juce::TableListBox m_table;
    juce::String m_emptyText;
    int m_sortColumn { -1 };
    bool m_sortForwards { true };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (AnalysisTable)
};
