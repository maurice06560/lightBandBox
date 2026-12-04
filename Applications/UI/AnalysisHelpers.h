#pragma once

#include "UIHelpers.h"

#include <Analysis/MBoxAnalysisTypes.h>

#include <cmath>

//==============================================================================
// Display names and formatting for the analysis UI (Docs/AnalysisUIPlan.md): instruments,
// capture points, measurements and their units, and the colours of the sources in graphs.
//==============================================================================
namespace AnalysisHelpers
{
    /** "Kick", "Distorted guitar", "Generic" (unknown), "Mix bus". */
    inline juce::String instrumentName (MBoxInstrumentType type)
    {
        switch (type)
        {
            case MBoxInstrumentType::Unknown:         return "Generic";
            case MBoxInstrumentType::Bass:            return "Bass";
            case MBoxInstrumentType::Guitar:          return "Guitar";
            case MBoxInstrumentType::CleanGuitar:     return "Clean guitar";
            case MBoxInstrumentType::DistortedGuitar: return "Distorted guitar";
            case MBoxInstrumentType::AcousticGuitar:  return "Acoustic guitar";
            case MBoxInstrumentType::LeadVocal:       return "Lead vocal";
            case MBoxInstrumentType::BackingVocal:    return "Backing vocal";
            case MBoxInstrumentType::Kick:            return "Kick";
            case MBoxInstrumentType::Snare:           return "Snare";
            case MBoxInstrumentType::Tom:             return "Tom";
            case MBoxInstrumentType::HiHat:           return "Hi-hat";
            case MBoxInstrumentType::Overhead:        return "Overhead";
            case MBoxInstrumentType::Room:            return "Room";
            case MBoxInstrumentType::Synth:           return "Synth";
            case MBoxInstrumentType::Keys:            return "Keys";
            case MBoxInstrumentType::BackingTrack:    return "Backing track";
            case MBoxInstrumentType::Click:           return "Click";
            case MBoxInstrumentType::MixBus:          return "Mix bus";
        }

        return "Generic";
    }

    /** The instrument groups of the Track tab's dropdown and the Profiles window, in order.
        Generic and the mix bus aren't in any.
    */
    struct InstrumentGroup
    {
        juce::String m_name;
        std::vector<MBoxInstrumentType> m_types;
    };

    inline const std::vector<InstrumentGroup>& instrumentGroups()
    {
        using T = MBoxInstrumentType;
        static const std::vector<InstrumentGroup> groups {
            { "Guitars", { T::Guitar, T::CleanGuitar, T::DistortedGuitar, T::AcousticGuitar } },
            { "Bass", { T::Bass } },
            { "Drums", { T::Kick, T::Snare, T::Tom, T::HiHat, T::Overhead, T::Room } },
            { "Vocals", { T::LeadVocal, T::BackingVocal } },
            { "Keys and synth", { T::Keys, T::Synth } },
            { "Other", { T::BackingTrack, T::Click } },
        };
        return groups;
    }

    /** "Input", "Slot", "Inserts", "WAV", "Master". */
    inline juce::String pointName (MBoxAnalysisPoint point)
    {
        switch (point)
        {
            case MBoxAnalysisPoint::DIInput:           return "Input";
            case MBoxAnalysisPoint::PostBankSlot:      return "Slot";
            case MBoxAnalysisPoint::WAVSource:         return "WAV";
            case MBoxAnalysisPoint::PostTrackInserts:  return "Inserts";
            case MBoxAnalysisPoint::PostFader:         return "Fader";
            case MBoxAnalysisPoint::PostSubmixInserts: return "Submix";
            case MBoxAnalysisPoint::PostMasterInserts: return "Master";
        }

        return {};
    }

    /** What a point measures, for tooltips. */
    inline juce::String pointDescription (MBoxAnalysisPoint point)
    {
        switch (point)
        {
            case MBoxAnalysisPoint::DIInput:           return "the input as it arrives, before any effect";
            case MBoxAnalysisPoint::PostBankSlot:      return "after the bank slot's effects";
            case MBoxAnalysisPoint::WAVSource:         return "the WAV as played";
            case MBoxAnalysisPoint::PostTrackInserts:  return "after the track's inserts: what it puts into the mix";
            case MBoxAnalysisPoint::PostFader:         return "after the fader";
            case MBoxAnalysisPoint::PostSubmixInserts: return "after a submix's inserts";
            case MBoxAnalysisPoint::PostMasterInserts: return "the bus master, after its inserts";
        }

        return {};
    }

    //==========================================================================
    // Measurements
    inline juce::String measurementName (MBoxMeasurementType type)
    {
        using M = MBoxMeasurementType;

        switch (type)
        {
            case M::SamplePeak:           return "Sample peak";
            case M::TruePeak:             return "True peak";
            case M::Rms:                  return "RMS";
            case M::CrestFactor:          return "Crest factor";
            case M::DcOffset:             return "DC offset";
            case M::ClippedSamples:       return "Clipped samples";
            case M::ClipEvents:           return "Clip events";
            case M::MomentaryLoudness:    return "Momentary loudness";
            case M::ShortTermLoudness:    return "Short-term loudness";
            case M::IntegratedLoudness:   return "Integrated loudness";
            case M::LoudnessRange:        return "Loudness range";
            case M::DynamicRange:         return "Dynamic range";
            case M::PeakToLoudnessRatio:  return "Peak to loudness";
            case M::SpectralCentroid:     return "Spectral centroid";
            case M::SpectralFlatness:     return "Spectral flatness";
            case M::SpectralRolloff:      return "Spectral rolloff";
            case M::SpectralFlux:         return "Spectral flux";
            case M::FundamentalFrequency: return "Pitch (f0)";
            case M::PitchConfidence:      return "Pitch confidence";
            case M::PitchDeviation:       return "Pitch deviation";
            case M::OnsetCount:           return "Onsets";
            case M::AttackTime:           return "Attack time";
            case M::DecayTime:            return "Decay time";
            case M::HarmonicToNoiseRatio: return "Harmonic to noise";
            case M::OddEvenHarmonicRatio: return "Odd / even harmonics";
            case M::NoiseFloor:           return "Noise floor";
            case M::SignalToNoiseRatio:   return "Signal to noise";
            case M::StereoCorrelation:    return "Stereo correlation";
            case M::StereoWidth:          return "Stereo width";
            case M::StereoBalance:        return "Stereo balance";
            case M::Discontinuities:      return "Discontinuities";
            case M::BandOverlap:          return "Band overlap";
            case M::SpectralCorrelation:  return "Spectral correlation";
        }

        return {};
    }

    struct MeasurementGroup
    {
        juce::String m_name;
        std::vector<MBoxMeasurementType> m_types;
    };

    /** The Timeline's measurement picker, by group. */
    inline const std::vector<MeasurementGroup>& measurementGroups()
    {
        using M = MBoxMeasurementType;
        static const std::vector<MeasurementGroup> groups {
            { "Level", { M::SamplePeak, M::TruePeak, M::Rms, M::DcOffset, M::ClippedSamples } },
            { "Loudness", { M::MomentaryLoudness, M::ShortTermLoudness, M::IntegratedLoudness, M::LoudnessRange } },
            { "Dynamics", { M::CrestFactor, M::DynamicRange, M::PeakToLoudnessRatio, M::OnsetCount, M::AttackTime, M::DecayTime,
                            M::NoiseFloor, M::SignalToNoiseRatio } },
            { "Spectral", { M::SpectralCentroid, M::SpectralRolloff, M::SpectralFlatness, M::SpectralFlux, M::HarmonicToNoiseRatio,
                            M::OddEvenHarmonicRatio } },
            { "Pitch", { M::FundamentalFrequency, M::PitchConfidence, M::PitchDeviation } },
            { "Stereo", { M::StereoCorrelation, M::StereoWidth, M::StereoBalance } },
        };
        return groups;
    }

    inline juce::String unitText (MBoxMeasurementUnit unit)
    {
        switch (unit)
        {
            case MBoxMeasurementUnit::Dbfs:    return "dBFS";
            case MBoxMeasurementUnit::Dbtp:    return "dBTP";
            case MBoxMeasurementUnit::Lufs:    return "LUFS";
            case MBoxMeasurementUnit::Lu:      return "LU";
            case MBoxMeasurementUnit::Db:      return "dB";
            case MBoxMeasurementUnit::Hz:      return "Hz";
            case MBoxMeasurementUnit::Seconds: return "s";
            case MBoxMeasurementUnit::Ratio:   return {};
            case MBoxMeasurementUnit::Count:   return {};
            case MBoxMeasurementUnit::Cents:   return "cents";
        }

        return {};
    }

    /** A number with a fixed count of decimals (juce::String (double, 0) doesn't round). */
    inline juce::String number (double value, int decimals)
    {
        return decimals <= 0 ? juce::String (juce::roundToInt (value)) : juce::String (value, decimals);
    }

    /** A value with its unit, rounded for reading: "-6.0 dBFS", "1.2 kHz", "12 ms", "0.85". */
    inline juce::String valueText (double value, MBoxMeasurementUnit unit)
    {
        if (! std::isfinite (value))
            return "-";

        switch (unit)
        {
            case MBoxMeasurementUnit::Dbfs:
            case MBoxMeasurementUnit::Dbtp:
            case MBoxMeasurementUnit::Lufs:
                return value <= analysisSilenceFloorDb + 1.0 ? juce::String (juce::CharPointer_UTF8 ("-\xe2\x88\x9e ")) + unitText (unit)
                                                             : juce::String (value, 1) + " " + unitText (unit);
            case MBoxMeasurementUnit::Lu:
            case MBoxMeasurementUnit::Db:
                return juce::String (value, 1) + " " + unitText (unit);
            case MBoxMeasurementUnit::Hz:
                return value >= 1000.0 ? juce::String (value / 1000.0, 2) + " kHz" : number (value, value < 100.0 ? 1 : 0) + " Hz";
            case MBoxMeasurementUnit::Seconds:
                return value < 1.0 ? juce::String (value * 1000.0, 1) + " ms" : juce::String (value, 2) + " s";
            case MBoxMeasurementUnit::Count:
                return juce::String (juce::roundToInt (value));
            case MBoxMeasurementUnit::Cents:
                return juce::String (value, 1) + " cents";
            case MBoxMeasurementUnit::Ratio:
                return juce::String (value, 2);
        }

        return juce::String (value, 2);
    }

    /** "Valid", "Insufficient data", ... */
    inline juce::String qualityName (MBoxAnalysisQuality quality)
    {
        switch (quality)
        {
            case MBoxAnalysisQuality::Valid:            return "Valid";
            case MBoxAnalysisQuality::InsufficientData: return "Insufficient data";
            case MBoxAnalysisQuality::NotApplicable:    return "Not applicable";
            case MBoxAnalysisQuality::Discontinuous:    return "Discontinuous: samples were dropped";
            case MBoxAnalysisQuality::Incomplete:       return "Incomplete: stopped early";
            case MBoxAnalysisQuality::Invalid:          return "Invalid";
        }

        return {};
    }

    /** The first measurement of a type in a list, or nullptr. */
    inline const MBoxMeasurement* find (const std::vector<MBoxMeasurement>& list, MBoxMeasurementType type)
    {
        for (const auto& m : list)
            if (m.m_measurementType == type)
                return &m;

        return nullptr;
    }

    //==========================================================================
    /** Eight distinct source colours, readable on the dark theme; index wraps. */
    inline juce::Colour sourceColour (int index)
    {
        static const juce::Colour colours[] { juce::Colour (0xff5fb6ee), juce::Colour (0xffe0786a), juce::Colour (0xffe9c046),
                                              juce::Colour (0xff4fc08a), juce::Colour (0xffb08ae6), juce::Colour (0xfff0a05a),
                                              juce::Colour (0xffe57fb5), juce::Colour (0xffd9dde6) };
        return colours[(size_t) ((index % 8) + 8) % 8];
    }

    /** "5 Dec 14:32" from the library's ISO 8601 UTC time, in local time. */
    inline juce::String dateText (const std::string& iso)
    {
        const auto time = juce::Time::fromISO8601 (juce::String (iso));

        if (time.toMilliseconds() == 0)
            return juce::String (iso);

        return time.formatted ("%d %b %H:%M");
    }
}
