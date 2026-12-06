#include "MBoxPlaylist.h"

#include <algorithm>

//==============================================================================
// Name validation
//==============================================================================
juce::Result validateItemName (const juce::String& name)
{
    if (name.isEmpty())
        return juce::Result::fail ("A name can't be empty");

    if (name.length() > 64)
        return juce::Result::fail ("A name can have at most 64 characters");

    if (name != name.trim())
        return juce::Result::fail ("A name can't start or end with a space");

    if (name.endsWithChar ('.'))
        return juce::Result::fail ("A name can't end with a dot");

    if (name.containsAnyOf ("<>:\"/\\|?*"))
        return juce::Result::fail ("A name can't contain any of < > : \" / \\ | ? *");

    for (auto character : name)
        if (character < 32)
            return juce::Result::fail ("A name can't contain control characters");

    static const juce::StringArray reservedNames { "CON", "PRN", "AUX", "NUL",
                                                   "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
                                                   "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9" };

    if (reservedNames.contains (name.upToFirstOccurrenceOf (".", false, false), true))
        return juce::Result::fail ("\"" + name + "\" is a reserved name on Windows");

    return juce::Result::ok();
}

//==============================================================================
// MBoxPlaylist
//==============================================================================
MBoxPlaylist::MBoxPlaylist (const juce::String& name)
    : m_name (name)
{
}

MBoxPlaylist::MBoxPlaylist (const MBoxPlaylist& other)
    : m_name (other.m_name), m_players (other.m_players), m_nextPlayerId (other.m_nextPlayerId)
{
    for (const auto& song : other.m_songs)
        m_songs.push_back (std::make_unique<MBoxSong> (*song));
}

juce::String MBoxPlaylist::getName() const  { return m_name; }

juce::Result MBoxPlaylist::rename (const juce::String& newName)
{
    const auto result = validateItemName (newName);

    if (result.wasOk())
        m_name = newName;

    return result;
}

juce::Result MBoxPlaylist::addSong (const juce::String& songName)
{
    return addSong (std::make_unique<MBoxSong> (songName));
}

juce::Result MBoxPlaylist::addSong (std::unique_ptr<MBoxSong> song)
{
    const auto result = validateItemName (song->getName());

    if (result.failed())
        return result;

    if (getSongIndex (song->getName()) >= 0)
        return juce::Result::fail ("Playlist " + m_name + " already has a song named " + song->getName());

    m_songs.push_back (std::move (song));
    normalisePlayers();
    return juce::Result::ok();
}

juce::Result MBoxPlaylist::removeSong (const juce::String& songName)
{
    const auto index = getSongIndex (songName);

    if (index < 0)
        return juce::Result::fail ("No song " + songName + " in playlist " + m_name);

    m_songs.erase (m_songs.begin() + index);
    return juce::Result::ok();
}

juce::Result MBoxPlaylist::renameSong (const juce::String& songName, const juce::String& newName)
{
    auto* song = getSongInstance (songName);

    if (song == nullptr)
        return juce::Result::fail ("No song " + songName + " in playlist " + m_name);

    const auto result = validateItemName (newName);

    if (result.failed())
        return result;

    // Changing only the case of the name is allowed
    const auto existing = getSongIndex (newName);

    if (existing >= 0 && m_songs[(size_t) existing].get() != song)
        return juce::Result::fail ("Playlist " + m_name + " already has a song named " + newName);

    song->m_name = newName;
    return juce::Result::ok();
}

juce::Result MBoxPlaylist::moveSong (const juce::String& songName, int to)
{
    const auto from = getSongIndex (songName);

    if (from < 0)
        return juce::Result::fail ("No song " + songName + " in playlist " + m_name);

    if (to < 0 || to >= (int) m_songs.size())
        return juce::Result::fail ("Position " + juce::String (to) + " is outside the playlist");

    auto song = std::move (m_songs[(size_t) from]);
    m_songs.erase (m_songs.begin() + from);
    m_songs.insert (m_songs.begin() + to, std::move (song));
    return juce::Result::ok();
}

MBoxSong* MBoxPlaylist::getSongInstance (const juce::String& songName) const
{
    const auto index = getSongIndex (songName);
    return index >= 0 ? m_songs[(size_t) index].get() : nullptr;
}

int MBoxPlaylist::getSongIndex (const juce::String& songName) const
{
    for (size_t i = 0; i < m_songs.size(); ++i)
        if (m_songs[i]->getName().equalsIgnoreCase (songName))
            return (int) i;

    return -1;
}

juce::StringArray MBoxPlaylist::getSongNames() const
{
    juce::StringArray names;

    for (const auto& song : m_songs)
        names.add (song->getName());

    return names;
}

//==============================================================================
// Players
//==============================================================================
const MBoxPlaylistTrack* MBoxPlaylist::getPlayer (int playerId) const
{
    return const_cast<MBoxPlaylist*> (this)->findPlayer (playerId);
}

MBoxPlaylistTrack* MBoxPlaylist::findPlayer (int playerId)
{
    for (auto& player : m_players)
        if (player.m_id == playerId)
            return &player;

    return nullptr;
}

MBoxPhysicalTrack* MBoxPlaylist::getPlayerTrack (const MBoxSong& song, int playerId)
{
    for (const auto& track : song.getTracks())
        if (auto* physical = dynamic_cast<MBoxPhysicalTrack*> (track.get()); physical != nullptr && physical->getPlayerId() == playerId)
            return physical;

    return nullptr;
}

void MBoxPlaylist::syncPlayerTracks (const MBoxPlaylistTrack& player)
{
    for (const auto& song : m_songs)
    {
        if (auto* track = getPlayerTrack (*song, player.m_id))
        {
            track->setName (player.m_name);
            track->setPhysicalInput (player.m_physicalInput);
            track->setDIOutput (player.m_DIOutput);
            track->setMonitored (player.m_monitored);
            track->setAlignmentGroup (player.m_alignmentGroup);
            track->setInstrumentType (player.m_instrumentType);
        }
    }
}

juce::Result MBoxPlaylist::canAddTrackEverywhere (const juce::String& name, const MBoxSong* except) const
{
    if (name.trim().isEmpty())
        return juce::Result::fail ("A track needs a name");

    for (const auto& song : m_songs)
    {
        if (song.get() == except)
            continue;

        if (song->findTrack (name) != nullptr)
            return juce::Result::fail ("Song " + song->getName() + " already has a track named " + name);

        if ((int) song->getTracks().size() >= maxNumberOfTrackPerSong)
            return juce::Result::fail ("Song " + song->getName() + " already has " + juce::String (maxNumberOfTrackPerSong) + " tracks");
    }

    return juce::Result::ok();
}

juce::Result MBoxPlaylist::addPlayer (const MBoxPlaylistTrack& settings, int* newPlayerId)
{
    if (auto result = canAddTrackEverywhere (settings.m_name, nullptr); result.failed())
        return result;

    auto player = settings;
    player.m_id = m_nextPlayerId++;
    player.m_physicalInput = juce::jmax (0, player.m_physicalInput);
    player.m_DIOutput = juce::jmax (-1, player.m_DIOutput);
    player.m_alignmentGroup = juce::jlimit (0, maxAlignmentGroups, player.m_alignmentGroup);

    for (const auto& song : m_songs)
    {
        auto track = std::make_unique<MBoxPhysicalTrack> (0, player.m_name);
        track->setPlayerId (player.m_id);
        const auto added = song->addTrack (std::move (track));
        jassertquiet (added.wasOk());  // checked above
    }

    m_players.push_back (player);
    syncPlayerTracks (player);

    if (newPlayerId != nullptr)
        *newPlayerId = player.m_id;

    return juce::Result::ok();
}

juce::Result MBoxPlaylist::removePlayer (int playerId)
{
    auto it = std::find_if (m_players.begin(), m_players.end(), [&] (const auto& player) { return player.m_id == playerId; });

    if (it == m_players.end())
        return juce::Result::fail ("No player " + juce::String (playerId) + " in playlist " + m_name);

    for (const auto& song : m_songs)
        if (auto* track = getPlayerTrack (*song, playerId))
            song->removeTrack (track->getId());

    m_players.erase (it);
    return juce::Result::ok();
}

juce::Result MBoxPlaylist::renamePlayer (int playerId, const juce::String& name)
{
    auto* player = findPlayer (playerId);

    if (player == nullptr)
        return juce::Result::fail ("No player " + juce::String (playerId) + " in playlist " + m_name);

    if (name.trim().isEmpty())
        return juce::Result::fail ("A track needs a name");

    // Changing only the case of the name is allowed
    for (const auto& song : m_songs)
        if (auto* other = song->findTrack (name); other != nullptr && other != getPlayerTrack (*song, playerId))
            return juce::Result::fail ("Song " + song->getName() + " already has a track named " + name);

    player->m_name = name;
    syncPlayerTracks (*player);
    return juce::Result::ok();
}

juce::Result MBoxPlaylist::setPlayerInput (int playerId, int input)
{
    auto* player = findPlayer (playerId);

    if (player == nullptr)
        return juce::Result::fail ("No player " + juce::String (playerId) + " in playlist " + m_name);

    player->m_physicalInput = juce::jmax (0, input);
    syncPlayerTracks (*player);
    return juce::Result::ok();
}

juce::Result MBoxPlaylist::setPlayerDIOutput (int playerId, int output)
{
    auto* player = findPlayer (playerId);

    if (player == nullptr)
        return juce::Result::fail ("No player " + juce::String (playerId) + " in playlist " + m_name);

    player->m_DIOutput = juce::jmax (-1, output);
    syncPlayerTracks (*player);
    return juce::Result::ok();
}

juce::Result MBoxPlaylist::setPlayerMonitored (int playerId, bool monitored)
{
    auto* player = findPlayer (playerId);

    if (player == nullptr)
        return juce::Result::fail ("No player " + juce::String (playerId) + " in playlist " + m_name);

    player->m_monitored = monitored;
    syncPlayerTracks (*player);
    return juce::Result::ok();
}

juce::Result MBoxPlaylist::setPlayerAlignmentGroup (int playerId, int group)
{
    auto* player = findPlayer (playerId);

    if (player == nullptr)
        return juce::Result::fail ("No player " + juce::String (playerId) + " in playlist " + m_name);

    if (group < 0 || group > maxAlignmentGroups)
        return juce::Result::fail ("Invalid alignment group " + juce::String (group) + " (0 to " + juce::String (maxAlignmentGroups) + ")");

    player->m_alignmentGroup = group;
    syncPlayerTracks (*player);
    return juce::Result::ok();
}

juce::Result MBoxPlaylist::setPlayerInstrument (int playerId, MBoxInstrumentType type)
{
    auto* player = findPlayer (playerId);

    if (player == nullptr)
        return juce::Result::fail ("No player " + juce::String (playerId) + " in playlist " + m_name);

    player->m_instrumentType = type;
    syncPlayerTracks (*player);
    return juce::Result::ok();
}

//==============================================================================
juce::Result MBoxPlaylist::applySongEdit (MBoxSong& song, bool& playersChanged, bool removeMissing)
{
    playersChanged = false;
    juce::StringArray problems;

    // Players the song no longer has
    std::vector<int> removed;

    for (const auto& player : m_players)
        if (removeMissing && getPlayerTrack (song, player.m_id) == nullptr)
            removed.push_back (player.m_id);

    for (const auto playerId : removed)
    {
        removePlayer (playerId);
        playersChanged = true;
    }

    // Settings changed on the tracks of its players, and physical tracks without a player
    std::vector<int> newTracks;

    for (const auto& track : song.getTracks())
    {
        auto* physical = dynamic_cast<MBoxPhysicalTrack*> (track.get());

        if (physical == nullptr)
            continue;

        auto* player = findPlayer (physical->getPlayerId());

        if (player == nullptr)
        {
            newTracks.push_back (physical->getId());
            continue;
        }

        if (physical->getName() != player->m_name)
        {
            if (auto result = renamePlayer (player->m_id, physical->getName()); result.failed())
            {
                problems.add (result.getErrorMessage());
                physical->setName (player->m_name);
            }
        }

        player->m_physicalInput = physical->getPhysicalInput();
        player->m_DIOutput = physical->getDIOutput();
        player->m_monitored = physical->isMonitored();
        player->m_alignmentGroup = physical->getAlignmentGroup();
        player->m_instrumentType = physical->getInstrumentType();
        syncPlayerTracks (*player);
    }

    for (const auto trackId : newTracks)
    {
        auto* physical = dynamic_cast<MBoxPhysicalTrack*> (song.getTrack (trackId));

        if (auto result = canAddTrackEverywhere (physical->getName(), &song); result.failed())
        {
            problems.add (physical->getName() + " can't be added to every song: " + result.getErrorMessage());
            song.removeTrack (trackId);
            continue;
        }

        MBoxPlaylistTrack player;
        player.m_id = m_nextPlayerId++;
        player.m_name = physical->getName();
        player.m_physicalInput = physical->getPhysicalInput();
        player.m_DIOutput = physical->getDIOutput();
        player.m_monitored = physical->isMonitored();
        player.m_alignmentGroup = physical->getAlignmentGroup();
        player.m_instrumentType = physical->getInstrumentType();
        physical->setPlayerId (player.m_id);

        for (const auto& other : m_songs)
        {
            if (other.get() == &song)
                continue;

            auto track = std::make_unique<MBoxPhysicalTrack> (0, player.m_name);
            track->setPlayerId (player.m_id);
            other->addTrack (std::move (track));
        }

        m_players.push_back (player);
        syncPlayerTracks (player);
        playersChanged = true;
    }

    return problems.isEmpty() ? juce::Result::ok() : juce::Result::fail (problems.joinIntoString ("\n"));
}

//==============================================================================
void MBoxPlaylist::normalisePlayers()
{
    // The physical tracks of every song, grouped by name; the existing players come first
    struct Group
    {
        juce::String m_name;
        const MBoxPlaylistTrack* m_existing { nullptr };
        std::vector<MBoxPhysicalTrack*> m_tracks;  // in song order
    };

    std::vector<Group> groups;

    for (const auto& player : m_players)
        groups.push_back ({ player.m_name, &player, {} });

    for (const auto& song : m_songs)
    {
        for (const auto& track : song->getTracks())
        {
            auto* physical = dynamic_cast<MBoxPhysicalTrack*> (track.get());

            if (physical == nullptr)
                continue;

            auto group = std::find_if (groups.begin(), groups.end(),
                                       [&] (const Group& g) { return g.m_name.equalsIgnoreCase (physical->getName()); });

            if (group == groups.end())
            {
                groups.push_back ({ physical->getName(), nullptr, {} });
                group = std::prev (groups.end());
            }

            group->m_tracks.push_back (physical);
        }
    }

    // The value most tracks have, the earliest one on a tie
    auto mostCommon = [this] (const Group& group, auto getter, const char* what)
    {
        std::vector<std::pair<decltype (getter (group.m_tracks.front())), int>> counts;

        for (auto* track : group.m_tracks)
        {
            const auto value = getter (track);
            auto it = std::find_if (counts.begin(), counts.end(), [&] (const auto& c) { return c.first == value; });

            if (it == counts.end())
                counts.push_back ({ value, 1 });
            else
                ++it->second;
        }

        auto best = counts.begin();

        for (auto it = counts.begin(); it != counts.end(); ++it)
            if (it->second > best->second)
                best = it;

        if (counts.size() > 1)
            juce::Logger::writeToLog ("MBoxPlaylist: " + m_name + ": the songs' " + group.m_name + " tracks had different "
                                      + what + "s; the one most songs have is used for all of them");

        return best->first;
    };

    std::vector<MBoxPlaylistTrack> players;

    for (const auto& group : groups)
    {
        MBoxPlaylistTrack player;

        if (group.m_existing != nullptr)
            player = *group.m_existing;
        else
        {
            player.m_id = m_nextPlayerId++;
            player.m_name = group.m_name;
        }

        if (! group.m_tracks.empty())
        {
            player.m_physicalInput = mostCommon (group, [] (MBoxPhysicalTrack* t) { return t->getPhysicalInput(); }, "input");
            player.m_DIOutput = mostCommon (group, [] (MBoxPhysicalTrack* t) { return t->getDIOutput(); }, "DI output");
            player.m_monitored = mostCommon (group, [] (MBoxPhysicalTrack* t) { return t->isMonitored(); }, "monitoring");
            player.m_alignmentGroup = mostCommon (group, [] (MBoxPhysicalTrack* t) { return t->getAlignmentGroup(); }, "alignment group");
            player.m_instrumentType = mostCommon (group, [] (MBoxPhysicalTrack* t) { return t->getInstrumentType(); }, "instrument");
        }

        players.push_back (player);
    }

    m_players = std::move (players);

    // Every song gets a track for each player, with its settings
    for (const auto& song : m_songs)
    {
        for (const auto& player : m_players)
        {
            auto* track = dynamic_cast<MBoxPhysicalTrack*> (song->findTrack (player.m_name));

            if (track == nullptr)
            {
                // Another kind of track has the player's name: it gives the name up
                if (auto* other = song->findTrack (player.m_name))
                {
                    const auto newName = song->makeUniqueTrackName (player.m_name);
                    juce::Logger::writeToLog ("MBoxPlaylist: " + m_name + ", song " + song->getName() + ": track " + other->getName()
                                              + " renamed to " + newName + " (" + player.m_name + " is a player of the playlist)");
                    other->setName (newName);
                }

                auto newTrack = std::make_unique<MBoxPhysicalTrack> (0, player.m_name);
                track = newTrack.get();

                if (auto result = song->addTrack (std::move (newTrack)); result.failed())
                {
                    juce::Logger::writeToLog ("MBoxPlaylist: " + m_name + ", song " + song->getName() + ": no room for player "
                                              + player.m_name + ": " + result.getErrorMessage());
                    continue;
                }
            }

            track->setPlayerId (player.m_id);
        }
    }

    for (const auto& player : m_players)
        syncPlayerTracks (player);
}
