#pragma once

#include "MBoxAnalysisTypes.h"

#include <juce_core/juce_core.h>

//==============================================================================
// JSON conversions of the analysis types, shared by the database (snapshots, parameter
// columns), the built-in profile seed and the TCP server.
//
// - Enums are written by name (toString in MBoxAnalysisTypes.h).
// - A missing value is written as null; NaN and infinities never appear.
// - Readers validate types and ranges and reject unknown keys, so a typo in a profile isn't
//   silently ignored. They leave the output in an unspecified state on failure.
//==============================================================================
namespace MBoxAnalysisJson
{
    // A JSON number, or null when the value is missing or not finite
    juce::var number (double value);
    juce::var number (const std::optional<double>& value);
    juce::var number (const std::optional<std::int64_t>& value);

    //==========================================================================
    // Profiles
    juce::var toJson (const MBoxAnalysisAlgorithmParameters& parameters, MBoxAnalysisAlgorithmType type);
    juce::Result parametersFromJson (const juce::var& json, MBoxAnalysisAlgorithmType type, MBoxAnalysisAlgorithmParameters& parameters);

    juce::var toJson (const MBoxFrequencyBand& band);
    juce::var toJson (const MBoxAnalysisAlgorithmConfiguration& algorithm);
    juce::Result fromJson (const juce::var& json, MBoxAnalysisAlgorithmConfiguration& algorithm);

    // A profile. On reading, a profile-level "frequencyBands" array is given to every
    // frequencyBand algorithm that has no bands of its own (a shorthand for authoring).
    juce::var toJson (const MBoxAnalysisProfile& profile);
    juce::Result fromJson (const juce::var& json, MBoxAnalysisProfile& profile);

    // Checks a profile's consistency: a name, applicable points, valid FFT sizes, bands within
    // (0, Nyquist], algorithms that need an FFT having one, parameter ranges
    juce::Result validate (const MBoxAnalysisProfile& profile, double sampleRate);

    //==========================================================================
    // Configuration
    juce::var toJson (const MBoxAnalysisAggregationConfiguration& aggregation);
    juce::Result fromJson (const juce::var& json, MBoxAnalysisAggregationConfiguration& aggregation);
    juce::var toJson (const MBoxAnalysisTapConfiguration& tap);
    juce::Result fromJson (const juce::var& json, MBoxAnalysisTapConfiguration& tap);
    juce::var toJson (const MBoxCrossTrackAnalysisConfiguration& crossTrack);
    juce::Result fromJson (const juce::var& json, MBoxCrossTrackAnalysisConfiguration& crossTrack);
    juce::var toJson (const MBoxAnalysisConfiguration& configuration);
    juce::Result fromJson (const juce::var& json, MBoxAnalysisConfiguration& configuration);

    //==========================================================================
    // Results. Spectra are written with their bins as base64 little-endian float32
    // ("encoding": "f32le-base64") when withBins is true, and without bins otherwise.
    juce::var toJson (const MBoxMeasurement& measurement);
    juce::var toJson (const MBoxFrequencyBandMeasurement& band);
    juce::var toJson (const MBoxSpectrumMeasurement& spectrum, bool withBins);
    juce::var toJson (const MBoxAnalysisFrame& frame);
    juce::var toJson (const MBoxAnalysisSummary& summary);
    juce::var toJson (const MBoxAnalysisResult& result);
    juce::var toJson (const MBoxCrossTrackAnalysisResult& result);
    juce::var toJson (const MBoxAnalysisSessionInfo& session);
    juce::var toJson (const MBoxAnalysisProgress& progress);

    //==========================================================================
    // Spectrum bins as little-endian IEEE-754 float32, the database BLOB format
    juce::MemoryBlock binsToBlob (const std::vector<float>& bins);
    std::vector<float> blobToBins (const juce::MemoryBlock& blob);
    juce::String binsToBase64 (const std::vector<float>& bins);

    juce::String toCompactString (const juce::var& json);
}
