#include "MBoxAnalysisTypes.h"

#include <array>
#include <cstring>
#include <iterator>

namespace
{
    // Names in enumerator order. A missing or extra name fails to compile (the array size).
    template <typename Enum, std::size_t N>
    const char* nameOf (const std::array<const char*, N>& names, Enum value)
    {
        const auto index = (std::size_t) value;
        return index < N ? names[index] : "";
    }

    template <typename Enum, std::size_t N>
    bool valueOf (const std::array<const char*, N>& names, const std::string& text, Enum& result)
    {
        for (std::size_t i = 0; i < N; ++i)
        {
            if (text == names[i])
            {
                result = (Enum) i;
                return true;
            }
        }

        return false;
    }

    constexpr std::array<const char*, 19> instrumentNames { "unknown", "bass", "guitar", "cleanGuitar", "distortedGuitar", "acousticGuitar",
                                                            "leadVocal", "backingVocal", "kick", "snare", "tom", "hiHat", "overhead", "room",
                                                            "synth", "keys", "backingTrack", "click", "mixBus" };
    constexpr std::array<const char*, 4> sourceNames { "physicalTrack", "audioTrack", "submix", "master" };
    constexpr std::array<const char*, 7> pointNames { "diInput", "wavSource", "postBankSlot", "postTrackInserts",
                                                      "postFader", "postSubmixInserts", "postMasterInserts" };
    constexpr std::array<const char*, 13> algorithmNames { "level", "truePeak", "fft", "frequencyBand", "loudness", "dynamicRange",
                                                           "pitch", "transient", "harmonic", "spectral", "stereo", "noiseFloor", "crossTrack" };
    constexpr std::array<const char*, 6> aggregationNames { "timeInterval", "tickInterval", "beat", "measure", "songSection", "completeRange" };
    constexpr std::array<const char*, 5> unitIntervalNames { "seconds", "ticks", "beats", "measures", "none" };
    constexpr std::array<const char*, 10> stateNames { "idle", "preparing", "ready", "capturing", "draining", "finalizing",
                                                       "persisting", "completed", "cancelled", "failed" };
    constexpr std::array<const char*, 6> qualityNames { "valid", "insufficientData", "notApplicable", "discontinuous", "incomplete", "invalid" };
    constexpr std::array<const char*, 4> windowNames { "rectangular", "hann", "hamming", "blackman" };
    constexpr std::array<const char*, 33> measurementNames {
        "samplePeak", "truePeak", "rms", "crestFactor", "dcOffset", "clippedSamples", "clipEvents",
        "momentaryLoudness", "shortTermLoudness", "integratedLoudness", "loudnessRange",
        "dynamicRange", "peakToLoudnessRatio",
        "spectralCentroid", "spectralFlatness", "spectralRolloff", "spectralFlux",
        "fundamentalFrequency", "pitchConfidence", "pitchDeviation",
        "onsetCount", "attackTime", "decayTime",
        "harmonicToNoiseRatio", "oddEvenHarmonicRatio",
        "noiseFloor", "signalToNoiseRatio",
        "stereoCorrelation", "stereoWidth", "stereoBalance",
        "discontinuities",
        "bandOverlap", "spectralCorrelation" };
    constexpr std::array<const char*, 10> unitNames { "dBFS", "dBTP", "LUFS", "LU", "dB", "Hz", "s", "ratio", "count", "cents" };
    constexpr std::array<const char*, 6> scopeNames { "mono", "left", "right", "mid", "side", "stereoPair" };
    constexpr std::array<const char*, 4> representationNames { "linearPower", "linearMagnitude", "powerSpectralDensity", "dbPower" };

    static_assert ((std::size_t) MBoxInstrumentType::MixBus + 1 == instrumentNames.size());
    static_assert ((std::size_t) MBoxAnalysisPoint::PostMasterInserts + 1 == pointNames.size());
    static_assert ((std::size_t) MBoxAnalysisAlgorithmType::CrossTrack + 1 == algorithmNames.size());
    static_assert ((std::size_t) MBoxAnalysisState::Failed + 1 == stateNames.size());
    static_assert ((std::size_t) MBoxMeasurementType::SpectralCorrelation + 1 == measurementNames.size());
    static_assert ((std::size_t) MBoxMeasurementUnit::Cents + 1 == unitNames.size());
    static_assert ((std::size_t) MBoxChannelScope::StereoPair + 1 == scopeNames.size());
}

const char* toString (MBoxInstrumentType v)          { return nameOf (instrumentNames, v); }
const char* toString (MBoxAnalysisSourceType v)      { return nameOf (sourceNames, v); }
const char* toString (MBoxAnalysisPoint v)           { return nameOf (pointNames, v); }
const char* toString (MBoxAnalysisAlgorithmType v)   { return nameOf (algorithmNames, v); }
const char* toString (MBoxAnalysisAggregationMode v) { return nameOf (aggregationNames, v); }
const char* toString (MBoxAggregationUnit v)         { return nameOf (unitIntervalNames, v); }
const char* toString (MBoxAnalysisState v)           { return nameOf (stateNames, v); }
const char* toString (MBoxAnalysisQuality v)         { return nameOf (qualityNames, v); }
const char* toString (MBoxAnalysisWindowFunction v)  { return nameOf (windowNames, v); }
const char* toString (MBoxMeasurementType v)         { return nameOf (measurementNames, v); }
const char* toString (MBoxMeasurementUnit v)         { return nameOf (unitNames, v); }
const char* toString (MBoxChannelScope v)            { return nameOf (scopeNames, v); }
const char* toString (MBoxSpectrumRepresentation v)  { return nameOf (representationNames, v); }

bool fromString (const std::string& t, MBoxInstrumentType& r)          { return valueOf (instrumentNames, t, r); }
bool fromString (const std::string& t, MBoxAnalysisSourceType& r)      { return valueOf (sourceNames, t, r); }
bool fromString (const std::string& t, MBoxAnalysisPoint& r)           { return valueOf (pointNames, t, r); }
bool fromString (const std::string& t, MBoxAnalysisAlgorithmType& r)   { return valueOf (algorithmNames, t, r); }
bool fromString (const std::string& t, MBoxAnalysisAggregationMode& r) { return valueOf (aggregationNames, t, r); }
bool fromString (const std::string& t, MBoxAggregationUnit& r)         { return valueOf (unitIntervalNames, t, r); }
bool fromString (const std::string& t, MBoxAnalysisState& r)           { return valueOf (stateNames, t, r); }
bool fromString (const std::string& t, MBoxAnalysisQuality& r)         { return valueOf (qualityNames, t, r); }
bool fromString (const std::string& t, MBoxAnalysisWindowFunction& r)  { return valueOf (windowNames, t, r); }
bool fromString (const std::string& t, MBoxMeasurementType& r)         { return valueOf (measurementNames, t, r); }
bool fromString (const std::string& t, MBoxMeasurementUnit& r)         { return valueOf (unitNames, t, r); }
bool fromString (const std::string& t, MBoxChannelScope& r)            { return valueOf (scopeNames, t, r); }
bool fromString (const std::string& t, MBoxSpectrumRepresentation& r)  { return valueOf (representationNames, t, r); }
