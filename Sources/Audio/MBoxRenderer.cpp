#include "MBoxRenderer.h"

#include <cmath>
#include <thread>

namespace
{
    constexpr float minusThreeDb = 0.70710678f;

    // Raises a peak meter (single writer: the audio thread)
    void raisePeak (std::atomic<float>& meter, float peak) noexcept
    {
        if (peak > meter.load (std::memory_order_relaxed))
            meter.store (peak, std::memory_order_relaxed);
    }

    // Moves a value towards a target by at most maxStep
    float approach (float current, float target, float maxStep) noexcept
    {
        return current < target ? juce::jmin (target, current + maxStep) : juce::jmax (target, current - maxStep);
    }

    // Constant-power pan for a mono source: -3 dB on each side at the centre
    std::pair<float, float> panGains (float balance) noexcept
    {
        const auto angle = (balance + 1.0f) * juce::MathConstants<float>::pi * 0.25f;
        return { std::cos (angle), std::sin (angle) };
    }

    // Balance for a stereo source: turning towards one side lowers the other
    std::pair<float, float> balanceGains (float balance) noexcept
    {
        return { balance > 0.0f ? 1.0f - balance : 1.0f, balance < 0.0f ? 1.0f + balance : 1.0f };
    }

    // A device channel from offset on, nullptr when out of range or unavailable
    const float* channelAt (const float* const* channels, int numChannels, int channel, int offset) noexcept
    {
        return juce::isPositiveAndBelow (channel, numChannels) && channels[channel] != nullptr ? channels[channel] + offset : nullptr;
    }

    // Copies a player's device input into mono (cleared), crossfading from the previous input
    // over fadeFrames after a switch
    void readPlayerInput (MBoxPlayerStrip& strip, const float* const* inputs, int numInputs, int offset,
                          float* mono, int numFrames, int fadeFrames) noexcept
    {
        if (const auto wanted = strip.m_input.load (std::memory_order_relaxed); wanted != strip.m_currentInput)
        {
            strip.m_previousInput = strip.m_currentInput;
            strip.m_currentInput = wanted;
            strip.m_inputFadeRemaining = fadeFrames;
        }

        if (const auto* input = channelAt (inputs, numInputs, strip.m_currentInput, offset))
            juce::FloatVectorOperations::copy (mono, input, numFrames);

        if (strip.m_inputFadeRemaining <= 0)
            return;

        const auto* previous = channelAt (inputs, numInputs, strip.m_previousInput, offset);

        for (int i = 0; i < numFrames && strip.m_inputFadeRemaining > 0; ++i, --strip.m_inputFadeRemaining)
        {
            const auto out = (float) strip.m_inputFadeRemaining / (float) fadeFrames;
            mono[i] = mono[i] * (1.0f - out) + (previous != nullptr ? previous[i] * out : 0.0f);
        }
    }

    // Adds mono (times gain) to a player's DI output, crossfading from the previous output over
    // fadeFrames after a switch
    void writePlayerDI (MBoxPlayerStrip& strip, float* const* outputs, int numOutputs, int offset,
                        const float* mono, const float* gain, int numFrames, int fadeFrames) noexcept
    {
        if (const auto wanted = strip.m_diOutput.load (std::memory_order_relaxed); wanted != strip.m_currentDIOutput)
        {
            strip.m_previousDIOutput = strip.m_currentDIOutput;
            strip.m_currentDIOutput = wanted;
            strip.m_diFadeRemaining = fadeFrames;
        }

        auto* output = const_cast<float*> (channelAt (outputs, numOutputs, strip.m_currentDIOutput, offset));

        if (strip.m_diFadeRemaining <= 0)
        {
            if (output != nullptr)
                juce::FloatVectorOperations::addWithMultiply (output, mono, gain, numFrames);

            return;
        }

        auto* previous = const_cast<float*> (channelAt (outputs, numOutputs, strip.m_previousDIOutput, offset));

        for (int i = 0; i < numFrames; ++i)
        {
            const auto out = strip.m_diFadeRemaining > 0 ? (float) strip.m_diFadeRemaining-- / (float) fadeFrames : 0.0f;
            const auto sample = mono[i] * gain[i];

            if (output != nullptr)
                output[i] += sample * (1.0f - out);

            if (previous != nullptr && previous != output)
                previous[i] += sample * out;
        }
    }
}

//==============================================================================
MBoxRenderer::MBoxRenderer()
{
    for (int bus = 1; bus <= numberOfMixBus; ++bus)
    {
        const MBoxMixBus defaults (bus);
        setBus (bus, defaults.getOutputs(), 0.0, 0.0, 0.0);
    }

    prepare (supportedSampleRate);
}

MBoxRenderer::~MBoxRenderer() = default;

void MBoxRenderer::prepare (double sampleRate)
{
    m_sampleRate = sampleRate;
    m_fadeFrames = juce::jmax (1, (int) std::lround (transportFadeSeconds * sampleRate));
    m_busBuffers.setSize (numberOfMixBus * 2, maxChunkSize);
    m_trackBuffer.setSize (2, maxChunkSize);
    m_insertBuffer.setSize (2, maxChunkSize);
    m_clickBuffer.setSize (1, maxChunkSize);
    m_gainBuffer.setSize (2, maxChunkSize);
    m_clickSounds = std::make_unique<MBoxClickSounds> (sampleRate);
}

//==============================================================================
// Message thread
//==============================================================================
void MBoxRenderer::publish (std::unique_ptr<MBoxPlaylistPlayer> player)
{
    JUCE_ASSERT_MESSAGE_THREAD

    if (m_published != nullptr)
        m_retired.push_back (std::move (m_published));

    // Unloading publishes an empty player: a null pointer would read as "nothing pending"
    m_published = player != nullptr ? std::move (player) : std::make_unique<MBoxPlaylistPlayer>();
    m_published->m_generation = m_nextGeneration++;
    m_pending.store (m_published.get());
    collectGarbage();
}

void MBoxRenderer::collectGarbage()
{
    const auto processed = m_processedBlocks.load();
    m_replacedPlans.erase (std::remove_if (m_replacedPlans.begin(), m_replacedPlans.end(),
                                           [&] (const auto& entry) { return processed > entry.second; }),
                           m_replacedPlans.end());

    // A retired player can be freed once the audio thread has acknowledged a newer one
    const auto acknowledged = m_acknowledgedGeneration.load();

    m_retired.erase (std::remove_if (m_retired.begin(), m_retired.end(),
                                     [&] (const auto& player) { return player->m_generation < acknowledged; }),
                     m_retired.end());
}

// False when the FIFO is full (63 commands waiting: the audio callback isn't running)
bool MBoxRenderer::pushCommand (CommandType type, int value, std::int64_t frame)
{
    const auto scope = m_commandFifo.write (1);

    if (scope.blockSize1 > 0)
    {
        m_commands[(size_t) scope.startIndex1] = { type, value, frame };
        return true;
    }

    if (scope.blockSize2 > 0)
    {
        m_commands[(size_t) scope.startIndex2] = { type, value, frame };
        return true;
    }

    return false;
}

bool MBoxRenderer::play()                       { return pushCommand (CommandType::Play); }
bool MBoxRenderer::pause()                      { return pushCommand (CommandType::Pause); }
bool MBoxRenderer::stop()                       { return pushCommand (CommandType::Stop); }
bool MBoxRenderer::playFrom (std::int64_t frame) { return pushCommand (CommandType::PlayFrom, 0, frame); }
bool MBoxRenderer::selectSong (int songIndex)   { return pushCommand (CommandType::SelectSong, songIndex); }
bool MBoxRenderer::playAnalysis()               { return pushCommand (CommandType::PlayAnalysis); }

// A replaced plan is released once a block that started after the replacement has ended: any
// block that could still use it started before, and the counter moves past it when it ends.
void MBoxRenderer::setCapturePlan (MBoxAnalysisCapturePlan* plan) noexcept
{
    JUCE_ASSERT_MESSAGE_THREAD

    auto* previous = m_requestedPlan.exchange (plan);

    if (previous != nullptr && previous != plan)
        m_replacedPlans.emplace_back (previous, m_processedBlocks.load());
}

bool MBoxRenderer::isCapturePlanReleased (const MBoxAnalysisCapturePlan* plan) const noexcept
{
    if (plan == nullptr || m_requestedPlan.load() == plan)
        return plan == nullptr;

    const auto processed = m_processedBlocks.load();

    for (const auto& [replaced, token] : m_replacedPlans)
        if (replaced == plan && processed <= token)
            return false;

    return true;
}

void MBoxRenderer::setBus (int bus, std::pair<int, int> outputs, double masterVolumeDb, double masterBalance, double metronomeVolumeDb,
                           bool metronomeOn)
{
    if (bus < 1 || bus > numberOfMixBus)
        return;

    auto& settings = m_buses[(size_t) bus - 1];
    settings.m_left = outputs.first;
    settings.m_right = outputs.second;
    settings.m_masterGain = volumeDbToGain (masterVolumeDb);
    settings.m_masterBalance = (float) juce::jlimit (-1.0, 1.0, masterBalance);
    settings.m_metronomeGain = metronomeOn ? volumeDbToGain (metronomeVolumeDb) : 0.0f;
}

float MBoxRenderer::takeMasterPeak (int bus) noexcept
{
    return bus >= 1 && bus <= numberOfMixBus ? m_buses[(size_t) bus - 1].m_masterPeak.exchange (0.0f) : 0.0f;
}

float MBoxRenderer::takeMetronomePeak (int bus) noexcept
{
    return bus >= 1 && bus <= numberOfMixBus ? m_buses[(size_t) bus - 1].m_metronomePeak.exchange (0.0f) : 0.0f;
}

float MBoxRenderer::takeInputPeak (int input) noexcept
{
    return juce::isPositiveAndBelow (input, maxMeteredInputs) ? m_inputPeaks[(size_t) input].exchange (0.0f) : 0.0f;
}

// The reader side of the sequence lock: retries while the audio thread is writing, or wrote
// in between (a few attempts at most in practice; it yields if the writer was preempted)
MBoxRenderer::Status MBoxRenderer::getStatus() const noexcept
{
    for (int attempt = 0;; ++attempt)
    {
        const auto before = m_statusSequence.load (std::memory_order_acquire);

        if ((before & 1u) == 0)
        {
            const Status status { (TransportState) m_reportedState.load (std::memory_order_relaxed),
                                  m_reportedSongIndex.load (std::memory_order_relaxed),
                                  m_reportedPosition.load (std::memory_order_relaxed) };
            std::atomic_thread_fence (std::memory_order_acquire);

            if (m_statusSequence.load (std::memory_order_relaxed) == before)
                return status;
        }

        if (attempt >= 16)
            std::this_thread::yield();
    }
}

// Audio thread: the writer side, wait-free
void MBoxRenderer::publishStatus() noexcept
{
    const auto sequence = m_statusSequence.load (std::memory_order_relaxed);
    m_statusSequence.store (sequence + 1, std::memory_order_relaxed);
    std::atomic_thread_fence (std::memory_order_release);

    m_reportedState.store ((int) m_state, std::memory_order_relaxed);
    m_reportedSongIndex.store (m_songIndex, std::memory_order_relaxed);
    m_reportedPosition.store (m_position, std::memory_order_relaxed);

    m_statusSequence.store (sequence + 2, std::memory_order_release);
}

//==============================================================================
// Audio thread: commands and transport
//==============================================================================
// Takes the pending player, if any. One that doesn't share the running parts while audio
// sounds waits for the swap fade-out to reach silence (it's called again before each chunk).
void MBoxRenderer::takePublishedPlayer() noexcept
{
    // Only the audio thread empties m_pending, so a player seen here is still there below
    auto* pending = m_pending.load (std::memory_order_acquire);

    if (pending == nullptr)
        return;

    if (m_swapFadingOut)
    {
        if (m_swapGain > 0.0f)
            return;
    }
    else if (m_active != nullptr && isSounding() && ! sharesRunningParts (*pending))
    {
        m_swapFadingOut = true;
        return;
    }

    // The latest one: a newer publish during the fade replaced the one seen first
    m_swapFadingOut = false;
    swapInPlayer (m_pending.exchange (nullptr));
}

// Whether anything is heard from the active player: the transport playing, or a monitored input
bool MBoxRenderer::isSounding() const noexcept
{
    if (m_state == TransportState::Playing)
        return true;

    for (const auto& [id, strip] : m_active->m_strips)
        if (strip->m_monitor.isRunning())
            return true;

    return false;
}

// A single-song rebuild shares the strips and master chains with the running player; a full
// build (or an unload) has new, cold ones
bool MBoxRenderer::sharesRunningParts (const MBoxPlaylistPlayer& player) const noexcept
{
    if (player.m_masterChains != m_active->m_masterChains)
        return false;

    for (const auto& [id, strip] : m_active->m_strips)
        if (const auto found = player.m_strips.find (id); found != player.m_strips.end() && found->second != strip)
            return false;

    return true;
}

// Multiplies the chunk just rendered by the swap fade, moving it towards silence while a
// pending player waits, and back to full level otherwise
void MBoxRenderer::applySwapGain (float* const* outputs, int numOutputs, int offset, int numFrames) noexcept
{
    const auto target = m_swapFadingOut ? 0.0f : 1.0f;

    if (juce::exactlyEqual (m_swapGain, 1.0f) && juce::exactlyEqual (target, 1.0f))
        return;

    const auto step = 1.0f / (float) m_fadeFrames;
    auto gain = m_swapGain;

    for (int ch = 0; ch < numOutputs; ++ch)
    {
        if (outputs[ch] == nullptr)
            continue;

        auto* samples = outputs[ch] + offset;
        gain = m_swapGain;

        for (int i = 0; i < numFrames; ++i)
        {
            gain = approach (gain, target, step);
            samples[i] *= gain;
        }
    }

    if (numOutputs == 0)
        for (int i = 0; i < numFrames; ++i)
            gain = approach (gain, target, step);

    m_swapGain = gain;
}

void MBoxRenderer::swapInPlayer (MBoxPlaylistPlayer* player) noexcept
{
    m_active = player;
    m_flushSong = nullptr;  // the stopped song's chains belong to the old player
    m_flushRemaining = 0;
    m_acknowledgedGeneration.store (player->m_generation);
    interruptAnalysis (MBoxAnalysisCapturePlan::PlayerChanged);

    if (m_active->m_songs.empty())
    {
        if (m_state != TransportState::Stopped)
            queueMidi (allNotesOff, nullptr, 0);

        m_state = TransportState::Stopped;
        m_songIndex = 0;
        m_position = 0;
        m_gain = m_targetGain = 0.0f;
        return;
    }

    if (m_songIndex >= (int) m_active->m_songs.size())
    {
        if (m_state != TransportState::Stopped)
            queueMidi (allNotesOff, nullptr, 0);

        m_songIndex = 0;
        m_state = TransportState::Stopped;
        m_gain = m_targetGain = 0.0f;
    }

    if (m_state == TransportState::Stopped)
        m_position = m_active->m_songs[(size_t) m_songIndex]->m_leftFrame;
}

void MBoxRenderer::handleCommands() noexcept
{
    const auto scope = m_commandFifo.read (m_commandFifo.getNumReady());

    auto handle = [this] (const Command& command)
    {
        const bool hasSongs = m_active != nullptr && ! m_active->m_songs.empty();

        // Stop ends an analysis capture early, keeping what was captured (once past the analysis
        // start: during the count-in nothing is). Any other transport command interrupts it.
        if (command.m_type == CommandType::Stop && m_analysisActive && m_plan != nullptr && m_position > m_plan->m_returnFrame)
        {
            m_plan->m_stoppedAt.store (m_position);
            m_plan->m_finished.store (true);   // after the last push, and after m_stoppedAt
            m_analysisActive = false;
        }
        else if (command.m_type != CommandType::PlayAnalysis)
        {
            interruptAnalysis (MBoxAnalysisCapturePlan::Transport);
        }

        switch (command.m_type)
        {
            case CommandType::Play:
                if (! hasSongs)
                    break;

                if (m_state == TransportState::Stopped)
                {
                    const auto& song = *m_active->m_songs[(size_t) m_songIndex];
                    m_position = song.m_leftFrame - song.getPreRollFrames();
                    m_gain = 0.0f;
                    clearDelays (song, true, true);
                    transportJumped();
                }
                else if (m_state == TransportState::Paused)
                {
                    // The song resumes where it paused; the live inputs' delayed audio is old
                    clearDelays (*m_active->m_songs[(size_t) m_songIndex], false, true);
                }

                m_state = TransportState::Playing;
                m_targetGain = 1.0f;
                m_afterFade = AfterFade::Nothing;
                m_pendingSongIndex = -1;
                break;

            case CommandType::PlayFrom:
                if (! hasSongs)
                    break;

                m_pendingSongIndex = -1;

                if (m_state == TransportState::Playing)
                {
                    m_playFromFrame = command.m_frame;
                    startFadeOut (AfterFade::PlayFrom);
                }
                else
                {
                    startPlayingFrom (command.m_frame);
                }
                break;

            case CommandType::Pause:
                if (m_state == TransportState::Playing)
                    startFadeOut (AfterFade::Pause);
                break;

            case CommandType::Stop:
                if (m_state == TransportState::Playing)
                {
                    startFadeOut (AfterFade::Stop);
                }
                else if (m_state == TransportState::Paused)
                {
                    m_afterFade = AfterFade::Stop;
                    finishFadeOut();
                }
                break;

            case CommandType::PlayAnalysis:
                if (! hasSongs || m_plan == nullptr)
                    break;

                if (m_plan->m_playerGeneration != m_active->m_generation || m_plan->m_songIndex != m_songIndex)
                {
                    m_plan->m_interruption.store (MBoxAnalysisCapturePlan::InvalidPlan);
                    break;
                }

                m_pendingSongIndex = -1;

                if (m_state == TransportState::Playing)
                    startFadeOut (AfterFade::PlayAnalysis);
                else
                    startAnalysisPlayback();
                break;

            case CommandType::SelectSong:
                if (! hasSongs || ! juce::isPositiveAndBelow (command.m_value, (int) m_active->m_songs.size()))
                    break;

                m_pendingSongIndex = command.m_value;

                if (m_state == TransportState::Playing)
                {
                    startFadeOut (AfterFade::Stop);
                }
                else
                {
                    m_afterFade = AfterFade::Stop;
                    finishFadeOut();
                }
                break;
        }
    };

    for (int i = 0; i < scope.blockSize1; ++i)  handle (m_commands[(size_t) (scope.startIndex1 + i)]);
    for (int i = 0; i < scope.blockSize2; ++i)  handle (m_commands[(size_t) (scope.startIndex2 + i)]);
}

// Starts playing the current song at a frame, fading in. The count-in plays only from the left locator.
void MBoxRenderer::startPlayingFrom (std::int64_t frame) noexcept
{
    const auto& song = *m_active->m_songs[(size_t) m_songIndex];
    m_position = frame == song.m_leftFrame ? frame - song.getPreRollFrames() : frame;
    m_gain = 0.0f;
    m_state = TransportState::Playing;
    m_targetGain = 1.0f;
    m_afterFade = AfterFade::Nothing;
    clearDelays (song, true, true);
    transportJumped();
}

// Every path is delayed by the playlist latency, so what is heard lags m_position by it: the
// song ends once its right locator has been heard (its 10 ms fade-out included), not when
// m_position reaches it, which would cut the end still in the delay lines.
std::int64_t MBoxRenderer::getSongEndFrame (const MBoxSongPlayer& song) const noexcept
{
    return song.m_rightFrame + m_active->m_totalLatency;
}

// After the playhead jumped, the compensation delays hold audio from elsewhere (the song's
// last stop, or its previous play); they would sound before the new audio comes through.
// A monitored input kept running, so its delays are current: clearing them would cut it.
void MBoxRenderer::clearDelays (const MBoxSongPlayer& song, bool tracks, bool liveInputs) noexcept
{
    for (const auto& track : song.m_tracks)
    {
        if (track.m_strip != nullptr && track.m_strip->m_monitor.m_currentGain > 0.0f)
            continue;

        if (tracks)
            for (const auto& inserts : track.m_inserts)
                inserts->clearDelay();

        if (liveInputs && track.m_strip != nullptr)
            track.m_strip->m_liveInput.clearDelays();
    }
}

// Once stopped, the chains of the song that played run on silence for their latency plus tail
// (see flushChains), so what their plugins hold isn't heard at the next play
void MBoxRenderer::startFlush() noexcept
{
    m_flushSong = nullptr;
    m_flushRemaining = 0;

    if (m_active == nullptr || ! juce::isPositiveAndBelow (m_songIndex, (int) m_active->m_songs.size()))
        return;

    const auto& song = *m_active->m_songs[(size_t) m_songIndex];
    int frames = 0;

    for (const auto& track : song.m_tracks)
    {
        if (track.m_strip != nullptr)
            frames = juce::jmax (frames, track.m_strip->m_liveInput.getFlushFrames());

        for (const auto& inserts : track.m_inserts)
            if (inserts != nullptr)
                frames = juce::jmax (frames, inserts->getFlushFrames());
    }

    if (frames > 0)
    {
        m_flushSong = &song;
        m_flushRemaining = frames;
    }
}

// Stopped: runs the flushed song's chains that aren't heard on silence, discarding their
// output. A monitored input is left alone: it is heard, through the current song's track.
// Bounded: at most every chain of one song, for at most 10 s plus latency.
void MBoxRenderer::flushChains (int numFrames) noexcept
{
    if (m_flushSong == nullptr)
        return;

    if (m_state != TransportState::Stopped || m_flushRemaining <= 0)
    {
        m_flushSong = nullptr;
        m_flushRemaining = 0;
        return;
    }

    const bool isCurrentSong = m_flushSong == m_active->m_songs[(size_t) m_songIndex].get();

    for (const auto& track : m_flushSong->m_tracks)
    {
        if (track.m_type == TrackType::Midi || track.m_type == TrackType::Dmx)
            continue;

        const bool monitored = track.m_strip != nullptr && track.m_strip->m_monitor.isRunning();

        if (track.m_strip != nullptr && ! monitored)
            track.m_strip->m_liveInput.processSilence (numFrames);

        // renderSegment runs a monitored track's inserts in the current song
        if (monitored && isCurrentSong)
            continue;

        for (const auto& inserts : track.m_inserts)
        {
            if (inserts == nullptr || inserts->getNumPlugins() == 0)
                continue;

            m_insertBuffer.clear (0, numFrames);
            inserts->process (m_insertBuffer.getArrayOfWritePointers(), numFrames);
        }
    }

    m_flushRemaining -= numFrames;
}

void MBoxRenderer::startFadeOut (AfterFade action) noexcept
{
    m_targetGain = 0.0f;
    m_afterFade = action;
}

// Called when a fade-out has reached silence: pause in place, or stop at the left locator
// (of the newly selected song, when a selection was waiting)
void MBoxRenderer::finishFadeOut() noexcept
{
    m_gain = m_targetGain = 0.0f;
    queueMidi (allNotesOff, nullptr, 0);

    if (m_afterFade == AfterFade::PlayFrom)
    {
        startPlayingFrom (m_playFromFrame);
        return;
    }

    if (m_afterFade == AfterFade::PlayAnalysis)
    {
        startAnalysisPlayback();
        return;
    }

    // After an analysis: wait paused at its start, with nothing stale in the delays
    if (m_afterFade == AfterFade::PauseAtAnalysisStart)
    {
        m_state = TransportState::Paused;
        m_position = m_analysisReturnFrame;
        m_afterFade = AfterFade::Nothing;

        if (m_active != nullptr && juce::isPositiveAndBelow (m_songIndex, (int) m_active->m_songs.size()))
            clearDelays (*m_active->m_songs[(size_t) m_songIndex], true, true);

        transportJumped();
        return;
    }

    if (m_afterFade == AfterFade::Pause)
    {
        m_state = TransportState::Paused;
    }
    else
    {
        // The song that played (or paused) empties its plugins; already stopped, it was done
        if (m_state != TransportState::Stopped)
            startFlush();

        m_state = TransportState::Stopped;

        if (m_pendingSongIndex >= 0)
            m_songIndex = m_pendingSongIndex;

        m_pendingSongIndex = -1;

        if (m_active != nullptr && juce::isPositiveAndBelow (m_songIndex, (int) m_active->m_songs.size()))
            m_position = m_active->m_songs[(size_t) m_songIndex]->m_leftFrame;
    }

    m_afterFade = AfterFade::Nothing;
}

// Starts the capture plan's playback: from its start frame (count-in and pre-roll before the
// analysis start), capturing until its stop frame
void MBoxRenderer::startAnalysisPlayback() noexcept
{
    if (m_plan == nullptr || m_active == nullptr || ! juce::isPositiveAndBelow (m_songIndex, (int) m_active->m_songs.size())
        || m_plan->m_playerGeneration != m_active->m_generation || m_plan->m_songIndex != m_songIndex)
    {
        if (m_plan != nullptr)
            m_plan->m_interruption.store (MBoxAnalysisCapturePlan::InvalidPlan);

        m_afterFade = AfterFade::Nothing;
        return;
    }

    const auto& song = *m_active->m_songs[(size_t) m_songIndex];
    m_position = m_plan->m_playStartFrame;
    m_gain = 0.0f;
    m_state = TransportState::Playing;
    m_targetGain = 1.0f;
    m_afterFade = AfterFade::Nothing;
    m_pendingSongIndex = -1;
    clearDelays (song, true, true);
    transportJumped();
    m_analysisActive = true;
    m_plan->m_started.store (true);
}

void MBoxRenderer::interruptAnalysis (MBoxAnalysisCapturePlan::Interruption reason) noexcept
{
    if (m_analysisActive && m_plan != nullptr)
        m_plan->m_interruption.store (reason);

    m_analysisActive = false;
}

const MBoxAnalysisCapturePlan::TrackTaps* MBoxRenderer::getTrackTaps (size_t trackIndex) const noexcept
{
    return m_plan != nullptr && trackIndex < m_plan->m_tracks.size() ? &m_plan->m_tracks[trackIndex] : nullptr;
}

void MBoxRenderer::captureTo (MBoxAnalysisTap* tap, const float* const* channels, int numFrames, int offset, int bank, int slot) noexcept
{
    if (tap != nullptr)
        tap->capture (channels, numFrames, m_position, m_absoluteFrame + (std::uint64_t) offset, m_transportGeneration, bank, slot);
}

// The right locator has been heard (see getSongEndFrame)
void MBoxRenderer::handleSongEnd() noexcept
{
    const auto& song = *m_active->m_songs[(size_t) m_songIndex];
    const bool hasNext = m_songIndex + 1 < (int) m_active->m_songs.size();

    if (song.m_endSongAction == EndSongAction::Continue && hasNext)
    {
        const auto& next = *m_active->m_songs[(size_t) m_songIndex + 1];
        m_position = next.m_leftFrame - next.getPreRollFrames() - song.m_endDelayFrames;
        ++m_songIndex;
        clearDelays (next, true, false);   // the live inputs carry on
        transportJumped();
    }
    else
    {
        startFadeOut (AfterFade::Stop);
    }
}

//==============================================================================
// Tuner (message thread)
//==============================================================================
void MBoxRenderer::setTunerInput (int input) noexcept
{
    // Whatever another input left in the FIFO isn't this one's. The audio thread may still
    // write a block of the previous input after this; the detector shrugs it off.
    if (m_tunerInput.exchange (input) != input)
        drainTuner ([] (const float*, int) {});
}

//==============================================================================
// Audio thread: rendering
//==============================================================================
void MBoxRenderer::process (const float* const* inputs, int numInputs, float* const* outputs, int numOutputs, int numFrames) noexcept
{
    // Tails, compensation rings and gain ramps decaying on silence reach denormals, which are
    // very slow on x86: flush them to zero for the whole block (plugins included)
    const juce::ScopedNoDenormals noDenormals;

    // The capture plan for this block. A different plan (or none) ends a running capture.
    if (auto* plan = m_requestedPlan.load(); plan != m_plan)
    {
        m_analysisActive = false;
        m_plan = plan;
    }

    takePublishedPlayer();
    handleCommands();

    // Raw input meters, before the tuner hides its input
    for (int ch = 0; ch < juce::jmin (numInputs, maxMeteredInputs); ++ch)
    {
        if (const auto* input = inputs[ch]; input != nullptr && numFrames > 0)
        {
            const auto range = juce::FloatVectorOperations::findMinAndMax (input, numFrames);
            raisePeak (m_inputPeaks[(size_t) ch], juce::jmax (-range.getStart(), range.getEnd()));
        }
    }

    // The tuner takes its input for itself: everyone else reads that channel as silence (nullptr)
    if (const auto tuner = m_tunerInput.load(); juce::isPositiveAndBelow (tuner, numInputs) && numInputs <= maxTunerInputs)
    {
        if (const auto* input = inputs[tuner])
        {
            const auto scope = m_tunerFifo.write (juce::jmin (numFrames, m_tunerFifo.getFreeSpace()));

            if (scope.blockSize1 > 0)
                std::copy (input, input + scope.blockSize1, m_tunerSamples.data() + scope.startIndex1);

            if (scope.blockSize2 > 0)
                std::copy (input + scope.blockSize1, input + scope.blockSize1 + scope.blockSize2, m_tunerSamples.data() + scope.startIndex2);
        }

        std::copy (inputs, inputs + numInputs, m_tunerInputPointers.begin());
        m_tunerInputPointers[(size_t) tuner] = nullptr;
        inputs = m_tunerInputPointers.data();
    }

    for (int ch = 0; ch < numOutputs; ++ch)
        if (outputs[ch] != nullptr)
            juce::FloatVectorOperations::clear (outputs[ch], numFrames);

    for (int offset = 0; offset < numFrames;)
    {
        // A player waiting for the swap fade-out is taken as soon as it reached silence
        if (offset > 0)
            takePublishedPlayer();

        auto length = juce::jmin (maxChunkSize, numFrames - offset);

        // During the swap fade-out, chunks end where it reaches silence
        if (m_swapFadingOut)
            length = juce::jmin (length, juce::jmax (1, (int) std::ceil (m_swapGain * (float) m_fadeFrames)));

        processChunk (inputs, numInputs, outputs, numOutputs, offset, length);
        applySwapGain (outputs, numOutputs, offset, length);
        offset += length;
    }

    updateDmx (numFrames);
    publishStatus();

    if (m_analysisActive)
        m_plan->m_position.store (m_position);

    m_absoluteFrame += (std::uint64_t) numFrames;
    m_processedBlocks.fetch_add (1);   // last: the plan isn't used after this
}

// Splits a chunk at the song end (the right locator, heard), so it is handled on the exact frame
void MBoxRenderer::processChunk (const float* const* inputs, int numInputs, float* const* outputs, int numOutputs,
                                 int offset, int numFrames) noexcept
{
    while (numFrames > 0)
    {
        if (m_active == nullptr || m_active->m_songs.empty())
            return;

        auto& song = *m_active->m_songs[(size_t) m_songIndex];

        // Stopped or paused: the position holds, and only the monitored inputs sound
        if (m_state != TransportState::Playing)
        {
            renderSegment (song, inputs, numInputs, outputs, numOutputs, offset, numFrames);
            flushChains (numFrames);
            return;
        }

        // An analysis playback ends at its own stop frame, not at the song end
        const auto endFrame = m_analysisActive ? m_plan->m_stopFrame : getSongEndFrame (song);

        if (m_position >= endFrame && m_targetGain > 0.0f)
        {
            if (m_analysisActive)
            {
                // Everything in range has been captured: publish that after the last push
                m_analysisReturnFrame = m_plan->m_returnFrame;
                m_plan->m_finished.store (true);
                m_analysisActive = false;
                startFadeOut (AfterFade::PauseAtAnalysisStart);
            }
            else
            {
                handleSongEnd();
            }

            continue;
        }

        auto segment = numFrames;

        if (m_position < endFrame)
            segment = (int) juce::jmin ((std::int64_t) numFrames, endFrame - m_position);

        renderSegment (song, inputs, numInputs, outputs, numOutputs, offset, segment);
        m_position += segment;
        offset += segment;
        numFrames -= segment;

        if (m_afterFade != AfterFade::Nothing && m_gain <= 0.0f)
            finishFadeOut();
    }
}

void MBoxRenderer::renderSegment (MBoxSongPlayer& song, const float* const* inputs, int numInputs,
                                  float* const* outputs, int numOutputs, int offset, int numFrames) noexcept
{
    m_busBuffers.clear (0, numFrames);

    // Not playing, only the monitored inputs are processed (the transport gain is 0 then)
    const bool playing = m_state == TransportState::Playing;
    auto* transportGain = m_gainBuffer.getWritePointer (0);
    fillTransportGain (transportGain, numFrames);

    std::array<bool, numberOfMixBus> soloActive {};

    for (const auto& track : song.m_tracks)
        for (size_t bus = 0; bus < soloActive.size(); ++bus)
            soloActive[bus] = soloActive[bus] || track.m_mix[bus]->m_solo.load (std::memory_order_relaxed);

    // MIDI goes out as it is heard, like the clicks
    const auto heard = m_position - m_active->m_totalLatency;

    if (playing && m_midiChasePending)
    {
        m_midiChasePending = false;
        chaseMidi (song, heard);
    }

    // The capture plan's taps, while an analysis playback runs
    const auto capturing = playing && m_analysisActive;

    for (size_t trackIndex = 0; trackIndex < song.m_tracks.size(); ++trackIndex)
    {
        auto& track = song.m_tracks[trackIndex];
        const auto* taps = capturing ? getTrackTaps (trackIndex) : nullptr;
        int bank = 0, slot = 0;

        // No audio: MIDI is queued, DMX is evaluated by updateDmx()
        if (playing && track.m_type == TrackType::Midi)
            queueMidiEvents (track, heard, numFrames);

        if (track.m_type == TrackType::Midi || track.m_type == TrackType::Dmx)
            continue;

        if (! playing && (track.m_strip == nullptr || ! track.m_strip->m_monitor.isRunning()))
            continue;

        // The transport fade, applied after the inserts. A monitored input ignores it: it
        // sounds whether playing or not, so its gain is the larger of the two.
        const float* gain = transportGain;

        if (track.m_strip != nullptr)
        {
            auto* trackGain = m_gainBuffer.getWritePointer (1);
            fillMonitorGain (track.m_strip->m_monitor, transportGain, trackGain, numFrames);
            gain = trackGain;
        }

        m_trackBuffer.clear (0, numFrames);
        auto* mono = m_trackBuffer.getWritePointer (0);

        switch (track.m_type)
        {
            case TrackType::Audio:
                renderClip (song, track, numFrames);

                if (taps != nullptr)
                    captureTo (taps->m_wavSource, m_trackBuffer.getArrayOfReadPointers(), numFrames, offset, 0, 0);
                break;

            case TrackType::Physical:
            {
                if (track.m_strip != nullptr)
                    readPlayerInput (*track.m_strip, inputs, numInputs, offset, mono, numFrames, m_fadeFrames);

                const auto slotRef = track.getSlotAt (m_position);

                if (slotRef.has_value())
                {
                    bank = slotRef->m_bank;
                    slot = slotRef->m_slot;
                }

                // The input before the slot chain processes it in place
                if (taps != nullptr)
                    captureTo (taps->m_diInput, &mono, numFrames, offset, bank, slot);

                if (track.m_strip != nullptr)
                    track.m_strip->m_liveInput.process (mono, numFrames, slotRef);

                if (taps != nullptr)
                    captureTo (taps->m_postBankSlot, &mono, numFrames, offset, bank, slot);

                if (track.m_strip != nullptr)
                    writePlayerDI (*track.m_strip, outputs, numOutputs, offset, mono, gain, numFrames, m_fadeFrames);
                break;
            }

            case TrackType::Info:
                MBoxClickSounds::render (track.m_infoClicks, m_clickSounds->getInfo (false), m_clickSounds->getInfo (true),
                                         m_position, numFrames, mono);
                break;

            case TrackType::Midi:
            case TrackType::Dmx:
                break;
        }

        for (int bus = 0; bus < numberOfMixBus; ++bus)
            mixIntoBus (track, bus, soloActive[(size_t) bus], gain, numFrames,
                        taps != nullptr ? taps->m_postInserts[(size_t) bus] : nullptr, bank, slot, offset);
    }

    // Metronome, delayed by the playlist latency like every other path
    m_clickBuffer.clear (0, numFrames);
    auto* click = m_clickBuffer.getWritePointer (0);
    const auto metronomeState = playing ? song.m_metronomeState.load (std::memory_order_relaxed) : MetronomeState::Off;

    // An analysis playback has its own count-in, before the analysis start
    const auto& countIn = m_analysisActive ? m_plan->m_countInClicks : song.m_countInClicks;

    if (metronomeState != MetronomeState::Off)
        MBoxClickSounds::render (countIn, m_clickSounds->getMetronome (false), m_clickSounds->getMetronome (true),
                                 m_position - m_active->m_totalLatency, numFrames, click);

    if (metronomeState == MetronomeState::On)
        MBoxClickSounds::render (song.m_metronomeClicks, m_clickSounds->getMetronome (false), m_clickSounds->getMetronome (true),
                                 m_position - m_active->m_totalLatency, numFrames, click);

    if (metronomeState != MetronomeState::Off)
        juce::FloatVectorOperations::multiply (click, transportGain, numFrames);

    // The master chains run while stopped too: for the monitored inputs, and so their tails
    // ring out after a stop instead of being cut
    const auto maxStep = (float) numFrames / (float) m_fadeFrames;

    for (int bus = 0; bus < numberOfMixBus; ++bus)
    {
        auto& settings = m_buses[(size_t) bus];
        auto* left = m_busBuffers.getWritePointer (bus * 2);
        auto* right = m_busBuffers.getWritePointer (bus * 2 + 1);
        const auto metronomeGain = settings.m_metronomeGain.load (std::memory_order_relaxed);

        juce::FloatVectorOperations::addWithMultiply (left, click, metronomeGain, numFrames);
        juce::FloatVectorOperations::addWithMultiply (right, click, metronomeGain, numFrames);

        if (metronomeGain > 0.0f)
        {
            const auto range = juce::FloatVectorOperations::findMinAndMax (click, numFrames);
            raisePeak (settings.m_metronomePeak, juce::jmax (-range.getStart(), range.getEnd()) * metronomeGain);
        }

        float* busChannels[] = { left, right };
        m_active->m_masterChains[(size_t) bus]->process (busChannels, numFrames);

        if (capturing)
            captureTo (m_plan->m_masters[(size_t) bus], busChannels, numFrames, offset, 0, 0);

        // Master volume and balance, both smoothed (the balance only applies to a stereo output)
        const auto startGain = settings.m_currentMasterGain;
        const auto endGain = approach (startGain, settings.m_masterGain.load (std::memory_order_relaxed), maxStep);
        settings.m_currentMasterGain = endGain;
        const auto startBalance = settings.m_currentMasterBalance;
        const auto endBalance = approach (startBalance, settings.m_masterBalance.load (std::memory_order_relaxed), maxStep);
        settings.m_currentMasterBalance = endBalance;
        const auto [startLeft, startRight] = balanceGains (startBalance);
        const auto [endLeft, endRight] = balanceGains (endBalance);

        const auto leftChannel = settings.m_left.load (std::memory_order_relaxed);
        const auto rightChannel = settings.m_right.load (std::memory_order_relaxed);

        if (! juce::isPositiveAndBelow (leftChannel, numOutputs) || outputs[leftChannel] == nullptr)
            continue;

        auto* outLeft = outputs[leftChannel] + offset;
        const bool isStereo = juce::isPositiveAndBelow (rightChannel, numOutputs) && outputs[rightChannel] != nullptr;
        auto* outRight = isStereo ? outputs[rightChannel] + offset : nullptr;
        float peak = 0.0f;

        for (int i = 0; i < numFrames; ++i)
        {
            const auto t = (float) i / (float) numFrames;
            const auto gain = startGain + (endGain - startGain) * t;

            if (isStereo)
            {
                const auto l = left[i] * gain * (startLeft + (endLeft - startLeft) * t);
                const auto r = right[i] * gain * (startRight + (endRight - startRight) * t);
                outLeft[i] += l;
                outRight[i] += r;
                peak = juce::jmax (peak, std::abs (l), std::abs (r));
            }
            else
            {
                const auto m = (left[i] + right[i]) * minusThreeDb * gain;
                outLeft[i] += m;
                peak = juce::jmax (peak, std::abs (m));
            }
        }

        raisePeak (settings.m_masterPeak, peak);
    }
}

// Copies the part of a WAV inside [left locator, right locator), with a 10 ms fade-in at the
// left locator and a 10 ms fade-out ending at the right locator
void MBoxRenderer::renderClip (const MBoxSongPlayer& song, const MBoxSongPlayer::Track& track, int numFrames) noexcept
{
    if (track.m_clip == nullptr)
        return;

    auto* left = m_trackBuffer.getWritePointer (0);
    auto* right = m_trackBuffer.getWritePointer (1);
    const auto* samples = track.m_clip->m_samples.data();
    const auto clipLength = track.m_clip->m_numFrames;
    constexpr float scale = 1.0f / 32768.0f;

    for (int i = 0; i < numFrames; ++i)
    {
        const auto frame = m_position + i;
        const auto clipFrame = frame - track.m_startFrame;

        if (frame < song.m_leftFrame || frame >= song.m_rightFrame || clipFrame < 0 || clipFrame >= clipLength)
            continue;

        const auto envelope = juce::jmin (1.0f,
                                          (float) (frame - song.m_leftFrame) / (float) m_fadeFrames,
                                          (float) (song.m_rightFrame - 1 - frame) / (float) m_fadeFrames);

        left[i]  = samples[clipFrame * 2] * scale * envelope;
        right[i] = samples[clipFrame * 2 + 1] * scale * envelope;
    }
}

// Runs a track through one bus's inserts, then adds it to the bus with its smoothed volume, its
// pan (mono sources) or balance (stereo sources), and a per-frame gain (the transport fade)
void MBoxRenderer::mixIntoBus (MBoxSongPlayer::Track& track, int busIndex, bool soloActive, const float* gainRamp,
                               int numFrames, MBoxAnalysisTap* tap, int bank, int slot, int offset) noexcept
{
    auto& mix = *track.m_mix[(size_t) busIndex];
    auto& inserts = *track.m_inserts[(size_t) busIndex];
    const auto numChannels = inserts.getNumChannels();

    for (int ch = 0; ch < numChannels; ++ch)
        m_insertBuffer.copyFrom (ch, 0, m_trackBuffer, ch, 0, numFrames);

    inserts.process (m_insertBuffer.getArrayOfWritePointers(), numFrames);

    // After the inserts, before the fader (and before the transport fade)
    captureTo (tap, m_insertBuffer.getArrayOfReadPointers(), numFrames, offset, bank, slot);

    const bool silenced = mix.m_mute.load (std::memory_order_relaxed)
                       || (soloActive && ! mix.m_solo.load (std::memory_order_relaxed));
    const auto targetGain = silenced ? 0.0f : mix.m_gain.load (std::memory_order_relaxed);
    const auto maxStep = (float) numFrames / (float) m_fadeFrames;

    const auto startGain = mix.m_currentGain;
    const auto endGain = approach (startGain, targetGain, maxStep);
    const auto startBalance = mix.m_currentBalance;
    const auto endBalance = approach (startBalance, mix.m_balance.load (std::memory_order_relaxed), maxStep);
    mix.m_currentGain = endGain;
    mix.m_currentBalance = endBalance;

    if (startGain == 0.0f && endGain == 0.0f)
        return;

    const auto [startLeft, startRight] = numChannels == 1 ? panGains (startBalance) : balanceGains (startBalance);
    const auto [endLeft, endRight] = numChannels == 1 ? panGains (endBalance) : balanceGains (endBalance);

    auto* busLeft = m_busBuffers.getWritePointer (busIndex * 2);
    auto* busRight = m_busBuffers.getWritePointer (busIndex * 2 + 1);
    const auto* sourceLeft = m_insertBuffer.getReadPointer (0);
    const auto* sourceRight = m_insertBuffer.getReadPointer (numChannels - 1);

    float peak = 0.0f;

    for (int i = 0; i < numFrames; ++i)
    {
        const auto t = (float) i / (float) numFrames;
        const auto gain = (startGain + (endGain - startGain) * t) * gainRamp[i];
        const auto l = sourceLeft[i]  * gain * (startLeft + (endLeft - startLeft) * t);
        const auto r = sourceRight[i] * gain * (startRight + (endRight - startRight) * t);
        busLeft[i]  += l;
        busRight[i] += r;
        peak = juce::jmax (peak, std::abs (l), std::abs (r));
    }

    raisePeak (mix.m_peak, peak);
}

// The play/pause/stop fade, one gain per frame, moving m_gain towards m_targetGain
void MBoxRenderer::fillTransportGain (float* gains, int numFrames) noexcept
{
    if (juce::exactlyEqual (m_gain, m_targetGain))
    {
        juce::FloatVectorOperations::fill (gains, m_gain, numFrames);
        return;
    }

    const auto step = 1.0f / (float) m_fadeFrames;

    for (int i = 0; i < numFrames; ++i)
        gains[i] = m_gain = approach (m_gain, m_targetGain, step);
}

// A physical track's gain: its monitor fade (moved towards on or off), or the transport fade
// when that's higher
void MBoxRenderer::fillMonitorGain (MBoxMonitorState& monitor, const float* transportGain, float* gains, int numFrames) noexcept
{
    const auto target = monitor.m_on.load (std::memory_order_relaxed) ? 1.0f : 0.0f;
    const auto step = 1.0f / (float) m_fadeFrames;

    for (int i = 0; i < numFrames; ++i)
    {
        monitor.m_currentGain = approach (monitor.m_currentGain, target, step);
        gains[i] = juce::jmax (transportGain[i], monitor.m_currentGain);
    }
}

//==============================================================================
// Audio thread: MIDI
//==============================================================================
// Queues a message unless the queue has no more than reserve free entries left (a chase keeps
// some for the events of the block); a message that doesn't fit is dropped and counted
void MBoxRenderer::queueMidi (int port, const std::uint8_t* bytes, int size, int reserve) noexcept
{
    if (m_midiFifo.getFreeSpace() <= reserve)
    {
        m_droppedMidi.fetch_add (1, std::memory_order_relaxed);
        return;
    }

    const auto scope = m_midiFifo.write (1);

    if (scope.blockSize1 + scope.blockSize2 == 0)
    {
        m_droppedMidi.fetch_add (1, std::memory_order_relaxed);
        return;
    }

    auto& out = m_midiQueue[(size_t) (scope.blockSize1 > 0 ? scope.startIndex1 : scope.startIndex2)];
    out.m_port = port;
    out.m_size = juce::jlimit (0, 3, size);
    out.m_bytes = {};

    if (bytes != nullptr)
        std::copy (bytes, bytes + out.m_size, out.m_bytes.begin());
}

// The track's events with a frame in [from, from + numFrames)
void MBoxRenderer::queueMidiEvents (const MBoxSongPlayer::Track& track, std::int64_t from, int numFrames) noexcept
{
    const auto& events = track.m_midiEvents;
    auto it = std::lower_bound (events.begin(), events.end(), from,
                                [] (const auto& event, std::int64_t frame) { return event.m_frame < frame; });

    for (; it != events.end() && it->m_frame < from + numFrames; ++it)
        queueMidi (track.m_midiPort, it->m_bytes.data(), it->m_size);
}

// Before playing from a frame: the last program, controllers and pitch bend of each channel
// of each MIDI track before it. Notes aren't replayed. Bounded work per track: a binary
// search, a copy of the checkpoint before the frame, fewer than midiCheckpointInterval events
// replayed, and at most 16 x 122 messages queued.
void MBoxRenderer::chaseMidi (const MBoxSongPlayer& song, std::int64_t frame) noexcept
{
    constexpr auto interval = (size_t) MBoxSongPlayer::Track::midiCheckpointInterval;
    constexpr auto numControllers = (size_t) MBoxMidiChaseState::numControllers;

    for (const auto& track : song.m_tracks)
    {
        if (track.m_type != TrackType::Midi)
            continue;

        // The events before the frame: [0, end)
        const auto& events = track.m_midiEvents;
        const auto end = (size_t) (std::lower_bound (events.begin(), events.end(), frame,
                                                     [] (const auto& event, std::int64_t f) { return event.m_frame < f; })
                                   - events.begin());
        auto first = end / interval * interval;

        if (const auto checkpoint = end / interval; checkpoint < track.m_midiCheckpoints.size())
        {
            m_chase = track.m_midiCheckpoints[checkpoint];
        }
        else
        {
            m_chase.reset();   // a track built without checkpoints: replay from the start
            first = 0;
        }

        for (auto i = first; i < end; ++i)
            m_chase.apply (events[i].m_bytes.data(), events[i].m_size);

        for (size_t channel = 0; channel < (size_t) MBoxMidiChaseState::numChannels; ++channel)
        {
            if (const auto program = m_chase.m_programs[channel]; program >= 0)
            {
                const std::uint8_t bytes[] { (std::uint8_t) (0xc0 | channel), (std::uint8_t) program };
                queueMidi (track.m_midiPort, bytes, 2, midiChaseReserve);
            }

            for (size_t controller = 0; controller < numControllers; ++controller)
            {
                if (const auto value = m_chase.m_controllers[channel * numControllers + controller]; value >= 0)
                {
                    const std::uint8_t bytes[] { (std::uint8_t) (0xb0 | channel), (std::uint8_t) controller, (std::uint8_t) value };
                    queueMidi (track.m_midiPort, bytes, 3, midiChaseReserve);
                }
            }

            if (const auto bend = m_chase.m_bends[channel]; bend >= 0)
            {
                const std::uint8_t bytes[] { (std::uint8_t) (0xe0 | channel), (std::uint8_t) (bend & 0x7f), (std::uint8_t) (bend >> 7) };
                queueMidi (track.m_midiPort, bytes, 3, midiChaseReserve);
            }
        }
    }
}

// The playhead moved somewhere new (a start, a jump, the next song): release the held notes,
// chase the MIDI state there, and evaluate the lights there at once
void MBoxRenderer::transportJumped() noexcept
{
    ++m_transportGeneration;
    queueMidi (allNotesOff, nullptr, 0);
    m_midiChasePending = true;
    m_dmxEvaluateNow = true;
}

//==============================================================================
// Audio thread: DMX
//==============================================================================
void MBoxRenderer::updateDmx (int numFrames) noexcept
{
    auto& frame = m_dmxFrames[(size_t) m_dmxWriteIndex];

    if (m_state == TransportState::Stopped || m_active == nullptr || m_active->m_songs.empty())
    {
        if (! m_dmxWasStopped && m_dmxBlackoutOnStop.load (std::memory_order_relaxed))
        {
            frame.m_values.fill (0);
            frame.m_universes = m_dmxUniverses;
            publishDmx();
        }

        m_dmxWasStopped = true;
        m_dmxEvaluateNow = true;
        return;
    }

    m_dmxWasStopped = false;
    m_dmxFramesToUpdate -= numFrames;

    if (! m_dmxEvaluateNow && m_dmxFramesToUpdate > 0)
        return;

    m_dmxEvaluateNow = false;
    m_dmxFramesToUpdate = (int) (m_sampleRate / dmxRefreshRate);
    evaluateDmx (*m_active->m_songs[(size_t) m_songIndex], m_position - m_active->m_totalLatency, frame);
    m_dmxUniverses = frame.m_universes;
    publishDmx();
}

// Each channel takes the value of its latest cue started at or before the frame; tracks
// driving the same channel merge by highest value
void MBoxRenderer::evaluateDmx (const MBoxSongPlayer& song, std::int64_t frame, DmxFrame& out) const noexcept
{
    out.m_values.fill (0);
    out.m_universes = song.m_dmxUniverses;

    for (const auto& track : song.m_tracks)
    {
        for (const auto& channel : track.m_dmxChannels)
        {
            const auto& cues = channel.m_cues;
            auto it = std::upper_bound (cues.begin(), cues.end(), frame,
                                        [] (std::int64_t value, const auto& cue) { return value < cue.m_startFrame; });

            if (it == cues.begin())
                continue;

            auto& value = out.m_values[(size_t) channel.m_slot];
            value = juce::jmax (value, std::prev (it)->getValueAt (frame));
        }
    }
}

void MBoxRenderer::publishDmx() noexcept
{
    const auto previous = m_dmxMiddle.exchange (m_dmxWriteIndex | dmxNewFrame, std::memory_order_acq_rel);
    m_dmxWriteIndex = previous & 3;
}

bool MBoxRenderer::takeDmxFrame (DmxFrame& frame) noexcept
{
    if ((m_dmxMiddle.load (std::memory_order_acquire) & dmxNewFrame) == 0)
        return false;

    const auto previous = m_dmxMiddle.exchange (m_dmxReadIndex, std::memory_order_acq_rel);
    m_dmxReadIndex = previous & 3;
    frame = m_dmxFrames[(size_t) m_dmxReadIndex];
    return true;
}
