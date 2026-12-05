#pragma once

#include "Session.h"
#include "UIHelpers.h"
#include "WavSync.h"

#include <memory>

/** The WAV sync card, floating over the arrangement (the sync button right of the zoom).

    It analyses the song's audible WAVs around the edit cursor on a worker thread (see WavSync.h),
    showing "Wait a minute..." when that takes more than 100 ms, then lists how far each WAV
    should move (bars beats divisions ticks, and ms):

        Cancel / Apply   ->  Apply moves the WAVs in one edit and the card stays open, so the result
                             can be played, stopped and replayed from anywhere;
        Keep / Revert    ->  Keep closes, Revert puts the WAVs (and the right locator) back and closes.

    It isn't modal. Drag it by its background. Selecting another song closes it (keeping any
    applied move). onClose runs asynchronously, so the owner can delete the card from it.
*/
class WavSyncPanel final : public juce::Component,
                           private Session::Listener,
                           private juce::Timer
{
public:
    WavSyncPanel (Session& session, WavSync::Request request);
    ~WavSyncPanel() override;

    std::function<void()> onClose;

    /** The card's size for the current content. */
    juce::Rectangle<int> getPreferredBounds() const;

    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;

private:
    enum class State { Computing, Results, Applied };

    void sessionChanged() override;
    void timerCallback() override;

    void finished (std::vector<WavSync::TrackResult> results);
    void apply();
    void revert();
    void close();
    void updateButtons();
    /** True when no WAV of the results moved since the analysis. */
    bool startsUnchanged() const;
    void setMessage (const juce::String& text, bool isError);

    struct Job
    {
        std::atomic<bool> m_cancelled { false };
    };

    Session& m_session;
    const juce::String m_songKey;   // playlist/song analysed
    const Signature m_signature;    // at the cursor, for the deltas
    std::shared_ptr<Job> m_job;
    double m_startedMs = 0.0;

    State m_state = State::Computing;
    std::vector<WavSync::TrackResult> m_results;
    std::vector<std::pair<int, Bar>> m_originalStarts;   // of the WAVs Apply moved
    Bar m_originalRightLocator;
    juce::String m_message;
    bool m_messageIsError = false;
    bool m_closing = false;

    ui::Label m_title { "Sync WAVs", ui::Label::Style::Title };
    ui::Button m_left { "Cancel" };
    ui::Button m_right { "Apply", ui::Button::Variant::Accent };
    juce::ComponentDragger m_dragger;

    static constexpr int width = 600;
    static constexpr int rowHeight = 22;
    static constexpr int headerHeight = 84;   // title, subtitle, column titles
    static constexpr int footerHeight = 64;   // message line and buttons

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (WavSyncPanel)
};
