#pragma once

//==============================================================================
// The TCP protocol between the rack and its clients (the ESP32 controller, later a Python
// AI layer). It is newline-delimited JSON: every message is one JSON object on one line,
// UTF-8, ending with '\n', at most maxMessageBytes long.
//
// Requests (client -> rack), in the style of JSON-RPC:
//   {"id": 12, "method": "setTrackVolume", "params": {"bus": 1, "track": 3, "volume": -6.0}}
// Responses (rack -> client), with the request's id:
//   {"id": 12, "result": {...}}
//   {"id": 12, "error": {"code": 4, "message": "No track 3"}}
// Events (rack -> every client, unrequested):
//   {"event": "transport", "data": {...}}
//
// Session rules:
// - The first request must be "hello" with the client's protocolVersion. Any other request
//   before it fails with ErrorCode::helloRequired. hello may list optional "features": with
//   "analysis", the client also receives the analysis events (others never see them).
// - Clients send "ping" at least every second. A client silent for clientTimeoutMs is
//   disconnected, so a dropped controller is noticed quickly.
// - Clients must keep reading. A client that takes nothing for clientTimeoutMs, or falls so far
//   behind that about 1 MB (or 1000 lines) wait for it, is disconnected. Unsent transport,
//   tuner, analysisProgress, performance and latency events are replaced by newer ones, so a slow reader may skip
//   some of those (never the latest), but never responses or other events.
//
// Access (both off by default; then the rack listens on every interface and asks no secret):
// - The environment variable ONE_BOX_DATA_TCP_BIND sets the IPv4 address the rack listens on,
//   for example 127.0.0.1 (or localhost) for this machine only, or one network interface's
//   address. The port is ONE_BOX_DATA_TCP_PORT (defaultPort).
// - The environment variable ONE_BOX_DATA_TCP_SECRET sets a shared secret. hello must then
//   carry it ("secret": string). Until a hello succeeds, every request, ping included, fails
//   with ErrorCode::helloRequired; a hello with a wrong or missing secret fails with
//   ErrorCode::unauthorized and the rack closes the connection. The secret travels in clear
//   text: it keeps strangers on the network out, not eavesdroppers.
// - Several clients can be connected at once; events go to all of them.
// - Numbers are JSON numbers (never strings), so no locale issue. Bus, bank, slot and track
//   numbers are 1-based. Positions are "bar.beat.division.tick" strings.
// - No response exceeds maxMessageBytes: lists are paged (offset, limit -> total, nextOffset,
//   null at the end), spectra are sent one per request with their bins in base64
//   (little-endian float32), and a response that would still be too long fails with
//   ErrorCode::responseTooLarge.
// - Measurements without a value (silence, not enough data, not applicable) have value null
//   and a quality saying why; NaN and infinities never appear.
//==============================================================================
namespace MBoxComAPI
{
    constexpr int protocolVersion = 1;
    constexpr int defaultPort = 5050;
    constexpr int maxMessageBytes = 65536;
    constexpr int clientTimeoutMs = 5000;

    //==========================================================================
    // Methods. Params and results are listed as name: type.
    namespace Method
    {
        // params: protocolVersion: int, client: string, features: [string] (optional: "analysis"),
        // secret: string (only when the rack has one, see Access above).
        // result: protocolVersion: int, server: string, features: [string] (those accepted)
        constexpr const char* hello = "hello";
        // no params, empty result
        constexpr const char* ping = "ping";
        // result: the transport event's data
        constexpr const char* getState = "getState";
        // result: playlists: [string]
        constexpr const char* getPlaylists = "getPlaylists";
        // result: playlists: [string] (same as getPlaylists, named after MBoxCoreAudio::getPlaylistNames)
        constexpr const char* getPlaylistNames = "getPlaylistNames";
        // params: playlist. result: songs: [string]
        constexpr const char* getSongs = "getSongs";
        // params: playlist, newName. Fails (rejected) if newName is invalid or already used
        constexpr const char* renamePlaylist = "renamePlaylist";
        // params: playlist, song, newName. Fails (rejected) if newName is invalid or already used
        constexpr const char* renameSong = "renameSong";
        // params: playlist, song. Loading continues with playlistLoading/playlistLoaded events
        constexpr const char* selectSong = "selectSong";
        constexpr const char* play = "play";
        constexpr const char* pause = "pause";
        constexpr const char* stop = "stop";
        // params: position ("bar.beat.division.tick"). Plays the selected song from there
        constexpr const char* playFrom = "playFrom";
        // params: bus. result: tracks: [{trackId, name, type, volume, balance, mute, solo}],
        // physical tracks also with monitor (bool), input and diOutput (1-based, diOutput 0 for
        // none) and alignmentGroup (0 for none), audio and physical tracks with instrument
        constexpr const char* getMix = "getMix";
        // params: bus, track, and volume (dB) / balance (-1..1) / mute (bool) / solo (bool)
        constexpr const char* setTrackVolume = "setTrackVolume";
        constexpr const char* setTrackBalance = "setTrackBalance";
        constexpr const char* setTrackMute = "setTrackMute";
        constexpr const char* setTrackSolo = "setTrackSolo";
        // params: track, on (bool). Input monitoring of a physical track of the selected song
        // (every bus): its input is also heard while stopped or paused
        constexpr const char* setTrackMonitor = "setTrackMonitor";
        // params: track, input (1-based) / output (1-based, 0 for none). The device input and
        // DI output of a physical track of the selected song: they belong to its player, so
        // they change in every song of the playlist. Applied live, without a rebuild.
        constexpr const char* setTrackInput = "setTrackInput";
        constexpr const char* setTrackDIOutput = "setTrackDIOutput";
        // params: track, group (0 for none, 1 to 16). The alignment group of a physical track's
        // player (every song): the live inputs of one group stay sample-aligned with each other
        // (each pays the group's longest slot chain + inserts on each bus). Rebuilds the loaded
        // playlist in full. Rejected during an analysis capture.
        constexpr const char* setTrackAlignmentGroup = "setTrackAlignmentGroup";
        // params: track, instrument ("kick", "cleanGuitar", ... or "unknown" for generic). The
        // instrument of an audio or physical track of the selected song, for the analysis
        constexpr const char* setTrackInstrument = "setTrackInstrument";
        // params: bus, and volume (dB) / balance (-1..1)
        constexpr const char* setBusVolume = "setBusVolume";
        constexpr const char* setBusBalance = "setBusBalance";
        // params: bus, volume (dB)
        constexpr const char* setMetronomeVolume = "setMetronomeVolume";
        // params: state ("off", "fourCountdownOnly", "on"), for the selected song
        constexpr const char* setMetronomeState = "setMetronomeState";
        // params: bus, on (bool). Whether the click plays in that mix at all (rack-wide)
        constexpr const char* setMetronomeInMix = "setMetronomeInMix";
        // params: bus, on (bool). Whether the bus's live inputs bypass its master chain
        // (rack-wide, off by default): the master then processes the recorded material only and
        // the live inputs join after it, with none of its latency and none of its processing
        // (they keep the master volume and balance). For in-ear mixes with a latent master.
        // Applied live with a 10 ms crossfade. Rejected during an analysis capture.
        constexpr const char* setLiveBypassesMaster = "setLiveBypassesMaster";
        // params: target. result: effects: [{instanceId, name, manufacturer, format, category,
        // position, bypassed, latency (samples the running plugin reports, 0 when not running)}],
        // running (bool: the chain runs, the playlist is loaded), chainLatency (its plugins'
        // total in samples, null when not running), chainPadding (samples added to it: a
        // recorded track's read-ahead, an alignment group), latencyWarning (bool: a live latency
        // offender, see the latency event's warnings)
        // target: {"slot": {"bank": b, "slot": s}}, {"insert": {"bus": b, "track": t}} or {"master": {"bus": b}}
        constexpr const char* getEffects = "getEffects";
        // In every effect method, "effect" is the 0-based index or the instanceId (a string).
        // params: target, effect. result: parameters: [{id, name, value (0..1), text, label,
        // default, numSteps, discrete, boolean, automatable, valueStrings, physicalValue
        // (null unless the plugin shows a number in a known unit), physicalUnit}]
        constexpr const char* getEffectParameters = "getEffectParameters";
        // params: target, effect, parameterId: string, value: 0..1
        constexpr const char* setEffectParameter = "setEffectParameter";
        // params: target, effect, values: [{parameterId, value}]. All or nothing.
        constexpr const char* setEffectParameters = "setEffectParameters";
        // params: target, effect, bypassed: bool
        constexpr const char* setEffectBypass = "setEffectBypass";
        // result: effects: [{name, manufacturer, format, category, identifier, uniqueId, numInputs, numOutputs}]
        constexpr const char* getAvailableEffects = "getAvailableEffects";
        // params: target, plugin: {name, manufacturer, format, uniqueId?}, position? (-1: last).
        // result: instanceId. Rejected while playing or during an analysis capture.
        constexpr const char* addEffect = "addEffect";
        // params: target, effect. Rejected while playing or during an analysis capture.
        constexpr const char* removeEffect = "removeEffect";
        // params: target, effect, position (0-based). Rejected while playing or capturing.
        constexpr const char* moveEffect = "moveEffect";
        // params: target, effect. result: presets: [{index, name}] (the plugin's programs)
        constexpr const char* getEffectPresets = "getEffectPresets";
        // params: target, effect, preset: int
        constexpr const char* loadEffectPreset = "loadEffectPreset";

        // Analysis (Docs/AnalysisEnginePlan.md). Profiles, configurations, sessions and
        // results use the JSON of Analysis/MBoxAnalysisJson.h; enums are lowerCamel names.
        // params: offset?, limit?, instrumentType?, analysisPoint?, withAlgorithms? (false).
        // result: profiles: [profile], total, nextOffset
        constexpr const char* getAnalysisProfiles = "getAnalysisProfiles";
        // params: profileId, version? (0: latest). result: profile
        constexpr const char* getAnalysisProfile = "getAnalysisProfile";
        // params: instrumentType, analysisPoint. result: profiles (those for the instrument first)
        constexpr const char* getApplicableAnalysisProfiles = "getApplicableAnalysisProfiles";
        // params: profile. result: profile (with its new id and version 1)
        constexpr const char* createAnalysisProfile = "createAnalysisProfile";
        // params: profileId, profile. result: profile (a new version)
        constexpr const char* updateAnalysisProfile = "updateAnalysisProfile";
        // params: playlist, song. result: configuration (a default one is saved on first use)
        constexpr const char* getAnalysisConfiguration = "getAnalysisConfiguration";
        // params: configuration. result: configuration (ids filled in)
        constexpr const char* setAnalysisConfiguration = "setAnalysisConfiguration";
        // params: playlist, song, start, end (positions)
        constexpr const char* setAnalysisRange = "setAnalysisRange";
        // params: playlist, song. result: taps: every capture point the song offers
        constexpr const char* getAnalysisTaps = "getAnalysisTaps";
        // params: playlist, song, tapId, instrumentType, profileId? (0: the instrument's), profileVersion?
        constexpr const char* setAnalysisTapProfile = "setAnalysisTapProfile";
        // params: playlist, song, tapId, enabled: bool
        constexpr const char* enableAnalysisTap = "enableAnalysisTap";
        // params: enabled: bool. Arms the selected song: its next play runs the analysis
        constexpr const char* enableAnalysis = "enableAnalysis";
        // Starts the selected song's analysis now (as play when armed)
        constexpr const char* startAnalysis = "startAnalysis";
        constexpr const char* cancelAnalysis = "cancelAnalysis";
        // result: the analysisProgress event's data (state included)
        constexpr const char* getAnalysisState = "getAnalysisState";
        constexpr const char* getAnalysisProgress = "getAnalysisProgress";
        // params: playlist, song, offset?, limit?. result: sessions (newest first), total, nextOffset
        constexpr const char* getAnalysisSessions = "getAnalysisSessions";
        // params: sessionId. result: session
        constexpr const char* getAnalysisSession = "getAnalysisSession";
        // params: sessionId, trackId?, bus?, analysisPoint?, sourceType?, includeSummary? (false),
        // measurementTypes?, includeFrequencyBands? (true). result: results (tap, point, profile,
        // quality, sample counts), with their summaries' measurements only when includeSummary
        // (spectra without bins: get them with getAnalysisSpectrum)
        constexpr const char* getAnalysisResults = "getAnalysisResults";
        // params: resultId, measurementTypes?, includeFrequencyBands?. result: result
        constexpr const char* getAnalysisSummary = "getAnalysisSummary";
        // params: resultId, aggregationMode?, measurementTypes?, fromSample?, toSample?,
        // includeFrequencyBands? (true), offset?, limit? (50). result: frames, total, nextOffset
        constexpr const char* getAnalysisFrames = "getAnalysisFrames";
        // params: spectrumId. result: spectrum, with bins (encoding "f32le-base64")
        constexpr const char* getAnalysisSpectrum = "getAnalysisSpectrum";
        // params: sessionId. result: results (cross-track, with summaries)
        constexpr const char* getCrossTrackResults = "getCrossTrackResults";
        // params: sessionId
        constexpr const char* deleteAnalysisSession = "deleteAnalysisSession";
        // result: on: bool, input: int. Switches the tuner on, on its last input (1 at first).
        // While on, that input is silent everywhere else; tuner events report its pitch
        constexpr const char* setTunerOn = "setTunerOn";
        // result: on: bool, input: int
        constexpr const char* setTunerOff = "setTunerOff";
        // params: input (1-based, a physical input of the device). result: on: bool, input: int.
        // Rejected while the tuner is off
        constexpr const char* selectTunerInput = "selectTunerInput";

        // Performance and latency measurement.
        // result: the performance event's data, now
        constexpr const char* getPerformance = "getPerformance";
        // Restarts the figures counted since the device opened (allTimeMaxUs, overruns, blocks,
        // driverXruns, juceXruns). result: the performance event's data after the reset
        constexpr const char* resetPerformance = "resetPerformance";
        // params: output, input (1-based device channels, patched together with a cable). Plays a
        // burst (about -12 dBFS) four times over one second on the output and finds it in the
        // input. Empty result once started; the outcome follows as a loopbackResult event.
        // Rejected without a real device, while the transport isn't stopped, during an analysis
        // capture, for a channel the device doesn't have, or while a measurement runs.
        constexpr const char* measureLoopbackLatency = "measureLoopbackLatency";
        // result: the latency event's data, now
        constexpr const char* getLatency = "getLatency";
        // params: samples (0 disables, at most 4096). The live latency warning threshold
        // (rack-wide, 32 by default)
        constexpr const char* setLiveLatencyWarning = "setLiveLatencyWarning";
    }

    //==========================================================================
    // Events
    namespace Event
    {
        // state, playlist, song, position, bpm, numerator, denominator, loading, loadingProgress.
        // Sent on every change of state, song or position (at most 20 times per second).
        constexpr const char* transport = "transport";
        // playlist, progress (0..1)
        constexpr const char* playlistLoading = "playlistLoading";
        // playlist, ok: bool, error: string. An empty playlist: nothing is loaded any more
        // (the loaded playlist, or its last song, was removed)
        constexpr const char* playlistLoaded = "playlistLoaded";
        // playlist, song
        constexpr const char* songChanged = "songChanged";
        // bus, and the changed track or bus values (bus values: masterVolume, masterBalance,
        // metronomeVolume, metronomeOn, liveBypassesMaster); or track and monitor (no bus) after
        // setTrackMonitor; track and input / diOutput / alignmentGroup after setTrackInput /
        // setTrackDIOutput / setTrackAlignmentGroup; or track and instrument after setTrackInstrument
        constexpr const char* mixChanged = "mixChanged";
        // the device's type, input, output, bufferSize, sampleRate
        constexpr const char* deviceChanged = "deviceChanged";
        // message. The device failed or left 44100 Hz: no audio until it's reopened (deviceChanged)
        constexpr const char* deviceLost = "deviceLost";
        // on: bool, input: int (1-based). The tuner was switched on or off, or its input changed
        constexpr const char* tunerChanged = "tunerChanged";
        // input: int, frequency: Hz (0 when the pitch is lost), and with a pitch: note ("E",
        // "F#"...), octave (middle C is C4), cents (-50..+50 from the note, A4 = 440 Hz), midi.
        // About 20 per second while the tuner hears a pitch, then one with frequency 0
        constexpr const char* tuner = "tuner";
        // How the audio callback keeps up. About once per second, and at once when overruns,
        // an xrun count, droppedMidi or stemUnderruns grow:
        // device: bool (false: the null device runs), sampleRate, bufferSize (what runs),
        // requestedBufferSize (what was asked for; 0 without a device), inputLatency and
        // outputLatency (driver-reported, samples; 0 without a device), inputLatencyMs,
        // outputLatencyMs; droppedMidi (MIDI messages dropped because the queue to the MIDI
        // sender was full, since startup or resetPerformance); stemUnderruns (pre-rendering: the
        // times a recorded track on a bus wasn't rendered in time and played a block of silence,
        // since startup or resetPerformance); over the last window of about 1 s (all 0 while windowValid is false):
        // windowValid: bool, callbackMeanUs, callbackMaxUs (microseconds per block), load,
        // peakLoad (time spent / audio time, over the window and of its slowest block: 1.0 is a
        // whole buffer period); since the device opened or resetPerformance: allTimeMaxUs,
        // overruns (blocks slower than their own duration), blocks, driverXruns (the driver's
        // count, null when it reports none: CoreAudio, ALSA, the null device), juceXruns (JUCE's
        // AudioDeviceManager count: the driver's plus its own estimate); cpuUsage (JUCE, 0..1);
        // the live strips' pool: liveThreads (the threads processing the live inputs, the audio
        // thread included; 1: serial), liveWorkgroupThreads (those of the others in the device's
        // audio workgroup, macOS), and over the last window liveParallel: bool (the live strips
        // mostly ran on the pool), liveParallelShare (the share of live stages that did, 0..1),
        // liveWorkerShare (the share of live jobs the pool's other threads took, 0..1)
        constexpr const char* performance = "performance";
        // After measureLoopbackLatency: ok: bool, message (why it failed, or a summary), output,
        // input (1-based), sampleRate, bufferSize, measuredSamples, measuredMs (the real round
        // trip; null on failure), reportedSamples, reportedMs (the driver's input + output
        // latency), differenceSamples, differenceMs (measured - reported; null on failure),
        // peakToNoiseDb (confidence: below 20 the measurement fails), repetitionsAgreeing,
        // repetitions (bursts that found the same delay, of those played)
        constexpr const char* loopbackResult = "loopbackResult";
        // The input-to-output latency, when any figure changes (at most 4 times per second):
        // sampleRate, deviceInput, deviceOutput (driver-reported, samples), playlistLoaded,
        // masterChains: [samples per bus], liveBypassesMaster: [bool per bus], recordedReadAhead,
        // masterAlignment (recorded material is read ahead by these: no live cost), totalSamples
        // and totalMs: [per bus, the worst live input], liveInputs: [{playerId, trackId (in the
        // current song, 0 when none), name, input (1-based), slotChain (the slot in use at the
        // position), inserts: [per bus], alignmentGroup (0: none), alignmentPadding: [per bus],
        // totalSamples: [per bus], totalMs: [per bus]}], warningThreshold (samples, 0: off), and
        // warnings: [{kind: "slotChain" (playerId, bank, slot) | "insert" (playerId, song,
        // trackId, bus) | "master" (bus), name, latency}]: chains on a live path whose plugins'
        // latency exceeds the threshold (a master whose bus's live inputs bypass it isn't one)
        constexpr const char* latency = "latency";
        // message
        constexpr const char* error = "error";

        // Analysis events, only to clients whose hello listed the "analysis" feature.
        // sessionId, state, playlist, song, error. On every state change of a session.
        constexpr const char* analysisState = "analysisState";
        // the getAnalysisProgress result, at most 5 times per second while a session runs
        constexpr const char* analysisProgress = "analysisProgress";
        // sessionId, playlist, song, quality. The results are saved and can be read.
        constexpr const char* analysisCompleted = "analysisCompleted";
    }

    //==========================================================================
    enum ErrorCode
    {
        parseError         = 1,  // not a JSON object, or a line too long
        unknownMethod      = 2,
        badParameters      = 3,  // a parameter is missing or has the wrong type
        rejected           = 4,  // the request was valid but refused (see the message): unknown name, wrong state...
        helloRequired      = 5,
        unsupportedVersion = 6,
        internalError      = 7,
        responseTooLarge   = 8,  // ask for less: a smaller limit, fewer measurement types
        unauthorized       = 9   // hello without the rack's secret (the connection is then closed)
    };

    // The optional features a client can ask for in hello
    namespace Feature
    {
        constexpr const char* analysis = "analysis";
    }
}
