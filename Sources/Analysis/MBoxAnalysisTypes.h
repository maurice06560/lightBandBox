#pragma once

#include "mbox_export.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

//==============================================================================
// The public types of the audio analysis engine (Docs/AnalysisEnginePlan.md). They use std::
// types only, so MBoxCoreAudio.h stays free of JUCE.
//
// - Songs are identified by playlist name + song name, like everywhere else in the API.
// - Database ids are signed 64-bit (SQLite INTEGER); 0 means "not saved yet".
// - Enums are written in the database, JSON and the TCP protocol by their lowerCamel name
//   (toString / fromString below), never by their ordinal.
// - A measurement that couldn't be made has no value (std::nullopt, SQL NULL, JSON null) and a
//   quality saying why. Levels of digital silence are reported as silenceFloorDb, never -inf.
// - Positions are "bar.beat.division.tick" strings in configurations; sessions also record
//   ticks and sample frames (from the start of bar 1, at 44100 Hz).
//==============================================================================

// The value levels in dB take for digital silence (instead of -infinity)
constexpr double analysisSilenceFloorDb = -200.0;

enum class MBoxInstrumentType
{
    Unknown, Bass, Guitar, CleanGuitar, DistortedGuitar, AcousticGuitar,
    LeadVocal, BackingVocal, Kick, Snare, Tom, HiHat, Overhead, Room,
    Synth, Keys, BackingTrack, Click, MixBus
};

enum class MBoxAnalysisSourceType { PhysicalTrack, AudioTrack, Submix, Master };

// Where a tap captures. PostFader and PostSubmixInserts are reserved for later.
enum class MBoxAnalysisPoint
{
    DIInput,            // a physical track's input, before its bank slot
    WAVSource,          // an audio track's WAV as played, before its inserts
    PostBankSlot,       // a physical track after its bank slot chain
    PostTrackInserts,   // a track after its inserts in one mix bus, before its fader
    PostFader,
    PostSubmixInserts,
    PostMasterInserts   // a mix bus after its master chain, before its master volume
};

enum class MBoxAnalysisAlgorithmType
{
    Level, TruePeak, FFT, FrequencyBand, Loudness, DynamicRange,
    Pitch, Transient, Harmonic, Spectral, Stereo, NoiseFloor, CrossTrack
};

enum class MBoxAnalysisAggregationMode { TimeInterval, TickInterval, Beat, Measure, SongSection, CompleteRange };
enum class MBoxAggregationUnit { Seconds, Ticks, Beats, Measures, None };

enum class MBoxAnalysisState
{
    Idle, Preparing, Ready, Capturing, Draining, Finalizing, Persisting, Completed, Cancelled, Failed
};

enum class MBoxAnalysisQuality { Valid, InsufficientData, NotApplicable, Discontinuous, Incomplete, Invalid };
enum class MBoxAnalysisWindowFunction { Rectangular, Hann, Hamming, Blackman };

enum class MBoxMeasurementType
{
    SamplePeak, TruePeak, Rms, CrestFactor, DcOffset, ClippedSamples, ClipEvents,
    MomentaryLoudness, ShortTermLoudness, IntegratedLoudness, LoudnessRange,
    DynamicRange, PeakToLoudnessRatio,
    SpectralCentroid, SpectralFlatness, SpectralRolloff, SpectralFlux,
    FundamentalFrequency, PitchConfidence, PitchDeviation,
    OnsetCount, AttackTime, DecayTime,
    HarmonicToNoiseRatio, OddEvenHarmonicRatio,
    NoiseFloor, SignalToNoiseRatio,
    StereoCorrelation, StereoWidth, StereoBalance,
    Discontinuities,
    BandOverlap, SpectralCorrelation  // cross-track
};

enum class MBoxMeasurementUnit { Dbfs, Dbtp, Lufs, Lu, Db, Hz, Seconds, Ratio, Count, Cents };

// stereoPair: both channels of a stereo signal pooled (peaks: the higher one; energies: the mean)
enum class MBoxChannelScope { Mono, Left, Right, Mid, Side, StereoPair };

// linearPower is amplitude-corrected: a full-scale sine centred on a bin reads 1.0 (0 dBFS) there
enum class MBoxSpectrumRepresentation { LinearPower, LinearMagnitude, PowerSpectralDensity, DbPower };

//==============================================================================
// Name conversions (lowerCamel, e.g. "postTrackInserts"). fromString returns false, leaving
// the result untouched, for an unknown name.
//==============================================================================
MBOX_EXPORT const char* toString (MBoxInstrumentType);
MBOX_EXPORT const char* toString (MBoxAnalysisSourceType);
MBOX_EXPORT const char* toString (MBoxAnalysisPoint);
MBOX_EXPORT const char* toString (MBoxAnalysisAlgorithmType);
MBOX_EXPORT const char* toString (MBoxAnalysisAggregationMode);
MBOX_EXPORT const char* toString (MBoxAggregationUnit);
MBOX_EXPORT const char* toString (MBoxAnalysisState);
MBOX_EXPORT const char* toString (MBoxAnalysisQuality);
MBOX_EXPORT const char* toString (MBoxAnalysisWindowFunction);
MBOX_EXPORT const char* toString (MBoxMeasurementType);
MBOX_EXPORT const char* toString (MBoxMeasurementUnit);
MBOX_EXPORT const char* toString (MBoxChannelScope);
MBOX_EXPORT const char* toString (MBoxSpectrumRepresentation);

MBOX_EXPORT bool fromString (const std::string&, MBoxInstrumentType&);
MBOX_EXPORT bool fromString (const std::string&, MBoxAnalysisSourceType&);
MBOX_EXPORT bool fromString (const std::string&, MBoxAnalysisPoint&);
MBOX_EXPORT bool fromString (const std::string&, MBoxAnalysisAlgorithmType&);
MBOX_EXPORT bool fromString (const std::string&, MBoxAnalysisAggregationMode&);
MBOX_EXPORT bool fromString (const std::string&, MBoxAggregationUnit&);
MBOX_EXPORT bool fromString (const std::string&, MBoxAnalysisState&);
MBOX_EXPORT bool fromString (const std::string&, MBoxAnalysisQuality&);
MBOX_EXPORT bool fromString (const std::string&, MBoxAnalysisWindowFunction&);
MBOX_EXPORT bool fromString (const std::string&, MBoxMeasurementType&);
MBOX_EXPORT bool fromString (const std::string&, MBoxMeasurementUnit&);
MBOX_EXPORT bool fromString (const std::string&, MBoxChannelScope&);
MBOX_EXPORT bool fromString (const std::string&, MBoxSpectrumRepresentation&);

// The instrument a track name suggests, from whole words, case-insensitive: "Kick In" -> kick,
// "Gtr Clean L" -> cleanGuitar, "BVs" -> backingVocal. Unknown when no word matches.
MBOX_EXPORT MBoxInstrumentType suggestInstrumentType (const std::string& trackName);

//==============================================================================
// Configuration: profiles
//==============================================================================
struct MBOX_EXPORT MBoxFrequencyBand
{
    std::int64_t m_bandId { 0 };
    std::string m_name;
    double m_minFrequency { 0.0 };  // Hz, m_minFrequency < m_maxFrequency <= Nyquist
    double m_maxFrequency { 0.0 };
};

// Masking (cross-track) analyses compare their sources on one common set of bands, the "mix
// bands", which each source tap measures besides its profile's own. Those band measurements
// carry this algorithm id (the FFT added for a profile without one, the next id).
constexpr std::int64_t analysisMixBandsAlgorithmId = -1000;
constexpr std::int64_t analysisMixBandsFftAlgorithmId = -1001;
MBOX_EXPORT std::vector<MBoxFrequencyBand> getAnalysisMixBands();

// Typed parameters of an algorithm. Only the fields of its own type are used and saved.
struct MBOX_EXPORT MBoxAnalysisAlgorithmParameters
{
    double m_fftOverlap { 0.5 };                // fft: 0 to 0.95
    double m_pitchMinHz { 50.0 };               // pitch, harmonic
    double m_pitchMaxHz { 1000.0 };
    double m_pitchConfidence { 0.8 };           // 0 to 1: lower estimates are invalid
    double m_transientSensitivity { 0.5 };      // transient: 0 (few onsets) to 1 (many)
    double m_transientMinSeparation { 0.05 };   // seconds between two onsets
    double m_silenceThresholdDbfs { -50.0 };    // noiseFloor: quieter 50 ms windows are "quiet"
    double m_minQuietSeconds { 0.3 };           // noiseFloor: shortest quiet stretch measured
    int m_truePeakOversampling { 4 };           // truePeak: 2, 4 or 8
    double m_clipThresholdDbfs { -0.01 };       // level: samples at or above clip
    double m_rolloffFraction { 0.85 };          // spectral
    int m_harmonicCount { 8 };                  // harmonic: 2 to 32
};

struct MBOX_EXPORT MBoxAnalysisAlgorithmConfiguration
{
    std::int64_t m_algorithmConfigurationId { 0 };
    MBoxAnalysisAlgorithmType m_algorithmType { MBoxAnalysisAlgorithmType::Level };
    bool m_enabled { true };
    double m_windowSeconds { 0.0 };   // 0: the algorithm's default
    double m_hopSeconds { 0.0 };      // 0: the algorithm's default
    int m_fftSize { 0 };              // fft: a power of two from 256 to 32768. Others: the FFT they use (0: the first)
    MBoxAnalysisWindowFunction m_windowFunction { MBoxAnalysisWindowFunction::Hann };
    std::vector<MBoxFrequencyBand> m_frequencyBands;   // frequencyBand
    MBoxAnalysisAlgorithmParameters m_parameters;
};

struct MBOX_EXPORT MBoxAnalysisProfile
{
    std::int64_t m_profileId { 0 };
    int m_version { 0 };
    std::string m_key;                 // stable: "builtin.kick", "user.1003"
    std::string m_name;
    std::string m_description;
    MBoxInstrumentType m_instrumentType { MBoxInstrumentType::Unknown };
    std::vector<MBoxAnalysisPoint> m_applicableAnalysisPoints;
    std::vector<MBoxAnalysisAlgorithmConfiguration> m_algorithmConfigurations;
    bool m_builtIn { false };
    std::string m_createdAt;           // ISO 8601, UTC
};

//==============================================================================
// Configuration: what to analyse in a song
//==============================================================================
struct MBOX_EXPORT MBoxAnalysisAggregationConfiguration
{
    MBoxAnalysisAggregationMode m_mode { MBoxAnalysisAggregationMode::CompleteRange };
    double m_interval { 0.0 };                                 // in m_unit
    MBoxAggregationUnit m_unit { MBoxAggregationUnit::None };  // timeInterval: seconds; tickInterval: ticks; beat: beats; measure: measures
    bool m_storeScalarMeasurements { true };
    bool m_storeFrequencyBands { true };
    bool m_storeFullSpectrum { false };
};

struct MBOX_EXPORT MBoxAnalysisTapConfiguration
{
    std::int64_t m_tapId { 0 };          // stable within its configuration once saved
    MBoxAnalysisSourceType m_sourceType { MBoxAnalysisSourceType::PhysicalTrack };
    int m_trackId { 0 };                 // the song's track id; 0 for a master
    int m_bus { 1 };                     // 1-based: postTrackInserts and postMasterInserts
    MBoxAnalysisPoint m_analysisPoint { MBoxAnalysisPoint::DIInput };
    MBoxInstrumentType m_instrumentType { MBoxInstrumentType::Unknown };
    std::int64_t m_profileId { 0 };
    int m_profileVersion { 0 };          // 0: the latest version
    bool m_enabled { true };
    std::string m_sourceName;            // informational: the track's name, or "Master <bus>"
};

struct MBOX_EXPORT MBoxCrossTrackAnalysisConfiguration
{
    std::int64_t m_configurationId { 0 };
    std::string m_name;
    std::vector<std::int64_t> m_sourceTapIds;   // tap ids of the same configuration, 2 or more
    std::vector<MBoxAnalysisAlgorithmConfiguration> m_algorithmConfigurations;  // crossTrack, with bands
    bool m_enabled { true };
};

struct MBOX_EXPORT MBoxAnalysisConfiguration
{
    std::int64_t m_configurationId { 0 };
    std::string m_playlistName;
    std::string m_songName;
    std::string m_name { "Default" };
    std::string m_start;                 // "bar.beat.division.tick"; the range is [start, end)
    std::string m_end;
    bool m_enabled { false };            // armed: the next play() of this song runs the analysis
    std::vector<MBoxAnalysisAggregationConfiguration> m_aggregations;
    std::vector<MBoxAnalysisTapConfiguration> m_taps;
    std::vector<MBoxCrossTrackAnalysisConfiguration> m_crossTrack;
    std::string m_createdAt, m_updatedAt;
};

//==============================================================================
// Results
//==============================================================================
struct MBOX_EXPORT MBoxMeasurement
{
    MBoxMeasurementType m_measurementType { MBoxMeasurementType::SamplePeak };
    std::int64_t m_algorithmConfigurationId { 0 };
    MBoxMeasurementUnit m_unit { MBoxMeasurementUnit::Dbfs };
    MBoxChannelScope m_channelScope { MBoxChannelScope::Mono };
    std::optional<double> m_value;
    std::optional<std::int64_t> m_integerValue;   // counts, exactly
    std::int64_t m_measurementStartSample { 0 };  // the samples the value was measured on
    std::int64_t m_measurementEndSample { 0 };
    MBoxAnalysisQuality m_quality { MBoxAnalysisQuality::Valid };
};

// linearEnergy is the band's mean-square power (the bands of a signal add up to its RMS^2);
// levelDb is 10 log10 of it, in dBFS (a full-scale sine reads -3.01); relativeEnergy is its
// share of the power from 20 Hz to Nyquist.
struct MBOX_EXPORT MBoxFrequencyBandMeasurement
{
    std::int64_t m_algorithmConfigurationId { 0 };
    std::int64_t m_bandId { 0 };
    std::string m_name;
    double m_minFrequency { 0.0 }, m_maxFrequency { 0.0 };
    std::optional<double> m_linearEnergy, m_relativeEnergy, m_levelDb;
    MBoxChannelScope m_channelScope { MBoxChannelScope::Mono };
    MBoxAnalysisQuality m_quality { MBoxAnalysisQuality::Valid };
};

// A one-sided spectrum: fftSize / 2 + 1 bins, DC to Nyquist, averaged in linear power
struct MBOX_EXPORT MBoxSpectrumMeasurement
{
    std::int64_t m_spectrumId { 0 };
    std::int64_t m_algorithmConfigurationId { 0 };
    int m_fftSize { 0 };
    double m_sampleRate { 0.0 };
    double m_frequencyResolution { 0.0 };   // Hz per bin
    MBoxAnalysisWindowFunction m_windowFunction { MBoxAnalysisWindowFunction::Hann };
    MBoxSpectrumRepresentation m_representation { MBoxSpectrumRepresentation::LinearPower };
    MBoxChannelScope m_channelScope { MBoxChannelScope::Mono };
    std::int64_t m_measurementStartSample { 0 }, m_measurementEndSample { 0 };
    std::vector<float> m_bins;
    MBoxAnalysisQuality m_quality { MBoxAnalysisQuality::Valid };
};

struct MBOX_EXPORT MBoxAnalysisFrame
{
    std::int64_t m_frameId { 0 };
    std::int64_t m_startSample { 0 }, m_endSample { 0 };  // song frames, [start, end)
    double m_startTick { 0.0 }, m_endTick { 0.0 };
    int m_bank { 0 }, m_slot { 0 };                       // the bank slot playing at the start (physical taps), 0: none
    MBoxAnalysisAggregationMode m_aggregationMode { MBoxAnalysisAggregationMode::TimeInterval };
    MBoxAnalysisQuality m_quality { MBoxAnalysisQuality::Valid };
    std::vector<MBoxMeasurement> m_measurements;
    std::vector<MBoxFrequencyBandMeasurement> m_frequencyBands;
    std::vector<MBoxSpectrumMeasurement> m_spectra;
};

struct MBOX_EXPORT MBoxAnalysisSummary
{
    std::int64_t m_frameId { 0 };
    std::int64_t m_startSample { 0 }, m_endSample { 0 };
    std::int64_t m_startTick { 0 }, m_endTick { 0 };
    std::uint64_t m_capturedSampleCount { 0 };
    std::uint64_t m_processedSampleCount { 0 };
    std::uint64_t m_droppedSampleCount { 0 };
    std::vector<MBoxMeasurement> m_measurements;
    std::vector<MBoxFrequencyBandMeasurement> m_frequencyBands;
    std::vector<MBoxSpectrumMeasurement> m_spectra;
};

struct MBOX_EXPORT MBoxAnalysisResult
{
    std::int64_t m_resultId { 0 };
    std::int64_t m_sessionId { 0 };
    std::int64_t m_tapId { 0 };          // the session tap
    MBoxAnalysisSourceType m_sourceType { MBoxAnalysisSourceType::PhysicalTrack };
    int m_trackId { 0 };
    int m_bus { 1 };
    std::string m_sourceName;
    MBoxAnalysisPoint m_analysisPoint { MBoxAnalysisPoint::DIInput };
    MBoxInstrumentType m_instrumentType { MBoxInstrumentType::Unknown };
    std::int64_t m_profileId { 0 };
    int m_profileVersion { 0 };
    int m_channelCount { 1 };
    std::int64_t m_effectiveLatencySamples { 0 };
    MBoxAnalysisQuality m_quality { MBoxAnalysisQuality::Valid };
    MBoxAnalysisSummary m_summary;
    std::vector<MBoxAnalysisFrame> m_frames;   // filled on request (see MBoxAnalysisResultFilter)
};

struct MBOX_EXPORT MBoxCrossTrackAnalysisResult
{
    std::int64_t m_resultId { 0 };
    std::int64_t m_sessionId { 0 };
    std::string m_name;
    std::vector<std::int64_t> m_sourceTapIds;   // session taps
    MBoxAnalysisQuality m_quality { MBoxAnalysisQuality::Valid };
    MBoxAnalysisSummary m_summary;
    std::vector<MBoxAnalysisFrame> m_frames;
};

struct MBOX_EXPORT MBoxAnalysisSessionInfo
{
    std::int64_t m_sessionId { 0 };
    std::string m_playlistName;
    std::string m_songName;
    std::int64_t m_configurationId { 0 };
    MBoxAnalysisState m_state { MBoxAnalysisState::Idle };
    MBoxAnalysisQuality m_quality { MBoxAnalysisQuality::Valid };
    std::int64_t m_startTick { 0 }, m_endTick { 0 };
    std::int64_t m_startSample { 0 }, m_endSample { 0 };
    double m_sampleRate { 0.0 };
    int m_audioBlockSize { 0 };
    std::uint64_t m_audioGraphRevision { 0 };
    std::string m_engineVersion;
    std::uint64_t m_droppedBlockCount { 0 };
    std::uint64_t m_droppedSampleCount { 0 };
    std::string m_createdAt, m_completedAt;
    std::string m_errorMessage;
};

// Playback and processing progress are separate: playback reaching 1 doesn't mean the results
// are ready (resultsAvailable says that)
struct MBOX_EXPORT MBoxAnalysisProgress
{
    std::int64_t m_sessionId { 0 };
    MBoxAnalysisState m_state { MBoxAnalysisState::Idle };
    double m_playbackProgress { 0.0 };     // 0 to 1
    double m_processingProgress { 0.0 };   // 0 to 1
    std::uint64_t m_capturedSamples { 0 };
    std::uint64_t m_processedSamples { 0 };
    std::uint64_t m_droppedSamples { 0 };
    bool m_resultsAvailable { false };
    std::string m_errorMessage;
};

//==============================================================================
// Queries
//==============================================================================
struct MBOX_EXPORT MBoxAnalysisResultFilter
{
    std::optional<int> m_trackId;
    std::optional<int> m_bus;
    std::optional<MBoxAnalysisPoint> m_analysisPoint;
    std::optional<MBoxAnalysisSourceType> m_sourceType;
    std::vector<MBoxMeasurementType> m_measurementTypes;  // empty: all
    bool m_includeFrequencyBands { true };
    bool m_includeSpectra { false };
};

struct MBOX_EXPORT MBoxAnalysisFrameQuery
{
    std::optional<MBoxAnalysisAggregationMode> m_aggregationMode;
    std::vector<MBoxMeasurementType> m_measurementTypes;  // empty: all
    std::optional<std::int64_t> m_fromSample;              // frames overlapping [from, to)
    std::optional<std::int64_t> m_toSample;
    bool m_includeFrequencyBands { true };
    bool m_includeSpectra { false };
    int m_offset { 0 };
    int m_limit { 100 };
};
