#pragma once

#include <juce_core/juce_core.h>

#include <array>
#include <deque>
#include <optional>
#include <vector>

//==============================================================================
// The tuner's pitch detection (message thread): YIN (de Cheveigné & Kawahara, 2002) on the
// input, low-passed and decimated to about 24 kHz, which is plenty for a fundamental of 30 Hz
// (a 5-string bass's low B) to 1.5 kHz and keeps the search cheap.
//
// push() the input as it comes, then detect() the pitch of the latest window.
//==============================================================================
class MBoxPitchDetector final
{
public:
    static constexpr double minFrequency = 30.0, maxFrequency = 1500.0;
    static constexpr float silenceDb = -60.0f;   // quieter windows have no pitch

    MBoxPitchDetector() = default;

    // Allocates the work buffers and forgets what was pushed
    void prepare (double sampleRate);
    double getSampleRate() const noexcept  { return m_inputRate; }

    void push (const float* samples, int numSamples);

    // The fundamental of the latest window in Hz; nullopt while quiet or without a clear pitch
    std::optional<double> detect();

    struct Note
    {
        int m_midi { 69 };         // 69 = A4
        double m_cents { 0.0 };    // -50..+50 from the nearest note
        juce::String m_name;       // "E", "F#"...
        int m_octave { 4 };        // scientific: middle C is C4
    };

    // The nearest equal-tempered note to a frequency, with A4 at reference Hz
    static Note noteFor (double frequency, double reference = 440.0);

private:
    struct Biquad
    {
        double m_b0 { 1.0 }, m_b1 { 0.0 }, m_b2 { 0.0 }, m_a1 { 0.0 }, m_a2 { 0.0 };
        double m_z1 { 0.0 }, m_z2 { 0.0 };

        float process (float x) noexcept
        {
            const auto y = m_b0 * x + m_z1;
            m_z1 = m_b1 * x - m_a1 * y + m_z2;
            m_z2 = m_b2 * x - m_a2 * y;
            return (float) y;
        }
    };

    double m_inputRate { 0.0 }, m_rate { 0.0 };
    int m_factor { 1 }, m_phase { 0 };
    int m_window { 1024 }, m_tauMin { 16 }, m_tauMax { 800 };
    std::array<Biquad, 2> m_lowPass;
    std::vector<float> m_history;     // the last m_window + m_tauMax decimated samples, oldest first
    int m_filled { 0 };
    std::vector<float> m_decimated;   // push()'s scratch
    std::vector<float> m_difference, m_rawDifference;  // YIN's work buffers: normalised, raw

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxPitchDetector)
};

//==============================================================================
// Turns the tuner input's samples into readings (message thread): a median of the last few
// detections drops the odd octave slip at a note's attack, and a reading is held a little
// after the pitch is lost, so it doesn't flicker between two plucks.
//==============================================================================
class MBoxTuner final
{
public:
    static constexpr double holdMs = 600.0;  // a reading stays this long after the pitch is lost

    MBoxTuner() = default;

    // Starts afresh at a sample rate: no reading, nothing pushed
    void reset (double sampleRate);
    double getSampleRate() const noexcept  { return m_detector.getSampleRate(); }

    void push (const float* samples, int numSamples)  { m_detector.push (samples, numSamples); }

    enum class Update
    {
        None,     // nothing new: no pitch, and none was shown
        Reading,  // a new reading (getFrequency())
        Lost      // the pitch was lost and its hold time ran out: no reading any more
    };

    // Detects the pitch of what was pushed so far. nowMs is a millisecond clock
    // (Time::getMillisecondCounterHiRes()).
    Update update (double nowMs);

    // The current reading in Hz, nullopt when there is none
    std::optional<double> getFrequency() const noexcept  { return m_frequency; }

private:
    MBoxPitchDetector m_detector;
    std::deque<double> m_recent;  // the last few detections, for the median
    std::optional<double> m_frequency;
    double m_lastDetectionMs { 0.0 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxTuner)
};
