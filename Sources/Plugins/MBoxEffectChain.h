#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

//==============================================================================
// A runtime chain of hosted plugins processing 1 (mono) or 2 (stereo) channels in place.
//
// - Each plugin is given the chain's channel count when it supports it. Otherwise a mono
//   signal is duplicated into a stereo plugin and its output averaged back to mono (and a
//   stereo signal is averaged into a mono plugin and copied to both sides).
// - The chain can be padded with a delay (setCompensatedLatency): the playlist pads every
//   recorded track's inserts to its read-ahead, so recorded material read early lands on the
//   transport position (a live input's chains aren't padded, except within an alignment group).
//   A chain without plugins padded this way is a plain delay (the renderer's master alignment
//   delays).
// - A bypassed plugin calls processBlockBypassed, which keeps its latency, so bypassing
//   never shifts timing.
// - It listens to its plugins: a plugin reporting a new latency (a look-ahead or oversampling
//   setting, a preset) is noticed by takeLatencyChange(), so the owner can rebuild the padding.
//
// Life cycle: create and add plugins on the message thread, then prepare(),
// setCompensatedLatency() and warmUp() off the audio thread, then process() on one rendering
// thread only: the audio thread, or (a recorded track's inserts while pre-rendering) the
// pre-render worker that owns the track. An empty chain is valid (it only applies the compensation delay). It may be
// destroyed on any thread but the audio thread: off the message thread, its plugins are
// deleted later on the message thread.
//==============================================================================
class MBoxEffectChain : private juce::AudioProcessorListener
{
public:
    explicit MBoxEffectChain (int numChannels);
    ~MBoxEffectChain() override;

    int getNumChannels() const noexcept  { return m_numChannels; }

    void addPlugin (std::unique_ptr<juce::AudioPluginInstance> plugin, bool bypassed);
    int getNumPlugins() const noexcept  { return (int) m_plugins.size(); }
    juce::AudioPluginInstance* getPlugin (int index) const noexcept;

    // Can be called from any thread; takes effect on the next block
    void setBypassed (int index, bool bypassed) noexcept;

    // Chooses each plugin's channel layout, then calls prepareToPlay. maxBlockSize is the
    // largest block process() will ever be given. Also caches the tail length.
    void prepare (double sampleRate, int maxBlockSize);

    // The plugins' total latency in samples, as they report it now. Any thread (a plain read
    // of each plugin's value, real-time safe).
    int getLatencySamples() const noexcept;

    // The longest tail of the plugins in seconds (capped at 10 s), as cached by prepare() or
    // updateTailLength(). Any thread, real-time safe: it doesn't call into the plugins.
    double getTailLengthSeconds() const noexcept  { return m_tailSeconds.load (std::memory_order_relaxed); }
    // Asks the plugins for their tail length again and caches it. Off the audio thread: AU and
    // VST3 tail queries aren't guaranteed real-time safe.
    void updateTailLength();

    // How long the chain must run on silence to empty its plugins' state: its latency plus its
    // tail (at least 1 s when it has plugins: many report no tail but hold some). 0 for an
    // empty chain. Any thread, real-time safe.
    int getFlushFrames() const noexcept;

    // The chain's whole delay in samples: its plugins' latency as they report it now plus the
    // compensation delay (setCompensatedLatency). Any thread, real-time safe; the delay only
    // changes off the audio thread, before the chain is handed to it.
    int getTotalLatencySamples() const noexcept  { return getLatencySamples() + m_delayLength; }

    // Adds a delay so the chain's total latency is totalLatency (none when its plugins already
    // reach it: 0 takes any padding off). Call after prepare(), off the audio thread.
    void setCompensatedLatency (int totalLatency);
    // Audio thread: empties the compensation delay, whose audio is stale after the playhead
    // jumped (a start, a new song). The plugins' own state is left as it is (the renderer
    // flushes it by running the chain on silence after a stop, and discards a recorded chain's
    // output while it primes it after a jump).
    void clearDelay() noexcept;

    // Message thread: whether a plugin has reported a latency other than the one the chain was
    // padded with (at prepare() or setCompensatedLatency()) since the last call. Each change
    // is reported once. Also refreshes the cached tail length when a plugin reported a change.
    // Cheap when nothing changed (an atomic flag set by the plugins' change callbacks).
    bool takeLatencyChange();
    // The plugins' latency the padding was last made for (at prepare() or setCompensatedLatency())
    int getPaddedLatencySamples() const noexcept  { return m_paddedLatency; }

    // Processes a few seconds of silence, so plugins that initialise lazily (loading impulse
    // responses or models, allocating on first use) do it now rather than on first use live.
    // Off the audio thread. shouldCancel (when set) is checked every few blocks: returns false
    // when it aborted the warm-up, true otherwise.
    bool warmUp (double seconds, const std::function<bool()>& shouldCancel = {});

    // Audio thread only. numFrames must not exceed the prepared maxBlockSize.
    void process (float* const* channels, int numFrames) noexcept;

    // Whether process() leaves the audio untouched: no plugin and no compensation delay. A caller
    // may then skip it (and any copy made for it). Any thread; it only changes off the audio
    // thread, before the chain is handed to it (addPlugin, setCompensatedLatency).
    bool isPassThrough() const noexcept  { return m_plugins.empty() && m_delayLength == 0; }

private:
    struct Plugin
    {
        std::unique_ptr<juce::AudioPluginInstance> m_instance;
        std::atomic<bool> m_bypassed { false };
        int m_numInputs { 0 };
        int m_numOutputs { 0 };
    };

    void choosePluginLayout (Plugin& plugin);
    void processPlugin (Plugin& plugin, float* const* channels, int numFrames) noexcept;
    void applyDelay (float* const* channels, int numFrames) noexcept;

    // AudioProcessorListener: called on any thread, possibly the audio thread. Only sets a flag.
    void audioProcessorParameterChanged (juce::AudioProcessor*, int, float) override  {}
    void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails& details) override;

    const int m_numChannels;
    std::vector<std::unique_ptr<Plugin>> m_plugins;
    juce::AudioBuffer<float> m_scratch;
    juce::MidiBuffer m_midi;
    int m_maxBlockSize { 0 };
    double m_sampleRate { 44100.0 };

    std::atomic<double> m_tailSeconds { 0.0 };
    std::atomic<bool> m_pluginsChanged { false };   // set by the plugins' change callbacks
    int m_paddedLatency { 0 };                      // the plugins' latency the padding was made for

    // Compensation delay: a ring buffer per channel holding exactly m_delayLength samples, and
    // room for m_delayLength samples (a block longer than the delay keeps its end there)
    juce::AudioBuffer<float> m_delay;
    juce::HeapBlock<float> m_delayTail;
    int m_delayLength { 0 };
    int m_delayPosition { 0 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxEffectChain)
};
