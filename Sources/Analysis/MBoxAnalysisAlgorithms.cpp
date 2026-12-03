#include "MBoxAnalysisAlgorithms.h"

#include <cmath>
#include <deque>

namespace
{
    constexpr double tiny = 1.0e-30;

    MBoxChannelScope scopeFor (int numChannels)
    {
        return numChannels >= 2 ? MBoxChannelScope::StereoPair : MBoxChannelScope::Mono;
    }

    int secondsToSamples (double seconds, double fallback, double sampleRate)
    {
        return juce::jmax (1, (int) std::lround ((seconds > 0.0 ? seconds : fallback) * sampleRate));
    }

    double toDb (double power)  { return power > tiny ? 10.0 * std::log10 (power) : analysisSilenceFloorDb; }

    // A direct-form biquad in double precision
    struct Biquad
    {
        double m_b0 { 1.0 }, m_b1 { 0.0 }, m_b2 { 0.0 }, m_a1 { 0.0 }, m_a2 { 0.0 };
        double m_z1 { 0.0 }, m_z2 { 0.0 };

        double process (double x) noexcept
        {
            const auto y = m_b0 * x + m_z1;
            m_z1 = m_b1 * x - m_a1 * y + m_z2;
            m_z2 = m_b2 * x - m_a2 * y;
            return y;
        }

        void reset() noexcept  { m_z1 = m_z2 = 0.0; }

        static Biquad lowPass (double sampleRate, double frequency, double q = 0.7071)
        {
            const auto w = 2.0 * juce::MathConstants<double>::pi * frequency / sampleRate;
            const auto alpha = std::sin (w) / (2.0 * q);
            const auto c = std::cos (w);
            const auto a0 = 1.0 + alpha;
            Biquad b;
            b.m_b0 = (1.0 - c) / 2.0 / a0;
            b.m_b1 = (1.0 - c) / a0;
            b.m_b2 = (1.0 - c) / 2.0 / a0;
            b.m_a1 = -2.0 * c / a0;
            b.m_a2 = (1.0 - alpha) / a0;
            return b;
        }
    };

    void fillWindow (std::vector<float>& window, MBoxAnalysisWindowFunction type)
    {
        const auto n = window.size();
        const auto pi = juce::MathConstants<double>::pi;

        for (size_t i = 0; i < n; ++i)
        {
            const auto x = 2.0 * pi * (double) i / (double) n;   // periodic windows, for overlapped analysis

            switch (type)
            {
                case MBoxAnalysisWindowFunction::Rectangular: window[i] = 1.0f; break;
                case MBoxAnalysisWindowFunction::Hann:        window[i] = (float) (0.5 - 0.5 * std::cos (x)); break;
                case MBoxAnalysisWindowFunction::Hamming:     window[i] = (float) (0.54 - 0.46 * std::cos (x)); break;
                case MBoxAnalysisWindowFunction::Blackman:    window[i] = (float) (0.42 - 0.5 * std::cos (x) + 0.08 * std::cos (2.0 * x)); break;
            }
        }
    }

    //==========================================================================
    // A spectrum computed by an FftAlgorithm, handed to the algorithms that share it
    struct SpectrumFrame
    {
        const double* m_meanSquare;   // per bin: energy-corrected mean square, averaged over the channels
        int m_numBins;
        int m_fftSize;
        double m_binHz;
        std::int64_t m_start, m_end;
        MBoxChannelScope m_scope;
    };

    class SpectrumConsumer
    {
    public:
        virtual ~SpectrumConsumer() = default;
        virtual void processSpectrum (const SpectrumFrame& frame, MBoxAnalysisResultAccumulator& sink) = 0;
    };

    //==========================================================================
    // Level: peak, RMS, DC offset, clipping (and the crest factor derived from them)
    //==========================================================================
    class LevelAlgorithm final : public MBoxAnalysisAlgorithm
    {
    public:
        LevelAlgorithm (const MBoxAnalysisAlgorithmConfiguration& c, std::int64_t id) : m_config (c), m_id (id) {}

        void prepare (double sampleRate, int numChannels, MBoxAnalysisResultAccumulator& sink) override
        {
            m_window = secondsToSamples (m_config.m_windowSeconds, 0.05, sampleRate);
            m_threshold = (float) juce::Decibels::decibelsToGain (m_config.m_parameters.m_clipThresholdDbfs, -200.0);
            m_numChannels = numChannels;
            m_scope = scopeFor (numChannels);
            m_runs.assign ((size_t) numChannels, 0);

            sink.declare (MBoxMeasurementType::SamplePeak, MBoxMeasurementUnit::Dbfs, m_scope, m_id, MBoxAggregationRule::MaxAmplitudeDb);
            sink.declare (MBoxMeasurementType::Rms, MBoxMeasurementUnit::Dbfs, m_scope, m_id, MBoxAggregationRule::MeanSquareDb);
            sink.declare (MBoxMeasurementType::CrestFactor, MBoxMeasurementUnit::Db, m_scope, m_id, MBoxAggregationRule::Derived);
            sink.declare (MBoxMeasurementType::DcOffset, MBoxMeasurementUnit::Ratio, m_scope, m_id, MBoxAggregationRule::Mean);
            sink.declare (MBoxMeasurementType::ClippedSamples, MBoxMeasurementUnit::Count, m_scope, m_id, MBoxAggregationRule::Sum);
            sink.declare (MBoxMeasurementType::ClipEvents, MBoxMeasurementUnit::Count, m_scope, m_id, MBoxAggregationRule::Sum);
            reset();
        }

        void reset() override
        {
            m_count = 0;
            m_peak = m_sumSquares = m_sum = 0.0;
            m_clipped = m_events = 0;
            std::fill (m_runs.begin(), m_runs.end(), 0);
        }

        void process (const MBoxAudioView& audio, MBoxAnalysisResultAccumulator& sink) override
        {
            for (int i = 0; i < audio.m_numFrames; ++i)
            {
                if (m_count == 0)
                    m_windowStart = audio.m_startSample + i;

                for (int ch = 0; ch < m_numChannels; ++ch)
                {
                    const auto x = audio.m_channels[ch][i];
                    const auto magnitude = std::abs (x);
                    m_peak = juce::jmax (m_peak, (double) magnitude);
                    m_sumSquares += (double) x * x;
                    m_sum += x;

                    if (magnitude >= m_threshold)
                    {
                        ++m_clipped;

                        if (++m_runs[(size_t) ch] == 3)
                            ++m_events;   // a clip event: 3 or more consecutive clipped samples
                    }
                    else
                    {
                        m_runs[(size_t) ch] = 0;
                    }
                }

                if (++m_count == m_window)
                    emit (sink);
            }
        }

        void finalize (MBoxAnalysisResultAccumulator& sink) override
        {
            if (m_count > 0)
                emit (sink);
        }

    private:
        void emit (MBoxAnalysisResultAccumulator& sink)
        {
            const auto end = m_windowStart + m_count;
            const auto samples = (double) m_count * m_numChannels;
            sink.add ({ MBoxMeasurementType::SamplePeak, m_scope, m_id, m_windowStart, end, m_peak });
            sink.add ({ MBoxMeasurementType::Rms, m_scope, m_id, m_windowStart, end, m_sumSquares, samples });
            sink.add ({ MBoxMeasurementType::DcOffset, m_scope, m_id, m_windowStart, end, m_sum, samples });
            sink.add ({ MBoxMeasurementType::ClippedSamples, m_scope, m_id, m_windowStart, end, (double) m_clipped });
            sink.add ({ MBoxMeasurementType::ClipEvents, m_scope, m_id, m_windowStart, end, (double) m_events });
            m_count = 0;
            m_peak = m_sumSquares = m_sum = 0.0;
            m_clipped = m_events = 0;
        }

        MBoxAnalysisAlgorithmConfiguration m_config;
        std::int64_t m_id;
        int m_window { 2205 }, m_numChannels { 1 }, m_count { 0 };
        float m_threshold { 1.0f };
        MBoxChannelScope m_scope { MBoxChannelScope::Mono };
        std::int64_t m_windowStart { 0 };
        double m_peak { 0.0 }, m_sumSquares { 0.0 }, m_sum { 0.0 };
        std::int64_t m_clipped { 0 }, m_events { 0 };
        std::vector<int> m_runs;
    };

    //==========================================================================
    // True peak: the peak of the signal oversampled (BS.1770-4 Annex 2)
    //==========================================================================
    class TruePeakAlgorithm final : public MBoxAnalysisAlgorithm
    {
    public:
        TruePeakAlgorithm (const MBoxAnalysisAlgorithmConfiguration& c, std::int64_t id) : m_config (c), m_id (id) {}

        void prepare (double sampleRate, int numChannels, MBoxAnalysisResultAccumulator& sink) override
        {
            m_window = secondsToSamples (m_config.m_windowSeconds, 0.05, sampleRate);
            m_numChannels = numChannels;
            m_scope = scopeFor (numChannels);
            const auto factor = m_config.m_parameters.m_truePeakOversampling;
            const auto stages = factor >= 8 ? 3 : factor >= 4 ? 2 : 1;
            m_oversampling = std::make_unique<juce::dsp::Oversampling<float>> ((size_t) numChannels, (size_t) stages,
                                                                               juce::dsp::Oversampling<float>::filterHalfBandFIREquiripple, true);
            m_oversampling->initProcessing ((size_t) maxBlock);
            sink.declare (MBoxMeasurementType::TruePeak, MBoxMeasurementUnit::Dbtp, m_scope, m_id, MBoxAggregationRule::MaxAmplitudeDb);
            reset();
        }

        void reset() override
        {
            m_oversampling->reset();
            m_count = 0;
            m_peak = 0.0;
        }

        void process (const MBoxAudioView& audio, MBoxAnalysisResultAccumulator& sink) override
        {
            int offset = 0;

            while (offset < audio.m_numFrames)
            {
                if (m_count == 0)
                    m_windowStart = audio.m_startSample + offset;

                const auto length = juce::jmin (maxBlock, audio.m_numFrames - offset, m_window - m_count);
                juce::dsp::AudioBlock<const float> block (audio.m_channels, (size_t) m_numChannels, (size_t) offset, (size_t) length);
                const auto up = m_oversampling->processSamplesUp (block);

                for (size_t ch = 0; ch < up.getNumChannels(); ++ch)
                {
                    const auto range = juce::FloatVectorOperations::findMinAndMax (up.getChannelPointer (ch), (int) up.getNumSamples());
                    m_peak = juce::jmax (m_peak, (double) -range.getStart(), (double) range.getEnd());
                }

                // Never below the sample peak (the filter's ripple and delay aside)
                for (int ch = 0; ch < m_numChannels; ++ch)
                {
                    const auto range = juce::FloatVectorOperations::findMinAndMax (audio.m_channels[ch] + offset, length);
                    m_peak = juce::jmax (m_peak, (double) -range.getStart(), (double) range.getEnd());
                }

                offset += length;
                m_count += length;

                if (m_count == m_window)
                    emit (sink);
            }
        }

        void finalize (MBoxAnalysisResultAccumulator& sink) override
        {
            if (m_count > 0)
                emit (sink);
        }

    private:
        static constexpr int maxBlock = 256;

        void emit (MBoxAnalysisResultAccumulator& sink)
        {
            sink.add ({ MBoxMeasurementType::TruePeak, m_scope, m_id, m_windowStart, m_windowStart + m_count, m_peak });
            m_count = 0;
            m_peak = 0.0;
        }

        MBoxAnalysisAlgorithmConfiguration m_config;
        std::int64_t m_id;
        int m_window { 2205 }, m_numChannels { 1 }, m_count { 0 };
        MBoxChannelScope m_scope { MBoxChannelScope::Mono };
        std::unique_ptr<juce::dsp::Oversampling<float>> m_oversampling;
        std::int64_t m_windowStart { 0 };
        double m_peak { 0.0 };
    };

    //==========================================================================
    // Loudness (BS.1770-4 / EBU R128): momentary, short-term, integrated, loudness range
    //==========================================================================
    class LoudnessAlgorithm final : public MBoxAnalysisAlgorithm
    {
    public:
        LoudnessAlgorithm (const MBoxAnalysisAlgorithmConfiguration& c, std::int64_t id) : m_config (c), m_id (id) {}

        void prepare (double sampleRate, int numChannels, MBoxAnalysisResultAccumulator& sink) override
        {
            m_numChannels = numChannels;
            m_scope = scopeFor (numChannels);
            m_subBlock = secondsToSamples (0.1, 0.1, sampleRate);

            // K-weighting at any sample rate (the BS.1770 filters, bilinear-transformed)
            const auto pi = juce::MathConstants<double>::pi;
            Biquad shelf, highPass;
            {
                const auto f0 = 1681.974450955533, gain = 3.999843853973347, q = 0.7071752369554196;
                const auto k = std::tan (pi * f0 / sampleRate);
                const auto vh = std::pow (10.0, gain / 20.0);
                const auto vb = std::pow (vh, 0.4996667741545416);
                const auto a0 = 1.0 + k / q + k * k;
                shelf.m_b0 = (vh + vb * k / q + k * k) / a0;
                shelf.m_b1 = 2.0 * (k * k - vh) / a0;
                shelf.m_b2 = (vh - vb * k / q + k * k) / a0;
                shelf.m_a1 = 2.0 * (k * k - 1.0) / a0;
                shelf.m_a2 = (1.0 - k / q + k * k) / a0;
            }
            {
                const auto f0 = 38.13547087602444, q = 0.5003270373238773;
                const auto k = std::tan (pi * f0 / sampleRate);
                const auto a0 = 1.0 + k / q + k * k;
                highPass.m_b0 = 1.0;
                highPass.m_b1 = -2.0;
                highPass.m_b2 = 1.0;
                highPass.m_a1 = 2.0 * (k * k - 1.0) / a0;
                highPass.m_a2 = (1.0 - k / q + k * k) / a0;
            }

            m_filters.assign ((size_t) numChannels, { shelf, highPass });

            sink.declare (MBoxMeasurementType::MomentaryLoudness, MBoxMeasurementUnit::Lufs, m_scope, m_id, MBoxAggregationRule::MaxLoudness);
            sink.declare (MBoxMeasurementType::ShortTermLoudness, MBoxMeasurementUnit::Lufs, m_scope, m_id, MBoxAggregationRule::MaxLoudness);
            sink.declare (MBoxMeasurementType::IntegratedLoudness, MBoxMeasurementUnit::Lufs, m_scope, m_id, MBoxAggregationRule::GatedLoudness);
            sink.declare (MBoxMeasurementType::LoudnessRange, MBoxMeasurementUnit::Lu, m_scope, m_id, MBoxAggregationRule::LoudnessRange);
            reset();
        }

        void reset() override
        {
            for (auto& [a, b] : m_filters)
            {
                a.reset();
                b.reset();
            }

            m_count = 0;
            m_energy = 0.0;
            m_history.clear();
        }

        void process (const MBoxAudioView& audio, MBoxAnalysisResultAccumulator& sink) override
        {
            for (int i = 0; i < audio.m_numFrames; ++i)
            {
                if (m_count == 0)
                    m_subStart = audio.m_startSample + i;

                for (int ch = 0; ch < m_numChannels; ++ch)
                {
                    auto& [shelf, highPass] = m_filters[(size_t) ch];
                    const auto y = highPass.process (shelf.process (audio.m_channels[ch][i]));
                    m_energy += y * y;   // channel weights are 1 (left, right, or a mono signal)
                }

                if (++m_count == m_subBlock)
                    endSubBlock (sink, audio.m_startSample + i + 1);
            }
        }

        void finalize (MBoxAnalysisResultAccumulator&) override {}

    private:
        void endSubBlock (MBoxAnalysisResultAccumulator& sink, std::int64_t end)
        {
            m_history.push_back ({ m_subStart, m_energy / (double) m_subBlock });
            m_count = 0;
            m_energy = 0.0;

            if (m_history.size() > 30)
                m_history.pop_front();

            auto meanOfLast = [this] (size_t n)
            {
                double sum = 0.0;

                for (size_t i = m_history.size() - n; i < m_history.size(); ++i)
                    sum += m_history[i].second;

                return sum / (double) n;
            };

            if (m_history.size() >= 4)
            {
                const auto power = meanOfLast (4);
                const MBoxObservation momentary { MBoxMeasurementType::MomentaryLoudness, m_scope, m_id,
                                                  m_history[m_history.size() - 4].first, end, power };
                sink.add (momentary);
                sink.addValue ({ MBoxMeasurementType::IntegratedLoudness, m_scope, m_id, momentary.m_start, end }, power);
            }

            if (m_history.size() >= 30)
            {
                const auto power = meanOfLast (30);
                const MBoxObservation shortTerm { MBoxMeasurementType::ShortTermLoudness, m_scope, m_id, m_history.front().first, end, power };
                sink.add (shortTerm);
                sink.addValue ({ MBoxMeasurementType::LoudnessRange, m_scope, m_id, shortTerm.m_start, end }, power);
            }
        }

        MBoxAnalysisAlgorithmConfiguration m_config;
        std::int64_t m_id;
        int m_numChannels { 1 }, m_subBlock { 4410 }, m_count { 0 };
        MBoxChannelScope m_scope { MBoxChannelScope::Mono };
        std::vector<std::pair<Biquad, Biquad>> m_filters;
        double m_energy { 0.0 };
        std::int64_t m_subStart { 0 };
        std::deque<std::pair<std::int64_t, double>> m_history;   // 100 ms sub-blocks: start, K-weighted power
    };

    //==========================================================================
    // Dynamic range: the spread of 400 ms RMS levels (P95 - P10, gated at -70 dBFS)
    //==========================================================================
    class DynamicRangeAlgorithm final : public MBoxAnalysisAlgorithm
    {
    public:
        DynamicRangeAlgorithm (const MBoxAnalysisAlgorithmConfiguration& c, std::int64_t id) : m_config (c), m_id (id) {}

        void prepare (double sampleRate, int numChannels, MBoxAnalysisResultAccumulator& sink) override
        {
            m_numChannels = numChannels;
            m_scope = scopeFor (numChannels);
            m_subBlock = secondsToSamples (0.1, 0.1, sampleRate);
            sink.declare (MBoxMeasurementType::DynamicRange, MBoxMeasurementUnit::Db, m_scope, m_id, MBoxAggregationRule::PercentileSpread);
            sink.declare (MBoxMeasurementType::PeakToLoudnessRatio, MBoxMeasurementUnit::Db, m_scope, m_id, MBoxAggregationRule::Derived);
            reset();
        }

        void reset() override
        {
            m_count = 0;
            m_energy = 0.0;
            m_history.clear();
        }

        void process (const MBoxAudioView& audio, MBoxAnalysisResultAccumulator& sink) override
        {
            for (int i = 0; i < audio.m_numFrames; ++i)
            {
                if (m_count == 0)
                    m_subStart = audio.m_startSample + i;

                for (int ch = 0; ch < m_numChannels; ++ch)
                    m_energy += (double) audio.m_channels[ch][i] * audio.m_channels[ch][i];

                if (++m_count == m_subBlock)
                {
                    m_history.push_back ({ m_subStart, m_energy / ((double) m_subBlock * m_numChannels) });
                    m_count = 0;
                    m_energy = 0.0;

                    if (m_history.size() > 4)
                        m_history.pop_front();

                    if (m_history.size() == 4)
                    {
                        double power = 0.0;

                        for (const auto& h : m_history)
                            power += h.second / 4.0;

                        if (const auto db = toDb (power); db > -70.0)
                            sink.addValue ({ MBoxMeasurementType::DynamicRange, m_scope, m_id, m_history.front().first,
                                             audio.m_startSample + i + 1 }, db);
                    }
                }
            }
        }

        void finalize (MBoxAnalysisResultAccumulator&) override {}

    private:
        MBoxAnalysisAlgorithmConfiguration m_config;
        std::int64_t m_id;
        int m_numChannels { 1 }, m_subBlock { 4410 }, m_count { 0 };
        MBoxChannelScope m_scope { MBoxChannelScope::Mono };
        double m_energy { 0.0 };
        std::int64_t m_subStart { 0 };
        std::deque<std::pair<std::int64_t, double>> m_history;
    };

    //==========================================================================
    // FFT: windowed spectra every hop, shared with the algorithms that use them
    //==========================================================================
    class FftAlgorithm final : public MBoxAnalysisAlgorithm
    {
    public:
        FftAlgorithm (const MBoxAnalysisAlgorithmConfiguration& c, std::int64_t id) : m_config (c), m_id (id) {}

        int getFftSize() const noexcept  { return m_config.m_fftSize; }
        void addConsumer (SpectrumConsumer* consumer)  { m_consumers.push_back (consumer); }

        void prepare (double sampleRate, int numChannels, MBoxAnalysisResultAccumulator&) override
        {
            m_sampleRate = sampleRate;
            m_numChannels = numChannels;
            m_scope = scopeFor (numChannels);
            const auto size = m_config.m_fftSize;
            m_fft = std::make_unique<juce::dsp::FFT> (juce::roundToInt (std::log2 (size)));
            m_hop = juce::jmax (1, (int) std::lround (size * (1.0 - m_config.m_parameters.m_fftOverlap)));
            m_window.resize ((size_t) size);
            fillWindow (m_window, m_config.m_windowFunction);
            m_windowSum = m_windowSumSquares = 0.0;

            for (auto w : m_window)
            {
                m_windowSum += w;
                m_windowSumSquares += (double) w * w;
            }

            m_history.assign ((size_t) numChannels, std::vector<float> ((size_t) size, 0.0f));
            m_work.assign ((size_t) size * 2, 0.0f);
            m_meanSquare.assign ((size_t) size / 2 + 1, 0.0);
            m_amplitudePower.assign ((size_t) size / 2 + 1, 0.0f);
            reset();
        }

        void reset() override
        {
            m_filled = 0;
            m_sinceHop = 0;
            m_write = 0;
        }

        void process (const MBoxAudioView& audio, MBoxAnalysisResultAccumulator& sink) override
        {
            const auto size = m_config.m_fftSize;

            for (int i = 0; i < audio.m_numFrames; ++i)
            {
                for (int ch = 0; ch < m_numChannels; ++ch)
                    m_history[(size_t) ch][(size_t) m_write] = audio.m_channels[ch][i];

                m_write = (m_write + 1) % size;
                m_filled = juce::jmin (size, m_filled + 1);
                ++m_sinceHop;

                if (m_filled == size && m_sinceHop >= m_hop)
                {
                    m_sinceHop = 0;
                    compute (sink, audio.m_startSample + i + 1);
                }
            }
        }

        void finalize (MBoxAnalysisResultAccumulator&) override {}

    private:
        void compute (MBoxAnalysisResultAccumulator& sink, std::int64_t end)
        {
            const auto size = m_config.m_fftSize;
            const auto bins = size / 2 + 1;
            std::fill (m_meanSquare.begin(), m_meanSquare.end(), 0.0);
            std::vector<double> amplitude ((size_t) bins, 0.0);

            for (int ch = 0; ch < m_numChannels; ++ch)
            {
                const auto& history = m_history[(size_t) ch];

                for (int n = 0; n < size; ++n)
                    m_work[(size_t) n] = history[(size_t) ((m_write + n) % size)] * m_window[(size_t) n];   // oldest first

                std::fill (m_work.begin() + size, m_work.end(), 0.0f);
                m_fft->performRealOnlyForwardTransform (m_work.data(), true);

                for (int k = 0; k < bins; ++k)
                {
                    const double re = m_work[(size_t) (2 * k)], im = m_work[(size_t) (2 * k + 1)];
                    const auto power = re * re + im * im;
                    const auto edge = k == 0 || k == size / 2;
                    m_meanSquare[(size_t) k] += (edge ? 1.0 : 2.0) * power / ((double) size * m_windowSumSquares);
                    amplitude[(size_t) k] += (edge ? 1.0 : 4.0) * power / (m_windowSum * m_windowSum);
                }
            }

            for (int k = 0; k < bins; ++k)
            {
                m_meanSquare[(size_t) k] /= m_numChannels;
                m_amplitudePower[(size_t) k] = (float) (amplitude[(size_t) k] / m_numChannels);
            }

            const auto start = end - size;
            sink.addSpectrum (m_id, size, m_sampleRate, m_config.m_windowFunction, m_scope, m_amplitudePower.data(), bins, start, end);

            const SpectrumFrame frame { m_meanSquare.data(), bins, size, m_sampleRate / size, start, end, m_scope };

            for (auto* consumer : m_consumers)
                consumer->processSpectrum (frame, sink);
        }

        MBoxAnalysisAlgorithmConfiguration m_config;
        std::int64_t m_id;
        double m_sampleRate { 44100.0 };
        int m_numChannels { 1 }, m_hop { 2048 }, m_filled { 0 }, m_sinceHop { 0 }, m_write { 0 };
        MBoxChannelScope m_scope { MBoxChannelScope::Mono };
        std::unique_ptr<juce::dsp::FFT> m_fft;
        std::vector<float> m_window, m_work, m_amplitudePower;
        std::vector<std::vector<float>> m_history;   // per channel, a ring of fftSize samples
        std::vector<double> m_meanSquare;
        double m_windowSum { 1.0 }, m_windowSumSquares { 1.0 };
        std::vector<SpectrumConsumer*> m_consumers;
    };

    //==========================================================================
    // Frequency bands: the mean-square energy in each band, and its share of the total
    //==========================================================================
    class FrequencyBandAlgorithm final : public MBoxAnalysisAlgorithm, public SpectrumConsumer
    {
    public:
        FrequencyBandAlgorithm (const MBoxAnalysisAlgorithmConfiguration& c, std::int64_t id) : m_config (c), m_id (id)
        {
            // Bands keep their identity in the results even when unsaved (id 0)
            for (size_t i = 0; i < m_config.m_frequencyBands.size(); ++i)
                if (m_config.m_frequencyBands[i].m_bandId == 0)
                    m_config.m_frequencyBands[i].m_bandId = (std::int64_t) i + 1;
        }

        void prepare (double, int, MBoxAnalysisResultAccumulator&) override {}
        void reset() override {}
        void process (const MBoxAudioView&, MBoxAnalysisResultAccumulator&) override {}
        void finalize (MBoxAnalysisResultAccumulator&) override {}

        void processSpectrum (const SpectrumFrame& frame, MBoxAnalysisResultAccumulator& sink) override
        {
            double total = 0.0;

            for (int k = 0; k < frame.m_numBins; ++k)
                if (k * frame.m_binHz >= 20.0)
                    total += frame.m_meanSquare[k];

            for (const auto& band : m_config.m_frequencyBands)
            {
                const auto from = juce::jmax (0, (int) std::ceil (band.m_minFrequency / frame.m_binHz));
                const auto to = juce::jmin (frame.m_numBins, (int) std::ceil (band.m_maxFrequency / frame.m_binHz));
                double power = 0.0;

                for (int k = from; k < to; ++k)
                    power += frame.m_meanSquare[k];

                sink.addBand (m_id, band, frame.m_scope, power, total, frame.m_start, frame.m_end);
            }
        }

    private:
        MBoxAnalysisAlgorithmConfiguration m_config;
        std::int64_t m_id;
    };

    //==========================================================================
    // Spectral shape: centroid, flatness, rolloff and flux
    //==========================================================================
    class SpectralAlgorithm final : public MBoxAnalysisAlgorithm, public SpectrumConsumer
    {
    public:
        SpectralAlgorithm (const MBoxAnalysisAlgorithmConfiguration& c, std::int64_t id) : m_config (c), m_id (id) {}

        void prepare (double, int numChannels, MBoxAnalysisResultAccumulator& sink) override
        {
            m_scope = scopeFor (numChannels);
            sink.declare (MBoxMeasurementType::SpectralCentroid, MBoxMeasurementUnit::Hz, m_scope, m_id, MBoxAggregationRule::Mean);
            sink.declare (MBoxMeasurementType::SpectralFlatness, MBoxMeasurementUnit::Ratio, m_scope, m_id, MBoxAggregationRule::Mean);
            sink.declare (MBoxMeasurementType::SpectralRolloff, MBoxMeasurementUnit::Hz, m_scope, m_id, MBoxAggregationRule::Mean);
            sink.declare (MBoxMeasurementType::SpectralFlux, MBoxMeasurementUnit::Ratio, m_scope, m_id, MBoxAggregationRule::Mean);
        }

        void reset() override  { m_previous.clear(); }
        void process (const MBoxAudioView&, MBoxAnalysisResultAccumulator&) override {}
        void finalize (MBoxAnalysisResultAccumulator&) override {}

        void processSpectrum (const SpectrumFrame& frame, MBoxAnalysisResultAccumulator& sink) override
        {
            const auto first = juce::jmax (1, (int) std::ceil (20.0 / frame.m_binHz));
            double total = 0.0, weighted = 0.0, logSum = 0.0;
            int count = 0;

            for (int k = first; k < frame.m_numBins; ++k)
            {
                const auto p = frame.m_meanSquare[k];
                total += p;
                weighted += p * k * frame.m_binHz;
                logSum += std::log (p + tiny);
                ++count;
            }

            // Silence has no spectral shape
            if (total < 1.0e-12 || count == 0)
            {
                m_previous.clear();
                return;
            }

            const auto flatness = std::exp (logSum / count) / (total / count);
            double cumulative = 0.0, rolloff = 0.0;

            for (int k = first; k < frame.m_numBins; ++k)
            {
                cumulative += frame.m_meanSquare[k];

                if (cumulative >= m_config.m_parameters.m_rolloffFraction * total)
                {
                    rolloff = k * frame.m_binHz;
                    break;
                }
            }

            const auto start = frame.m_start, end = frame.m_end;
            sink.add ({ MBoxMeasurementType::SpectralCentroid, m_scope, m_id, start, end, weighted / total, 1.0 });
            sink.add ({ MBoxMeasurementType::SpectralFlatness, m_scope, m_id, start, end, juce::jlimit (0.0, 1.0, flatness), 1.0 });
            sink.add ({ MBoxMeasurementType::SpectralRolloff, m_scope, m_id, start, end, rolloff, 1.0 });

            if (m_previous.size() == (size_t) frame.m_numBins)
            {
                double rise = 0.0;

                for (int k = first; k < frame.m_numBins; ++k)
                {
                    const auto difference = std::sqrt (frame.m_meanSquare[k]) - std::sqrt (m_previous[(size_t) k]);

                    if (difference > 0.0)
                        rise += difference * difference;
                }

                sink.add ({ MBoxMeasurementType::SpectralFlux, m_scope, m_id, start, end, std::sqrt (rise / total), 1.0 });
            }

            m_previous.assign (frame.m_meanSquare, frame.m_meanSquare + frame.m_numBins);
        }

    private:
        MBoxAnalysisAlgorithmConfiguration m_config;
        std::int64_t m_id;
        MBoxChannelScope m_scope { MBoxChannelScope::Mono };
        std::vector<double> m_previous;
    };

    //==========================================================================
    // A pitch tracker on the mono mix, low-passed and decimated so the YIN search stays cheap
    //==========================================================================
    class PitchTracker
    {
    public:
        struct Estimate
        {
            bool m_silent { true };
            double m_frequency { 0.0 };
            double m_confidence { 0.0 };
            std::int64_t m_start { 0 }, m_end { 0 };
        };

        void prepare (double sampleRate, double minHz, double maxHz, double hopSeconds)
        {
            m_factor = juce::jlimit (1, 4, (int) std::floor (sampleRate / (maxHz * 8.0)));
            m_rate = sampleRate / m_factor;
            m_tauMin = juce::jmax (2, (int) std::floor (m_rate / maxHz));
            m_tauMax = (int) std::ceil (m_rate / minHz) + 1;
            m_windowSize = m_tauMax;
            m_buffer.assign ((size_t) (m_windowSize + m_tauMax), 0.0f);
            m_linear.assign (m_buffer.size(), 0.0f);
            m_hop = secondsToSamples (hopSeconds, 0.025, sampleRate);
            m_filters = { Biquad::lowPass (sampleRate, 0.45 * m_rate / 2.0), Biquad::lowPass (sampleRate, 0.45 * m_rate / 2.0) };
            reset();
        }

        void reset()
        {
            m_filled = 0;
            m_write = 0;
            m_phase = 0;
            m_sinceHop = 0;

            for (auto& f : m_filters)
                f.reset();
        }

        // Pushes one sample (the mono mix) at the input rate; true when an estimate is ready
        bool push (float sample, std::int64_t position, Estimate& estimate)
        {
            double x = sample;

            if (m_factor > 1)
                for (auto& f : m_filters)
                    x = f.process (x);

            ++m_sinceHop;

            if (++m_phase < m_factor)
                return false;

            m_phase = 0;
            m_buffer[(size_t) m_write] = (float) x;
            m_write = (m_write + 1) % (int) m_buffer.size();
            m_filled = juce::jmin ((int) m_buffer.size(), m_filled + 1);

            if (m_filled < (int) m_buffer.size() || m_sinceHop < m_hop)
                return false;

            m_sinceHop = 0;
            double energy = 0.0;

            for (size_t n = 0; n < m_buffer.size(); ++n)
            {
                m_linear[n] = m_buffer[((size_t) m_write + n) % m_buffer.size()];
                energy += (double) m_linear[n] * m_linear[n];
            }

            estimate = {};
            estimate.m_end = position + 1;
            estimate.m_start = estimate.m_end - (std::int64_t) m_buffer.size() * m_factor;
            estimate.m_silent = toDb (energy / (double) m_buffer.size()) < -60.0;

            if (! estimate.m_silent)
                if (const auto result = estimatePitchYin (m_linear.data(), m_windowSize, m_tauMin, m_tauMax, m_rate, m_work))
                    std::tie (estimate.m_frequency, estimate.m_confidence) = *result;

            return true;
        }

    private:
        int m_factor { 1 }, m_tauMin { 2 }, m_tauMax { 100 }, m_windowSize { 100 }, m_hop { 1102 };
        double m_rate { 44100.0 };
        std::array<Biquad, 2> m_filters;
        std::vector<float> m_buffer, m_linear, m_work;
        int m_filled { 0 }, m_write { 0 }, m_phase { 0 }, m_sinceHop { 0 };
    };

    //==========================================================================
    // Pitch: fundamental (confidence-filtered, averaged in log frequency), confidence, deviation
    //==========================================================================
    class PitchAlgorithm final : public MBoxAnalysisAlgorithm
    {
    public:
        PitchAlgorithm (const MBoxAnalysisAlgorithmConfiguration& c, std::int64_t id) : m_config (c), m_id (id) {}

        void prepare (double sampleRate, int numChannels, MBoxAnalysisResultAccumulator& sink) override
        {
            m_numChannels = numChannels;
            m_scope = scopeFor (numChannels);
            const auto& p = m_config.m_parameters;
            m_tracker.prepare (sampleRate, p.m_pitchMinHz, p.m_pitchMaxHz, m_config.m_hopSeconds);
            sink.declare (MBoxMeasurementType::FundamentalFrequency, MBoxMeasurementUnit::Hz, m_scope, m_id, MBoxAggregationRule::MeanLog2Hz);
            sink.declare (MBoxMeasurementType::PitchConfidence, MBoxMeasurementUnit::Ratio, m_scope, m_id, MBoxAggregationRule::Mean);
            sink.declare (MBoxMeasurementType::PitchDeviation, MBoxMeasurementUnit::Cents, m_scope, m_id, MBoxAggregationRule::DeviationCents);
        }

        void reset() override  { m_tracker.reset(); }

        void process (const MBoxAudioView& audio, MBoxAnalysisResultAccumulator& sink) override
        {
            PitchTracker::Estimate estimate;

            for (int i = 0; i < audio.m_numFrames; ++i)
            {
                float mono = 0.0f;

                for (int ch = 0; ch < m_numChannels; ++ch)
                    mono += audio.m_channels[ch][i];

                if (! m_tracker.push (mono / (float) m_numChannels, audio.m_startSample + i, estimate) || estimate.m_silent)
                    continue;

                sink.add ({ MBoxMeasurementType::PitchConfidence, m_scope, m_id, estimate.m_start, estimate.m_end, estimate.m_confidence, 1.0 });

                // An unreliable estimate counts as an attempt (the measurement is then invalid, not missing)
                MBoxObservation pitch { MBoxMeasurementType::FundamentalFrequency, m_scope, m_id, estimate.m_start, estimate.m_end };

                if (estimate.m_frequency > 0.0 && estimate.m_confidence >= m_config.m_parameters.m_pitchConfidence)
                {
                    const auto l = std::log2 (estimate.m_frequency);
                    pitch.m_a = l;
                    pitch.m_b = 1.0;
                    pitch.m_c = l * l;
                }

                sink.add (pitch);
                pitch.m_type = MBoxMeasurementType::PitchDeviation;
                sink.add (pitch);
            }
        }

        void finalize (MBoxAnalysisResultAccumulator&) override {}

    private:
        MBoxAnalysisAlgorithmConfiguration m_config;
        std::int64_t m_id;
        int m_numChannels { 1 };
        MBoxChannelScope m_scope { MBoxChannelScope::Mono };
        PitchTracker m_tracker;
    };

    //==========================================================================
    // Harmonics: harmonic-to-noise ratio and odd/even balance, where the pitch is clear
    //==========================================================================
    class HarmonicAlgorithm final : public MBoxAnalysisAlgorithm
    {
    public:
        HarmonicAlgorithm (const MBoxAnalysisAlgorithmConfiguration& c, std::int64_t id) : m_config (c), m_id (id) {}

        void prepare (double sampleRate, int numChannels, MBoxAnalysisResultAccumulator& sink) override
        {
            m_sampleRate = sampleRate;
            m_numChannels = numChannels;
            m_scope = scopeFor (numChannels);
            const auto& p = m_config.m_parameters;
            m_tracker.prepare (sampleRate, p.m_pitchMinHz, p.m_pitchMaxHz, m_config.m_hopSeconds > 0.0 ? m_config.m_hopSeconds : 0.05);
            m_fft = std::make_unique<juce::dsp::FFT> (fftOrder);
            m_window.resize (fftSize);
            fillWindow (m_window, MBoxAnalysisWindowFunction::Hann);
            m_history.assign (fftSize, 0.0f);
            m_work.assign (fftSize * 2, 0.0f);
            sink.declare (MBoxMeasurementType::HarmonicToNoiseRatio, MBoxMeasurementUnit::Db, m_scope, m_id, MBoxAggregationRule::RatioDb);
            sink.declare (MBoxMeasurementType::OddEvenHarmonicRatio, MBoxMeasurementUnit::Db, m_scope, m_id, MBoxAggregationRule::RatioDb);
        }

        void reset() override
        {
            m_tracker.reset();
            m_write = 0;
        }

        void process (const MBoxAudioView& audio, MBoxAnalysisResultAccumulator& sink) override
        {
            PitchTracker::Estimate estimate;

            for (int i = 0; i < audio.m_numFrames; ++i)
            {
                float mono = 0.0f;

                for (int ch = 0; ch < m_numChannels; ++ch)
                    mono += audio.m_channels[ch][i];

                mono /= (float) m_numChannels;
                m_history[(size_t) m_write] = mono;
                m_write = (m_write + 1) % (int) fftSize;

                if (m_tracker.push (mono, audio.m_startSample + i, estimate) && ! estimate.m_silent && estimate.m_frequency > 0.0
                    && estimate.m_confidence >= m_config.m_parameters.m_pitchConfidence)
                    analyse (estimate, audio.m_startSample + i + 1, sink);
            }
        }

        void finalize (MBoxAnalysisResultAccumulator&) override {}

    private:
        static constexpr int fftOrder = 12;
        static constexpr size_t fftSize = 1 << fftOrder;

        void analyse (const PitchTracker::Estimate& estimate, std::int64_t end, MBoxAnalysisResultAccumulator& sink)
        {
            for (size_t n = 0; n < fftSize; ++n)
                m_work[n] = m_history[((size_t) m_write + n) % fftSize] * m_window[n];

            std::fill (m_work.begin() + (std::ptrdiff_t) fftSize, m_work.end(), 0.0f);
            m_fft->performRealOnlyForwardTransform (m_work.data(), true);

            const auto binHz = m_sampleRate / (double) fftSize;
            const auto bins = (int) fftSize / 2 + 1;
            auto power = [this] (int k) { return (double) m_work[(size_t) (2 * k)] * m_work[(size_t) (2 * k)]
                                               + (double) m_work[(size_t) (2 * k + 1)] * m_work[(size_t) (2 * k + 1)]; };

            const auto f0 = estimate.m_frequency;
            const auto count = m_config.m_parameters.m_harmonicCount;
            double harmonic = 0.0, odd = 0.0, even = 0.0;

            for (int h = 1; h <= count; ++h)
            {
                const auto centre = h * f0;

                if (centre >= m_sampleRate / 2.0)
                    break;

                const auto halfWidth = juce::jmax (2.0 * binHz, 0.03 * centre);
                const auto from = juce::jmax (0, (int) std::floor ((centre - halfWidth) / binHz));
                const auto to = juce::jmin (bins - 1, (int) std::ceil ((centre + halfWidth) / binHz));
                double energy = 0.0;

                for (int k = from; k <= to; ++k)
                    energy += power (k);

                harmonic += energy;

                if (h >= 2)
                    (h % 2 == 0 ? even : odd) += energy;
            }

            double total = 0.0;
            const auto from = juce::jmax (0, (int) std::floor (0.5 * f0 / binHz));
            const auto to = juce::jmin (bins - 1, (int) std::ceil ((count + 0.5) * f0 / binHz));

            for (int k = from; k <= to; ++k)
                total += power (k);

            const auto noise = juce::jmax (total - harmonic, total * 1.0e-6 + tiny);
            const auto start = end - (std::int64_t) fftSize;
            sink.add ({ MBoxMeasurementType::HarmonicToNoiseRatio, m_scope, m_id, start, end, harmonic, noise });

            if (odd > 0.0 && even > 0.0)
                sink.add ({ MBoxMeasurementType::OddEvenHarmonicRatio, m_scope, m_id, start, end, odd, even });
        }

        MBoxAnalysisAlgorithmConfiguration m_config;
        std::int64_t m_id;
        double m_sampleRate { 44100.0 };
        int m_numChannels { 1 }, m_write { 0 };
        MBoxChannelScope m_scope { MBoxChannelScope::Mono };
        PitchTracker m_tracker;
        std::unique_ptr<juce::dsp::FFT> m_fft;
        std::vector<float> m_window, m_history, m_work;
    };

    //==========================================================================
    // Transients: onsets from the rise of a 2.9 ms envelope, with attack (10 to 90 % of the
    // peak) and decay (peak to -20 dB) times. Each onset is counted once, at its position.
    //==========================================================================
    class TransientAlgorithm final : public MBoxAnalysisAlgorithm
    {
    public:
        TransientAlgorithm (const MBoxAnalysisAlgorithmConfiguration& c, std::int64_t id) : m_config (c), m_id (id) {}

        void prepare (double sampleRate, int numChannels, MBoxAnalysisResultAccumulator& sink) override
        {
            m_sampleRate = sampleRate;
            m_numChannels = numChannels;
            m_scope = scopeFor (numChannels);
            m_minSeparation = (std::int64_t) std::lround (m_config.m_parameters.m_transientMinSeparation * sampleRate);
            m_riseDb = 6.0 + (1.0 - m_config.m_parameters.m_transientSensitivity) * 12.0;
            sink.declare (MBoxMeasurementType::OnsetCount, MBoxMeasurementUnit::Count, m_scope, m_id, MBoxAggregationRule::Sum);
            sink.declare (MBoxMeasurementType::AttackTime, MBoxMeasurementUnit::Seconds, m_scope, m_id, MBoxAggregationRule::Mean);
            sink.declare (MBoxMeasurementType::DecayTime, MBoxMeasurementUnit::Seconds, m_scope, m_id, MBoxAggregationRule::Mean);
            reset();
        }

        void reset() override
        {
            m_count = 0;
            m_energy = 0.0;
            m_recent.clear();
            m_lastOnset = std::numeric_limits<std::int64_t>::min() / 2;
            m_phase = Phase::Idle;
        }

        void process (const MBoxAudioView& audio, MBoxAnalysisResultAccumulator& sink) override
        {
            for (int i = 0; i < audio.m_numFrames; ++i)
            {
                if (m_count == 0)
                    m_hopStart = audio.m_startSample + i;

                for (int ch = 0; ch < m_numChannels; ++ch)
                    m_energy += (double) audio.m_channels[ch][i] * audio.m_channels[ch][i];

                if (++m_count == hop)
                {
                    hopEnded (std::sqrt (m_energy / (double) (hop * m_numChannels)), sink);
                    m_count = 0;
                    m_energy = 0.0;
                }
            }
        }

        void finalize (MBoxAnalysisResultAccumulator& sink) override
        {
            if (m_phase == Phase::Attack)
                endAttack (sink);

            m_phase = Phase::Idle;   // an unfinished decay isn't reported
        }

    private:
        static constexpr int hop = 128;
        enum class Phase { Idle, Attack, Decay };

        void hopEnded (double envelope, MBoxAnalysisResultAccumulator& sink)
        {
            const auto db = 20.0 * std::log10 (envelope + 1.0e-12);
            double previous = -200.0;

            if (! m_recent.empty())
            {
                previous = 0.0;

                for (auto value : m_recent)
                    previous += value;

                previous /= (double) m_recent.size();
            }

            const auto position = m_hopStart;
            const auto isOnset = db > -50.0 && db - previous >= m_riseDb && position - m_lastOnset >= m_minSeparation;

            if (isOnset)
            {
                if (m_phase == Phase::Attack)
                    endAttack (sink);

                m_lastOnset = position;
                sink.add ({ MBoxMeasurementType::OnsetCount, m_scope, m_id, position, position + 1, 1.0 });
                m_phase = Phase::Attack;
                m_attack.clear();
                m_peak = 0.0;
            }

            if (m_phase == Phase::Attack)
            {
                m_attack.push_back (envelope);

                if (envelope > m_peak)
                {
                    m_peak = envelope;
                    m_peakPosition = position;
                }

                // The attack is over once the envelope falls, or after 100 ms
                if (envelope < m_peak * 0.9 || (double) (position - m_lastOnset) > 0.1 * m_sampleRate)
                    endAttack (sink);
            }
            else if (m_phase == Phase::Decay)
            {
                if (envelope < m_peak * 0.1)
                {
                    sink.add ({ MBoxMeasurementType::DecayTime, m_scope, m_id, m_peakPosition, position,
                                (double) (position - m_peakPosition) / m_sampleRate, 1.0 });
                    m_phase = Phase::Idle;
                }
                else if ((double) (position - m_peakPosition) > 2.0 * m_sampleRate)
                {
                    m_phase = Phase::Idle;   // still ringing after 2 s: no decay time
                }
            }

            m_recent.push_back (db);

            if (m_recent.size() > 4)
                m_recent.pop_front();
        }

        void endAttack (MBoxAnalysisResultAccumulator& sink)
        {
            int t10 = -1, t90 = -1;

            for (int i = 0; i < (int) m_attack.size(); ++i)
            {
                if (t10 < 0 && m_attack[(size_t) i] >= 0.1 * m_peak)  t10 = i;
                if (t90 < 0 && m_attack[(size_t) i] >= 0.9 * m_peak)  t90 = i;
            }

            if (t10 >= 0 && t90 >= t10)
                sink.add ({ MBoxMeasurementType::AttackTime, m_scope, m_id, m_lastOnset, m_peakPosition + hop,
                            (double) ((t90 - t10) * hop) / m_sampleRate, 1.0 });

            m_phase = Phase::Decay;
        }

        MBoxAnalysisAlgorithmConfiguration m_config;
        std::int64_t m_id;
        double m_sampleRate { 44100.0 }, m_riseDb { 12.0 };
        int m_numChannels { 1 }, m_count { 0 };
        MBoxChannelScope m_scope { MBoxChannelScope::Mono };
        double m_energy { 0.0 };
        std::int64_t m_hopStart { 0 }, m_lastOnset { 0 }, m_minSeparation { 2205 }, m_peakPosition { 0 };
        std::deque<double> m_recent;   // the last envelope values, dB
        Phase m_phase { Phase::Idle };
        std::vector<double> m_attack;
        double m_peak { 0.0 };
    };

    //==========================================================================
    // Noise floor: the level of the quiet stretches (50 ms windows under the threshold, for at
    // least minQuietSeconds), and the signal-to-noise ratio derived from it
    //==========================================================================
    class NoiseFloorAlgorithm final : public MBoxAnalysisAlgorithm
    {
    public:
        NoiseFloorAlgorithm (const MBoxAnalysisAlgorithmConfiguration& c, std::int64_t id) : m_config (c), m_id (id) {}

        void prepare (double sampleRate, int numChannels, MBoxAnalysisResultAccumulator& sink) override
        {
            m_numChannels = numChannels;
            m_scope = scopeFor (numChannels);
            m_window = secondsToSamples (0.05, 0.05, sampleRate);
            m_minQuiet = (std::int64_t) std::lround (m_config.m_parameters.m_minQuietSeconds * sampleRate);
            sink.declare (MBoxMeasurementType::NoiseFloor, MBoxMeasurementUnit::Dbfs, m_scope, m_id, MBoxAggregationRule::MeanSquareDb);
            sink.declare (MBoxMeasurementType::SignalToNoiseRatio, MBoxMeasurementUnit::Db, m_scope, m_id, MBoxAggregationRule::Derived);
            reset();
        }

        void reset() override
        {
            m_count = 0;
            m_energy = 0.0;
            m_runLength = 0;
            m_runEnergy = 0.0;
        }

        void process (const MBoxAudioView& audio, MBoxAnalysisResultAccumulator& sink) override
        {
            for (int i = 0; i < audio.m_numFrames; ++i)
            {
                if (m_count == 0)
                    m_windowStart = audio.m_startSample + i;

                for (int ch = 0; ch < m_numChannels; ++ch)
                    m_energy += (double) audio.m_channels[ch][i] * audio.m_channels[ch][i];

                if (++m_count == m_window)
                {
                    const auto quiet = toDb (m_energy / ((double) m_window * m_numChannels)) < m_config.m_parameters.m_silenceThresholdDbfs;

                    if (quiet)
                    {
                        if (m_runLength == 0)
                            m_runStart = m_windowStart;

                        m_runLength += m_window;
                        m_runEnergy += m_energy;
                    }
                    else
                    {
                        endRun (sink);
                    }

                    m_count = 0;
                    m_energy = 0.0;
                }
            }
        }

        void finalize (MBoxAnalysisResultAccumulator& sink) override  { endRun (sink); }

    private:
        void endRun (MBoxAnalysisResultAccumulator& sink)
        {
            if (m_runLength >= m_minQuiet && m_runLength > 0)
                sink.add ({ MBoxMeasurementType::NoiseFloor, m_scope, m_id, m_runStart, m_runStart + m_runLength,
                            m_runEnergy, (double) m_runLength * m_numChannels });

            m_runLength = 0;
            m_runEnergy = 0.0;
        }

        MBoxAnalysisAlgorithmConfiguration m_config;
        std::int64_t m_id;
        int m_numChannels { 1 }, m_window { 2205 }, m_count { 0 };
        MBoxChannelScope m_scope { MBoxChannelScope::Mono };
        double m_energy { 0.0 }, m_runEnergy { 0.0 };
        std::int64_t m_windowStart { 0 }, m_runStart { 0 }, m_runLength { 0 }, m_minQuiet { 13230 };
    };

    //==========================================================================
    // Stereo image: correlation, width (side / mid energy) and left/right balance
    //==========================================================================
    class StereoAlgorithm final : public MBoxAnalysisAlgorithm
    {
    public:
        StereoAlgorithm (const MBoxAnalysisAlgorithmConfiguration& c, std::int64_t id) : m_config (c), m_id (id) {}

        void prepare (double sampleRate, int numChannels, MBoxAnalysisResultAccumulator& sink) override
        {
            m_stereo = numChannels >= 2;
            m_window = secondsToSamples (m_config.m_windowSeconds, 0.4, sampleRate);
            const auto missing = m_stereo ? MBoxAnalysisQuality::InsufficientData : MBoxAnalysisQuality::NotApplicable;
            sink.declare (MBoxMeasurementType::StereoCorrelation, MBoxMeasurementUnit::Ratio, MBoxChannelScope::StereoPair, m_id,
                          MBoxAggregationRule::Correlation, missing);
            sink.declare (MBoxMeasurementType::StereoWidth, MBoxMeasurementUnit::Ratio, MBoxChannelScope::StereoPair, m_id,
                          MBoxAggregationRule::Ratio, missing);
            sink.declare (MBoxMeasurementType::StereoBalance, MBoxMeasurementUnit::Db, MBoxChannelScope::StereoPair, m_id,
                          MBoxAggregationRule::RatioDb, missing);
            reset();
        }

        void reset() override
        {
            m_count = 0;
            m_lr = m_ll = m_rr = m_mm = m_ss = 0.0;
        }

        void process (const MBoxAudioView& audio, MBoxAnalysisResultAccumulator& sink) override
        {
            if (! m_stereo)
                return;

            const auto* left = audio.m_channels[0];
            const auto* right = audio.m_channels[1];

            for (int i = 0; i < audio.m_numFrames; ++i)
            {
                if (m_count == 0)
                    m_windowStart = audio.m_startSample + i;

                const double l = left[i], r = right[i];
                const auto mid = 0.5 * (l + r), side = 0.5 * (l - r);
                m_lr += l * r;
                m_ll += l * l;
                m_rr += r * r;
                m_mm += mid * mid;
                m_ss += side * side;

                if (++m_count == m_window)
                    emit (sink);
            }
        }

        void finalize (MBoxAnalysisResultAccumulator& sink) override
        {
            if (m_count > 0)
                emit (sink);
        }

    private:
        void emit (MBoxAnalysisResultAccumulator& sink)
        {
            const auto end = m_windowStart + m_count;
            const auto scope = MBoxChannelScope::StereoPair;
            sink.add ({ MBoxMeasurementType::StereoCorrelation, scope, m_id, m_windowStart, end, m_lr, m_ll, m_rr });
            sink.add ({ MBoxMeasurementType::StereoWidth, scope, m_id, m_windowStart, end, m_ss, m_mm });
            sink.add ({ MBoxMeasurementType::StereoBalance, scope, m_id, m_windowStart, end, m_ll, m_rr });
            reset();
        }

        MBoxAnalysisAlgorithmConfiguration m_config;
        std::int64_t m_id;
        bool m_stereo { false };
        int m_window { 17640 }, m_count { 0 };
        std::int64_t m_windowStart { 0 };
        double m_lr { 0.0 }, m_ll { 0.0 }, m_rr { 0.0 }, m_mm { 0.0 }, m_ss { 0.0 };
    };
}

//==============================================================================
std::optional<std::pair<double, double>> estimatePitchYin (const float* x, int windowSize, int tauMin, int tauMax, double sampleRate,
                                                           std::vector<float>& work)
{
    if (tauMax <= tauMin + 2 || windowSize < 2)
        return std::nullopt;

    work.resize ((size_t) tauMax + 1);
    work[0] = 1.0f;
    double running = 0.0;

    // Cumulative mean normalised difference
    for (int tau = 1; tau <= tauMax; ++tau)
    {
        double d = 0.0;

        for (int j = 0; j < windowSize; ++j)
        {
            const auto delta = (double) x[j] - x[j + tau];
            d += delta * delta;
        }

        running += d;
        work[(size_t) tau] = running > 0.0 ? (float) (d * tau / running) : 1.0f;
    }

    int best = -1;

    for (int tau = tauMin; tau < tauMax; ++tau)
    {
        if (work[(size_t) tau] < 0.15f)
        {
            while (tau + 1 < tauMax && work[(size_t) tau + 1] < work[(size_t) tau])
                ++tau;

            best = tau;
            break;
        }
    }

    if (best < 0)
        best = (int) std::distance (work.begin(), std::min_element (work.begin() + tauMin, work.begin() + tauMax));

    // Parabolic interpolation around the minimum
    double refined = best;

    if (best > 1 && best < tauMax)
    {
        const double a = work[(size_t) best - 1], b = work[(size_t) best], c = work[(size_t) best + 1];
        const auto denominator = a - 2.0 * b + c;

        if (std::abs (denominator) > 1.0e-12)
            refined += juce::jlimit (-1.0, 1.0, 0.5 * (a - c) / denominator);
    }

    const auto confidence = juce::jlimit (0.0, 1.0, 1.0 - (double) work[(size_t) best]);
    return std::pair { sampleRate / refined, confidence };
}

std::vector<std::unique_ptr<MBoxAnalysisAlgorithm>> createAnalysisAlgorithms (const MBoxAnalysisProfile& profile)
{
    std::vector<std::unique_ptr<MBoxAnalysisAlgorithm>> algorithms;
    std::vector<FftAlgorithm*> ffts;
    std::vector<std::pair<SpectrumConsumer*, int>> consumers;   // and the FFT size they want (0: the first)
    std::int64_t index = 0;

    for (const auto& c : profile.m_algorithmConfigurations)
    {
        ++index;

        if (! c.m_enabled)
            continue;

        // Unsaved profiles (tests, previews) still get distinct ids
        const auto id = c.m_algorithmConfigurationId != 0 ? c.m_algorithmConfigurationId : -index;

        switch (c.m_algorithmType)
        {
            case MBoxAnalysisAlgorithmType::Level:        algorithms.push_back (std::make_unique<LevelAlgorithm> (c, id)); break;
            case MBoxAnalysisAlgorithmType::TruePeak:     algorithms.push_back (std::make_unique<TruePeakAlgorithm> (c, id)); break;
            case MBoxAnalysisAlgorithmType::Loudness:     algorithms.push_back (std::make_unique<LoudnessAlgorithm> (c, id)); break;
            case MBoxAnalysisAlgorithmType::DynamicRange: algorithms.push_back (std::make_unique<DynamicRangeAlgorithm> (c, id)); break;
            case MBoxAnalysisAlgorithmType::Pitch:        algorithms.push_back (std::make_unique<PitchAlgorithm> (c, id)); break;
            case MBoxAnalysisAlgorithmType::Harmonic:     algorithms.push_back (std::make_unique<HarmonicAlgorithm> (c, id)); break;
            case MBoxAnalysisAlgorithmType::Transient:    algorithms.push_back (std::make_unique<TransientAlgorithm> (c, id)); break;
            case MBoxAnalysisAlgorithmType::NoiseFloor:   algorithms.push_back (std::make_unique<NoiseFloorAlgorithm> (c, id)); break;
            case MBoxAnalysisAlgorithmType::Stereo:       algorithms.push_back (std::make_unique<StereoAlgorithm> (c, id)); break;

            case MBoxAnalysisAlgorithmType::FFT:
            {
                auto fft = std::make_unique<FftAlgorithm> (c, id);
                ffts.push_back (fft.get());
                algorithms.push_back (std::move (fft));
                break;
            }

            case MBoxAnalysisAlgorithmType::FrequencyBand:
            {
                auto bands = std::make_unique<FrequencyBandAlgorithm> (c, id);
                consumers.emplace_back (bands.get(), c.m_fftSize);
                algorithms.push_back (std::move (bands));
                break;
            }

            case MBoxAnalysisAlgorithmType::Spectral:
            {
                auto spectral = std::make_unique<SpectralAlgorithm> (c, id);
                consumers.emplace_back (spectral.get(), c.m_fftSize);
                algorithms.push_back (std::move (spectral));
                break;
            }

            case MBoxAnalysisAlgorithmType::CrossTrack:
                break;   // cross-track analyses aren't per-tap algorithms
        }
    }

    for (auto& [consumer, size] : consumers)
    {
        for (auto* fft : ffts)
        {
            if (size == 0 || fft->getFftSize() == size)
            {
                fft->addConsumer (consumer);
                break;
            }
        }
    }

    return algorithms;
}
