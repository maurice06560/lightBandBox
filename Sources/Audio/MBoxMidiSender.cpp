#include "MBoxMidiSender.h"

namespace
{
    constexpr int pollIntervalMs = 1;
    constexpr double reopenDelayMs = 2000.0;
}

//==============================================================================
MBoxMidiSender::MBoxMidiSender (MBoxRenderer& renderer)
    : juce::Thread ("MBox MIDI sender"), m_renderer (renderer)
{
    startThread (juce::Thread::Priority::high);
}

MBoxMidiSender::~MBoxMidiSender()
{
    stopThread (2000);
    releaseHeldNotes();
}

int MBoxMidiSender::getPortIndex (const juce::String& deviceName)
{
    const std::scoped_lock lock (m_namesLock);

    if (const auto index = m_names.indexOf (deviceName); index >= 0)
        return index;

    m_names.add (deviceName);
    return m_names.size() - 1;
}

juce::StringArray MBoxMidiSender::getAvailableOutputNames()
{
    juce::StringArray names;

    for (const auto& device : juce::MidiOutput::getAvailableDevices())
        names.add (device.name);

    return names;
}

//==============================================================================
void MBoxMidiSender::run()
{
    while (! threadShouldExit())
    {
        {
            const std::scoped_lock lock (m_namesLock);

            while ((int) m_ports.size() < m_names.size())
            {
                Port port;
                port.m_name = m_names[(int) m_ports.size()];
                m_ports.push_back (std::move (port));
            }
        }

        m_renderer.drainMidi ([this] (const MBoxRenderer::MidiOut& message) { send (message); });
        wait (pollIntervalMs);
    }
}

void MBoxMidiSender::send (const MBoxRenderer::MidiOut& message)
{
    if (message.m_port == MBoxRenderer::allNotesOff)
    {
        releaseHeldNotes();
        return;
    }

    if (! juce::isPositiveAndBelow (message.m_port, (int) m_ports.size()) || message.m_size < 1)
        return;

    auto& port = m_ports[(size_t) message.m_port];
    const juce::MidiMessage midi (message.m_bytes.data(), message.m_size);

    if (midi.isNoteOn())
        port.m_heldNotes[(size_t) midi.getChannel() - 1].set ((size_t) midi.getNoteNumber());
    else if (midi.isNoteOff())
        port.m_heldNotes[(size_t) midi.getChannel() - 1].reset ((size_t) midi.getNoteNumber());

    if (auto* output = getOutput (port))
        output->sendMessageNow (midi);
}

void MBoxMidiSender::releaseHeldNotes()
{
    for (auto& port : m_ports)
    {
        for (int channel = 1; channel <= 16; ++channel)
        {
            auto& held = port.m_heldNotes[(size_t) channel - 1];

            if (held.none())
                continue;

            for (int note = 0; note < 128; ++note)
                if (held.test ((size_t) note) && port.m_output != nullptr)
                    port.m_output->sendMessageNow (juce::MidiMessage::noteOff (channel, note));

            held.reset();
        }
    }
}

juce::MidiOutput* MBoxMidiSender::getOutput (Port& port)
{
    if (port.m_output != nullptr)
        return port.m_output.get();

    const auto now = juce::Time::getMillisecondCounterHiRes();

    if (now - port.m_lastAttemptMs < reopenDelayMs)
        return nullptr;

    port.m_lastAttemptMs = now;
    const auto devices = juce::MidiOutput::getAvailableDevices();

    for (const auto& device : devices)
    {
        if (port.m_name.isEmpty() || device.name == port.m_name)
        {
            port.m_output = juce::MidiOutput::openDevice (device.identifier);
            break;
        }
    }

    if (port.m_output == nullptr)
        juce::Logger::writeToLog ("MBoxMidiSender: can't open the MIDI output "
                                  + (port.m_name.isEmpty() ? juce::String ("(the first one)") : port.m_name));

    return port.m_output.get();
}
