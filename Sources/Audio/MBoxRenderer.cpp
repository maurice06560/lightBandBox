#include "MBoxRenderer.h"

#include <chrono>
#include <cmath>
#include <thread>

#if JUCE_MAC || JUCE_IOS
 #include <sys/sysctl.h>
#endif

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

    // The largest magnitude of a block of samples
    float largestMagnitude (const float* samples, int numFrames) noexcept
    {
        const auto range = juce::FloatVectorOperations::findMinAndMax (samples, numFrames);
        return juce::jmax (-range.getStart(), range.getEnd());
    }

    // The largest magnitude of samples[i] * gain * pan over a block (the products rounded in
    // that order), from the samples' largest magnitude: rounding is monotonic and symmetric, so
    // the largest product comes from the largest sample. The same value as taking the largest
    // of every product, without a per-sample comparison.
    float peakAfterGains (float largestSample, float gain, float pan) noexcept
    {
        return largestSample * std::abs (gain) * std::abs (pan);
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

    // Copies a player's device input into mono (silence without one), crossfading from the
    // previous input over fadeFrames after a switch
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
        else
            juce::FloatVectorOperations::clear (mono, numFrames);

        if (strip.m_inputFadeRemaining <= 0)
            return;

        const auto* previous = channelAt (inputs, numInputs, strip.m_previousInput, offset);

        for (int i = 0; i < numFrames && strip.m_inputFadeRemaining > 0; ++i, --strip.m_inputFadeRemaining)
        {
            const auto out = (float) strip.m_inputFadeRemaining / (float) fadeFrames;
            mono[i] = mono[i] * (1.0f - out) + (previous != nullptr ? previous[i] * out : 0.0f);
        }
    }

    // Adds mono (times gain: per frame in gains, or constantGain for every frame when gains is
    // null) to a player's DI output, crossfading from the previous output over fadeFrames after
    // a switch
    void writePlayerDI (MBoxPlayerStrip& strip, float* const* outputs, int numOutputs, int offset,
                        const float* mono, const float* gains, float constantGain, int numFrames, int fadeFrames) noexcept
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
            // A constant gain: the same products and sums as with a buffer holding it (both
            // routines round alike). At 0 they would only add zeros.
            if (output != nullptr && gains != nullptr)
                juce::FloatVectorOperations::addWithMultiply (output, mono, gains, numFrames);
            else if (output != nullptr && ! juce::exactlyEqual (constantGain, 0.0f))
                juce::FloatVectorOperations::addWithMultiply (output, mono, constantGain, numFrames);

            return;
        }

        auto* previous = const_cast<float*> (channelAt (outputs, numOutputs, strip.m_previousDIOutput, offset));

        for (int i = 0; i < numFrames; ++i)
        {
            const auto out = strip.m_diFadeRemaining > 0 ? (float) strip.m_diFadeRemaining-- / (float) fadeFrames : 0.0f;
            const auto sample = mono[i] * (gains != nullptr ? gains[i] : constantGain);

            if (output != nullptr)
                output[i] += sample * (1.0f - out);

            if (previous != nullptr && previous != output)
                previous[i] += sample * out;
        }
    }
}

namespace
{
    // The pre-render options a new renderer starts with (setDefaultPreRender)
    MBoxRenderer::PreRenderOptions& getDefaultPreRender()
    {
        static MBoxRenderer::PreRenderOptions options;
        return options;
    }

    // The live thread options a new renderer starts with (setDefaultLiveThreads)
    MBoxRenderer::LiveThreadOptions& getDefaultLiveThreads()
    {
        static MBoxRenderer::LiveThreadOptions options;
        return options;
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

    if (getDefaultPreRender().m_mode != PreRenderMode::Off)
        setPreRender (getDefaultPreRender());

    setLiveThreads (getDefaultLiveThreads());

    if (m_liveThreadsWanted.load() >= 2)
        startLivePool (maxChunkSize, m_sampleRate, {}, false);
}

// The workers stop (and are joined) before the players they use are freed
MBoxRenderer::~MBoxRenderer()
{
    m_livePool.stop();
    m_preRender.reset();
}

void MBoxRenderer::setDefaultPreRender (const PreRenderOptions& options)
{
    getDefaultPreRender() = options;
}

void MBoxRenderer::setPreRender (const PreRenderOptions& options)
{
    // The workers own the recorded tracks' inserts while pre-rendering: no player may have run another way
    jassert (m_published == nullptr);

    m_preRender.reset();
    m_preRenderOptions = options;

    if (options.m_mode == PreRenderMode::Off)
        return;

    const auto mode = options.m_mode == PreRenderMode::Threads ? MBoxPreRenderer::Mode::Threads
                    : options.m_mode == PreRenderMode::Manual  ? MBoxPreRenderer::Mode::Manual
                                                               : MBoxPreRenderer::Mode::OnDemand;
    m_preRender = std::make_unique<MBoxPreRenderer> (mode, options.m_workers, (int) std::lround (options.m_aheadSeconds * m_sampleRate),
                                                     m_sampleRate);
}

int MBoxRenderer::pumpPreRender()
{
    return m_preRender != nullptr && m_preRender->getMode() == MBoxPreRenderer::Mode::Manual ? m_preRender->pump() : 0;
}

//==============================================================================
// Live strips in parallel: options and the pool (not the audio thread)
//==============================================================================
void MBoxRenderer::setDefaultLiveThreads (const LiveThreadOptions& options)
{
    getDefaultLiveThreads() = options;
}

void MBoxRenderer::setLiveThreads (const LiveThreadOptions& options)
{
    m_liveOptions = options;
    m_liveOptions.m_threads = juce::jlimit (0, MBoxLivePool::maxThreads, options.m_threads);
    m_liveOptions.m_parallelThresholdUs = juce::jmax (0.0f, options.m_parallelThresholdUs);
    m_parallelThresholdUs.store (m_liveOptions.m_parallelThresholdUs);
    m_liveThreadsWanted.store (m_liveOptions.m_threads);
}

int MBoxRenderer::getAutomaticLiveThreads()
{
    auto performanceCores = juce::SystemStats::getNumPhysicalCpus();

   #if JUCE_MAC || JUCE_IOS
    // Apple silicon: perflevel0 is the performance cores (absent on Intel Macs)
    int count = 0;
    size_t size = sizeof (count);

    if (sysctlbyname ("hw.perflevel0.physicalcpu", &count, &size, nullptr, 0) == 0 && count > 0)
        performanceCores = count;
   #endif

    return juce::jlimit (1, 3, performanceCores - 2);
}

void MBoxRenderer::startLivePool (int bufferSize, double sampleRate, const juce::AudioWorkgroup& workgroup, bool realtime)
{
    const auto wanted = m_liveThreadsWanted.load();
    auto threads = wanted == 0 ? getAutomaticLiveThreads() : wanted;

    // The workgroup's recommendation (macOS: the cores the system can give it), the audio thread included
    if (const auto recommended = (int) workgroup.getMaxParallelThreadCount(); recommended > 0)
        threads = juce::jmin (threads, recommended);

    if (threads < 2)
    {
        m_livePool.stop();
        return;
    }

    MBoxLivePool::Options options;
    options.m_threads = threads;
    options.m_realtime = realtime;
    options.m_bufferSize = bufferSize;
    options.m_sampleRate = sampleRate;
    options.m_workgroup = workgroup;
    m_livePool.start (options);

    juce::Logger::writeToLog ("MBoxRenderer: live strips on " + juce::String (m_livePool.getNumThreads()) + " threads ("
                              + (realtime ? "real-time, " + juce::String (bufferSize) + "-sample period" : juce::String ("high priority"))
                              + (workgroup ? ", the device's audio workgroup" : "") + ")");
}

void MBoxRenderer::stopLivePool()
{
    m_livePool.stop();
}

MBoxRenderer::LiveStats MBoxRenderer::getLiveStats() const noexcept
{
    return { m_liveStages.load (std::memory_order_relaxed), m_liveParallelStages.load (std::memory_order_relaxed),
             m_liveJobs.load (std::memory_order_relaxed), m_liveWorkerJobs.load (std::memory_order_relaxed) };
}

void MBoxRenderer::prepare (double sampleRate)
{
    // (The pre-render workers keep the rate they were made with: only 44100 Hz is supported, and
    // a device starting at another rate is refused before it renders)
    m_sampleRate = sampleRate;
    m_fadeFrames = juce::jmax (1, (int) std::lround (transportFadeSeconds * sampleRate));
    m_busBuffers.setSize (numberOfMixBus * 2, maxChunkSize);
    m_liveBuffers.setSize (numberOfMixBus * 2, maxChunkSize);
    m_trackBuffer.setSize (2, maxChunkSize);
    m_insertBuffer.setSize (2, maxChunkSize);
    m_clickBuffer.setSize (1, maxChunkSize);
    m_gainBuffer.setSize (3, maxChunkSize);
    m_clickSounds = std::make_unique<MBoxClickSounds> (sampleRate);
}

//==============================================================================
// Message thread
//==============================================================================
void MBoxRenderer::publish (std::unique_ptr<MBoxPlaylistPlayer> player)
{
    JUCE_ASSERT_MESSAGE_THREAD

    const auto* previous = m_published.get();

    if (m_published != nullptr)
        m_retired.push_back (std::move (m_published));

    // Unloading publishes an empty player: a null pointer would read as "nothing pending"
    m_published = player != nullptr ? std::move (player) : std::make_unique<MBoxPlaylistPlayer>();
    m_published->m_generation = m_nextGeneration++;

    if (m_preRender != nullptr)
        m_preRender->prepareToPublish (*m_published, previous);

    // The live jobs of the songs the audio thread hasn't seen yet (a shared song keeps its own)
    for (auto& song : m_published->m_songs)
        song->updateLiveJobs();

    m_pending.store (m_published.get());
    collectGarbage();
}

void MBoxRenderer::collectGarbage()
{
    const auto processed = m_processedBlocks.load();
    m_replacedPlans.erase (std::remove_if (m_replacedPlans.begin(), m_replacedPlans.end(),
                                           [&] (const auto& entry) { return processed > entry.second; }),
                           m_replacedPlans.end());

    // A retired player can be freed once the audio thread has acknowledged a newer one, and
    // every pre-render worker has moved on from it too (woken so they say so soon)
    auto acknowledged = m_acknowledgedGeneration.load();

    if (m_preRender != nullptr)
    {
        acknowledged = juce::jmin (acknowledged, m_preRender->getReleasedGeneration());

        if (! m_retired.empty())
            m_preRender->wakeWorkers();
    }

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

void MBoxRenderer::setLiveBypassesMaster (int bus, bool bypass) noexcept
{
    if (bus >= 1 && bus <= numberOfMixBus)
        m_buses[(size_t) bus - 1].m_liveBypassesMaster.store (bypass, std::memory_order_relaxed);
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
    const auto* previous = m_active;
    m_active = player;
    m_flushSong = nullptr;  // the stopped song's chains belong to the old player
    m_flushRemaining = 0;
    m_flushSongIndex = m_flushNextSong = -1;
    interruptAnalysis (MBoxAnalysisCapturePlan::PlayerChanged);

    if (m_active->m_songs.empty())
    {
        if (m_state != TransportState::Stopped)
            queueMidi (allNotesOff, nullptr, 0);

        m_state = TransportState::Stopped;
        m_songIndex = 0;
        m_position = 0;
        m_gain = m_targetGain = m_recordedGain = 0.0f;
        m_primeRemaining = 0;
    }
    else
    {
        takeSongsOf (*m_active);
    }

    // Pre-rendering: the workers are told about the new player before it's acknowledged (they
    // release the old one once they've seen it: see collectGarbage). Rings shared with the old
    // player (a single-song rebuild) carry on: each stem continues with the new player's chains.
    // New rings (a full build) are rendered again from here: a jump in progress from its
    // position, otherwise a block after the read position (silent until then) while the
    // transport carries on.
    if (m_preRender != nullptr)
    {
        m_nextTarget = {};

        if (m_state == TransportState::Stopped)
        {
            endTarget();
        }
        else if (previous == nullptr || previous->m_stemRings != m_active->m_stemRings || m_target.m_generation == 0
                 || m_target.m_songIndex != m_songIndex)
        {
            if (m_primeRemaining > 0 || m_waitForStems)
            {
                beginTarget();
            }
            else
            {
                m_target = { newTargetGeneration(), m_songIndex, getStemFrame() + m_preRender->getJoinLead() };
                m_waitForStems = m_state == TransportState::Paused && m_preRender->getMode() != MBoxPreRenderer::Mode::OnDemand;
                m_waitedFrames = 0;
            }
        }

        m_stemGrace = m_preRender->getMode() == MBoxPreRenderer::Mode::OnDemand ? 0
                                                                               : m_preRender->getAheadFrames() + 2 * MBoxPreRenderer::blockFrames;
        publishPreRender();
        m_preRender->wakeWorkers();
    }

    m_acknowledgedGeneration.store (player->m_generation);
}

// The transport after a new player was swapped in (with songs): the song index clamped to its
// songs, a stopped transport at the song's left locator, the priming no longer than it reads ahead
void MBoxRenderer::takeSongsOf (const MBoxPlaylistPlayer& player) noexcept
{
    if (m_songIndex >= (int) player.m_songs.size())
    {
        if (m_state != TransportState::Stopped)
            queueMidi (allNotesOff, nullptr, 0);

        m_songIndex = 0;
        m_state = TransportState::Stopped;
        m_gain = m_targetGain = m_recordedGain = 0.0f;
    }

    if (m_state == TransportState::Stopped)
    {
        m_position = player.m_songs[(size_t) m_songIndex]->m_leftFrame;
        m_primeRemaining = 0;
    }

    // A new player may read ahead by less. (One built in full has new, empty chains: what they
    // haven't been fed yet is missing for its read-ahead, under the swap's fade-in.)
    m_primeRemaining = juce::jmin (m_primeRemaining, player.getReadAheadFrames());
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

                // From a pause, the song resumes where it paused: the recorded chains still hold
                // what they read ahead (or finish priming, after a jump while paused)
                if (m_state == TransportState::Stopped)
                {
                    const auto& song = *m_active->m_songs[(size_t) m_songIndex];
                    m_position = song.m_leftFrame - song.getPreRollFrames();
                    m_gain = m_recordedGain = 0.0f;
                    clearDelays (song);
                    startPriming();
                    transportJumped();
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
    m_gain = m_recordedGain = 0.0f;
    m_state = TransportState::Playing;
    m_targetGain = 1.0f;
    m_afterFade = AfterFade::Nothing;
    clearDelays (song);
    startPriming();
    transportJumped();
}

// After the playhead jumped, the recorded chains must be fed from the new position before
// it is heard: for the read-ahead, the position holds while the sources run ahead (see
// processChunk). What they output for the first m_recordedReadAhead frames is stale and muted.
void MBoxRenderer::startPriming() noexcept
{
    m_primeRemaining = m_active != nullptr ? m_active->getReadAheadFrames() : 0;

    // Pre-rendering: the workers render from here (the jump's new target)
    if (m_preRender != nullptr)
        beginTarget();
}

// After the playhead jumped, the recorded inserts' padding holds audio from elsewhere (the
// song's last stop, or its previous play). Muted while priming anyway; emptied so it isn't
// fed back through anything. A live input's chains aren't padded. (Pre-rendering: the workers
// own those chains, and empty them when they start rendering from the new position.)
void MBoxRenderer::clearDelays (const MBoxSongPlayer& song) noexcept
{
    if (m_preRender != nullptr)
        return;

    for (const auto& track : song.m_tracks)
        if (track.isRecorded())
            for (const auto& inserts : track.m_inserts)
                if (inserts != nullptr)
                    inserts->clearDelay();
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

        // Pre-rendering: the workers flush the recorded tracks' inserts alongside (the next
        // song's too, when they had rendered its start ahead)
        if (m_preRender != nullptr)
        {
            if (++m_flushId == 0)
                ++m_flushId;

            m_flushSongIndex = m_songIndex;
            m_flushNextSong = m_preRender->getMode() != MBoxPreRenderer::Mode::OnDemand && m_nextTarget.m_generation != 0
                                ? m_nextTarget.m_songIndex : -1;
            m_flushedFrames = 0;
        }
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

    // The strips' chains (slot chains, inserts): their jobs (flushLiveTrack), in parallel when it pays
    const bool liveJobs = m_flushSong->m_liveJobsReady;

    if (liveJobs && ! m_flushSong->m_liveJobs.empty())
    {
        m_liveStage = {};
        m_liveStage.m_song = m_flushSong;
        m_liveStage.m_numFrames = numFrames;
        m_liveStage.m_flush = true;
        m_liveStage.m_isCurrentSong = isCurrentSong;
        const auto numJobs = (int) m_flushSong->m_liveJobs.size();
        runLiveStage (numJobs, numJobs);
    }

    for (const auto& track : m_flushSong->m_tracks)
    {
        if (track.m_type == TrackType::Midi || track.m_type == TrackType::Dmx)
            continue;

        if (liveJobs && track.m_type == TrackType::Physical && track.m_strip != nullptr)
            continue;

        const bool monitored = track.m_strip != nullptr && track.m_strip->m_monitor.isRunning();

        if (track.m_strip != nullptr && ! monitored)
            track.m_strip->m_liveInput.processSilence (numFrames);

        // renderSegment runs a monitored track's inserts in the current song; the pre-render
        // workers run the recorded tracks'
        if ((monitored && isCurrentSong) || (m_preRender != nullptr && track.isRecordedAudio()))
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

    if (m_preRender != nullptr)
    {
        m_flushedFrames += numFrames;

        if (m_preRender->getMode() == MBoxPreRenderer::Mode::OnDemand)
        {
            publishPreRender();
            m_preRender->renderOnDemand (0);
        }
    }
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
    m_gain = m_targetGain = m_recordedGain = 0.0f;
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

    // After an analysis: wait paused at its start, with nothing stale in the delays, and the
    // recorded chains to prime from there at the next play
    if (m_afterFade == AfterFade::PauseAtAnalysisStart)
    {
        m_state = TransportState::Paused;
        m_position = m_analysisReturnFrame;
        m_afterFade = AfterFade::Nothing;
        m_recordedGain = 0.0f;

        if (m_active != nullptr && juce::isPositiveAndBelow (m_songIndex, (int) m_active->m_songs.size()))
            clearDelays (*m_active->m_songs[(size_t) m_songIndex]);

        startPriming();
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
        m_primeRemaining = 0;

        if (m_pendingSongIndex >= 0)
            m_songIndex = m_pendingSongIndex;

        m_pendingSongIndex = -1;

        if (m_active != nullptr && juce::isPositiveAndBelow (m_songIndex, (int) m_active->m_songs.size()))
            m_position = m_active->m_songs[(size_t) m_songIndex]->m_leftFrame;

        if (m_preRender != nullptr)
            endTarget();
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
    m_gain = m_recordedGain = 0.0f;
    m_state = TransportState::Playing;
    m_targetGain = 1.0f;
    m_afterFade = AfterFade::Nothing;
    m_pendingSongIndex = -1;
    clearDelays (song);
    startPriming();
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

void MBoxRenderer::captureTo (MBoxAnalysisTap* tap, const float* const* channels, int numFrames, int offset, int bank, int slot,
                              std::int64_t position) noexcept
{
    if (tap != nullptr)
        tap->capture (channels, numFrames, position, m_absoluteFrame + (std::uint64_t) offset, m_transportGeneration, bank, slot);
}

// The right locator has been heard: the position is what is heard, recorded material read
// ahead included, so nothing of the song is left in the chains
void MBoxRenderer::handleSongEnd() noexcept
{
    const auto& song = *m_active->m_songs[(size_t) m_songIndex];
    const bool hasNext = m_songIndex + 1 < (int) m_active->m_songs.size();

    if (song.m_endSongAction == EndSongAction::Continue && hasNext)
    {
        // The next song's chains prime while the position holds: that time is taken from the
        // end delay (silent: before the count-in), so the gap stays the end delay when it is
        // at least the read-ahead. The live inputs and the transport gain carry on.
        const auto& next = *m_active->m_songs[(size_t) m_songIndex + 1];
        m_position = getContinueFrame (song, next);
        ++m_songIndex;
        clearDelays (next);
        startPriming();
        transportJumped();
    }
    else
    {
        startFadeOut (AfterFade::Stop);
    }
}

// Where a Continue from song to next puts the position: the next song's left locator less its
// count-in and the end delay, plus the priming time taken from the end delay
std::int64_t MBoxRenderer::getContinueFrame (const MBoxSongPlayer& song, const MBoxSongPlayer& next) const noexcept
{
    const auto readAhead = (std::int64_t) m_active->getReadAheadFrames();
    return next.m_leftFrame - next.getPreRollFrames() - song.m_endDelayFrames
         + juce::jmin (readAhead, juce::jmax ((std::int64_t) 0, song.m_endDelayFrames));
}

//==============================================================================
// Audio thread: pre-rendering
//==============================================================================
// The post-insert frame of the recorded material the audio thread reads next: the masters'
// alignment ahead of the position, less what is left of a priming
std::int64_t MBoxRenderer::getStemFrame() const noexcept
{
    return m_position + m_active->m_maxMasterLatency - m_primeRemaining;
}

std::uint32_t MBoxRenderer::newTargetGeneration() noexcept
{
    if (++m_targetCounter == 0)
        ++m_targetCounter;

    return m_targetCounter;
}

// A jump (from startPriming): the workers render the current song from the position, the first
// frame that sounds. A Continue onto the next song finds it already rendered ahead. Unless the
// audio thread renders on demand, the start waits for their first blocks (processChunk).
void MBoxRenderer::beginTarget() noexcept
{
    if (m_active == nullptr || ! juce::isPositiveAndBelow (m_songIndex, (int) m_active->m_songs.size()))
    {
        endTarget();
        return;
    }

    if (m_nextTarget.m_generation != 0 && m_nextTarget.m_songIndex == m_songIndex && m_nextTarget.m_start == m_position)
        m_target = m_nextTarget;
    else
        m_target = { newTargetGeneration(), m_songIndex, m_position };

    m_nextTarget = {};
    m_waitForStems = m_preRender->getMode() != MBoxPreRenderer::Mode::OnDemand;
    m_waitedFrames = 0;
    publishPreRender();
    m_preRender->wakeWorkers();
}

// Stopped: nothing to render (the flush aside)
void MBoxRenderer::endTarget() noexcept
{
    m_target = {};
    m_nextTarget = {};
    m_waitForStems = false;
    publishPreRender();
}

// While a song that continues to the next one plays, the next song's start is rendered ahead
// (a new generation when where it starts changes: its count-in follows the metronome state)
void MBoxRenderer::updateNextTarget() noexcept
{
    if (m_target.m_generation == 0 || m_active == nullptr || m_analysisActive || m_state == TransportState::Stopped
        || ! juce::isPositiveAndBelow (m_songIndex + 1, (int) m_active->m_songs.size()))
    {
        m_nextTarget = {};
        return;
    }

    const auto& song = *m_active->m_songs[(size_t) m_songIndex];

    if (song.m_endSongAction != EndSongAction::Continue)
    {
        m_nextTarget = {};
        return;
    }

    const auto start = getContinueFrame (song, *m_active->m_songs[(size_t) m_songIndex + 1]);

    if (m_nextTarget.m_generation == 0 || m_nextTarget.m_songIndex != m_songIndex + 1 || m_nextTarget.m_start != start)
        m_nextTarget = { newTargetGeneration(), m_songIndex + 1, start };
}

MBoxPreRenderer::Control MBoxRenderer::publishPreRender() noexcept
{
    MBoxPreRenderer::Control control;
    updateNextTarget();

    if (m_active != nullptr)
    {
        control.m_player = m_active;
        control.m_playerGeneration = m_active->m_generation;
    }

    control.m_current = m_target;
    control.m_next = m_nextTarget;
    control.m_consumed = m_target.m_generation != 0 && m_active != nullptr ? juce::jmax (m_target.m_start, getStemFrame()) : 0;
    control.m_flushId = m_flushId;
    control.m_flushSongs = { m_flushSongIndex, m_flushNextSong };
    control.m_flushedFrames = m_flushedFrames;
    m_preRender->publish (control);
    return control;
}

// A stem missing frames it should have had (not while a joining stem may still be on its way)
void MBoxRenderer::countStemUnderrun() noexcept
{
    if (m_stemGrace <= 0)
        m_stemUnderruns.fetch_add (1, std::memory_order_relaxed);
}

// Where a recorded track's frames [frame, frame + numFrames) (post-insert) and its source
// frames [sourceFrame, sourceFrame + numFrames) are in its rings. What isn't there (before the
// stem begins, or not rendered yet: an underrun) reads as silence.
MBoxRenderer::StemRead MBoxRenderer::locateStem (const MBoxSongPlayer::Track& track, std::int64_t frame, std::int64_t sourceFrame,
                                                 int numFrames) noexcept
{
    StemRead read;
    const auto* rings = m_active->m_stemRings.get();

    if (rings == nullptr || m_target.m_generation == 0 || ! juce::isPositiveAndBelow (track.m_stemSlot, rings->getNumSlots()))
        return read;

    const auto laneSet = m_target.m_songIndex % MBoxStemRings::numLaneSets;
    const auto view = rings->view (laneSet, track.m_stemSlot);

    if (! view.m_valid || view.m_generation != m_target.m_generation || view.m_stemId != track.m_stemId)
    {
        // Not rendered for this target yet: missing, once the target sounds
        if (frame + numFrames > m_target.m_start)
            countStemUnderrun();

        return read;
    }

    const auto clampToBlock = [numFrames] (std::int64_t value) { return (int) juce::jlimit ((std::int64_t) 0, (std::int64_t) numFrames, value); };

    read.m_rings = rings;
    read.m_laneSet = laneSet;
    read.m_slot = track.m_stemSlot;
    read.m_begin = view.m_begin;
    read.m_frame = frame;
    read.m_sourceFrame = sourceFrame;
    read.m_first = clampToBlock (view.m_begin - frame);
    read.m_last = juce::jmax (read.m_first, clampToBlock (view.m_end - frame));
    read.m_sourceFirst = clampToBlock (view.m_begin - sourceFrame);
    read.m_sourceLast = juce::jmax (read.m_sourceFirst, clampToBlock (view.m_sourceEnd - sourceFrame));

    if (read.m_last < numFrames)
        countStemUnderrun();

    return read;
}

// Copies a lane of a located stem into destination (numFrames frames), silence where it has nothing
void MBoxRenderer::readStem (const StemRead& stem, int lane, int numChannels, float* const* destination, int numFrames) const noexcept
{
    const bool source = lane == MBoxStemRings::sourceLane;
    const auto first = stem.m_rings == nullptr ? 0 : (source ? stem.m_sourceFirst : stem.m_first);
    const auto last = stem.m_rings == nullptr ? 0 : (source ? stem.m_sourceLast : stem.m_last);

    for (int ch = 0; ch < numChannels; ++ch)
    {
        juce::FloatVectorOperations::clear (destination[ch], first);
        juce::FloatVectorOperations::clear (destination[ch] + last, numFrames - last);
    }

    if (last > first)
        stem.m_rings->read (stem.m_laneSet, stem.m_slot, lane, numChannels, destination, first, stem.m_begin,
                            (source ? stem.m_sourceFrame : stem.m_frame) + first, last - first);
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
void MBoxRenderer::process (const float* const* inputs, int numInputs, float* const* outputs, int numOutputs, int numFrames) noexcept MBOX_NONBLOCKING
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

    // Pre-rendering: where the audio thread reads next. The workers are woken when there is
    // something new for them: a target, a player, a flush, or a block's worth read or flushed.
    if (m_preRender != nullptr)
    {
        m_stemGrace = juce::jmax (0, m_stemGrace - numFrames);
        const auto control = publishPreRender();

        if (m_preRender->getMode() == MBoxPreRenderer::Mode::Threads
            && (control.m_player != m_signalled.m_player || ! (control.m_current == m_signalled.m_current)
                || ! (control.m_next == m_signalled.m_next) || control.m_flushId != m_signalled.m_flushId
                || control.m_consumed - m_signalled.m_consumed >= MBoxPreRenderer::blockFrames
                || control.m_flushedFrames - m_signalled.m_flushedFrames >= MBoxPreRenderer::blockFrames))
        {
            m_signalled = control;
            m_preRender->wakeWorkers();
        }
    }

    m_processedBlocks.fetch_add (1);   // last: the plan isn't used after this
}

// Whether a jump still waits for the workers' first blocks: until they are ready, at most
// stemWaitLimitSeconds (then it goes on, and that counts as an underrun)
bool MBoxRenderer::isWaitingForStems() noexcept
{
    if (! m_waitForStems)
        return false;

    if (m_preRender->isReady (m_target))
    {
        m_waitForStems = false;
    }
    else if (m_waitedFrames >= (int) std::lround (stemWaitLimitSeconds * m_sampleRate))
    {
        m_waitForStems = false;
        m_stemUnderruns.fetch_add (1, std::memory_order_relaxed);
    }

    return m_waitForStems;
}

// Splits a chunk at the song end (the right locator, heard), so it is handled on the exact
// frame, and at the steps of the priming after a jump (stale output muted, then the position
// held while the recorded sources run ahead)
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
        const auto endFrame = m_analysisActive ? m_plan->m_stopFrame : song.m_rightFrame;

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

        // Pre-rendering, after a jump: the position holds (the recorded material muted, as
        // while priming) until the workers have rendered each stem's first block
        if (isWaitingForStems())
        {
            renderSegment (song, inputs, numInputs, outputs, numOutputs, offset, numFrames);
            m_waitedFrames += numFrames;
            offset += numFrames;
            numFrames = 0;
        }
        // Priming: the position holds; the first part (the recorded chains' stale output) is
        // muted, the rest fades the recorded material in as it will be heard
        else if (m_primeRemaining > 0)
        {
            const auto masterLatency = m_active->m_maxMasterLatency;
            const auto step = m_primeRemaining > masterLatency ? m_primeRemaining - masterLatency : m_primeRemaining;
            const auto segment = juce::jmin (numFrames, step);
            renderSegment (song, inputs, numInputs, outputs, numOutputs, offset, segment);
            m_primeRemaining -= segment;
            offset += segment;
            numFrames -= segment;
        }
        else
        {
            auto segment = numFrames;

            if (m_position < endFrame)
                segment = (int) juce::jmin ((std::int64_t) numFrames, endFrame - m_position);

            renderSegment (song, inputs, numInputs, outputs, numOutputs, offset, segment);
            m_position += segment;
            offset += segment;
            numFrames -= segment;
        }

        if (m_afterFade != AfterFade::Nothing && m_gain <= 0.0f && m_recordedGain <= 0.0f)
            finishFadeOut();
    }
}

//==============================================================================
// Live strips: the jobs (any pool thread, inside runLiveStage), then the join (audio thread)
//==============================================================================
// One job: a live strip's own work for the stage. Touches only the strip (its state, chains and
// buffers), its track's inserts, and reads what the stage holds constant.
void MBoxRenderer::runLiveJob (void* context, int job) noexcept MBOX_NONBLOCKING
{
    auto& renderer = *static_cast<MBoxRenderer*> (context);
    const auto& stage = renderer.m_liveStage;
    const auto trackIndex = (size_t) stage.m_song->m_liveJobs[(size_t) job];
    const auto& track = stage.m_song->m_tracks[trackIndex];
    auto& strip = *track.m_strip;
    const auto start = std::chrono::steady_clock::now();

    if (stage.m_flush)
        renderer.flushLiveTrack (track);
    else if (strip.m_job.m_active)
        renderer.processLiveTrack (track, trackIndex);

    strip.m_job.m_micros = std::chrono::duration<float, std::micro> (std::chrono::steady_clock::now() - start).count();
}

// The serial path's work for a physical track up to its faders, into the strip's own buffers:
// the gain (monitor or transport), the device input, the slot chain, each bus's inserts
void MBoxRenderer::processLiveTrack (const MBoxSongPlayer::Track& track, size_t trackIndex) noexcept
{
    const auto& stage = m_liveStage;
    const auto numFrames = stage.m_numFrames;
    auto& strip = *track.m_strip;
    auto& job = strip.m_job;

    const auto gain = fillMonitorGain (strip.m_monitor, stage.m_transportGain, job.getGains(), numFrames);
    job.m_gainValues = gain.m_values;
    job.m_gainConstant = gain.m_constant;

    auto* mono = job.getMono();
    readPlayerInput (strip, stage.m_inputs, stage.m_numInputs, stage.m_offset, mono, numFrames, m_fadeFrames);

    const auto slotRef = track.getSlotAt (m_position);
    job.m_bank = slotRef.has_value() ? slotRef->m_bank : 0;
    job.m_slot = slotRef.has_value() ? slotRef->m_slot : 0;

    // The input before the slot chain processes it in place, for its tap (captured by the join)
    if (const auto* taps = stage.m_capturingLive ? getTrackTaps (trackIndex) : nullptr; taps != nullptr && taps->m_diInput != nullptr)
        juce::FloatVectorOperations::copy (job.getPreSlot(), mono, numFrames);

    strip.m_liveInput.process (mono, numFrames, slotRef);

    // Each bus's inserts on a copy (mixIntoBus's work); a pass-through chain leaves the input as it is
    for (int bus = 0; bus < numberOfMixBus; ++bus)
    {
        auto* inserts = track.m_inserts[(size_t) bus].get();
        auto& sources = job.m_busSources[(size_t) bus];

        if (inserts == nullptr)
        {
            job.m_busChannels[(size_t) bus] = 0;
            continue;
        }

        const auto numChannels = inserts->getNumChannels();
        job.m_busChannels[(size_t) bus] = numChannels;

        if (inserts->isPassThrough())
        {
            sources = { mono, mono };
            continue;
        }

        float* channels[] = { job.getBus (bus, 0), job.getBus (bus, 1) };

        for (int ch = 0; ch < numChannels; ++ch)
            juce::FloatVectorOperations::copy (channels[ch], mono, numFrames);

        inserts->process (channels, numFrames);
        sources = { channels[0], channels[numChannels - 1] };
    }
}

// A stopped song's strip after a stop (flushChains): its slot chains on silence unless it is
// monitored (then heard, through the current song), and its inserts on silence unless the
// current song plays them for monitoring
void MBoxRenderer::flushLiveTrack (const MBoxSongPlayer::Track& track) noexcept
{
    const auto numFrames = m_liveStage.m_numFrames;
    auto& strip = *track.m_strip;
    const bool monitored = strip.m_monitor.isRunning();

    if (! monitored)
        strip.m_liveInput.processSilence (numFrames);

    if (monitored && m_liveStage.m_isCurrentSong)
        return;

    for (int bus = 0; bus < numberOfMixBus; ++bus)
    {
        const auto& inserts = track.m_inserts[(size_t) bus];

        if (inserts == nullptr || inserts->getNumPlugins() == 0)
            continue;

        float* channels[] = { strip.m_job.getBus (bus, 0), strip.m_job.getBus (bus, 1) };
        juce::FloatVectorOperations::clear (channels[0], numFrames);
        juce::FloatVectorOperations::clear (channels[1], numFrames);
        inserts->process (channels, numFrames);
    }
}

// Runs a stage's jobs (m_liveStage set): on the pool when it runs and the automatic serial rule
// says so, otherwise on this thread, in job order. Returns once every job has finished.
void MBoxRenderer::runLiveStage (int numJobs, int activeJobs) noexcept
{
    const bool parallel = shouldRunParallel (activeJobs);
    int ranHere = numJobs;

    if (parallel)
    {
        ranHere = m_livePool.run (&MBoxRenderer::runLiveJob, this, numJobs);
    }
    else
    {
        for (int job = 0; job < numJobs; ++job)
            runLiveJob (this, job);
    }

    // The stage's work (the jobs' summed durations), for the automatic serial rule
    float work = 0.0f;

    for (const auto index : m_liveStage.m_song->m_liveJobs)
        work += m_liveStage.m_song->m_tracks[(size_t) index].m_strip->m_job.m_micros;

    // A rise is taken at once (heavy strips go parallel from the next stage), a fall slowly
    m_liveWorkUs = work > m_liveWorkUs ? work : m_liveWorkUs + (work - m_liveWorkUs) * 0.02f;

    m_liveStages.fetch_add (1, std::memory_order_relaxed);
    m_liveJobs.fetch_add ((std::uint64_t) numJobs, std::memory_order_relaxed);

    if (parallel)
    {
        m_liveParallelStages.fetch_add (1, std::memory_order_relaxed);
        m_liveWorkerJobs.fetch_add ((std::uint64_t) (numJobs - ranHere), std::memory_order_relaxed);
    }
}

// The automatic serial rule: the pool for 2 or more strips at work, once the stage's work is
// above the threshold (and until its slowly falling mean is below half of it); always with a
// threshold of 0. It starts parallel: strips found light go serial after their first stage.
bool MBoxRenderer::shouldRunParallel (int activeJobs) noexcept
{
    if (m_livePool.getNumThreads() < 2 || activeJobs < 2)
        return false;

    const auto threshold = m_parallelThresholdUs.load (std::memory_order_relaxed);

    if (threshold <= 0.0f)
        return true;

    if (m_liveParallel ? m_liveWorkUs < 0.5f * threshold : m_liveWorkUs > threshold)
        m_liveParallel = ! m_liveParallel;

    return m_liveParallel;
}

// A live strip's job result, mixed in as the serial path did right after its inserts: the taps
// of its live points, its DI output, then each bus (tap, fader, pan, meter) into busBuffers
void MBoxRenderer::joinLiveTrack (MBoxSongPlayer::Track& track, const MBoxAnalysisCapturePlan::TrackTaps* taps, float* const* outputs,
                                  int numOutputs, juce::AudioBuffer<float>& busBuffers,
                                  const std::array<bool, numberOfMixBus>& soloActive, int offset, int numFrames) noexcept
{
    auto& strip = *track.m_strip;
    auto& job = strip.m_job;
    const GainRamp gain { job.m_gainValues, job.m_gainConstant };
    const float* mono = job.getMono();

    if (taps != nullptr)
    {
        const float* preSlot = job.getPreSlot();
        captureTo (taps->m_diInput, &preSlot, numFrames, offset, job.m_bank, job.m_slot, m_position);
        captureTo (taps->m_postBankSlot, &mono, numFrames, offset, job.m_bank, job.m_slot, m_position);
    }

    writePlayerDI (strip, outputs, numOutputs, offset, mono, gain.m_values, gain.m_constant, numFrames, m_fadeFrames);

    for (int bus = 0; bus < numberOfMixBus; ++bus)
        if (const auto numChannels = job.m_busChannels[(size_t) bus]; numChannels > 0)
            mixPostInserts (track, job.m_busSources[(size_t) bus].data(), numChannels, busBuffers, bus, soloActive[(size_t) bus], gain,
                            numFrames, taps != nullptr ? taps->m_postInserts[(size_t) bus] : nullptr, job.m_bank, job.m_slot, offset,
                            m_position);
}

void MBoxRenderer::renderSegment (MBoxSongPlayer& song, const float* const* inputs, int numInputs,
                                  float* const* outputs, int numOutputs, int offset, int numFrames) noexcept
{
    m_busBuffers.clear (0, numFrames);

    // With a latent master, the recorded sum of each bus is aligned before the live inputs
    // join it; a bus whose live inputs bypass its master (or switch to or from it) adds them
    // after the master. The live inputs are mixed apart then.
    const bool aligning = m_active->m_maxMasterLatency > 0;
    bool separateLive = aligning;

    for (int bus = 0; bus < numberOfMixBus; ++bus)
    {
        auto& settings = m_buses[(size_t) bus];

        // A switch: the fade after the master waits for the master's latency, so that the
        // live sum fading in or out through it lines up with the one added after it
        if (const auto bypass = settings.m_liveBypassesMaster.load (std::memory_order_relaxed); bypass != settings.m_bypassing)
        {
            settings.m_bypassing = bypass;
            const auto* master = m_active->m_masterChains[(size_t) bus].get();
            settings.m_afterMasterHold = master != nullptr ? master->getLatencySamples() : 0;
        }

        separateLive = separateLive || settings.splitsLive();
    }

    if (separateLive)
        m_liveBuffers.clear (0, numFrames);

    // Not playing, only the monitored inputs are processed (the transport gain is 0 then)
    const bool playing = m_state == TransportState::Playing;
    const bool priming = m_primeRemaining > 0 || m_waitForStems;
    const auto transportGain = fillTransportGain (m_gainBuffer.getWritePointer (0), numFrames);
    const auto recordedGain = fillRecordedGain (m_gainBuffer.getWritePointer (2), numFrames);

    // Where the recorded sources are read: ahead of the position by the read-ahead (less what
    // is left of a priming). Their taps get the position that maps there (see MBoxAnalyzer).
    const auto sourcePosition = m_position + m_active->getReadAheadFrames() - m_primeRemaining;
    const auto recordedTapPosition = m_position - m_primeRemaining;

    // Pre-rendering: the recorded tracks come from the workers' rings, read at the frame the
    // inline path's inserts would output (sourcePosition - R); nothing while waiting for them.
    // On demand (tests), the audio thread renders exactly that first.
    const bool fromStems = m_preRender != nullptr;
    const bool readStems = fromStems && playing && ! m_waitForStems;
    const auto stemFrame = sourcePosition - m_active->m_recordedReadAhead;

    if (readStems && m_preRender->getMode() == MBoxPreRenderer::Mode::OnDemand)
    {
        publishPreRender();
        m_preRender->renderOnDemand (sourcePosition + numFrames);
    }

    std::array<bool, numberOfMixBus> soloActive {};

    for (const auto& track : song.m_tracks)
        for (size_t bus = 0; bus < soloActive.size(); ++bus)
            soloActive[bus] = soloActive[bus] || track.m_mix[bus]->m_solo.load (std::memory_order_relaxed);

    // MIDI goes out at the transport position, which is what is heard
    if (playing && m_midiChasePending)
    {
        m_midiChasePending = false;
        chaseMidi (song, m_position);
    }

    // The capture plan's taps, while an analysis playback runs. The live points and the masters
    // follow the position, which holds while priming: they aren't captured then.
    const auto capturing = playing && m_analysisActive;
    const auto capturingLive = capturing && ! priming;

    // The live strips' own work first: their jobs, on the pool when it runs and pays (see the
    // top comment). Not playing, only the monitored ones are processed.
    const bool liveJobs = song.m_liveJobsReady;

    if (liveJobs && ! song.m_liveJobs.empty())
    {
        int activeJobs = 0;

        for (const auto index : song.m_liveJobs)
        {
            auto& strip = *song.m_tracks[(size_t) index].m_strip;
            strip.m_job.m_active = playing || strip.m_monitor.isRunning();
            activeJobs += strip.m_job.m_active ? 1 : 0;
        }

        if (activeJobs > 0)
        {
            m_liveStage = {};
            m_liveStage.m_song = &song;
            m_liveStage.m_inputs = inputs;
            m_liveStage.m_numInputs = numInputs;
            m_liveStage.m_offset = offset;
            m_liveStage.m_numFrames = numFrames;
            m_liveStage.m_transportGain = transportGain;
            m_liveStage.m_capturingLive = capturingLive;
            runLiveStage ((int) song.m_liveJobs.size(), activeJobs);
        }
    }

    for (size_t trackIndex = 0; trackIndex < song.m_tracks.size(); ++trackIndex)
    {
        auto& track = song.m_tracks[trackIndex];
        const auto recorded = track.isRecorded();
        const auto* taps = (recorded ? capturing : capturingLive) ? getTrackTaps (trackIndex) : nullptr;
        int bank = 0, slot = 0;

        // No audio: MIDI is queued, DMX is evaluated by updateDmx()
        if (playing && ! priming && track.m_type == TrackType::Midi)
            queueMidiEvents (track, m_position, numFrames);

        if (track.m_type == TrackType::Midi || track.m_type == TrackType::Dmx)
            continue;

        // A live strip: its job's result, mixed in here, in track order
        if (liveJobs && track.m_type == TrackType::Physical && track.m_strip != nullptr)
        {
            if (track.m_strip->m_job.m_active)
                joinLiveTrack (track, taps, outputs, numOutputs, separateLive ? m_liveBuffers : m_busBuffers, soloActive, offset, numFrames);

            continue;
        }

        if (! playing && (track.m_strip == nullptr || ! track.m_strip->m_monitor.isRunning()))
            continue;

        // The transport fade, applied after the inserts: the recorded tracks' as it will be
        // heard. A monitored input ignores it: it sounds whether playing or not, so its gain is
        // the larger of the two.
        auto gain = recorded ? recordedGain : transportGain;

        if (track.m_strip != nullptr)
            gain = fillMonitorGain (track.m_strip->m_monitor, transportGain, m_gainBuffer.getWritePointer (1), numFrames);

        // Pre-rendered: each bus's post-insert audio from the rings (the WAV source too, for its tap)
        if (fromStems && track.isRecordedAudio())
        {
            const auto stem = readStems ? locateStem (track, stemFrame, sourcePosition, numFrames) : StemRead {};

            if (readStems && track.m_type == TrackType::Audio && taps != nullptr && taps->m_wavSource != nullptr)
            {
                readStem (stem, MBoxStemRings::sourceLane, 2, m_trackBuffer.getArrayOfWritePointers(), numFrames);
                captureTo (taps->m_wavSource, m_trackBuffer.getArrayOfReadPointers(), numFrames, offset, 0, 0, recordedTapPosition);
            }

            for (int bus = 0; bus < numberOfMixBus; ++bus)
            {
                if (track.m_inserts[(size_t) bus] == nullptr)
                    continue;

                const auto numChannels = track.m_inserts[(size_t) bus]->getNumChannels();
                readStem (stem, bus, numChannels, m_insertBuffer.getArrayOfWritePointers(), numFrames);
                mixPostInserts (track, m_insertBuffer.getArrayOfReadPointers(), numChannels, m_busBuffers, bus, soloActive[(size_t) bus],
                                gain, numFrames, taps != nullptr ? taps->m_postInserts[(size_t) bus] : nullptr, 0, 0, offset,
                                recordedTapPosition);
            }

            continue;
        }

        // The source, in m_trackBuffer: each type clears what it doesn't overwrite (a mono
        // source only uses the first channel)
        auto* mono = m_trackBuffer.getWritePointer (0);

        switch (track.m_type)
        {
            case TrackType::Audio:
                m_trackBuffer.clear (0, numFrames);
                renderClip (song, track, sourcePosition, numFrames);

                if (taps != nullptr)
                    captureTo (taps->m_wavSource, m_trackBuffer.getArrayOfReadPointers(), numFrames, offset, 0, 0, recordedTapPosition);
                break;

            case TrackType::Physical:
            {
                if (track.m_strip != nullptr)
                    readPlayerInput (*track.m_strip, inputs, numInputs, offset, mono, numFrames, m_fadeFrames);
                else
                    juce::FloatVectorOperations::clear (mono, numFrames);

                const auto slotRef = track.getSlotAt (m_position);

                if (slotRef.has_value())
                {
                    bank = slotRef->m_bank;
                    slot = slotRef->m_slot;
                }

                // The input before the slot chain processes it in place
                if (taps != nullptr)
                    captureTo (taps->m_diInput, &mono, numFrames, offset, bank, slot, m_position);

                if (track.m_strip != nullptr)
                    track.m_strip->m_liveInput.process (mono, numFrames, slotRef);

                if (taps != nullptr)
                    captureTo (taps->m_postBankSlot, &mono, numFrames, offset, bank, slot, m_position);

                if (track.m_strip != nullptr)
                    writePlayerDI (*track.m_strip, outputs, numOutputs, offset, mono, gain.m_values, gain.m_constant, numFrames,
                                   m_fadeFrames);
                break;
            }

            case TrackType::Info:
                juce::FloatVectorOperations::clear (mono, numFrames);
                MBoxClickSounds::render (track.m_infoClicks, m_clickSounds->getInfo (false), m_clickSounds->getInfo (true),
                                         sourcePosition, numFrames, mono);
                break;

            case TrackType::Midi:
            case TrackType::Dmx:
                break;
        }

        auto& busBuffers = separateLive && ! recorded ? m_liveBuffers : m_busBuffers;

        for (int bus = 0; bus < numberOfMixBus; ++bus)
            mixIntoBus (track, busBuffers, bus, soloActive[(size_t) bus], gain, numFrames,
                        taps != nullptr ? taps->m_postInserts[(size_t) bus] : nullptr, bank, slot, offset,
                        recorded ? recordedTapPosition : m_position);
    }

    // Metronome: recorded material too, without inserts, so read ahead by the masters' alignment.
    // Off, the clicks are silent: nothing is rendered or added.
    auto* click = m_clickBuffer.getWritePointer (0);
    const auto metronomeState = playing ? song.m_metronomeState.load (std::memory_order_relaxed) : MetronomeState::Off;
    const auto clicking = metronomeState != MetronomeState::Off;
    const auto clickPosition = sourcePosition - m_active->m_recordedReadAhead;

    // An analysis playback has its own count-in, before the analysis start
    const auto& countIn = m_analysisActive ? m_plan->m_countInClicks : song.m_countInClicks;

    if (clicking)
    {
        juce::FloatVectorOperations::clear (click, numFrames);
        MBoxClickSounds::render (countIn, m_clickSounds->getMetronome (false), m_clickSounds->getMetronome (true),
                                 clickPosition, numFrames, click);

        if (metronomeState == MetronomeState::On)
            MBoxClickSounds::render (song.m_metronomeClicks, m_clickSounds->getMetronome (false), m_clickSounds->getMetronome (true),
                                     clickPosition, numFrames, click);

        // (A constant gain multiplies the same; at 1 it changes nothing)
        if (! recordedGain.isConstant())
            juce::FloatVectorOperations::multiply (click, recordedGain.m_values, numFrames);
        else if (! juce::exactlyEqual (recordedGain.m_constant, 1.0f))
            juce::FloatVectorOperations::multiply (click, recordedGain.m_constant, numFrames);
    }

    // The master chains run while stopped too: for the monitored inputs, and so their tails
    // ring out after a stop instead of being cut
    const auto maxStep = (float) numFrames / (float) m_fadeFrames;

    for (int bus = 0; bus < numberOfMixBus; ++bus)
    {
        auto& settings = m_buses[(size_t) bus];
        auto* left = m_busBuffers.getWritePointer (bus * 2);
        auto* right = m_busBuffers.getWritePointer (bus * 2 + 1);
        const auto metronomeGain = settings.m_metronomeGain.load (std::memory_order_relaxed);

        // (Silent clicks or a gain of 0 would only add zeros)
        if (clicking && metronomeGain > 0.0f)
        {
            juce::FloatVectorOperations::addWithMultiply (left, click, metronomeGain, numFrames);
            juce::FloatVectorOperations::addWithMultiply (right, click, metronomeGain, numFrames);
            const auto range = juce::FloatVectorOperations::findMinAndMax (click, numFrames);
            raisePeak (settings.m_metronomePeak, juce::jmax (-range.getStart(), range.getEnd()) * metronomeGain);
        }

        float* busChannels[] = { left, right };

        // The recorded sum waits for the longest master, then the live inputs join it (unless
        // they bypass the master: then they join after it)
        if (aligning)
            if (auto* alignment = m_active->m_alignmentDelays[(size_t) bus].get())
                alignment->process (busChannels, numFrames);

        const auto bypassing = settings.m_bypassing;

        if (separateLive)
            addLive (left, right, bus, numFrames, settings.m_liveIntoMaster, bypassing ? 0.0f : 1.0f, nullptr);

        m_active->m_masterChains[(size_t) bus]->process (busChannels, numFrames);

        if (separateLive)
            addLive (left, right, bus, numFrames, settings.m_liveAfterMaster, bypassing ? 1.0f : 0.0f, &settings.m_afterMasterHold);

        if (capturingLive)
            captureTo (m_plan->m_masters[(size_t) bus], busChannels, numFrames, offset, 0, 0, m_position);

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

        // Fast path, valid when the volume and balance are settled (a stereo output): the ramp
        // below with its t terms gone, which are exactly 0, so the same products in the same
        // order. The peak follows from each side's largest magnitude (see peakAfterGains).
        if (isStereo && juce::exactlyEqual (startGain, endGain) && juce::exactlyEqual (startBalance, endBalance))
        {
            const auto gain = startGain;

            for (int i = 0; i < numFrames; ++i)
            {
                const auto l = left[i] * gain * startLeft;
                const auto r = right[i] * gain * startRight;
                outLeft[i] += l;
                outRight[i] += r;
            }

            raisePeak (settings.m_masterPeak, juce::jmax (peakAfterGains (largestMagnitude (left, numFrames), gain, startLeft),
                                                          peakAfterGains (largestMagnitude (right, numFrames), gain, startRight)));
            continue;
        }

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

// Copies the part of a WAV inside [left locator, right locator) into the track buffer (see
// renderClipSource). The frames outside it are left as they are (silent).
void MBoxRenderer::renderClip (const MBoxSongPlayer& song, const MBoxSongPlayer::Track& track, std::int64_t from,
                               int numFrames) noexcept
{
    renderClipSource (song, track, from, numFrames, m_trackBuffer.getWritePointer (0), m_trackBuffer.getWritePointer (1), m_fadeFrames);
}

// Runs a track through one bus's inserts, then adds it to the bus (in busBuffers) with its
// smoothed volume, its pan (mono sources) or balance (stereo sources), and a per-frame gain
// (the transport fade)
void MBoxRenderer::mixIntoBus (MBoxSongPlayer::Track& track, juce::AudioBuffer<float>& busBuffers, int busIndex, bool soloActive,
                               GainRamp gainRamp, int numFrames, MBoxAnalysisTap* tap, int bank, int slot, int offset,
                               std::int64_t tapPosition) noexcept
{
    auto& inserts = *track.m_inserts[(size_t) busIndex];
    const auto numChannels = inserts.getNumChannels();
    const float* const* source = m_trackBuffer.getArrayOfWritePointers();

    // Inserts that leave the audio untouched (no plugin, no padding) are skipped: the source is
    // mixed as it is, without the copy
    if (! inserts.isPassThrough())
    {
        for (int ch = 0; ch < numChannels; ++ch)
            m_insertBuffer.copyFrom (ch, 0, m_trackBuffer, ch, 0, numFrames);

        inserts.process (m_insertBuffer.getArrayOfWritePointers(), numFrames);
        source = m_insertBuffer.getArrayOfWritePointers();
    }

    mixPostInserts (track, source, numChannels, busBuffers, busIndex, soloActive, gainRamp, numFrames, tap, bank, slot, offset, tapPosition);
}

// Adds a track's audio after one bus's inserts (source, numChannels) to the bus, as mixIntoBus
// describes
void MBoxRenderer::mixPostInserts (MBoxSongPlayer::Track& track, const float* const* source, int numChannels,
                                   juce::AudioBuffer<float>& busBuffers, int busIndex, bool soloActive, GainRamp gainRamp,
                                   int numFrames, MBoxAnalysisTap* tap, int bank, int slot, int offset,
                                   std::int64_t tapPosition) noexcept
{
    auto& mix = *track.m_mix[(size_t) busIndex];

    // After the inserts, before the fader (and before the transport fade)
    captureTo (tap, source, numFrames, offset, bank, slot, tapPosition);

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

    auto* busLeft = busBuffers.getWritePointer (busIndex * 2);
    auto* busRight = busBuffers.getWritePointer (busIndex * 2 + 1);
    const auto* sourceLeft = source[0];
    const auto* sourceRight = source[numChannels - 1];

    // Fast path, valid when the volume, the pan and the per-frame gain are all settled over the
    // chunk: the ramp below with its t terms gone, which are exactly 0, so the same products in
    // the same order, in a loop the compiler vectorises. At a gain of 0 they would only add
    // zeros. The peak follows from each side's largest magnitude (see peakAfterGains).
    if (gainRamp.isConstant() && juce::exactlyEqual (startGain, endGain) && juce::exactlyEqual (startBalance, endBalance))
    {
        const auto gain = startGain * gainRamp.m_constant;

        if (juce::exactlyEqual (gain, 0.0f))
            return;

        for (int i = 0; i < numFrames; ++i)
        {
            const auto l = sourceLeft[i]  * gain * startLeft;
            const auto r = sourceRight[i] * gain * startRight;
            busLeft[i]  += l;
            busRight[i] += r;
        }

        const auto largestLeft = largestMagnitude (sourceLeft, numFrames);
        const auto largestRight = sourceRight == sourceLeft ? largestLeft : largestMagnitude (sourceRight, numFrames);
        raisePeak (mix.m_peak, juce::jmax (peakAfterGains (largestLeft, gain, startLeft), peakAfterGains (largestRight, gain, startRight)));
        return;
    }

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

// The play/pause/stop fade, one gain per frame, moving m_gain towards m_targetGain. It holds
// while priming: after a start it fades in from the position, once primed.
MBoxRenderer::GainRamp MBoxRenderer::fillTransportGain (float* gains, int numFrames) noexcept
{
    if (m_primeRemaining > 0 || m_waitForStems || juce::exactlyEqual (m_gain, m_targetGain))
        return { nullptr, m_gain };

    const auto step = 1.0f / (float) m_fadeFrames;

    for (int i = 0; i < numFrames; ++i)
        gains[i] = m_gain = approach (m_gain, m_targetGain, step);

    return { gains, 0.0f };
}

// The transport fade of the recorded material (and the metronome), moving m_recordedGain
// towards m_targetGain: 0 while priming discards the recorded chains' stale output, then it
// fades in m_maxMasterLatency frames before the transport gain, as the recorded sum is that
// far ahead of what is heard. Without a latent master, the same values as the transport gain.
MBoxRenderer::GainRamp MBoxRenderer::fillRecordedGain (float* gains, int numFrames) noexcept
{
    if (m_waitForStems || m_primeRemaining > m_active->m_maxMasterLatency)
        return { nullptr, 0.0f };

    if (juce::exactlyEqual (m_recordedGain, m_targetGain))
        return { nullptr, m_recordedGain };

    const auto step = 1.0f / (float) m_fadeFrames;

    for (int i = 0; i < numFrames; ++i)
        gains[i] = m_recordedGain = approach (m_recordedGain, m_targetGain, step);

    return { gains, 0.0f };
}

// Adds a bus's live sum (from m_liveBuffers) to its channels at a gain moving towards target
// (0 or 1) over the transport fade, once hold (when given) has run out. Settled at 1, a plain
// add; settled at 0, nothing.
void MBoxRenderer::addLive (float* left, float* right, int busIndex, int numFrames, float& gain, float target, int* hold) noexcept
{
    const auto* liveLeft = m_liveBuffers.getReadPointer (busIndex * 2);
    const auto* liveRight = m_liveBuffers.getReadPointer (busIndex * 2 + 1);

    if (juce::exactlyEqual (gain, target))
    {
        if (hold != nullptr)
            *hold = 0;

        if (juce::exactlyEqual (gain, 1.0f))
        {
            juce::FloatVectorOperations::add (left, liveLeft, numFrames);
            juce::FloatVectorOperations::add (right, liveRight, numFrames);
        }
        else if (gain > 0.0f)
        {
            juce::FloatVectorOperations::addWithMultiply (left, liveLeft, gain, numFrames);
            juce::FloatVectorOperations::addWithMultiply (right, liveRight, gain, numFrames);
        }

        return;
    }

    const auto step = 1.0f / (float) m_fadeFrames;

    for (int i = 0; i < numFrames; ++i)
    {
        if (hold != nullptr && *hold > 0)
            --*hold;
        else
            gain = approach (gain, target, step);

        left[i] += liveLeft[i] * gain;
        right[i] += liveRight[i] * gain;
    }
}

// A physical track's gain: its monitor fade (moved towards on or off), or the transport fade
// when that's higher
MBoxRenderer::GainRamp MBoxRenderer::fillMonitorGain (MBoxMonitorState& monitor, GainRamp transportGain, float* gains,
                                                      int numFrames) noexcept
{
    const auto target = monitor.m_on.load (std::memory_order_relaxed) ? 1.0f : 0.0f;

    // The monitor gain settled (it doesn't move over the chunk): a constant when the transport
    // gain is one too, otherwise the larger of the two per frame
    if (juce::exactlyEqual (monitor.m_currentGain, target))
    {
        if (transportGain.isConstant())
            return { nullptr, juce::jmax (transportGain.m_constant, monitor.m_currentGain) };

        for (int i = 0; i < numFrames; ++i)
            gains[i] = juce::jmax (transportGain.m_values[i], monitor.m_currentGain);

        return { gains, 0.0f };
    }

    const auto step = 1.0f / (float) m_fadeFrames;

    for (int i = 0; i < numFrames; ++i)
    {
        monitor.m_currentGain = approach (monitor.m_currentGain, target, step);
        gains[i] = juce::jmax (transportGain[i], monitor.m_currentGain);
    }

    return { gains, 0.0f };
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
    evaluateDmx (*m_active->m_songs[(size_t) m_songIndex], m_position, frame);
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
