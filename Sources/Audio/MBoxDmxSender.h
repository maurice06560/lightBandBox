#pragma once

#include "MBoxRenderer.h"

#include <mutex>

//==============================================================================
// Where DMX universes go: Art-Net now; later the rack's own DMX controller (an MCU repeating
// the latest frame on its DMX512 port). Called on the DMX sender thread.
//==============================================================================
class MBoxDmxOutput
{
public:
    virtual ~MBoxDmxOutput() = default;

    // Sends one universe (1-based): dmxChannelsPerUniverse values
    virtual void send (int universe, const std::uint8_t* values) = 0;
};

//==============================================================================
// Art-Net 4 ArtDmx packets over UDP. Universe u goes to port-address u - 1 (net 0, subnet 0).
//==============================================================================
class MBoxArtNetOutput final : public MBoxDmxOutput
{
public:
    static constexpr int defaultPort = 6454;

    // address: a node's IP address, or a broadcast address (2.255.255.255, 255.255.255.255...)
    explicit MBoxArtNetOutput (const juce::String& address, int port = defaultPort);

    void send (int universe, const std::uint8_t* values) override;

    // The ArtDmx packet for a universe (1-based), for tests and other transports
    static juce::MemoryBlock makePacket (int universe, const std::uint8_t* values, std::uint8_t sequence);

private:
    juce::DatagramSocket m_socket { true };
    juce::String m_address;
    int m_port;
    std::uint8_t m_sequence { 0 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxArtNetOutput)
};

//==============================================================================
// Sends the lighting state to the DMX outputs dmxRefreshRate times per second, from a thread
// of its own: the audio thread only publishes frames (MBoxRenderer::takeDmxFrame()). The
// latest frame is sent again on every tick, as DMX receivers expect a steady refresh. It
// covers the universes the songs played so far drive (a song without DMX sends zeros).
//==============================================================================
class MBoxDmxSender final : private juce::Thread
{
public:
    // Starts the thread
    explicit MBoxDmxSender (MBoxRenderer& renderer);
    ~MBoxDmxSender() override;

    // Replaces the outputs. Message thread.
    void setOutputs (std::vector<std::unique_ptr<MBoxDmxOutput>> outputs);

    // The latest values of a universe (1-based), dmxChannelsPerUniverse of them; empty for an
    // invalid universe. Any thread.
    std::vector<std::uint8_t> getUniverse (int universe) const;

private:
    void run() override;

    MBoxRenderer& m_renderer;

    mutable std::mutex m_lock;                               // guards the members below
    std::vector<std::unique_ptr<MBoxDmxOutput>> m_outputs;
    MBoxRenderer::DmxFrame m_frame;                          // the latest one
    int m_universes { 0 };                                   // the most a song drove so far

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxDmxSender)
};
