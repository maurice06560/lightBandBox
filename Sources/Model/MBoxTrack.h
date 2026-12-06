#pragma once

#include "MBoxBank.h"
#include "MBoxTypes.h"
#include "../Analysis/MBoxAnalysisTypes.h"

#include <juce_audio_basics/juce_audio_basics.h>

#include <memory>
#include <optional>
#include <utility>
#include <vector>

enum class TrackType
{
    Audio,     // a WAV file
    Physical,  // a live mono input of the audio interface
    Info,      // synthesised informational cue clicks
    Midi,      // MIDI messages sent to an external MIDI output
    Dmx        // DMX512 lighting cues
};

const char* toString (TrackType type);
bool fromString (const std::string& text, TrackType& result);

//==============================================================================
// Base class of the tracks of a song. A track's id is unique within its song and is how
// mixes and the protocol refer to it. Tracks are plain data: the engine builds its own
// runtime objects from them when a playlist loads.
//==============================================================================
class MBoxTrack
{
public:
    MBoxTrack (int id, const juce::String& name);
    virtual ~MBoxTrack() = default;

    virtual TrackType getType() const = 0;

    // A deep copy, used to hand a snapshot of a song to the loader threads
    virtual std::unique_ptr<MBoxTrack> clone() const = 0;

    int getId() const noexcept  { return m_id; }
    void setName (const juce::String& name);
    juce::String getName() const;

    // What the track plays, for the analysis: it picks each capture point's profile. Only
    // audio and physical tracks have one (the others stay Unknown, "generic").
    MBoxInstrumentType getInstrumentType() const noexcept  { return m_instrumentType; }
    void setInstrumentType (MBoxInstrumentType type) noexcept  { m_instrumentType = type; }

protected:
    MBoxTrack (const MBoxTrack&) = default;

private:
    friend class MBoxSong;  // assigns the id when the track is added

    int m_id { 1 };
    juce::String m_name;
    MBoxInstrumentType m_instrumentType { MBoxInstrumentType::Unknown };
};

//==============================================================================
// A track playing a 44100 Hz, 16-bit stereo WAV file, starting at m_audioStart.
//==============================================================================
class MBoxAudioTrack final : public MBoxTrack
{
public:
    MBoxAudioTrack (int id, const juce::String& name);

    TrackType getType() const override  { return TrackType::Audio; }
    std::unique_ptr<MBoxTrack> clone() const override;

    void setAudioStart (const Bar& bar);
    Bar getAudioStart() const;

    // Sets the file and its length in frames. Use MBoxSong::setAudioFile, which reads the
    // length from the file and moves the right locator when the audio ends after it.
    void setFilename (const juce::File& filename, std::int64_t lengthInFrames);
    juce::File getFilename() const;
    std::int64_t getLengthInFrames() const noexcept  { return m_lengthInFrames; }

private:
    Bar m_audioStart { 1, 1, 1, 0 };
    juce::File m_filename;
    std::int64_t m_lengthInFrames { 0 };
};

//==============================================================================
// A live mono input. Its signal goes through the effect chain of a bank slot, then to the
// optional DI output and to the mixes. m_bankSlots is the slot automation: each entry
// switches the chain at a position. Before the first entry, the first entry's slot is used.
// Channel numbers are 0-based; an output of -1 means none. The input sounds while playing;
// when monitored (like a DAW's input monitoring button) it also sounds while stopped or paused.
//
// In a playlist, a physical track is one song's view of a player (an MBoxPlaylistTrack): the
// name, input, DI output, monitoring, alignment group and instrument belong to the player and are the same in
// every song (MBoxPlaylist keeps them in sync); the slot automation and the inserts (in the
// song's mixes) belong to the song. m_playerId is 0 until a playlist adopts the track.
//==============================================================================
class MBoxPhysicalTrack final : public MBoxTrack
{
public:
    MBoxPhysicalTrack (int id, const juce::String& name);

    TrackType getType() const override  { return TrackType::Physical; }
    std::unique_ptr<MBoxTrack> clone() const override;

    void setPhysicalInput (const int physicalInput);
    int getPhysicalInput() const;
    void setDIOutput (const int DIOutput);
    int getDIOutput() const;

    // Input monitoring: whether the input is also heard while the transport is stopped or
    // paused, through the slot at the transport position. Apply it live with
    // MBoxCoreAudio::setTrackMonitor.
    void setMonitored (bool monitored) noexcept  { m_monitored = monitored; }
    bool isMonitored() const noexcept            { return m_monitored; }

    // The player's alignment group (MBoxPlaylistTrack::m_alignmentGroup): 0 for none, clamped
    // to 0..maxAlignmentGroups. Apply it with MBoxCoreAudio::setTrackAlignmentGroup.
    void setAlignmentGroup (int group) noexcept;
    int getAlignmentGroup() const noexcept       { return m_alignmentGroup; }

    // Adds a slot change, replacing any change already at that position. Keeps the list sorted.
    void setBankSlotChange (const Bar& position, const MBoxSlotRef& slot);
    bool removeBankSlotChange (const Bar& position);
    const std::vector<std::pair<Bar, MBoxSlotRef>>& getBankSlotChanges() const noexcept  { return m_bankSlots; }

    // The slot active at a position, if the track has any slot change
    std::optional<MBoxSlotRef> getSlotAt (const Bar& position) const;

    // The player (MBoxPlaylistTrack id) this track plays in its playlist, 0 for none yet
    int getPlayerId() const noexcept         { return m_playerId; }
    void setPlayerId (int playerId) noexcept  { m_playerId = playerId; }

private:
    friend class MBoxSong;  // clamps positions after a signature change

    int m_playerId { 0 };
    int m_physicalInput { 0 };
    int m_DIOutput { -1 };
    bool m_monitored { false };
    int m_alignmentGroup { 0 };
    std::vector<std::pair<Bar, MBoxSlotRef>> m_bankSlots;
};

//==============================================================================
// Informational cue clicks. Each entry starts a group of clicks, one per beat-unit, as many
// as the numerator of the signature at that position, with the first one accented.
//==============================================================================
class MBoxInfoTrack final : public MBoxTrack
{
public:
    MBoxInfoTrack (int id, const juce::String& name);

    TrackType getType() const override  { return TrackType::Info; }
    std::unique_ptr<MBoxTrack> clone() const override;

    // Adds a group start (ignored when already present). Keeps the list sorted.
    void addInfoClick (const Bar& position);
    bool removeInfoClick (const Bar& position);
    const std::vector<Bar>& getInfoClicks() const noexcept  { return m_infoClicks; }

private:
    friend class MBoxSong;

    std::vector<Bar> m_infoClicks;
};

//==============================================================================
// A MIDI message at a position. Only short messages (channel messages, 1 to 3 bytes) are
// supported: no sysex or meta events.
//==============================================================================
struct MBoxMidiEvent
{
    Bar m_position;
    juce::MidiMessage m_message;
};

//==============================================================================
// MIDI messages (notes, controllers, program changes, pitch bend) sent to an external MIDI
// output at their positions. The channel is in each message. Events are kept sorted by
// position; events at the same position keep the order they were added in.
//
// While playing, the notes still held are released when the transport stops, pauses or
// jumps; a start or a jump first sends the last program, controller and pitch bend of each
// channel before the position, so the device is in the state the song expects there.
//==============================================================================
class MBoxMidiTrack final : public MBoxTrack
{
public:
    MBoxMidiTrack (int id, const juce::String& name);

    TrackType getType() const override  { return TrackType::Midi; }
    std::unique_ptr<MBoxTrack> clone() const override;

    // The name of the MIDI output device (as juce::MidiOutput lists it). Empty: the first
    // MIDI output found.
    void setMidiOutput (const juce::String& deviceName)  { m_midiOutput = deviceName; }
    juce::String getMidiOutput() const                   { return m_midiOutput; }

    // Fails for a message that isn't a short channel message
    juce::Result addEvent (const Bar& position, const juce::MidiMessage& message);
    // Replaces the event at an index. At the same position it keeps its place among the
    // events there; at another one it goes after them. Fails for an unsupported message or
    // an index out of range.
    juce::Result replaceEvent (int index, const Bar& position, const juce::MidiMessage& message);
    bool removeEvent (int index);
    // Removes the events at a position; returns how many
    int removeEventsAt (const Bar& position);
    void clearEvents() noexcept  { m_events.clear(); }
    const std::vector<MBoxMidiEvent>& getEvents() const noexcept  { return m_events; }

    // Whether a message can be stored in a MIDI track
    static bool isSupported (const juce::MidiMessage& message);

private:
    friend class MBoxSong;

    juce::String m_midiOutput;
    std::vector<MBoxMidiEvent> m_events;
};

//==============================================================================
// A DMX cue: one channel of one universe goes from m_startValue at m_start to m_endValue at
// m_end along a curve, then holds m_endValue until the next cue of that channel starts.
// Step holds m_startValue until m_end, then jumps. A cue with m_end == m_start sets
// m_endValue at once. Universes and channels are 1-based.
//==============================================================================
struct MBoxDmxCue
{
    enum class Curve { Step, Linear, Smooth };

    Bar m_start;
    Bar m_end;
    int m_universe { 1 };       // 1..maxDmxUniverses
    int m_channel { 1 };        // 1..dmxChannelsPerUniverse
    std::uint8_t m_startValue { 0 };
    std::uint8_t m_endValue { 0 };
    Curve m_curve { Curve::Linear };

    bool isValid() const noexcept;
};

const char* toString (MBoxDmxCue::Curve curve);
bool fromString (const std::string& text, MBoxDmxCue::Curve& result);

//==============================================================================
// Lighting cues on the song's timeline. The engine evaluates every channel at the current
// position dmxRefreshRate times per second: each channel takes the value of its latest cue
// started at or before the position (0 before its first cue). When tracks drive the same
// channel, the highest value wins (HTP). Cues are kept sorted by start; for two cues of a
// channel starting together, the one added later wins.
//==============================================================================
class MBoxDMXTrack final : public MBoxTrack
{
public:
    MBoxDMXTrack (int id, const juce::String& name);

    TrackType getType() const override  { return TrackType::Dmx; }
    std::unique_ptr<MBoxTrack> clone() const override;

    // Fails for an invalid universe, channel, or an end before the start
    juce::Result addCue (const MBoxDmxCue& cue);
    // Replaces the cue at an index. With the same start it keeps its place among the cues
    // starting there; with another one it goes after them. Fails for an invalid cue or an
    // index out of range.
    juce::Result replaceCue (int index, const MBoxDmxCue& cue);
    bool removeCue (int index);
    // Removes the cues of a channel starting at a position; returns how many
    int removeCuesAt (const Bar& start, int universe, int channel);
    void clearCues() noexcept  { m_cues.clear(); }
    const std::vector<MBoxDmxCue>& getCues() const noexcept  { return m_cues; }

private:
    friend class MBoxSong;

    std::vector<MBoxDmxCue> m_cues;
};
