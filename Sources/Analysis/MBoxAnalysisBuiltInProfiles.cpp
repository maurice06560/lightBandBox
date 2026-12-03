#include "MBoxAnalysisJson.h"
#include "../Persistence/MBoxAnalysisDatabase.h"

//==============================================================================
// The built-in instrument profiles, version 1 (Docs/AnalysisEnginePlan.md §8), inserted once
// by migration 2. They are written as JSON and read by the same reader as profiles sent over
// TCP. Never edit them once released: add a migration inserting version 2 of a profile.
//
// The bands are starting points, not judgements of what sounds good. A profile-level
// "frequencyBands" array goes to the profile's frequencyBand algorithm.
//==============================================================================
namespace
{
    constexpr const char* version1 = R"JSON([
{ "profileId": 1, "key": "builtin.guitarDI", "name": "Guitar DI", "instrumentType": "guitar",
  "description": "Input quality of a guitar DI: gain, clipping, noise, pitch and dynamics. Not its tone.",
  "applicableAnalysisPoints": ["diInput"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 },
    { "type": "truePeak" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" },
    { "type": "dynamicRange" },
    { "type": "noiseFloor", "parameters": { "silenceThresholdDbfs": -50, "minQuietSeconds": 0.3 } },
    { "type": "transient" },
    { "type": "pitch", "parameters": { "minHz": 70, "maxHz": 1400, "confidence": 0.7 } } ],
  "frequencyBands": [
    { "name": "Sub", "minHz": 20, "maxHz": 70 }, { "name": "Fundamental", "minHz": 70, "maxHz": 330 },
    { "name": "Harmonics", "minHz": 330, "maxHz": 1500 }, { "name": "Upper", "minHz": 1500, "maxHz": 5000 },
    { "name": "Hiss", "minHz": 5000, "maxHz": 16000 } ] },

{ "profileId": 2, "key": "builtin.cleanGuitar", "name": "Clean guitar", "instrumentType": "cleanGuitar",
  "description": "Clean guitar tone: pitch, attack, sustain, spectrum and dynamics. Pitch is often invalid on chords.",
  "applicableAnalysisPoints": ["postBankSlot", "postTrackInserts", "wavSource"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" },
    { "type": "transient" },
    { "type": "pitch", "parameters": { "minHz": 70, "maxHz": 1400, "confidence": 0.7 } },
    { "type": "noiseFloor" } ],
  "frequencyBands": [
    { "name": "Low", "minHz": 20, "maxHz": 80 }, { "name": "Body", "minHz": 80, "maxHz": 250 },
    { "name": "LowMid", "minHz": 250, "maxHz": 500 }, { "name": "Mid", "minHz": 500, "maxHz": 2000 },
    { "name": "Presence", "minHz": 2000, "maxHz": 5000 }, { "name": "Sparkle", "minHz": 5000, "maxHz": 12000 } ] },

{ "profileId": 3, "key": "builtin.distortedGuitar", "name": "Distorted guitar", "instrumentType": "distortedGuitar",
  "description": "Distorted guitar tone: spectral balance, body, harshness, fizz and dynamics.",
  "applicableAnalysisPoints": ["postBankSlot", "postTrackInserts", "wavSource"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "fft", "fftSize": 8192, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand", "fftSize": 4096 }, { "type": "spectral", "fftSize": 4096 }, { "type": "dynamicRange" },
    { "type": "transient" }, { "type": "noiseFloor" },
    { "type": "pitch", "enabled": false, "parameters": { "minHz": 60, "maxHz": 1400, "confidence": 0.8 } } ],
  "frequencyBands": [
    { "name": "SubLow", "minHz": 20, "maxHz": 80 }, { "name": "Body", "minHz": 80, "maxHz": 150 },
    { "name": "LowMid", "minHz": 150, "maxHz": 350 }, { "name": "Midrange", "minHz": 350, "maxHz": 2000 },
    { "name": "HarshnessRegion", "minHz": 2000, "maxHz": 5000 }, { "name": "FizzRegion", "minHz": 5000, "maxHz": 10000 } ] },

{ "profileId": 4, "key": "builtin.acousticGuitar", "name": "Acoustic guitar", "instrumentType": "acousticGuitar",
  "description": "Acoustic guitar: boom, body, presence and air, attack and pitch.",
  "applicableAnalysisPoints": ["diInput", "postBankSlot", "postTrackInserts", "wavSource"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" },
    { "type": "transient" },
    { "type": "pitch", "parameters": { "minHz": 70, "maxHz": 1400, "confidence": 0.7 } },
    { "type": "noiseFloor" } ],
  "frequencyBands": [
    { "name": "Boom", "minHz": 60, "maxHz": 200 }, { "name": "Body", "minHz": 200, "maxHz": 500 },
    { "name": "Mid", "minHz": 500, "maxHz": 2000 }, { "name": "Presence", "minHz": 2000, "maxHz": 5000 },
    { "name": "Air", "minHz": 5000, "maxHz": 16000 } ] },

{ "profileId": 5, "key": "builtin.bassDI", "name": "Bass DI", "instrumentType": "bass",
  "description": "Input quality of a bass DI: fundamental, dynamics, clipping and noise. Pitch down to a 5-string low B.",
  "applicableAnalysisPoints": ["diInput"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" },
    { "type": "fft", "fftSize": 8192, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "dynamicRange" },
    { "type": "noiseFloor" }, { "type": "transient" },
    { "type": "pitch", "parameters": { "minHz": 28, "maxHz": 400, "confidence": 0.8 } } ],
  "frequencyBands": [
    { "name": "Sub", "minHz": 20, "maxHz": 60 }, { "name": "Fundamental", "minHz": 40, "maxHz": 250 },
    { "name": "Harmonics", "minHz": 250, "maxHz": 1500 }, { "name": "StringNoise", "minHz": 1500, "maxHz": 5000 } ] },

{ "profileId": 6, "key": "builtin.bass", "name": "Bass", "instrumentType": "bass",
  "description": "Processed bass: low-frequency energy, harmonic definition, sustain and attack.",
  "applicableAnalysisPoints": ["postBankSlot", "postTrackInserts", "wavSource"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 8192, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" },
    { "type": "harmonic", "parameters": { "minHz": 28, "maxHz": 400, "confidence": 0.8, "harmonicCount": 8 } },
    { "type": "transient" },
    { "type": "pitch", "parameters": { "minHz": 28, "maxHz": 400, "confidence": 0.8 } } ],
  "frequencyBands": [
    { "name": "SubBass", "minHz": 20, "maxHz": 60 }, { "name": "LowEnd", "minHz": 60, "maxHz": 250 },
    { "name": "HarmonicDefinition", "minHz": 250, "maxHz": 4000 }, { "name": "Attack", "minHz": 4000, "maxHz": 8000 } ] },

{ "profileId": 7, "key": "builtin.synth", "name": "Synth", "instrumentType": "synth",
  "description": "Synth: spectral occupancy, stereo image and dynamics.",
  "applicableAnalysisPoints": ["postBankSlot", "postTrackInserts", "wavSource"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" }, { "type": "stereo" } ],
  "frequencyBands": [
    { "name": "Sub", "minHz": 20, "maxHz": 60 }, { "name": "Bass", "minHz": 60, "maxHz": 250 },
    { "name": "LowMid", "minHz": 250, "maxHz": 500 }, { "name": "Mid", "minHz": 500, "maxHz": 2000 },
    { "name": "UpperMid", "minHz": 2000, "maxHz": 5000 }, { "name": "Presence", "minHz": 5000, "maxHz": 10000 },
    { "name": "Air", "minHz": 10000, "maxHz": 20000 } ] },

{ "profileId": 8, "key": "builtin.keys", "name": "Keys / piano", "instrumentType": "keys",
  "description": "Piano, organ and keyboards: low end, body, presence, stereo image and attack.",
  "applicableAnalysisPoints": ["postBankSlot", "postTrackInserts", "wavSource"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" }, { "type": "stereo" },
    { "type": "transient" } ],
  "frequencyBands": [
    { "name": "Low", "minHz": 27, "maxHz": 120 }, { "name": "Body", "minHz": 120, "maxHz": 500 },
    { "name": "Mid", "minHz": 500, "maxHz": 2000 }, { "name": "Presence", "minHz": 2000, "maxHz": 5000 },
    { "name": "Air", "minHz": 5000, "maxHz": 16000 } ] },

{ "profileId": 9, "key": "builtin.kick", "name": "Kick", "instrumentType": "kick",
  "description": "Kick drum: low-frequency resonance, punch, attack, decay and bleed between hits.",
  "applicableAnalysisPoints": ["diInput", "wavSource", "postBankSlot", "postTrackInserts"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 8192, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" },
    { "type": "transient", "parameters": { "sensitivity": 0.6, "minSeparation": 0.06 } },
    { "type": "noiseFloor" } ],
  "frequencyBands": [
    { "name": "Sub", "minHz": 20, "maxHz": 40 }, { "name": "Punch", "minHz": 40, "maxHz": 100 },
    { "name": "LowMid", "minHz": 100, "maxHz": 250 }, { "name": "Boxiness", "minHz": 250, "maxHz": 600 },
    { "name": "Mid", "minHz": 600, "maxHz": 2000 }, { "name": "Attack", "minHz": 2000, "maxHz": 5000 },
    { "name": "Click", "minHz": 5000, "maxHz": 10000 } ] },

{ "profileId": 10, "key": "builtin.snare", "name": "Snare", "instrumentType": "snare",
  "description": "Snare drum: transients, body, ringing and brightness.",
  "applicableAnalysisPoints": ["diInput", "wavSource", "postBankSlot", "postTrackInserts"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" },
    { "type": "transient", "parameters": { "sensitivity": 0.6, "minSeparation": 0.05 } },
    { "type": "noiseFloor" } ],
  "frequencyBands": [
    { "name": "Low", "minHz": 20, "maxHz": 120 }, { "name": "Body", "minHz": 120, "maxHz": 250 },
    { "name": "LowMid", "minHz": 250, "maxHz": 500 }, { "name": "Ring", "minHz": 500, "maxHz": 1000 },
    { "name": "Attack", "minHz": 1000, "maxHz": 5000 }, { "name": "Brightness", "minHz": 5000, "maxHz": 10000 },
    { "name": "Air", "minHz": 10000, "maxHz": 16000 } ] },

{ "profileId": 11, "key": "builtin.tom", "name": "Toms", "instrumentType": "tom",
  "description": "Toms: shell resonance and tuning, attack and decay.",
  "applicableAnalysisPoints": ["diInput", "wavSource", "postBankSlot", "postTrackInserts"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" },
    { "type": "transient", "parameters": { "sensitivity": 0.6, "minSeparation": 0.08 } },
    { "type": "pitch", "parameters": { "minHz": 50, "maxHz": 300, "confidence": 0.6 } },
    { "type": "noiseFloor" } ],
  "frequencyBands": [
    { "name": "Low", "minHz": 20, "maxHz": 60 }, { "name": "Fundamental", "minHz": 60, "maxHz": 250 },
    { "name": "Boxiness", "minHz": 250, "maxHz": 600 }, { "name": "Mid", "minHz": 600, "maxHz": 2000 },
    { "name": "Attack", "minHz": 2000, "maxHz": 6000 }, { "name": "Air", "minHz": 6000, "maxHz": 12000 } ] },

{ "profileId": 12, "key": "builtin.hiHat", "name": "Hi-hat", "instrumentType": "hiHat",
  "description": "Hi-hat: high-frequency energy, transients and low-frequency bleed.",
  "applicableAnalysisPoints": ["diInput", "wavSource", "postBankSlot", "postTrackInserts"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" },
    { "type": "transient", "parameters": { "sensitivity": 0.5, "minSeparation": 0.04 } } ],
  "frequencyBands": [
    { "name": "Bleed", "minHz": 20, "maxHz": 400 }, { "name": "Clang", "minHz": 400, "maxHz": 1500 },
    { "name": "Body", "minHz": 1500, "maxHz": 6000 }, { "name": "Sizzle", "minHz": 6000, "maxHz": 12000 },
    { "name": "Air", "minHz": 12000, "maxHz": 20000 } ] },

{ "profileId": 13, "key": "builtin.overhead", "name": "Overheads", "instrumentType": "overhead",
  "description": "Overheads: cymbal energy, stereo image and correlation (stereo stems; mono inputs report stereo as not applicable).",
  "applicableAnalysisPoints": ["diInput", "wavSource", "postBankSlot", "postTrackInserts"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" }, { "type": "stereo" },
    { "type": "transient" } ],
  "frequencyBands": [
    { "name": "LowBleed", "minHz": 20, "maxHz": 150 }, { "name": "Body", "minHz": 150, "maxHz": 500 },
    { "name": "Mid", "minHz": 500, "maxHz": 2000 }, { "name": "Presence", "minHz": 2000, "maxHz": 6000 },
    { "name": "Cymbals", "minHz": 6000, "maxHz": 12000 }, { "name": "Air", "minHz": 12000, "maxHz": 20000 } ] },

{ "profileId": 14, "key": "builtin.room", "name": "Room mics", "instrumentType": "room",
  "description": "Room microphones: overall balance, stereo image and noise.",
  "applicableAnalysisPoints": ["diInput", "wavSource", "postBankSlot", "postTrackInserts"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" }, { "type": "stereo" },
    { "type": "noiseFloor" } ],
  "frequencyBands": [
    { "name": "Low", "minHz": 20, "maxHz": 150 }, { "name": "Body", "minHz": 150, "maxHz": 500 },
    { "name": "Mid", "minHz": 500, "maxHz": 2000 }, { "name": "Presence", "minHz": 2000, "maxHz": 6000 },
    { "name": "Air", "minHz": 6000, "maxHz": 20000 } ] },

{ "profileId": 15, "key": "builtin.leadVocal", "name": "Lead vocal", "instrumentType": "leadVocal",
  "description": "Lead vocal: loudness, dynamics, pitch, presence and sibilance.",
  "applicableAnalysisPoints": ["diInput", "postBankSlot", "postTrackInserts", "wavSource"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" },
    { "type": "pitch", "parameters": { "minHz": 80, "maxHz": 1100, "confidence": 0.8 } },
    { "type": "harmonic", "parameters": { "minHz": 80, "maxHz": 1100, "confidence": 0.8, "harmonicCount": 8 } },
    { "type": "noiseFloor" } ],
  "frequencyBands": [
    { "name": "Rumble", "minHz": 20, "maxHz": 100 }, { "name": "Body", "minHz": 100, "maxHz": 500 },
    { "name": "Honk", "minHz": 500, "maxHz": 1500 }, { "name": "Presence", "minHz": 2000, "maxHz": 5000 },
    { "name": "Sibilance", "minHz": 5000, "maxHz": 10000 }, { "name": "Air", "minHz": 10000, "maxHz": 16000 } ] },

{ "profileId": 16, "key": "builtin.backingVocal", "name": "Backing vocal", "instrumentType": "backingVocal",
  "description": "Backing vocal: loudness, dynamics, pitch, presence and sibilance.",
  "applicableAnalysisPoints": ["diInput", "postBankSlot", "postTrackInserts", "wavSource"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" },
    { "type": "pitch", "parameters": { "minHz": 80, "maxHz": 1100, "confidence": 0.7 } },
    { "type": "noiseFloor" } ],
  "frequencyBands": [
    { "name": "Rumble", "minHz": 20, "maxHz": 100 }, { "name": "Body", "minHz": 100, "maxHz": 500 },
    { "name": "Honk", "minHz": 500, "maxHz": 1500 }, { "name": "Presence", "minHz": 2000, "maxHz": 5000 },
    { "name": "Sibilance", "minHz": 5000, "maxHz": 10000 }, { "name": "Air", "minHz": 10000, "maxHz": 16000 } ] },

{ "profileId": 17, "key": "builtin.backingTrack", "name": "Backing track", "instrumentType": "backingTrack",
  "description": "Backing track stem: loudness, spectral balance and stereo image.",
  "applicableAnalysisPoints": ["wavSource", "postTrackInserts"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" }, { "type": "stereo" } ],
  "frequencyBands": [
    { "name": "Sub", "minHz": 20, "maxHz": 60 }, { "name": "Bass", "minHz": 60, "maxHz": 250 },
    { "name": "LowMid", "minHz": 250, "maxHz": 500 }, { "name": "Mid", "minHz": 500, "maxHz": 2000 },
    { "name": "UpperMid", "minHz": 2000, "maxHz": 4000 }, { "name": "Presence", "minHz": 4000, "maxHz": 6000 },
    { "name": "Brilliance", "minHz": 6000, "maxHz": 20000 } ] },

{ "profileId": 18, "key": "builtin.masterMix", "name": "Master mix", "instrumentType": "mixBus",
  "description": "A mix bus after its master chain: integrated loudness, true peak, spectral balance, dynamics and stereo image.",
  "applicableAnalysisPoints": ["postMasterInserts"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 8192, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" }, { "type": "stereo" } ],
  "frequencyBands": [
    { "name": "Sub", "minHz": 20, "maxHz": 60 }, { "name": "Bass", "minHz": 60, "maxHz": 250 },
    { "name": "LowMid", "minHz": 250, "maxHz": 500 }, { "name": "Mid", "minHz": 500, "maxHz": 2000 },
    { "name": "UpperMid", "minHz": 2000, "maxHz": 4000 }, { "name": "Presence", "minHz": 4000, "maxHz": 6000 },
    { "name": "Brilliance", "minHz": 6000, "maxHz": 20000 } ] },

{ "profileId": 19, "key": "builtin.generic", "name": "Generic", "instrumentType": "unknown",
  "description": "Any signal: level, loudness, spectrum and dynamics. Used until an instrument is chosen.",
  "applicableAnalysisPoints": ["diInput", "wavSource", "postBankSlot", "postTrackInserts", "postMasterInserts"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" },
    { "type": "fft", "fftSize": 4096, "windowFunction": "hann", "parameters": { "overlap": 0.5 } },
    { "type": "frequencyBand" }, { "type": "spectral" }, { "type": "dynamicRange" } ],
  "frequencyBands": [
    { "name": "Sub", "minHz": 20, "maxHz": 60 }, { "name": "Bass", "minHz": 60, "maxHz": 250 },
    { "name": "LowMid", "minHz": 250, "maxHz": 500 }, { "name": "Mid", "minHz": 500, "maxHz": 2000 },
    { "name": "UpperMid", "minHz": 2000, "maxHz": 4000 }, { "name": "Presence", "minHz": 4000, "maxHz": 6000 },
    { "name": "Brilliance", "minHz": 6000, "maxHz": 20000 } ] },

{ "profileId": 20, "key": "builtin.clickCue", "name": "Click / cue", "instrumentType": "click",
  "description": "Click and cue stems: level and loudness only, to check click levels and bleed.",
  "applicableAnalysisPoints": ["wavSource", "postTrackInserts"],
  "algorithms": [
    { "type": "level", "windowSeconds": 0.05 }, { "type": "truePeak" }, { "type": "loudness" } ] }
])JSON";
}

namespace MBoxAnalysisBuiltInProfiles
{
    const char* getVersion1Json()
    {
        return version1;
    }

    juce::Result seedVersion1 (MBoxSqlite::Database& db)
    {
        juce::var json;

        if (const auto result = juce::JSON::parse (juce::String::fromUTF8 (version1), json); result.failed())
            return juce::Result::fail ("Built-in profiles: " + result.getErrorMessage());

        MBoxAnalysisProfileRepository repository (db);
        const auto createdAt = MBoxSqlite::nowUtc().toStdString();

        for (const auto& item : *json.getArray())
        {
            MBoxAnalysisProfile profile;

            if (const auto result = MBoxAnalysisJson::fromJson (item, profile); result.failed())
                return result;

            profile.m_version = 1;
            profile.m_builtIn = true;
            profile.m_createdAt = createdAt;

            if (const auto result = MBoxAnalysisJson::validate (profile, 44100.0); result.failed())
                return result;

            if (const auto result = repository.insertProfile (profile); result.failed())
                return juce::Result::fail ("Built-in profile " + juce::String (profile.m_name) + ": " + result.getErrorMessage());
        }

        return juce::Result::ok();
    }
}
