#pragma once

#include "MBoxRenderer.h"

#include <juce_audio_devices/juce_audio_devices.h>

#include <bitset>
#include <mutex>

//==============================================================================
// Sends the MIDI tracks' messages to the MIDI output devices, from a thread of its own: the
// audio thread only queues them (MBoxRenderer::drainMidi()), so no device call happens in the
// audio callback. The queue is checked every millisecond, so a message leaves at most about
// 1 ms (plus the audio buffer) after its frame is heard; the device and its USB link add
// their own latency.
//
// Ports: a MIDI track names its device; getPortIndex() gives that name a port index, which
// the runtime tracks carry. Devices open on first use, and again every 2 s while they fail
// (unplugged). The held notes of each port are tracked, so allNotesOff sends a note off for
// each of them.
//==============================================================================
class MBoxMidiSender final : private juce::Thread
{
public:
    // Starts the thread
    explicit MBoxMidiSender (MBoxRenderer& renderer);
    ~MBoxMidiSender() override;

    // The port index of a device name; empty means the first MIDI output found. Indices are
    // never reused. Any thread but the audio thread (the loader threads call it).
    int getPortIndex (const juce::String& deviceName);

    // The names of the MIDI output devices connected now
    static juce::StringArray getAvailableOutputNames();

private:
    struct Port
    {
        juce::String m_name;
        std::unique_ptr<juce::MidiOutput> m_output;
        double m_lastAttemptMs { -1.0e9 };
        std::array<std::bitset<128>, 16> m_heldNotes;
    };

    void run() override;
    void send (const MBoxRenderer::MidiOut& message);
    void releaseHeldNotes();
    juce::MidiOutput* getOutput (Port& port);

    MBoxRenderer& m_renderer;

    std::mutex m_namesLock;
    juce::StringArray m_names;   // by port index, guarded by m_namesLock
    std::vector<Port> m_ports;   // the thread's own, following m_names

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxMidiSender)
};
