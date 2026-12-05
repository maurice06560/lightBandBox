#pragma once

#include "Session.h"
#include "UIHelpers.h"

/** Shows the current audio device and lists every available one to switch to. A device with inputs
    and outputs replaces both; an output-only (or input-only) device replaces just that side. The
    buffer size is chosen here too: smaller means less latency for live inputs, and more CPU load.
    The choice is saved in rig.json and reopened at the next launch.

    Insert budget: the least latency the track inserts are padded to (MBoxRig::m_insertLatencyBudget).
    With room for a latent plugin, adding or changing an insert rebuilds only its song, not the
    whole playlist; every live input is delayed by that much.

    Underneath, where the DMX tracks' lights go (an Art-Net address) and whether they black out
    when the transport stops.
*/
class AudioDevicePanel final : public juce::Component,
                               private Session::Listener
{
public:
    explicit AudioDevicePanel (Session& session);
    ~AudioDevicePanel() override;

    void refresh();
    void resized() override;

private:
    class DeviceList;

    void sessionChanged() override;
    void sessionMixChanged() override {}

    Session& m_session;
    std::unique_ptr<DeviceList> m_list;
    ui::Panel m_panel { "Audio device" };
    ui::Label m_outputCaption { "Output", ui::Label::Style::Caption };
    ui::Label m_output { {}, ui::Label::Style::Value };
    ui::Label m_inputCaption { "Input", ui::Label::Style::Caption };
    ui::Label m_input { {}, ui::Label::Style::Value };
    ui::Label m_bufferCaption { "Buffer", ui::Label::Style::Caption };
    juce::ComboBox m_buffer;
    ui::Label m_budgetCaption { "Inserts", ui::Label::Style::Caption };
    juce::ComboBox m_budget;
    ui::Label m_details { {}, ui::Label::Style::Caption };
    ui::Label m_listHeading { "Available devices: click one to use it", ui::Label::Style::Heading };
    ui::Button m_rescan { "Rescan" };
    ui::Label m_dmxHeading { "DMX lights", ui::Label::Style::Heading };
    ui::Label m_artNetCaption { "Art-Net", ui::Label::Style::Caption };
    ui::Label m_artNet { {}, ui::Label::Style::Value };
    ui::Button m_blackout { "Blackout on stop", ui::Button::Variant::Standard, true };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (AudioDevicePanel)
};
