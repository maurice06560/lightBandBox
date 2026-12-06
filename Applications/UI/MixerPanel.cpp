#include "MixerPanel.h"
#include "ListEditorPanel.h"
#include "PluginMenu.h"

namespace
{
    // Rows the insert area shows at most (the chains themselves have no limit)
    constexpr int maxInsertRows = 4;

    // A strip's fixed parts, from the bottom up: name plate, mute / solo row, fader, balance knob
    constexpr int plateHeight = 22;
    constexpr int plateGap = 3;
    constexpr int buttonsHeight = 24;
    constexpr int buttonsGap = 2;
    constexpr int faderHeight = 213;    // the fader keeps this height (times stripScale); only a short window shrinks it
    constexpr int balanceHeight = 35;
    constexpr int balanceGap = 2;
    constexpr int insertsGap = 2;
    constexpr int scrollBarSpace = 10;  // below the strips while the horizontal scroll bar shows

    // Strips are laid out at these sizes, then drawn this much larger (text included) for legibility
    constexpr float stripScale = 1.21f;   // 1.1 x 1.1
    constexpr int stripWidth = 66;      // 60 widened by 1.1 (the height is unchanged)
    constexpr int stripGap = 3;
    constexpr int clickGap = 12;        // sets the Metronome and Master strips apart, like Logic's output strips

    // Balance knobs show -1..+1 as -100..+100
    constexpr double balanceScale = 100.0;
}

/** A strip's insert plugins as a column of pills, in processing order, then an "Add" pill. Every
    strip's column is bottom-aligned in a shared column of MixerPanel::m_insertTotalRows rows (so the
    Add pills line up), of which the strip shows insertRows from MixerPanel::m_insertFirstRow: the
    mixer's insert scroll bar, or the wheel over the inserts, scrolls them all together. Clicking a plugin opens its window (during playback too, heard live); its ×
    (shown on hover) or its right-click menu removes it, and the menu bypasses it. Adding and
    removing are refused while a song plays or is paused.

    A running plugin with latency shows it (in samples) after its name; when the chain is a live
    latency offender (on a live input's path, above the rig's warning threshold), its pills are
    outlined in the warning colour. The tooltip gives the plugin's and the chain's latency.
*/
class MixerPanel::InsertSlots final : public juce::Component,
                                      public juce::TooltipClient
{
public:
    static constexpr int rowHeight = 18;
    static constexpr int rowGap = 2;
    static constexpr int moreHeight = 11;   // the band above the rows: "N more" while plugins are scrolled out above

    InsertSlots (Session& session, PluginWindows& windows, int stripId)
        : m_session (session), m_windows (windows), m_stripId (stripId) {}

    std::function<juce::String()> stripName;
    std::function<int()> firstRow;        // the scrolled column's top row (0 when not set)
    std::function<int()> totalRows;       // the column's rows (this strip's plugins + Add when not set)
    std::function<void (int)> scrollBy;   // scrolls every strip's inserts by this many rows

    void mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override
    {
        // Vertical wheel: the inserts; anything else goes on to the mixer (sideways scrolling)
        if (scrollBy != nullptr && std::abs (wheel.deltaY) > std::abs (wheel.deltaX))
        {
            m_wheelRows += -wheel.deltaY * 8.0f;
            const auto rows = (int) m_wheelRows;

            if (rows != 0)
            {
                m_wheelRows -= (float) rows;
                scrollBy (rows);
            }

            return;
        }

        juce::Component::mouseWheelMove (e, wheel);
    }

    void paint (juce::Graphics& g) override
    {
        const auto* inserts = m_session.getInserts (m_stripId);

        if (inserts == nullptr)
            return;

        const auto& palette = ui::getTheme (*this).getPalette();
        const auto locked = m_session.isEditLocked();
        const auto count = (int) inserts->size();

        // More plugins above the shown rows: an up arrow and their number
        if (const auto above = hiddenAbove(); above > 0)
        {
            auto band = moreBounds().toFloat();
            const auto text = juce::String (above) + " more";
            const auto font = ui::LookAndFeel::makeFont (9.0f, true);
            const auto textWidth = juce::GlyphArrangement::getStringWidth (font, text);
            auto content = band.withSizeKeepingCentre (juce::jmin (band.getWidth(), textWidth + 10.0f), band.getHeight());

            juce::Path arrow;
            const auto tip = content.removeFromLeft (7.0f).withSizeKeepingCentre (7.0f, 5.0f);
            arrow.addTriangle (tip.getCentreX(), tip.getY(), tip.getRight(), tip.getBottom(), tip.getX(), tip.getBottom());
            content.removeFromLeft (3.0f);

            g.setColour (palette.accent.withAlpha (m_hoverMore ? 1.0f : 0.8f));
            g.fillPath (arrow);
            g.setFont (font);
            g.drawText (text, content, juce::Justification::centredLeft, false);
        }

        g.setFont (ui::LookAndFeel::makeFont (10.0f, true));
        const auto chainLatency = m_session.getCore().getEffectChainLatency (target());

        for (int row = 0; row <= count; ++row)
        {
            if (! isShown (row))
                continue;

            const auto area = rowBounds (row).toFloat();

            if (row == count)
            {
                // The Add pill: an outline while editing is possible
                const auto colour = locked ? palette.textDim.withAlpha (0.4f) : palette.textDim;
                g.setColour (colour.withAlpha (row == m_hoverRow && ! locked ? 0.35f : 0.15f));
                g.fillRoundedRectangle (area, area.getHeight() / 2.0f);
                g.setColour (colour);
                g.drawRoundedRectangle (area.reduced (0.5f), area.getHeight() / 2.0f, 1.0f);
                g.setColour (locked ? palette.textDim.withAlpha (0.5f) : palette.text);
                g.drawText ("Add", area, juce::Justification::centred, false);
                continue;
            }

            const auto& effect = (*inserts)[(size_t) row];
            const auto base = effect.m_bypassed ? palette.textDim : palette.accent;
            const auto hovered = row == m_hoverRow;

            g.setGradientFill (juce::ColourGradient (base.withAlpha (hovered ? 0.65f : 0.45f), area.getTopLeft(),
                                                     base.darker (0.6f).withAlpha (0.55f), area.getBottomLeft(), false));
            g.fillRoundedRectangle (area, area.getHeight() / 2.0f);
            const auto latency = pluginLatency (row);
            const auto offender = chainLatency.m_warning && latency > 0;
            g.setColour (offender ? palette.accentWarm : base.withAlpha (0.8f));
            g.drawRoundedRectangle (area.reduced (0.5f), area.getHeight() / 2.0f, offender ? 1.5f : 1.0f);

            auto text = area.reduced (6.0f, 0.0f);

            if (hovered && ! locked)
            {
                g.setColour (juce::Colours::white.withAlpha (m_hoverRemove ? 1.0f : 0.6f));
                g.drawText (juce::String (juce::CharPointer_UTF8 ("\xc3\x97")), removeBounds (row).toFloat(), juce::Justification::centred, false);
                text.removeFromRight (8.0f);
            }

            // Its latency, when it has some: on the right, in the warning colour for an offender
            if (latency > 0)
            {
                const auto label = juce::String (latency);
                const auto width = juce::jmin (text.getWidth() / 2.0f,
                                               juce::GlyphArrangement::getStringWidth (g.getCurrentFont(), label) + 3.0f);
                g.setColour (offender ? palette.accentWarm.brighter (0.3f) : juce::Colours::white.withAlpha (0.6f));
                g.drawText (label, text.removeFromRight (width), juce::Justification::centredRight, false);
            }

            g.setColour (juce::Colours::white.withAlpha (0.95f));
            g.drawText (effect.m_name, text, juce::Justification::centred, true);
        }
    }

    void mouseMove (const juce::MouseEvent& e) override  { updateHover (e.getPosition()); }

    void mouseDown (const juce::MouseEvent& e) override
    {
        // The "more" band scrolls this strip's first plugins into view
        if (scrollBy != nullptr && hiddenAbove() > 0 && moreBounds().contains (e.getPosition()))
            scrollBy (-hiddenAbove());
    }
    void mouseEnter (const juce::MouseEvent& e) override { updateHover (e.getPosition()); }
    void mouseExit (const juce::MouseEvent&) override    { updateHover ({ -1, -1 }); }

    void mouseUp (const juce::MouseEvent& e) override
    {
        auto* inserts = m_session.getInserts (m_stripId);
        const auto row = rowAt (e.getPosition());

        if (inserts == nullptr || row < 0 || e.mouseWasDraggedSinceMouseDown())
            return;

        if (row == (int) inserts->size())
        {
            if (! e.mods.isPopupMenu())
                showAddMenu();

            return;
        }

        if (e.mods.isPopupMenu())
            showInsertMenu (row);
        else if (removeBounds (row).contains (e.getPosition()) && ! m_session.isEditLocked())
            remove (row);
        else
            openWindow (row);
    }

    juce::String getTooltip() override
    {
        const auto* inserts = m_session.getInserts (m_stripId);

        if (inserts == nullptr)
            return {};

        if (const auto above = hiddenAbove(); above > 0 && moreBounds().contains (getMouseXYRelative()))
            return juce::String (above) + (above == 1 ? " more plugin" : " more plugins") + " above: click, or scroll, to show them";

        if (m_hoverRow < 0)
            return {};

        if (m_hoverRow == (int) inserts->size())
            return "Add a plugin to this strip";

        const auto& effect = (*inserts)[(size_t) m_hoverRow];
        auto tip = effect.m_name + " by " + effect.m_manufacturer + " (" + PluginMenu::formatLabel (effect.m_format) + ")"
                 + (effect.m_bypassed ? ", bypassed" : "") + ". Click to open; right-click for more; x to remove.";

        // Latency: the plugin's and the whole chain's, while it runs
        if (const auto chain = m_session.getCore().getEffectChainLatency (target()); chain.m_running)
        {
            tip << "\nLatency: " << pluginLatency (m_hoverRow) << " samples (this chain: " << chain.m_latencySamples << ")";

            if (chain.m_warning)
                tip << ". Above the live latency warning (" << m_session.getCore().getLiveLatencyWarning()
                    << " samples): every live input through this chain hears it late.";
        }

        return tip;
    }

    /** How many rows a strip with this many inserts needs: the plugins and the Add pill. */
    static int rowsFor (int numInserts) { return numInserts + 1; }
    static int heightFor (int rows)     { return moreHeight + rows * (rowHeight + rowGap); }

    /** Where the rows are, below the "more" band. */
    juce::Rectangle<int> rowsArea() const { return getLocalBounds().withTrimmedTop (moreHeight); }

private:
    /** Item row (a plugin, or the Add pill after the last) in this component, scrolled. The Add pill
        sits on the column's last row, the plugins stacked above it in processing order, so every
        strip's Add pill is on the same line. Rows outside the component are hidden (isShown()).
    */
    juce::Rectangle<int> rowBounds (int row) const
    {
        const auto* inserts = m_session.getInserts (m_stripId);
        const auto items = rowsFor (inserts != nullptr ? (int) inserts->size() : 0);
        const auto total = totalRows != nullptr ? juce::jmax (items, totalRows()) : items;
        const auto first = firstRow != nullptr ? firstRow() : total - items;
        const auto screenRow = total - items + row - first;
        return { 1, moreHeight + screenRow * (rowHeight + rowGap), getWidth() - 2, rowHeight };
    }

    bool isShown (int row) const
    {
        const auto bounds = rowBounds (row);
        return bounds.getY() >= moreHeight && bounds.getBottom() <= getHeight();
    }

    /** How many of this strip's plugins are scrolled out above the shown rows. */
    int hiddenAbove() const
    {
        const auto* inserts = m_session.getInserts (m_stripId);
        int hidden = 0;

        if (inserts != nullptr)
            for (int row = 0; row < (int) inserts->size(); ++row)
                if (rowBounds (row).getY() < moreHeight)
                    ++hidden;

        return hidden;
    }

    juce::Rectangle<int> moreBounds() const { return getLocalBounds().withHeight (moreHeight); }

    juce::Rectangle<int> removeBounds (int row) const
    {
        return rowBounds (row).removeFromRight (16);
    }

    int rowAt (juce::Point<int> position) const
    {
        const auto* inserts = m_session.getInserts (m_stripId);

        if (inserts == nullptr)
            return -1;

        for (int row = 0; row <= (int) inserts->size(); ++row)
            if (isShown (row) && rowBounds (row).contains (position))
                return row;

        return -1;
    }

    void updateHover (juce::Point<int> position)
    {
        const auto row = rowAt (position);
        const auto onRemove = row >= 0 && removeBounds (row).contains (position);
        const auto onMore = hiddenAbove() > 0 && moreBounds().contains (position);

        if (row != m_hoverRow || onRemove != m_hoverRemove || onMore != m_hoverMore)
        {
            m_hoverRow = row;
            m_hoverRemove = onRemove;
            m_hoverMore = onMore;
            setMouseCursor (onMore ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
            repaint();
        }
    }

    /** The latency a running plugin of this chain reports now, 0 when not running. */
    int pluginLatency (int row) const
    {
        const auto plugins = m_session.getCore().getRunningPlugins (target(), row);
        return plugins.empty() || plugins.front() == nullptr ? 0 : plugins.front()->getLatencySamples();
    }

    MBoxEffectTarget target() const
    {
        const auto bus = m_session.getSelectedBus();
        return m_stripId == Session::masterStrip ? PluginWindows::masterTarget (bus) : PluginWindows::insertTarget (bus, m_stripId);
    }

    juce::String title (int row) const
    {
        const auto* inserts = m_session.getInserts (m_stripId);
        const auto name = inserts != nullptr && row < (int) inserts->size() ? (*inserts)[(size_t) row].m_name : juce::String();
        return name + " - " + (stripName != nullptr ? stripName() : juce::String()) + " (" + m_session.getSelectedMixBus().getName() + ")";
    }

    void showAddMenu()
    {
        if (! m_session.canEdit())
            return;

        PluginMenu::show (m_session, *this, [&session = m_session, &windows = m_windows, stripId = m_stripId,
                                             strip = stripName != nullptr ? stripName() : juce::String(),
                                             effectTarget = target()] (const juce::PluginDescription& description)
                          {
                              // The edit refreshes every panel, which may rebuild this component: only captured values here
                              int index = -1;
                              const auto result = session.editInserts (stripId,
                                                                       [&] (std::vector<MBoxEffect>& chain)
                                                                       {
                                                                           chain.push_back (MBoxEffect::fromDescription (description));
                                                                           index = (int) chain.size() - 1;
                                                                           return juce::Result::ok();
                                                                       },
                                                                       description.name + " added to " + strip + ": it opens once the song has reloaded");

                              if (result.wasOk())
                                  windows.openWhenRunning (effectTarget, index, description.name + " - " + strip);
                          });
    }

    void openWindow (int row)
    {
        m_windows.open (target(), row, title (row));
    }

    void showInsertMenu (int row)
    {
        const auto* inserts = m_session.getInserts (m_stripId);

        if (inserts == nullptr || row >= (int) inserts->size())
            return;

        const auto bypassed = (*inserts)[(size_t) row].m_bypassed;
        juce::PopupMenu menu;
        menu.addItem (1, "Open plugin window");
        menu.addItem (2, "Bypass", m_session.isSelectionLoaded(), bypassed);
        menu.addSeparator();
        menu.addItem (3, "Remove", ! m_session.isEditLocked());

        menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (this),
                            [safe = juce::Component::SafePointer<InsertSlots> (this), row, bypassed] (int id)
                            {
                                if (safe == nullptr)
                                    return;

                                if (id == 1)
                                    safe->openWindow (row);
                                else if (id == 2)
                                    safe->setBypassed (row, ! bypassed);
                                else if (id == 3)
                                    safe->remove (row);
                            });
    }

    void setBypassed (int row, bool bypassed)
    {
        const auto result = m_session.getCore().setEffectBypass (target(), row, bypassed);
        m_session.report (result.wasOk() ? juce::Result::ok() : juce::Result::fail (juce::String (result.m_message)),
                          (bypassed ? "Bypassed " : "Back on: ") + title (row));
        m_session.changed();
    }

    void remove (int row)
    {
        auto* inserts = m_session.getInserts (m_stripId);

        if (inserts == nullptr || row >= (int) inserts->size())
            return;

        const auto name = (*inserts)[(size_t) row].m_name;
        const auto strip = stripName != nullptr ? stripName() : juce::String();

        // The effects after it move up: their windows close
        m_windows.close (target());

        // The edit refreshes every panel, which may rebuild this component: nothing after it
        m_session.editInserts (m_stripId,
                               [row] (std::vector<MBoxEffect>& chain)
                               {
                                   chain.erase (chain.begin() + row);
                                   return juce::Result::ok();
                               },
                               name + " removed from " + strip);
    }

    Session& m_session;
    PluginWindows& m_windows;
    const int m_stripId;
    int m_hoverRow = -1;
    bool m_hoverRemove = false;
    bool m_hoverMore = false;
    float m_wheelRows = 0.0f;   // wheel travel not yet turned into whole rows
};

//==============================================================================
/** A channel strip: inserts, balance, fader with meter, and a coloured name plate. */
struct MixerPanel::Strip final : public juce::Component
{
    Strip (Session& session, PluginWindows& windows, int id, juce::Colour colour) : trackId (id), plateColour (colour)
    {
        addAndMakeVisible (fader);

        // Every strip but the Metronome's has inserts
        if (trackId != clickId)
        {
            inserts = std::make_unique<InsertSlots> (session, windows, trackId == masterId ? Session::masterStrip : trackId);
            inserts->stripName = [this] { return name; };
            addAndMakeVisible (*inserts);
        }

        balance.setRange (-balanceScale, balanceScale, 1.0);
        balance.setNumDecimalPlacesToDisplay (0);
        balance.setScrollWheelEnabled (false);   // the wheel / trackpad scrolls the mixer instead
        balance.setTooltip ("Balance: -100 (left) to +100 (right)");

        if (trackId == masterId)
        {
            output.setTooltip ("The outputs this mix goes to");
            liveBypass.setTooltip ("L (live direct): the live inputs bypass this mix's master plugins, for in-ear mixes. Musicians then "
                                   "get none of the master's latency, and none of its processing (no limiter, no EQ on them); "
                                   "the WAVs and clicks still go through it. The master volume and balance still apply.");
            addAndMakeVisible (output);
            addAndMakeVisible (liveBypass);
            addAndMakeVisible (balance);
        }
        else if (trackId == clickId)
        {
            clickOn.setTooltip ("Whether the click plays in this mix (for every song)");
            addAndMakeVisible (clickOn);
        }
        else
        {
            mute.setTooltip ("Mute");
            solo.setTooltip ("Solo: only soloed tracks play");
            addAndMakeVisible (mute);
            addAndMakeVisible (solo);
            addAndMakeVisible (balance);
        }
    }

    void resized() override
    {
        // Laid out from the bottom, so that a strip taller than needed leaves its spare room on top
        auto area = getLocalBounds();
        plate = area.removeFromBottom (plateHeight).reduced (1, 0);
        area.removeFromBottom (plateGap);

        auto buttons = area.removeFromBottom (buttonsHeight);
        area.removeFromBottom (buttonsGap);
        clickOn.setBounds (buttons.reduced (1, 0));
        liveBypass.setBounds (buttons.removeFromRight (buttons.getWidth() / 2).reduced (1, 0));
        output.setBounds (buttons.reduced (1, 0));
        mute.setBounds (buttons.removeFromLeft (buttons.getWidth() / 2).reduced (1, 0));
        solo.setBounds (buttons.reduced (1, 0));

        // Every strip reserves the same insert height so that the faders line up
        const auto insertsHeight = InsertSlots::heightFor (insertRows);
        const auto faderSpace = area.getHeight() - insertsHeight - insertsGap - balanceHeight - balanceGap;
        fader.setBounds (area.removeFromBottom (juce::jlimit (0, faderHeight, faderSpace)));
        area.removeFromBottom (balanceGap);

        balance.setBounds (area.removeFromBottom (balanceHeight).reduced (1, 0));
        area.removeFromBottom (insertsGap);

        if (inserts != nullptr)
            inserts->setBounds (area.removeFromBottom (insertsHeight));
    }

    void paint (juce::Graphics& g) override
    {
        g.setColour (plateColour.withAlpha (selected ? 0.95f : 0.6f).darker (selected ? 0.0f : 0.3f));
        g.fillRoundedRectangle (plate.toFloat(), 4.0f);

        g.setColour (juce::Colours::white.withAlpha (selected ? 1.0f : 0.8f));
        g.setFont (ui::LookAndFeel::makeFont (11.0f, true));
        g.drawFittedText (name, plate.reduced (3, 0), juce::Justification::centred, 1, 0.85f);
    }

    /** A click on the name plate (only there) selects the strip's track (Shift: a range, Cmd: adds or removes it). */
    void mouseDown (const juce::MouseEvent& e) override
    {
        if (onNameClicked != nullptr && plate.contains (e.getPosition()))
            onNameClicked (e.mods);
    }

    void mouseMove (const juce::MouseEvent& e) override
    {
        const auto overName = onNameClicked != nullptr && plate.contains (e.getPosition());
        setMouseCursor (overName ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
    }

    void mouseExit (const juce::MouseEvent&) override
    {
        setMouseCursor (juce::MouseCursor::NormalCursor);
    }

    /** Meter ballistics: instant attack, ~25 dB/s release; peak hold for 1.5 s. */
    void updateMeter (float peakGain)
    {
        const auto now = juce::Time::getMillisecondCounterHiRes();
        const auto db = juce::Decibels::gainToDecibels (peakGain, -96.0f);
        level = juce::jmax (db, level - 25.0f * (float) ((now - lastUpdate) / 1000.0));

        if (db >= peakHold || now - peakTime > 1500.0)
        {
            peakHold = juce::jmax (db, level);
            peakTime = now;
        }

        lastUpdate = now;
        fader.setMeterLevel (level, peakHold);
    }

    static constexpr int clickId = 0;
    static constexpr int masterId = -1;

    int trackId;
    int insertRows = 1;
    std::unique_ptr<InsertSlots> inserts;
    juce::Colour plateColour;
    bool selected = false;
    ui::ChannelFader fader;
    ui::Button mute { "M", ui::Button::Variant::Mute, true };
    ui::Button solo { "S", ui::Button::Variant::Solo, true };
    ui::Knob balance { "Balance", false };
    ui::Button output { "1/2" };
    ui::Button liveBypass { "L", ui::Button::Variant::Standard, true };   // master strip: live inputs bypass the master
    ui::Button clickOn { "On", ui::Button::Variant::Standard, true };
    juce::String name;
    juce::Rectangle<int> plate;
    std::function<void (const juce::ModifierKeys&)> onNameClicked;   // track strips only
    float level = -96.0f, peakHold = -96.0f;
    double peakTime = 0.0, lastUpdate = juce::Time::getMillisecondCounterHiRes();
};

//==============================================================================
MixerPanel::MixerPanel (Session& session, PluginWindows& pluginWindows)
    : ui::Panel ("Mixer"), m_session (session), m_pluginWindows (pluginWindows)
{
    m_viewport.setViewedComponent (&m_content, false);
    m_viewport.setScrollBarsShown (false, true);
    m_viewport.setScrollBarThickness (8);
    addAndMakeVisible (m_viewport);

    m_insertScroll.setAutoHide (false);
    m_insertScroll.addListener (this);
    addChildComponent (m_insertScroll);

    m_session.addListener (this);
    sessionChanged();
    startTimerHz (30);
}

MixerPanel::~MixerPanel()
{
    m_session.removeListener (this);
}

int MixerPanel::getPreferredHeight()
{
    const auto strip = plateHeight + plateGap + buttonsHeight + buttonsGap + faderHeight
                     + balanceGap + balanceHeight + insertsGap + InsertSlots::heightFor (maxInsertRows);

    // Panel chrome: the title row and the padding around the content (see ui::Panel::getContentBounds)
    const auto chrome = (int) ui::LookAndFeel::panelTitleHeight - ui::Panel::padding / 2 + 2 * ui::Panel::padding;

    return chrome + (int) std::ceil ((float) strip * stripScale) + scrollBarSpace;
}

//==============================================================================
MixerPanel::Strip* MixerPanel::findStrip (int trackId) const
{
    for (const auto& strip : m_strips)
        if (strip->trackId == trackId)
            return strip.get();

    return nullptr;
}

void MixerPanel::beginGroupDrag (int trackId)
{
    m_groupDrag.reset();
    auto* dragged = findStrip (trackId);

    if (dragged == nullptr)
        return;

    GroupDrag drag;
    drag.m_trackId = trackId;
    auto& fader = dragged->fader.getFader();
    drag.m_startProportion = fader.valueToProportionOfLength (fader.getValue());

    for (const auto id : m_session.getSelectedTrackIds())
    {
        if (id == trackId)
            continue;

        if (auto* strip = findStrip (id))
        {
            auto& other = strip->fader.getFader();
            drag.m_followers.emplace_back (id, other.valueToProportionOfLength (other.getValue()));
        }
    }

    if (! drag.m_followers.empty())
        m_groupDrag = std::move (drag);
}

void MixerPanel::applyGroupDrag (int trackId)
{
    if (! m_groupDrag.has_value() || m_groupDrag->m_trackId != trackId)
        return;

    auto* dragged = findStrip (trackId);

    if (dragged == nullptr)
        return;

    auto& fader = dragged->fader.getFader();
    const auto delta = fader.valueToProportionOfLength (fader.getValue()) - m_groupDrag->m_startProportion;

    for (const auto& [id, start] : m_groupDrag->m_followers)
    {
        if (auto* strip = findStrip (id))
        {
            auto& other = strip->fader.getFader();
            strip->fader.setGainDecibels (other.proportionOfLengthToValue (juce::jlimit (0.0, 1.0, start + delta)), juce::dontSendNotification);
            m_session.setTrackVolume (id, UIHelpers::fromFaderDb (strip->fader.getVolume()));
        }
    }
}

//==============================================================================
void MixerPanel::resized()
{
    // The right edge keeps room for the inserts' scroll bar
    m_viewport.setBounds (getContentBounds().withTrimmedRight (insertScrollWidth + 4));
    layoutStrips();
}

//==============================================================================
void MixerPanel::updateInsertScroll (int totalRows)
{
    const auto shownRows = juce::jmin (totalRows, maxInsertRows);

    // A different column (a plugin added or removed, another song or bus): back to the Add pills
    if (totalRows != m_insertTotalRows)
    {
        m_insertTotalRows = totalRows;
        m_insertFirstRow = totalRows - shownRows;
    }

    m_insertFirstRow = juce::jlimit (0, totalRows - shownRows, m_insertFirstRow);
    m_insertScroll.setRangeLimits (0.0, (double) totalRows, juce::dontSendNotification);
    m_insertScroll.setCurrentRange ((double) m_insertFirstRow, (double) shownRows, juce::dontSendNotification);
    m_insertScroll.setVisible (totalRows > shownRows);
    positionInsertScroll();
}

void MixerPanel::scrollInserts (int firstRow)
{
    const auto shownRows = juce::jmin (m_insertTotalRows, maxInsertRows);
    firstRow = juce::jlimit (0, juce::jmax (0, m_insertTotalRows - shownRows), firstRow);

    if (firstRow == m_insertFirstRow)
        return;

    m_insertFirstRow = firstRow;
    m_insertScroll.setCurrentRangeStart ((double) firstRow, juce::dontSendNotification);

    for (auto& strip : m_strips)
        if (strip->inserts != nullptr)
            strip->inserts->repaint();
}

void MixerPanel::scrollBarMoved (juce::ScrollBar*, double newRangeStart)
{
    scrollInserts (juce::roundToInt (newRangeStart));
}

void MixerPanel::positionInsertScroll()
{
    // Beside the strips' insert area, which every strip lays out at the same height
    for (auto& strip : m_strips)
    {
        if (strip->inserts != nullptr)
        {
            const auto area = getLocalArea (strip->inserts.get(), strip->inserts->rowsArea());
            m_insertScroll.setBounds (m_viewport.getRight() + 4, area.getY(), insertScrollWidth, area.getHeight());
            return;
        }
    }
}

void MixerPanel::layoutStrips()
{
    // Narrow strips, like Logic's mixer: the channel fader switches to its compact layout. Each strip
    // keeps its unscaled size and is drawn stripScale larger through its transform.
    const auto height = juce::jmax (0, m_viewport.getHeight() - (m_viewport.isHorizontalScrollBarShown() ? scrollBarSpace : 0));
    const auto contentWidth = juce::roundToInt ((float) m_strips.size() * (float) (stripWidth + stripGap) * stripScale) + 2 * clickGap;
    m_content.setSize (juce::jmax (m_viewport.getWidth(), contentWidth), height);

    const auto stripHeight = (int) ((float) height / stripScale);
    float x = 0.0f;

    for (auto& strip : m_strips)
    {
        if (strip->trackId == Strip::clickId || strip->trackId == Strip::masterId)
            x += (float) clickGap;

        strip->setBounds (0, 0, stripWidth, stripHeight);
        strip->setTransform (juce::AffineTransform::scale (stripScale).translated ((float) juce::roundToInt (x), 0.0f));
        x += (float) (stripWidth + stripGap) * stripScale;
    }

    positionInsertScroll();
}

void MixerPanel::sessionChanged()
{
    auto* song = m_session.getSelectedSong();
    std::vector<int> ids;

    if (song != nullptr)
    {
        for (const auto& track : song->getTracks())
            if (UIHelpers::hasMix (track->getType()))   // MIDI and DMX have nothing to mix
                ids.push_back (track->getId());

        ids.push_back (Strip::clickId);

        ids.push_back (Strip::masterId);
    }

    if (ids != m_stripTrackIds)
        rebuildStrips();

    if (song == nullptr)
        return;

    const auto bus = m_session.getSelectedBus();
    auto& mixBus = m_session.getSelectedMixBus();

    // The insert column fits the busiest strip (one row more for its Add pill); the insert area
    // shows up to maxInsertRows of it, scrolled
    int totalRows = InsertSlots::rowsFor ((int) mixBus.getMasterEffectChain().size());

    for (const auto& trackMix : song->getMix (bus))
        totalRows = juce::jmax (totalRows, InsertSlots::rowsFor ((int) trackMix.m_inserts.size()));

    const auto insertRows = juce::jmin (totalRows, maxInsertRows);
    updateInsertScroll (totalRows);

    const auto locked = m_session.isEditLocked();

    for (auto& strip : m_strips)
    {
        if (strip->insertRows != insertRows)
        {
            strip->insertRows = insertRows;
            strip->resized();
            positionInsertScroll();   // the insert area changed height
        }

        if (strip->inserts != nullptr)
            strip->inserts->repaint();

        if (strip->trackId == Strip::masterId)
        {
            if (! strip->fader.getFader().isMouseButtonDown())
                strip->fader.setVolume (UIHelpers::toFaderDb (mixBus.getMasterVolume()), juce::dontSendNotification);

            if (! strip->balance.isMouseButtonDown())
                strip->balance.setValue (mixBus.getMasterBalance() * balanceScale, juce::dontSendNotification);

            strip->output.setButtonText (outputsText (m_session, mixBus.getOutputs()));
            strip->output.setTooltip ("Where " + mixBus.getName() + " goes (for every song)");
            strip->output.setEnabled (! locked);
            strip->liveBypass.setToggleState (mixBus.doesLiveBypassMaster(), juce::dontSendNotification);
            strip->name = mixBus.getName();
            strip->repaint();
            continue;
        }

        if (strip->trackId == Strip::clickId)
        {
            if (! strip->fader.getFader().isMouseButtonDown())
                strip->fader.setVolume (UIHelpers::toFaderDb (mixBus.getClickVolume()), juce::dontSendNotification);

            // Dimmed where the click is off
            const auto on = mixBus.isClickOn();
            strip->clickOn.setToggleState (on, juce::dontSendNotification);
            strip->clickOn.setButtonText (on ? "On" : "Off");
            strip->fader.setAlpha (on ? 1.0f : 0.45f);
            strip->name = "Metronome";
            strip->repaint();
            continue;
        }

        if (auto* track = song->getTrack (strip->trackId))
        {
            const auto* trackMix = song->getTrackMix (bus, track->getId());

            if (trackMix == nullptr)
                continue;

            if (! strip->fader.getFader().isMouseButtonDown())
                strip->fader.setVolume (UIHelpers::toFaderDb (trackMix->m_volume), juce::dontSendNotification);

            if (! strip->balance.isMouseButtonDown())
                strip->balance.setValue (trackMix->m_balance * balanceScale, juce::dontSendNotification);

            strip->mute.setToggleState (trackMix->m_mute, juce::dontSendNotification);
            strip->solo.setToggleState (trackMix->m_solo, juce::dontSendNotification);

            strip->name = track->getName();
            strip->plateColour = track->getType() == TrackType::Audio    ? juce::Colour (0xff3b7fc0)
                               : track->getType() == TrackType::Physical ? juce::Colour (0xffc0675f)
                                                                         : juce::Colour (0xff8a6fc9);
            strip->selected = m_session.isTrackSelected (track->getId());
            strip->repaint();
        }
    }
}

void MixerPanel::rebuildStrips()
{
    m_groupDrag.reset();
    m_strips.clear();
    m_stripTrackIds.clear();

    auto* song = m_session.getSelectedSong();

    if (song != nullptr)
    {
        for (const auto& track : song->getTracks())
        {
            if (! UIHelpers::hasMix (track->getType()))
                continue;

            auto strip = std::make_unique<Strip> (m_session, m_pluginWindows, track->getId(), juce::Colours::grey);
            const auto trackId = track->getId();
            auto* stripPtr = strip.get();

            strip->fader.onVolumeChange = [this, trackId] (float decibels)
            {
                m_session.setTrackVolume (trackId, UIHelpers::fromFaderDb (decibels));
                applyGroupDrag (trackId);
            };

            // Dragging a selected track's fader keeps the selection, and moves the others with it
            strip->fader.getFader().onDragStart = [this, trackId]
            {
                if (! m_session.isTrackSelected (trackId))
                    m_session.selectTrack (trackId);

                beginGroupDrag (trackId);
            };
            strip->fader.getFader().onDragEnd = [this] { m_groupDrag.reset(); };
            strip->onNameClicked = [this, trackId] (const juce::ModifierKeys& mods) { m_session.clickTrack (trackId, mods); };
            strip->mute.onClick = [this, trackId, stripPtr] { m_session.setTrackMute (trackId, stripPtr->mute.getToggleState()); };
            strip->solo.onClick = [this, trackId, stripPtr] { m_session.setTrackSolo (trackId, stripPtr->solo.getToggleState()); };
            strip->balance.onValueChange = [this, trackId, stripPtr]
            {
                m_session.setTrackBalance (trackId, stripPtr->balance.getValue() / balanceScale);
            };

            m_stripTrackIds.push_back (trackId);
            m_strips.push_back (std::move (strip));
        }

        // The metronome's level in this bus, live (rack-wide, like the bus); always shown
        {
            auto click = std::make_unique<Strip> (m_session, m_pluginWindows, Strip::clickId, juce::Colour (0xff8a6fc9));
            auto* clickPtr = click.get();
            click->name = "Metronome";
            click->clickOn.onClick = [this, clickPtr] { m_session.setMetronomeInMix (clickPtr->clickOn.getToggleState()); };
            click->fader.onVolumeChange = [this] (float decibels) { m_session.setMetronomeVolume (UIHelpers::fromFaderDb (decibels)); };
            m_stripTrackIds.push_back (Strip::clickId);
            m_strips.push_back (std::move (click));
        }

        // Master: volume and balance are live; the outputs are picked from a menu, while stopped
        auto master = std::make_unique<Strip> (m_session, m_pluginWindows, Strip::masterId, juce::Colour (0xff7d8796));
        auto* masterPtr = master.get();
        master->name = "Master";
        master->fader.onVolumeChange = [this] (float decibels) { m_session.setMasterVolume (UIHelpers::fromFaderDb (decibels)); };
        master->balance.onValueChange = [this, masterPtr] { m_session.setMasterBalance (masterPtr->balance.getValue() / balanceScale); };
        master->liveBypass.onClick = [this, masterPtr] { m_session.setLiveBypassesMaster (masterPtr->liveBypass.getToggleState()); };
        master->output.onClick = [this, masterPtr]
        {
            const auto device = m_session.getCore().getCurrentDevice();
            const auto bus = m_session.getSelectedBus();

            ListEditorPanel::outputsMenu (device.m_outputNames, m_session.getSelectedMixBus().getOutputs())
                .showMenuAsync (juce::PopupMenu::Options().withTargetComponent (masterPtr->output),
                                [this, bus] (int id)
                                {
                                    if (id == 0)
                                        return;

                                    const auto outputs = ListEditorPanel::outputsForId (id);
                                    m_session.editRig ([bus, outputs] (MBoxRig& rig)
                                                       {
                                                           return rig.m_mixBuses[(size_t) bus - 1].setOutputs (outputs)
                                                                      ? juce::Result::ok() : juce::Result::fail ("Invalid outputs");
                                                       },
                                                       m_session.getRig().m_mixBuses[(size_t) bus - 1].getName() + " goes to "
                                                           + ListEditorPanel::outputsText (outputs));
                                });
        };
        m_stripTrackIds.push_back (Strip::masterId);
        m_strips.push_back (std::move (master));
    }

    for (auto& strip : m_strips)
    {
        m_content.addAndMakeVisible (*strip);

        if (strip->inserts != nullptr)
        {
            strip->inserts->firstRow = [this] { return m_insertFirstRow; };
            strip->inserts->totalRows = [this] { return m_insertTotalRows; };
            strip->inserts->scrollBy = [this] (int rows) { scrollInserts (m_insertFirstRow + rows); };
        }
    }

    layoutStrips();
}

juce::String MixerPanel::outputsText (Session& session, std::pair<int, int> outputs)
{
    // Outputs the audio device doesn't have play nowhere: show them as N/A, like no outputs at all
    const auto numOutputs = session.getCore().getCurrentDevice().m_numOutputs;

    if (numOutputs > 0 && (outputs.first >= numOutputs || outputs.second >= numOutputs))
        return "N/A";

    return ListEditorPanel::outputsText (outputs);
}

void MixerPanel::sessionLatencyChanged()
{
    // A plugin's latency, the warning threshold or a bypass changed: the pills show them
    for (auto& strip : m_strips)
        if (strip->inserts != nullptr)
            strip->inserts->repaint();
}

void MixerPanel::timerCallback()
{
    auto& core = m_session.getCore();
    const auto bus = m_session.getSelectedBus();
    const auto live = m_session.isSelectionLoaded();

    for (auto& strip : m_strips)
    {
        float peak = 0.0f;

        if (live)
            peak = strip->trackId == Strip::clickId  ? core.takeMetronomePeak (bus)
                 : strip->trackId == Strip::masterId ? core.takeMasterPeak (bus)
                                                     : core.takeTrackPeak (bus, strip->trackId);

        strip->updateMeter (peak);
    }
}
