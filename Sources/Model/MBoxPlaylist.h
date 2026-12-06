#pragma once

#include "MBoxSong.h"

//==============================================================================
// Checks that a playlist or song name can be used as a folder name on Windows, macOS and
// Linux: not empty, at most 64 characters, none of < > : " / \ | ? * or control characters,
// no leading or trailing space, no trailing dot, and not a reserved Windows device name.
//==============================================================================
juce::Result validateItemName (const juce::String& name);

//==============================================================================
// A player of a playlist: a live input (a musician's instrument) that every song of the
// playlist plays through a physical track. Its name, where it's plugged in, where its DI goes,
// its input monitoring and its instrument are set once for the whole playlist; each song only
// chooses the bank slots it switches through and its inserts. Channel numbers are 0-based; a
// DI output of -1 means none.
//==============================================================================
struct MBoxPlaylistTrack
{
    int m_id { 0 };  // unique within the playlist, never reused while it's loaded
    juce::String m_name;
    int m_physicalInput { 0 };
    int m_DIOutput { -1 };
    bool m_monitored { false };
    MBoxInstrumentType m_instrumentType { MBoxInstrumentType::Unknown };
    // Alignment group (0 = none, 1 to maxAlignmentGroups): the live inputs of one group stay
    // sample-aligned with each other on every bus whatever their plugins (two microphones on
    // one source, a DI and a microphone): each member's path is padded to the group's longest
    // slot chain plus inserts (see padPlaylistPlayer). Members get that extra latency.
    int m_alignmentGroup { 0 };
};

//==============================================================================
// An ordered list of songs. Song names are unique within a playlist, ignoring case (macOS and
// Windows file systems ignore case, and each song is stored in a folder named after it).
//
// It also owns the players (MBoxPlaylistTrack). Invariant, kept by the methods: every song has
// exactly one physical track per player (its m_playerId), with the player's name, input, DI
// output, monitoring and instrument, and no other physical track. Players aren't stored on
// their own: loading rebuilds them from the songs' physical tracks (see addSong). The same goes
// for their alignment group.
//==============================================================================
class MBoxPlaylist
{
public:
    explicit MBoxPlaylist (const juce::String& name);

    // Deep copy, used for the loader snapshot
    MBoxPlaylist (const MBoxPlaylist& other);
    MBoxPlaylist& operator= (const MBoxPlaylist&) = delete;

    juce::String getName() const;

    // Renames the playlist itself. Uniqueness among playlists is checked by MBoxCoreAudio.
    juce::Result rename (const juce::String& newName);

    // Adds a new song at the end, empty but for the players' tracks
    juce::Result addSong (const juce::String& songName);
    // Adds an existing song (used when loading from storage). Its physical tracks join the
    // players with the same name (ignoring case), the others become new players of every song,
    // and it gets a track for each player it lacks. When songs disagree on a player's input,
    // DI output, monitoring or instrument, the value most songs have wins (the earliest song
    // on a tie): that's how files written before players existed are brought together.
    juce::Result addSong (std::unique_ptr<MBoxSong> song);
    juce::Result removeSong (const juce::String& songName);
    juce::Result renameSong (const juce::String& songName, const juce::String& newName);
    // Moves a song to a 0-based position in the list
    juce::Result moveSong (const juce::String& songName, int to);

    MBoxSong* getSongInstance (const juce::String& songName) const;
    int getSongIndex (const juce::String& songName) const;
    juce::StringArray getSongNames() const;
    const std::vector<std::unique_ptr<MBoxSong>>& getSongs() const noexcept  { return m_songs; }

    //==========================================================================
    // Players

    const std::vector<MBoxPlaylistTrack>& getPlayers() const noexcept  { return m_players; }
    const MBoxPlaylistTrack* getPlayer (int playerId) const;
    // The physical track playing a player in a song, nullptr if none
    static MBoxPhysicalTrack* getPlayerTrack (const MBoxSong& song, int playerId);

    // Adds a player (settings.m_id is ignored; the new id is returned through newPlayerId) and
    // its physical track at the end of every song. Fails, changing nothing, for an empty name,
    // a name a track of any song already has, or a song that has no room for another track.
    juce::Result addPlayer (const MBoxPlaylistTrack& settings, int* newPlayerId = nullptr);
    // Removes a player and its track from every song
    juce::Result removePlayer (int playerId);
    // Fails, changing nothing, for an empty name or one another track of any song has
    juce::Result renamePlayer (int playerId, const juce::String& name);
    juce::Result setPlayerInput (int playerId, int input);      // 0-based
    juce::Result setPlayerDIOutput (int playerId, int output);  // 0-based, -1 for none
    juce::Result setPlayerMonitored (int playerId, bool monitored);
    juce::Result setPlayerInstrument (int playerId, MBoxInstrumentType type);
    juce::Result setPlayerAlignmentGroup (int playerId, int group);  // 0 (none) to maxAlignmentGroups

    // After one of its songs was edited directly (MBoxCoreAudio::songChanged): an edit of a
    // physical track applies to the whole playlist. A physical track without a player becomes
    // a new player of every song; a player the song no longer has is removed from every song;
    // a changed name, input, DI output, monitoring or instrument goes to the player and every
    // song. What can't be applied (a name another song's track has, a song with no room for
    // another track) is undone in the edited song, and the result fails saying so; the rest
    // still applies. playersChanged tells whether players were added or removed. Without
    // removeMissing, a player the song lacks stays (a check before a load, where a song may
    // have had no room for a player's track: that mustn't remove the player everywhere).
    juce::Result applySongEdit (MBoxSong& song, bool& playersChanged, bool removeMissing = true);

private:
    // Rebuilds the players from the songs' physical tracks and brings every song in line
    void normalisePlayers();
    MBoxPlaylistTrack* findPlayer (int playerId);
    // Whether a track named so can be added to every song but except
    juce::Result canAddTrackEverywhere (const juce::String& name, const MBoxSong* except) const;
    // Sets the player's fields on its track in every song
    void syncPlayerTracks (const MBoxPlaylistTrack& player);

    juce::String m_name;
    std::vector<std::unique_ptr<MBoxSong>> m_songs;
    std::vector<MBoxPlaylistTrack> m_players;
    int m_nextPlayerId { 1 };
};
