#pragma once

#include "Session.h"
#include "UIHelpers.h"

/** "Submixes", beside the mixer: one button per mix bus of the rack, stacked. Clicking one
    shows that bus in the mixer (it lights blue); double-click or right-click renames it.
    At the bottom, Meters opens the Input meters window (or brings it forward); only the
    window's close button closes it. Off at startup.
*/
class SubmixPanel final : public ui::Panel,
                          private Session::Listener
{
public:
    static constexpr int preferredWidth = 128;

    explicit SubmixPanel (Session& session);
    ~SubmixPanel() override;

    void resized() override;

    /** Called when Meters is clicked, lit or not. */
    std::function<void()> onShowMeters;
    /** Lights Meters while the Input meters window is shown, whoever opened or closed it. */
    void setMetersShown (bool shown);

private:
    /** Lit blue while its mix is selected; double-click or right-click renames it. */
    struct MixButton final : public ui::Button
    {
        MixButton() : ui::Button ({}, ui::Button::Variant::Mute, true) { setClickingTogglesState (false); }

        void mouseDown (const juce::MouseEvent& e) override;
        void mouseDoubleClick (const juce::MouseEvent&) override;

        std::function<void()> onRename;
    };

    void sessionChanged() override;

    void sessionMixChanged() override {}
    void rename (int bus);

    Session& m_session;
    std::array<MixButton, numberOfMixBus> m_buttons;
    ui::Button m_meters { "Meters", ui::Button::Variant::Standard, true };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (SubmixPanel)
};
