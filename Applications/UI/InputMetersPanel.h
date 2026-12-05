#pragma once

#include "Session.h"
#include "UIHelpers.h"

/** The Input meters window's content: one meter per device input used by a physical track of the
    selected song, labelled with its input number and its tracks' names.

    It shows the raw DI level (MBoxCoreAudio::takeInputPeak): the input before its slot chain, the
    mix and the transport, so it moves whether the song plays or not, monitored or not, and even
    while the tuner takes that input. Each meter has a peak hold, a peak readout in dBFS and a
    clip light that stays lit until clicked.

    It polls the library at 30 Hz for as long as it exists: MainComponent creates it when the
    Meters button (Submixes) is clicked, and deletes it when its window is closed. While the app
    is in front, its window floats over the main window, so it stays visible while you work there.
    Keys pressed in it go to onKeyPressed (the main window's shortcuts).
*/
class InputMetersPanel final : public juce::Component,
                               private Session::Listener,
                               private juce::Timer
{
public:
    explicit InputMetersPanel (Session& session);
    ~InputMetersPanel() override;

    /** A good window width for the selected song's inputs. */
    int getPreferredWidth() const;

    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseDown (const juce::MouseEvent&) override;
    bool keyPressed (const juce::KeyPress&) override;

    std::function<bool (const juce::KeyPress&)> onKeyPressed;

private:
    struct Meter
    {
        int m_input = 0;                 // 1-based
        juce::StringArray m_tracks;      // the physical tracks of the song on this input
        bool m_onDevice = true;          // false when the current device has no such input

        float m_level = -96.0f;          // dB, with ballistics
        float m_peakHold = -96.0f;       // dB
        float m_maxPeak = -96.0f;        // dB, the highest since the last clip reset
        double m_peakTime = 0.0, m_lastUpdate = 0.0;
        bool m_clipped = false;

        juce::Rectangle<int> m_bar, m_clipLight, m_readout, m_label;
    };

    void sessionChanged() override;
    void sessionMixChanged() override {}
    void timerCallback() override;

    /** Rebuilds the meters when the song's inputs (or the device's) changed. */
    void refreshInputs();
    /** Keeps the window over the app's other windows, but only while the app is in front. */
    void updateFloating();

    Session& m_session;
    std::vector<Meter> m_meters;
    juce::Rectangle<int> m_scale;
    juce::String m_songName;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (InputMetersPanel)
};
