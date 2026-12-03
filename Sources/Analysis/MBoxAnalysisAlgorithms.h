#pragma once

#include "MBoxAnalysisAccumulator.h"

#include <juce_dsp/juce_dsp.h>

//==============================================================================
// The DSP measurement algorithms (spec §10). They know nothing about songs, tracks, SQL or TCP:
// they read audio and report observations to an accumulator. Instrument-specific behaviour
// comes from the profile's settings, not from separate implementations.
//
// Each instance belongs to one tap's context (its own filter, window and FFT state), and runs
// on the analysis worker thread only. Allocation happens in prepare().
//
// Conventions (Docs/AnalysisEnginePlan.md §6):
// - Stereo signals are measured "stereoPair": peaks are the higher channel, energies the mean
//   of both channels' mean squares. Mono signals are "mono".
// - Spectra are one-sided, averaged in linear power over the channels, amplitude-corrected:
//   a full-scale sine centred on a bin reads 1.0 there. Band energies are mean squares
//   (energy-corrected), so a full-scale sine's band reads -3.01 dB like its RMS.
// - Loudness follows ITU-R BS.1770-4 (K-weighting, 400 ms blocks with 75 % overlap, gating),
//   the loudness range EBU Tech 3342. A mono signal is weighted 1.0 (no dual-mono correction).
//==============================================================================

// A block of captured audio: m_startSample is the song frame of its first sample
struct MBoxAudioView
{
    const float* const* m_channels { nullptr };
    int m_numChannels { 0 };
    int m_numFrames { 0 };
    std::int64_t m_startSample { 0 };
};

class MBoxAnalysisAlgorithm
{
public:
    virtual ~MBoxAnalysisAlgorithm() = default;

    // Allocates the state and declares the measurements to the accumulator
    virtual void prepare (double sampleRate, int numChannels, MBoxAnalysisResultAccumulator& sink) = 0;
    // Forgets the audio history (after a discontinuity: windows never span a gap)
    virtual void reset() = 0;
    // Consecutive audio blocks
    virtual void process (const MBoxAudioView& audio, MBoxAnalysisResultAccumulator& sink) = 0;
    // The end of the range: reports what's pending (a partial window, an onset's decay)
    virtual void finalize (MBoxAnalysisResultAccumulator& sink) = 0;
};

// Creates the algorithms of a profile for a tap, sharing each FFT between the algorithms using
// it (bands, spectral). Disabled algorithms are skipped.
std::vector<std::unique_ptr<MBoxAnalysisAlgorithm>> createAnalysisAlgorithms (const MBoxAnalysisProfile& profile);

// One YIN pitch estimate (de Cheveigné & Kawahara 2002) over a window, for the pitch and
// harmonic algorithms and the tests. tauMin/tauMax in samples; returns (frequency, confidence)
// or nothing when no period is found.
std::optional<std::pair<double, double>> estimatePitchYin (const float* samples, int windowSize, int tauMin, int tauMax,
                                                           double sampleRate, std::vector<float>& work);
