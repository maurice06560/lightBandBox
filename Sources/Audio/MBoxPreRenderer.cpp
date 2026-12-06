#include "MBoxPreRenderer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <thread>

#if JUCE_MAC || JUCE_IOS
 #include <dispatch/dispatch.h>
#elif JUCE_WINDOWS
 #include <windows.h>
#else
 #include <semaphore.h>
 #include <ctime>
 #include <cerrno>
#endif

namespace
{
    std::atomic<std::uint64_t> nextStemId { 1 };
    std::atomic<std::uint64_t> nextRingsSerial { 1 };

    constexpr int workTimeoutMs = 20;    // a worker with a target or a flush re-checks at least this often
    constexpr int idleTimeoutMs = 100;   // otherwise (stopped): also how soon it releases an old player
    constexpr int controlReadAttempts = 64;
    constexpr int minSlots = 8, spareSlots = 4;   // rings per lane set, for tracks added by rebuilds

    int nextPowerOfTwo (int value) noexcept
    {
        int power = 1;

        while (power < value)
            power <<= 1;

        return power;
    }

    // The frames between a stem's begin and a frame, as a ring index
    int ringIndex (std::int64_t begin, std::int64_t frame, int capacity) noexcept
    {
        return (int) ((frame - begin) & (std::int64_t) (capacity - 1));
    }
}

//==============================================================================
// MBoxStemRings
//==============================================================================
MBoxStemRings::MBoxStemRings (int numSlots, int capacity)
    : m_numSlots (juce::jmax (1, numSlots)),
      m_capacity (nextPowerOfTwo (juce::jmax (MBoxPreRenderer::blockFrames, capacity))),
      m_serial (nextRingsSerial.fetch_add (1)),
      m_headers (new Header[(size_t) (numLaneSets * m_numSlots)]),
      m_samples ((size_t) numLaneSets * (size_t) m_numSlots * numLanes * 2 * (size_t) m_capacity, 0.0f)
{
}

// The identity changes under the sequence lock: the increment to odd is an acquire-release
// read-modify-write, so the stores after it aren't seen before it
void MBoxStemRings::reset (int laneSet, int slot, std::uint32_t generation, std::uint64_t stemId, std::int64_t begin) noexcept
{
    auto& header = m_headers[(size_t) (laneSet * m_numSlots + slot)];
    const auto sequence = header.m_sequence.fetch_add (1, std::memory_order_acq_rel);
    header.m_generation.store (generation, std::memory_order_release);
    header.m_stemId.store (stemId, std::memory_order_release);
    header.m_begin.store (begin, std::memory_order_release);
    header.m_end.store (begin, std::memory_order_release);
    header.m_sourceEnd.store (begin, std::memory_order_release);
    header.m_sequence.store (sequence + 2, std::memory_order_release);
}

void MBoxStemRings::write (int laneSet, int slot, int lane, int numChannels, const float* const* channels, int sourceOffset,
                           std::int64_t begin, std::int64_t frame, int numFrames) noexcept
{
    const auto index = ringIndex (begin, frame, m_capacity);
    const auto first = juce::jmin (numFrames, m_capacity - index);

    for (int ch = 0; ch < numChannels; ++ch)
    {
        auto* ring = m_samples.data() + channelIndex (laneSet, slot, lane, ch);
        const auto* source = channels[ch] + sourceOffset;
        std::copy (source, source + first, ring + index);
        std::copy (source + first, source + numFrames, ring);
    }
}

void MBoxStemRings::publish (int laneSet, int slot, std::int64_t end, std::int64_t sourceEnd) noexcept
{
    auto& header = m_headers[(size_t) (laneSet * m_numSlots + slot)];
    header.m_sourceEnd.store (sourceEnd, std::memory_order_release);
    header.m_end.store (end, std::memory_order_release);
}

MBoxStemRings::View MBoxStemRings::view (int laneSet, int slot) const noexcept
{
    const auto& header = m_headers[(size_t) (laneSet * m_numSlots + slot)];
    View view;
    const auto before = header.m_sequence.load (std::memory_order_acquire);

    if ((before & 1u) != 0)
        return view;

    view.m_generation = header.m_generation.load (std::memory_order_acquire);
    view.m_stemId = header.m_stemId.load (std::memory_order_acquire);
    view.m_begin = header.m_begin.load (std::memory_order_acquire);
    view.m_end = header.m_end.load (std::memory_order_acquire);
    view.m_sourceEnd = header.m_sourceEnd.load (std::memory_order_acquire);
    view.m_valid = header.m_sequence.load (std::memory_order_acquire) == before;
    return view;
}

void MBoxStemRings::read (int laneSet, int slot, int lane, int numChannels, float* const* channels, int destinationOffset,
                          std::int64_t begin, std::int64_t frame, int numFrames) const noexcept
{
    const auto index = ringIndex (begin, frame, m_capacity);
    const auto first = juce::jmin (numFrames, m_capacity - index);

    for (int ch = 0; ch < numChannels; ++ch)
    {
        const auto* ring = m_samples.data() + channelIndex (laneSet, slot, lane, ch);
        auto* destination = channels[ch] + destinationOffset;
        std::copy (ring + index, ring + index + first, destination);
        std::copy (ring, ring + (numFrames - first), destination + first);
    }
}

//==============================================================================
// MBoxWakeSignal
//==============================================================================
#if JUCE_MAC || JUCE_IOS
struct MBoxWakeSignal::Native
{
    dispatch_semaphore_t m_semaphore { dispatch_semaphore_create (0) };
    ~Native()  { dispatch_release (m_semaphore); }
    void post() noexcept  { dispatch_semaphore_signal (m_semaphore); }
    void wait (int timeoutMs) noexcept
    {
        dispatch_semaphore_wait (m_semaphore, dispatch_time (DISPATCH_TIME_NOW, (std::int64_t) timeoutMs * 1000000));
    }
};
#elif JUCE_WINDOWS
struct MBoxWakeSignal::Native
{
    HANDLE m_semaphore { CreateSemaphoreW (nullptr, 0, 1 << 20, nullptr) };
    ~Native()  { CloseHandle (m_semaphore); }
    void post() noexcept  { ReleaseSemaphore (m_semaphore, 1, nullptr); }
    void wait (int timeoutMs) noexcept  { WaitForSingleObject (m_semaphore, (DWORD) timeoutMs); }
};
#else
struct MBoxWakeSignal::Native
{
    sem_t m_semaphore;
    Native()   { sem_init (&m_semaphore, 0, 0); }
    ~Native()  { sem_destroy (&m_semaphore); }
    void post() noexcept  { sem_post (&m_semaphore); }
    void wait (int timeoutMs) noexcept
    {
        timespec deadline {};
        clock_gettime (CLOCK_REALTIME, &deadline);
        deadline.tv_sec += timeoutMs / 1000;
        deadline.tv_nsec += (long) (timeoutMs % 1000) * 1000000L;

        if (deadline.tv_nsec >= 1000000000L)
        {
            ++deadline.tv_sec;
            deadline.tv_nsec -= 1000000000L;
        }

        while (sem_timedwait (&m_semaphore, &deadline) != 0 && errno == EINTR) {}
    }
};
#endif

MBoxWakeSignal::MBoxWakeSignal() : m_native (std::make_unique<Native>()) {}
MBoxWakeSignal::~MBoxWakeSignal() = default;

void MBoxWakeSignal::signal() noexcept
{
    if (! m_pending.exchange (true))
        m_native->post();
}

// Cleared after the wait, before the caller looks for work: a signal from then on posts again
void MBoxWakeSignal::wait (int timeoutMs) noexcept
{
    m_native->wait (timeoutMs);
    m_pending.store (false);
}

//==============================================================================
// MBoxPreRenderer: the workers
//==============================================================================
struct MBoxPreRenderer::Worker
{
    int m_index { 0 };
    std::uint64_t m_ringsSerial { 0 };   // the rings m_stems was sized for
    std::array<std::vector<StemState>, MBoxStemRings::numLaneSets> m_stems;
    juce::AudioBuffer<float> m_source { 2, blockFrames }, m_bus { 2, blockFrames };

    std::array<std::atomic<std::uint32_t>, MBoxStemRings::numLaneSets> m_ready {};
    std::atomic<std::uint64_t> m_released { 0 };
    bool m_idle { true };

    std::uint32_t m_flushId { 0 };
    std::int64_t m_flushDone { 0 };

    MBoxWakeSignal m_wake;
    std::unique_ptr<WorkerThread> m_thread;
};

class MBoxPreRenderer::WorkerThread final : public juce::Thread
{
public:
    WorkerThread (MBoxPreRenderer& owner, Worker& worker)
        : juce::Thread ("MBox pre-render " + juce::String (worker.m_index + 1)), m_owner (owner), m_worker (worker)
    {
    }

    ~WorkerThread() override
    {
        signalThreadShouldExit();
        m_worker.m_wake.signal();
        stopThread (5000);
    }

    void run() override
    {
        while (! threadShouldExit())
            if (! m_owner.runRound (m_worker, -1))
                m_worker.m_wake.wait (m_worker.m_idle ? idleTimeoutMs : workTimeoutMs);
    }

private:
    MBoxPreRenderer& m_owner;
    Worker& m_worker;
};

MBoxPreRenderer::MBoxPreRenderer (Mode mode, int numWorkers, int aheadFrames, double sampleRate)
    : m_mode (mode),
      m_aheadFrames (mode == Mode::OnDemand ? 0 : juce::jmax (blockFrames, aheadFrames)),
      m_fadeFrames (juce::jmax (1, (int) std::lround (transportFadeSeconds * sampleRate))),
      m_clickSounds (sampleRate)
{
    const auto count = juce::jlimit (1, maxWorkers, numWorkers);

    for (int i = 0; i < count; ++i)
    {
        auto worker = std::make_unique<Worker>();
        worker->m_index = i;
        m_workers.push_back (std::move (worker));
    }

    if (m_mode == Mode::Threads)
    {
        for (auto& worker : m_workers)
        {
            worker->m_thread = std::make_unique<WorkerThread> (*this, *worker);
            worker->m_thread->startThread (juce::Thread::Priority::high);
        }
    }
}

MBoxPreRenderer::~MBoxPreRenderer()
{
    for (auto& worker : m_workers)
        worker->m_thread.reset();
}

//==============================================================================
// Message thread: stem slots and rings
//==============================================================================
void MBoxPreRenderer::prepareToPublish (MBoxPlaylistPlayer& player, const MBoxPlaylistPlayer* previous) const
{
    int numSlots = 1;

    for (size_t s = 0; s < player.m_songs.size(); ++s)
    {
        auto& song = *player.m_songs[s];
        const auto* old = previous != nullptr && s < previous->m_songs.size() ? previous->m_songs[s].get() : nullptr;

        if (old != &song)
        {
            // A track rebuilt from a running one keeps its slot and id (it shares its mix state)
            for (auto& track : song.m_tracks)
            {
                if (! track.isRecordedAudio())
                {
                    track.m_stemSlot = -1;
                    track.m_stemId = 0;
                    continue;
                }

                if (track.m_stemId != 0 && track.m_stemSlot >= 0)
                    continue;

                if (old != nullptr)
                {
                    for (const auto& oldTrack : old->m_tracks)
                    {
                        if (oldTrack.m_stemId != 0 && oldTrack.m_mix[0] != nullptr && oldTrack.m_mix[0] == track.m_mix[0])
                        {
                            track.m_stemSlot = oldTrack.m_stemSlot;
                            track.m_stemId = oldTrack.m_stemId;
                            break;
                        }
                    }
                }
            }

            // The others take a slot neither the running song nor this one uses: a ring still
            // holding a removed track's audio is never read as a new one's
            std::vector<int> used;

            if (old != nullptr)
                for (const auto& oldTrack : old->m_tracks)
                    if (oldTrack.m_stemSlot >= 0)
                        used.push_back (oldTrack.m_stemSlot);

            for (const auto& track : song.m_tracks)
                if (track.m_stemSlot >= 0 && track.m_stemId != 0)
                    used.push_back (track.m_stemSlot);

            for (auto& track : song.m_tracks)
            {
                if (! track.isRecordedAudio() || track.m_stemId != 0)
                    continue;

                int slot = 0;

                while (std::find (used.begin(), used.end(), slot) != used.end())
                    ++slot;

                track.m_stemSlot = slot;
                track.m_stemId = nextStemId.fetch_add (1);
                used.push_back (slot);
            }
        }

        for (const auto& track : song.m_tracks)
            numSlots = juce::jmax (numSlots, track.m_stemSlot + 1);
    }

    // Room for the read-ahead (the source runs R ahead of the inserts' output), what the workers
    // keep ahead, and a few blocks
    const auto capacity = player.m_recordedReadAhead + m_aheadFrames + 4 * blockFrames;
    const auto& rings = player.m_stemRings;
    const bool reuse = previous != nullptr && rings != nullptr && rings == previous->m_stemRings
                    && rings->getNumSlots() >= numSlots && rings->getCapacity() >= capacity;

    // New rings have spare slots, so a rebuild adding a few tracks keeps them (and the stems
    // carry on through it)
    if (! reuse)
        player.m_stemRings = std::make_shared<MBoxStemRings> (juce::jmax (minSlots, numSlots + spareSlots), capacity);
}

std::uint64_t MBoxPreRenderer::getReleasedGeneration() const noexcept
{
    // OnDemand: the workers' work runs inside the audio thread's blocks, which acknowledge players
    if (m_mode == Mode::OnDemand)
        return std::numeric_limits<std::uint64_t>::max();

    auto released = std::numeric_limits<std::uint64_t>::max();

    for (const auto& worker : m_workers)
        released = juce::jmin (released, worker->m_released.load());

    return released;
}

int MBoxPreRenderer::pump()
{
    jassert (m_mode == Mode::Manual);
    int working = 0;

    for (auto& worker : m_workers)
        working += runRound (*worker, -1) ? 1 : 0;

    return working;
}

//==============================================================================
// Audio thread: the control, written under a sequence lock (wait-free: a worker reading it
// while it is written retries)
//==============================================================================
void MBoxPreRenderer::publish (const Control& control) noexcept MBOX_NONBLOCKING
{
    const auto sequence = m_sequence.fetch_add (1, std::memory_order_acq_rel);
    m_player.store (control.m_player, std::memory_order_release);
    m_playerGeneration.store (control.m_playerGeneration, std::memory_order_release);
    m_currentGeneration.store (control.m_current.m_generation, std::memory_order_release);
    m_currentSong.store (control.m_current.m_songIndex, std::memory_order_release);
    m_currentStart.store (control.m_current.m_start, std::memory_order_release);
    m_nextGeneration.store (control.m_next.m_generation, std::memory_order_release);
    m_nextSong.store (control.m_next.m_songIndex, std::memory_order_release);
    m_nextStart.store (control.m_next.m_start, std::memory_order_release);
    m_consumed.store (control.m_consumed, std::memory_order_release);
    m_flushId.store (control.m_flushId, std::memory_order_release);
    m_flushSong0.store (control.m_flushSongs[0], std::memory_order_release);
    m_flushSong1.store (control.m_flushSongs[1], std::memory_order_release);
    m_flushedFrames.store (control.m_flushedFrames, std::memory_order_release);
    m_sequence.store (sequence + 2, std::memory_order_release);
}

bool MBoxPreRenderer::readControl (Control& control) const noexcept
{
    for (int attempt = 0; attempt < controlReadAttempts; ++attempt)
    {
        const auto before = m_sequence.load (std::memory_order_acquire);

        if ((before & 1u) == 0)
        {
            control.m_player = m_player.load (std::memory_order_acquire);
            control.m_playerGeneration = m_playerGeneration.load (std::memory_order_acquire);
            control.m_current = { m_currentGeneration.load (std::memory_order_acquire), m_currentSong.load (std::memory_order_acquire),
                                  m_currentStart.load (std::memory_order_acquire) };
            control.m_next = { m_nextGeneration.load (std::memory_order_acquire), m_nextSong.load (std::memory_order_acquire),
                               m_nextStart.load (std::memory_order_acquire) };
            control.m_consumed = m_consumed.load (std::memory_order_acquire);
            control.m_flushId = m_flushId.load (std::memory_order_acquire);
            control.m_flushSongs = { m_flushSong0.load (std::memory_order_acquire), m_flushSong1.load (std::memory_order_acquire) };
            control.m_flushedFrames = m_flushedFrames.load (std::memory_order_acquire);

            if (m_sequence.load (std::memory_order_acquire) == before)
                return true;
        }

        if (attempt >= 8)
            std::this_thread::yield();
    }

    return false;
}

void MBoxPreRenderer::wakeWorkers() noexcept MBOX_NONBLOCKING
{
    if (m_mode == Mode::Threads)
        for (auto& worker : m_workers)
            worker->m_wake.signal();
}

bool MBoxPreRenderer::isReady (const Target& target) const noexcept MBOX_NONBLOCKING
{
    const auto laneSet = (size_t) (target.m_songIndex % MBoxStemRings::numLaneSets);

    for (const auto& worker : m_workers)
        if (worker->m_ready[laneSet].load (std::memory_order_acquire) != target.m_generation)
            return false;

    return true;
}

void MBoxPreRenderer::renderOnDemand (std::int64_t sourceEnd) noexcept
{
    jassert (m_mode == Mode::OnDemand);

    for (auto& worker : m_workers)
        runRound (*worker, sourceEnd);
}

//==============================================================================
// A worker's round: the current target up to its limit, the next song's start, the flush
//==============================================================================
bool MBoxPreRenderer::runRound (Worker& worker, std::int64_t onDemandSourceEnd)
{
    Control control;

    if (! readControl (control))
        return true;   // being written over and over: look again at once

    const auto start = std::chrono::steady_clock::now();
    bool worked = false;
    worker.m_idle = control.m_current.m_generation == 0 && control.m_next.m_generation == 0;

    if (auto* player = control.m_player; player != nullptr && player->m_stemRings != nullptr)
    {
        auto& rings = *player->m_stemRings;

        // New rings (a full build): every stem starts again (the target is new too)
        if (worker.m_ringsSerial != rings.getSerial())
        {
            worker.m_ringsSerial = rings.getSerial();

            for (auto& stems : worker.m_stems)
                stems.assign ((size_t) rings.getNumSlots(), StemState {});
        }

        const auto readAhead = (std::int64_t) player->m_recordedReadAhead;

        if (control.m_current.m_generation != 0)
        {
            const auto limit = m_mode == Mode::OnDemand ? onDemandSourceEnd
                                                        : juce::jmax (control.m_consumed, control.m_current.m_start) + readAhead + m_aheadFrames;
            worked = renderTarget (worker, *player, control.m_current, control.m_consumed, limit) || worked;
        }

        // The next song's start, once the current target is ready (OnDemand renders nothing
        // ahead: the next song's inserts are fed as the inline path feeds them)
        if (m_mode != Mode::OnDemand && control.m_next.m_generation != 0 && control.m_current.m_generation != 0
            && worker.m_ready[(size_t) (control.m_current.m_songIndex % MBoxStemRings::numLaneSets)].load() == control.m_current.m_generation)
        {
            const auto& next = control.m_next;
            worked = renderTarget (worker, *player, next, next.m_start, next.m_start + readAhead + m_aheadFrames) || worked;
        }

        worked = flush (worker, control, *player) || worked;

        if (control.m_flushId != 0 && control.m_flushId == worker.m_flushId && worker.m_flushDone < control.m_flushedFrames)
            worker.m_idle = false;
    }

    // Done with every player older than the one in this control: the next round reads a newer one
    worker.m_released.store (control.m_playerGeneration);

    if (worked)
        m_workerNanos.fetch_add (std::chrono::duration_cast<std::chrono::nanoseconds> (std::chrono::steady_clock::now() - start).count(),
                                 std::memory_order_relaxed);

    return worked;
}

bool MBoxPreRenderer::ownsSlot (const Worker& worker, const MBoxSongPlayer::Track& track, const MBoxStemRings& rings) const noexcept
{
    return track.isRecordedAudio() && track.m_stemSlot >= 0 && track.m_stemSlot < rings.getNumSlots()
        && track.m_stemSlot % (int) m_workers.size() == worker.m_index;
}

// Renders the worker's stems of a target until their source reaches sourceLimit, one block per
// stem per pass (so every stem gets its first block early). A stem whose generation or track
// changed starts again: at the target's start, or (joining a running target) a little after
// the read position. Returns whether it rendered anything.
bool MBoxPreRenderer::renderTarget (Worker& worker, MBoxPlaylistPlayer& player, const Target& target, std::int64_t consumed,
                                    std::int64_t sourceLimit)
{
    if (! juce::isPositiveAndBelow (target.m_songIndex, (int) player.m_songs.size()))
        return false;

    const auto& song = *player.m_songs[(size_t) target.m_songIndex];
    auto& rings = *player.m_stemRings;
    const auto laneSet = target.m_songIndex % MBoxStemRings::numLaneSets;
    auto& stems = worker.m_stems[(size_t) laneSet];
    const auto readAhead = player.m_recordedReadAhead;
    const auto readPosition = juce::jmax (consumed, target.m_start);

    // Never more than the capacity ahead of what the audio thread read (it reads [consumed, ...))
    sourceLimit = juce::jmin (sourceLimit, readPosition + readAhead + rings.getCapacity() - blockFrames);

    for (const auto& track : song.m_tracks)
    {
        if (! ownsSlot (worker, track, rings))
            continue;

        auto& state = stems[(size_t) track.m_stemSlot];
        const bool same = state.m_generation == target.m_generation && state.m_stemId == track.m_stemId;

        // Behind the reader (it ran dry: an underrun): the frames it missed are gone, so it
        // starts again a block ahead of the read position rather than render them late
        const bool behind = same && m_mode != Mode::OnDemand && juce::jmax (state.m_begin, state.m_fed - readAhead) < consumed;

        if (same && ! behind)
            continue;

        // The inserts' padding holds audio from elsewhere: emptied (its output is discarded
        // until begin anyway, as the inline path mutes it while priming)
        const auto begin = consumed > target.m_start ? consumed + getJoinLead() : target.m_start;
        state = { target.m_generation, track.m_stemId, begin, begin };

        for (const auto& inserts : track.m_inserts)
            if (inserts != nullptr)
                inserts->clearDelay();

        rings.reset (laneSet, track.m_stemSlot, target.m_generation, track.m_stemId, begin);
    }

    bool worked = false;
    Control control;
    Control latest;
    const bool watchControl = m_mode != Mode::OnDemand && readControl (control);

    for (;;)
    {
        bool progressed = false, primed = true;

        for (const auto& track : song.m_tracks)
        {
            if (! ownsSlot (worker, track, rings))
                continue;

            auto& state = stems[(size_t) track.m_stemSlot];

            if (state.m_fed < sourceLimit)
            {
                renderBlock (worker, song, track, rings, laneSet, state, (int) juce::jmin ((std::int64_t) blockFrames, sourceLimit - state.m_fed),
                             readAhead);
                progressed = true;
            }

            // Primed: its first block is out (past the inserts' stale output), or it reached the limit
            primed = primed && (state.m_fed >= state.m_begin + readAhead + blockFrames || state.m_fed >= sourceLimit);
        }

        if (primed)
            worker.m_ready[(size_t) laneSet].store (target.m_generation, std::memory_order_release);

        worked = worked || progressed;

        if (! progressed)
            break;

        // A new target (a jump) or player: stop here and look again
        if (watchControl && readControl (latest)
            && (latest.m_player != control.m_player || ! (latest.m_current == control.m_current) || ! (latest.m_next == control.m_next)))
            break;
    }

    return worked;
}

// One block of a stem: its source [fed, fed + numFrames) (written to the source lane), through
// each bus's inserts; their output, frames [fed - R, fed - R + numFrames), kept from begin on
void MBoxPreRenderer::renderBlock (Worker& worker, const MBoxSongPlayer& song, const MBoxSongPlayer::Track& track,
                                   MBoxStemRings& rings, int laneSet, StemState& state, int numFrames, int readAhead)
{
    const auto from = state.m_fed;
    const auto slot = track.m_stemSlot;
    const auto numSourceChannels = track.m_type == TrackType::Audio ? 2 : 1;
    // As the inline path renders it (MBoxRenderer::renderSegment). The pointers are taken after
    // the clear: a whole-buffer clear marks the buffer clear, and copyFrom would copy silence.
    worker.m_source.clear (0, numFrames);
    auto* const* source = worker.m_source.getArrayOfWritePointers();

    if (track.m_type == TrackType::Audio)
        renderClipSource (song, track, from, numFrames, source[0], source[1], m_fadeFrames);
    else
        MBoxClickSounds::render (track.m_infoClicks, m_clickSounds.getInfo (false), m_clickSounds.getInfo (true), from, numFrames, source[0]);

    rings.write (laneSet, slot, MBoxStemRings::sourceLane, numSourceChannels, source, 0, state.m_begin, from, numFrames);

    const auto outputFrom = from - readAhead;
    const auto skip = (int) juce::jlimit ((std::int64_t) 0, (std::int64_t) numFrames, state.m_begin - outputFrom);

    for (int bus = 0; bus < numberOfMixBus; ++bus)
    {
        auto* inserts = track.m_inserts[(size_t) bus].get();

        if (inserts == nullptr)
            continue;

        const auto numChannels = inserts->getNumChannels();
        const float* const* output = source;

        if (! inserts->isPassThrough())
        {
            for (int ch = 0; ch < numChannels; ++ch)
                worker.m_bus.copyFrom (ch, 0, worker.m_source, ch, 0, numFrames);

            inserts->process (worker.m_bus.getArrayOfWritePointers(), numFrames);
            output = worker.m_bus.getArrayOfReadPointers();
        }

        if (skip < numFrames)
            rings.write (laneSet, slot, bus, numChannels, output, skip, state.m_begin, outputFrom + skip, numFrames - skip);
    }

    state.m_fed = from + numFrames;
    rings.publish (laneSet, slot, juce::jmax (state.m_begin, state.m_fed - readAhead), state.m_fed);
}

// After a stop: the stopped song's recorded inserts run on silence for as long as the audio
// thread runs its own chains (MBoxRenderer::flushChains), so their plugins hold nothing at the
// next play. A new target ends it.
bool MBoxPreRenderer::flush (Worker& worker, const Control& control, MBoxPlaylistPlayer& player)
{
    if (control.m_flushId == 0 || control.m_current.m_generation != 0)
        return false;

    if (control.m_flushId != worker.m_flushId)
    {
        worker.m_flushId = control.m_flushId;
        worker.m_flushDone = 0;
    }

    auto remaining = control.m_flushedFrames - worker.m_flushDone;

    if (remaining <= 0)
        return false;

    const auto& rings = *player.m_stemRings;

    while (remaining > 0)
    {
        const auto numFrames = (int) juce::jmin ((std::int64_t) blockFrames, remaining);

        for (const auto songIndex : control.m_flushSongs)
        {
            if (! juce::isPositiveAndBelow (songIndex, (int) player.m_songs.size()))
                continue;

            for (const auto& track : player.m_songs[(size_t) songIndex]->m_tracks)
            {
                if (! ownsSlot (worker, track, rings))
                    continue;

                for (const auto& inserts : track.m_inserts)
                {
                    if (inserts == nullptr || inserts->getNumPlugins() == 0)
                        continue;

                    worker.m_bus.clear (0, numFrames);
                    inserts->process (worker.m_bus.getArrayOfWritePointers(), numFrames);
                }
            }
        }

        remaining -= numFrames;
        worker.m_flushDone += numFrames;
    }

    return true;
}
