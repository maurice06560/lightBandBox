#include "MBoxTuner.h"

#include <juce_audio_basics/juce_audio_basics.h>

#include <cmath>

namespace
{
    constexpr size_t medianLength = 5;
}

//==============================================================================
// Pitch detection
//==============================================================================
void MBoxPitchDetector::prepare (double sampleRate)
{
    m_inputRate = sampleRate;
    m_factor = juce::jmax (1, juce::roundToInt (sampleRate / 24000.0));
    m_rate = sampleRate / m_factor;
    m_phase = 0;

    m_tauMin = (int) std::floor (m_rate / maxFrequency);
    m_tauMax = (int) std::ceil (m_rate / minFrequency);
    m_window = juce::jmax (1024, m_tauMax);   // at least one period of the lowest note
    m_history.assign ((size_t) (m_window + m_tauMax), 0.0f);
    m_difference.assign ((size_t) m_tauMax + 2, 0.0f);
    m_rawDifference.assign ((size_t) m_tauMax + 2, 0.0f);
    m_filled = 0;

    // 4th-order Butterworth low-pass at 4 kHz (two biquads), against aliasing when decimating; it
    // also tames the high harmonics a fundamental search doesn't need.
    const auto k = std::tan (juce::MathConstants<double>::pi * 4000.0 / sampleRate);

    for (size_t stage = 0; stage < m_lowPass.size(); ++stage)
    {
        const auto q = stage == 0 ? 0.5411961001461970 : 1.3065629648763766;
        const auto norm = 1.0 / (1.0 + k / q + k * k);
        auto& f = m_lowPass[stage];
        f = {};
        f.m_b0 = k * k * norm;
        f.m_b1 = 2.0 * f.m_b0;
        f.m_b2 = f.m_b0;
        f.m_a1 = 2.0 * (k * k - 1.0) * norm;
        f.m_a2 = (1.0 - k / q + k * k) * norm;
    }
}

//==============================================================================
void MBoxPitchDetector::push (const float* samples, int numSamples)
{
    if (m_history.empty())
        return;

    // Decimate into a scratch run, then slide the history along by that much
    m_decimated.clear();

    for (int i = 0; i < numSamples; ++i)
    {
        const auto y = m_lowPass[1].process (m_lowPass[0].process (samples[i]));

        if (++m_phase >= m_factor)
        {
            m_phase = 0;
            m_decimated.push_back (y);
        }
    }

    const auto size = (int) m_history.size();
    const auto n = juce::jmin ((int) m_decimated.size(), size);

    if (n <= 0)
        return;

    std::move (m_history.begin() + n, m_history.end(), m_history.begin());
    std::copy (m_decimated.end() - n, m_decimated.end(), m_history.end() - n);
    m_filled = juce::jmin (size, m_filled + n);
}

//==============================================================================
std::optional<double> MBoxPitchDetector::detect()
{
    if (m_history.empty() || m_filled < (int) m_history.size())
        return std::nullopt;

    const auto* x = m_history.data();
    const auto w = m_window;

    double energy = 0.0;

    for (int j = 0; j < w; ++j)
        energy += (double) x[j] * x[j];

    if (juce::Decibels::gainToDecibels ((float) std::sqrt (energy / w), -100.0f) < silenceDb)
        return std::nullopt;

    // The difference function, then its cumulative mean normalised form (YIN steps 2 and 3)
    auto& d = m_difference;
    auto& raw = m_rawDifference;
    d[0] = 1.0f;
    raw[0] = 0.0f;
    double running = 0.0;

    for (int tau = 1; tau <= m_tauMax; ++tau)
    {
        double sum = 0.0;

        for (int j = 0; j < w; ++j)
        {
            const auto delta = (double) x[j] - x[j + tau];
            sum += delta * delta;
        }

        running += sum;
        raw[(size_t) tau] = (float) sum;
        d[(size_t) tau] = running > 0.0 ? (float) (sum * tau / running) : 1.0f;
    }

    // Step 4: the first dip under the threshold, followed down to its minimum
    constexpr float threshold = 0.15f;
    int best = -1;

    for (int tau = juce::jmax (2, m_tauMin); tau < m_tauMax; ++tau)
    {
        if (d[(size_t) tau] < threshold)
        {
            while (tau + 1 < m_tauMax && d[(size_t) tau + 1] < d[(size_t) tau])
                ++tau;

            best = tau;
            break;
        }
    }

    if (best < 0)
        return std::nullopt;

    // Step 5: parabolic interpolation around the minimum, for sub-sample periods (a cent at 330 Hz
    // is a 0.04-sample change in period here). On the raw difference: the normalisation bends the
    // curve, which biases short periods (high notes) by a few cents.
    const auto a = (double) raw[(size_t) best - 1], b = (double) raw[(size_t) best], c = (double) raw[(size_t) best + 1];
    const auto denominator = a - 2.0 * b + c;
    const auto shift = std::abs (denominator) > 1.0e-12 ? juce::jlimit (-1.0, 1.0, 0.5 * (a - c) / denominator) : 0.0;

    return m_rate / (best + shift);
}

//==============================================================================
MBoxPitchDetector::Note MBoxPitchDetector::noteFor (double frequency, double reference)
{
    static const char* const names[] { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };

    const auto exact = 69.0 + 12.0 * std::log2 (frequency / reference);
    const auto midi = juce::roundToInt (exact);
    const auto pitchClass = ((midi % 12) + 12) % 12;
    return { midi, (exact - midi) * 100.0, names[pitchClass], (int) std::floor (midi / 12.0) - 1 };
}

//==============================================================================
// Readings
//==============================================================================
void MBoxTuner::reset (double sampleRate)
{
    m_detector.prepare (sampleRate);
    m_recent.clear();
    m_frequency.reset();
    m_lastDetectionMs = 0.0;
}

MBoxTuner::Update MBoxTuner::update (double nowMs)
{
    if (const auto detected = m_detector.detect())
    {
        m_recent.push_back (*detected);

        if (m_recent.size() > medianLength)
            m_recent.pop_front();

        auto sorted = std::vector<double> (m_recent.begin(), m_recent.end());
        std::nth_element (sorted.begin(), sorted.begin() + (std::ptrdiff_t) (sorted.size() / 2), sorted.end());

        m_frequency = sorted[sorted.size() / 2];
        m_lastDetectionMs = nowMs;
        return Update::Reading;
    }

    if (m_frequency.has_value() && nowMs - m_lastDetectionMs > holdMs)
    {
        m_recent.clear();
        m_frequency.reset();
        return Update::Lost;
    }

    return Update::None;
}
