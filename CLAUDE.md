# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project overview

lightOneBox3 ("MBox") is a C++20 audio engine built on JUCE, meant to ship as a **dynamic library** for a headless rack (audio interface + computer, controlled by an ESP32 over TCP) and, later, a JUCE UI app. Applications create a single `MBoxCoreAudio` instance (`Sources/MBoxCoreAudio.h`) and talk to audio only through its public API.

The top level is not a git repository. `JUCE/` is a vendored JUCE checkout (version 9.0.5) with its own git history. Treat it as read-only third-party code.

## Build and test

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug   # configure (first run takes ~30 s)
cmake --build build                                     # → build/libMBoxCore.dylib and the test runner
build/MBoxCoreTests_artefacts/Debug/MBoxCoreTests       # all tests; or pass a test name, e.g. MBoxRenderer
(cd build && ctest)                                     # the same, through CTest
```

Sanitizers: configure a separate build directory with `-DMBOX_SANITIZE=address`, `thread` or `realtime` (only the test runner is instrumented). `realtime` (Clang's RealtimeSanitizer) needs Clang 20+, which Apple Clang isn't: add `-DCMAKE_C_COMPILER=$(brew --prefix llvm)/bin/clang -DCMAKE_CXX_COMPILER=$(brew --prefix llvm)/bin/clang++`. It checks the functions marked `MBOX_NONBLOCKING` (`Sources/MBoxRealtime.h`) at run time. Measure performance in Release builds only.

`CMakeLists.txt` has three library targets, because JUCE has no `juce_add_*` helper for dynamic libraries (plus `MBoxSqlite3`, the vendored SQLite amalgamation in `ThirdParty/sqlite`, a static library with hidden symbols that `MBoxCoreSources` links):
- `MBoxCoreSources` (INTERFACE): every source, the JUCE modules and the `JUCE_*` config flags. Whatever links it compiles all of it, so one binary never holds two copies of JUCE.
- `MBoxCore` (SHARED): for the headless rack app. JUCE is compiled in, and symbols are hidden: only `MBOX_EXPORT` classes are exported (the macro comes from the generated `build/mbox_export.h`). A few bundled C libraries (WebP, Opus, FLAC) still export their own symbols.
- `MBoxCoreEmbedded` (INTERFACE, defines `MBOX_STATIC_DEFINE`): for the JUCE UI app and the tests, which compile the library into themselves next to their own JUCE modules.

Points to know:
- When adding a `.cpp`, list it in `MBoxCoreSources`' `target_sources` (and tests in `MBoxCoreTests`'). New JUCE modules and `JUCE_*` flags also go on `MBoxCoreSources`.
- Keep JUCE types out of `MBoxCoreAudio.h`: it uses `std::` types only, and forward-declares the model classes that only embedded apps use. Its implementation is a private `Impl`.
- Windows needs `-DMBOX_ASIO_SDK_DIR=<path>` for ASIO (the SDK isn't redistributable). macOS links CoreAudioKit for AU hosting.
- Tests are JUCE `UnitTest`s in the "MBox" category (`Tests/`), built with `JUCE_MODAL_LOOPS_PERMITTED=1` so they can run the message loop. They need no audio device (`MBoxCoreOptions::m_openAudioDevice = false` runs a "null device" thread instead); one test hosts Apple's AUDelay on macOS.
- Render-path test groups: `MBoxGoldenOutput` (hash of a long scenario, inline and pre-rendered on demand), `MBoxFastPaths`, `MBoxPreRender` (pre-render equivalence, underruns, generations, rebuilds, real workers), `MBoxLivePool` (the live pool's mechanics, its output bit-identical to the serial path, players replaced while it runs); `MBoxBenchmark` prints timings (the live pool's too) and only runs when named, as does `MBoxLivePoolDevice` (opens the default device: real-time workers, the macOS workgroup). `MBOX_TEST_PRERENDER=ondemand` makes every test renderer pre-render on demand; `MBOX_TEST_LIVE_THREADS=3` makes every test renderer run its live strips on a 3-thread pool.

## Architecture

Threads: the **message thread** (the thread that created `MBoxCoreAudio`) runs the API, storage, TCP request handling and events; a **loader thread** builds playlist players; the **audio thread** only renders (and copies analysis captures into preallocated ring buffers); the **pre-render workers** (`MBoxPreRenderer`, 1 by default, high non-real-time priority, owned by the renderer and joined in its destructor) render the recorded tracks (WAVs, info clicks) through their inserts ahead of the playhead into lock-free rings the audio thread reads, so the audio thread runs only the live inputs, metronome, masters and mix (`MBoxCoreOptions::m_preRender`, on by default; off keeps the inline path); the **live pool** (`MBoxLivePool`, `MBoxCoreOptions::m_liveThreads`: 0 automatic, 1 serial) processes the live strips' chains side by side with the audio thread inside each block (real-time threads started and stopped with the device, in its audio workgroup on macOS), then the audio thread joins them in track order, bit-identical to the serial path; an **analysis worker** runs the measurement DSP and a **persistence thread** writes analysis results to SQLite. Nothing crosses into the audio thread except through a lock-free FIFO (transport commands), atomics (mix values) or an atomic pointer swap (a whole new playlist player, an analysis capture plan). See the comment at the top of `MBoxRenderer.h`.

- `Sources/MBoxCoreAudio.{h,cpp}`: the exported entry point. Its `Impl` owns, in order: `ScopedJuceInitialiser_GUI` (must outlive everything), the single-instance lock, `MBoxStorage`, `MBoxAnalysisDatabase`, the model (playlists, `MBoxRig`, banks), `MBoxPluginHost`, `MBoxAudioClipCache`, `MBoxAudioEngine`, `MBoxAnalyzer` (shut down before the engine stops, freed after), `MBoxServer` and the loader pool. A 50 ms timer reports status as events and saves 1 s after the last change.
- `Sources/Model/`: plain data, edited on the message thread. `MBoxTypes.h` (constants, `Bar`, `Signature`, enums), `MBoxTimeline` (Bar ↔ ticks ↔ seconds ↔ frames), `MBoxSong` (grids, locators, tracks, per-bus `MBoxTrackMix`), `MBoxTrack` (+ audio, physical, info), `MBoxPlaylist` (songs, and the players: `MBoxPlaylistTrack`, the live inputs every song has, with one input, DI output and monitor setting for the whole playlist), `MBoxRig` (`MBoxMixBus`, device settings), `MBoxBank` (`MBoxEffect`, slots).
- `Sources/Persistence/MBoxStorage`: the JSON data folder (layout in its header), written through temporary files.
- `Sources/Audio/`: `MBoxAudioEngine` (device, null device, device API, callback telemetry, the loopback latency measurement with `MBoxLoopbackProbe`), `MBoxRenderer` (transport, fades, mixing, routing; device-independent), `MBoxPreRenderer` (the pre-render workers, their control and the per-player `MBoxStemRings`), `MBoxSongPlayer` (runtime players and `buildPlaylistPlayer`), `MBoxAudioClipCache` (WAVs decoded to 16-bit, or memory-mapped when pre-rendering: `MBoxCoreOptions::m_mapAudioFiles`, off on Windows), `MBoxClickSynth`.
- `Sources/Plugins/`: `MBoxPluginHost` (plugin list, creation on the message thread), `MBoxPluginScanner` (scanning in a worker process: the UI app and the test runner start themselves again as the worker), `MBoxEffectChain` (channel adaptation, latency padding, warm-up), `MBoxLiveInput` (slot chains with crossfaded switching and tails; chains can be added while it runs).
- `Sources/TCPServer/`: `MBoxComAPI.h` (the newline-delimited JSON protocol: methods, events, error codes) and `MBoxServer`.
- `Sources/Analysis/`: the audio analysis engine (`Docs/AnalysisEnginePlan.md`). `MBoxAnalysisTypes.h` (public, std-only types included by `MBoxCoreAudio.h`), `MBoxAnalysisCapture` (SPSC capture buffers, taps, the capture plan the renderer reads), `MBoxAnalysisAlgorithms` + `MBoxAnalysisAccumulator` (DSP and aggregation, worker thread), `MBoxAnalysisSession` (contexts, worker, cross-track), `MBoxAnalyzer` (the orchestrator, message thread), `MBoxAnalysisJson` (JSON for snapshots and TCP), `MBoxAnalysisBuiltInProfiles.cpp` (the seed). `Sources/Persistence/MBoxSqlite` and `MBoxAnalysisDatabase` hold the SQLite layer, schema, migrations and repositories.

### Design references

- `Docs/DataModel.md`: the data model as implemented (model classes, invariants, storage layout, the runtime players built from it, transport rules). Keep it in sync when the model changes.
- `Docs/ImplementationPlan.md`: the phased plan and its status.
- `Docs/AnalysisEnginePlan.md`: the analysis engine: decisions, schema, built-in profiles, and how it maps the specification (`MBox_Audio_Analysis_Engine_Specification.pdf`, outside the repo).
- `Docs/AnalysisUIPlan.md`: the analysis UI in the JUCE app (analysis mode, track instruments, the Analysis tab, the Profiles and results windows) and where its code is.
- The design document (`OneBox-Full-designV1.docx`, kept outside the repo) defines the timing model: 960 PPQ, positions as `{bar, beat-unit, division, tick}`, and an authoritative `int64` sample-frame transport.

### Decided constraints

- The library must build on Windows (the likely rack OS), macOS and Linux. It targets C++20.
- Only 44100 Hz, 16-bit stereo WAV files are supported for now.
- A bank slot is a chain of AU or VST3 plugins. AU only exists on macOS.
- Only one `MBoxCoreAudio` instance (and one process using it) may run at a time.
- `Main.cpp` and the host applications are not part of this library.
- The JUCE UI app will link MBoxCore as a static library, so only one copy of JUCE is in its process. The headless rack app links the shared library.

## Conventions

- Members use the `m_` prefix, and default values go in brace initializers (`double m_sampleRate { 44100.0 };`).
- Section banners are `//====...` comments placed above each function or section.
- Log with `juce::Logger::writeToLog`, prefixing each message with the class name (`"MBoxAudioEngine: ..."`).
- Classes end with `JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR`. Free helper functions go in an anonymous namespace at the top of the `.cpp` file.
- Nothing on the audio thread (`audioDeviceIOCallbackWithContext`, `MBoxRenderer::process` and everything it calls) may allocate, lock or log.
- Comment every method in headers whose behaviour isn't obvious from its name: threads, units, ranges, failure cases.

## Looking up the JUCE API (from JUCE/README.md)

Use the vendored source as the reference, not online docs or memory, because the APIs may have changed:
- Each module's main header, `JUCE/modules/juce_<module>/juce_<module>.h`, lists its public headers and dependencies.
- To find a class, grep its declaration and read the Doxygen comments, for example `grep -rlE "^\s*(class|struct)\s+(JUCE_API\s+)?AudioDeviceManager\b" JUCE/modules`.
- Check `JUCE/BREAKING_CHANGES.md` before relying on JUCE knowledge from older versions. The current version is set by the macros in `JUCE/modules/juce_core/system/juce_StandardHeader.h`.
