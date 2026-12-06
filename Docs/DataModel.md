# MBox data model

The data model as implemented in `Sources/Model`, how it is saved, and the runtime objects the
engine builds from it. It started from the Lucidchart "One Box Band" diagram; the code is now
the reference, and this document follows it. The headers have the details of every method.

## Constants (`MBoxTypes.h`)

```cpp
constexpr int numberOfMixBus          = 3;
constexpr int numberOfBanks           = 5;
constexpr int numberOfSlotsPerBanks   = 5;
constexpr int maxNumberOfTrackPerSong = 16;     // audio, physical and info tracks together

constexpr int defaultTotalBar        = 32;
constexpr int defaultTempo           = 120;     // BPM
constexpr int minTempo               = 20;
constexpr int maxTempo               = 400;
constexpr int maxEndSongDelaySeconds = 30;

constexpr int ticksPerQuarterNote = 960;
constexpr int ticksPerDivision    = 240;        // a division is a sixteenth note
constexpr int countInBeats        = 4;

constexpr double supportedSampleRate  = 44100.0; // the only rate, for WAVs and the engine
constexpr double minVolumeDb          = -100.0;  // at or below: silent
constexpr double maxVolumeDb          = 6.0;
constexpr double transportFadeSeconds = 0.010;   // play, pause, stop and locator fades
```

## Ownership

```
MBoxCoreAudio (exported; std:: types only)
└── Impl
    ├── MBoxStorage                      the JSON data folder
    ├── MBoxPlaylist (n)                 ordered, names unique ignoring case
    │   ├── MBoxPlaylistTrack (n)        the players: name, input, DI output, monitor, instrument
    │   └── MBoxSong (n)                 ordered, names unique ignoring case
    │       ├── MBoxTrack (n, max 16)    MBoxAudioTrack | MBoxPhysicalTrack | MBoxInfoTrack ...
    │       │                            names unique ignoring case
    │       └── MBoxTrackMix (one per track, per mix bus)  ──by m_trackId──> MBoxTrack
    ├── MBoxRig                          rack-wide
    │   ├── MBoxMixBus (3)               outputs, master section, MBoxClickSend
    │   ├── MBoxDeviceSettings, MBoxDmxSettings
    │   ├── m_insertLatencyBudget        the least latency the inserts are padded to (samples)
    │   └── m_slotLatencyBudget          the least latency the bankslot chains are padded to
    ├── MBoxBanks = MBoxBank (5)         rack-wide
    │   └── MBoxBankSlot (5)             a mono effect chain: MBoxEffect (n)
    ├── MBoxPluginHost, MBoxAudioClipCache, MBoxAudioEngine (MBoxRenderer), MBoxServer
    └── the loaded playlist's runtime player (see "Runtime objects")

MBoxPhysicalTrack ── slot automation (Bar, MBoxSlotRef) ──> MBoxBankSlot
MBoxPhysicalTrack ── m_playerId ──> MBoxPlaylistTrack (one per player in every song)
```

Model classes are plain data, edited on the message thread. The audio thread never reads them:
the engine builds runtime objects from a copy (see below).

## Value types

```cpp
struct Bar                  // a position {bar, beat-unit, division, tick}
{
    int m_bar      { 1 };   // from 1
    int m_beat     { 1 };   // from 1; a beat-unit is one denominator unit (an eighth in 6/8)
    int m_division { 1 };   // from 1; a sixteenth note
    int m_tick     { 0 };   // 0 to 239
};                          // written "bar.beat.division.tick", e.g. "12.3.1.0"

struct Signature            // denominators 2, 4, 8 or 16; numerators 1 to 32
{
    int m_numerator   { 4 };
    int m_denominator { 4 };
};

enum class EndSongAction  { Stop, Continue };
enum class MetronomeState { Off, FourCountdownOnly, On };
enum class TrackType      { Audio, Physical, Info };
enum class TransportState { Stopped, Playing, Paused };
```

The enums are written in the files and the protocol by name: `"stop"`, `"continue"`, `"off"`,
`"fourCountdownOnly"`, `"on"`...

`MBoxTimeline` converts between `Bar`, absolute ticks, seconds and sample frames from a song's
grids. Frame 0 is the start of bar 1; every frame position is computed from there and rounded
once, so no error builds up. It is immutable, so the audio thread can share it.

## MBoxPlaylist

```cpp
juce::String                           m_name;
std::vector<std::unique_ptr<MBoxSong>> m_songs;
std::vector<MBoxPlaylistTrack>         m_players;

struct MBoxPlaylistTrack        // a player: a musician's live input, for the whole playlist
{
    int m_id;                   // unique in the playlist, the runtime strip's key
    juce::String m_name;
    int m_physicalInput { 0 };  // 0-based input channel
    int m_DIOutput { -1 };      // 0-based output channel, -1 for none
    bool m_monitored { false };
    MBoxInstrumentType m_instrumentType { MBoxInstrumentType::Unknown };
};
```

`addSong`, `removeSong`, `renameSong`, `moveSong` (0-based), `rename`, `getSongInstance`,
`getSongIndex`. Playlist and song names are folder names: `validateItemName()` rejects empty or
over 64 characters, characters invalid on Windows, macOS or Linux, leading or trailing spaces,
a trailing dot and reserved Windows names. A song belongs to one playlist; `copyPlaylist` makes
deep copies, WAV files included.

Players: where an instrument is plugged in, and where its DI goes, is the same for the whole
set. Invariant: every song has exactly one physical track per player (`m_playerId`), carrying
the player's name, input, DI output, monitoring and instrument, and no other physical track.
The song's own part of it is its slot automation and its inserts (in the song's mixes).

- `addPlayer`, `removePlayer`, `renamePlayer`, `setPlayerInput`, `setPlayerDIOutput`,
  `setPlayerMonitored`, `setPlayerInstrument` edit a player in every song. A player's name
  can't be one any song's track already has.
- `applySongEdit (song)`: after a song was edited directly, an edit of a physical track applies
  to the playlist: a new physical track becomes a player every song gets, one removed is removed
  from every song, a changed setting goes to every song. What can't be applied is undone in the
  song. `MBoxCoreAudio::songChanged` calls it (and so does every load, for edits made without
  `songChanged`).
- A new song gets every player's track. Players aren't stored on their own: each song's
  `track.json` keeps its physical tracks with their settings, and loading rebuilds the players
  from them, matching names ignoring case. Where songs disagree (files written before players
  existed), the value most songs have wins, the earliest song on a tie; a song lacking a player
  gets its track (another kind of track with that name is renamed with a number).

## MBoxSong

```cpp
juce::String                                           m_name;
std::vector<std::pair<Bar, int>>                       m_tempoGrid;      // whole BPM
std::vector<std::pair<Bar, Signature>>                 m_signatureGrid;
int                                                    m_totalNbOfBars  { defaultTotalBar };
Bar                                                    m_leftLocator    { 1, 1, 1, 0 };
Bar                                                    m_rightLocator   { defaultTotalBar, 1, 1, 0 };
std::vector<std::unique_ptr<MBoxTrack>>                m_tracks;
EndSongAction                                          m_endSongAction  { EndSongAction::Stop };
int                                                    m_endStopDelay   { 0 };   // seconds, 0 to 30
MetronomeState                                         m_metronomeState { MetronomeState::Off };
std::array<std::vector<MBoxTrackMix>, numberOfMixBus>  m_mixes;          // per bus, in track order
```

Invariants kept by its methods:
- Both grids always have an entry at bar 1 and are sorted. Signatures change only at the start
  of a bar. Tempos change instantly; BPM always counts quarter notes (at 120 BPM in 6/8, an
  eighth note lasts 0.25 s).
- Every stored position is valid for the signature of its bar. After a signature change,
  out-of-range beats and divisions are clamped to the last valid one.
- `m_leftLocator < m_rightLocator`, and the right locator's bar is at most `m_totalNbOfBars`.
- When the end of a WAV moves after the right locator (a WAV is set or moved, or a tempo change
  shifts where it ends), the right locator moves to that end and the bar count grows to include
  it. It never moves earlier on its own.
- Every bus has exactly one `MBoxTrackMix` per track. Adding a track gives it the next free id
  and a default mix in every bus; removing it removes its mixes.

## Tracks

```cpp
class MBoxTrack                      // abstract; getType(), clone()
{
    int          m_id { 1 };         // unique in its song; how mixes and the protocol refer to it
    juce::String m_name;
    MBoxInstrumentType m_instrumentType { MBoxInstrumentType::Unknown };   // for the analysis
};

class MBoxAudioTrack : public MBoxTrack        // a 44100 Hz, 16-bit stereo WAV
{
    Bar          m_audioStart { 1, 1, 1, 0 };
    juce::File   m_filename;                   // in the song's media folder
    std::int64_t m_lengthInFrames { 0 };       // read from the WAV header, to move the right locator
};

class MBoxPhysicalTrack : public MBoxTrack     // a live mono input
{
    int m_physicalInput { 0 };                 // 0-based input channel
    int m_DIOutput { -1 };                     // 0-based output channel, -1 for none
    bool m_monitored { false };                // input monitoring: heard while stopped too
    std::vector<std::pair<Bar, MBoxSlotRef>> m_bankSlots;   // slot automation, sorted
};

class MBoxInfoTrack : public MBoxTrack         // cue clicks
{
    std::vector<Bar> m_infoClicks;             // each starts a group of clicks, sorted
};

class MBoxMidiTrack : public MBoxTrack         // MIDI to an external device
{
    juce::String m_midiOutput;                 // device name; empty: the first MIDI output
    std::vector<MBoxMidiEvent> m_events;       // {Bar, juce::MidiMessage}, sorted, stable
};

class MBoxDMXTrack : public MBoxTrack          // DMX512 lighting cues
{
    std::vector<MBoxDmxCue> m_cues;            // sorted by start, stable
};

struct MBoxDmxCue                              // one channel of one universe
{
    Bar m_start, m_end;                        // m_start <= m_end
    int m_universe { 1 };                      // 1..maxDmxUniverses (4)
    int m_channel { 1 };                       // 1..512
    std::uint8_t m_startValue, m_endValue;
    Curve m_curve { Curve::Linear };           // Step, Linear, Smooth
};
```

- A physical track's input goes through the bank slot active at the playhead: the last entry
  at or before it, or the first entry before any. Then to its DI output (if any), then to the
  mixes. Its name, input, DI output, monitoring and instrument are its player's (see
  `MBoxPlaylist`); its slot automation is the song's.
- Track names are unique within a song, ignoring case (`addTrack` and `renameTrack` refuse a
  duplicate; `makeUniqueTrackName` adds a number). Files with duplicates load with a number added.
- The instrument (`m_instrumentType`, saved as `instrument`, e.g. `"kick"`, only when not
  `unknown`): what an audio or physical track plays. The analysis measures the track's capture
  points with that instrument's profiles (`Docs/AnalysisUIPlan.md`); audio is unaffected. A
  missing or unknown name reads as `unknown` ("generic"). Set with `setTrackInstrument()`.
- Input monitoring (`m_monitored`, saved as `monitor`, the "I" button of the arrangement): the
  input is also heard while the transport is stopped or paused, through the slot at the
  transport position. It's a track setting, not per bus; `setTrackMonitor()` applies it live.
- An info cue clicks once per beat-unit, as many times as the numerator of its bar's signature,
  the first click accented. Cue clicks outside the locators don't sound.
- MIDI events are short channel messages only (notes, controllers, programs, pitch bend: no
  sysex or meta events). They go out as they are heard while playing. A stop, pause, jump or
  song change releases the notes still held; a start or jump first sends, per channel, the
  last program, controllers and pitch bend before the position (notes aren't replayed).
- A DMX channel takes the value of its latest cue started at or before the position, 0 before
  its first one. A cue goes from its start value to its end value between its start and end
  (Step holds the start value, then jumps), then holds the end value. Two cues of a channel
  starting together: the later one added wins. Tracks driving the same channel: the highest
  value wins (HTP). MIDI and DMX tracks have mixes like every track, but nothing to mix.

## Mixes

```cpp
struct MBoxTrackMix                  // one track in one bus, for one song (in song.json)
{
    int                     m_trackId { 1 };
    double                  m_volume  { 0.0 };   // dB, minVolumeDb (silent) to maxVolumeDb
    double                  m_balance { 0.0 };   // -1.0 (left) to +1.0 (right)
    bool                    m_mute { false };
    bool                    m_solo { false };    // solos add up within a bus
    std::vector<MBoxEffect> m_inserts;
};

class MBoxMixBus                     // rack-wide (in rig.json); id 1 to 2 (numberOfMixBus; buses above it in saved files are ignored)
{
    int                     m_busId { 1 };
    juce::String            m_name;
    std::vector<MBoxEffect> m_masterEffectChain;   // stereo
    double                  m_masterVolume  { 0.0 };
    double                  m_masterBalance { 0.0 };
    std::pair<int, int>     m_outputs { 0, 1 };    // 0-based; mono when second is -1, silent when first is -1
    MBoxClickSend           m_clickSend;
};

struct MBoxClickSend
{
    double m_volume { 0.0 };   // dB
    bool   m_on { true };      // whether the click (count-in included) plays in this bus at all
};
```

- Whether the metronome clicks is per song (`MBoxSong::m_metronomeState`), shared by all buses.
  Its level and whether a bus hears it are per bus (`MBoxMixBus::m_clickSend`). There is no tone setting.
- Signal path: a physical track is mono through mono inserts, then panned to stereo with
  constant-power panning (-3 dB at centre). An audio track is stereo through stereo inserts,
  and balance sets its left/right levels. The metronome and info clicks are mono and centred.
  Each bus then runs its master chain, master volume and balance.

## Banks and effects

```cpp
struct MBoxEffect                    // one plugin, as stored
{
    juce::String      m_name, m_format /* "VST3" or "AudioUnit" */, m_manufacturer;
    juce::String      m_identifier;  // a lookup hint only: never a path, which differs per machine
    int               m_uniqueId { 0 };
    juce::String      m_version;
    juce::MemoryBlock m_state;       // getStateInformation(), base64 in the files
    bool              m_bypassed { false };
    juce::String      m_instanceId;  // a stable UUID for the API (see "Analysis data")
};

struct MBoxBankSlot { juce::String m_name; std::vector<MBoxEffect> m_effectChain; };   // mono in, mono out
struct MBoxBank     { juce::String m_name; std::array<MBoxBankSlot, numberOfSlotsPerBanks> m_bankSlots; };
using  MBoxBanks  = std::array<MBoxBank, numberOfBanks>;                                 // rack-wide
struct MBoxSlotRef  { int m_bank { 1 }; int m_slot { 1 }; };                             // 1-based
```

Plugins can be AU (macOS only) or VST3. The UI scans for plugins and saves the list; the rack
only reads it.

## Rig

```cpp
struct MBoxRig
{
    std::array<MBoxMixBus, numberOfMixBus> m_mixBuses;   // m_mixBuses[i] has id i + 1
    MBoxDeviceSettings                     m_device;
    MBoxDmxSettings                        m_dmx;
};

struct MBoxDmxSettings
{
    bool         m_blackoutOnStop { false };  // false: the lights hold their state when stopped
    juce::String m_artNetAddress;             // Art-Net destination; empty: no Art-Net output
};

struct MBoxDeviceSettings            // empty names: the system default device
{
    juce::String m_typeName, m_inputDeviceName, m_outputDeviceName;
    int          m_bufferSize { 0 }; // 0: the preferred size (32 where supported)
};
```

A device that isn't connected at startup falls back to the system default.

## Storage (`MBoxStorage`)

```
<root>/banks.json
<root>/rig.json
<root>/playlists/playlists.json                                  playlist and song order
<root>/playlists/<Playlist>/songs/<Song>/song.json               grids, locators, end, metronome, mixes
<root>/playlists/<Playlist>/songs/<Song>/tracks/track.json       the tracks
<root>/playlists/<Playlist>/songs/<Song>/tracks/media/*.wav      the WAVs (relative paths in track.json)
```

- The root is `ONE_BOX_DATA_DIR`, or `<user home>/OneBox`.
- Every file has a `schemaVersion` (1). Every write goes through a temporary file that then
  replaces the original. Positions are `"bar.beat.division.tick"` strings.
- Changes are saved about 1 s after the last one, including plugin settings changed over TCP
  or in plugin editors.
- Removed playlists and songs are moved to `<root>/.trash`, since their folders hold WAVs.
  Renaming a playlist or song renames its folder at once.

## Analysis data (`Persistence/MBoxAnalysisDatabase`)

Audio analysis (`Docs/AnalysisEnginePlan.md`) keeps its data in `<root>/analysis.db`, a SQLite
file the library creates and migrates itself (`PRAGMA user_version`, one transaction per
migration, a `.v<N>.bak` copy before migrating). The JSON files stay the reference for songs:
the database names songs by playlist name + song name, and `MBoxCoreAudio` updates those names
when a playlist or song is renamed, copies the configurations with a playlist copy, and deletes a
removed song's configurations and sessions.

- Profiles (`analysis_profile`, `_algorithm`, `_frequency_band`): versioned; 20 built-in ones
  (ids 1 to 20, keys `builtin.<name>`) are inserted once by migration 2; user ones start at 1000.
- Configurations (`analysis_configuration`, `_tap_configuration`, `_aggregation_configuration`,
  `_cross_track_configuration`): one per song for now, saved on first use; the range is stored
  as `"bar.beat.division.tick"` positions, like the locators.
- Sessions (`analysis_session`, `_session_tap`, `_session_tap_segment`) and results
  (`analysis_result`, `_result_frame`, `_measurement`, `_frequency_band_measurement`,
  `analysis_spectrum`): each analysis run is a new session with snapshots of its configuration,
  profiles, tempo map and processing chain; no audio is stored.

Every `MBoxEffect` also has an `m_instanceId` (a UUID, saved as `"instanceId"`; files without it
get new ones on load), so the API can address an effect whatever its position in its chain. It
isn't part of the effect's equality.

## Editing through `MBoxCoreAudio`

The exported API uses `std::` types and `MBoxResult` only. Embedded apps (the UI) can also edit
the model directly (`getSongInstance`, `getRig`, `getBanks`), then tell the library what
changed, so it saves and updates the running player:

| Call | After changing | Effect on the loaded playlist |
|---|---|---|
| `songChanged (playlist, song)` | one song: tracks, cues, locators, grids, inserts, song end | rebuilds that song only (see below); a physical track added or removed changes the players, and every song is rebuilt on the running player |
| `metronomeChanged (playlist, song)` | a song's metronome state | applied live, no rebuild |
| `rigChanged()` | buses, master chains, device | rebuilds the playlist |
| `banksChanged()` | banks and slot chains | rebuilds the playlist |
| `effectChanged (target, effect)` | a running plugin's settings | saved; no rebuild |

Live values (track volume, balance, mute, solo; a player's input, DI output and monitoring
through `setTrackInput`, `setTrackDIOutput`, `setTrackMonitor`; bus master volume and balance;
metronome volume and on/off per bus; effect bypass and parameters) go to the model and the
running player at once.

## Runtime objects (`Sources/Audio/MBoxSongPlayer.h`)

When a playlist is selected, a loader thread builds its runtime version from a copy of the
model, and the renderer swaps it in with one atomic pointer between audio blocks.

```cpp
struct MBoxPlaylistPlayer
{
    std::vector<std::shared_ptr<MBoxSongPlayer>> m_songs;
    std::map<int, std::shared_ptr<MBoxPlayerStrip>> m_strips;   // one per player, by player id
    std::array<std::shared_ptr<MBoxEffectChain>, numberOfMixBus> m_masterChains;
    int m_maxSlotLatency, m_maxInsertLatency, m_totalLatency;
};

struct MBoxSongPlayer
{
    MBoxTimeline m_timeline;
    std::int64_t m_leftFrame, m_rightFrame, m_countInFrames, m_endDelayFrames;
    EndSongAction m_endSongAction;
    std::vector<MBoxClickEvent> m_countInClicks, m_metronomeClicks;
    std::atomic<MetronomeState> m_metronomeState;          // live
    std::vector<Track> m_tracks;   // per track: the decoded clip or live input and slot changes,
                                   // the info clicks, the MIDI events (frames, port index), the
                                   // DMX cues per channel, and per bus its inserts
                                   // (MBoxEffectChain) and mix state (atomics); physical
                                   // tracks point at their player's strip
    int m_dmxUniverses;            // the highest universe its DMX tracks drive
};

struct MBoxPlayerStrip           // a player's runtime part, shared by every song
{
    int m_playerId;
    std::atomic<int> m_input, m_diOutput;   // live: no rebuild to switch
    MBoxLiveInput m_liveInput;              // the slot chains of every song
    MBoxMonitorState m_monitor;             // live
};
```

- WAVs are decoded once into `MBoxAudioClipCache` (kept as 16-bit) and played from memory: no
  disk access while playing. The transport's `int64` frame counter is the only position.
- Every plugin chain is created (on the message thread), prepared and warmed up at load, so the
  first use in a show makes no noise. Plugin latency is compensated: every path (WAVs, live
  inputs, clicks) is padded to `m_totalLatency`.
- A player's strip is shared by all the songs, so an instrument's chain keeps running across
  songs. A slot switch crossfades over 10 ms, and the old chain's tail rings out. Switching the
  player's input or DI output only stores an atomic: the renderer crossfades from the old
  channel to the new one over 10 ms, without a rebuild. The device inputs themselves need no
  object of their own: the renderer meters them and hands the tuner its input.
- MIDI and DMX run on the same frame clock, as heard (latency included), and nothing touches a
  device or the network on the audio thread. The renderer queues MIDI messages in a lock-free
  FIFO that `MBoxMidiSender` drains every millisecond to the MIDI output devices (opened by
  name, retried every 2 s). It evaluates the DMX state 40 times per second while playing or
  paused (and at once after a jump) into a triple buffer; `MBoxDmxSender` sends the latest one
  40 times per second to the outputs (Art-Net for now: `MBoxDmxOutput` is the interface for
  the rack's future DMX controller).
- `songChanged` rebuilds only that song's player, sharing the other songs, the strips and
  the master chains with the running player. Tracks keep their running inserts and mix state
  when their plugins are unchanged (same plugins, order and bypass). When players were added or
  removed, every song is rebuilt that way (`rebuildSongPlayers`): a new player gets a strip
  with only its dry chain (no plugin to create or warm up), a removed one's strip is dropped.
- When a song switches a player to a bank slot its strip doesn't run yet, the rebuild creates,
  prepares and warms up that one chain, then adds it to the running strip: `MBoxLiveInput` keeps
  its chains in a fixed array (every bank slot plus the dry chain) whose count is an atomic, so
  a chain is added while the audio thread runs, without a lock on its side. If the player built
  on it is never published, the strip just keeps an unused chain.
- A rebuild falls back to a full one when a new insert or slot chain is longer than the
  latency the playlist is padded to, or the song list changed. The inserts' padding
  (`m_maxInsertLatency`) is at least the rig's `m_insertLatencyBudget`, and the slot chains'
  (`m_maxSlotLatency`) at least its `m_slotLatencyBudget` (both 0 by default, set in the UI's
  audio panel), so a new latent plugin that fits only rebuilds its song, at the cost of that
  much latency: on every live input for the inserts' budget, on every path for the slots'.

## Transport rules

- Selecting a song of another playlist unloads the current one and loads the new one; within
  the loaded playlist, it stops (with a fade) at the song's left locator.
- `play()` from a stop starts at the left locator, after the count-in when the metronome isn't
  `Off`. `playFrom()` starts anywhere (count-in only at the left locator). `pause()` keeps the
  position, `stop()` returns to the left locator. All fade over 10 ms.
- WAVs fade in over 10 ms from the left locator and out over 10 ms up to the right locator.
- A song ends once its right locator has been heard (latency included). Then it stops, or with
  `Continue` goes on to the next song after `m_endStopDelay` seconds and that song's count-in.
  After the last song, playback stops. Between songs, only the count-in clicks sound.
- The metronome clicks every beat-unit, beat 1 accented; the count-in is 4 beat-units at the
  left locator's tempo and signature. Info clicks (cues) are cymbal-like sounds above 4 kHz,
  as loud as the metronome: a crash on beat 1, short ticks on the other beats.
- Live inputs sound while playing. Monitored ones also sound while stopped or paused, and ignore
  the transport fade, so play, pause and stop don't interrupt them; switching monitoring fades
  over 10 ms. The transport fade is applied to each source after its inserts (and to the DI
  and clicks), and the master chains keep running while stopped, so their tails ring out.
- After a stop, the stopped song's chains that aren't heard (slot chains, inserts; not a
  monitored input's) run on silence for their latency plus tail (at least 1 s), unheard, so no
  reverb, delay or look-ahead audio is left in a plugin for the next play. A pause, or a jump
  while playing, doesn't do that.
- A new player built in full (other strips or master chains than the running one) is swapped
  in with a 10 ms fade-out and fade-in of the whole output (monitored inputs and DI included)
  while anything sounds; a single-song rebuild, or a swap while nothing sounds, is immediate.
  The transport carries on through the swap.
- Plugins can change their latency while running. The chains listen to them, and
  `MBoxPlaylistPlayer::takeLatencyChange()` tells the message thread when a full build is
  needed to pad every path again.
- MIDI follows the transport (see Tracks). The lights are evaluated at the position while
  playing or paused; when stopped they hold, or black out (`MBoxDmxSettings`).
- While the tuner is on (`setTunerOn()`, not saved), its device input is captured for pitch
  detection (`MBoxTuner`, on the message thread) and silent for every track, playing or not.
