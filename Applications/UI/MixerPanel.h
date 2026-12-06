#pragma once

#include "PluginWindows.h"
#include "Session.h"
#include "UIHelpers.h"

/** Bottom mixer, showing the selected mix bus (Session::getSelectedBus()): one channel strip per
    track of the selected song (inserts, balance, fader, mute / solo), a Metronome strip, always
    shown (its level in this bus, rack-wide), and the bus's master strip
    (master chain, balance, volume and the outputs the bus goes to, rack-wide). SubmixPanel, next
    to it, selects the bus.

    Faders, balance, mute / solo and the click's on / off work during playback (the library ramps
    to the new values), and so do plugin windows. Inserts are added and removed while stopped.

    Running plugins with latency show it next to their name, outlined in the warning colour when
    their chain is a live latency offender. The master strip's L (live direct) button makes the bus's live
    inputs bypass its master plugins (MBoxCoreAudio::setLiveBypassesMaster), live.
*/
class MixerPanel final : public ui::Panel,
                         private juce::ScrollBar::Listener,
                         private Session::Listener,
                         private juce::Timer
{
public:
    MixerPanel (Session& session, PluginWindows& pluginWindows);
    ~MixerPanel() override;

    void resized() override;

    /** The height that shows the strips at full size: the fader at its fixed height, the
        tallest insert area and the horizontal scroll bar. MainComponent gives the mixer row
        this height (less in a short window, which shrinks the faders).
    */
    static int getPreferredHeight();

    /** A bus's outputs as shown: "N/A" also when the audio device doesn't have them. */
    static juce::String outputsText (Session& session, std::pair<int, int> outputs);

private:
    struct Strip;
    class InsertSlots;

    void sessionChanged() override;
    void sessionMixChanged() override  { sessionChanged(); }
    void sessionLatencyChanged() override;
    void timerCallback() override;
    void rebuildStrips();
    void layoutStrips();

    // Insert scrolling: every strip shows the same rows of a shared, bottom-aligned column
    void updateInsertScroll (int totalRows);
    void scrollInserts (int firstRow);
    void positionInsertScroll();
    void scrollBarMoved (juce::ScrollBar*, double newRangeStart) override;
    /** Grouped faders: dragging a selected track's fader moves the other selected tracks' faders
        by the same amount of travel (each clamped to its range).
    */
    void beginGroupDrag (int trackId);
    void applyGroupDrag (int trackId);
    Strip* findStrip (int trackId) const;

    Session& m_session;
    PluginWindows& m_pluginWindows;
    juce::Viewport m_viewport;
    juce::Component m_content;
    std::vector<std::unique_ptr<Strip>> m_strips;
    std::vector<int> m_stripTrackIds;

    struct GroupDrag
    {
        int m_trackId { 0 };                                 // the fader being dragged
        double m_startProportion { 0.0 };                    // its travel (0..1) at the start
        std::vector<std::pair<int, double>> m_followers;    // the other selected tracks and their start travel
    };

    std::optional<GroupDrag> m_groupDrag;

    static constexpr int insertScrollWidth = 8;
    juce::ScrollBar m_insertScroll { true };   // vertical, right of the strips, beside their insert area
    int m_insertTotalRows = 1;                  // rows of the busiest strip: its plugins and the Add pill
    int m_insertFirstRow = 0;                   // the top row shown   // the track ids the strips were built for; 0 = metronome, -1 = master

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MixerPanel)
};
