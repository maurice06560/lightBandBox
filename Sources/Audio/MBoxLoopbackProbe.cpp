#include "MBoxLoopbackProbe.h"

namespace
{
    // Above this, a peak-to-noise ratio is reported as this (a noiseless capture)
    constexpr double maxPeakToNoiseDb = 120.0;

    // A correlation peak below this fraction of the burst's energy (-80 dB) is silence
    constexpr double silenceRatio = 1.0e-4;

    std::vector<float> makeBurst()
    {
        juce::Random random (0x4d426f78);   // fixed seed: always the same burst
        std::vector<float> burst ((size_t) MBoxLoopback::burstLength);
        float peak = 0.0f;

        for (int i = 0; i < MBoxLoopback::burstLength; ++i)
        {
            const auto window = 0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * (float) i / (float) (MBoxLoopback::burstLength - 1));
            burst[(size_t) i] = (random.nextFloat() * 2.0f - 1.0f) * window;
            peak = juce::jmax (peak, std::abs (burst[(size_t) i]));
        }

        for (auto& sample : burst)
            sample *= MBoxLoopback::burstPeak / peak;

        return burst;
    }

    // The index of the largest magnitude
    int findPeak (const std::vector<double>& values)
    {
        int peak = 0;

        for (int i = 1; i < (int) values.size(); ++i)
            if (std::abs (values[(size_t) i]) > std::abs (values[(size_t) peak]))
                peak = i;

        return peak;
    }
}

//==============================================================================
// Detection
//==============================================================================
const std::vector<float>& MBoxLoopback::getBurst()
{
    static const std::vector<float> burst = makeBurst();
    return burst;
}

MBoxLoopback::Detection MBoxLoopback::findDelay (const float* capture, int captureSize, const float* burst, int burstSize,
                                                 int segmentSize, int repetitions)
{
    Detection detection;
    detection.m_repetitions = repetitions;
    const auto numLags = segmentSize - burstSize + 1;

    if (capture == nullptr || burst == nullptr || burstSize <= 0 || numLags <= 0 || repetitions <= 0
        || captureSize < repetitions * segmentSize)
        return detection;

    // The correlation of each period with the burst, and their average
    std::vector<double> average ((size_t) numLags, 0.0), correlation ((size_t) numLags);
    std::vector<int> repetitionPeaks;

    for (int repetition = 0; repetition < repetitions; ++repetition)
    {
        const auto* segment = capture + (size_t) repetition * (size_t) segmentSize;

        for (int lag = 0; lag < numLags; ++lag)
        {
            double sum = 0.0;

            for (int i = 0; i < burstSize; ++i)
                sum += (double) burst[i] * (double) segment[lag + i];

            correlation[(size_t) lag] = sum;
            average[(size_t) lag] += sum / repetitions;
        }

        repetitionPeaks.push_back (findPeak (correlation));
    }

    const auto peak = findPeak (average);
    const auto peakValue = std::abs (average[(size_t) peak]);

    double burstEnergy = 0.0;

    for (int i = 0; i < burstSize; ++i)
        burstEnergy += (double) burst[i] * (double) burst[i];

    if (peakValue <= burstEnergy * silenceRatio)
        return detection;

    // The noise floor: the correlation away from the peak (the burst's own sidelobes excluded)
    double sumOfSquares = 0.0;
    int count = 0;

    for (int lag = 0; lag < numLags; ++lag)
    {
        if (std::abs (lag - peak) > burstSize)
        {
            sumOfSquares += average[(size_t) lag] * average[(size_t) lag];
            ++count;
        }
    }

    const auto noise = count > 0 ? std::sqrt (sumOfSquares / count) : 0.0;
    detection.m_peakToNoiseDb = noise > 0.0 ? juce::jmin (maxPeakToNoiseDb, 20.0 * std::log10 (peakValue / noise)) : maxPeakToNoiseDb;
    detection.m_delaySamples = peak;

    for (const auto repetitionPeak : repetitionPeaks)
        if (std::abs (repetitionPeak - peak) <= 1)
            ++detection.m_repetitionsAgreeing;

    detection.m_found = detection.m_peakToNoiseDb >= minPeakToNoiseDb;
    return detection;
}

//==============================================================================
// The probe
//==============================================================================
MBoxLoopbackProbe::MBoxLoopbackProbe()
    : m_burst (MBoxLoopback::getBurst().data())
{
}

bool MBoxLoopbackProbe::start (int outputChannel, int inputChannel)
{
    if (m_state.load (std::memory_order_acquire) != idle)
        return false;

    if ((int) m_capture.size() != MBoxLoopback::captureLength)
        m_capture.assign ((size_t) MBoxLoopback::captureLength, 0.0f);
    else
        std::fill (m_capture.begin(), m_capture.end(), 0.0f);

    m_outputChannel.store (outputChannel, std::memory_order_relaxed);
    m_inputChannel.store (inputChannel, std::memory_order_relaxed);
    m_position.store (0, std::memory_order_relaxed);
    m_state.store (running, std::memory_order_release);
    return true;
}

void MBoxLoopbackProbe::cancel() noexcept
{
    m_state.store (idle, std::memory_order_release);
}

MBoxLoopback::Detection MBoxLoopbackProbe::analyse()
{
    if (! isCaptured())
        return {};

    const auto detection = MBoxLoopback::findDelay (m_capture.data(), (int) m_capture.size(), m_burst, MBoxLoopback::burstLength,
                                                    MBoxLoopback::period, MBoxLoopback::numRepetitions);
    m_state.store (idle, std::memory_order_release);
    return detection;
}

void MBoxLoopbackProbe::process (const float* const* inputs, int numInputs, float* const* outputs, int numOutputs,
                                 int numSamples) noexcept
{
    if (m_state.load (std::memory_order_acquire) != running || numSamples <= 0)
        return;

    const auto outputChannel = m_outputChannel.load (std::memory_order_relaxed);
    const auto inputChannel = m_inputChannel.load (std::memory_order_relaxed);
    const auto position = m_position.load (std::memory_order_relaxed);
    const auto count = juce::jlimit (0, numSamples, MBoxLoopback::captureLength - position);

    // Recorded first, in case a driver hands the same memory for input and output
    if (count > 0)
    {
        const auto* input = inputs != nullptr && juce::isPositiveAndBelow (inputChannel, numInputs) ? inputs[inputChannel] : nullptr;

        if (input != nullptr)
            std::copy (input, input + count, m_capture.data() + position);
    }

    if (auto* output = outputs != nullptr && juce::isPositiveAndBelow (outputChannel, numOutputs) ? outputs[outputChannel] : nullptr)
    {
        for (int i = 0; i < numSamples; ++i)
        {
            const auto played = position + i;
            const auto offset = played % MBoxLoopback::period;
            output[i] = played < MBoxLoopback::captureLength && offset < MBoxLoopback::burstLength ? m_burst[offset] : 0.0f;
        }
    }

    m_position.store (position + count, std::memory_order_relaxed);

    if (position + count >= MBoxLoopback::captureLength)
    {
        auto expected = (int) running;
        m_state.compare_exchange_strong (expected, (int) captured, std::memory_order_acq_rel);
    }
}
