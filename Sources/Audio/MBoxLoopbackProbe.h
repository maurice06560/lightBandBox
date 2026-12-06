#pragma once

#include "MBoxRealtime.h"

#include <juce_core/juce_core.h>

#include <atomic>
#include <vector>

//==============================================================================
// Loopback latency measurement. Driver-reported latencies are often wrong, so the real round
// trip is measured: the user patches an output to an input with a cable, the engine plays a
// known burst on that output a few times and records the input, and the delay between the two
// is found by cross-correlation, averaged over the repetitions.
//
// The burst is pseudo-random noise under a Hann window (sharp correlation peak, robust to
// noise and to a polarity inversion), peaking at about -12 dBFS. One burst starts every
// period samples; the delay must be shorter than period - burstLength (about 244 ms at
// 44100 Hz), far above any real round trip.
//==============================================================================
namespace MBoxLoopback
{
    constexpr int burstLength = 256;
    constexpr int numRepetitions = 4;
    constexpr int period = 11025;                         // 250 ms at 44100 Hz
    constexpr int captureLength = numRepetitions * period; // 1 s at 44100 Hz
    constexpr float burstPeak = 0.25f;                    // -12 dBFS
    constexpr double minPeakToNoiseDb = 20.0;             // below this the result is refused

    // The burst: burstLength samples, always the same
    const std::vector<float>& getBurst();

    struct Detection
    {
        bool m_found { false };          // a clear peak (peak-to-noise of at least minPeakToNoiseDb)
        int m_delaySamples { 0 };        // where the burst is in the capture, minus where it was played
        double m_peakToNoiseDb { 0.0 };  // the averaged correlation's peak over its RMS elsewhere
        int m_repetitionsAgreeing { 0 }; // repetitions whose own peak is within 1 sample of m_delaySamples
        int m_repetitions { 0 };
    };

    // Finds the delay of a signal that played burst at the start of each of `repetitions`
    // segments of segmentSize samples, in capture (repetitions * segmentSize samples at least).
    // Correlates each segment with the burst for every delay from 0 to segmentSize - burstSize,
    // averages the correlations, and takes the largest magnitude. Not found when the capture is
    // silent or the peak doesn't stand clearly above the noise. Any thread; allocates.
    Detection findDelay (const float* capture, int captureSize, const float* burst, int burstSize,
                         int segmentSize, int repetitions);
}

//==============================================================================
// The audio-thread half of a loopback measurement, called by the engine after the renderer
// for every device block. Message thread: start(), then poll isCaptured() and analyse(), or
// cancel(). Audio thread: process(). They hand over through one atomic state; the capture
// buffer is allocated by the first start() and never freed or reallocated before the probe is
// destroyed, so a block still running when a measurement is cancelled writes valid memory.
//==============================================================================
class MBoxLoopbackProbe final
{
public:
    MBoxLoopbackProbe();

    // Message thread. Arms a measurement from an output channel to an input channel (0-based
    // device channels). Fails (false) when one already runs or is waiting to be analysed.
    bool start (int outputChannel, int inputChannel);

    // Message thread. Abandons the measurement in progress, if any.
    void cancel() noexcept;

    bool isRunning() const noexcept   { return m_state.load (std::memory_order_acquire) == running; }
    bool isCaptured() const noexcept  { return m_state.load (std::memory_order_acquire) == captured; }
    // Running or captured: a measurement holds the probe
    bool isBusy() const noexcept      { return m_state.load (std::memory_order_acquire) != idle; }

    // Message thread, once isCaptured(): finds the delay and frees the probe for another
    // measurement. Not found when nothing was captured.
    MBoxLoopback::Detection analyse();

    // Audio thread. While running: replaces the output channel's block with the burst train
    // (silence between the bursts) and records the input channel's block. Channels the device
    // doesn't have, or that are inactive (null), are skipped: the capture then stays silent.
    // Never allocates, locks or logs.
    void process (const float* const* inputs, int numInputs, float* const* outputs, int numOutputs,
                  int numSamples) noexcept MBOX_NONBLOCKING;

private:
    enum State { idle, running, captured };

    const float* m_burst { nullptr };      // getBurst(), fetched off the audio thread
    std::vector<float> m_capture;          // captureLength samples, allocated once
    std::atomic<int> m_state { idle };
    std::atomic<int> m_outputChannel { 0 }, m_inputChannel { 0 };
    std::atomic<int> m_position { 0 };     // samples played and recorded so far

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxLoopbackProbe)
};
