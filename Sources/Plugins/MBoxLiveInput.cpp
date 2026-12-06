#include "MBoxLiveInput.h"
#include "../Model/MBoxTypes.h"

namespace
{
    constexpr double minTailSeconds = 1.0;
}

//==============================================================================
MBoxLiveInput::MBoxLiveInput()
{
    m_entries[0].m_chain = std::make_unique<MBoxEffectChain> (1);
    m_numEntries = 1;
}

void MBoxLiveInput::addSlotChain (const MBoxSlotRef& slot, std::unique_ptr<MBoxEffectChain> chain)
{
    jassert (chain != nullptr && chain->getNumChannels() == 1);
    const std::scoped_lock lock (m_addLock);
    const auto count = numEntries();

    if (findEntry (slot) != 0 || count >= maxChains)
        return;

    // Filled in before the count publishes it
    auto& entry = m_entries[(size_t) count];
    entry.m_slot = slot;
    entry.m_chain = std::move (chain);
    entry.m_inputGain = entry.m_targetInputGain = 0.0f;
    entry.m_tailRemaining = 0;
    entry.m_holdFrames = 0;
    m_numEntries.store (count + 1, std::memory_order_release);
}

MBoxEffectChain* MBoxLiveInput::getSlotChain (const MBoxSlotRef& slot) const
{
    for (int i = 0, count = numEntries(); i < count; ++i)
        if (m_entries[(size_t) i].m_slot == slot)
            return m_entries[(size_t) i].m_chain.get();

    return nullptr;
}

std::vector<MBoxEffectChain*> MBoxLiveInput::getAllChains() const
{
    std::vector<MBoxEffectChain*> chains;

    for (int i = 0, count = numEntries(); i < count; ++i)
        chains.push_back (m_entries[(size_t) i].m_chain.get());

    return chains;
}

std::vector<std::pair<MBoxSlotRef, MBoxEffectChain*>> MBoxLiveInput::getSlotChains() const
{
    std::vector<std::pair<MBoxSlotRef, MBoxEffectChain*>> chains;

    for (int i = 1, count = numEntries(); i < count; ++i)
        if (const auto& entry = m_entries[(size_t) i]; entry.m_slot.has_value())
            chains.emplace_back (*entry.m_slot, entry.m_chain.get());

    return chains;
}

int MBoxLiveInput::getLatencySamples() const noexcept
{
    int latency = 0;

    for (int i = 0, count = numEntries(); i < count; ++i)
        latency = juce::jmax (latency, m_entries[(size_t) i].m_chain->getLatencySamples());

    return latency;
}

int MBoxLiveInput::getLatencySamples (const std::optional<MBoxSlotRef>& slot) const noexcept
{
    return m_entries[(size_t) findEntry (slot)].m_chain->getTotalLatencySamples();
}

void MBoxLiveInput::prepare (double sampleRate, int maxBlockSize)
{
    m_sampleRate = sampleRate;
    m_fadeFrames = juce::jmax (1, (int) (transportFadeSeconds * sampleRate));
    m_input.allocate ((size_t) maxBlockSize, true);
    m_output.allocate ((size_t) maxBlockSize, true);
    m_active = -1;

    for (int i = 0, count = numEntries(); i < count; ++i)
    {
        auto& entry = m_entries[(size_t) i];
        entry.m_chain->setCompensatedLatency (0);
        entry.m_inputGain = entry.m_targetInputGain = 0.0f;
        entry.m_tailRemaining = 0;
        entry.m_holdFrames = 0;
    }
}

bool MBoxLiveInput::warmUp (double seconds, const std::function<bool()>& shouldCancel)
{
    for (int i = 0, count = numEntries(); i < count; ++i)
        if (! m_entries[(size_t) i].m_chain->warmUp (seconds, shouldCancel))
            return false;

    return true;
}

int MBoxLiveInput::getFlushFrames() const noexcept
{
    int frames = 0;

    for (int i = 0, count = numEntries(); i < count; ++i)
        frames = juce::jmax (frames, m_entries[(size_t) i].m_chain->getFlushFrames());

    return frames;
}

int MBoxLiveInput::findEntry (const std::optional<MBoxSlotRef>& slot) const noexcept
{
    if (slot.has_value())
        for (int i = 1, count = numEntries(); i < count; ++i)
            if (m_entries[(size_t) i].m_slot == slot)
                return i;

    return 0;
}

//==============================================================================
// Audio thread
//==============================================================================
void MBoxLiveInput::process (float* samples, int numFrames, const std::optional<MBoxSlotRef>& slot) noexcept
{
    const auto wanted = findEntry (slot);

    if (wanted != m_active)
    {
        auto& next = m_entries[(size_t) wanted];
        next.m_holdFrames = 0;

        if (m_active < 0)
        {
            next.m_inputGain = 1.0f;  // first use: no fade
        }
        else
        {
            // The chains aren't padded (but in an alignment group): the faster one's fade waits
            // for the slower one's, so the crossfade lines up at the output
            auto& previous = m_entries[(size_t) m_active];
            const auto previousLatency = previous.m_chain->getTotalLatencySamples();
            const auto difference = next.m_chain->getTotalLatencySamples() - previousLatency;
            previous.m_holdFrames = juce::jmax (0, difference);
            next.m_holdFrames = juce::jmax (0, -difference);
            previous.m_targetInputGain = 0.0f;
            const auto tail = juce::jmax (minTailSeconds, previous.m_chain->getTailLengthSeconds());
            previous.m_tailRemaining = previous.m_holdFrames + m_fadeFrames + previousLatency + (int) (tail * m_sampleRate);
        }

        next.m_targetInputGain = 1.0f;
        next.m_tailRemaining = 0;
        m_active = wanted;
    }

    // Fast path, valid when only the active chain runs (no other one ringing out) and its input
    // gain is settled at 1 (no hold, no fade): the slow path below would multiply the input by
    // exactly 1, process it and add it to silence. The chain processes the samples in place
    // instead (and a chain that leaves them untouched isn't even called). The only difference:
    // a -0 sample coming out of the chain stays -0, where adding it to silence made it +0.
    if (isSettled())
    {
        auto& entry = m_entries[(size_t) m_active];

        if (! entry.m_chain->isPassThrough())
        {
            float* channels[] = { samples };
            entry.m_chain->process (channels, numFrames);
        }

        return;
    }

    // Crossfading (a switch, a hold, a fade, tails ringing out): each running chain gets the
    // input at its fading gain, and their outputs are summed
    juce::FloatVectorOperations::clear (m_output.get(), numFrames);
    const auto step = 1.0f / (float) m_fadeFrames;

    for (int index = 0, count = numEntries(); index < count; ++index)
    {
        auto& entry = m_entries[(size_t) index];
        const bool isActive = index == m_active;

        if (! isActive && entry.m_tailRemaining <= 0)
            continue;

        // Input with its fade ramp
        auto gain = entry.m_inputGain;

        for (int i = 0; i < numFrames; ++i)
        {
            if (entry.m_holdFrames > 0)
                --entry.m_holdFrames;
            else
                gain = entry.m_targetInputGain > gain ? juce::jmin (entry.m_targetInputGain, gain + step)
                                                      : juce::jmax (entry.m_targetInputGain, gain - step);

            m_input[i] = samples[i] * gain;
        }

        entry.m_inputGain = gain;

        float* channels[] = { m_input.get() };
        entry.m_chain->process (channels, numFrames);
        juce::FloatVectorOperations::add (m_output.get(), m_input.get(), numFrames);

        if (! isActive)
            entry.m_tailRemaining -= numFrames;
    }

    juce::FloatVectorOperations::copy (samples, m_output.get(), numFrames);
}

// Audio thread: whether only the active chain runs, at a settled input gain of 1
bool MBoxLiveInput::isSettled() const noexcept
{
    if (m_active < 0)
        return false;

    const auto& active = m_entries[(size_t) m_active];

    if (active.m_holdFrames > 0 || ! juce::exactlyEqual (active.m_inputGain, 1.0f)
        || ! juce::exactlyEqual (active.m_targetInputGain, 1.0f))
        return false;

    for (int index = 0, count = numEntries(); index < count; ++index)
        if (index != m_active && m_entries[(size_t) index].m_tailRemaining > 0)
            return false;

    return true;
}

void MBoxLiveInput::processSilence (int numFrames) noexcept
{
    for (int index = 0, count = numEntries(); index < count; ++index)
    {
        auto& entry = m_entries[(size_t) index];
        const bool isActive = index == m_active;

        if (! isActive && entry.m_tailRemaining <= 0)
            continue;

        // A chain leaving the audio untouched holds nothing: it would only output silence
        if (! entry.m_chain->isPassThrough())
        {
            juce::FloatVectorOperations::clear (m_input.get(), numFrames);
            float* channels[] = { m_input.get() };
            entry.m_chain->process (channels, numFrames);
        }

        if (! isActive)
            entry.m_tailRemaining -= numFrames;
    }
}
