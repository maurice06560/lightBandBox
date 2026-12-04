#include "MBoxAnalysisTypes.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <string>
#include <vector>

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

//==============================================================================
MBoxInstrumentType suggestInstrumentType (const std::string& trackName)
{
    // Words: runs of letters or of digits, lower-cased ("Gtr1-Dist" -> gtr, 1, dist)
    std::vector<std::string> words;
    std::string word;
    int kind = 0;   // 0: none, 1: letters, 2: digits

    for (const auto c : trackName)
    {
        const auto u = (unsigned char) c;
        const auto k = std::isalpha (u) ? 1 : std::isdigit (u) ? 2 : 0;

        if (k != kind && ! word.empty())
            words.push_back (std::move (word)), word.clear();

        kind = k;

        if (k != 0)
            word.push_back ((char) std::tolower (u));
    }

    if (! word.empty())
        words.push_back (std::move (word));

    auto has = [&] (std::initializer_list<const char*> candidates)
    {
        return std::any_of (words.begin(), words.end(), [&] (const std::string& w)
        {
            return std::any_of (candidates.begin(), candidates.end(), [&] (const char* candidate) { return w == candidate; });
        });
    };

    const auto vocal = has ({ "vox", "vocal", "vocals", "voc", "voice", "vx" });
    const auto backing = has ({ "backing", "bkg", "bgv", "bgvs", "bv", "bvs", "choir", "harmony", "harmonies" });
    const auto guitar = has ({ "gtr", "gtrs", "guitar", "guitars", "guit", "gt" });

    if (has ({ "click", "cue", "cues", "clic" }))                        return MBoxInstrumentType::Click;
    if (vocal || has ({ "bv", "bvs", "bgv", "bgvs", "choir" }))          return backing ? MBoxInstrumentType::BackingVocal : MBoxInstrumentType::LeadVocal;
    if (has ({ "bt", "playback", "playbacks", "stems" }) || (backing && has ({ "track", "tracks", "trk" })))
        return MBoxInstrumentType::BackingTrack;
    if (has ({ "kick", "kik", "kck", "bd" }) || (has ({ "bass" }) && has ({ "drum" })))
        return MBoxInstrumentType::Kick;
    if (has ({ "snare", "snr", "sn", "sd" }))                            return MBoxInstrumentType::Snare;
    if (has ({ "tom", "toms", "ft", "rack" }))                           return MBoxInstrumentType::Tom;
    if (has ({ "hh", "hat", "hats", "hihat", "hihats" }))                return MBoxInstrumentType::HiHat;
    if (has ({ "oh", "ohs", "overhead", "overheads", "ovh" }))           return MBoxInstrumentType::Overhead;
    if (has ({ "room", "rooms", "amb", "ambience" }))                    return MBoxInstrumentType::Room;
    if (has ({ "bass", "bss", "bas", "sub" }))                           return MBoxInstrumentType::Bass;

    if (guitar || has ({ "acoustic", "acou" }))
    {
        if (has ({ "dist", "distortion", "distorted", "crunch", "drive", "od", "lead", "heavy", "fuzz" }))
            return MBoxInstrumentType::DistortedGuitar;
        if (has ({ "clean", "cln" }))
            return MBoxInstrumentType::CleanGuitar;
        if (has ({ "ac", "aco", "acou", "acoustic", "acc" }))
            return MBoxInstrumentType::AcousticGuitar;

        return MBoxInstrumentType::Guitar;
    }

    if (has ({ "synth", "synths", "syn", "pad", "pads", "arp", "lead" }) && ! guitar)
        return MBoxInstrumentType::Synth;
    if (has ({ "keys", "key", "kbd", "piano", "pno", "organ", "rhodes", "wurli", "ep", "clav" }))
        return MBoxInstrumentType::Keys;

    return MBoxInstrumentType::Unknown;
}

//==============================================================================
std::vector<MBoxFrequencyBand> getAnalysisMixBands()
{
    // Roughly octaves, named as mixing engineers talk about them
    return { { 1, "Sub", 20.0, 60.0 },         { 2, "Low", 60.0, 120.0 },          { 3, "LowMid", 120.0, 250.0 },
             { 4, "Mud", 250.0, 500.0 },       { 5, "Mid", 500.0, 1000.0 },        { 6, "UpperMid", 1000.0, 2000.0 },
             { 7, "Presence", 2000.0, 4000.0 }, { 8, "Bite", 4000.0, 8000.0 },     { 9, "Brilliance", 8000.0, 12000.0 },
             { 10, "Air", 12000.0, 20000.0 } };
}
