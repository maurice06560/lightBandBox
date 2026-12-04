#include "MBoxTestUtilities.h"
#include "Analysis/MBoxAnalysisAlgorithms.h"

#include <random>

//==============================================================================
// The measurement algorithms and their aggregation, on synthetic signals (spec §21.1)
//==============================================================================
class MBoxAnalysisDspTests final : public juce::UnitTest
{
public:
    MBoxAnalysisDspTests() : juce::UnitTest ("MBoxAnalysisDsp", "MBox") {}

    using Signal = std::vector<std::vector<float>>;   // channels of samples
    static constexpr double rate = 44100.0;
    static constexpr double pi = juce::MathConstants<double>::pi;

    static MBoxAnalysisAlgorithmConfiguration algorithm (MBoxAnalysisAlgorithmType type, int fftSize = 0)
    {
        MBoxAnalysisAlgorithmConfiguration a;
        a.m_algorithmType = type;
        a.m_fftSize = fftSize;
        return a;
    }

    static MBoxAnalysisProfile profileOf (std::vector<MBoxAnalysisAlgorithmConfiguration> algorithms)
    {
        MBoxAnalysisProfile profile;
        profile.m_name = "Test";
        profile.m_applicableAnalysisPoints = { MBoxAnalysisPoint::WAVSource };
        profile.m_algorithmConfigurations = std::move (algorithms);
        return profile;
    }

    static Signal sine (double frequency, double amplitude, double seconds, int channels = 1, double phase = 0.0)
    {
        const auto n = (size_t) (seconds * rate);
        Signal signal ((size_t) channels, std::vector<float> (n));

        for (size_t i = 0; i < n; ++i)
            for (auto& channel : signal)
                channel[i] = (float) (amplitude * std::sin (2.0 * pi * frequency * (double) i / rate + phase));

        return signal;
    }

    struct Analysis
    {
        MBoxAnalysisSummary m_summary;
        std::vector<MBoxAnalysisFrame> m_frames;
    };

    // Runs a profile over a signal in 32-frame blocks, like the capture would feed it
    static Analysis analyse (const MBoxAnalysisProfile& profile, const Signal& signal,
                             std::vector<MBoxAnalysisResultAccumulator::Layout> layouts = {})
    {
        const auto length = (std::int64_t) signal[0].size();
        MBoxAnalysisResultAccumulator accumulator;
        MBoxAnalysisAggregationConfiguration summaryStorage;
        summaryStorage.m_storeFullSpectrum = true;
        accumulator.prepare (0, length, 0, 0, rate, std::move (layouts), summaryStorage);

        auto algorithms = createAnalysisAlgorithms (profile);

        for (auto& a : algorithms)
            a->prepare (rate, (int) signal.size(), accumulator);

        std::vector<const float*> pointers (signal.size());

        for (std::int64_t offset = 0; offset < length; offset += 32)
        {
            const auto n = (int) juce::jmin<std::int64_t> (32, length - offset);

            for (size_t ch = 0; ch < signal.size(); ++ch)
                pointers[ch] = signal[ch].data() + offset;

            const MBoxAudioView view { pointers.data(), (int) signal.size(), n, offset };

            for (auto& a : algorithms)
                a->process (view, accumulator);
        }

        for (auto& a : algorithms)
            a->finalize (accumulator);

        return { accumulator.makeSummary(), accumulator.makeFrames() };
    }

    static const MBoxMeasurement* find (const std::vector<MBoxMeasurement>& list, MBoxMeasurementType type)
    {
        for (const auto& m : list)
            if (m.m_measurementType == type)
                return &m;

        return nullptr;
    }

    double value (const Analysis& a, MBoxMeasurementType type)
    {
        const auto* m = find (a.m_summary.m_measurements, type);
        expect (m != nullptr && (m->m_value.has_value() || m->m_integerValue.has_value()), juce::String ("no value for ") + toString (type));

        if (m == nullptr)
            return std::numeric_limits<double>::quiet_NaN();

        return m->m_integerValue.has_value() ? (double) *m->m_integerValue : m->m_value.value_or (std::numeric_limits<double>::quiet_NaN());
    }

    MBoxAnalysisQuality quality (const Analysis& a, MBoxMeasurementType type)
    {
        const auto* m = find (a.m_summary.m_measurements, type);
        expect (m != nullptr);
        return m != nullptr ? m->m_quality : MBoxAnalysisQuality::Invalid;
    }

    void runTest() override
    {
        using T = MBoxMeasurementType;
        using A = MBoxAnalysisAlgorithmType;
        const auto levels = profileOf ({ algorithm (A::Level), algorithm (A::TruePeak) });

        beginTest ("Silence: levels at the silence floor, counts at zero, loudness without data");
        {
            const Signal silence (1, std::vector<float> (44100, 0.0f));
            const auto a = analyse (profileOf ({ algorithm (A::Level), algorithm (A::Loudness) }), silence);
            expectEquals (value (a, T::SamplePeak), analysisSilenceFloorDb);
            expectEquals (value (a, T::Rms), analysisSilenceFloorDb);
            expectEquals (value (a, T::ClippedSamples), 0.0);
            expect (quality (a, T::IntegratedLoudness) == MBoxAnalysisQuality::InsufficientData);
            expect (! find (a.m_summary.m_measurements, T::IntegratedLoudness)->m_value.has_value());
        }

        beginTest ("A constant signal gives its DC offset");
        {
            const Signal dc (1, std::vector<float> (22050, 0.25f));
            expectWithinAbsoluteError (value (analyse (levels, dc), T::DcOffset), 0.25, 1.0e-6);
        }

        beginTest ("Sine levels: full scale and half scale");
        {
            const auto full = analyse (levels, sine (997.0, 1.0, 1.0));
            expectWithinAbsoluteError (value (full, T::SamplePeak), 0.0, 0.01);
            expectWithinAbsoluteError (value (full, T::Rms), -3.01, 0.02);
            expectWithinAbsoluteError (value (full, T::CrestFactor), 3.01, 0.03);

            const auto half = analyse (levels, sine (997.0, 0.5, 1.0));
            expectWithinAbsoluteError (value (half, T::SamplePeak), -6.02, 0.01);
            expectWithinAbsoluteError (value (half, T::Rms), -9.03, 0.02);
        }

        beginTest ("True peak finds the peak between samples");
        {
            // fs / 4 at 45 degrees: every sample is at 0.707, the wave peaks at 1.0 between them
            const auto a = analyse (levels, sine (rate / 4.0, 1.0, 1.0, 1, pi / 4.0));
            expectWithinAbsoluteError (value (a, T::SamplePeak), -3.01, 0.02);
            expectWithinAbsoluteError (value (a, T::TruePeak), 0.0, 0.3);
        }

        beginTest ("A bin-centred sine lands in its bin at its level");
        {
            auto fft = algorithm (A::FFT, 4096);
            auto bands = algorithm (A::FrequencyBand);
            bands.m_frequencyBands = { { 0, "Around", 1000.0, 1200.0 }, { 0, "Elsewhere", 3000.0, 6000.0 } };
            const auto frequency = 100.0 * rate / 4096.0;   // bin 100, 1076.66 Hz
            const auto a = analyse (profileOf ({ fft, bands }), sine (frequency, 1.0, 2.0));

            expectEquals ((int) a.m_summary.m_spectra.size(), 1);
            const auto& bins = a.m_summary.m_spectra[0].m_bins;
            expectEquals ((int) bins.size(), 2049);
            expectWithinAbsoluteError ((double) bins[100], 1.0, 0.01);   // amplitude-corrected: 0 dB
            expectEquals ((int) std::distance (bins.begin(), std::max_element (bins.begin(), bins.end())), 100);

            expectEquals ((int) a.m_summary.m_frequencyBands.size(), 2);
            expectWithinAbsoluteError (*a.m_summary.m_frequencyBands[0].m_levelDb, -3.01, 0.1);
            expectWithinAbsoluteError (*a.m_summary.m_frequencyBands[0].m_relativeEnergy, 1.0, 0.01);
            expectLessThan (*a.m_summary.m_frequencyBands[1].m_levelDb, -60.0);
        }

        beginTest ("Several sines put their energy in their bands");
        {
            auto signal = sine (100.0, 0.5, 2.0);
            const auto high = sine (5000.0, 0.25, 2.0);

            for (size_t i = 0; i < signal[0].size(); ++i)
                signal[0][i] += high[0][i];

            auto bands = algorithm (A::FrequencyBand);
            bands.m_frequencyBands = { { 0, "Low", 50.0, 200.0 }, { 0, "High", 4000.0, 6000.0 } };
            const auto a = analyse (profileOf ({ algorithm (A::FFT, 8192), bands }), signal);
            expectWithinAbsoluteError (*a.m_summary.m_frequencyBands[0].m_levelDb, 10.0 * std::log10 (0.125), 0.1);
            expectWithinAbsoluteError (*a.m_summary.m_frequencyBands[1].m_levelDb, 10.0 * std::log10 (0.03125), 0.1);
            expectWithinAbsoluteError (*a.m_summary.m_frequencyBands[0].m_relativeEnergy, 0.8, 0.01);
        }

        beginTest ("Clipping is counted per sample and per event");
        {
            auto signal = sine (100.0, 2.0, 1.0);
            int clipped = 0;

            for (auto& x : signal[0])
            {
                x = juce::jlimit (-1.0f, 1.0f, x);

                if (std::abs (x) >= (float) juce::Decibels::decibelsToGain (-0.01))
                    ++clipped;
            }

            const auto a = analyse (levels, signal);
            expectEquals ((int) value (a, T::ClippedSamples), clipped);
            expectEquals ((int) value (a, T::ClipEvents), 200);   // each half cycle is one flat top
        }

        beginTest ("Impulses are detected as onsets, once each");
        {
            Signal signal (1, std::vector<float> (2 * 44100, 0.0f));

            for (int k = 0; k < 4; ++k)
                signal[0][(size_t) (k * 22050 + 1000)] = 1.0f;

            const auto a = analyse (profileOf ({ algorithm (A::Transient) }), signal);
            expectEquals ((int) value (a, T::OnsetCount), 4);
            expectLessThan (value (a, T::AttackTime), 0.01);
        }

        beginTest ("Stereo correlation: identical, inverted, independent, mono");
        {
            const auto stereo = profileOf ({ algorithm (A::Stereo) });
            auto signal = sine (440.0, 0.5, 1.0, 2);
            expectWithinAbsoluteError (value (analyse (stereo, signal), T::StereoCorrelation), 1.0, 1.0e-6);
            expectWithinAbsoluteError (value (analyse (stereo, signal), T::StereoBalance), 0.0, 1.0e-6);

            for (auto& x : signal[1])
                x = -x;

            expectWithinAbsoluteError (value (analyse (stereo, signal), T::StereoCorrelation), -1.0, 1.0e-6);

            std::mt19937 random (1);
            std::normal_distribution<float> noise (0.0f, 0.1f);

            for (auto& channel : signal)
                for (auto& x : channel)
                    x = noise (random);

            expectWithinAbsoluteError (value (analyse (stereo, signal), T::StereoCorrelation), 0.0, 0.05);

            const auto mono = analyse (stereo, sine (440.0, 0.5, 1.0, 1));
            expect (quality (mono, T::StereoCorrelation) == MBoxAnalysisQuality::NotApplicable);
        }

        beginTest ("Loudness: a 1 kHz stereo sine at -23 dBFS reads -23 LUFS (EBU Tech 3341, case 1)");
        {
            const auto amplitude = juce::Decibels::decibelsToGain (-23.0);
            const auto loudness = profileOf ({ algorithm (A::Loudness) });
            const auto a = analyse (loudness, sine (1000.0, amplitude, 20.0, 2));
            expectWithinAbsoluteError (value (a, T::IntegratedLoudness), -23.0, 0.1);
            expectWithinAbsoluteError (value (a, T::MomentaryLoudness), -23.0, 0.1);
            expectWithinAbsoluteError (value (a, T::ShortTermLoudness), -23.0, 0.1);
            expectWithinAbsoluteError (value (a, T::LoudnessRange), 0.0, 0.1);

            // One channel weighs 1.0: 3 dB less than the same signal on both sides (decision D7)
            const auto mono = analyse (loudness, sine (1000.0, amplitude, 20.0, 1));
            expectWithinAbsoluteError (value (mono, T::IntegratedLoudness), -26.01, 0.1);

            // Too short for a 3 s short-term window
            const auto brief = analyse (loudness, sine (1000.0, amplitude, 1.0, 2));
            expect (quality (brief, T::ShortTermLoudness) == MBoxAnalysisQuality::InsufficientData);
            expect (quality (brief, T::IntegratedLoudness) == MBoxAnalysisQuality::Valid);
        }

        beginTest ("Loudness range: EBU Tech 3342 case 1 (-20 then -30 dBFS, 20 s each) is 10 LU");
        {
            auto signal = sine (1000.0, juce::Decibels::decibelsToGain (-20.0), 20.0, 2);
            const auto quiet = sine (1000.0, juce::Decibels::decibelsToGain (-30.0), 20.0, 2);

            for (size_t ch = 0; ch < 2; ++ch)
                signal[ch].insert (signal[ch].end(), quiet[ch].begin(), quiet[ch].end());

            const auto a = analyse (profileOf ({ algorithm (A::Loudness) }), signal);
            expectWithinAbsoluteError (value (a, T::LoudnessRange), 10.0, 1.0);
        }

        beginTest ("Pitch: a 220 Hz tone, and a low bass note");
        {
            auto pitch = algorithm (A::Pitch);
            pitch.m_parameters.m_pitchMinHz = 70.0;
            pitch.m_parameters.m_pitchMaxHz = 1400.0;
            const auto a = analyse (profileOf ({ pitch }), sine (220.0, 0.5, 1.0));
            expectWithinAbsoluteError (value (a, T::FundamentalFrequency), 220.0, 1.0);
            expectGreaterThan (value (a, T::PitchConfidence), 0.9);
            expectLessThan (value (a, T::PitchDeviation), 10.0);

            pitch.m_parameters.m_pitchMinHz = 28.0;
            pitch.m_parameters.m_pitchMaxHz = 400.0;
            const auto low = analyse (profileOf ({ pitch }), sine (41.2, 0.5, 2.0));   // E1
            expectWithinAbsoluteError (value (low, T::FundamentalFrequency), 41.2, 0.5);
        }

        beginTest ("Noise floor: measured on quiet stretches, unavailable without them");
        {
            std::mt19937 random (2);
            const auto noiseRms = juce::Decibels::decibelsToGain (-70.0);
            std::normal_distribution<float> noise (0.0f, (float) noiseRms);
            auto signal = sine (440.0, 0.5, 2.0);

            for (size_t i = 0; i < 44100; ++i)
                signal[0][i] = noise (random);

            const auto profile = profileOf ({ algorithm (A::Level), algorithm (A::NoiseFloor) });
            const auto a = analyse (profile, signal);
            expectWithinAbsoluteError (value (a, T::NoiseFloor), -70.0, 1.0);
            expectGreaterThan (value (a, T::SignalToNoiseRatio), 50.0);

            const auto loud = analyse (profile, sine (440.0, 0.5, 2.0));
            expect (quality (loud, T::NoiseFloor) == MBoxAnalysisQuality::InsufficientData);
        }

        beginTest ("Harmonics: a tone with harmonics has a high harmonic-to-noise ratio");
        {
            auto signal = sine (220.0, 0.4, 1.0);
            const auto second = sine (440.0, 0.2, 1.0);
            const auto third = sine (660.0, 0.1, 1.0);

            for (size_t i = 0; i < signal[0].size(); ++i)
                signal[0][i] += second[0][i] + third[0][i];

            auto harmonic = algorithm (A::Harmonic);
            harmonic.m_parameters.m_pitchMinHz = 70.0;
            harmonic.m_parameters.m_pitchMaxHz = 1000.0;
            const auto a = analyse (profileOf ({ harmonic }), signal);
            expectGreaterThan (value (a, T::HarmonicToNoiseRatio), 20.0);
            expectWithinAbsoluteError (value (a, T::OddEvenHarmonicRatio), 10.0 * std::log10 (0.01 / 0.04), 1.0);
        }

        beginTest ("Spectral centroid of a pure tone is its frequency");
        {
            const auto a = analyse (profileOf ({ algorithm (A::FFT, 4096), algorithm (A::Spectral) }), sine (1000.0, 0.5, 1.0));
            expectWithinAbsoluteError (value (a, T::SpectralCentroid), 1000.0, 15.0);
            expectLessThan (value (a, T::SpectralFlatness), 0.01);
        }

        beginTest ("Frames: 250 ms intervals each get their own levels; RMS is aggregated in energy");
        {
            Signal signal (1, std::vector<float> (44100, 0.0f));
            const std::array<float, 4> amplitudes { 1.0f, 0.5f, 0.25f, 0.125f };

            for (size_t i = 0; i < signal[0].size(); ++i)
                signal[0][i] = amplitudes[i / 11025] * (float) std::sin (2.0 * pi * 1000.0 * (double) i / rate);

            MBoxAnalysisResultAccumulator::Layout layout;
            layout.m_configuration.m_mode = MBoxAnalysisAggregationMode::TimeInterval;
            layout.m_boundaries = { 0, 11025, 22050, 33075, 44100 };
            layout.m_tickBoundaries = { 0.0, 480.0, 960.0, 1440.0, 1920.0 };
            const auto a = analyse (levels, signal, { layout });

            expectEquals ((int) a.m_frames.size(), 4);

            double meanSquare = 0.0;

            for (size_t i = 0; i < 4; ++i)
            {
                const auto expected = 20.0 * std::log10 (amplitudes[i]) - 3.01;
                expectWithinAbsoluteError (*find (a.m_frames[i].m_measurements, T::Rms)->m_value, expected, 0.05);
                meanSquare += amplitudes[i] * amplitudes[i] / 2.0 / 4.0;
            }

            // Not the mean of the frames' dB values
            expectWithinAbsoluteError (value (a, T::Rms), 10.0 * std::log10 (meanSquare), 0.02);
            expectEquals (a.m_frames[2].m_endTick, 1440.0);
        }

        beginTest ("A discontinuity marks its frame and the result");
        {
            MBoxAnalysisResultAccumulator accumulator;
            accumulator.prepare (0, 1000, 0, 0, rate, {}, {});
            accumulator.declare (T::Rms, MBoxMeasurementUnit::Dbfs, MBoxChannelScope::Mono, 1, MBoxAggregationRule::MeanSquareDb);
            accumulator.add ({ T::Rms, MBoxChannelScope::Mono, 1, 0, 500, 0.5 * 500, 500 });
            accumulator.markDiscontinuity (600);
            expect (accumulator.getQuality() == MBoxAnalysisQuality::Discontinuous);
            expect (accumulator.makeSummary().m_measurements[0].m_quality == MBoxAnalysisQuality::Discontinuous);
        }
    }
};

static MBoxAnalysisDspTests analysisDspTests;
