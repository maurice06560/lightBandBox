#include "MBoxClickSynth.h"

#include <algorithm>
#include <cmath>
#include <random>

namespace
{
    constexpr double twoPi = 6.283185307179586;

    // The gain of a mono track centred with the equal-power pan law (the info track's default)
    constexpr double centredPanGain = 0.70710678;

    // A sum of sines with an exponential decay and a 1 ms attack, so the click itself doesn't click
    std::vector<float> synthesise (double sampleRate, double lengthSeconds, double decaySeconds, float level,
                                   std::initializer_list<std::pair<double, float>> partials)
    {
        std::vector<float> sound ((size_t) (lengthSeconds * sampleRate));
        const auto attackFrames = sampleRate * 0.001;

        for (size_t i = 0; i < sound.size(); ++i)
        {
            const auto time = (double) i / sampleRate;
            const auto envelope = std::min (1.0, (double) i / attackFrames) * std::exp (-time / decaySeconds);
            double value = 0.0;

            for (const auto& [frequency, amplitude] : partials)
                value += amplitude * std::sin (twoPi * frequency * time);

            sound[i] = (float) (value * envelope) * level;
        }

        return sound;
    }

    //==============================================================================
    // A second-order (RBJ) high-pass filter, applied in place
    void highPass (std::vector<double>& signal, double sampleRate, double cutoff)
    {
        const auto w0 = twoPi * cutoff / sampleRate;
        const auto alpha = std::sin (w0) / (2.0 * 0.7071);
        const auto cosW0 = std::cos (w0);
        const auto a0 = 1.0 + alpha;
        const auto b0 = (1.0 + cosW0) / 2.0 / a0, b1 = -(1.0 + cosW0) / a0, b2 = b0;
        const auto a1 = -2.0 * cosW0 / a0, a2 = (1.0 - alpha) / a0;
        double x1 = 0.0, x2 = 0.0, y1 = 0.0, y2 = 0.0;

        for (auto& sample : signal)
        {
            const auto y = b0 * sample + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
            x2 = x1; x1 = sample;
            y2 = y1; y1 = y;
            sample = y;
        }
    }

    struct CymbalSpec
    {
        double m_lengthSeconds, m_decaySeconds;
        double m_highPassHz;          // removes the low end, so the energy sits far above the metronome's sines
        double m_noiseAmount;         // white noise mixed into the metallic squares (0..1)
        double m_squaresScale;        // multiplies the square oscillators' frequencies (1 = the analogue cymbal)
        std::initializer_list<std::pair<double, double>> m_bell;   // inharmonic sine partials (Hz, amplitude)
        double m_bellDecaySeconds;
    };

    // A cymbal-like hit: six inharmonic square waves (the classic analogue drum machine cymbal)
    // plus white noise, high-passed, with an optional ringing bell on top. The result is
    // unnormalised; the noise has a fixed seed so every instance sounds the same.
    std::vector<double> synthesiseCymbal (double sampleRate, const CymbalSpec& spec)
    {
        static constexpr double squares[] { 205.3, 304.4, 369.6, 522.7, 540.0, 800.0 };

        std::vector<double> sound ((size_t) (spec.m_lengthSeconds * sampleRate));
        std::minstd_rand noise { 0x4d426f78 };
        std::uniform_real_distribution<double> uniform { -1.0, 1.0 };

        for (size_t i = 0; i < sound.size(); ++i)
        {
            const auto time = (double) i / sampleRate;
            double metal = 0.0;

            for (auto frequency : squares)
                metal += std::fmod (frequency * spec.m_squaresScale * time, 1.0) < 0.5 ? 1.0 : -1.0;

            sound[i] = metal / 6.0 * (1.0 - spec.m_noiseAmount) + uniform (noise) * spec.m_noiseAmount;
        }

        highPass (sound, sampleRate, spec.m_highPassHz);
        highPass (sound, sampleRate, spec.m_highPassHz);

        const auto attackFrames = sampleRate * 0.0005;

        for (size_t i = 0; i < sound.size(); ++i)
        {
            const auto time = (double) i / sampleRate;
            const auto attack = std::min (1.0, (double) i / attackFrames);
            double bell = 0.0;

            for (const auto& [frequency, amplitude] : spec.m_bell)
                bell += amplitude * std::sin (twoPi * frequency * time);

            sound[i] = attack * (sound[i] * std::exp (-time / spec.m_decaySeconds)
                                   + bell * std::exp (-time / spec.m_bellDecaySeconds));
        }

        return sound;
    }

    //==============================================================================
    double rms (const auto& sound, size_t numFrames)
    {
        numFrames = std::min (numFrames, sound.size());
        double sum = 0.0;

        for (size_t i = 0; i < numFrames; ++i)
            sum += (double) sound[i] * (double) sound[i];

        return numFrames > 0 ? std::sqrt (sum / (double) numFrames) : 0.0;
    }

    // Scales a cue sound so that, once panned to the centre, it has the same RMS as reference
    // over the reference's length (how long the ear integrates a click), then soft-limits its
    // peaks below full scale so the noisy transient doesn't clip.
    std::vector<float> matchLoudness (const std::vector<double>& sound, const std::vector<float>& reference)
    {
        const auto target = rms (reference, reference.size()) / centredPanGain;
        const auto ceiling = 1.0 / centredPanGain;
        auto gain = target / rms (sound, reference.size());
        std::vector<float> result (sound.size());

        // The limiter lowers the RMS a little, so the gain is corrected a few times
        for (int pass = 0; pass < 4; ++pass)
        {
            for (size_t i = 0; i < sound.size(); ++i)
                result[i] = (float) (ceiling * std::tanh (sound[i] * gain / ceiling));

            gain *= target / rms (result, reference.size());
        }

        return result;
    }
}

//==============================================================================
// The cue sounds sit above 4 kHz with a noisy, metallic texture, where the metronome is a pure
// 1-1.5 kHz sine, so the ear separates them even when the metronome is louder. Beat 1 of a cue
// is a long crash with a ringing bell; the other beats are short, closed hi-hat-like ticks.
//==============================================================================
MBoxClickSounds::MBoxClickSounds (double sampleRate)
    // The metronome peaks near full scale at 0 dB, so it stays above any WAV or live input at 0 dB
    : m_metronome       (synthesise (sampleRate, 0.060, 0.015, 0.8f,  { { 1000.0, 1.0f } })),
      m_metronomeAccent (synthesise (sampleRate, 0.060, 0.018, 1.0f,  { { 1500.0, 1.0f } }))
{
    m_info = matchLoudness (synthesiseCymbal (sampleRate, { 0.080, 0.022, 7000.0, 0.35, 1.0, {}, 1.0 }),
                            m_metronome);

    m_infoAccent = matchLoudness (synthesiseCymbal (sampleRate, { 0.450, 0.110, 3500.0, 0.25, 1.3,
                                                                  { { 3150.0, 0.30 }, { 4720.0, 0.22 }, { 6380.0, 0.15 } }, 0.080 }),
                                  m_metronomeAccent);
}

int MBoxClickSounds::getMaxLength() const noexcept
{
    return (int) std::max ({ m_metronome.size(), m_metronomeAccent.size(), m_info.size(), m_infoAccent.size() });
}

//==============================================================================
// Every click that started before the block but is still sounding is included, so clicks
// spanning two blocks (or a pause) are rendered whole. Rendering depends only on the block
// position, so stopping, pausing and restarting need no state reset.
//==============================================================================
void MBoxClickSounds::render (const std::vector<MBoxClickEvent>& events,
                              const std::vector<float>& normalSound, const std::vector<float>& accentSound,
                              std::int64_t blockStart, int numFrames, float* destination) noexcept
{
    const auto maxLength = (std::int64_t) std::max (normalSound.size(), accentSound.size());
    const auto blockEnd = blockStart + numFrames;

    auto it = std::lower_bound (events.begin(), events.end(), MBoxClickEvent { blockStart - maxLength + 1 });

    for (; it != events.end() && it->m_frame < blockEnd; ++it)
    {
        const auto& sound = it->m_accent ? accentSound : normalSound;
        const auto soundStart = std::max (blockStart, it->m_frame);
        const auto soundEnd = std::min (blockEnd, it->m_frame + (std::int64_t) sound.size());

        for (auto frame = soundStart; frame < soundEnd; ++frame)
            destination[frame - blockStart] += sound[(size_t) (frame - it->m_frame)];
    }
}
