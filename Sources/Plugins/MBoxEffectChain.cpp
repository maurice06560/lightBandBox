#include "MBoxEffectChain.h"

#include <algorithm>
#include <cstring>

namespace
{
    constexpr double maxTailSeconds = 10.0;
    constexpr double minFlushSeconds = 1.0;  // plugins often report no tail, yet hold some state
    constexpr int warmUpBlocksPerCancelCheck = 8;
}

//==============================================================================
MBoxEffectChain::MBoxEffectChain (int numChannels)
    : m_numChannels (juce::jlimit (1, 2, numChannels))
{
}

MBoxEffectChain::~MBoxEffectChain()
{
    for (auto& plugin : m_plugins)
        plugin->m_instance->removeListener (this);

    // A plugin deleted on another thread can deadlock: JUCE's AU instance holds its lock while
    // it waits for the message thread to dispose of the AU, and the message thread may be in
    // that AU's parameter callback, waiting for the same lock. So a chain dropped by the loader
    // (a cancelled or failed build) has its plugins deleted on the message thread, later.
    auto* messageManager = juce::MessageManager::getInstanceWithoutCreating();

    if (! m_plugins.empty() && messageManager != nullptr && ! messageManager->isThisTheMessageThread())
    {
        auto plugins = std::make_shared<std::vector<std::unique_ptr<Plugin>>> (std::move (m_plugins));

        if (juce::MessageManager::callAsync ([plugins]
                                             {
                                                 for (auto& plugin : *plugins)
                                                     plugin->m_instance->releaseResources();

                                                 plugins->clear();
                                             }))
            return;

        m_plugins = std::move (*plugins);  // no message loop any more: delete them here
    }

    for (auto& plugin : m_plugins)
        plugin->m_instance->releaseResources();
}

void MBoxEffectChain::addPlugin (std::unique_ptr<juce::AudioPluginInstance> instance, bool bypassed)
{
    auto plugin = std::make_unique<Plugin>();
    plugin->m_instance = std::move (instance);
    plugin->m_bypassed = bypassed;
    plugin->m_instance->addListener (this);
    m_plugins.push_back (std::move (plugin));
}

juce::AudioPluginInstance* MBoxEffectChain::getPlugin (int index) const noexcept
{
    return juce::isPositiveAndBelow (index, (int) m_plugins.size()) ? m_plugins[(size_t) index]->m_instance.get() : nullptr;
}

void MBoxEffectChain::setBypassed (int index, bool bypassed) noexcept
{
    if (juce::isPositiveAndBelow (index, (int) m_plugins.size()))
        m_plugins[(size_t) index]->m_bypassed = bypassed;
}

//==============================================================================
// Layout choice: the chain's channel count when supported, then mono in / stereo out (common
// for amp simulators), then stereo. Only the main buses change; side-chains stay as they are.
//==============================================================================
void MBoxEffectChain::choosePluginLayout (Plugin& plugin)
{
    auto& instance = *plugin.m_instance;
    const auto mono = juce::AudioChannelSet::mono();
    const auto stereo = juce::AudioChannelSet::stereo();

    std::vector<std::pair<juce::AudioChannelSet, juce::AudioChannelSet>> candidates;

    if (m_numChannels == 1)
        candidates = { { mono, mono }, { mono, stereo }, { stereo, stereo } };
    else
        candidates = { { stereo, stereo }, { mono, stereo }, { mono, mono } };

    for (const auto& [input, output] : candidates)
    {
        auto layout = instance.getBusesLayout();

        if (layout.inputBuses.isEmpty() || layout.outputBuses.isEmpty())
            break;

        layout.inputBuses.getReference (0) = input;
        layout.outputBuses.getReference (0) = output;

        if (instance.checkBusesLayoutSupported (layout) && instance.setBusesLayout (layout))
            break;
    }

    plugin.m_numInputs = instance.getTotalNumInputChannels();
    plugin.m_numOutputs = instance.getTotalNumOutputChannels();
}

void MBoxEffectChain::prepare (double sampleRate, int maxBlockSize)
{
    m_maxBlockSize = maxBlockSize;
    m_sampleRate = sampleRate;
    int maxPluginChannels = m_numChannels;

    for (auto& plugin : m_plugins)
    {
        choosePluginLayout (*plugin);
        plugin->m_instance->setRateAndBufferSizeDetails (sampleRate, maxBlockSize);
        plugin->m_instance->prepareToPlay (sampleRate, maxBlockSize);
        maxPluginChannels = juce::jmax (maxPluginChannels, plugin->m_numInputs, plugin->m_numOutputs);
    }

    m_scratch.setSize (maxPluginChannels, maxBlockSize);
    m_midi.ensureSize (256);
    m_paddedLatency = getLatencySamples();
    updateTailLength();
}

int MBoxEffectChain::getLatencySamples() const noexcept
{
    int latency = 0;

    for (const auto& plugin : m_plugins)
        latency += plugin->m_instance->getLatencySamples();

    return latency;
}

void MBoxEffectChain::updateTailLength()
{
    double tail = 0.0;

    for (const auto& plugin : m_plugins)
        tail = juce::jmax (tail, plugin->m_instance->getTailLengthSeconds());

    m_tailSeconds.store (juce::jlimit (0.0, maxTailSeconds, tail), std::memory_order_relaxed);
}

int MBoxEffectChain::getFlushFrames() const noexcept
{
    if (m_plugins.empty())
        return 0;

    const auto tail = juce::jmax (minFlushSeconds, getTailLengthSeconds());
    return getLatencySamples() + (int) std::ceil (tail * m_sampleRate);
}

//==============================================================================
// Latency changes: the callback (any thread) only raises a flag; the message thread compares
//==============================================================================
void MBoxEffectChain::audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails&)
{
    // Any change: a preset or state change can also change the tail
    m_pluginsChanged.store (true, std::memory_order_release);
}

bool MBoxEffectChain::takeLatencyChange()
{
    if (! m_pluginsChanged.exchange (false, std::memory_order_acquire))
        return false;

    updateTailLength();
    const auto latency = getLatencySamples();

    if (latency == m_paddedLatency)
        return false;

    m_paddedLatency = latency;  // reported once
    return true;
}

void MBoxEffectChain::setCompensatedLatency (int totalLatency)
{
    m_paddedLatency = getLatencySamples();
    m_delayLength = juce::jmax (0, totalLatency - m_paddedLatency);
    m_delayPosition = 0;
    m_delay.setSize (m_numChannels, juce::jmax (1, m_delayLength));
    m_delay.clear();
    m_delayTail.allocate ((size_t) juce::jmax (1, m_delayLength), true);
}

void MBoxEffectChain::clearDelay() noexcept
{
    m_delay.clear();
    m_delayPosition = 0;
}

bool MBoxEffectChain::warmUp (double seconds, const std::function<bool()>& shouldCancel)
{
    if (m_plugins.empty() || m_maxBlockSize <= 0)
        return ! (shouldCancel && shouldCancel());

    // Tails decaying on silence would reach denormals, which are slow on x86
    const juce::ScopedNoDenormals noDenormals;

    juce::AudioBuffer<float> silence (m_numChannels, m_maxBlockSize);
    const auto sampleRate = m_plugins.front()->m_instance->getSampleRate();
    const auto numBlocks = (int) std::ceil (seconds * sampleRate / m_maxBlockSize);
    bool completed = true;

    for (int i = 0; i < numBlocks; ++i)
    {
        if (i % warmUpBlocksPerCancelCheck == 0 && shouldCancel && shouldCancel())
        {
            completed = false;
            break;
        }

        silence.clear();
        process (silence.getArrayOfWritePointers(), m_maxBlockSize);
    }

    // Leave the compensation delay empty for the first real block
    m_delay.clear();
    m_delayPosition = 0;
    return completed;
}

//==============================================================================
// Audio thread
//==============================================================================
void MBoxEffectChain::process (float* const* channels, int numFrames) noexcept
{
    jassert (numFrames <= m_maxBlockSize || m_plugins.empty());

    for (auto& plugin : m_plugins)
        processPlugin (*plugin, channels, numFrames);

    if (m_delayLength > 0)
        applyDelay (channels, numFrames);
}

void MBoxEffectChain::processPlugin (Plugin& plugin, float* const* channels, int numFrames) noexcept
{
    const auto numInputs = plugin.m_numInputs;
    const auto numOutputs = plugin.m_numOutputs;
    auto& instance = *plugin.m_instance;
    const auto bypassed = plugin.m_bypassed.load (std::memory_order_relaxed);
    m_midi.clear();

    // Fast path, valid when the plugin's layout is the chain's (the common case): it processes
    // the chain's channels in place, as they are; the slow path below would only copy them in
    // and out unchanged.
    if (numInputs == m_numChannels && numOutputs == m_numChannels)
    {
        juce::AudioBuffer<float> buffer (channels, m_numChannels, numFrames);

        if (bypassed)
            instance.processBlockBypassed (buffer, m_midi);
        else
            instance.processBlock (buffer, m_midi);

        return;
    }

    // Any layout: through the scratch buffer, adapting the channels in and out
    juce::AudioBuffer<float> buffer (m_scratch.getArrayOfWritePointers(), m_scratch.getNumChannels(), numFrames);
    buffer.clear();

    // Chain channels -> plugin inputs
    if (m_numChannels == 2 && numInputs == 1)
    {
        buffer.copyFrom (0, 0, channels[0], numFrames, 0.5f);
        buffer.addFrom (0, 0, channels[1], numFrames, 0.5f);
    }
    else
    {
        for (int ch = 0; ch < numInputs; ++ch)
            buffer.copyFrom (ch, 0, channels[juce::jmin (ch, m_numChannels - 1)], numFrames);
    }

    if (bypassed)
        instance.processBlockBypassed (buffer, m_midi);
    else
        instance.processBlock (buffer, m_midi);

    // Plugin outputs -> chain channels
    if (numOutputs <= 0)
        return;

    if (m_numChannels == 1 && numOutputs >= 2)
    {
        juce::FloatVectorOperations::copyWithMultiply (channels[0], buffer.getReadPointer (0), 0.5f, numFrames);
        juce::FloatVectorOperations::addWithMultiply (channels[0], buffer.getReadPointer (1), 0.5f, numFrames);
    }
    else
    {
        for (int ch = 0; ch < m_numChannels; ++ch)
            juce::FloatVectorOperations::copy (channels[ch], buffer.getReadPointer (juce::jmin (ch, numOutputs - 1)), numFrames);
    }
}

// The compensation delay, in blocks. Sample by sample it would be: sample i swaps with the
// ring at (position + i) % length (it comes out as what was written length samples earlier, and
// goes in its place). The same in blocks:
// - a block up to a few times the delay swaps with the ring from the position on, in parts
//   that end where the ring wraps (two at most when the block isn't longer than the delay);
// - a longer block comes out as the whole ring (from the position on) followed by its own
//   start, and the ring keeps its last length samples, from the new position on (a fixed
//   number of copies, however short the delay).
void MBoxEffectChain::applyDelay (float* const* channels, int numFrames) noexcept
{
    constexpr int maxSwapParts = 4;
    const auto length = m_delayLength;
    const auto position = m_delayPosition;
    const auto newPosition = (int) (((std::int64_t) position + numFrames) % length);

    for (int ch = 0; ch < m_numChannels; ++ch)
    {
        auto* ring = m_delay.getWritePointer (ch);
        auto* samples = channels[ch];

        if (numFrames <= maxSwapParts * length)
        {
            for (int i = 0, at = position; i < numFrames;)
            {
                const auto count = juce::jmin (numFrames - i, length - at);
                std::swap_ranges (samples + i, samples + i + count, ring + at);
                i += count;
                at = at + count == length ? 0 : at + count;
            }

            continue;
        }

        auto* tail = m_delayTail.get();
        const auto toEnd = length - position;
        std::copy (samples + numFrames - length, samples + numFrames, tail);
        std::memmove (samples + length, samples, sizeof (float) * (size_t) (numFrames - length));
        std::copy (ring + position, ring + length, samples);
        std::copy (ring, ring + position, samples + toEnd);
        std::copy (tail, tail + length - newPosition, ring + newPosition);
        std::copy (tail + length - newPosition, tail + length, ring);
    }

    m_delayPosition = newPosition;
}
