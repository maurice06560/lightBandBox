#include "MBoxSongPlayer.h"
#include "../Plugins/MBoxPluginHost.h"

#include <algorithm>
#include <cmath>
#include <map>

//==============================================================================
// MBoxMixState
//==============================================================================
void MBoxMixState::setFrom (const MBoxTrackMix& trackMix) noexcept
{
    m_gain = volumeDbToGain (trackMix.m_volume);
    m_balance = (float) trackMix.m_balance;
    m_mute = trackMix.m_mute;
    m_solo = trackMix.m_solo;
}

//==============================================================================
// MBoxSongPlayer
//==============================================================================
std::optional<MBoxSlotRef> MBoxSongPlayer::Track::getSlotAt (std::int64_t frame) const noexcept
{
    if (m_slotChanges.empty())
        return std::nullopt;

    auto it = std::upper_bound (m_slotChanges.begin(), m_slotChanges.end(), frame,
                                [] (std::int64_t value, const auto& change) { return value < change.first; });
    return it == m_slotChanges.begin() ? it->second : std::prev (it)->second;
}

std::uint8_t MBoxSongPlayer::Track::DmxCue::getValueAt (std::int64_t frame) const noexcept
{
    if (frame >= m_endFrame)
        return m_endValue;

    const auto t = (double) (frame - m_startFrame) / (double) (m_endFrame - m_startFrame);

    switch (m_curve)
    {
        case MBoxDmxCue::Curve::Step:
            return m_startValue;

        case MBoxDmxCue::Curve::Smooth:
        {
            const auto eased = t * t * (3.0 - 2.0 * t);
            return (std::uint8_t) std::lround (m_startValue + (m_endValue - m_startValue) * eased);
        }

        case MBoxDmxCue::Curve::Linear:
            break;
    }

    return (std::uint8_t) std::lround (m_startValue + (m_endValue - m_startValue) * t);
}

MBoxSongPlayer::Track* MBoxSongPlayer::findTrack (int trackId) noexcept
{
    for (auto& track : m_tracks)
        if (track.m_trackId == trackId)
            return &track;

    return nullptr;
}

//==============================================================================
// Building
//==============================================================================
namespace
{
    // Creates a chain on the message thread, from whichever thread the build runs on
    std::unique_ptr<MBoxEffectChain> createChain (const MBoxPlayerBuildContext& context, const std::vector<MBoxEffect>& effects,
                                                  int numChannels, juce::String& error)
    {
        if (effects.empty())
            return std::make_unique<MBoxEffectChain> (numChannels);

        if (context.m_pluginHost == nullptr)
        {
            error = "No plugin host to create " + effects.front().m_name;
            return nullptr;
        }

        if (juce::MessageManager::getInstance()->isThisTheMessageThread())
            return context.m_pluginHost->createChain (effects, numChannels, context.m_sampleRate, context.m_maxBlockSize, error);

        return context.m_pluginHost->createChainFromLoaderThread (effects, numChannels, context.m_sampleRate,
                                                                  context.m_maxBlockSize, error, context.m_shouldCancel);
    }

    bool isCancelled (const MBoxPlayerBuildContext& context)
    {
        return context.m_shouldCancel && context.m_shouldCancel();
    }

    // The metronome: a count-in of countInBeats beat-units before the left locator (at the
    // tempo and signature there) unless the metronome is Off, then every beat-unit up to the
    // right locator when it's On. Beat 1 of each bar and the first count-in click are accented.
    void buildMetronome (const MBoxSong& song, MBoxSongPlayer& player)
    {
        const auto& timeline = player.m_timeline;
        const auto leftTicks = timeline.barToTicks (song.getLeftLocator());
        const auto beatLength = timeline.getBeatUnitLengthInFrames (leftTicks);
        player.m_countInFrames = (std::int64_t) std::llround (countInBeats * beatLength);
        player.m_metronomeState = song.getMetronomeState();

        for (int beat = countInBeats; beat >= 1; --beat)
            player.m_countInClicks.push_back ({ player.m_leftFrame - (std::int64_t) std::llround (beat * beatLength),
                                                beat == countInBeats });

        timeline.forEachBeatUnit (leftTicks, timeline.barToTicks (song.getRightLocator()),
                                  [&] (const MBoxTimeline::BeatUnit& beat)
                                  {
                                      player.m_metronomeClicks.push_back ({ timeline.ticksToFrames (beat.ticks), beat.beatInBar == 1 });
                                  });
    }

    // Info clicks: each entry starts a group of "numerator" clicks one beat-unit apart, using
    // the signature at the group's start. Clicks outside the locators are dropped.
    std::vector<MBoxClickEvent> buildInfoClicks (const MBoxInfoTrack& info, const MBoxSongPlayer& player)
    {
        std::vector<MBoxClickEvent> clicks;
        const auto& timeline = player.m_timeline;

        for (const auto& start : info.getInfoClicks())
        {
            const auto signature = timeline.getSignatureAtBar (start.m_bar);
            const auto startTicks = timeline.barToTicks (start);

            for (int beat = 0; beat < signature.m_numerator; ++beat)
            {
                const auto frame = timeline.ticksToFrames (startTicks + (std::int64_t) beat * signature.ticksPerBeatUnit());

                if (frame >= player.m_leftFrame && frame < player.m_rightFrame)
                    clicks.push_back ({ frame, beat == 0 });
            }
        }

        std::sort (clicks.begin(), clicks.end());
        return clicks;
    }

    // MIDI events in frames, in the track's order (sorted by position, stable)
    void buildMidiEvents (const MBoxMidiTrack& midi, const MBoxPlayerBuildContext& context, MBoxSongPlayer::Track& track,
                          const MBoxSongPlayer& player)
    {
        track.m_midiPort = context.m_midiPortIndex ? context.m_midiPortIndex (midi.getMidiOutput()) : 0;

        for (const auto& event : midi.getEvents())
        {
            MBoxSongPlayer::Track::MidiEvent runtime { player.m_timeline.barToFrames (event.m_position), {}, event.m_message.getRawDataSize() };
            std::copy (event.m_message.getRawData(), event.m_message.getRawData() + runtime.m_size, runtime.m_bytes.begin());
            track.m_midiEvents.push_back (runtime);
        }

        std::stable_sort (track.m_midiEvents.begin(), track.m_midiEvents.end(),
                          [] (const auto& a, const auto& b) { return a.m_frame < b.m_frame; });

        // The chase checkpoints: the state before events 0, interval, 2 * interval...
        constexpr auto interval = (size_t) MBoxSongPlayer::Track::midiCheckpointInterval;
        const auto& events = track.m_midiEvents;
        MBoxMidiChaseState state;
        track.m_midiCheckpoints.reserve (events.size() / interval + 1);

        for (size_t i = 0; i <= events.size(); ++i)
        {
            if (i % interval == 0)
                track.m_midiCheckpoints.push_back (state);

            if (i < events.size())
                state.apply (events[i].m_bytes.data(), events[i].m_size);
        }
    }

    // DMX cues in frames, grouped by channel, each channel's sorted by start (stable, so a later
    // cue starting together with an earlier one comes after it and wins)
    void buildDmxChannels (const MBoxDMXTrack& dmx, MBoxSongPlayer::Track& track, MBoxSongPlayer& player)
    {
        std::map<int, std::vector<MBoxSongPlayer::Track::DmxCue>> channels;

        for (const auto& cue : dmx.getCues())
        {
            const auto slot = (cue.m_universe - 1) * dmxChannelsPerUniverse + cue.m_channel - 1;
            channels[slot].push_back ({ player.m_timeline.barToFrames (cue.m_start), player.m_timeline.barToFrames (cue.m_end),
                                        cue.m_startValue, cue.m_endValue, cue.m_curve });
            player.m_dmxUniverses = juce::jmax (player.m_dmxUniverses, cue.m_universe);
        }

        for (auto& [slot, cues] : channels)
        {
            std::stable_sort (cues.begin(), cues.end(), [] (const auto& a, const auto& b) { return a.m_startFrame < b.m_startFrame; });
            track.m_dmxChannels.push_back ({ slot, std::move (cues) });
        }
    }

    // Whether a running chain built from one effect list can stand for another: the same
    // plugins in the same order, with the same bypass. The states don't count: the running
    // plugins hold the current ones (the model gets them before a build).
    bool samePlugins (const std::vector<MBoxEffect>& a, const std::vector<MBoxEffect>& b)
    {
        return std::equal (a.begin(), a.end(), b.begin(), b.end(), [] (const MBoxEffect& x, const MBoxEffect& y)
        {
            return x.m_name == y.m_name && x.m_format == y.m_format && x.m_manufacturer == y.m_manufacturer
                && x.m_identifier == y.m_identifier && x.m_uniqueId == y.m_uniqueId && x.m_version == y.m_version
                && x.m_bypassed == y.m_bypassed;
        });
    }

    // How buildSong gets its chains and strips
    struct SongBuild
    {
        SongBuild (const MBoxPlaylist& playlist, std::map<int, std::shared_ptr<MBoxPlayerStrip>>& strips, bool reusing)
            : m_playlist (playlist), m_strips (strips), m_reusing (reusing)
        {
        }

        const MBoxPlaylist& m_playlist;
        std::map<int, std::shared_ptr<MBoxPlayerStrip>>& m_strips;
        const bool m_reusing;                          // a rebuild on top of a running player
        const MBoxSongPlayer* m_previous { nullptr };  // a rebuild: the running song, to reuse from
        std::vector<MBoxEffectChain*> m_newInserts;    // created by this build, still to prepare
        std::vector<MBoxPlayerStrip*> m_newStrips;     // a rebuild: created by it, still to prepare

        // A rebuild: slot chains for running strips, added to them once prepared and warmed up
        struct NewSlotChain
        {
            MBoxPlayerStrip* m_strip;
            MBoxSlotRef m_slot;
            std::unique_ptr<MBoxEffectChain> m_chain;
        };

        std::vector<NewSlotChain> m_newSlotChains;

        bool isNewStrip (const MBoxPlayerStrip* strip) const
        {
            return std::find (m_newStrips.begin(), m_newStrips.end(), strip) != m_newStrips.end();
        }

        bool hasNewSlotChain (const MBoxPlayerStrip* strip, const MBoxSlotRef& slot) const
        {
            return std::any_of (m_newSlotChains.begin(), m_newSlotChains.end(),
                                [&] (const auto& c) { return c.m_strip == strip && c.m_slot == slot; });
        }
    };

    // Builds one song's player. Without reuse it creates every chain, and adds strips and slot
    // chains as needed. With reuse (a rebuild) it reuses the inserts and mix states of the
    // tracks whose plugins are unchanged; a running strip lacking a slot gets a new chain in
    // m_newSlotChains (added once ready), and a new player gets a new strip. Returns nullptr
    // with an error on failure or cancellation.
    std::shared_ptr<MBoxSongPlayer> buildSong (const MBoxSong& song, const MBoxPlayerBuildContext& context,
                                               SongBuild& build, juce::String& error)
    {
        auto player = std::make_shared<MBoxSongPlayer>();
        player->m_name = song.getName();
        player->m_timeline = song.getTimeline();
        player->m_leftFrame = player->m_timeline.barToFrames (song.getLeftLocator());
        player->m_rightFrame = player->m_timeline.barToFrames (song.getRightLocator());
        player->m_endDelayFrames = player->m_timeline.secondsToFrames (song.getEndSongDelay());
        player->m_endSongAction = song.getEndSongAction();
        buildMetronome (song, *player);

        const auto reusing = build.m_reusing;

        for (const auto& modelTrack : song.getTracks())
        {
            if (isCancelled (context))
            {
                error = "Cancelled";
                return nullptr;
            }

            MBoxSongPlayer::Track track;
            track.m_trackId = modelTrack->getId();
            track.m_type = modelTrack->getType();
            const auto where = "Song " + song.getName() + ", track " + modelTrack->getName() + ": ";

            if (const auto* audio = dynamic_cast<const MBoxAudioTrack*> (modelTrack.get()))
            {
                track.m_startFrame = player->m_timeline.barToFrames (audio->getAudioStart());

                if (audio->getFilename() != juce::File())
                {
                    track.m_clip = context.m_clips.getOrLoad (audio->getFilename(), error, context.m_shouldCancel);

                    if (track.m_clip == nullptr)
                    {
                        error = where + error;
                        return nullptr;
                    }
                }
            }
            else if (const auto* physical = dynamic_cast<const MBoxPhysicalTrack*> (modelTrack.get()))
            {
                const auto* modelPlayer = build.m_playlist.getPlayer (physical->getPlayerId());

                if (modelPlayer == nullptr)
                {
                    error = where + "it plays no player of the playlist";
                    return nullptr;
                }

                auto found = build.m_strips.find (modelPlayer->m_id);

                if (found == build.m_strips.end())
                {
                    found = build.m_strips.emplace (modelPlayer->m_id, std::make_shared<MBoxPlayerStrip> (*modelPlayer)).first;

                    if (reusing)
                        build.m_newStrips.push_back (found->second.get());
                }

                track.m_strip = found->second.get();
                auto* liveInput = &track.m_strip->m_liveInput;

                for (const auto& [position, slot] : physical->getBankSlotChanges())
                {
                    track.m_slotChanges.push_back ({ player->m_timeline.barToFrames (position), slot });

                    if (liveInput->getSlotChain (slot) != nullptr || build.hasNewSlotChain (track.m_strip, slot))
                        continue;

                    auto chain = createChain (context, getBankSlot (context.m_banks, slot).m_effectChain, 1, error);

                    if (chain == nullptr)
                    {
                        error = where + error;
                        return nullptr;
                    }

                    // A running strip only gets it once it's ready
                    if (reusing && ! build.isNewStrip (track.m_strip))
                        build.m_newSlotChains.push_back ({ track.m_strip, slot, std::move (chain) });
                    else
                        liveInput->addSlotChain (slot, std::move (chain));
                }
            }
            else if (const auto* info = dynamic_cast<const MBoxInfoTrack*> (modelTrack.get()))
            {
                track.m_infoClicks = buildInfoClicks (*info, *player);
            }
            else if (const auto* midi = dynamic_cast<const MBoxMidiTrack*> (modelTrack.get()))
            {
                buildMidiEvents (*midi, context, track, *player);
            }
            else if (const auto* dmx = dynamic_cast<const MBoxDMXTrack*> (modelTrack.get()))
            {
                buildDmxChannels (*dmx, track, *player);
            }

            const auto numChannels = track.m_type == TrackType::Audio ? 2 : 1;
            const auto* previousTrack = build.m_previous != nullptr ? const_cast<MBoxSongPlayer*> (build.m_previous)->findTrack (track.m_trackId)
                                                                    : nullptr;

            // A track id can be reused after a track was removed: only the same track is reused from
            if (previousTrack != nullptr && (previousTrack->m_type != track.m_type || previousTrack->m_strip != track.m_strip))
                previousTrack = nullptr;

            for (int bus = 1; bus <= numberOfMixBus; ++bus)
            {
                const auto b = (size_t) bus - 1;
                const auto* trackMix = song.getTrackMix (bus, track.m_trackId);
                track.m_insertEffects[b] = trackMix != nullptr ? trackMix->m_inserts : std::vector<MBoxEffect> {};

                if (previousTrack != nullptr && samePlugins (previousTrack->m_insertEffects[b], track.m_insertEffects[b]))
                {
                    track.m_inserts[b] = previousTrack->m_inserts[b];
                }
                else
                {
                    track.m_inserts[b] = createChain (context, track.m_insertEffects[b], numChannels, error);

                    if (track.m_inserts[b] == nullptr)
                    {
                        error = where + error;
                        return nullptr;
                    }

                    build.m_newInserts.push_back (track.m_inserts[b].get());
                }

                // The running mix state keeps its live values (they change in both places)
                if (previousTrack != nullptr)
                {
                    track.m_mix[b] = previousTrack->m_mix[b];
                    continue;
                }

                auto& mix = track.m_mix[b];
                mix = std::make_shared<MBoxMixState>();

                if (trackMix != nullptr)
                    mix->setFrom (*trackMix);

                mix->m_currentGain = mix->m_mute ? 0.0f : mix->m_gain.load();
                mix->m_currentBalance = mix->m_balance;
            }

            player->m_tracks.push_back (std::move (track));
        }

        return player;
    }

    bool isNew (const SongBuild& build, const MBoxEffectChain* chain)
    {
        return std::find (build.m_newInserts.begin(), build.m_newInserts.end(), chain) != build.m_newInserts.end();
    }

    // Whether a chain's plugins now report a latency other than the one it was padded for
    // (some plugins only settle their latency once they have processed audio)
    bool latencyMoved (const MBoxEffectChain& chain)
    {
        return chain.getLatencySamples() != chain.getPaddedLatencySamples();
    }

    bool latencyMoved (const MBoxLiveInput& liveInput)
    {
        const auto chains = liveInput.getAllChains();
        return std::any_of (chains.begin(), chains.end(), [] (const auto* chain) { return latencyMoved (*chain); });
    }

    // Warms a chain (or live input) up unless the build is cancelled, before or during it.
    // Returns false, with the error set, when cancelled.
    template <typename Warmable>
    bool warmUpUnlessCancelled (Warmable& warmable, const MBoxPlayerBuildContext& context, juce::String& error)
    {
        if (! isCancelled (context) && warmable.warmUp (context.m_warmUpSeconds, context.m_shouldCancel))
            return true;

        error = "Cancelled";
        return false;
    }
}

//==============================================================================
// MBoxPlaylistPlayer
//==============================================================================
bool MBoxPlaylistPlayer::takeLatencyChange()
{
    bool changed = false;

    // Every chain is asked, so each change is reported (and consumed) once
    for (auto& [id, strip] : m_strips)
        for (auto* chain : strip->m_liveInput.getAllChains())
            changed = chain->takeLatencyChange() || changed;

    for (auto& song : m_songs)
        for (auto& track : song->m_tracks)
            for (auto& inserts : track.m_inserts)
                if (inserts != nullptr)
                    changed = inserts->takeLatencyChange() || changed;

    for (auto& master : m_masterChains)
        if (master != nullptr)
            changed = master->takeLatencyChange() || changed;

    return changed;
}

std::unique_ptr<MBoxPlaylistPlayer> buildPlaylistPlayer (const MBoxPlaylist& playlist,
                                                         const MBoxPlayerBuildContext& context,
                                                         juce::String& error)
{
    auto playlistPlayer = std::make_unique<MBoxPlaylistPlayer>();
    playlistPlayer->m_playlistName = playlist.getName();

    SongBuild build (playlist, playlistPlayer->m_strips, false);
    const auto& songs = playlist.getSongs();

    for (size_t songIndex = 0; songIndex < songs.size(); ++songIndex)
    {
        auto player = buildSong (*songs[songIndex], context, build, error);

        if (player == nullptr)
            return nullptr;

        playlistPlayer->m_songs.push_back (std::move (player));

        if (context.m_onProgress)
            context.m_onProgress (0.8f * (float) (songIndex + 1) / (float) songs.size());
    }

    for (int bus = 1; bus <= numberOfMixBus; ++bus)
    {
        auto& master = playlistPlayer->m_masterChains[(size_t) bus - 1];
        master = createChain (context, context.m_rig.m_mixBuses[(size_t) bus - 1].getMasterEffectChain(), 2, error);

        if (master == nullptr)
        {
            error = "Mix bus " + juce::String (bus) + " master: " + error;
            return nullptr;
        }
    }

    //==========================================================================
    // Prepare every chain, then pad them all to one latency: live slot chains to the largest
    // slot latency, and inserts so that every track path totals m_totalLatency. The inserts take
    // at least the rig's budget, so a single-song rebuild has room for a new latent plugin.
    for (auto& [id, strip] : playlistPlayer->m_strips)
        for (auto* chain : strip->m_liveInput.getAllChains())
            chain->prepare (context.m_sampleRate, context.m_maxBlockSize);

    for (auto* inserts : build.m_newInserts)
        inserts->prepare (context.m_sampleRate, context.m_maxBlockSize);

    for (auto& master : playlistPlayer->m_masterChains)
        master->prepare (context.m_sampleRate, context.m_maxBlockSize);

    auto pad = [&]
    {
        int maxSlotLatency = juce::jlimit (0, MBoxRig::maxSlotLatencyBudget, context.m_rig.m_slotLatencyBudget);
        int maxInsertLatency = juce::jlimit (0, MBoxRig::maxInsertLatencyBudget, context.m_rig.m_insertLatencyBudget);

        for (auto& [id, strip] : playlistPlayer->m_strips)
            maxSlotLatency = juce::jmax (maxSlotLatency, strip->m_liveInput.getLatencySamples());

        for (auto* inserts : build.m_newInserts)
            maxInsertLatency = juce::jmax (maxInsertLatency, inserts->getLatencySamples());

        playlistPlayer->m_maxSlotLatency = maxSlotLatency;
        playlistPlayer->m_maxInsertLatency = maxInsertLatency;
        playlistPlayer->m_totalLatency = maxSlotLatency + maxInsertLatency;

        for (auto& [id, strip] : playlistPlayer->m_strips)
            strip->m_liveInput.prepare (context.m_sampleRate, context.m_maxBlockSize, maxSlotLatency);

        for (auto& player : playlistPlayer->m_songs)
            for (auto& track : player->m_tracks)
                for (auto& inserts : track.m_inserts)
                    inserts->setCompensatedLatency (track.m_type == TrackType::Physical ? maxInsertLatency
                                                                                        : playlistPlayer->m_totalLatency);

        for (auto& master : playlistPlayer->m_masterChains)
            master->setCompensatedLatency (master->getLatencySamples());
    };

    pad();

    //==========================================================================
    // Warm up every plugin now, so the first use in the show makes no noise. A cancelled load
    // (a newer load, or the shutdown) stops at the next check, within a warm-up too.
    for (auto& [id, strip] : playlistPlayer->m_strips)
        if (! warmUpUnlessCancelled (strip->m_liveInput, context, error))
            return nullptr;

    for (auto* inserts : build.m_newInserts)
        if (! warmUpUnlessCancelled (*inserts, context, error))
            return nullptr;

    for (auto& master : playlistPlayer->m_masterChains)
        if (! warmUpUnlessCancelled (*master, context, error))
            return nullptr;

    // A plugin that settled its latency while warming up: pad again with the latencies now known
    bool moved = std::any_of (build.m_newInserts.begin(), build.m_newInserts.end(), [] (const auto* c) { return latencyMoved (*c); })
              || std::any_of (playlistPlayer->m_masterChains.begin(), playlistPlayer->m_masterChains.end(),
                              [] (const auto& c) { return latencyMoved (*c); });

    for (auto& [id, strip] : playlistPlayer->m_strips)
        moved = moved || latencyMoved (strip->m_liveInput);

    if (moved)
        pad();

    if (context.m_onProgress)
        context.m_onProgress (1.0f);

    return playlistPlayer;
}

std::unique_ptr<MBoxPlaylistPlayer> rebuildSongPlayers (const MBoxPlaylist& playlist, const juce::StringArray& songNames,
                                                        MBoxPlaylistPlayer base, const MBoxPlayerBuildContext& context,
                                                        juce::String& error)
{
    error.clear();
    const auto& songs = playlist.getSongs();

    if (songs.size() != base.m_songs.size())
        return nullptr;

    for (size_t i = 0; i < songs.size(); ++i)
        if (base.m_songs[i] == nullptr || ! songs[i]->getName().equalsIgnoreCase (base.m_songs[i]->m_name))
            return nullptr;

    std::vector<int> songIndexes;

    for (int i = 0; i < (int) songs.size(); ++i)
        if (songNames.isEmpty() || songNames.contains (songs[(size_t) i]->getName(), true))
            songIndexes.push_back (i);

    if (songIndexes.empty() || (! songNames.isEmpty() && (int) songIndexes.size() != songNames.size()))
        return nullptr;

    auto playlistPlayer = std::make_unique<MBoxPlaylistPlayer> (std::move (base));
    playlistPlayer->m_generation = 0;

    // The strips of players removed from the playlist go. The songs not rebuilt may still
    // point at them: that takes rebuilding every song.
    for (auto it = playlistPlayer->m_strips.begin(); it != playlistPlayer->m_strips.end();)
    {
        if (playlist.getPlayer (it->first) != nullptr)
            ++it;
        else if (songIndexes.size() == songs.size())
            it = playlistPlayer->m_strips.erase (it);
        else
            return nullptr;
    }

    SongBuild build (playlist, playlistPlayer->m_strips, true);
    std::vector<std::shared_ptr<MBoxSongPlayer>> players;

    for (size_t i = 0; i < songIndexes.size(); ++i)
    {
        const auto songIndex = (size_t) songIndexes[i];
        build.m_previous = playlistPlayer->m_songs[songIndex].get();
        auto player = buildSong (*songs[songIndex], context, build, error);

        if (player == nullptr)
            return nullptr;

        players.push_back (std::move (player));

        if (context.m_onProgress)
            context.m_onProgress (0.5f * (float) (i + 1) / (float) songIndexes.size());
    }

    // New slot chains, of new strips or for running ones, fit in the slot latency the playlist
    // is padded to, or it takes a full build
    for (auto* strip : build.m_newStrips)
    {
        for (auto* chain : strip->m_liveInput.getAllChains())
            chain->prepare (context.m_sampleRate, context.m_maxBlockSize);

        if (strip->m_liveInput.getLatencySamples() > playlistPlayer->m_maxSlotLatency)
            return nullptr;

        strip->m_liveInput.prepare (context.m_sampleRate, context.m_maxBlockSize, playlistPlayer->m_maxSlotLatency);
    }

    for (auto& newChain : build.m_newSlotChains)
    {
        newChain.m_chain->prepare (context.m_sampleRate, context.m_maxBlockSize);

        if (newChain.m_chain->getLatencySamples() > playlistPlayer->m_maxSlotLatency)
            return nullptr;

        newChain.m_chain->setCompensatedLatency (playlistPlayer->m_maxSlotLatency);
    }

    // The new chains fit in the latency the playlist is padded to, or it takes a full build
    for (auto* inserts : build.m_newInserts)
    {
        inserts->prepare (context.m_sampleRate, context.m_maxBlockSize);

        if (inserts->getLatencySamples() > playlistPlayer->m_maxInsertLatency)
            return nullptr;
    }

    for (auto& player : players)
        for (auto& track : player->m_tracks)
            for (auto& inserts : track.m_inserts)
                if (isNew (build, inserts.get()))
                    inserts->setCompensatedLatency (track.m_type == TrackType::Physical ? playlistPlayer->m_maxInsertLatency
                                                                                        : playlistPlayer->m_totalLatency);

    for (auto* inserts : build.m_newInserts)
        if (! warmUpUnlessCancelled (*inserts, context, error))
            return nullptr;

    for (auto* strip : build.m_newStrips)
        if (! warmUpUnlessCancelled (strip->m_liveInput, context, error))
            return nullptr;

    for (auto& newChain : build.m_newSlotChains)
        if (! warmUpUnlessCancelled (*newChain.m_chain, context, error))
            return nullptr;

    if (isCancelled (context))
    {
        error = "Cancelled";
        return nullptr;
    }

    // A new plugin that settled its latency while warming up no longer fits the padding made
    // for it: only a full build pads every path again
    if (std::any_of (build.m_newInserts.begin(), build.m_newInserts.end(), [] (const auto* c) { return latencyMoved (*c); })
        || std::any_of (build.m_newSlotChains.begin(), build.m_newSlotChains.end(), [] (const auto& c) { return latencyMoved (*c.m_chain); })
        || std::any_of (build.m_newStrips.begin(), build.m_newStrips.end(), [] (const auto* strip) { return latencyMoved (strip->m_liveInput); }))
        return nullptr;

    // Ready: the running strips get their new chains. If this player is never published (a
    // newer load replaces it), they just keep an unused chain.
    for (auto& newChain : build.m_newSlotChains)
        newChain.m_strip->m_liveInput.addSlotChain (newChain.m_slot, std::move (newChain.m_chain));

    for (size_t i = 0; i < songIndexes.size(); ++i)
        playlistPlayer->m_songs[(size_t) songIndexes[i]] = std::move (players[i]);

    if (context.m_onProgress)
        context.m_onProgress (1.0f);

    return playlistPlayer;
}

std::unique_ptr<MBoxPlaylistPlayer> rebuildSongPlayer (const MBoxPlaylist& playlist, const juce::String& songName,
                                                       MBoxPlaylistPlayer base, const MBoxPlayerBuildContext& context,
                                                       juce::String& error)
{
    return rebuildSongPlayers (playlist, juce::StringArray (songName), std::move (base), context, error);
}
