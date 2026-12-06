#include "MBoxAnalyzer.h"
#include "MBoxAnalysisJson.h"

#include <set>

namespace
{
    constexpr int captureSeconds = 2;             // each tap's ring buffer (spec §4.5)
    constexpr int startTimeoutMs = 3000;          // the playback must start by then
    constexpr int progressIntervalMs = 200;       // analysisProgress events, at most 5 per second
    constexpr int maxFramesPerLayout = 200000;

    juce::var makeObject()  { return juce::var (new juce::DynamicObject()); }

    // A masking source measures the common mix bands too, from its profile's first FFT (or
    // from one added for them)
    void addMixBands (MBoxAnalysisProfile& profile)
    {
        auto& algorithms = profile.m_algorithmConfigurations;
        const auto hasFft = std::any_of (algorithms.begin(), algorithms.end(), [] (const auto& a)
        {
            return a.m_enabled && a.m_algorithmType == MBoxAnalysisAlgorithmType::FFT;
        });

        if (! hasFft)
        {
            MBoxAnalysisAlgorithmConfiguration fft;
            fft.m_algorithmConfigurationId = analysisMixBandsFftAlgorithmId;
            fft.m_algorithmType = MBoxAnalysisAlgorithmType::FFT;
            fft.m_fftSize = 4096;
            algorithms.push_back (fft);
        }

        MBoxAnalysisAlgorithmConfiguration bands;
        bands.m_algorithmConfigurationId = analysisMixBandsAlgorithmId;
        bands.m_algorithmType = MBoxAnalysisAlgorithmType::FrequencyBand;
        bands.m_frequencyBands = getAnalysisMixBands();
        algorithms.push_back (bands);
    }

    void set (juce::var& object, const juce::Identifier& name, const juce::var& value)
    {
        object.getDynamicObject()->setProperty (name, value);
    }

    juce::String tempoMapJson (const MBoxSong& song)
    {
        juce::Array<juce::var> tempos, signatures;

        for (const auto& [bar, bpm] : song.getTempoGrid())
        {
            auto entry = makeObject();
            set (entry, "position", juce::String (bar.toString()));
            set (entry, "bpm", bpm);
            tempos.add (entry);
        }

        for (const auto& [bar, signature] : song.getSignatureGrid())
        {
            auto entry = makeObject();
            set (entry, "bar", bar.m_bar);
            set (entry, "numerator", signature.m_numerator);
            set (entry, "denominator", signature.m_denominator);
            signatures.add (entry);
        }

        auto json = makeObject();
        set (json, "ppq", ticksPerQuarterNote);
        set (json, "tempos", tempos);
        set (json, "signatures", signatures);
        return MBoxAnalysisJson::toCompactString (json);
    }

    bool pointSuits (TrackType type, MBoxAnalysisPoint point)
    {
        switch (type)
        {
            case TrackType::Physical:
                return point == MBoxAnalysisPoint::DIInput || point == MBoxAnalysisPoint::PostBankSlot
                    || point == MBoxAnalysisPoint::PostTrackInserts;
            case TrackType::Audio:
                return point == MBoxAnalysisPoint::WAVSource || point == MBoxAnalysisPoint::PostTrackInserts;
            case TrackType::Info:
            case TrackType::Midi:
            case TrackType::Dmx:
                break;
        }

        return false;
    }

    // The frames of an aggregation, in song frames and ticks
    juce::Result buildLayout (const MBoxAnalysisAggregationConfiguration& aggregation, const MBoxTimeline& timeline,
                              std::int64_t startFrame, std::int64_t endFrame, std::int64_t startTick, std::int64_t endTick,
                              MBoxAnalysisResultAccumulator::Layout& layout)
    {
        layout.m_configuration = aggregation;
        auto& frames = layout.m_boundaries;
        auto& ticks = layout.m_tickBoundaries;
        const auto every = juce::jmax (1, (int) std::lround (aggregation.m_interval));

        auto addTick = [&] (std::int64_t tick)
        {
            frames.push_back (timeline.ticksToFrames (tick));
            ticks.push_back ((double) tick);
        };

        switch (aggregation.m_mode)
        {
            case MBoxAnalysisAggregationMode::TimeInterval:
            {
                if (aggregation.m_interval < 0.01)
                    return juce::Result::fail ("A time interval must be at least 0.01 s");

                const auto step = juce::jmax<std::int64_t> (1, (std::int64_t) std::llround (aggregation.m_interval * timeline.getSampleRate()));

                for (auto frame = startFrame; frame < endFrame; frame += step)
                {
                    frames.push_back (frame);
                    ticks.push_back (timeline.framesToTicks (frame));
                }
                break;
            }

            case MBoxAnalysisAggregationMode::TickInterval:
            {
                if (aggregation.m_interval < 1.0)
                    return juce::Result::fail ("A tick interval must be at least 1 tick");

                for (auto tick = startTick; tick < endTick; tick += (std::int64_t) aggregation.m_interval)
                    addTick (tick);
                break;
            }

            case MBoxAnalysisAggregationMode::Beat:
            {
                addTick (startTick);
                int index = 0;
                timeline.forEachBeatUnit (startTick + 1, endTick, [&] (const MBoxTimeline::BeatUnit& beat)
                {
                    if (++index % every == 0)
                        addTick (beat.ticks);
                });
                break;
            }

            case MBoxAnalysisAggregationMode::Measure:
            {
                addTick (startTick);
                int index = 0;

                for (auto bar = timeline.ticksToBar (startTick).m_bar + 1; ; ++bar)
                {
                    const auto tick = timeline.barToTicks ({ bar, 1, 1, 0 });

                    if (tick >= endTick)
                        break;

                    if (++index % every == 0)
                        addTick (tick);
                }
                break;
            }

            case MBoxAnalysisAggregationMode::SongSection:
                return juce::Result::fail ("Song-section aggregation isn't supported yet");

            case MBoxAnalysisAggregationMode::CompleteRange:
                break;
        }

        frames.push_back (endFrame);
        ticks.push_back ((double) endTick);

        if ((int) frames.size() > maxFramesPerLayout)
            return juce::Result::fail ("Too many frames: use a longer aggregation interval");

        return juce::Result::ok();
    }
}

//==============================================================================
MBoxAnalyzer::MBoxAnalyzer (MBoxAnalysisDatabase& database, MBoxRenderer& renderer, EventCallback onEvent)
    : m_database (database), m_renderer (renderer), m_onEvent (std::move (onEvent))
{
}

MBoxAnalyzer::~MBoxAnalyzer()
{
    masterReference.clear();

    // After shutdown() the renderer may already be gone (MBoxCoreAudio stops the engine in
    // between): only the threads are stopped here
    if (! m_shutDown)
        shutdown();

    if (m_session != nullptr)
        m_session->m_worker.requestCancellation();

    m_persistence.removeAllJobs (false, 30000);
}

bool MBoxAnalyzer::isBusy() const noexcept
{
    return m_state == MBoxAnalysisState::Preparing || m_state == MBoxAnalysisState::Ready || m_state == MBoxAnalysisState::Capturing
        || m_state == MBoxAnalysisState::Draining || m_state == MBoxAnalysisState::Finalizing || m_state == MBoxAnalysisState::Persisting;
}

bool MBoxAnalyzer::blocksAudioChanges() const noexcept
{
    return m_state == MBoxAnalysisState::Preparing || m_state == MBoxAnalysisState::Ready || m_state == MBoxAnalysisState::Capturing;
}

void MBoxAnalyzer::shutdown()
{
    m_shutDown = true;

    if (blocksAudioChanges())
        cancel ("MBox is shutting down");

    if (m_session != nullptr)
        m_session->m_worker.requestCancellation();

    m_persistence.removeAllJobs (false, 30000);
    m_renderer.setCapturePlan (nullptr);
}

//==============================================================================
// Starting a session
//==============================================================================
juce::Result MBoxAnalyzer::fail (const juce::String& error)
{
    juce::Logger::writeToLog ("MBoxAnalyzer: " + error);
    return juce::Result::fail (error);
}

juce::Result MBoxAnalyzer::start (const StartRequest& request)
{
    if (isBusy())
        return fail ("An analysis is already running");

    if (! m_database.isOpen())
        return fail ("Analysis is disabled: the analysis database isn't open");

    if (request.m_songModel == nullptr || request.m_player == nullptr
        || ! juce::isPositiveAndBelow (request.m_songIndex, (int) request.m_player->m_songs.size()))
        return fail ("The song isn't loaded");

    const auto& song = *request.m_songModel;
    const auto& songPlayer = *request.m_player->m_songs[(size_t) request.m_songIndex];
    const auto& configuration = request.m_configuration;
    const auto timeline = song.getTimeline();

    // The range: [start, end), inside the locators
    Bar startBar, endBar;

    if (! Bar::fromString (configuration.m_start, startBar) || ! timeline.isValidPosition (startBar))
        return fail ("Invalid analysis start " + juce::String (configuration.m_start));

    if (! Bar::fromString (configuration.m_end, endBar) || ! timeline.isValidPosition (endBar))
        return fail ("Invalid analysis end " + juce::String (configuration.m_end));

    const auto startTick = timeline.barToTicks (startBar);
    const auto endTick = timeline.barToTicks (endBar);
    const auto startFrame = timeline.ticksToFrames (startTick);
    const auto endFrame = timeline.ticksToFrames (endTick);

    if (startFrame >= endFrame)
        return fail ("The analysis start must be before its end");

    if (startFrame < songPlayer.m_leftFrame || endFrame > songPlayer.m_rightFrame)
        return fail ("The analysis range must be inside the song's locators (" + juce::String (song.getLeftLocator().toString())
                     + " to " + juce::String (song.getRightLocator().toString()) + ")");

    // Aggregations: the frames of each, and how the summary is stored
    MBoxAnalysisAggregationConfiguration summaryStorage;
    summaryStorage.m_storeFullSpectrum = true;
    std::vector<MBoxAnalysisResultAccumulator::Layout> layouts;

    for (const auto& aggregation : configuration.m_aggregations)
    {
        if (aggregation.m_mode == MBoxAnalysisAggregationMode::CompleteRange)
        {
            summaryStorage = aggregation;
            continue;
        }

        MBoxAnalysisResultAccumulator::Layout layout;

        if (const auto result = buildLayout (aggregation, timeline, startFrame, endFrame, startTick, endTick, layout); result.failed())
            return fail (result.getErrorMessage());

        layouts.push_back (std::move (layout));
    }

    // The taps
    auto session = std::make_unique<MBoxAnalysisSession>();
    session->m_configuration = configuration;
    session->m_timeline = timeline;
    // Tap offsets (Docs/AnalysisEnginePlan.md §4.3): the transport position is what is heard.
    // The renderer captures the recorded points with the position that maps to them, so a WAV
    // source is read readAhead frames ahead, a recorded track after its inserts the longest
    // master latency ahead. The live points lag by the chains they went through.
    const auto masterLatency = (std::int64_t) request.m_player->m_maxMasterLatency;
    const auto readAhead = (std::int64_t) request.m_player->getReadAheadFrames();
    const auto capacity = captureSeconds * (int) timeline.getSampleRate();
    auto& plan = session->m_plan;
    plan.m_playerGeneration = request.m_player->m_generation;
    plan.m_songIndex = request.m_songIndex;
    plan.m_tracks.resize (songPlayer.m_tracks.size());

    MBoxAnalysisProfileRepository profiles (m_database.getConnection());
    MBoxAnalysisResultRepository::NewSession record;
    std::vector<MBoxAnalysisProfile> tapProfiles;
    std::int64_t maxOffset = 0;

    // The sources of masking analyses also measure the common mix bands
    std::set<std::int64_t> crossTrackSources;

    for (const auto& x : configuration.m_crossTrack)
        if (x.m_enabled)
            crossTrackSources.insert (x.m_sourceTapIds.begin(), x.m_sourceTapIds.end());

    for (auto tap : configuration.m_taps)
    {
        if (! tap.m_enabled)
            continue;

        if (tap.m_bus < 1 || tap.m_bus > numberOfMixBus)
            return fail ("Mix bus " + juce::String (tap.m_bus) + " doesn't exist");

        const auto busIndex = (size_t) tap.m_bus - 1;
        int numChannels = 2;
        std::int64_t offset = 0;
        MBoxAnalysisTap** slot = nullptr;
        juce::String sourceName;

        if (tap.m_analysisPoint == MBoxAnalysisPoint::PostMasterInserts)
        {
            tap.m_sourceType = MBoxAnalysisSourceType::Master;
            tap.m_trackId = 0;
            // The recorded sum is on the position there; the live inputs carry their own
            // latency, with or without the master's (when they bypass it, they are captured
            // after joining the bus behind the master, as heard)
            offset = 0;
            slot = &plan.m_masters[busIndex];
            sourceName = "Master " + juce::String (tap.m_bus);
        }
        else
        {
            const auto* track = song.getTrack (tap.m_trackId);
            const auto it = std::find_if (songPlayer.m_tracks.begin(), songPlayer.m_tracks.end(),
                                          [&] (const auto& t) { return t.m_trackId == tap.m_trackId; });

            if (track == nullptr || it == songPlayer.m_tracks.end())
                return fail ("No track " + juce::String (tap.m_trackId) + " in " + request.m_song);

            if (! pointSuits (track->getType(), tap.m_analysisPoint))
                return fail ("Track " + track->getName() + " can't be analysed at " + toString (tap.m_analysisPoint));

            const auto physical = track->getType() == TrackType::Physical;
            tap.m_sourceType = physical ? MBoxAnalysisSourceType::PhysicalTrack : MBoxAnalysisSourceType::AudioTrack;
            sourceName = track->getName();
            auto& taps = plan.m_tracks[(size_t) std::distance (songPlayer.m_tracks.begin(), it)];

            // A live input's slot chain: the one in use at the analysis start, with its padding
            // (an alignment group's member is padded on its slot chains and inserts)
            const auto slotLatency = it->m_strip != nullptr
                                         ? (std::int64_t) it->m_strip->m_liveInput.getLatencySamples (it->getSlotAt (startFrame)) : 0;

            switch (tap.m_analysisPoint)
            {
                case MBoxAnalysisPoint::DIInput:       numChannels = 1; offset = 0; slot = &taps.m_diInput; break;
                case MBoxAnalysisPoint::PostBankSlot:  numChannels = 1; offset = slotLatency; slot = &taps.m_postBankSlot; break;
                case MBoxAnalysisPoint::WAVSource:     numChannels = 2; offset = -readAhead; slot = &taps.m_wavSource; break;
                case MBoxAnalysisPoint::PostTrackInserts:
                    numChannels = it->m_inserts[busIndex]->getNumChannels();
                    offset = physical ? slotLatency + it->m_inserts[busIndex]->getTotalLatencySamples() : -masterLatency;
                    slot = &taps.m_postInserts[busIndex];
                    break;
                case MBoxAnalysisPoint::PostFader:
                case MBoxAnalysisPoint::PostSubmixInserts:
                case MBoxAnalysisPoint::PostMasterInserts:
                    break;
            }
        }

        if (slot == nullptr)
            return fail (juce::String ("The ") + toString (tap.m_analysisPoint) + " point isn't supported yet");

        if (*slot != nullptr)
            return fail ("The same capture point is configured twice: " + sourceName + " " + toString (tap.m_analysisPoint));

        auto profile = profiles.getProfile (tap.m_profileId, tap.m_profileVersion);

        if (! profile.has_value())
            return fail ("No analysis profile " + juce::String (tap.m_profileId) + " for " + sourceName);

        tap.m_profileVersion = profile->m_version;

        // A track tap left generic follows its track's instrument (one set explicitly wins)
        if (tap.m_instrumentType == MBoxInstrumentType::Unknown && tap.m_trackId != 0)
        {
            if (const auto* track = song.getTrack (tap.m_trackId); track != nullptr && track->getInstrumentType() != MBoxInstrumentType::Unknown)
            {
                if (const auto id = profiles.findDefaultProfileId (track->getInstrumentType(), tap.m_analysisPoint); id != 0)
                {
                    if (auto own = profiles.getProfile (id, 0))
                    {
                        tap.m_instrumentType = track->getInstrumentType();
                        tap.m_profileId = id;
                        tap.m_profileVersion = own->m_version;
                        profile = std::move (own);
                    }
                }
            }
        }

        session->m_taps.push_back (std::make_unique<MBoxAnalysisTap> (tap, numChannels, offset, startFrame, endFrame, capacity));
        *slot = session->m_taps.back().get();
        session->m_sourceNames.push_back (sourceName.toStdString());
        maxOffset = juce::jmax (maxOffset, offset);
        session->m_expectedSamples += (std::uint64_t) (endFrame - startFrame);

        MBoxAnalysisResultRepository::SessionTap sessionTap;
        sessionTap.m_tap = tap;
        sessionTap.m_sourceName = sourceName.toStdString();
        sessionTap.m_channelCount = session->m_taps.back()->getNumChannels();
        sessionTap.m_effectiveLatencySamples = offset;
        sessionTap.m_profileSnapshotJson = MBoxAnalysisJson::toCompactString (MBoxAnalysisJson::toJson (*profile));
        record.m_taps.push_back (sessionTap);

        if (tap.m_tapId != 0 && crossTrackSources.count (tap.m_tapId) > 0)
            addMixBands (*profile);

        tapProfiles.push_back (std::move (*profile));
    }

    if (session->m_taps.empty())
        return fail ("No enabled tap: nothing to analyse");

    // The playback: a count-in before the analysis start (when the metronome plays one), at
    // least the 10 ms fade-in before it, and a post-roll so the latest tap still hears the end
    const auto fadeFrames = (std::int64_t) std::lround (transportFadeSeconds * timeline.getSampleRate());
    std::int64_t countIn = 0;

    if (songPlayer.m_metronomeState.load() != MetronomeState::Off)
    {
        const auto beatLength = timeline.getBeatUnitLengthInFrames (startTick);
        countIn = (std::int64_t) std::llround (countInBeats * beatLength);

        for (int beat = countInBeats; beat >= 1; --beat)
            plan.m_countInClicks.push_back ({ startFrame - (std::int64_t) std::llround (beat * beatLength), beat == countInBeats });
    }

    plan.m_playStartFrame = startFrame - juce::jmax (countIn, fadeFrames);
    plan.m_stopFrame = endFrame + maxOffset;
    plan.m_returnFrame = startFrame;

    // The session record
    auto& info = record.m_info;
    info.m_playlistName = request.m_playlist.toStdString();
    info.m_songName = request.m_song.toStdString();
    info.m_configurationId = configuration.m_configurationId;
    info.m_state = MBoxAnalysisState::Preparing;
    info.m_startTick = startTick;
    info.m_endTick = endTick;
    info.m_startSample = startFrame;
    info.m_endSample = endFrame;
    info.m_sampleRate = timeline.getSampleRate();
    info.m_audioBlockSize = request.m_deviceBlockSize;
    info.m_audioGraphRevision = request.m_player->m_generation;
    info.m_engineVersion = juce::String (MBOX_VERSION_STRING " / analysis 1").toStdString();
    record.m_tempoMapJson = tempoMapJson (song);
    record.m_configurationJson = MBoxAnalysisJson::toCompactString (MBoxAnalysisJson::toJson (configuration));
    record.m_processingJson = request.m_processingSnapshotJson.isNotEmpty() ? request.m_processingSnapshotJson : juce::String ("{}");

    MBoxAnalysisResultRepository results (m_database.getConnection());

    if (const auto result = results.createSession (record); result.failed())
        return fail ("Unable to record the session: " + result.getErrorMessage());

    session->m_info = record.m_info;

    for (const auto& sessionTap : record.m_taps)
        session->m_sessionTapIds.push_back (sessionTap.m_sessionTapId);

    // One context per tap, each with its own algorithms
    std::vector<MBoxAnalysisContext*> contexts;

    for (size_t i = 0; i < session->m_taps.size(); ++i)
    {
        session->m_contexts.push_back (std::make_unique<MBoxAnalysisContext> (*session->m_taps[i], tapProfiles[i], timeline.getSampleRate(),
                                                                             startTick, endTick, layouts, summaryStorage));
        contexts.push_back (session->m_contexts.back().get());
    }

    m_error.clear();
    m_session = std::move (session);
    m_session->m_startedMs = juce::Time::getMillisecondCounter();
    m_state = MBoxAnalysisState::Preparing;
    m_session->m_worker.start (std::move (contexts));

    m_renderer.setCapturePlan (&m_session->m_plan);
    m_renderer.playAnalysis();
    setState (MBoxAnalysisState::Ready);
    juce::Logger::writeToLog ("MBoxAnalyzer: session " + juce::String (m_session->m_info.m_sessionId) + " of " + request.m_song + ", "
                              + juce::String ((int) m_session->m_taps.size()) + " taps, " + juce::String (configuration.m_start)
                              + " to " + juce::String (configuration.m_end));
    return juce::Result::ok();
}

//==============================================================================
// Following the session
//==============================================================================
void MBoxAnalyzer::setState (MBoxAnalysisState state, const juce::String& error)
{
    m_state = state;

    if (error.isNotEmpty())
        m_error = error;

    if (m_session == nullptr)
        return;

    m_session->m_info.m_state = state;
    m_session->m_info.m_errorMessage = m_error.toStdString();

    // Terminal states of a completed session are written with its results
    if (state != MBoxAnalysisState::Completed)
    {
        std::uint64_t droppedBlocks = 0, droppedSamples = 0;

        for (const auto& tap : m_session->m_taps)
        {
            droppedBlocks += tap->getBuffer().getDroppedBlocks();
            droppedSamples += tap->getBuffer().getDroppedSamples();
        }

        MBoxAnalysisResultRepository (m_database.getConnection())
            .updateSessionState (m_session->m_info.m_sessionId, state, m_session->m_info.m_quality, m_error, droppedBlocks, droppedSamples);
    }

    auto data = makeObject();
    set (data, "sessionId", (juce::int64) m_session->m_info.m_sessionId);
    set (data, "state", toString (state));
    set (data, "playlist", juce::String (m_session->m_info.m_playlistName));
    set (data, "song", juce::String (m_session->m_info.m_songName));
    set (data, "error", m_error);
    m_onEvent ("analysisState", data);
}

void MBoxAnalyzer::cancel (const juce::String& reason)
{
    // Once the results are being written, the session completes (or fails) on its own
    if (m_session == nullptr || ! isBusy() || m_state == MBoxAnalysisState::Persisting)
        return;

    const auto capturing = blocksAudioChanges();
    m_session->m_worker.requestCancellation();
    setState (MBoxAnalysisState::Cancelled, reason);

    // Stop the playback only if it's still the analysis'
    if (capturing && m_session->m_plan.m_interruption.load() == MBoxAnalysisCapturePlan::None)
        m_renderer.stop();

    juce::Logger::writeToLog ("MBoxAnalyzer: session " + juce::String (m_session->m_info.m_sessionId) + " cancelled: " + reason);
    retireSession();
}

void MBoxAnalyzer::retireSession()
{
    if (m_session == nullptr)
        return;

    m_lastProgress = getProgress();

    if (! m_shutDown)   // shutdown() clears it itself
        m_renderer.setCapturePlan (nullptr);

    m_retired.push_back (std::move (m_session));
}

void MBoxAnalyzer::update()
{
    // Sessions whose plan the audio thread no longer uses can go
    // (their workers are stopped: finished or cancelled)
    m_retired.erase (std::remove_if (m_retired.begin(), m_retired.end(), [this] (const auto& session)
    {
        return m_renderer.isCapturePlanReleased (&session->m_plan);
    }), m_retired.end());

    if (m_session == nullptr)
        return;

    auto& plan = m_session->m_plan;

    if (m_state == MBoxAnalysisState::Ready || m_state == MBoxAnalysisState::Capturing)
    {
        static const char* reasons[] = { "", "The transport was used during the analysis", "The audio graph changed during the analysis",
                                         "The song changed before the analysis started" };

        if (const auto interruption = plan.m_interruption.load(); interruption != MBoxAnalysisCapturePlan::None)
        {
            cancel (reasons[juce::jlimit (0, 3, interruption)]);
            return;
        }

        if (m_state == MBoxAnalysisState::Ready)
        {
            if (plan.m_started.load())
                setState (MBoxAnalysisState::Capturing);
            else if (juce::Time::getMillisecondCounter() - m_session->m_startedMs > (juce::uint32) startTimeoutMs)
            {
                m_session->m_worker.requestCancellation();
                setState (MBoxAnalysisState::Failed, "The analysis playback didn't start (is the audio running?)");
                retireSession();
                return;
            }
        }

        if (plan.m_finished.load())
            finishCapture();
    }

    if (m_state == MBoxAnalysisState::Draining && m_session->m_worker.isFinished())
        finalizeAndPersist();

    emitProgress();
}

void MBoxAnalyzer::finishCapture()
{
    // Stopped before any tap heard the analysis range: nothing to keep
    if (const auto stoppedAt = m_session->m_plan.m_stoppedAt.load(); stoppedAt >= 0)
    {
        const auto anyAudio = std::any_of (m_session->m_taps.begin(), m_session->m_taps.end(),
                                           [&] (const auto& tap) { return stoppedAt - tap->getLatencyOffset() > tap->getStart(); });

        if (! anyAudio)
        {
            cancel ("The analysis was stopped before its start");
            return;
        }
    }

    // The audio thread published the end after its last push: the worker can drain
    m_session->m_worker.requestDrain();
    m_renderer.setCapturePlan (nullptr);
    setState (MBoxAnalysisState::Draining);
}

void MBoxAnalyzer::finalizeAndPersist()
{
    setState (MBoxAnalysisState::Finalizing);
    auto& session = *m_session;

    auto results = std::make_shared<std::vector<MBoxAnalysisResult>>();
    auto crossTrack = std::make_shared<std::vector<MBoxCrossTrackAnalysisResult>>();
    auto quality = MBoxAnalysisQuality::Valid;
    std::uint64_t droppedBlocks = 0, droppedSamples = 0;

    // Stopped early: each tap heard the song up to the stop minus its latency offset. The
    // session ends where every tap still has audio.
    std::optional<std::pair<std::int64_t, std::int64_t>> stoppedEnd;   // (sample, tick)

    if (const auto stoppedAt = session.m_plan.m_stoppedAt.load(); stoppedAt >= 0 && session.m_timeline.has_value())
    {
        auto sessionEnd = session.m_info.m_endSample;

        for (size_t i = 0; i < session.m_contexts.size(); ++i)
        {
            const auto& tap = *session.m_taps[i];
            const auto end = juce::jlimit (tap.getStart(), tap.getEnd(), stoppedAt - tap.getLatencyOffset());
            session.m_contexts[i]->truncate (end, session.m_timeline->framesToTicks (end));
            sessionEnd = juce::jmin (sessionEnd, end);
        }

        stoppedEnd = std::make_pair (sessionEnd, (std::int64_t) std::llround (session.m_timeline->framesToTicks (sessionEnd)));
        session.m_info.m_endSample = stoppedEnd->first;
        session.m_info.m_endTick = stoppedEnd->second;
        quality = MBoxAnalysisQuality::Incomplete;
    }

    for (size_t i = 0; i < session.m_contexts.size(); ++i)
    {
        auto result = session.m_contexts[i]->makeResult();
        result.m_tapId = session.m_sessionTapIds[i];
        result.m_sessionId = session.m_info.m_sessionId;
        result.m_sourceName = session.m_sourceNames[i];
        droppedBlocks += session.m_taps[i]->getBuffer().getDroppedBlocks();
        droppedSamples += session.m_taps[i]->getBuffer().getDroppedSamples();

        if (result.m_quality != MBoxAnalysisQuality::Valid && quality == MBoxAnalysisQuality::Valid)
            quality = result.m_quality;

        results->push_back (std::move (result));
    }

    // Cross-track analyses, from the results of their taps (no extra capture)
    for (const auto& x : session.m_configuration.m_crossTrack)
    {
        if (! x.m_enabled)
            continue;

        std::vector<const MBoxAnalysisResult*> sources;

        for (auto tapId : x.m_sourceTapIds)
            for (size_t i = 0; i < session.m_taps.size(); ++i)
                if (session.m_taps[i]->getConfiguration().m_tapId == tapId && tapId != 0)
                    sources.push_back (&(*results)[i]);

        if (sources.size() >= 2)
            crossTrack->push_back (makeCrossTrackResult (x, sources));
    }

    session.m_info.m_quality = quality;
    session.m_info.m_droppedBlockCount = droppedBlocks;
    session.m_info.m_droppedSampleCount = droppedSamples;
    setState (MBoxAnalysisState::Persisting);

    // Written on the persistence thread, with its own connection, in one transaction
    const auto sessionId = session.m_info.m_sessionId;
    juce::WeakReference<MBoxAnalyzer> weakThis (this);
    const auto file = m_database.getFile();

    m_persistence.addJob ([weakThis, file, sessionId, results, crossTrack, quality, droppedBlocks, droppedSamples, stoppedEnd]
    {
        MBoxSqlite::Database connection;
        auto result = connection.open (file);

        if (result.wasOk())
            result = MBoxAnalysisResultRepository (connection).persistResults (sessionId, *results, *crossTrack, quality,
                                                                               droppedBlocks, droppedSamples, stoppedEnd);

        juce::MessageManager::callAsync ([weakThis, sessionId, result]
        {
            if (auto* analyzer = weakThis.get())
                analyzer->persisted (sessionId, result);
        });
    });
}

void MBoxAnalyzer::persisted (std::int64_t sessionId, const juce::Result& result)
{
    if (m_session == nullptr || m_session->m_info.m_sessionId != sessionId)
        return;

    if (result.failed())
    {
        juce::Logger::writeToLog ("MBoxAnalyzer: writing session " + juce::String (sessionId) + " failed: " + result.getErrorMessage());
        setState (MBoxAnalysisState::Failed, "The results couldn't be saved: " + result.getErrorMessage());
    }
    else
    {
        setState (MBoxAnalysisState::Completed);
        auto data = makeObject();
        set (data, "sessionId", (juce::int64) sessionId);
        set (data, "playlist", juce::String (m_session->m_info.m_playlistName));
        set (data, "song", juce::String (m_session->m_info.m_songName));
        set (data, "quality", toString (m_session->m_info.m_quality));
        m_onEvent ("analysisCompleted", data);
    }

    retireSession();
    m_lastProgress.m_resultsAvailable = result.wasOk();
}

//==============================================================================
// Progress
//==============================================================================
MBoxAnalysisProgress MBoxAnalyzer::getProgress() const
{
    if (m_session == nullptr)
    {
        auto progress = m_lastProgress;
        progress.m_state = m_state;
        progress.m_errorMessage = m_error.toStdString();
        return progress;
    }

    const auto& session = *m_session;
    const auto& plan = session.m_plan;
    MBoxAnalysisProgress progress;
    progress.m_sessionId = session.m_info.m_sessionId;
    progress.m_state = m_state;
    progress.m_errorMessage = m_error.toStdString();

    for (size_t i = 0; i < session.m_taps.size(); ++i)
    {
        progress.m_capturedSamples += session.m_taps[i]->getCapturedSamples();
        progress.m_droppedSamples += session.m_taps[i]->getBuffer().getDroppedSamples();
        progress.m_processedSamples += session.m_contexts[i]->getProcessedSamples();
    }

    const auto span = (double) juce::jmax<std::int64_t> (1, plan.m_stopFrame - plan.m_returnFrame);

    if (plan.m_finished.load())
        progress.m_playbackProgress = 1.0;
    else if (plan.m_started.load())
        progress.m_playbackProgress = juce::jlimit (0.0, 1.0, (double) (plan.m_position.load() - plan.m_returnFrame) / span);

    progress.m_processingProgress = session.m_expectedSamples > 0
        ? juce::jlimit (0.0, 1.0, (double) progress.m_processedSamples / (double) session.m_expectedSamples) : 0.0;
    progress.m_resultsAvailable = m_state == MBoxAnalysisState::Completed;
    return progress;
}

void MBoxAnalyzer::emitProgress()
{
    if (m_session == nullptr || ! isBusy())
        return;

    const auto now = juce::Time::getMillisecondCounter();

    if (now - m_lastProgressMs < (juce::uint32) progressIntervalMs)
        return;

    m_lastProgressMs = now;
    m_onEvent ("analysisProgress", MBoxAnalysisJson::toJson (getProgress()));
}

//==============================================================================
// Default configuration
//==============================================================================
std::vector<MBoxAnalysisTapConfiguration> MBoxAnalyzer::getAvailableTaps (const MBoxSong& song)
{
    std::vector<MBoxAnalysisTapConfiguration> taps;

    if (! m_database.isOpen())
        return taps;

    MBoxAnalysisProfileRepository profiles (m_database.getConnection());
    const auto generic = profiles.findDefaultProfileId (MBoxInstrumentType::Unknown, MBoxAnalysisPoint::DIInput);

    // The profile of an instrument at a point (its own, its family's, or the generic one)
    auto add = [&] (MBoxAnalysisSourceType source, int trackId, int bus, MBoxAnalysisPoint point, MBoxInstrumentType instrument,
                    const juce::String& name)
    {
        MBoxAnalysisTapConfiguration tap;
        tap.m_sourceType = source;
        tap.m_trackId = trackId;
        tap.m_bus = bus;
        tap.m_analysisPoint = point;
        tap.m_instrumentType = instrument;
        tap.m_profileId = instrument == MBoxInstrumentType::Unknown ? generic : profiles.findDefaultProfileId (instrument, point);

        if (tap.m_profileId == 0)
            tap.m_profileId = generic;

        tap.m_sourceName = name.toStdString();
        taps.push_back (tap);
    };

    for (const auto& track : song.getTracks())
    {
        const auto instrument = track->getInstrumentType();

        if (track->getType() == TrackType::Physical)
        {
            add (MBoxAnalysisSourceType::PhysicalTrack, track->getId(), 1, MBoxAnalysisPoint::DIInput, instrument, track->getName());
            add (MBoxAnalysisSourceType::PhysicalTrack, track->getId(), 1, MBoxAnalysisPoint::PostBankSlot, instrument, track->getName());

            for (int bus = 1; bus <= numberOfMixBus; ++bus)
                add (MBoxAnalysisSourceType::PhysicalTrack, track->getId(), bus, MBoxAnalysisPoint::PostTrackInserts, instrument, track->getName());
        }
        else if (track->getType() == TrackType::Audio)
        {
            add (MBoxAnalysisSourceType::AudioTrack, track->getId(), 1, MBoxAnalysisPoint::WAVSource, instrument, track->getName());

            for (int bus = 1; bus <= numberOfMixBus; ++bus)
                add (MBoxAnalysisSourceType::AudioTrack, track->getId(), bus, MBoxAnalysisPoint::PostTrackInserts, instrument, track->getName());
        }
    }

    for (int bus = 1; bus <= numberOfMixBus; ++bus)
        add (MBoxAnalysisSourceType::Master, 0, bus, MBoxAnalysisPoint::PostMasterInserts, MBoxInstrumentType::MixBus,
             "Master " + juce::String (bus));

    return taps;
}

void MBoxAnalyzer::addDefaultCrossTrack (MBoxAnalysisConfiguration& configuration)
{
    configuration.m_crossTrack.clear();
    std::vector<const MBoxAnalysisTapConfiguration*> sources;

    for (const auto& tap : configuration.m_taps)
        if (tap.m_tapId != 0 && tap.m_bus == 1 && tap.m_analysisPoint == MBoxAnalysisPoint::PostTrackInserts)
            sources.push_back (&tap);

    for (size_t a = 0; a < sources.size(); ++a)
    {
        for (size_t b = a + 1; b < sources.size(); ++b)
        {
            MBoxCrossTrackAnalysisConfiguration x;
            x.m_name = sources[a]->m_sourceName + " / " + sources[b]->m_sourceName;
            x.m_sourceTapIds = { sources[a]->m_tapId, sources[b]->m_tapId };
            configuration.m_crossTrack.push_back (std::move (x));
        }
    }
}

MBoxAnalysisConfiguration MBoxAnalyzer::makeDefaultConfiguration (const juce::String& playlist, const MBoxSong& song)
{
    MBoxAnalysisConfiguration configuration;
    configuration.m_playlistName = playlist.toStdString();
    configuration.m_songName = song.getName().toStdString();
    configuration.m_start = song.getLeftLocator().toString();
    configuration.m_end = song.getRightLocator().toString();
    configuration.m_aggregations = {
        { MBoxAnalysisAggregationMode::TimeInterval, 0.25, MBoxAggregationUnit::Seconds, true, true, false },
        { MBoxAnalysisAggregationMode::Measure, 1.0, MBoxAggregationUnit::Measures, true, true, false },
        { MBoxAnalysisAggregationMode::CompleteRange, 0.0, MBoxAggregationUnit::None, true, true, true },
    };

    for (const auto& tap : getAvailableTaps (song))
        if (tap.m_bus == 1)
            configuration.m_taps.push_back (tap);

    return configuration;
}
