#pragma once

#include "MBoxAudioClipCache.h"
#include "MBoxClickSynth.h"
#include "../Model/MBoxPlaylist.h"
#include "../Model/MBoxRig.h"
#include "../Plugins/MBoxLiveInput.h"

#include <array>
#include <atomic>
#include <map>
#include <optional>

class MBoxPluginHost;

//==============================================================================
// The runtime state of one track in one mix bus. The message thread writes the targets; the
// audio thread reads them and moves its current values towards them, so changes are smooth.
//==============================================================================
struct MBoxMixState
{
    std::atomic<float> m_gain { 1.0f };      // linear, from the volume in dB
    std::atomic<float> m_balance { 0.0f };
    std::atomic<bool> m_mute { false };
    std::atomic<bool> m_solo { false };

    // The highest sample level (linear) this track sent to the bus since the last takePeak()
    std::atomic<float> m_peak { 0.0f };
    float takePeak() noexcept  { return m_peak.exchange (0.0f); }

    // Audio thread only
    float m_currentGain { 1.0f };
    float m_currentBalance { 0.0f };

    void setFrom (const MBoxTrackMix& trackMix) noexcept;
};

//==============================================================================
// Input monitoring of a physical track: whether its input is heard while the transport is
// stopped or paused. The message thread writes m_on; the audio thread fades m_currentGain
// towards it, and processes the track while stopped as long as that gain isn't 0.
//==============================================================================
struct MBoxMonitorState
{
    std::atomic<bool> m_on { false };

    // Audio thread only
    float m_currentGain { 0.0f };

    // Whether the audio thread is still processing the input for monitoring
    bool isRunning() const noexcept  { return m_currentGain > 0.0f || m_on.load (std::memory_order_relaxed); }
};

//==============================================================================
// The runtime part of a player (MBoxPlaylistTrack): its live input (the slot chains of every
// song), the device input it reads, the output its DI goes to, and its input monitoring. One
// per player, shared by every song of the playlist player and by the players a rebuild makes,
// so a running chain keeps going through a swap.
//
// The input and DI output are atomics the message thread writes (MBoxCoreAudio::setTrackInput
// and setTrackDIOutput): no rebuild. The audio thread crossfades from the previous input or
// output to the new one over a short fade, so a switch doesn't click.
//==============================================================================
struct MBoxPlayerStrip
{
    explicit MBoxPlayerStrip (const MBoxPlaylistTrack& player)
        : m_playerId (player.m_id), m_input (player.m_physicalInput), m_diOutput (player.m_DIOutput),
          m_currentInput (player.m_physicalInput), m_currentDIOutput (player.m_DIOutput)
    {
        m_monitor.m_on = player.m_monitored;
    }

    const int m_playerId;
    std::atomic<int> m_input;     // 0-based device input
    std::atomic<int> m_diOutput;  // 0-based device output, -1 for none
    MBoxLiveInput m_liveInput;
    MBoxMonitorState m_monitor;

    // Audio thread only: the input and DI output in use, the ones being faded out, and the
    // frames left of each fade
    int m_currentInput, m_previousInput { -1 }, m_inputFadeRemaining { 0 };
    int m_currentDIOutput, m_previousDIOutput { -1 }, m_diFadeRemaining { 0 };

    JUCE_DECLARE_NON_COPYABLE (MBoxPlayerStrip)
};

//==============================================================================
// The MIDI state a chase restores before playing from a position: per channel, the last
// program, controllers (0 to 119: the channel mode messages aren't chased) and pitch bend
// sent before it, -1 for none.
//==============================================================================
struct MBoxMidiChaseState
{
    static constexpr int numChannels = 16;
    static constexpr int numControllers = 120;

    std::array<std::int8_t, numChannels> m_programs;
    std::array<std::int8_t, numChannels * numControllers> m_controllers;
    std::array<std::int16_t, numChannels> m_bends;

    MBoxMidiChaseState() noexcept  { reset(); }

    void reset() noexcept
    {
        m_programs.fill (-1);
        m_controllers.fill (-1);
        m_bends.fill (-1);
    }

    // Takes a short MIDI message into the state (other messages are ignored)
    void apply (const std::uint8_t* bytes, int size) noexcept
    {
        const auto status = bytes[0] & 0xf0;
        const auto channel = (size_t) (bytes[0] & 0x0f);

        if (status == 0xc0 && size >= 2)
            m_programs[channel] = (std::int8_t) (bytes[1] & 0x7f);
        else if (status == 0xb0 && size >= 3 && bytes[1] < numControllers)
            m_controllers[channel * numControllers + bytes[1]] = (std::int8_t) (bytes[2] & 0x7f);
        else if (status == 0xe0 && size >= 3)
            m_bends[channel] = (std::int16_t) ((bytes[1] & 0x7f) | ((bytes[2] & 0x7f) << 7));
    }
};

//==============================================================================
// Everything the audio thread needs to play one song, built from a snapshot of the model by
// buildPlaylistPlayer(). All positions are frames from the start of bar 1 (44100 Hz).
// Apart from the mix, monitor and metronome states, nothing in it changes once it's handed
// to the audio thread.
//==============================================================================
struct MBoxSongPlayer
{
    struct Track
    {
        int m_trackId { 0 };
        TrackType m_type { TrackType::Audio };

        // Audio tracks
        std::shared_ptr<const MBoxAudioClip> m_clip;
        std::int64_t m_startFrame { 0 };

        // Physical tracks: the player's strip (owned by the playlist player) and this song's
        // slot automation
        MBoxPlayerStrip* m_strip { nullptr };
        std::vector<std::pair<std::int64_t, MBoxSlotRef>> m_slotChanges;  // sorted by frame

        // Info tracks
        std::vector<MBoxClickEvent> m_infoClicks;

        // MIDI tracks: short messages, sorted by frame, for one output port (an index from
        // MBoxPlayerBuildContext::m_midiPortIndex)
        struct MidiEvent
        {
            std::int64_t m_frame;
            std::array<std::uint8_t, 3> m_bytes;
            int m_size;
        };

        int m_midiPort { -1 };
        std::vector<MidiEvent> m_midiEvents;

        // The chase state before every midiCheckpointInterval-th event: m_midiCheckpoints[k]
        // holds the state after the events [0, k * midiCheckpointInterval). A chase starts
        // from the checkpoint before its position and replays fewer than that many events, so
        // the audio thread's work doesn't grow with the song's length.
        static constexpr int midiCheckpointInterval = 256;
        std::vector<MBoxMidiChaseState> m_midiCheckpoints;

        // DMX tracks: the cues of each channel the track drives, sorted by start
        struct DmxCue
        {
            std::int64_t m_startFrame, m_endFrame;
            std::uint8_t m_startValue, m_endValue;
            MBoxDmxCue::Curve m_curve;

            // The cue's value at a frame at or after its start
            std::uint8_t getValueAt (std::int64_t frame) const noexcept;
        };

        struct DmxChannel
        {
            int m_slot;  // (universe - 1) * dmxChannelsPerUniverse + channel - 1
            std::vector<DmxCue> m_cues;
        };

        std::vector<DmxChannel> m_dmxChannels;

        // Per mix bus: inserts (always present, possibly empty, padded for latency), the
        // effects they were built from, and mix state. Shared with the players a single-song
        // rebuild makes, so a running chain or mix keeps going through the swap.
        std::array<std::shared_ptr<MBoxEffectChain>, numberOfMixBus> m_inserts;
        std::array<std::vector<MBoxEffect>, numberOfMixBus> m_insertEffects;
        std::array<std::shared_ptr<MBoxMixState>, numberOfMixBus> m_mix;

        // The slot of a physical track at a frame: the last change at or before it, or the
        // first change when the frame is before all of them
        std::optional<MBoxSlotRef> getSlotAt (std::int64_t frame) const noexcept;
    };

    juce::String m_name;
    MBoxTimeline m_timeline;
    std::int64_t m_leftFrame { 0 };
    std::int64_t m_rightFrame { 0 };
    std::int64_t m_countInFrames { 0 };   // count-in length, played unless the metronome is Off
    std::int64_t m_endDelayFrames { 0 };  // silence after the right locator before the next song
    EndSongAction m_endSongAction { EndSongAction::Stop };

    // Both click lists are always built, so the metronome state can change live (message
    // thread writes, audio thread reads): the count-in plays unless Off, the beats when On.
    std::vector<MBoxClickEvent> m_countInClicks;
    std::vector<MBoxClickEvent> m_metronomeClicks;  // every beat-unit between the locators
    std::atomic<MetronomeState> m_metronomeState { MetronomeState::Off };
    std::vector<Track> m_tracks;
    int m_dmxUniverses { 0 };  // the highest universe its DMX tracks drive, 0 without DMX

    Track* findTrack (int trackId) noexcept;

    // The count-in played before the left locator: 0 when the metronome is Off
    std::int64_t getPreRollFrames() const noexcept
    {
        return m_metronomeState.load (std::memory_order_relaxed) == MetronomeState::Off ? 0 : m_countInFrames;
    }
};

//==============================================================================
// The runtime version of a whole playlist, swapped in as one unit by the renderer. Its parts
// are shared, so a copy (made on the message thread) can serve as the base of a single-song
// rebuild: the new player shares every unchanged part with the running one.
//==============================================================================
struct MBoxPlaylistPlayer
{
    juce::String m_playlistName;
    std::vector<std::shared_ptr<MBoxSongPlayer>> m_songs;
    // One per player of the playlist, keyed by player id, shared by every song so a chain
    // keeps running across songs
    std::map<int, std::shared_ptr<MBoxPlayerStrip>> m_strips;
    std::array<std::shared_ptr<MBoxEffectChain>, numberOfMixBus> m_masterChains;
    int m_maxSlotLatency { 0 };     // the live inputs' slot chains are padded to this
    int m_maxInsertLatency { 0 };   // the inserts are padded so each path totals m_totalLatency
    int m_totalLatency { 0 };       // every path (live, WAV, clicks) is delayed to this
    std::uint64_t m_generation { 0 };  // set by the renderer when published

    // Message thread: whether a plugin of any chain of this player (live input slot chains,
    // track inserts, master chains) reported a latency other than the one its path is padded
    // with since the last call (see MBoxEffectChain::takeLatencyChange). The padding is only
    // computed by a build: when this returns true, the playlist needs a full build
    // (buildPlaylistPlayer) to be aligned again. Each change is reported once.
    bool takeLatencyChange();
};

//==============================================================================
// What buildPlaylistPlayer needs besides the playlist
//==============================================================================
struct MBoxPlayerBuildContext
{
    MBoxAudioClipCache& m_clips;
    MBoxPluginHost* m_pluginHost { nullptr };  // may be null when no song uses plugins (tests)
    const MBoxBanks& m_banks;
    const MBoxRig& m_rig;
    double m_sampleRate { supportedSampleRate };
    int m_maxBlockSize { 256 };
    double m_warmUpSeconds { 2.0 };
    std::function<bool()> m_shouldCancel;          // checked between steps; true aborts the build
    std::function<void (float)> m_onProgress;      // 0 to 1
    // The output port index of a MIDI output device name (see MBoxMidiSender::getPortIndex);
    // when not set, every MIDI track uses port 0. Called on the loader thread.
    std::function<int (const juce::String&)> m_midiPortIndex;
};

// Builds the players of every song of a playlist snapshot: decodes the WAVs (through the
// cache), computes every click, creates, prepares and warms up every plugin chain, and pads
// all paths to a common latency. Slow; call it on a loader thread with a copy of the
// playlist. Returns nullptr with an error on failure or cancellation.
std::unique_ptr<MBoxPlaylistPlayer> buildPlaylistPlayer (const MBoxPlaylist& playlist,
                                                         const MBoxPlayerBuildContext& context,
                                                         juce::String& error);

// Rebuilds some songs of a playlist snapshot (every song when songNames is empty), on top of a
// copy of the running player (base), after an edit of those songs alone (tracks, cues,
// locators, tempo, inserts, players added or removed...). The other songs, the strips and the
// master chains are shared with the running player. A track keeps its running inserts and mix
// state when its inserts' plugins are the same (same plugins in the same order, same bypass:
// the running plugins hold their current state); only new chains are created, prepared and
// warmed up. A new player gets a new strip; the strips of removed players are dropped. A
// running strip lacking a bank slot a song now switches to gets that slot's chain, created,
// prepared and warmed up here, then added to it (MBoxLiveInput::addSlotChain): the only change
// made to the running parts, which are otherwise only read.
// Returns nullptr with an empty error when it can't (the songs differ, or a new insert or slot
// chain is longer than the latency the playlist is padded to: see the rig's budgets): do a full
// build then. Returns nullptr with an error on failure or cancellation.
std::unique_ptr<MBoxPlaylistPlayer> rebuildSongPlayers (const MBoxPlaylist& playlist, const juce::StringArray& songNames,
                                                        MBoxPlaylistPlayer base, const MBoxPlayerBuildContext& context,
                                                        juce::String& error);

// rebuildSongPlayers for one song
std::unique_ptr<MBoxPlaylistPlayer> rebuildSongPlayer (const MBoxPlaylist& playlist, const juce::String& songName,
                                                       MBoxPlaylistPlayer base, const MBoxPlayerBuildContext& context,
                                                       juce::String& error);
