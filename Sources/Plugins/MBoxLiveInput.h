#pragma once

#include "MBoxEffectChain.h"
#include "../Model/MBoxBank.h"

#include <array>
#include <atomic>
#include <mutex>
#include <optional>

//==============================================================================
// Processes one live mono input through the effect chain of its current bank slot.
//
// It holds one prepared chain per slot the playlist uses on this input, plus a "dry" chain
// (no plugins) for when no slot is selected. The chains aren't padded: each carries only its
// own latency, so the input is heard as early as the slot in use allows. (A member of an
// alignment group is the exception: padPlaylistPlayer pads all its chains to the longest, so
// its timing doesn't move with the slot.)
//
// Switching slots (process() called with a different slot):
// - The new chain's input fades in and the old chain's input fades out over 10 ms. When the
//   two chains' latencies (padding included) differ, the fade of the faster one starts later by the difference,
//   so the crossfade lines up at the output (the old chain keeps its full input a little
//   longer when the new one is slower; the new one starts later when it is faster). The input
//   is then heard with the new chain's latency: the timing moves by the difference, which is
//   acceptable for a live signal.
// - The old chain's output is not faded: it keeps running on silence until its latency and
//   tail have passed (the plugin's reported tail, at least 1 s, at most 10 s), so a reverb or
//   delay from the previous slot decays naturally instead of being cut. The tail is the one
//   the chain cached off the audio thread (MBoxEffectChain::getTailLengthSeconds).
// The first slot used after prepare() starts at full level, without a fade.
//
// Chains are only ever added, up to maxChains (every bank slot, plus the dry chain), in a
// fixed array whose count is an atomic: a rebuild can add a prepared, warmed-up chain while
// the audio thread runs process(), without a lock on the audio side.
//==============================================================================
class MBoxLiveInput
{
public:
    MBoxLiveInput();

    static constexpr int maxChains = numberOfBanks * numberOfSlotsPerBanks + 1;

    // Adds the chain for a slot (ignored when the slot already has one). Before prepare(), on a
    // live input not yet handed to the audio thread; or on a running one, with a chain already
    // prepared, unpadded (MBoxEffectChain::setCompensatedLatency (0)) and warmed up: the audio
    // thread can use it at once. Any thread but the audio thread.
    void addSlotChain (const MBoxSlotRef& slot, std::unique_ptr<MBoxEffectChain> chain);
    MBoxEffectChain* getSlotChain (const MBoxSlotRef& slot) const;
    std::vector<MBoxEffectChain*> getAllChains() const;
    // The bank slots' chains (the dry chain left out), in the order they were added
    std::vector<std::pair<MBoxSlotRef, MBoxEffectChain*>> getSlotChains() const;

    // The largest latency among the slot chains, in samples. Any thread.
    int getLatencySamples() const noexcept;
    // The whole delay of the chain process() uses for a slot (the dry chain's when the slot is
    // empty or has no chain here), in samples, padding included (MBoxEffectChain::
    // getTotalLatencySamples): what the input is delayed by with that slot. Any thread,
    // real-time safe.
    int getLatencySamples (const std::optional<MBoxSlotRef>& slot) const noexcept;

    // Takes any padding off every chain (each keeps only its own latency) and resets the
    // switching state. The chains must already be prepared. Off the audio thread. (An
    // alignment group's padding is set afterwards, by padPlaylistPlayer.)
    void prepare (double sampleRate, int maxBlockSize);
    // Warms up every chain (see MBoxEffectChain::warmUp). Off the audio thread. Returns false
    // when shouldCancel aborted it.
    bool warmUp (double seconds, const std::function<bool()>& shouldCancel = {});
    // Audio thread. Processes the mono signal in place with the chain of the given slot
    // (the dry chain when the slot is empty or has no chain here).
    void process (float* samples, int numFrames, const std::optional<MBoxSlotRef>& slot) noexcept;

    // Audio thread, while the input isn't heard (the transport stopped, not monitored): runs
    // the active chain and the chains still ringing out on silence, discarding their output,
    // so their plugins don't keep stale audio for the next play. The slot in use and the
    // switching state don't change.
    void processSilence (int numFrames) noexcept;

    // The longest MBoxEffectChain::getFlushFrames of the chains. Any thread, real-time safe.
    int getFlushFrames() const noexcept;

private:
    struct Entry
    {
        std::optional<MBoxSlotRef> m_slot;  // empty for the dry chain
        std::unique_ptr<MBoxEffectChain> m_chain;
        float m_inputGain { 0.0f };
        float m_targetInputGain { 0.0f };
        int m_tailRemaining { 0 };  // frames left to process after the input has faded out
        int m_holdFrames { 0 };     // frames before the input gain starts moving (latency alignment)
    };

    int findEntry (const std::optional<MBoxSlotRef>& slot) const noexcept;
    bool isSettled() const noexcept;
    int numEntries() const noexcept  { return m_numEntries.load (std::memory_order_acquire); }

    std::array<Entry, (size_t) maxChains> m_entries;  // m_entries[0] is the dry chain
    std::atomic<int> m_numEntries { 0 };              // written after the entry it publishes
    std::mutex m_addLock;                             // between the threads adding chains
    int m_active { -1 };
    double m_sampleRate { 44100.0 };
    int m_fadeFrames { 441 };
    juce::HeapBlock<float> m_input, m_output;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxLiveInput)
};
