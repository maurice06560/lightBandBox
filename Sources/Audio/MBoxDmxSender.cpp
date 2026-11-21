#include "MBoxDmxSender.h"

//==============================================================================
// Art-Net
//==============================================================================
MBoxArtNetOutput::MBoxArtNetOutput (const juce::String& address, int port)
    : m_address (address), m_port (port)
{
}

juce::MemoryBlock MBoxArtNetOutput::makePacket (int universe, const std::uint8_t* values, std::uint8_t sequence)
{
    // ArtDmx: ID, OpCode (little-endian), protocol version 14 (big-endian), sequence,
    // physical, port-address (SubUni then Net), length (big-endian), data
    const auto portAddress = juce::jlimit (0, 0x7fff, universe - 1);
    const std::uint8_t header[] { 'A', 'r', 't', '-', 'N', 'e', 't', 0,
                                  0x00, 0x50,
                                  0, 14,
                                  sequence,
                                  0,
                                  (std::uint8_t) (portAddress & 0xff), (std::uint8_t) (portAddress >> 8),
                                  (std::uint8_t) (dmxChannelsPerUniverse >> 8), (std::uint8_t) (dmxChannelsPerUniverse & 0xff) };

    juce::MemoryBlock packet (header, sizeof (header));
    packet.append (values, dmxChannelsPerUniverse);
    return packet;
}

void MBoxArtNetOutput::send (int universe, const std::uint8_t* values)
{
    // Sequence 0 disables reordering on the nodes: count 1 to 255
    m_sequence = (std::uint8_t) (m_sequence == 255 ? 1 : m_sequence + 1);
    const auto packet = makePacket (universe, values, m_sequence);
    m_socket.write (m_address, m_port, packet.getData(), (int) packet.getSize());
}

//==============================================================================
// Sender
//==============================================================================
MBoxDmxSender::MBoxDmxSender (MBoxRenderer& renderer)
    : juce::Thread ("MBox DMX sender"), m_renderer (renderer)
{
    startThread (juce::Thread::Priority::normal);
}

MBoxDmxSender::~MBoxDmxSender()
{
    stopThread (2000);
}

void MBoxDmxSender::setOutputs (std::vector<std::unique_ptr<MBoxDmxOutput>> outputs)
{
    // The old outputs are destroyed outside the lock
    const std::scoped_lock lock (m_lock);
    std::swap (m_outputs, outputs);
}

std::vector<std::uint8_t> MBoxDmxSender::getUniverse (int universe) const
{
    if (universe < 1 || universe > maxDmxUniverses)
        return {};

    const std::scoped_lock lock (m_lock);
    const auto* start = m_frame.m_values.data() + (universe - 1) * dmxChannelsPerUniverse;
    return { start, start + dmxChannelsPerUniverse };
}

void MBoxDmxSender::run()
{
    const auto intervalMs = 1000.0 / dmxRefreshRate;
    auto nextTime = juce::Time::getMillisecondCounterHiRes();
    MBoxRenderer::DmxFrame frame;

    while (! threadShouldExit())
    {
        const auto fresh = m_renderer.takeDmxFrame (frame);

        {
            const std::scoped_lock lock (m_lock);

            if (fresh)
            {
                m_frame = frame;
                m_universes = juce::jmax (m_universes, frame.m_universes);
            }

            for (auto& output : m_outputs)
                for (int universe = 1; universe <= m_universes; ++universe)
                    output->send (universe, m_frame.m_values.data() + (universe - 1) * dmxChannelsPerUniverse);
        }

        nextTime += intervalMs;
        const auto waitMs = nextTime - juce::Time::getMillisecondCounterHiRes();

        if (waitMs > 0)
            wait ((int) std::ceil (waitMs));
        else
            nextTime = juce::Time::getMillisecondCounterHiRes();  // fell behind: don't try to catch up
    }
}
