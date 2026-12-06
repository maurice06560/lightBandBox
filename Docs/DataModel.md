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
    │   ├── MBoxPlaylistTrack (n)        the players: name, input, DI output, monitor, alignment group, instrument
    │   └── MBoxSong (n)                 ordered, names unique ignoring case
    │       ├── MBoxTrack (n, max 16)    MBoxAudioTrack | MBoxPhysicalTrack | MBoxInfoTrack ...
    │       │                            names unique ignoring case
    │       └── MBoxTrackMix (one per track, per mix bus)  ──by m_trackId──> MBoxTrack
    ├── MBoxRig                          rack-wide
    │   ├── MBoxMixBus (3)               outputs, master section, MBoxClickSend, live bypass of the master
    │   ├── MBoxDeviceSettings, MBoxDmxSettings
    │   ├── m_insertLatencyBudget        the least read-ahead of recorded tracks (samples)
    │   ├── m_slotLatencyBudget          unused (kept so stored rigs load)
    │   └── m_liveLatencyWarningSamples  the live latency warning threshold (samples, 0: off)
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
    int m_alignmentGroup { 0 }; // 0: none; 1..maxAlignmentGroups (16): see Latency
};
```

`addSong`, `removeSong`, `renameSong`, `moveSong` (0-based), `rename`, `getSongInstance`,
`getSongIndex`. Playlist and song names are folder names: `validateItemName()` rejects empty or
over 64 characters, characters invalid on Windows, macOS or Linux, leading or trailing spaces,
a trailing dot and reserved Windows names. A song belongs to one playlist; `copyPlaylist` makes
deep copies, WAV files included.

Players: where an instrument is plugged in, and where its DI goes, is the same for the whole
set. Invariant: every song has exactly one physical track per player (`m_playerId`), carrying
the player's name, input, DI output, monitoring, alignment group and instrument, and no other
physical track.
The song's own part of it is its slot automation and its inserts (in the song's mixes).

- `addPlayer`, `removePlayer`, `renamePlayer`, `setPlayerInput`, `setPlayerDIOutput`,
  `setPlayerMonitored`, `setPlayerAlignmentGroup`, `setPlayerInstrument` edit a player in every song. A player's name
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
    int m_alignmentGroup { 0 };                // its player's alignment group, 0 for none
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
  mixes. Its name, input, DI output, monitoring, alignment group and instrument are its player's (see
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
- The alignment group (`m_alignmentGroup`, saved as `alignmentGroup`, 0 when absent): live inputs
  of one group are kept sample-aligned with each other (see Latency). `setTrackAlignmentGroup()`
  sets it for the player and rebuilds the loaded playlist in full.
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
    bool                    m_liveBypassesMaster { false };   // live inputs join after the master chain (see Latency)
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
    int m_insertLatencyBudget { 0 };        // the least read-ahead of recorded tracks (see Latency)
    int m_slotLatencyBudget { 0 };          // unused, kept so stored rigs load
    int m_liveLatencyWarningSamples { 32 }; // live latency warnings above this (0: none), 0..4096
};


struct MBoxDmxSettings
{
    bool         m_blackoutOnStop { false };  // false: the lights hold their state when stopped
    juce::String m_artNetAddress;             // Art-Net destination; empty: no Art-Net output
};

struct MBoxDeviceSettings            // empty names: the system default device
{
    juce::String m_typeName, m_inputDeviceName, m_outputDeviceName;
    int          m_bufferSize { 0 }; // 0: the preferred size (64 where supported)
};
```

A device that isn't connected at startup falls back to the system default.

In `rig.json`: `insertLatencyBudget`, `slotLatencyBudget`, `liveLatencyWarning` (32 when absent)
and, per entry of `mixBuses`, `liveBypassesMaster` (false when absent). Files written before
these keys existed load with their defaults.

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
metronome volume and on/off per bus; a bus's live bypass of its master through
`setLiveBypassesMaster`; the live latency warning threshold through `setLiveLatencyWarning`;
effect bypass and parameters) go to the model and the running player at once. A player's
alignment group (`setTrackAlignmentGroup`) rebuilds the loaded playlist in full.

## Runtime objects (`Sources/Audio/MBoxSongPlayer.h`)

When a playlist is selected, a loader thread builds its runtime version from a copy of the
model, and the renderer swaps it in with one atomic pointer between audio blocks.

```cpp
struct MBoxPlaylistPlayer
{
    std::vector<std::shared_ptr<MBoxSongPlayer>> m_songs;
    std::map<int, std::shared_ptr<MBoxPlayerStrip>> m_strips;   // one per player, by player id
    std::array<std::shared_ptr<MBoxEffectChain>, numberOfMixBus> m_masterChains;
    std::array<std::shared_ptr<MBoxEffectChain>, numberOfMixBus> m_alignmentDelays;
    int m_recordedReadAhead, m_maxMasterLatency;   // R and Mmax (see Latency)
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
                                   // (MBoxEffectChain; none on MIDI and DMX tracks)
                                   // and mix state (atomics); physical
                                   // tracks point at their player's strip
    int m_dmxUniverses;            // the highest universe its DMX tracks drive
};

struct MBoxPlayerStrip           // a player's runtime part, shared by every song
{
    int m_playerId;
    int m_alignmentGroup;                   // fixed: a change takes a full build
    std::atomic<int> m_input, m_diOutput;   // live: no rebuild to switch
    MBoxLiveInput m_liveInput;              // the slot chains of every song
    MBoxMonitorState m_monitor;             // live
    Job m_job;                              // the renderer's live job buffers (see Live strips in parallel)
};
```

- WAVs are decoded once into `MBoxAudioClipCache` (kept as 16-bit) and played from memory: no
  disk access while playing. The transport's `int64` frame counter is the only position.
- Every plugin chain is created (on the message thread), prepared and warmed up at load, so the
  first use in a show makes no noise. Plugin latency is compensated by reading recorded
  material ahead, never by delaying live inputs (see Latency below).
- A player's strip is shared by all the songs, so an instrument's chain keeps running across
  songs. A slot switch crossfades over 10 ms (the faster chain's fade waits for the slower
  one's, so the crossfade lines up), and the old chain's tail rings out. Switching the
  player's input or DI output only stores an atomic: the renderer crossfades from the old
  channel to the new one over 10 ms, without a rebuild. The device inputs themselves need no
  object of their own: the renderer meters them and hands the tuner its input.
- MIDI and DMX run on the same frame clock, at the transport position, and nothing touches a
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
- A rebuild falls back to a full one when a new insert of a recorded track is longer than the
  read-ahead (or settles on another latency while warming up), or the song list changed. New
  slot chains and physical tracks' inserts never need room: they aren't padded (except for an
  alignment group's members: a new strip, slot chain or insert of a member, or a changed group,
  takes a full build). The read-ahead
  is at least the rig's `m_insertLatencyBudget` (0 by default, set in the UI's audio panel), so
  a new latent recorded insert that fits only rebuilds its song, at no live latency cost. The
  rig's `m_slotLatencyBudget` is no longer used.

### Latency

The transport position is what is heard.

- **Live inputs carry only their own latency.** On bus b a player is heard device input + the
  slot chain in use + its insert chain on b + bus b's master (none when the bus's live inputs
  bypass it) + device output after its sound reaches the interface. Nothing else pads its path:
  no other track, song, player or budget. Live inputs with different chains are therefore not
  sample-aligned with each other, unless they share an alignment group.
- **Alignment groups.** The members of one group (players with the same `m_alignmentGroup`) are
  padded (`padPlaylistPlayer`, with `setCompensatedLatency`) so they stay aligned on every bus:
  each member's slot chains (the dry one included) are padded to its longest slot chain S_m
  over every slot of the playlist, so its timing doesn't move when it switches slots; its
  inserts on bus b, in every song, to T_b - S_m, where T_b is the group's largest S_m + the
  member's longest inserts on b over every song. Every member is then heard T_b after its input
  on bus b (plus the master and device). Members pay the group's worst latency; players outside
  any group are untouched. A latency change of a member's chain takes a full build, like a
  recorded track's insert.
- **Live inputs bypassing the master** (`MBoxMixBus::m_liveBypassesMaster`, per bus, off by
  default). For in-ear mixes whose master is latent (a limiter's look-ahead, a linear-phase EQ):
  the master chain of that bus processes the recorded sum only, and the live inputs are added
  after it (before the master volume and balance), so they get none of its latency and none of
  its processing. The recorded sum still goes through the alignment delay and the master, so
  recorded material stays on the position. The renderer reads the setting from an atomic and
  crossfades the live sum between the two joins over 10 ms, the fade after the master waiting
  for the master's latency so both line up at the output (no click, no rebuild). The analysis
  captures the bus after the join (offset 0, as before). With the option off, the output is
  bit-identical to the renderer without it.
- **Recorded material is read ahead.** R (`m_recordedReadAhead`) is the longest insert chain
  of a recorded track (WAV, info, MIDI, DMX: every non-physical track) over every song and bus,
  at least the insert budget; every recorded track's inserts are padded to R. Mmax
  (`m_maxMasterLatency`) is the longest master chain. The renderer reads the recorded sources
  at position + R + Mmax, the metronome at position + Mmax; on bus b the recorded sum waits
  Mmax - M_b (`m_alignmentDelays`), then the live inputs join it and the master runs. So
  recorded audio and clicks come out at exactly the position on every bus. MIDI and DMX are
  sent at the position.
- **Priming.** After a jump (play from a stop, `playFrom`, Continue, an analysis start) the
  position holds for R + Mmax frames while the recorded sources are read from it onwards; their
  first R frames of output (stale) are muted, and the fade-in follows. A pause keeps what was
  read ahead and doesn't prime again.
- **Latency changes.** A plugin that changes its latency on a live input's chain needs no
  rebuild (`getLatency()` shows it at once, and a `latency` event follows). On a recorded
  track's insert, a master or an alignment group member's chain it triggers a full build
  (`MBoxPlaylistPlayer::takeLatencyChange()`), which pads again.
- `MBoxCoreAudio::getLatency()` reports the device terms, the master chains and their bypass,
  per live input its slot chain (at the position), inserts and alignment padding per bus, R and
  Mmax for information, and the warnings. The `latency` event (TCP and listeners) carries the
  same, whenever a figure changes, at most 4 times per second.
- **Warnings.** A plugin chain on a live path whose plugins' latency exceeds the rig's
  `m_liveLatencyWarningSamples` (32 by default, 0: none) is an offender: a bank slot chain a
  live input uses, a physical track's inserts (in any song of the loaded playlist), or the
  master of a bus with live inputs that don't bypass it. They are listed in
  `MBoxLatencyInfo::m_warnings`, flagged in the effect listings (`getEffectChainLatency`, and
  `getEffects`, which also gives each running plugin's latency), shown in the UI, and logged
  once each when they appear.

### Pre-rendering

With `MBoxCoreOptions::m_preRender` (on by default; `MBoxRenderer::setPreRender`), worker threads
(`MBoxPreRenderer`) render each recorded audio track (WAV, info track) through each bus's inserts
ahead of the playhead; the audio thread only reads the result. Everything after the inserts
(volume, pan, mute, solo, meters, the transport fades, the bus sum, the metronome, alignment
delays, masters) stays on the audio thread, so mix moves are heard on the next block; insert
changes on a recorded track are heard after the read-ahead (`m_preRenderAheadMs`, 40 ms).

- **Rings.** `MBoxPlaylistPlayer::m_stemRings` (`MBoxStemRings`, allocated at publish, shared
  with the players a single-song rebuild makes): per lane set (song index % 2) and slot
  (`Track::m_stemSlot`), one SPSC ring per bus (post-insert) plus the source (for the analysis
  WAV source tap), addressed by song frame. `Track::m_stemId` identifies a track across rebuilds
  (assigned in `MBoxRenderer::publish`, kept by a track rebuilt with the same mix state).
- **Timing** is the inline path's: R padding and the R + Mmax read-ahead are unchanged; a jump
  additionally waits (position held, recorded material muted) until each worker has the first
  block of its stems, at most 100 ms (then it counts an underrun and goes on). The next song of
  a Continue is rendered ahead, so the Continue gap is unchanged.
- **Underruns.** A stem missing frames is silent for them and counted
  (`MBoxPerformanceInfo::m_stemUnderruns`, `stemUnderruns` in the `performance` event, which is
  sent at once when it grows).
- **Ownership.** The recorded tracks' inserts are processed by their worker only (rendering,
  clearing the padding at a jump, the flush after a stop). A replaced player is freed once the
  audio thread and every worker have moved on to a newer one.
- **WAVs.** When pre-rendering, `MBoxAudioClipCache` memory-maps the WAVs instead of decoding
  them (`m_mapAudioFiles`, off by default on Windows, where mapped files and their folders
  can't be renamed or removed): only the workers read them.

### Live strips in parallel

With `MBoxCoreOptions::m_liveThreads` (0, the default, chooses min (3, performance cores - 2),
at least 1; 1 is serial; up to 8; `MBoxRenderer::setLiveThreads`), the live strips of each
chunk are processed side by side on a small real-time pool (`MBoxLivePool`: that many threads,
the audio thread included). It buys CPU headroom at small buffers; it doesn't change latency.

- **Jobs.** `MBoxSongPlayer::m_liveJobs` (set at publish): one job per physical track with a
  strip. A job does what touches only its strip: the monitor gain ramp, the device input (and its
  input crossfade), the slot chain, the inserts on each bus, into the strip's own buffers
  (`MBoxPlayerStrip::Job`, allocated with the strip). The flush after a stop runs the stopped
  song's strips as jobs too.
- **Join.** After every job of the chunk has finished, the audio thread adds the strips in track
  order with the serial path's arithmetic: the live analysis taps, the DI output, fader, pan,
  meters, solo and mute into the bus or the live sum. The output is bit-identical to the serial
  path whichever thread ran which strip. Recorded tracks, the metronome, alignment delays,
  masters, MIDI and DMX stay on the audio thread.
- **Dispatch.** The jobs are claimed through one atomic word (compare-and-swap; no lock, no
  allocation); the audio thread takes jobs too, then spins only for jobs a worker took. Workers
  spin about 80 µs after their last job, then sleep on a semaphore the audio thread posts
  (only to sleeping workers, once per chunk). A late worker finds nothing left.
- **Automatic serial rule.** The pool is used when 2 or more strips are processed and the work
  of a live stage (the jobs' summed time; a rise counts at once, a fall slowly) exceeds 25 µs
  (until it falls below half of it); light strips stay on the audio thread.
- **Threads.** The pool starts with the device: real-time with the buffer's period (macOS: a
  time-constraint thread joined to the device's audio workgroup; Windows: highest priority plus
  MMCSS "Pro Audio"; Linux: SCHED_RR, or high priority with a log line without the rights), and
  stops (leaving the workgroup) when the device stops. With the null device it runs at high
  priority. Workers hold nothing between chunks, so player reclamation is unchanged.
- **Telemetry.** `MBoxPerformanceInfo::m_liveThreads`, `m_liveWorkgroupThreads`,
  `m_liveParallel`, `m_liveParallelShare`, `m_liveWorkerShare` (`liveThreads`,
  `liveWorkgroupThreads`, `liveParallel`, `liveParallelShare`, `liveWorkerShare` in the
  `performance` event).
- Plugins on live strips are processed on several threads (each instance by one thread at a
  time, a chunk at a time): a plugin sharing unprotected global state between its instances
  would misbehave; set `m_liveThreads` to 1 for it.

## Transport rules

- Selecting a song of another playlist unloads the current one and loads the new one; within
  the loaded playlist, it stops (with a fade) at the song's left locator.
- `play()` from a stop starts at the left locator, after the count-in when the metronome isn't
  `Off`. `playFrom()` starts anywhere (count-in only at the left locator). `pause()` keeps the
  position, `stop()` returns to the left locator. All fade over 10 ms.
- WAVs fade in over 10 ms from the left locator and out over 10 ms up to the right locator.
- A song ends once the position reaches its right locator, which is when it has been heard
  (recorded material is read ahead). Then it stops, or with `Continue` goes on to the next song
  after `m_endStopDelay` seconds and that song's count-in (the next song's priming is taken from
  that delay, so the gap is longer only when the delay is shorter than R + Mmax). After the last
  song, playback stops. Between songs, only the count-in clicks sound.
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
  needed to pad the recorded paths again (a recorded insert, a master or an alignment group
  member's chain changed; another live input's chain needs nothing).
- MIDI follows the transport (see Tracks). The lights are evaluated at the position while
  playing or paused; when stopped they hold, or black out (`MBoxDmxSettings`).
- While the tuner is on (`setTunerOn()`, not saved), its device input is captured for pitch
  detection (`MBoxTuner`, on the message thread) and silent for every track, playing or not.
