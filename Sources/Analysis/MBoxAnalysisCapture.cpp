#include "MBoxAnalysisCapture.h"

//==============================================================================
// MBoxCaptureBuffer
//==============================================================================
void MBoxCaptureBuffer::prepare (int numChannels, int capacityFrames)
{
    m_numChannels = juce::jmax (1, numChannels);
    m_capacity = juce::jmax (maxBlockFrames * 4, capacityFrames);
    m_pcm.setTotalSize (m_capacity + 1);   // AbstractFifo holds one less than its size
    m_samples.assign ((size_t) m_numChannels, std::vector<float> ((size_t) m_capacity + 1, 0.0f));

    // Blocks are at least one device buffer long; 16 frames covers the smallest buffers
    const auto maxBlocks = m_capacity / 16 + 64;
    m_blocks.setTotalSize (maxBlocks + 1);
    m_blockQueue.assign ((size_t) maxBlocks + 1, {});
    m_droppedBlocks = 0;
    m_droppedSamples = 0;
    m_lostSomething = false;
}

bool MBoxCaptureBuffer::tryPush (const float* const* channels, int offset, int numFrames, const MBoxCaptureBlock& block) noexcept
{
    if (numFrames <= 0)
        return true;

    if (numFrames > maxBlockFrames || m_pcm.getFreeSpace() < numFrames || m_blocks.getFreeSpace() < 1)
    {
        m_droppedBlocks.fetch_add (1, std::memory_order_relaxed);
        m_droppedSamples.fetch_add ((std::uint64_t) numFrames, std::memory_order_relaxed);
        m_lostSomething = true;
        return false;
    }

    // The samples first, then the block that refers to them: the consumer sees a block only
    // once its samples are written
    {
        const auto scope = m_pcm.write (numFrames);

        for (int ch = 0; ch < m_numChannels; ++ch)
        {
            const auto* source = channels[ch] + offset;
            auto& destination = m_samples[(size_t) ch];

            if (scope.blockSize1 > 0)
                std::copy (source, source + scope.blockSize1, destination.begin() + scope.startIndex1);

            if (scope.blockSize2 > 0)
                std::copy (source + scope.blockSize1, source + scope.blockSize1 + scope.blockSize2, destination.begin() + scope.startIndex2);
        }
    }

    {
        const auto scope = m_blocks.write (1);
        auto& queued = m_blockQueue[(size_t) (scope.blockSize1 > 0 ? scope.startIndex1 : scope.startIndex2)];
        queued = block;
        queued.m_numFrames = numFrames;
        queued.m_discontinuity = block.m_discontinuity || m_lostSomething;
    }

    m_lostSomething = false;
    return true;
}

bool MBoxCaptureBuffer::tryPop (MBoxCaptureBlock& block, float* const* destination) noexcept
{
    if (m_blocks.getNumReady() < 1)
        return false;

    {
        const auto scope = m_blocks.read (1);
        block = m_blockQueue[(size_t) (scope.blockSize1 > 0 ? scope.startIndex1 : scope.startIndex2)];
    }

    const auto scope = m_pcm.read (block.m_numFrames);

    for (int ch = 0; ch < m_numChannels; ++ch)
    {
        const auto& source = m_samples[(size_t) ch];
        std::copy (source.begin() + scope.startIndex1, source.begin() + scope.startIndex1 + scope.blockSize1, destination[ch]);
        std::copy (source.begin() + scope.startIndex2, source.begin() + scope.startIndex2 + scope.blockSize2, destination[ch] + scope.blockSize1);
    }

    return true;
}

//==============================================================================
// MBoxAnalysisTap
//==============================================================================
MBoxAnalysisTap::MBoxAnalysisTap (const MBoxAnalysisTapConfiguration& configuration, int numChannels, std::int64_t latencyOffset,
                                  std::int64_t start, std::int64_t end, int capacityFrames)
    : m_configuration (configuration),
      m_numChannels (juce::jlimit (1, 2, numChannels)),
      m_latencyOffset (latencyOffset),
      m_start (start),
      m_end (end)
{
    m_buffer.prepare (m_numChannels, capacityFrames);
}

void MBoxAnalysisTap::capture (const float* const* channels, int numFrames, std::int64_t renderPosition, std::uint64_t absoluteSample,
                               std::uint32_t transportGeneration, int bank, int slot) noexcept
{
    // Only the part of the block inside the range: a boundary may fall inside a block
    const auto songStart = renderPosition - m_latencyOffset;
    const auto from = juce::jmax (m_start, songStart);
    const auto to = juce::jmin (m_end, songStart + numFrames);

    if (from >= to)
        return;

    const auto offset = (int) (from - songStart);
    MBoxCaptureBlock block;
    block.m_songSample = from;
    block.m_absoluteSample = absoluteSample + (std::uint64_t) offset;
    block.m_transportGeneration = transportGeneration;
    block.m_bank = bank;
    block.m_slot = slot;

    if (m_buffer.tryPush (channels, offset, (int) (to - from), block))
        m_captured.fetch_add ((std::uint64_t) (to - from), std::memory_order_relaxed);
}
