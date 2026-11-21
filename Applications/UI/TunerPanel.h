#pragma once

#include "Session.h"
#include "UIHelpers.h"

/** The Tuner window's content: an input menu and a chromatic tuner (note, cents, frequency).

    The library detects the pitch: while the tuner is on (the window is open) the chosen input
    goes to the tuner only, silenced for the tracks, their live chains and DI outputs, and its
    readings arrive as Session::sessionTunerReading(). The window doesn't switch the tuner;
    MainComponent does, and shows or hides it on sessionTunerChanged().
*/
class TunerPanel final : public juce::Component,
                         private Session::Listener
{
public:
    explicit TunerPanel (Session& session);
    ~TunerPanel() override;

    /** Shows a reading as if detected (for --snapshot); nullopt for none. */
    void showReading (std::optional<double> frequency);

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    void sessionChanged() override;
    void sessionMixChanged() override {}
    void sessionTunerChanged() override;
    void sessionTunerReading (std::optional<double> frequency) override;

    void refreshInputMenu();
    void inputChosen();
    void updateFooter();

    Session& m_session;
    juce::StringArray m_inputNames;   // the device's, as the menu shows them

    std::optional<double> m_frequency;
    double m_shownCents = 0.0;

    ui::Label m_inputCaption { "Input", ui::Label::Style::Caption };
    juce::ComboBox m_inputMenu;
    ui::Label m_footer { {}, ui::Label::Style::Caption };
    juce::Rectangle<int> m_display;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (TunerPanel)
};
