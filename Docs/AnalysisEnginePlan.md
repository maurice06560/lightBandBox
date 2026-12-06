# Audio analysis engine: implementation plan

Status: **implemented** (2026-12-03), phases A to H except what "Not done" lists in §0.
Decisions D2–D5 confirmed (§14); D1, D6–D8 use their recommendation.

Source: `MBox_Audio_Analysis_Engine_Specification.pdf` (December 2026, 56 pages, kept outside the
repo), called "the spec" below. This plan is the spec's "Phase 0: existing codebase inspection"
(spec §22, §24): it maps the spec onto the code as it is, lists the conflicts, and adapts the
spec's classes and tables. Three requirements were added on top of the spec:

1. The spec's `songId` is replaced by **`playlistName` + `songName`** everywhere (C++ and SQL).
2. The library **creates and migrates the SQLite tables itself** when they are missing or old.
3. The database is **seeded with built-in instrument profiles** (clean guitar, distorted guitar,
   bass, synth, kick, snare, toms, overheads, and the others listed in §8).

Where the spec leaves a choice open, the choice below follows the existing MBox architecture and
says why. Section 13 traces every spec requirement to this plan.

---

## 0. Implementation status

Where the code is (see also CLAUDE.md): `Sources/Analysis/` (types, capture, algorithms,
accumulator, session and worker, analyzer, JSON, built-in profiles), `Sources/Persistence/MBoxSqlite`
and `MBoxAnalysisDatabase` (SQLite layer, schema, migrations, repositories), the capture hooks and
`PlayAnalysis` in `Sources/Audio/MBoxRenderer`, the API in `MBoxCoreAudio`, the TCP methods in
`MBoxServer` / `MBoxComAPI.h`, and SQLite 3.54.1 (amalgamation, SHA3-256 checked against
sqlite.org) in `ThirdParty/sqlite`. Tests: `Tests/MBoxAnalysisDatabaseTests.cpp`,
`MBoxAnalysisDspTests.cpp`, `MBoxAnalysisEngineTests.cpp`, `MBoxAnalysisProtocolTests.cpp`.

Differences from the plan below, decided while implementing:
- C++ enumerators follow the MBox style (`MBoxAnalysisPoint::PostTrackInserts`); their names
  in the database, JSON and TCP are lowerCamel (`"postTrackInserts"`). Units are written as
  `"dBFS"`, `"dBTP"`, `"LUFS"`, `"LU"`, `"dB"`, `"Hz"`, `"s"`, `"ratio"`, `"count"`, `"cents"`.
- Digital silence reads `analysisSilenceFloorDb` (-200 dB) with quality `valid`, rather than no
  value: a null value now always means "not measured" (with its reason in the quality).
- `getAnalysisConfiguration` saves the default configuration on first use, so its taps have
  stable ids that `setAnalysisTapProfile` / `enableAnalysisTap` can refer to.
- The master tap's latency offset also includes that bus's master chain latency (T + M).
- The playback starts max(count-in, 10 ms fade) before the range, so even without a count-in the
  transport fade-in is over before the first captured sample.
- A plan the audio thread can't use (another player, another song) and a playback that hasn't
  started 3 s after `startAnalysis` end the session (`cancelled` / `failed`) instead of hanging.
- Adding, removing and moving effects is refused whenever the transport plays, not only during
  an analysis (spec §18.4), and applies to every chain kind (bank slot, insert, master): the TCP
  methods are `addEffect`, `removeEffect`, `moveEffect` rather than `...InsertEffect`.
- Over TCP, `getAnalysisResults` returns the summaries' measurements only with
  `includeSummary: true` (a session's full summaries can exceed one message);
  `getAnalysisSummary` reads one result. New error code 8, `responseTooLarge`.
- Cross-track results are computed from the source taps' band measurements (bands matched by
  frequency range, so give the sources profiles with the same bands). `bandOverlap` is the
  weighted Jaccard index of the sources' energy shares per band (1: same balance);
  `spectralCorrelation` the correlation of their band levels; per band, the shared energy and
  the level difference. The cross-track configuration's own algorithm settings aren't used yet.
- Bank slots: each frame records the slot playing at its start (`bank`, `slot`); one segment row
  per session tap.
- From the UI work (`Docs/AnalysisUIPlan.md`):
  - **Stop:** Stop during a capture ends it early instead of cancelling it. Each tap's results
    end at the stop minus its latency offset, and the last frames are cut there (`incomplete`).
    The session ends where every tap still has audio, with quality `incomplete`. Stop during
    the count-in still cancels, and so do the other transport commands.
  - **Mix bands:** each source tap of a masking analysis also measures the common "mix bands"
    (`getAnalysisMixBands()`, algorithm id `analysisMixBandsAlgorithmId`), with an FFT added
    when its profile has none. Cross-track results use those bands when every source has them,
    so different instruments compare on the same bands. The default configuration has one
    masking pair per two track taps after inserts in bus 1.
  - **Instruments:** tracks have an instrument type (in the song). Default taps take its
    profile for each point, and a tap left generic follows it when the analysis starts. An
    explicitly set tap instrument wins. `resetAnalysisConfiguration` rebuilds a song's
    configuration from its tracks, keeping the capture points' ids.

Measured (Debug build, Apple silicon, `MBoxAnalysisEngine` "Capture overhead" test): a 32-frame
callback with 8 tracks takes 18 µs on average without capture and 27 µs with 21 taps capturing
(worst 128 µs), against a 725 µs budget. The analysis engine and protocol tests run clean under
ThreadSanitizer (`-fsanitize=thread`: no data race reported, capture, worker, persistence and TCP
threads included).

Not done yet: per-bank-slot profile switching within a session (§20.3); song-section
aggregation; the post-fader and final-output capture points; device I/O latency in the DI timing
(D6); an allocation-counting test of the capture path (it is allocation-free by construction:
fixed buffers, no containers grown); benchmarks with real plugin loads on the rack.

---

## 1. What exists today (inspection results)

| Spec assumption | What the code actually has | Consequence |
|---|---|---|
| "Extend the existing MBox SQLite database and its migration mechanism" (§13.1) | **No SQLite at all.** The data folder is JSON (`MBoxStorage`: `rig.json`, `banks.json`, `song.json`, `track.json`), each file with `schemaVersion` 1, written through temp files. | SQLite must be added: a vendored amalgamation, a small RAII wrapper, a new `analysis.db` in the data folder, and a migration runner of our own (§5). JSON stays the source of truth for songs; SQLite only holds analysis data. |
| A `song` table with `song_id`, FK targets (§13.2) | Songs are identified by **playlist name + song name** (folder names, unique ignoring case). No numeric ids. | As requested: `playlist_name` + `song_name` columns, no FK to a song table. `MBoxCoreAudio` keeps them in sync on rename, copy and remove (§5.5). |
| One master mix, one "post track inserts" point per track (§3) | **3 mix buses** (`numberOfMixBus`), each with its own **per-track inserts** (`MBoxTrackMix::m_inserts`) and its own **master chain** (`MBoxMixBus::m_masterEffectChain`). Buses 2–3 are typically monitor mixes. | `PostTrackInserts` and `PostMasterInserts` taps carry a **bus number** (1–3). The default configuration uses bus 1. |
| Signal flow DI → BankSlot → inserts → fader (§3.1) | Matches `MBoxRenderer::renderSegment`: input copied to `m_trackBuffer` → `MBoxLiveInput::process` (slot chain, **in place**) → DI output → per bus `mixIntoBus`: copy to `m_insertBuffer` → `inserts.process` → gain/pan → bus sum. Then per bus: metronome → master chain → master volume/balance → outputs. | The five capture points map to exact lines (§4.2). The DI tap must copy before `MBoxLiveInput::process` overwrites the samples. |
| WAV tracks (§3.2) | Stereo 16-bit clips decoded in memory (`MBoxAudioClipCache`), rendered by `renderClip` with 10 ms locator fades. | `WAVSource` tap right after `renderClip`. |
| Physical tracks may be mono or stereo | Physical tracks are **mono** (`m_physicalInput`, one channel). WAVs and buses are stereo. | Stereo analysis on a physical tap reports `NotApplicable` (spec §20.6). Overheads on two mono inputs are two taps; a stereo pair analysis is a cross-track analysis (phase 6). |
| Transport with tick/sample conversion, tempo map (§6.2) | `MBoxTimeline` (immutable, shareable with the audio thread): `Bar` ↔ ticks (960 PPQ) ↔ seconds ↔ frames, variable tempo and signature. Positions in the API are `"bar.beat.division.tick"` strings. | Reused as is. The range is stored as `Bar` positions (like the locators) and snapshotted as ticks and frames per session (§3.3). |
| Transport "stop returns to the analysis start" (§6.1) | `MBoxRenderer` transport: **Stopped always means "at the left locator"**; Paused holds the position. Commands go through a lock-free FIFO; the renderer already splits a chunk at the exact song-end frame (`processChunk`). | New renderer command for analysis playback with an exact end frame enforced on the audio thread (§4.4). The end state is **Paused at the analysis start** (decision D2). |
| Plugin latency compensation (§20.1) | Recorded material is read ahead (`MBoxPlaylistPlayer::m_recordedReadAhead` + `m_maxMasterLatency`) so it is heard at the transport position; live inputs carry only their own chains' latency. | Each tap gets a fixed **latency offset** from render frame to song frame (§4.3), so all taps are measured on the same song range. |
| "Audio graph revision" (§7.11) | Each published player has `m_generation`; structural changes go through `songChanged` / `rigChanged` / `banksChanged` → rebuild + atomic swap + `collectGarbage()`. | `audioGraphRevision` = the player generation. Structural changes are rejected while a session is active (§4.6). |
| Audio thread rules | CLAUDE.md: nothing on the audio thread allocates, locks or logs. Existing SPSC patterns: `juce::AbstractFifo` (commands, tuner, MIDI), triple buffer (DMX), atomic pointer + generation (players). | Capture buffers use `juce::AbstractFifo`; the capture plan is published like a player (§4.1). |
| Audio block 32 samples (§4.5) | Device buffer preferred 64 (32 where saved in the rig); the renderer works in chunks of ≤ 256 frames (`maxChunkSize`) and splits further at song events. | Taps receive variable-length segments; nothing assumes 32. |
| TCP fixed-size fields `char parameters[32][32]` (§17) | **Not the case.** The protocol is newline-delimited JSON (JSON-RPC style), `protocolVersion` 1, **max 65 536 bytes per message**, events broadcast to every client. | No protocol redesign. Large results use pagination, filters and base64 float32 spectra so every response stays under the limit (§10.3). |
| Effects API (§18) | `getEffects`, `getEffectParameters`, `setEffectParameter`, `setEffectBypass`, by **0-based index** on a target (`slot`, `insert {bus, track}`, `master {bus}`). Parameters: `{id, name, value 0..1}`. Structural edits only through the model + `songChanged`/`rigChanged` (UI). | Add stable effect instance ids, insert add/remove/move, batched parameters, richer metadata, presets (§11). |
| LUFS, FFT, oversampling | No DSP of this kind yet (`juce_dsp` isn't linked; `Applications/UI/LoudnessMeterView.h` is a display with no meter behind it; the bank-slot loudness meter is "postponed" in `ImplementationPlan.md`). | Add `juce::juce_dsp` to `MBoxCoreSources` (FFT, `dsp::Oversampling`, IIR). The LUFS algorithm also serves the postponed loudness meter and `Docs/autoMix.md`. |
| Tuner | While on, its input is replaced by silence for every track (`m_tunerInputPointers`). | Starting an analysis while the tuner is on is rejected (a DI tap would measure silence). |

Also relevant: `Docs/autoMix.md` proposes **track roles** (kick, snare, bass…) and an LUFS
analysis. The spec's `MBoxInstrumentType` is the same idea; this plan uses the spec's enum for tap
configurations, and auto mix should later consume this engine rather than build its own capture
(its "record 20 s of live inputs" step becomes an analysis session).

---

## 2. Architecture as it fits MBox

```
                    message thread (API, TCP requests, events, 50 ms timer)
                    ┌─────────────────────────────────────────────────────────┐
 MBoxCoreAudio ───► │ MBoxAnalyzer  (orchestrator, state machine, progress)   │
                    │   ├─ MBoxAnalysisDatabase (reader conn + config/profile │
                    │   │                        writes, migrations at open)  │
                    │   └─ MBoxAnalysisSession (taps, contexts, snapshot)     │
                    └───────┬──────────────────────┬──────────────────────────┘
          capture plan      │ atomic ptr + gen     │ finished results
                            ▼                      ▼
 audio thread:  MBoxRenderer::process ──copy──► MBoxCaptureBuffer (SPSC, one per tap)
                                                   │
 analysis worker thread (1):  MBoxAnalysisWorker ◄─┘  contexts → algorithms → accumulators
                                                   │
 persistence thread (1):     MBoxAnalysisPersister ◄┘  batched INSERTs (writer connection)
```

Threads (adds two to the table in `ImplementationPlan.md`):

| Thread | Runs | Must never |
|---|---|---|
| Message thread | API, configuration/profile reads and writes, session preparation, transport commands, events, result reads | run DSP or bulk result writes |
| Audio thread | capture: bounded `memcpy` into preallocated ring buffers, range gating, end-of-capture flag | allocate, lock, log, signal a waitable event, touch SQLite |
| Analysis worker (`juce::Thread`) | drains every context round-robin, runs algorithms, aggregates frames | touch the transport or the model; wait on the audio thread |
| Persistence thread (`juce::Thread` with a job queue) | writes a finished session's results in batched transactions, then posts completion to the message thread | be required for anything but bulk writes |

The worker **polls** (waits 5 ms between empty passes) instead of being signalled by the audio
thread, because `WaitableEvent::signal` takes a lock on some platforms.

Ownership: `MBoxCoreAudio::Impl` gains `MBoxAnalysisDatabase` (after `MBoxStorage`) and
`MBoxAnalyzer` (after `MBoxAudioEngine`, before `MBoxServer`), so the analyzer is destroyed before
the engine and after the server. The analyzer owns the worker and persistence threads.

---

## 3. C++ data model (adapted from spec §7–§9)

### 3.1 Conventions applied to the spec's declarations

- Members get the `m_` prefix and brace defaults; classes end with
  `JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR`.
- **`songId` → `m_playlistName` + `m_songName`** (`std::string`) in `MBoxAnalysisConfiguration`,
  `MBoxAnalysisSession`, `MBoxAnalysisSessionInfo`, and every API call that names a song.
- Database ids are **`std::int64_t`**, not `uint64_t`: SQLite `INTEGER` is signed 64-bit (spec
  §13.6 asks for a compatible range). Ids are `> 0`; `0` means "not saved yet".
- `sourceId` becomes `m_trackId` (`int`, the existing per-song track id; `0` for a master tap) plus
  `m_bus` (1–3; used by `PostTrackInserts` and `PostMasterInserts`, ignored otherwise).
- `bankSlotId` becomes `std::optional<MBoxSlotRef>`-like public fields `m_bank` / `m_slot` (1-based,
  0 = none), since slots are identified by `{bank, slot}`.
- Enums are serialized by **lowerCamel names** like every other MBox enum (`"diInput"`,
  `"postTrackInserts"`, `"distortedGuitar"`), never by ordinal (spec §7.1). One table per enum in
  `MBoxAnalysisTypes.cpp` gives `toString` / `fromString`.
- Invalid values: `std::optional<double>` in public structs plus a `MBoxAnalysisQuality`; SQL
  `NULL`; JSON `null`. Never NaN/Infinity, never a fake 0 (spec §8.5, §20.6).

### 3.2 Public types: `Sources/Analysis/MBoxAnalysisTypes.h`

JUCE-free (`std::` only, `MBOX_EXPORT` structs), included by `MBoxCoreAudio.h`. The spec allows
one grouped header instead of one per struct (§19); MBox groups related public types already.

```cpp
enum class MBoxInstrumentType { unknown, bass, guitar, cleanGuitar, distortedGuitar, acousticGuitar,
                                leadVocal, backingVocal, kick, snare, tom, hiHat, overhead, room,
                                synth, keys, backingTrack, click, mixBus };       // + keys (see §8)
enum class MBoxAnalysisSourceType { physicalTrack, audioTrack, submix, master };
enum class MBoxAnalysisPoint { diInput, wavSource, postBankSlot, postTrackInserts,
                               postFader, postSubmixInserts, postMasterInserts };   // last 3 reserved except postMasterInserts
enum class MBoxAnalysisAlgorithmType { level, truePeak, fft, frequencyBand, loudness, dynamicRange,
                                       pitch, transient, harmonic, spectral, stereo, noiseFloor, crossTrack };
enum class MBoxAnalysisAggregationMode { timeInterval, tickInterval, beat, measure, songSection, completeRange };
enum class MBoxAnalysisState { idle, preparing, ready, capturing, draining, finalizing, persisting,
                               completed, cancelled, failed };
enum class MBoxAnalysisQuality { valid, insufficientData, notApplicable, discontinuous, incomplete, invalid };
enum class MBoxAnalysisWindowFunction { rectangular, hann, hamming, blackman };
enum class MBoxMeasurementType { samplePeak, truePeak, rms, crestFactor, dcOffset, clippedSamples, clipEvents,
                                 momentaryLoudness, shortTermLoudness, integratedLoudness, loudnessRange,
                                 dynamicRange, peakToLoudnessRatio,
                                 spectralCentroid, spectralFlatness, spectralRolloff, spectralFlux,
                                 fundamentalFrequency, pitchConfidence, pitchDeviation,
                                 onsetCount, attackTime, decayTime,
                                 harmonicToNoiseRatio, oddEvenHarmonicRatio,
                                 noiseFloor, signalToNoiseRatio,
                                 stereoCorrelation, stereoWidth, stereoBalance, discontinuities };
enum class MBoxMeasurementUnit { dbfs, dbtp, lufs, lu, db, hz, seconds, ratio, count, cents };
enum class MBoxChannelScope { mono, left, right, mid, side, stereoSum, stereoPair };
enum class MBoxSpectrumRepresentation { linearPower, linearMagnitude, powerSpectralDensity, dbPower };
enum class MBoxAggregationUnit { seconds, ticks, beats, measures, none };   // spec §7.3: typed interval

struct MBoxFrequencyBand            { std::int64_t m_bandId {}; std::string m_name; float m_minFrequency {}, m_maxFrequency {}; };
struct MBoxAnalysisAlgorithmConfiguration
{
    std::int64_t m_algorithmConfigurationId {};
    MBoxAnalysisAlgorithmType m_algorithmType {};
    bool m_enabled { true };
    double m_windowSeconds {}, m_hopSeconds {};
    std::uint32_t m_fftSize {};                              // 0: none
    MBoxAnalysisWindowFunction m_windowFunction { MBoxAnalysisWindowFunction::hann };
    std::vector<MBoxFrequencyBand> m_frequencyBands;
    MBoxAnalysisAlgorithmParameters m_parameters;            // typed, see below
};
// Typed, validated per-algorithm parameters (spec §7.4: no free-form strings). One struct with
// optional groups; the validator rejects groups that don't match m_algorithmType.
struct MBoxAnalysisAlgorithmParameters
{
    double m_fftOverlap { 0.5 };                                   // fft
    double m_pitchMinHz { 50 }, m_pitchMaxHz { 1000 }, m_pitchConfidence { 0.8 };   // pitch, harmonic
    double m_transientSensitivity { 0.5 }, m_transientMinSeparation { 0.05 };      // transient
    double m_silenceThresholdDbfs { -60 }, m_minQuietSeconds { 0.3 };               // noiseFloor
    int    m_truePeakOversampling { 4 };                           // truePeak
    double m_clipThresholdDbfs { -0.01 };                          // level
    double m_rolloffFraction { 0.85 };                             // spectral
    int    m_harmonicCount { 8 };                                  // harmonic
    std::string m_loudnessMode { "bs1770" };                       // loudness: "bs1770" only for now
};
struct MBoxAnalysisProfile
{
    std::int64_t m_profileId {}; std::uint32_t m_version { 1 };
    std::string m_key;                                       // stable, e.g. "builtin.distortedGuitar"
    std::string m_name, m_description;
    MBoxInstrumentType m_instrumentType {};
    std::vector<MBoxAnalysisPoint> m_applicableAnalysisPoints;
    std::vector<MBoxAnalysisAlgorithmConfiguration> m_algorithmConfigurations;
    bool m_builtIn { false };
};
struct MBoxAnalysisAggregationConfiguration
{
    MBoxAnalysisAggregationMode m_mode {};
    double m_interval {}; MBoxAggregationUnit m_unit {};
    bool m_storeScalarMeasurements { true }, m_storeFrequencyBands { true }, m_storeFullSpectrum { false };
};
struct MBoxAnalysisTapConfiguration
{
    std::int64_t m_tapId {};
    MBoxAnalysisSourceType m_sourceType {};
    int m_trackId {};                 // 0 for master
    int m_bus { 1 };                  // postTrackInserts / postMasterInserts
    MBoxAnalysisPoint m_analysisPoint {};
    MBoxInstrumentType m_instrumentType {};
    std::int64_t m_profileId {}; std::uint32_t m_profileVersion {};
    bool m_enabled { true };
};
struct MBoxCrossTrackAnalysisConfiguration { std::int64_t m_configurationId {}; std::string m_name;
                                             std::vector<std::int64_t> m_sourceTapIds;
                                             std::vector<MBoxAnalysisAlgorithmConfiguration> m_algorithmConfigurations;
                                             bool m_enabled { true }; };
struct MBoxAnalysisConfiguration
{
    std::int64_t m_configurationId {};
    std::string m_playlistName, m_songName;          // replaces songId
    std::string m_name { "Default" };
    std::string m_start, m_end;                      // "bar.beat.division.tick", [start, end)
    bool m_enabled { false };                        // armed: the next play() runs the analysis
    std::vector<MBoxAnalysisAggregationConfiguration> m_aggregations;
    std::vector<MBoxAnalysisTapConfiguration> m_taps;
    std::vector<MBoxCrossTrackAnalysisConfiguration> m_crossTrack;
};
// Results (spec §8): MBoxMeasurement, MBoxFrequencyBandMeasurement, MBoxSpectrumMeasurement,
// MBoxAnalysisFrame, MBoxAnalysisSummary, MBoxAnalysisResult, MBoxCrossTrackAnalysisResult,
// MBoxAnalysisSessionInfo, MBoxAnalysisProgress: the spec's fields with the conventions of §3.1;
// m_value is std::optional<double> plus std::optional<std::int64_t> m_integerValue for counts.
// MBoxAnalysisSessionInfo: m_sessionId, m_playlistName, m_songName, m_configurationId, m_state,
// m_quality, m_startTick, m_endTick, m_startSample, m_endSample, m_sampleRate, m_audioGraphRevision,
// m_droppedBlockCount, m_droppedSampleCount, m_createdAt, m_completedAt (ISO 8601 UTC), m_engineVersion,
// m_errorMessage.
```

The range is kept as `Bar` strings in the configuration (like the locators, which survive
signature edits by clamping) and converted to ticks/frames **at session start**; the session
snapshot stores ticks and frames, as the spec requires. This is the only deviation from the spec's
`int64 startTick` in the configuration, and it keeps one position format across the API.

### 3.3 Internal classes (`Sources/Analysis/`, JUCE allowed)

| Spec class | MBox class / file | Notes |
|---|---|---|
| `MBoxAnalyzer` | `MBoxAnalyzer.{h,cpp}` | Message thread. Arms, prepares, starts, cancels, owns the session and threads, reports events. Never runs DSP or the transport directly: it sends renderer commands. |
| `MBoxAnalysisSession` | `MBoxAnalysisSession.{h,cpp}` | Snapshot: config, profiles, `MBoxTimeline`, frames, latency offsets, graph revision, processing snapshot JSON. Owns taps and contexts. |
| `MBoxAnalysisTap`, `MBoxCaptureBuffer`, `MBoxCaptureBlock` | `MBoxAnalysisCapture.{h,cpp}` | One `MBoxCaptureBuffer` per tap: `juce::AbstractFifo` of block headers + one per-channel float ring (capacity 2 s, rounded to a power of two). `tryPush` writes all or nothing; a full buffer increments `m_droppedBlocks/Samples` and marks the tap `discontinuous` (spec §7.7). |
| (new) `MBoxAnalysisCapturePlan` | `MBoxAnalysisCapture.h` | What the audio thread sees: per song-track index, pointers to its taps (`di`, `postSlot`, `wav`, `postInserts[3]`) and `master[3]`; the render-frame gates; the stop frame; flags. Published by atomic pointer with a generation, retired on the message thread (same pattern as `MBoxPlaylistPlayer`). |
| `MBoxAnalysisContext` | `MBoxAnalysisSession.h` | One per enabled tap: algorithm instances (never shared), shared FFT cache, accumulator, counters. |
| `MBoxAnalysisWorker` | `MBoxAnalysisWorker.{h,cpp}` | One `juce::Thread`. Fair round-robin (at most N blocks per context per pass). Drains after the audio thread's `m_captureFinished` (release/acquire). |
| `MBoxAnalysisAlgorithm` + 12 analyzers | `Algorithms/MBoxAnalysisAlgorithm.h`, grouped `.cpp`s: `MBoxLevelAlgorithms` (level, true peak), `MBoxSpectralAlgorithms` (FFT, bands, spectral, harmonic), `MBoxLoudnessAlgorithms` (loudness, dynamic range), `MBoxTimeAlgorithms` (pitch, transient, noise), `MBoxStereoAlgorithm` | `prepare (sampleRate, channels, config)`, `reset()`, `process (const MBoxAudioView&, MBoxMeasurementSink&)`, `finalize (MBoxMeasurementSink&)`. No song, SQL or TCP. |
| `MBoxAnalysisResultAccumulator` | `MBoxAnalysisAccumulator.{h,cpp}` | Keeps underlying statistics (sum of squares, maxima, counts, linear power, loudness block lists), never averages dB (spec §9.2). |
| `MBoxCrossTrackAnalysisContext` | `MBoxCrossTrackContext.{h,cpp}` | Phase 6; consumes the contexts' time-aligned intermediate frames, no extra capture. |
| 3 repositories | `Persistence/MBoxAnalysisRepositories.{h,cpp}` | Profile, configuration and result repositories over `MBoxSqlite`. |
| (new) `MBoxSqlite` | `Persistence/MBoxSqlite.{h,cpp}` | RAII `Database`, `Statement` (prepared, typed bind/get, `std::optional`), `Transaction` (rollback on destruction). |
| (new) `MBoxAnalysisDatabase` | `Persistence/MBoxAnalysisDatabase.{h,cpp}` | Opens `analysis.db`, pragmas, runs migrations, seeds, owns connections. |

---

## 4. Capture and transport integration

### 4.1 Publishing the capture plan

The analyzer builds the session and its plan on the message thread (all buffers preallocated,
algorithms prepared), then `MBoxRenderer::publishCapturePlan (plan)`. The audio thread picks it up
at the start of a block, like a player. A plan is valid for one player generation: if the player
changes, the renderer ignores the plan and raises `m_interrupted` (structural changes are rejected
anyway, §4.6). Plans are retired with `collectGarbage()` once the audio thread acknowledges.
Session-owned buffers live until both the audio thread (acknowledged generation) and the worker
(joined or idle) have released them (spec §7.11).

### 4.2 Capture points in `MBoxRenderer`

| Point | Where (`MBoxRenderer.cpp`) | Channels |
|---|---|---|
| `diInput` | `renderSegment`, `TrackType::Physical`, after copying the input into `mono`, **before** `m_liveInput->process` | 1 |
| `postBankSlot` | same, right after `m_liveInput->process` | 1 |
| `wavSource` | `TrackType::Audio`, after `renderClip` | 2 |
| `postTrackInserts` (bus b) | `mixIntoBus`, after `inserts.process`, before gain/pan (pre-fader, as the spec defines) | 1 or 2 |
| `postMasterInserts` (bus b) | per bus loop, after `m_masterChains[b]->process`, before master volume/balance | 2 |

Each capture is one `if (tap != nullptr) tap->capture (...)` with a pointer from the plan: no
lookup, no branch cost when analysis is off (the plan pointer is null).

### 4.3 Timing: render frame → song frame

The renderer's `m_position` is what is heard. Recorded sources are read `D = R + Mmax` frames
ahead (R: `m_recordedReadAhead`, Mmax: `m_maxMasterLatency`); the renderer captures the recorded
points with `p - primeRemaining` (the position that maps to them while it primes after a jump),
and doesn't capture the live points and masters while priming.
Each tap gets a constant offset at session start so all taps are gated on the **same song range**
`[startFrame, endFrame)` (spec §6.2, §20.1):

| Point | Song frame of the sample rendered at `p` |
|---|---|
| `wavSource` | `p + D` (offset `-D`) |
| `postTrackInserts` (WAV) | `p + Mmax` (offset `-Mmax`) |
| `postMasterInserts` | `p` (recorded material; live inputs lag by their own chains; on a bus whose live inputs bypass its master, they are captured after joining behind it, without its latency) |
| `diInput` | `p` (the musician plays along with what they hear) |
| `postBankSlot` | `p - slot` (the slot chain in use at the analysis start, its alignment group padding included) |
| `postTrackInserts` (physical) | `p - slot - inserts on that bus` (both with their alignment group padding) |

Device input/output latency is not included (decision D6). The tap stores its offset as
`m_effectiveLatencySamples` (session tap snapshot). A block straddling a boundary is cut so only
the valid part is captured (spec §6.2).

### 4.4 Analysis playback

New renderer command `PlayAnalysis {startFrame, stopFrame, countIn}`:

1. **Play with analysis armed** (`MBoxCoreAudio::play()` or TCP `startAnalysis`, the same path,
   spec §17.3): the analyzer validates (song selected and loaded, range inside the locators,
   `start < end`, tuner off, no session active), loads the configuration and profiles, builds the
   session and plan, inserts the session row (`preparing`), publishes the plan (`ready`), then
   sends `PlayAnalysis`.
2. The renderer starts at `startFrame - countIn` (decision D3: the count-in plays before the
   analysis start when the metronome isn't Off, so musicians can come in mid-song; the clicks are
   computed at preparation and carried by the plan). The 10 ms transport fade-in happens during
   the count-in. State `capturing` once the first tap passes its gate.
3. `stopFrame = endFrame + the largest tap offset` (post-roll so the latest tap still sees
   `endFrame`). `processChunk` splits the chunk exactly there, like the song end: the stop is
   enforced on the audio thread, not by an asynchronous notification (spec §15). The renderer then
   sets `m_captureFinished` (release, after the last push), fades out over 10 ms, and ends
   **Paused at `startFrame`** (decision D2).
4. The analyzer's timer sees the flag → `draining`; worker drains → `finalizing` → results to the
   persistence thread → `persisting` → transaction committed → `completed`, then
   `analysisCompleted` event. A persist failure gives `failed`, never `completed` (spec §13.7).

No looping, no auto-restart. Every new analysis starts from the configured start (spec §6.1).

### 4.5 Interruption policy (spec §6.4 "define explicit cancellation")

During `ready`/`capturing`: `stop`, `pause`, `playFrom`, `selectSong`, reaching the song end
(impossible if the range is validated) or a new player → the renderer sets `m_interrupted` with the
reason; the analyzer moves the session to **`cancelled`**, discards its frames, and keeps the
session row (`state = cancelled`, reason in `error_message`) for history. `cancelAnalysis()` does
the same and stops the transport. A capture overflow does not stop playback: the tap is marked
`incomplete`/`discontinuous` and the session still completes with that quality.

### 4.6 Guards while a session is active (`preparing` … `persisting`)

Rejected with `MBoxResult::fail("An analysis is running")`: `songChanged`, `rigChanged`,
`banksChanged`, `selectSong` (other song), playlist/song remove, `setAudioDevice`, `setBufferSize`,
`setTunerOn`, `importAudioFile`, every structural insert change, and (spec §18.4) `setEffectParameter`
/ `setEffectBypass`. Mix values (volume, pan, mute, solo) stay allowed: they act after
`postTrackInserts` and only change the master tap, which the processing snapshot records at start.
Monitoring and metronome changes stay allowed.

### 4.7 Memory and CPU bounds

- Taps per song at most 16 tracks × (3 + 2 extra buses) + 3 masters = 83; each tap 2 s per
  channel (≈ 345 KB stereo). Only enabled taps are allocated.
- Results are bounded per session by the aggregation settings; spectra are stored only where
  `storeFullSpectrum` is set (default: complete range only; spec §9.3 example ≈ 315 MiB otherwise).
- Benchmarks in phase 7 (spec §21.6): callback mean/p95/p99/max with analysis off, 1 tap, all taps,
  32-sample buffer with real plugins; worker CPU; ring occupancy; drops; DB growth.

---

## 5. SQLite: build, open, migrate

### 5.1 Build

- Vendor the SQLite amalgamation (`sqlite3.c`, `sqlite3.h`, public domain) under
  `ThirdParty/sqlite/` with its version in a README. No network at configure time, same on
  Windows/macOS/Linux.
- Add `ThirdParty/sqlite/sqlite3.c` to `MBoxCoreSources` (the project already enables `C`), with
  `SQLITE_THREADSAFE=2` (one connection per thread), `SQLITE_DEFAULT_FOREIGN_KEYS=1`,
  `SQLITE_OMIT_LOAD_EXTENSION`, `SQLITE_DQS=0`, `SQLITE_DEFAULT_WAL_SYNCHRONOUS=1`. In the shared
  library its symbols are hidden by the existing visibility presets.
- Risk: an embedded host app that links another SQLite would clash on `sqlite3_*` symbols. If that
  happens, rename with `SQLITE_API` + a prefix header. Not needed today.
- Add `juce::juce_dsp` to `MBoxCoreSources` at the same time (for the algorithms).

### 5.2 Opening

`MBoxAnalysisDatabase::open (dataFolder / "analysis.db")` at startup, after `MBoxStorage::load`:

1. Open (create if missing). `PRAGMA journal_mode=WAL; foreign_keys=ON; busy_timeout=2000;
   synchronous=NORMAL`.
2. Read `PRAGMA user_version`.
   - Newer than the library knows → **analysis disabled**, error in `getInitialisationResult()`
     message and an `error` event; nothing is written. The rest of the library works (an analysis
     failure never prevents playing a show).
   - Older (and > 0) → copy the file to `analysis.db.v<N>.bak` (through the existing temp-file
     convention), then migrate.
3. Run each pending migration in **its own transaction**, setting `user_version` inside it, so a
   crash leaves the previous version intact.
4. `PRAGMA quick_check` failure → rename the file to `analysis.db.corrupt-<date>` and start a new
   database (historical results are lost but the rack still runs), with an error event.

Connections: one on the message thread (configuration, profiles, small session-state updates,
all reads for the API/TCP), one on the persistence thread (bulk results). WAL lets reads run while
results are written.

### 5.3 Migrations

```cpp
struct Migration { int m_version; const char* m_sql; std::function<juce::Result (MBoxSqlite::Database&)> m_seed; };
// Ordered, append-only. Never edit a released migration; add a new one.
static const Migration migrations[] = {
    { 1, schemaV1Sql, nullptr },                  // all tables and indexes (§5.4)
    { 2, nullptr, seedBuiltInProfilesV1 },        // the profiles of §8, version 1
};
```

Seeding is a migration, so it runs **once**: customized or added profiles are never overwritten at
startup (spec §14.1). A later improvement to a built-in profile is a new migration that inserts
**version 2** of that `profile_key`; version 1 stays for the sessions that reference it. Built-in
profiles are defined in `MBoxAnalysisBuiltInProfiles.cpp` as JSON (raw string literal) parsed by
the same profile JSON reader as TCP `createAnalysisProfile`, so that reader is tested by the seed.

### 5.4 Schema v1

Spec §13 tables, with these changes: `song_id` → `playlist_name` + `song_name`; `source_id` →
`track_id` + `bus`; `bank_slot_id` → `bank` + `slot`; `profile_key`; position text columns;
explicit cascades. All enum columns hold the lowerCamel names of §3.1, checked by `CHECK` where the
list is short.

```sql
CREATE TABLE analysis_profile (
  profile_id INTEGER NOT NULL, version INTEGER NOT NULL,
  profile_key TEXT NOT NULL,                  -- "builtin.kick", "user.<uuid>"
  name TEXT NOT NULL, description TEXT NOT NULL DEFAULT '',
  instrument_type TEXT NOT NULL, applicable_points_json TEXT NOT NULL,
  is_builtin INTEGER NOT NULL DEFAULT 0, created_at TEXT NOT NULL,
  PRIMARY KEY (profile_id, version), UNIQUE (profile_key, version));
CREATE TABLE analysis_profile_algorithm (
  id INTEGER PRIMARY KEY, profile_id INTEGER NOT NULL, profile_version INTEGER NOT NULL,
  sort_order INTEGER NOT NULL, algorithm_type TEXT NOT NULL, enabled INTEGER NOT NULL,
  window_seconds REAL, hop_seconds REAL, fft_size INTEGER, window_function TEXT,
  parameters_json TEXT NOT NULL DEFAULT '{}',          -- validated against the typed struct on read and write
  FOREIGN KEY (profile_id, profile_version) REFERENCES analysis_profile ON DELETE CASCADE);
CREATE TABLE analysis_frequency_band (
  id INTEGER PRIMARY KEY,
  algorithm_configuration_id INTEGER NOT NULL REFERENCES analysis_profile_algorithm(id) ON DELETE CASCADE,
  sort_order INTEGER NOT NULL, name TEXT NOT NULL,
  min_frequency REAL NOT NULL, max_frequency REAL NOT NULL, CHECK (min_frequency < max_frequency));

CREATE TABLE analysis_configuration (
  id INTEGER PRIMARY KEY,
  playlist_name TEXT NOT NULL, song_name TEXT NOT NULL,          -- replaces song_id
  name TEXT NOT NULL DEFAULT 'Default',
  start_position TEXT NOT NULL, end_position TEXT NOT NULL,      -- "bar.beat.division.tick"
  enabled INTEGER NOT NULL DEFAULT 0, created_at TEXT NOT NULL, updated_at TEXT NOT NULL,
  UNIQUE (playlist_name COLLATE NOCASE, song_name COLLATE NOCASE, name));
CREATE TABLE analysis_tap_configuration (
  id INTEGER PRIMARY KEY,
  configuration_id INTEGER NOT NULL REFERENCES analysis_configuration(id) ON DELETE CASCADE,
  source_type TEXT NOT NULL, track_id INTEGER NOT NULL, bus INTEGER NOT NULL DEFAULT 1,
  analysis_point TEXT NOT NULL, instrument_type TEXT NOT NULL,
  profile_id INTEGER NOT NULL, profile_version INTEGER NOT NULL, enabled INTEGER NOT NULL,
  FOREIGN KEY (profile_id, profile_version) REFERENCES analysis_profile ON DELETE RESTRICT,
  UNIQUE (configuration_id, source_type, track_id, bus, analysis_point));
CREATE TABLE analysis_aggregation_configuration (
  id INTEGER PRIMARY KEY,
  configuration_id INTEGER NOT NULL REFERENCES analysis_configuration(id) ON DELETE CASCADE,
  aggregation_mode TEXT NOT NULL, interval_value REAL, interval_unit TEXT NOT NULL,
  store_scalar_measurements INTEGER NOT NULL, store_frequency_bands INTEGER NOT NULL,
  store_full_spectrum INTEGER NOT NULL);
CREATE TABLE analysis_cross_track_configuration (
  id INTEGER PRIMARY KEY,
  configuration_id INTEGER NOT NULL REFERENCES analysis_configuration(id) ON DELETE CASCADE,
  name TEXT NOT NULL, enabled INTEGER NOT NULL, algorithm_configuration_json TEXT NOT NULL);
CREATE TABLE analysis_cross_track_configuration_source (
  cross_track_configuration_id INTEGER NOT NULL REFERENCES analysis_cross_track_configuration(id) ON DELETE CASCADE,
  tap_configuration_id INTEGER NOT NULL REFERENCES analysis_tap_configuration(id) ON DELETE CASCADE,
  source_order INTEGER NOT NULL, PRIMARY KEY (cross_track_configuration_id, tap_configuration_id));

CREATE TABLE analysis_session (
  id INTEGER PRIMARY KEY,
  playlist_name TEXT NOT NULL, song_name TEXT NOT NULL,          -- replaces song_id
  configuration_id INTEGER REFERENCES analysis_configuration(id) ON DELETE SET NULL,
  state TEXT NOT NULL, quality TEXT,
  start_tick INTEGER NOT NULL, end_tick INTEGER NOT NULL,
  start_sample INTEGER NOT NULL, end_sample INTEGER NOT NULL,
  sample_rate REAL NOT NULL, audio_block_size INTEGER NOT NULL, audio_graph_revision INTEGER NOT NULL,
  engine_version TEXT NOT NULL,
  tempo_map_snapshot_json TEXT NOT NULL, configuration_snapshot_json TEXT NOT NULL,
  processing_snapshot_json TEXT NOT NULL,
  dropped_block_count INTEGER NOT NULL DEFAULT 0, dropped_sample_count INTEGER NOT NULL DEFAULT 0,
  created_at TEXT NOT NULL, completed_at TEXT, error_message TEXT);
CREATE TABLE analysis_session_tap (
  id INTEGER PRIMARY KEY,
  session_id INTEGER NOT NULL REFERENCES analysis_session(id) ON DELETE CASCADE,
  original_tap_configuration_id INTEGER,          -- no FK: history survives config edits
  source_type TEXT NOT NULL, track_id INTEGER NOT NULL, bus INTEGER NOT NULL,
  source_name TEXT NOT NULL, analysis_point TEXT NOT NULL, instrument_type TEXT NOT NULL,
  profile_id INTEGER NOT NULL, profile_version INTEGER NOT NULL,
  channel_count INTEGER NOT NULL, effective_latency_samples INTEGER NOT NULL,
  captured_sample_count INTEGER NOT NULL DEFAULT 0, processed_sample_count INTEGER NOT NULL DEFAULT 0,
  dropped_sample_count INTEGER NOT NULL DEFAULT 0, quality TEXT, profile_snapshot_json TEXT NOT NULL,
  FOREIGN KEY (profile_id, profile_version) REFERENCES analysis_profile ON DELETE RESTRICT);
CREATE TABLE analysis_session_tap_segment (
  id INTEGER PRIMARY KEY,
  session_tap_id INTEGER NOT NULL REFERENCES analysis_session_tap(id) ON DELETE CASCADE,
  start_sample INTEGER NOT NULL, end_sample INTEGER NOT NULL, bank INTEGER, slot INTEGER,
  profile_id INTEGER NOT NULL, profile_version INTEGER NOT NULL,
  effective_latency_samples INTEGER NOT NULL, quality TEXT);

CREATE TABLE analysis_result (
  id INTEGER PRIMARY KEY,
  session_id INTEGER NOT NULL REFERENCES analysis_session(id) ON DELETE CASCADE,
  result_type TEXT NOT NULL CHECK (result_type IN ('tap', 'crossTrack')),
  session_tap_id INTEGER REFERENCES analysis_session_tap(id) ON DELETE CASCADE,
  name TEXT NOT NULL, quality TEXT NOT NULL,
  CHECK ((result_type = 'tap') = (session_tap_id IS NOT NULL)));
CREATE TABLE analysis_result_source (
  result_id INTEGER NOT NULL REFERENCES analysis_result(id) ON DELETE CASCADE,
  session_tap_id INTEGER NOT NULL REFERENCES analysis_session_tap(id) ON DELETE CASCADE,
  source_order INTEGER NOT NULL, PRIMARY KEY (result_id, session_tap_id));
CREATE TABLE analysis_result_frame (
  id INTEGER PRIMARY KEY,
  result_id INTEGER NOT NULL REFERENCES analysis_result(id) ON DELETE CASCADE,
  frame_type TEXT NOT NULL CHECK (frame_type IN ('summary', 'frame')),
  aggregation_mode TEXT NOT NULL, start_sample INTEGER NOT NULL, end_sample INTEGER NOT NULL,
  start_tick REAL NOT NULL, end_tick REAL NOT NULL, bank INTEGER, slot INTEGER, quality TEXT NOT NULL);
CREATE TABLE analysis_measurement (
  id INTEGER PRIMARY KEY,
  frame_id INTEGER NOT NULL REFERENCES analysis_result_frame(id) ON DELETE CASCADE,
  algorithm_configuration_id INTEGER, measurement_type TEXT NOT NULL, channel_scope TEXT NOT NULL,
  unit TEXT NOT NULL, value_real REAL, value_integer INTEGER,
  measurement_start_sample INTEGER NOT NULL, measurement_end_sample INTEGER NOT NULL, quality TEXT NOT NULL,
  CHECK (quality <> 'valid' OR value_real IS NOT NULL OR value_integer IS NOT NULL));
CREATE TABLE analysis_frequency_band_measurement (
  id INTEGER PRIMARY KEY,
  frame_id INTEGER NOT NULL REFERENCES analysis_result_frame(id) ON DELETE CASCADE,
  algorithm_configuration_id INTEGER, band_id INTEGER, band_name TEXT NOT NULL,
  min_frequency REAL NOT NULL, max_frequency REAL NOT NULL,
  linear_energy REAL, relative_energy REAL, level_db REAL, channel_scope TEXT NOT NULL, quality TEXT NOT NULL);
CREATE TABLE analysis_spectrum (
  id INTEGER PRIMARY KEY,
  frame_id INTEGER NOT NULL REFERENCES analysis_result_frame(id) ON DELETE CASCADE,
  algorithm_configuration_id INTEGER, fft_size INTEGER NOT NULL, bin_count INTEGER NOT NULL,
  sample_rate REAL NOT NULL, frequency_resolution REAL NOT NULL, window_function TEXT NOT NULL,
  representation TEXT NOT NULL, normalization TEXT NOT NULL, channel_scope TEXT NOT NULL,
  measurement_start_sample INTEGER NOT NULL, measurement_end_sample INTEGER NOT NULL,
  encoding TEXT NOT NULL DEFAULT 'f32le', encoding_version INTEGER NOT NULL DEFAULT 1,
  spectrum_data BLOB NOT NULL, quality TEXT NOT NULL);

-- Indexes (spec §13.6, adapted)
CREATE INDEX ix_session_song   ON analysis_session (playlist_name COLLATE NOCASE, song_name COLLATE NOCASE, created_at);
CREATE INDEX ix_session_state  ON analysis_session (state);
CREATE INDEX ix_config_song    ON analysis_configuration (playlist_name COLLATE NOCASE, song_name COLLATE NOCASE);
CREATE INDEX ix_session_tap    ON analysis_session_tap (session_id, source_type, track_id, analysis_point);
CREATE INDEX ix_result         ON analysis_result (session_id, session_tap_id);
CREATE INDEX ix_frame          ON analysis_result_frame (result_id, start_sample, end_sample);
CREATE INDEX ix_measurement    ON analysis_measurement (frame_id, measurement_type);
CREATE INDEX ix_band           ON analysis_frequency_band_measurement (frame_id, band_id);
CREATE INDEX ix_spectrum       ON analysis_spectrum (frame_id, fft_size);
CREATE INDEX ix_profile        ON analysis_profile (instrument_type, name);
```

Profiles referenced by a session tap or a tap configuration cannot be deleted (`RESTRICT`);
editing a profile always inserts a new version (spec §13.2).

### 5.5 Keeping `playlist_name` / `song_name` in sync

There is no song table to cascade from, so `MBoxCoreAudio` calls the analysis database after each
successful model/folder operation:

| API call | Database effect (one transaction) |
|---|---|
| `renamePlaylist (old, new)` | `UPDATE analysis_configuration / analysis_session SET playlist_name = new WHERE playlist_name = old COLLATE NOCASE` |
| `renameSong (p, old, new)` | same for `song_name` within `p` |
| `copyPlaylist (p, new)` | copy each song's configurations (taps, aggregations, cross-track) to `new`; **not** the sessions (history belongs to what was played) |
| `removeSong` / `removePlaylist` | delete configurations and sessions (decision D4, since the song folder goes to `.trash` and a later song with the same name must not inherit its history) |

A failure there is logged and reported as an `error` event but does not undo the rename (the
JSON data is the reference). At startup, configurations whose song no longer exists are reported
by `getAnalysisConfigurations` as orphaned rather than deleted silently.

`COLLATE NOCASE` only folds ASCII; MBox names compare ignoring case with Unicode rules
(`compareIgnoreCase`). The repositories therefore always pass the **model's exact spelling** (they
look the song up in the model first), so the collation only matters for non-ASCII case variants,
which the model already forbids as duplicates.

---

## 6. DSP conventions (spec §8.6–§8.7, §9.2, §10)

- Sample rate is 44100 Hz only (`supportedSampleRate`); the session still stores it, and bands are
  validated against Nyquist.
- **Level**: sample peak (dBFS), RMS (dBFS, full-scale sine = −3.01 dBFS), crest factor (dB), DC
  offset (linear and dBFS), clipped samples (|x| ≥ threshold), clip events (runs ≥ 3 samples).
- **True peak**: 4× oversampling (`juce::dsp::Oversampling`, FIR equiripple), dBTP, per ITU-R
  BS.1770-4 Annex 2.
- **Loudness**: BS.1770-4 K-weighting (two biquads computed for the sample rate), momentary
  (400 ms, 100 ms hop), short-term (3 s), integrated (−70 LUFS absolute, −10 LU relative gate),
  LRA per EBU Tech 3342. A mono tap is measured as one channel (weight 1.0), so it reads about
  3 dB lower than the same signal played dual-mono (decision D7: documented, not compensated).
- **FFT**: `juce::dsp::FFT` real transform; one-sided spectrum of `fftSize/2 + 1` bins including DC
  and Nyquist; stored representation `linearPower`, `normalization = "amplitudeCorrected"` (a
  full-scale bin-centred sine reads 0 dBFS in its bin). One FFT per window is shared by bands,
  spectral and harmonic algorithms when size, window, hop and channel match (spec §7.8).
- **Bands**: `linear_energy` = mean-square power in the band (energy-corrected window, Parseval),
  `level_db` = 10·log10 of it in dBFS (RMS convention: the bands of a signal sum to its RMS²),
  `relative_energy` = band / total power in 20 Hz–Nyquist.
- **Aggregation**: peaks by max, RMS/bands/spectra by weighted mean of linear power, counts by sum
  over unique events (onsets de-duplicated by position across overlapping windows), loudness from
  the stored 400 ms block powers, stereo correlation from accumulated `ΣL², ΣR², ΣLR`, pitch from
  confidence-filtered median and spread. Never averaged in dB (spec §9.2).
- **Validity**: stereo on mono → `notApplicable`; window shorter than needed → `insufficientData`;
  overflow → `discontinuous`; pitch under its confidence threshold → `invalid`; noise floor with no
  quiet segment ≥ `minQuietSeconds` → `insufficientData`; digital silence → `valid` with
  `value = null`, unit dBFS, and a `silent` flag in the frame (−∞ is never emitted).
- **Warm-up**: measurements whose window started before the first captured sample are
  `insufficientData` (spec §20.2); with the count-in (D3) the plugins are already running.

---

## 7. Default configuration

When a song has no configuration, `getAnalysisConfiguration` returns a generated one (saved on the
first `setAnalysis...` call):

- Range: the song's locators. `enabled = false`.
- Aggregations: `timeInterval 0.25 s` (scalars + bands), `measure 1` (scalars + bands; phase 6),
  `completeRange` (scalars + bands + full spectrum).
- Taps: every physical track → `diInput` + `postBankSlot` + `postTrackInserts` bus 1; every audio
  track → `wavSource` + `postTrackInserts` bus 1; `master` bus 1 → `postMasterInserts`.
  Instrument type `unknown` and the **Generic** profile (or the matching DI profile for `diInput`),
  until the user picks an instrument; picking an instrument selects the built-in profile for that
  instrument and point (§8 "Default for").

---

## 8. Built-in instrument profiles (seed migration 2)

### 8.1 Algorithm defaults

Every profile lists its algorithms; omitted parameters take these defaults.

| Algorithm | Default settings |
|---|---|
| `level` | window 0.05 s, hop 0.05 s, clip threshold −0.01 dBFS |
| `truePeak` | 4× oversampling |
| `loudness` | `bs1770`: momentary, short-term, integrated, LRA |
| `fft` | 4096, Hann, overlap 0.5 |
| `frequencyBand` | on the profile's first FFT, with the profile's bands |
| `spectral` | centroid, flatness, rolloff 0.85, flux; on the first FFT |
| `dynamicRange` | crest factor stats, peak-to-loudness ratio, DR = P95 − P10 of 400 ms RMS (gated −70 dBFS) |
| `transient` | spectral-flux onsets, sensitivity 0.5, min separation 0.05 s, attack (10→90 %) and decay (−20 dB) times |
| `pitch` | YIN, window 2048, confidence 0.8, range per profile |
| `harmonic` | needs pitch; 8 harmonics, HNR, odd/even ratio |
| `noiseFloor` | quiet = RMS(50 ms) below −50 dBFS for ≥ 0.3 s |
| `stereo` | window 0.4 s: correlation, width (S/M), L/R balance; `notApplicable` on mono |

"Core" below = `level`, `truePeak`, `loudness`, `fft`, `frequencyBand`, `spectral`, `dynamicRange`.

### 8.2 Profiles

Ids 1–99 are reserved for built-ins (user profiles start at 1000); keys are `builtin.<name>`.

| Id | Key / name | Instrument | Points | Algorithms (besides Core unless noted) | Bands (Hz) |
|---|---|---|---|---|---|
| 1 | `guitarDI` — Guitar DI | guitar | diInput | **Only** level, truePeak, fft, frequencyBand, dynamicRange, noiseFloor, transient, pitch 70–1400 (0.7) | Sub 20–70 · Fundamental 70–330 · Harmonics 330–1500 · Upper 1500–5000 · Hiss 5000–16000 |
| 2 | `cleanGuitar` — Clean guitar | cleanGuitar | postBankSlot, postTrackInserts | transient, pitch 70–1400 (0.7, polyphony → often `invalid`), noiseFloor | Low 20–80 · Body 80–250 · LowMid 250–500 · Mid 500–2000 · Presence 2000–5000 · Sparkle 5000–12000 |
| 3 | `distortedGuitar` — Distorted guitar | distortedGuitar | postBankSlot, postTrackInserts | second fft 8192; transient; noiseFloor; pitch **off** (spec §10.4) | SubLow 20–80 · Body 80–150 · LowMid 150–350 · Midrange 350–2000 · HarshnessRegion 2000–5000 · FizzRegion 5000–10000 (spec §10.3) |
| 4 | `acousticGuitar` — Acoustic guitar | acousticGuitar | diInput, postBankSlot, postTrackInserts | transient, pitch 70–1400 (0.7), noiseFloor | Boom 60–200 · Body 200–500 · Mid 500–2000 · Presence 2000–5000 · Air 5000–16000 |
| 5 | `bassDI` — Bass DI | bass | diInput | **Only** level, truePeak, fft 8192, frequencyBand, dynamicRange, noiseFloor, transient, pitch 28–400 (0.8; 5-string low B 30.9 Hz) | Sub 20–60 · Fundamental 40–250 (overlaps on purpose) · Harmonics 250–1500 · StringNoise 1500–5000 |
| 6 | `bass` — Bass | bass | postBankSlot, postTrackInserts, wavSource | fft **8192** replaces 4096; harmonic; transient; pitch 28–400 (0.8) | SubBass 20–60 · LowEnd 60–250 · HarmonicDefinition 250–4000 · Attack 4000–8000 (spec §10.3 + attack) |
| 7 | `synth` — Synth | synth | postBankSlot, postTrackInserts, wavSource | stereo | Sub 20–60 · Bass 60–250 · LowMid 250–500 · Mid 500–2000 · UpperMid 2000–5000 · Presence 5000–10000 · Air 10000–20000 |
| 8 | `keys` — Keys / piano | keys | postBankSlot, postTrackInserts, wavSource | stereo, transient | Low 27–120 · Body 120–500 · Mid 500–2000 · Presence 2000–5000 · Air 5000–16000 |
| 9 | `kick` — Kick | kick | all except master | fft 8192 for low-end resolution; transient (sensitivity 0.6, min sep 0.06 s); noiseFloor (bleed between hits) | Sub 20–40 · Punch 40–100 · LowMid 100–250 · Boxiness 250–600 · Mid 600–2000 · Attack 2000–5000 · Click 5000–10000 |
| 10 | `snare` — Snare | snare | all except master | transient (0.6, 0.05 s); noiseFloor | Low 20–120 · Body 120–250 · LowMid 250–500 · Ring 500–1000 · Attack 1000–5000 · Brightness 5000–10000 · Air 10000–16000 |
| 11 | `tom` — Toms | tom | all except master | transient (0.6, 0.08 s); pitch 50–300 (0.6: shell resonance/tuning); noiseFloor | Low 20–60 · Fundamental 60–250 · Boxiness 250–600 · Mid 600–2000 · Attack 2000–6000 · Air 6000–12000 |
| 12 | `hiHat` — Hi-hat | hiHat | all except master | transient (0.5, 0.04 s) | Bleed 20–400 · Clang 400–1500 · Body 1500–6000 · Sizzle 6000–12000 · Air 12000–20000 |
| 13 | `overhead` — Overheads | overhead | all except master | stereo (on WAV stems; mono taps `notApplicable`); transient | LowBleed 20–150 · Body 150–500 · Mid 500–2000 · Presence 2000–6000 · Cymbals 6000–12000 · Air 12000–20000 |
| 14 | `room` — Room mics | room | all except master | stereo; noiseFloor | Low 20–150 · Body 150–500 · Mid 500–2000 · Presence 2000–6000 · Air 6000–20000 |
| 15 | `leadVocal` — Lead vocal | leadVocal | diInput, postBankSlot, postTrackInserts, wavSource | pitch 80–1100 (0.8); harmonic; noiseFloor | Rumble 20–100 · Body 100–500 · Honk 500–1500 · Presence 2000–5000 · Sibilance 5000–10000 · Air 10000–16000 (spec §10.3 + rumble/honk/air) |
| 16 | `backingVocal` — Backing vocal | backingVocal | same as lead | pitch 80–1100 (0.7); noiseFloor | same as lead vocal |
| 17 | `backingTrack` — Backing track | backingTrack | wavSource, postTrackInserts | stereo | Sub 20–60 · Bass 60–250 · LowMid 250–500 · Mid 500–2000 · UpperMid 2000–4000 · Presence 4000–6000 · Brilliance 6000–20000 |
| 18 | `masterMix` — Master mix | mixBus | postMasterInserts | stereo; fft 8192 | same 7 bands as backing track |
| 19 | `generic` — Generic | unknown | all | Core only | same 7 bands as backing track |
| 20 | `clickCue` — Click / cue | click | wavSource, postTrackInserts | **Only** level, truePeak, loudness (to check click level and bleed) | — |

Choices worth noting:
- DI profiles measure input quality (gain, clipping, noise, pitch), not tone (spec §10.2).
- Bands overlap only where the instrument's fundamental straddles them (bass DI); otherwise they
  are contiguous so `relative_energy` sums to ~1.
- All bands are configurable starting points, not judgements (spec §10.3). Extended-range
  instruments (7-string, drop tunings) get custom versions via `updateAnalysisProfile` (spec §10.4).
- Profile 20 exists because info/click content in WAV stems is common; info tracks themselves are
  not tapped.

---

## 9. Public API (`MBoxCoreAudio.h`)

Std-only, message thread, `MBoxResult` for failures, positions as strings, like the rest of the
API (spec §16). Results are returned as copies of the public structs (thread-safe snapshots, spec
§8.9); internal analyzer classes are never exposed.

```cpp
// Profiles
std::vector<MBoxAnalysisProfile> getAnalysisProfiles() const;                    // latest version of each
std::optional<MBoxAnalysisProfile> getAnalysisProfile (std::int64_t id, int version = 0) const;   // 0 = latest
std::vector<MBoxAnalysisProfile> getApplicableAnalysisProfiles (MBoxInstrumentType, MBoxAnalysisPoint) const;
MBoxResult createAnalysisProfile (MBoxAnalysisProfile& profile);                 // fills id/version
MBoxResult updateAnalysisProfile (MBoxAnalysisProfile& profile);                 // inserts a new version

// Configuration (per song)
MBoxAnalysisConfiguration getAnalysisConfiguration (const std::string& playlistName, const std::string& songName) const;
MBoxResult setAnalysisConfiguration (MBoxAnalysisConfiguration& configuration);
MBoxResult setAnalysisRange (const std::string& playlist, const std::string& song, const std::string& start, const std::string& end);
std::vector<MBoxAnalysisTapConfiguration> getAvailableAnalysisTaps (const std::string& playlist, const std::string& song) const;
MBoxResult setAnalysisTapProfile (const std::string& playlist, const std::string& song, std::int64_t tapId,
                                  MBoxInstrumentType instrument, std::int64_t profileId, int profileVersion);
MBoxResult setAnalysisTapEnabled (const std::string& playlist, const std::string& song, std::int64_t tapId, bool enabled);
MBoxResult setAnalysisEnabled (bool enabled);           // arms the selected song: play() then runs it

// Execution (same path as play() when armed)
MBoxResult startAnalysis();
MBoxResult cancelAnalysis();
MBoxAnalysisProgress getAnalysisProgress() const;       // state, playback and processing progress

// History and results
std::vector<MBoxAnalysisSessionInfo> getAnalysisSessions (const std::string& playlist, const std::string& song) const;
std::optional<MBoxAnalysisSessionInfo> getAnalysisSession (std::int64_t sessionId) const;
std::vector<MBoxAnalysisResult> getAnalysisResults (std::int64_t sessionId, const MBoxAnalysisResultFilter& filter) const;
std::vector<MBoxAnalysisFrame> getAnalysisFrames (std::int64_t resultId, const MBoxAnalysisFrameQuery& query) const;
std::vector<MBoxSpectrumMeasurement> getAnalysisSpectra (std::int64_t frameId) const;
std::vector<MBoxCrossTrackAnalysisResult> getCrossTrackResults (std::int64_t sessionId) const;
MBoxResult deleteAnalysisSession (std::int64_t sessionId);
```

`MBoxAnalysisResultFilter` / `MBoxAnalysisFrameQuery`: track, point, bus, measurement types,
sample/tick range, aggregation mode, `offset`/`limit` (spec §14.3). New events (`MBoxEvent`):
`analysisState` (each transition), `analysisProgress` (≤ 5 per second), `analysisCompleted`
(session id, quality).

---

## 10. TCP protocol (`MBoxComAPI.h`, `MBoxServer.cpp`)

### 10.1 Methods (camelCase like the existing ones; params/results mirror §9)

Profiles: `getAnalysisProfiles`, `getAnalysisProfile`, `createAnalysisProfile`,
`updateAnalysisProfile`, `getApplicableAnalysisProfiles`.
Configuration: `getAnalysisConfiguration`, `setAnalysisConfiguration`, `setAnalysisRange`,
`getAnalysisTaps`, `setAnalysisTapProfile`, `enableAnalysisTap`, `enableAnalysis`.
Execution: `startAnalysis`, `cancelAnalysis`, `getAnalysisState`, `getAnalysisProgress`.
Results: `getAnalysisSessions`, `getAnalysisSession`, `getAnalysisResults`, `getAnalysisSummary`,
`getAnalysisFrames`, `getAnalysisSpectrum`, `getCrossTrackResults`, `deleteAnalysisSession`.
Every song-scoped method takes `playlist` and `song` params (as `selectSong` does).

### 10.2 Events

`analysisState`, `analysisProgress`, `analysisCompleted`: small objects. Decision D5: send them
only to clients whose `hello` declared `"features": ["analysis"]`, so the ESP32 sees no new
traffic. `protocolVersion` stays 1 (additions only).

### 10.3 Size limit (65 536 bytes per line)

- Every list result is paged: `offset`, `limit` (default 100), `total`, `nextOffset` (null at end).
- Spectra: `"encoding": "f32le-base64"` (little-endian float32, the same bytes as the BLOB): a
  16384-point spectrum (8193 bins) is 43.7 KB in base64, under the limit; one spectrum per
  `getAnalysisSpectrum` call.
- The server measures each response before sending; an oversize one becomes
  `{"error": {"code": 8, "message": "Response too large: use limit/offset"}}` (new
  `ErrorCode::responseTooLarge = 8`) instead of breaking the line protocol.
- Reads run on the message thread through the reader connection with `LIMIT`ed queries (spec §17:
  never the whole database in one response, never touching the audio thread).

---

## 11. Effects management API (spec §18)

| Spec operation | Status today | Plan |
|---|---|---|
| Stable instance ids | Effects addressed by index | Add `juce::String m_instanceId` (UUID) to `MBoxEffect`, saved in JSON as `"instanceId"`. Missing on load → generated (additive, schema stays 1). Every effect method accepts `effect` as an index **or** `instanceId` (string). `MBoxEffectInfo` gains `m_instanceId`, `m_format`, `m_category`, `m_position`. |
| `getAvailableEffects` | — | From `MBoxPluginHost::getKnownPlugins()`: name, manufacturer, format, category (`PluginDescription::category`), identifier, numInputs/numOutputs. |
| `getInsertEffects` | `getEffects` | Kept; result extended as above. |
| `addInsertEffect`, `removeInsertEffect`, `moveInsertEffect` | UI only (model + `songChanged`/`rigChanged`) | New `MBoxCoreAudio` methods on `insert`/`master` targets (slot targets too, same code). Allowed only while **stopped and no analysis active** (spec §18.4); implemented as model edit + `songChanged` (single-song rebuild) or `rigChanged` (master chain: full rebuild — see risks). The rebuild path already handles plugin creation on the message thread and safe disposal. |
| `setEffectBypass`, `setEffectParameter` | Yes | Kept; rejected during an analysis session. |
| `setEffectParameters` | — | Batch of `{id, value}`; applied then saved once. |
| `getEffectParameters` metadata | `{id, name, value}` | Add `text` (`getText`), `label` (unit), `default`, `numSteps`, `discrete`, `boolean`, `valueStrings`, `automatable`, and `physical: {value, unit}` **only** when the label is a known unit (Hz, dB, ms, s, %, :1) and `getText` parses as a number; otherwise `physical: null` (spec §18.3: distinguish reliable values). |
| `getEffectPresets`, `loadEffectPreset` | — | Plugin programs (`getNumPrograms`, `getProgramName`, `setCurrentProgram`), then state copied to the model like `effectChanged`. Many VST3s expose none: an empty list is a valid answer. User preset files: later. |

The AI loop (spec §18.5) is then: change effects → `startAnalysis` → poll/await
`analysisCompleted` → `getAnalysisSummary` → compare with the previous session.

---

## 12. Phases

Each phase builds on macOS (and must stay buildable on Windows/Linux), adds its tests to
`MBoxCoreTests` (JUCE `UnitTest`, category "MBox", no audio device), and updates
`Docs/DataModel.md` where the model changes.

| Phase | Deliverables | Tests |
|---|---|---|
| **A. Foundation: SQLite** | Vendored SQLite + `juce_dsp` in CMake; `MBoxSqlite`; `MBoxAnalysisDatabase` (open, pragmas, user_version, backup, migrations, newer-version refusal, corrupt-file recovery); schema v1; seed v1 (§8); profile and configuration repositories; enum name tables; name-sync hooks in `MBoxCoreAudio` (rename/copy/remove). | Fresh DB creates all tables and 20 profiles; reopen doesn't reseed; a modified profile survives restart; v1 → v2 migration with a backup; newer `user_version` refused without writes; FK cascades; rename/copy/remove keep configurations consistent. |
| **B. Capture and session lifecycle** | Public types header; `MBoxCaptureBuffer`, taps, capture plan; renderer hooks (§4.2), `PlayAnalysis` command, exact stop, pause at start, interruption flags; `MBoxAnalyzer` state machine; worker thread; guards (§4.6); session rows. | SPSC order and wrap-around, overflow counted (no overwrite), partial blocks at both boundaries, variable block sizes, mono/stereo, tap identity per stage (distinct signals on DI vs post-slot with a gain plugin stand-in), stop at the exact frame, playhead returns, manual stop → `cancelled`, invalid range rejected, consecutive sessions independent, song change rejected. Allocation check of the capture path (counting allocator hook in the test build). |
| **C. Minimum usable milestone** (spec §22) | Level (peak, RMS, DC, clipping, crest), FFT, frequency bands, time and complete-range aggregation, result repository, persistence thread, public API (§9) for these. | Spec §21.1 signals: silence, DC, full-scale and half-scale sine (0 / −6.02 dBFS peak, −3.01 dBFS RMS), bin-centred sine bin and level, multi-sine band energy, clipped waveform count; BLOB round trip; failed transaction ≠ completed; delete affects one session; no PCM stored. **End to end: range → play → stop → results via API and SQLite.** |
| **D. Advanced DSP** | Loudness (+LRA), true peak, dynamic range, stereo, pitch, transients, spectral, harmonic, noise floor; FFT sharing. | Reference loudness signals (EBU Tech 3341 test cases synthesized: 1 kHz sine at −23 LUFS etc.), true-peak inter-sample case, correlation +1/−1/≈0, impulse onsets, YIN on known sines, noise floor with and without quiet sections. |
| **E. TCP** | Analysis methods and events (§10), paging, base64 spectra, `responseTooLarge`, hello features. | `MBoxServerTests`: each method, paging boundaries, oversize guard, events only to opted-in clients, existing protocol tests unchanged. |
| **F. Effects API** | §11. | Instance ids persist and survive moves; add/remove/move rejected while playing or analysing; batched parameters; metadata on a hosted test plugin (AUDelay on macOS, as the existing test). |
| **G. Musical and cross-track** | Beat/measure aggregation via `MBoxTimeline::forEachBeatUnit`; per-bank-slot segments and dynamic profiles (preloaded, spec §20.3); latency-aware cross-track (overlap, correlation, contribution). | Tempo change inside the range, segment boundaries at slot changes, cross-track alignment with a known delay. |
| **H. Validation** | Benchmarks (§4.7), TSan run of the analysis tests, long-session memory check, DB growth for a 4-min song with 42 taps; docs (`DataModel.md`, `ImplementationPlan.md` status). | Spec §21.5–21.6. |

The UI work (analysis panel, range handles on the arrangement, result graphs) is not in this plan;
it uses the API of §9.

---

## 13. Requirements traceability

K = kept as specified, A = adapted (see reason), D = deferred to a later phase, N = new requirement.

| Spec | Requirement | Plan | |
|---|---|---|---|
| §1 | Analyze inputs, BankSlot outputs, inserts, WAVs, master | §4.2 (per bus) | A |
| §1 | Results in SQLite, no audio stored | §5, phase C test | K |
| §1 | JUCE-independent public structures | §3.2 | K |
| §1 | Python access through TCP | §10 | K |
| §1 | AI can modify track/master effects | §11 | K |
| §1 | History and comparisons | `analysis_session` never overwritten; §9 history | K |
| §1.1 | No permanent recording, no AI in C++ | §2, §6 (measurements only) | K |
| §2 | Mode A continuous live analysis | §2, §4 | K |
| §3.1 | 3 points per physical track, DI before in-place processing | §4.2 | K |
| §3.2 | 2 points per WAV track | §4.2 | K |
| §3.3 | Master after master inserts | §4.2, one per bus | A: 3 buses |
| §3.3 | Post-fader / submix in the model for later | enum values reserved | D |
| §3.4 | Dynamic numbers of taps/channels | capture plan per song, ≤ 83 taps | K |
| §4.1 | RT capture: no alloc, lock, SQL, I/O, logging | §2 thread table, §4.1 | K |
| §4.2 | One worker thread, pool later | §2 | K |
| §4.3 | Persistence thread optional | §2: one persistence thread | K |
| §4.5 | No buffer size increase, benchmark | §4.7, phase H | K |
| §5 | Capture/analysis/storage frequencies independent; every block | §3.3 accumulator, §4.2 | K |
| §5.1 | FFT independent of callback size | §6 | K |
| §6.1 | Workflow: seek, stop at end, return to start, drain, persist, notify | §4.4 | A: count-in (D3), pause at start (D2) |
| §6.2 | Range in ticks, samples internally, tempo map, [start, end) | §3.2 (Bar text), §4.3 | A: stored as Bar positions, snapshotted as ticks |
| §6.3 | Independent session state machine | §4.4 | K |
| §6.4 | One session, no loop, reject seeks, no graph/config changes, cancellation policy | §4.5, §4.6 | K |
| §7.1 | Enums with stable serialization | §3.1 lowerCamel names | A: naming style |
| §7.2–7.11 | Class model | §3.3 | A: conventions, grouped files |
| §7.3 | `songId` | **`playlistName` + `songName`** | N |
| §7.3 | Typed aggregation interval units | `MBoxAggregationUnit` | K |
| §7.4 | Versioned, immutable profiles in SQLite; typed parameters | §5.4, `MBoxAnalysisAlgorithmParameters` | K |
| §7.4 | Bands validated against Nyquist | §6 | K |
| §7.6 | Copy samples, no pointers to JUCE buffers; transport generation | `MBoxCaptureBuffer`, generation in blocks | K |
| §7.7 | SPSC, overflow explicit, no silent overwrite, missing ≠ silence | §3.3 | K |
| §7.8 | Algorithms independent of song/SQL/TCP; FFT reuse | §3.3, §6 | K |
| §7.9 | One context per tap, private state | §3.3 | K |
| §7.10 | Drain synchronized with producer | release/acquire flag §4.4 | K |
| §7.11 | Session snapshot, new id per run, lifetime safety | §4.1, §5.4 | K |
| §8 | Public result model, explicit validity, units | §3.2, §6 | A: `std::optional` values |
| §9 | Correct aggregation math, three resolutions | §6, §7 | K (musical: phase G) |
| §10 | Generic algorithms; BS.1770/EBU; limits reported | §6 | K |
| §10.2–10.4 | Instrument profiles and bands | §8 (20 profiles) | N: extended set |
| §11 | Cross-track architecture | phase G | D |
| §13 | SQLite tables, indexes, FK, prepared statements, transactions | §5.4 | A: no song table, names, bus, bank/slot |
| §13.1 | "Use the existing migration mechanism" | none exists: own `user_version` migrations | A |
| — | Library creates and migrates tables itself | §5.2–5.3 | N |
| §13.7 | Completed only after persist; cancelled/failed distinguishable; deletable | §4.4, §4.5, cascades | K |
| §14 | Repositories; seed once | §5.3 | K |
| §15 | Exact end enforced by audio thread; RT-safe transport | §4.4 | K |
| §16 | Public API operations | §9 | K |
| §17 | TCP methods, size limits, ESP32 compatibility, filtering | §10 | A: JSON + paging (no fixed fields exist) |
| §18 | Effects API, stable ids, metadata, RT-safe structural changes, reject during analysis | §11, §4.6 | K |
| §19 | Source organization | §3.3 | A: grouped files |
| §20.1 | Latency per tap | §4.3 | K |
| §20.2 | Warm-up validity | §6 | K |
| §20.3 | BankSlot segments | single segment first, phase G | D |
| §20.4 | No recording to fix live reproducibility | — | K |
| §20.5 | Post-fader / final output later | reserved | D |
| §20.6 | Validity table, no NaN/Inf in JSON | §6 | K |
| §20.7 | Bounded memory | §4.7 | K |
| §21 | DSP, capture, transport, persistence, concurrency, performance tests | §12 | K |
| §22 | Incremental roadmap, minimum usable milestone | §12 (A–H; C = milestone) | A: SQLite first, since it doesn't exist |

---

## 14. Decisions to confirm

D2, D3, D4 and D5 were confirmed on 2026-12-03. The others use the recommendation until changed.

| # | Question | Decision |
|---|---|---|
| D1 | Which bus do `postTrackInserts` / `postMasterInserts` taps use by default? | Bus 1 (front of house). Taps on buses 2–3 can be added per configuration. |
| D2 | After the analysis end, Stopped (= left locator, the engine's rule) or at the analysis start? | **Confirmed: paused at the analysis start**. Matches the spec without changing what "stopped" means. |
| D3 | Count-in before a mid-song analysis start? | **Confirmed: yes** when the metronome isn't Off: musicians need it to come in, and it warms up the plugins. Not captured. |
| D4 | Removing a song or playlist: keep or delete its analysis data? | **Confirmed: delete** configurations and sessions (a new song with the same name must not inherit them). |
| D5 | Analysis events to every TCP client? | **Confirmed: only to clients that opt in** in `hello` (`features: ["analysis"]`), to leave the ESP32 untouched. |
| D6 | Include device I/O latency in DI/post-slot timing? | **No** for now (the device's reported latencies are often wrong); revisit for cross-track phase work. |
| D7 | Mono loudness: measure as one channel or as dual-mono? | **One channel** (BS.1770 literal), documented; the AI layer knows the tap is mono. |
| D8 | Store the range as Bar positions (MBox style) instead of ticks? | **Bar positions** in the configuration, ticks and frames in each session. |

## 15. Risks

- **Master chain edits rebuild the whole playlist** (`rigChanged`): every plugin is recreated and
  warmed up (seconds). The AI loop on master inserts will be slow until a single-chain rebuild
  exists (similar to the single-song rebuild).
- **CPU at 32-sample buffers**: capture is a `memcpy` per tap per segment (cheap), but with 40+ taps
  the branch and copy cost on the audio thread must be measured (phase H) before release.
- **Live performances aren't repeatable** (spec §20.4): two sessions differ by the playing as well
  as the settings. Results carry enough metadata (graph revision, processing snapshot) for the AI to
  know what changed.
- **SQLite symbol clashes** in an embedded host that ships its own SQLite (see §5.1).
- **Plugin parameter units** are unreliable across third-party plugins; only parsed values with a
  known unit are reported as physical (§11).
