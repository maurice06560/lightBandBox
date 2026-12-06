#include "MBoxServer.h"
#include "../Analysis/MBoxAnalysisJson.h"

#include <deque>

#if JUCE_MAC || JUCE_IOS
 #include <sys/socket.h>
#endif

namespace
{
    // How often the reader and acceptor threads check whether to stop (also bounds how long
    // destroying a client takes)
    constexpr int readerPollMs = 100;

    // How soon the writer thread retries a client whose socket was full
    constexpr int writerRetryMs = 5;

    // A client's outbound queue (the lines not yet taken by its socket). Overflowing it kills
    // the client. Frequent state events replace their unsent copy, so a client that keeps
    // reading never gets near these.
    constexpr size_t maxQueuedLines = 1000;
    constexpr size_t maxQueuedBytes = 1 << 20;

    //==========================================================================
    // Makes a client socket non-blocking, so the writer thread never waits in a write (a read
    // of 0 bytes only sets the socket's blocking state, which the reader's non-blocking reads
    // keep). On Apple platforms, a write to a connection the peer reset must not raise
    // SIGPIPE, which would end the process.
    void prepareClientSocket (juce::StreamingSocket& socket)
    {
       #if JUCE_MAC || JUCE_IOS
        int on = 1;
        ::setsockopt (socket.getRawSocketHandle(), SOL_SOCKET, SO_NOSIGPIPE, &on, (socklen_t) sizeof (on));
       #endif

        char unused = 0;
        socket.read (&unused, 0, false);
    }

    // Compares a client's secret with the server's in a time that depends only on the length
    // of the client's
    bool secretsMatch (const juce::String& given, const juce::String& secret)
    {
        const auto a = given.toStdString();
        const auto b = secret.toStdString();
        unsigned int difference = a.size() == b.size() ? 0u : 1u;

        for (size_t i = 0; i < a.size(); ++i)
            difference |= (unsigned int) ((unsigned char) a[i] ^ (unsigned char) (b.empty() ? 0 : b[i % b.size()]));

        return difference == 0 && ! b.empty();
    }

    juce::String toCompactJson (const juce::var& value)
    {
        return juce::JSON::toString (value, juce::JSON::FormatOptions {}.withSpacing (juce::JSON::Spacing::none));
    }

    juce::var makeObject()  { return juce::var (new juce::DynamicObject()); }

    void set (juce::var& object, const juce::Identifier& name, const juce::var& value)
    {
        object.getDynamicObject()->setProperty (name, value);
    }

    // The outcome of a dispatched request: a result, or an error code and message
    struct Outcome
    {
        juce::var m_result;
        int m_code { 0 };
        juce::String m_message;

        static Outcome ok (juce::var result = makeObject())  { return { std::move (result), 0, {} }; }
        static Outcome error (int code, const juce::String& message)  { return { {}, code, message }; }

        static Outcome from (const MBoxResult& result)
        {
            return result.wasOk() ? ok() : error (MBoxComAPI::rejected, result.m_message);
        }
    };

    //==========================================================================
    // Typed parameter readers. Each returns false when the parameter is missing or has the
    // wrong JSON type.
    bool getInt (const juce::var& params, const char* name, int& value)
    {
        const auto& item = params[name];

        if (! (item.isInt() || item.isInt64() || (item.isDouble() && std::floor ((double) item) == (double) item)))
            return false;

        value = (int) item;
        return true;
    }

    bool getDouble (const juce::var& params, const char* name, double& value)
    {
        const auto& item = params[name];

        if (! (item.isInt() || item.isInt64() || item.isDouble()))
            return false;

        value = (double) item;
        return true;
    }

    bool getBool (const juce::var& params, const char* name, bool& value)
    {
        const auto& item = params[name];

        if (! item.isBool())
            return false;

        value = (bool) item;
        return true;
    }

    bool getString (const juce::var& params, const char* name, std::string& value)
    {
        const auto& item = params[name];

        if (! item.isString())
            return false;

        value = item.toString().toStdString();
        return true;
    }

    // target: {"slot": {"bank": b, "slot": s}}, {"insert": {"bus": b, "track": t}} or {"master": {"bus": b}}
    bool getTarget (const juce::var& params, MBoxEffectTarget& target)
    {
        const auto& json = params["target"];

        if (json.hasProperty ("slot"))
        {
            target.m_kind = MBoxEffectTarget::Kind::Slot;
            return getInt (json["slot"], "bank", target.m_bank) && getInt (json["slot"], "slot", target.m_slot);
        }

        if (json.hasProperty ("insert"))
        {
            target.m_kind = MBoxEffectTarget::Kind::Insert;
            return getInt (json["insert"], "bus", target.m_bus) && getInt (json["insert"], "track", target.m_track);
        }

        if (json.hasProperty ("master"))
        {
            target.m_kind = MBoxEffectTarget::Kind::Master;
            return getInt (json["master"], "bus", target.m_bus);
        }

        return false;
    }

    juce::var namesToJson (const std::vector<std::string>& names)
    {
        juce::Array<juce::var> list;

        for (const auto& name : names)
            list.add (juce::String (name));

        return list;
    }
}

//==============================================================================
// One connected client: a reader thread, and the outbound queue the writer thread drains
//==============================================================================
class MBoxServer::Client final : private juce::Thread
{
public:
    Client (juce::WeakReference<MBoxServer> server, juce::WaitableEvent& writerWake,
            std::unique_ptr<juce::StreamingSocket> socket, int id)
        : juce::Thread ("MBox TCP client " + juce::String (id)),
          m_server (std::move (server)), m_writerWake (writerWake), m_socket (std::move (socket)), m_id (id)
    {
        m_session.m_clientId = id;
        prepareClientSocket (*m_socket);
        startThread();
    }

    // Writer thread (or stop()). Returns within the reader's poll interval.
    ~Client() override
    {
        signalThreadShouldExit();
        m_socket->close();
        stopThread (2000);
    }

    int getId() const noexcept     { return m_id; }
    bool isDead() const noexcept   { return m_dead; }

    // False once the client is dead or being closed: its requests are ignored
    bool isAcceptingLines() const noexcept  { return ! m_dead && ! m_closing; }

    // Message thread
    MBoxServer::Session m_session;

    //==========================================================================
    // Any thread. Queues one line (ending with '\n') for the writer thread and never blocks on
    // the network. With a coalesceKey, an unsent line queued with the same key is dropped, so
    // only the newest one goes out (after everything queued before it). Returns false if the
    // client is dead or closing, or if the line overflowed its queue, which kills the client.
    bool enqueue (std::shared_ptr<const std::string> line, const std::string& coalesceKey = {})
    {
        bool overflow = false;
        size_t numLines = 0, numBytes = 0;

        {
            const juce::ScopedLock lock (m_queueLock);

            if (m_dead || m_closing)
                return false;

            if (! coalesceKey.empty())
            {
                for (auto it = m_queue.begin(); it != m_queue.end(); ++it)
                {
                    if (it->m_coalesceKey == coalesceKey)
                    {
                        m_queuedBytes -= it->m_line->size();
                        m_queue.erase (it);
                        break;
                    }
                }
            }

            m_queuedBytes += line->size();
            m_queue.push_back ({ std::move (line), coalesceKey });
            numLines = m_queue.size();
            numBytes = m_queuedBytes;
            overflow = numLines > maxQueuedLines || numBytes > maxQueuedBytes;
        }

        if (overflow)
            markDead ("isn't reading (" + juce::String ((juce::int64) numLines) + " lines, "
                      + juce::String ((juce::int64) numBytes) + " bytes queued): disconnecting");

        m_writerWake.signal();
        return ! overflow;
    }

    // Any thread. Queues one line (without its '\n').
    void send (const juce::String& line)
    {
        enqueue (std::make_shared<const std::string> ((line + "\n").toStdString()));
    }

    // Any thread. Closes the connection once the lines already queued are sent; nothing more
    // is queued or handled.
    void closeAfterFlush()
    {
        {
            const juce::ScopedLock lock (m_queueLock);
            m_closing = true;
        }

        m_writerWake.signal();
    }

    // Any thread. The writer thread disconnects the client soon after.
    void markDead (const juce::String& reason)
    {
        if (m_dead.exchange (true))
            return;

        if (reason.isNotEmpty())
            juce::Logger::writeToLog ("MBoxServer: client " + juce::String (m_id) + " " + reason);

        {
            const juce::ScopedLock lock (m_queueLock);
            m_queue.clear();
            m_queuedBytes = 0;
        }

        m_writerWake.signal();
    }

    //==========================================================================
    // Writer thread. Writes queued lines until the queue is empty or the socket can take no
    // more (the socket is non-blocking, so this never waits). Kills a client whose socket has
    // taken nothing for clientTimeoutMs. Returns true while lines are left to send.
    bool flush()
    {
        while (! m_dead)
        {
            if (m_current == nullptr || m_offset >= m_current->size())
            {
                m_current.reset();
                m_offset = 0;
                bool closeNow = false;

                {
                    const juce::ScopedLock lock (m_queueLock);

                    if (m_queue.empty())
                    {
                        closeNow = m_closing;
                    }
                    else
                    {
                        m_current = std::move (m_queue.front().m_line);
                        m_queuedBytes -= m_current->size();
                        m_queue.pop_front();
                    }
                }

                if (m_current == nullptr)
                {
                    if (closeNow)
                        markDead ("closed by the server");

                    m_blockedSince.reset();
                    return false;
                }
            }

            const auto remaining = juce::jmin (m_current->size() - m_offset, (size_t) MBoxComAPI::maxMessageBytes);
            const auto written = m_socket->write (m_current->data() + m_offset, (int) remaining);

            if (written > 0)
            {
                m_offset += (size_t) written;
                m_blockedSince.reset();
                continue;
            }

            // The socket's buffer is full. (If the connection failed, the reader thread notices.)
            const auto now = juce::Time::getMillisecondCounter();

            if (! m_blockedSince.has_value())
                m_blockedSince = now;
            else if (now - *m_blockedSince > (juce::uint32) MBoxComAPI::clientTimeoutMs)
                markDead ("hasn't read anything for " + juce::String (MBoxComAPI::clientTimeoutMs) + " ms: disconnecting");

            return ! m_dead;
        }

        return false;
    }

private:
    struct QueuedLine
    {
        std::shared_ptr<const std::string> m_line;
        std::string m_coalesceKey;
    };

    // Reads bytes, splits them into lines and passes each line to the message thread.
    // Disconnects a client that sends nothing for clientTimeoutMs or a line that is too long.
    void run() override
    {
        juce::MemoryOutputStream pending;
        char buffer[4096];
        auto lastActivity = juce::Time::getMillisecondCounter();
        juce::String reason;

        while (! threadShouldExit())
        {
            const auto ready = m_socket->waitUntilReady (true, readerPollMs);

            if (ready < 0)
                break;

            if (ready == 0)
            {
                if (juce::Time::getMillisecondCounter() - lastActivity > (juce::uint32) MBoxComAPI::clientTimeoutMs)
                {
                    reason = "sent nothing for " + juce::String (MBoxComAPI::clientTimeoutMs) + " ms: disconnecting";
                    break;
                }

                continue;
            }

            const auto numRead = m_socket->read (buffer, (int) sizeof (buffer), false);

            if (numRead <= 0)
                break;

            lastActivity = juce::Time::getMillisecondCounter();

            for (int i = 0; i < numRead; ++i)
            {
                if (buffer[i] != '\n')
                {
                    pending.writeByte (buffer[i]);
                    continue;
                }

                auto line = juce::String::fromUTF8 ((const char*) pending.getData(), (int) pending.getDataSize()).trimEnd();
                pending.reset();

                if (line.isNotEmpty())
                    postLine (line);
            }

            if ((int) pending.getDataSize() > MBoxComAPI::maxMessageBytes)
            {
                // Sent by the writer thread, which then closes the connection
                send ("{\"id\":null,\"error\":{\"code\":1,\"message\":\"Message too long\"}}");
                closeAfterFlush();
                return;
            }
        }

        markDead (reason);
    }

    void postLine (const juce::String& line)
    {
        juce::MessageManager::callAsync ([server = m_server, id = m_id, line]
        {
            auto* s = server.get();

            if (s == nullptr)
                return;

            // Held while handling. If the client dies meanwhile, the writer thread waits for
            // this reference to go before destroying it, so that never happens here.
            std::shared_ptr<Client> client;

            {
                const juce::ScopedLock lock (s->m_clientsLock);

                for (auto& candidate : s->m_clients)
                    if (candidate->getId() == id)
                        client = candidate;
            }

            if (client == nullptr || ! client->isAcceptingLines())
                return;

            client->send (s->handleRequestLine (line, client->m_session));

            if (client->m_session.m_closeRequested)
                client->closeAfterFlush();
        });
    }

    juce::WeakReference<MBoxServer> m_server;
    juce::WaitableEvent& m_writerWake;
    std::unique_ptr<juce::StreamingSocket> m_socket;
    const int m_id;
    std::atomic<bool> m_dead { false };

    // Guards the queue and m_closing (taken briefly, never across a socket call)
    juce::CriticalSection m_queueLock;
    std::deque<QueuedLine> m_queue;
    size_t m_queuedBytes { 0 };
    bool m_closing { false };

    // Writer thread: the line being written and how much of it is gone
    std::shared_ptr<const std::string> m_current;
    size_t m_offset { 0 };
    std::optional<juce::uint32> m_blockedSince;
};

//==============================================================================
// Waits for connections and creates a Client for each
//==============================================================================
class MBoxServer::Acceptor final : private juce::Thread
{
public:
    Acceptor (MBoxServer& server, std::unique_ptr<juce::StreamingSocket> listener)
        : juce::Thread ("MBox TCP acceptor"), m_server (server), m_weakServer (&server), m_listener (std::move (listener))
    {
        startThread();
    }

    ~Acceptor() override
    {
        signalThreadShouldExit();
        m_listener->close();
        stopThread (2000);
    }

private:
    void run() override
    {
        while (! threadShouldExit())
        {
            // Polled rather than blocking in accept(): closing a listener bound to one address
            // doesn't interrupt accept() on every platform
            const auto ready = m_listener->waitUntilReady (true, readerPollMs);

            if (ready < 0)
                break;

            if (ready == 0)
                continue;

            std::unique_ptr<juce::StreamingSocket> socket (m_listener->waitForNextConnection());

            if (socket == nullptr)
            {
                if (threadShouldExit() || ! m_listener->isConnected())
                    break;

                continue;
            }

            int id = 0;

            {
                const juce::ScopedLock lock (m_server.m_clientsLock);
                id = m_server.m_nextClientId++;
                m_server.m_clients.push_back (std::make_shared<Client> (m_weakServer, m_server.m_writerWake, std::move (socket), id));
            }

            juce::Logger::writeToLog ("MBoxServer: client " + juce::String (id) + " connected");
        }
    }

    MBoxServer& m_server;
    juce::WeakReference<MBoxServer> m_weakServer;
    std::unique_ptr<juce::StreamingSocket> m_listener;
};

//==============================================================================
// Sends the queued lines of every client and destroys the dead clients
//==============================================================================
class MBoxServer::Writer final : private juce::Thread
{
public:
    explicit Writer (MBoxServer& server)
        : juce::Thread ("MBox TCP writer"), m_server (server)
    {
        startThread();
    }

    ~Writer() override
    {
        signalThreadShouldExit();
        m_server.m_writerWake.signal();
        stopThread (4000);
    }

private:
    void run() override
    {
        std::vector<std::shared_ptr<Client>> clients;

        while (! threadShouldExit())
        {
            {
                const juce::ScopedLock lock (m_server.m_clientsLock);
                clients = m_server.m_clients;
            }

            // Writes never block, so a client that stops reading doesn't hold up the others
            bool busy = false;

            for (auto& client : clients)
                busy = client->flush() || busy;

            clients.clear();
            busy = m_server.reapDeadClients() || busy;

            // A full socket is retried soon; otherwise enqueue, a dead client or stop wakes us
            m_server.m_writerWake.wait (busy ? writerRetryMs : 1000);
        }
    }

    MBoxServer& m_server;
};

//==============================================================================
// MBoxServer
//==============================================================================
MBoxServer::MBoxServer (MBoxCoreAudio& core)
    : m_core (core)
{
}

MBoxServer::~MBoxServer()
{
    stop();
    masterReference.clear();
}

juce::Result MBoxServer::start (int port)
{
    stop();

    m_secret = m_secretOverride.value_or (juce::SystemStats::getEnvironmentVariable ("ONE_BOX_DATA_TCP_SECRET", {}));
    auto address = m_bindAddressOverride.value_or (juce::SystemStats::getEnvironmentVariable ("ONE_BOX_DATA_TCP_BIND", {})).trim();

    // createListener takes a numeric IPv4 address only
    if (address.equalsIgnoreCase ("localhost"))
        address = "127.0.0.1";

    auto listener = std::make_unique<juce::StreamingSocket>();

    if (! listener->createListener (port, address))
        return juce::Result::fail ("Can't listen on TCP port " + juce::String (port)
                                   + (address.isNotEmpty() ? " of address " + address : juce::String()));

    m_port = listener->getBoundPort();
    m_writer = std::make_unique<Writer> (*this);
    m_acceptor = std::make_unique<Acceptor> (*this, std::move (listener));
    juce::Logger::writeToLog ("MBoxServer: listening on port " + juce::String (m_port)
                              + (address.isNotEmpty() ? " of " + address : juce::String (" of every interface"))
                              + (m_secret.isNotEmpty() ? ", secret required" : ""));
    return juce::Result::ok();
}

void MBoxServer::stop()
{
    m_acceptor.reset();
    m_writer.reset();

    // Destroyed outside the lock: a client thread may be waiting for it in postLine's callback
    std::vector<std::shared_ptr<Client>> clients;

    {
        const juce::ScopedLock lock (m_clientsLock);
        clients.swap (m_clients);
    }

    clients.clear();
    m_deadClients.clear();
}

int MBoxServer::getNumClients() const
{
    const juce::ScopedLock lock (m_clientsLock);
    return (int) m_clients.size();
}

bool MBoxServer::reapDeadClients()
{
    juce::Array<int> disconnected;

    {
        const juce::ScopedLock lock (m_clientsLock);

        for (auto it = m_clients.begin(); it != m_clients.end();)
        {
            if ((*it)->isDead())
            {
                disconnected.add ((*it)->getId());
                m_deadClients.push_back (std::move (*it));
                it = m_clients.erase (it);
            }
            else
            {
                ++it;
            }
        }
    }

    for (auto id : disconnected)
        juce::Logger::writeToLog ("MBoxServer: client " + juce::String (id) + " disconnected");

    // A client no longer in m_clients can only still be held by the message thread, while it
    // handles one of its requests: destroying it is left for later then, so that the message
    // thread never joins a client thread
    for (auto it = m_deadClients.begin(); it != m_deadClients.end();)
    {
        if (it->use_count() == 1)
            it = m_deadClients.erase (it);
        else
            ++it;
    }

    return ! m_deadClients.empty();
}

void MBoxServer::broadcast (const MBoxEvent& event)
{
    juce::var data;
    juce::JSON::parse (juce::String (event.m_json), data);

    auto message = makeObject();
    set (message, "event", juce::String (event.m_name));
    set (message, "data", data);
    const auto line = std::make_shared<const std::string> ((toCompactJson (message) + "\n").toStdString());

    // State events sent many times per second: an unsent one is outdated by the next
    const auto coalesce = event.m_name == MBoxComAPI::Event::transport
                       || event.m_name == MBoxComAPI::Event::tuner
                       || event.m_name == MBoxComAPI::Event::analysisProgress
                       || event.m_name == MBoxComAPI::Event::performance
                       || event.m_name == MBoxComAPI::Event::latency;
    const auto coalesceKey = coalesce ? event.m_name : std::string();

    // Analysis events only go to the clients that asked for them (the ESP32 doesn't)
    const auto analysisEvent = juce::String (event.m_name).startsWith ("analysis");

    // Only queues lines (no network I/O) under the lock
    const juce::ScopedLock lock (m_clientsLock);

    for (auto& client : m_clients)
        if (client->m_session.m_helloDone && (! analysisEvent || client->m_session.m_analysisEvents) && client->isAcceptingLines())
            client->enqueue (line, coalesceKey);
}

//==============================================================================
// Performance and loopback JSON
//==============================================================================
namespace
{
    // Fewer digits than a double prints: enough for timings and loads, shorter lines
    double rounded (double value, double step)
    {
        return std::isfinite (value) ? std::round (value / step) * step : 0.0;
    }
}

juce::var MBoxServer::toJson (const MBoxPerformanceInfo& info)
{
    auto json = makeObject();
    set (json, "device", info.m_device);
    set (json, "sampleRate", info.m_sampleRate);
    set (json, "bufferSize", info.m_bufferSize);
    set (json, "requestedBufferSize", info.m_requestedBufferSize);
    set (json, "inputLatency", info.m_inputLatencySamples);
    set (json, "outputLatency", info.m_outputLatencySamples);
    set (json, "inputLatencyMs", rounded (info.m_inputLatencyMs, 0.01));
    set (json, "outputLatencyMs", rounded (info.m_outputLatencyMs, 0.01));
    set (json, "windowValid", info.m_windowValid);
    set (json, "callbackMeanUs", rounded (info.m_callbackMeanUs, 0.1));
    set (json, "callbackMaxUs", rounded (info.m_callbackMaxUs, 0.1));
    set (json, "load", rounded (info.m_load, 0.0001));
    set (json, "peakLoad", rounded (info.m_peakLoad, 0.0001));
    set (json, "allTimeMaxUs", rounded (info.m_allTimeMaxUs, 0.1));
    set (json, "overruns", (juce::int64) info.m_overruns);
    set (json, "blocks", (juce::int64) info.m_blocks);
    set (json, "driverXruns", info.m_driverXruns.has_value() ? juce::var (*info.m_driverXruns) : juce::var());
    set (json, "juceXruns", info.m_juceXruns);
    set (json, "cpuUsage", rounded (info.m_cpuUsage, 0.0001));
    set (json, "droppedMidi", (juce::int64) info.m_droppedMidi);
    set (json, "stemUnderruns", (juce::int64) info.m_stemUnderruns);
    set (json, "liveThreads", info.m_liveThreads);
    set (json, "liveWorkgroupThreads", info.m_liveWorkgroupThreads);
    set (json, "liveParallel", info.m_liveParallel);
    set (json, "liveParallelShare", rounded (info.m_liveParallelShare, 0.001));
    set (json, "liveWorkerShare", rounded (info.m_liveWorkerShare, 0.001));
    return json;
}

juce::var MBoxServer::toJson (const MBoxLatencyInfo& info)
{
    const auto toMs = [&info] (int samples) { return rounded (info.m_sampleRate > 0.0 ? 1000.0 * samples / info.m_sampleRate : 0.0, 0.01); };
    const auto ints = [] (const std::vector<int>& values)
    {
        juce::Array<juce::var> list;

        for (const auto value : values)
            list.add (value);

        return list;
    };

    juce::Array<juce::var> busTotals, busTotalsMs, bypasses;

    for (int bus = 1; bus <= (int) info.m_masterChains.size(); ++bus)
    {
        busTotals.add (info.getTotalSamples (bus));
        busTotalsMs.add (toMs (info.getTotalSamples (bus)));
        bypasses.add (bus <= (int) info.m_liveBypassesMaster.size() && info.m_liveBypassesMaster[(size_t) bus - 1]);
    }

    juce::Array<juce::var> inputs;

    for (size_t i = 0; i < info.m_liveInputs.size(); ++i)
    {
        const auto& live = info.m_liveInputs[i];
        juce::Array<juce::var> totals, totalsMs;

        for (int bus = 1; bus <= (int) info.m_masterChains.size(); ++bus)
        {
            totals.add (info.getInputTotalSamples (i, bus));
            totalsMs.add (toMs (info.getInputTotalSamples (i, bus)));
        }

        auto entry = makeObject();
        set (entry, "playerId", live.m_playerId);
        set (entry, "trackId", live.m_trackId);
        set (entry, "name", juce::String (live.m_name));
        set (entry, "input", live.m_input + 1);
        set (entry, "slotChain", live.m_slotChain);
        set (entry, "inserts", ints (live.m_inserts));
        set (entry, "alignmentGroup", live.m_alignmentGroup);
        set (entry, "alignmentPadding", ints (live.m_alignmentPadding));
        set (entry, "totalSamples", totals);
        set (entry, "totalMs", totalsMs);
        inputs.add (entry);
    }

    juce::Array<juce::var> warnings;

    for (const auto& warning : info.m_warnings)
    {
        auto entry = makeObject();

        switch (warning.m_kind)
        {
            case MBoxLatencyInfo::Warning::Kind::SlotChain:
                set (entry, "kind", "slotChain");
                set (entry, "playerId", warning.m_playerId);
                set (entry, "bank", warning.m_bank);
                set (entry, "slot", warning.m_slot);
                break;
            case MBoxLatencyInfo::Warning::Kind::Insert:
                set (entry, "kind", "insert");
                set (entry, "playerId", warning.m_playerId);
                set (entry, "song", juce::String (warning.m_song));
                set (entry, "trackId", warning.m_trackId);
                set (entry, "bus", warning.m_bus);
                break;
            case MBoxLatencyInfo::Warning::Kind::Master:
                set (entry, "kind", "master");
                set (entry, "bus", warning.m_bus);
                break;
        }

        set (entry, "name", juce::String (warning.m_name));
        set (entry, "latency", warning.m_latency);
        warnings.add (entry);
    }

    auto json = makeObject();
    set (json, "sampleRate", info.m_sampleRate);
    set (json, "deviceInput", info.m_deviceInput);
    set (json, "deviceOutput", info.m_deviceOutput);
    set (json, "playlistLoaded", info.m_playlistLoaded);
    set (json, "masterChains", ints (info.m_masterChains));
    set (json, "liveBypassesMaster", bypasses);
    set (json, "recordedReadAhead", info.m_recordedReadAhead);
    set (json, "masterAlignment", info.m_masterAlignment);
    set (json, "totalSamples", busTotals);
    set (json, "totalMs", busTotalsMs);
    set (json, "liveInputs", inputs);
    set (json, "warningThreshold", info.m_warningThreshold);
    set (json, "warnings", warnings);
    return json;
}

juce::var MBoxServer::toJson (const MBoxLoopbackResult& result)
{
    // The measured figures are null when the measurement failed
    const auto measured = [&] (const juce::var& value) { return result.m_ok ? value : juce::var(); };

    auto json = makeObject();
    set (json, "ok", result.m_ok);
    set (json, "message", juce::String (result.m_message));
    set (json, "output", result.m_outputChannel);
    set (json, "input", result.m_inputChannel);
    set (json, "sampleRate", result.m_sampleRate);
    set (json, "bufferSize", result.m_bufferSize);
    set (json, "measuredSamples", measured (result.m_measuredSamples));
    set (json, "measuredMs", measured (rounded (result.m_measuredMs, 0.01)));
    set (json, "reportedSamples", result.m_reportedSamples);
    set (json, "reportedMs", rounded (result.m_reportedMs, 0.01));
    set (json, "differenceSamples", measured (result.m_differenceSamples));
    set (json, "differenceMs", measured (rounded (result.m_differenceMs, 0.01)));
    set (json, "peakToNoiseDb", rounded (result.m_peakToNoiseDb, 0.1));
    set (json, "repetitionsAgreeing", result.m_repetitionsAgreeing);
    set (json, "repetitions", result.m_repetitions);
    return json;
}

//==============================================================================
// Maps each method onto the MBoxCoreAudio public API. API failures become "rejected"
// errors carrying the API's message.
//==============================================================================
namespace
{
    //==========================================================================
    // Analysis methods
    //==========================================================================
    template <typename Enum>
    bool getEnum (const juce::var& params, const char* name, Enum& value)
    {
        return params[name].isString() && fromString (params[name].toString().toStdString(), value);
    }

    bool getInt64 (const juce::var& params, const char* name, std::int64_t& value)
    {
        const auto& item = params[name];

        if (! (item.isInt() || item.isInt64() || (item.isDouble() && std::floor ((double) item) == (double) item)))
            return false;

        value = (std::int64_t) (juce::int64) item;
        return true;
    }

    std::vector<MBoxMeasurementType> getMeasurementTypes (const juce::var& params)
    {
        std::vector<MBoxMeasurementType> types;

        if (const auto* list = params["measurementTypes"].getArray())
            for (const auto& item : *list)
                if (MBoxMeasurementType type; fromString (item.toString().toStdString(), type))
                    types.push_back (type);

        return types;
    }

    // A page of a list: items [offset, offset + limit), with the total and the next offset
    template <typename T, typename Convert>
    juce::var page (const std::vector<T>& items, const juce::var& params, const char* name, int defaultLimit, Convert&& convert)
    {
        int offset = 0, limit = defaultLimit;
        getInt (params, "offset", offset);
        getInt (params, "limit", limit);
        offset = juce::jmax (0, offset);
        limit = juce::jlimit (1, 1000, limit);

        juce::Array<juce::var> list;

        for (int i = offset; i < (int) items.size() && i < offset + limit; ++i)
            list.add (convert (items[(size_t) i]));

        auto result = makeObject();
        set (result, name, list);
        set (result, "total", (int) items.size());
        set (result, "nextOffset", offset + limit < (int) items.size() ? juce::var (offset + limit) : juce::var());
        return result;
    }

    juce::var profileSummary (const MBoxAnalysisProfile& profile)
    {
        auto json = MBoxAnalysisJson::toJson (profile);
        json.getDynamicObject()->removeProperty ("algorithms");
        return json;
    }

    std::optional<Outcome> dispatchAnalysis (MBoxCoreAudio& core, const juce::String& method, const juce::var& params)
    {
        namespace M = MBoxComAPI::Method;

        auto badParameters = [&] (const juce::String& expected)
        {
            return Outcome::error (MBoxComAPI::badParameters, method + " needs " + expected);
        };

        auto withSong = [&] (const std::function<Outcome (const std::string&, const std::string&)>& handle)
        {
            std::string playlist, song;

            if (! getString (params, "playlist", playlist) || ! getString (params, "song", song))
                return badParameters ("playlist and song");

            return handle (playlist, song);
        };

        if (method == M::getAnalysisProfiles)
        {
            MBoxInstrumentType instrument {};
            MBoxAnalysisPoint point {};
            const auto filtered = getEnum (params, "instrumentType", instrument) && getEnum (params, "analysisPoint", point);
            const auto profiles = filtered ? core.getApplicableAnalysisProfiles (instrument, point) : core.getAnalysisProfiles();
            bool withAlgorithms = false;
            getBool (params, "withAlgorithms", withAlgorithms);

            return Outcome::ok (page (profiles, params, "profiles", 50, [&] (const MBoxAnalysisProfile& p)
            {
                return withAlgorithms ? MBoxAnalysisJson::toJson (p) : profileSummary (p);
            }));
        }

        if (method == M::getAnalysisProfile)
        {
            std::int64_t id = 0;
            int version = 0;

            if (! getInt64 (params, "profileId", id))
                return badParameters ("profileId");

            getInt (params, "version", version);
            const auto profile = core.getAnalysisProfile (id, version);

            if (! profile.has_value())
                return Outcome::error (MBoxComAPI::rejected, "No analysis profile " + juce::String (id));

            auto result = makeObject();
            set (result, "profile", MBoxAnalysisJson::toJson (*profile));
            return Outcome::ok (result);
        }

        if (method == M::getApplicableAnalysisProfiles)
        {
            MBoxInstrumentType instrument {};
            MBoxAnalysisPoint point {};

            if (! getEnum (params, "instrumentType", instrument) || ! getEnum (params, "analysisPoint", point))
                return badParameters ("instrumentType and analysisPoint");

            juce::Array<juce::var> list;

            for (const auto& profile : core.getApplicableAnalysisProfiles (instrument, point))
                list.add (profileSummary (profile));

            auto result = makeObject();
            set (result, "profiles", list);
            return Outcome::ok (result);
        }

        if (method == M::createAnalysisProfile || method == M::updateAnalysisProfile)
        {
            MBoxAnalysisProfile profile;

            if (const auto parsed = MBoxAnalysisJson::fromJson (params["profile"], profile); parsed.failed())
                return Outcome::error (MBoxComAPI::badParameters, parsed.getErrorMessage());

            MBoxResult outcome;

            if (method == M::updateAnalysisProfile)
            {
                if (! getInt64 (params, "profileId", profile.m_profileId))
                    return badParameters ("profileId");

                outcome = core.updateAnalysisProfile (profile);
            }
            else
            {
                outcome = core.createAnalysisProfile (profile);
            }

            if (! outcome.wasOk())
                return Outcome::from (outcome);

            auto result = makeObject();
            set (result, "profile", MBoxAnalysisJson::toJson (profile));
            return Outcome::ok (result);
        }

        if (method == M::getAnalysisConfiguration)
        {
            return withSong ([&] (const auto& playlist, const auto& song)
            {
                if (core.getSongInstance (playlist, song) == nullptr)
                    return Outcome::error (MBoxComAPI::rejected, "No song " + juce::String (song) + " in playlist " + juce::String (playlist));

                auto result = makeObject();
                set (result, "configuration", MBoxAnalysisJson::toJson (core.getAnalysisConfiguration (playlist, song)));
                return Outcome::ok (result);
            });
        }

        if (method == M::setAnalysisConfiguration)
        {
            MBoxAnalysisConfiguration configuration;

            if (const auto parsed = MBoxAnalysisJson::fromJson (params["configuration"], configuration); parsed.failed())
                return Outcome::error (MBoxComAPI::badParameters, parsed.getErrorMessage());

            if (const auto outcome = core.setAnalysisConfiguration (configuration); ! outcome.wasOk())
                return Outcome::from (outcome);

            auto result = makeObject();
            set (result, "configuration", MBoxAnalysisJson::toJson (core.getAnalysisConfiguration (configuration.m_playlistName,
                                                                                                    configuration.m_songName)));
            return Outcome::ok (result);
        }

        if (method == M::setAnalysisRange)
        {
            return withSong ([&] (const auto& playlist, const auto& song)
            {
                std::string start, end;

                if (! getString (params, "start", start) || ! getString (params, "end", end))
                    return badParameters ("start and end");

                return Outcome::from (core.setAnalysisRange (playlist, song, start, end));
            });
        }

        if (method == M::getAnalysisTaps)
        {
            return withSong ([&] (const auto& playlist, const auto& song)
            {
                juce::Array<juce::var> taps;

                for (const auto& tap : core.getAvailableAnalysisTaps (playlist, song))
                    taps.add (MBoxAnalysisJson::toJson (tap));

                auto result = makeObject();
                set (result, "taps", taps);
                return Outcome::ok (result);
            });
        }

        if (method == M::setAnalysisTapProfile || method == M::enableAnalysisTap)
        {
            return withSong ([&] (const auto& playlist, const auto& song)
            {
                std::int64_t tapId = 0;

                if (! getInt64 (params, "tapId", tapId))
                    return badParameters ("tapId");

                if (method == M::enableAnalysisTap)
                {
                    bool enabled = true;
                    return getBool (params, "enabled", enabled) ? Outcome::from (core.setAnalysisTapEnabled (playlist, song, tapId, enabled))
                                                                : badParameters ("enabled");
                }

                MBoxInstrumentType instrument {};
                std::int64_t profileId = 0;
                int version = 0;

                if (! getEnum (params, "instrumentType", instrument))
                    return badParameters ("instrumentType");

                getInt64 (params, "profileId", profileId);
                getInt (params, "profileVersion", version);
                return Outcome::from (core.setAnalysisTapProfile (playlist, song, tapId, instrument, profileId, version));
            });
        }

        if (method == M::enableAnalysis)
        {
            bool enabled = true;
            return getBool (params, "enabled", enabled) ? Outcome::from (core.setAnalysisEnabled (enabled)) : badParameters ("enabled");
        }

        if (method == M::startAnalysis)   return Outcome::from (core.startAnalysis());
        if (method == M::cancelAnalysis)  return Outcome::from (core.cancelAnalysis());

        if (method == M::getAnalysisState || method == M::getAnalysisProgress)
            return Outcome::ok (MBoxAnalysisJson::toJson (core.getAnalysisProgress()));

        if (method == M::getAnalysisSessions)
        {
            return withSong ([&] (const auto& playlist, const auto& song)
            {
                return Outcome::ok (page (core.getAnalysisSessions (playlist, song), params, "sessions", 50,
                                          [] (const auto& session) { return MBoxAnalysisJson::toJson (session); }));
            });
        }

        if (method == M::getAnalysisSession || method == M::getCrossTrackResults || method == M::deleteAnalysisSession
            || method == M::getAnalysisResults)
        {
            std::int64_t sessionId = 0;

            if (! getInt64 (params, "sessionId", sessionId))
                return badParameters ("sessionId");

            if (method == M::deleteAnalysisSession)
                return Outcome::from (core.deleteAnalysisSession (sessionId));

            auto result = makeObject();

            if (method == M::getAnalysisSession)
            {
                const auto session = core.getAnalysisSession (sessionId);

                if (! session.has_value())
                    return Outcome::error (MBoxComAPI::rejected, "No analysis session " + juce::String (sessionId));

                set (result, "session", MBoxAnalysisJson::toJson (*session));
                return Outcome::ok (result);
            }

            juce::Array<juce::var> list;

            if (method == M::getCrossTrackResults)
            {
                for (const auto& x : core.getCrossTrackResults (sessionId))
                    list.add (MBoxAnalysisJson::toJson (x));
            }
            else
            {
                MBoxAnalysisResultFilter filter;
                int number = 0;
                MBoxAnalysisPoint point {};
                MBoxAnalysisSourceType sourceType {};

                if (getInt (params, "trackId", number))   filter.m_trackId = number;
                if (getInt (params, "bus", number))       filter.m_bus = number;
                if (getEnum (params, "analysisPoint", point))     filter.m_analysisPoint = point;
                if (getEnum (params, "sourceType", sourceType))   filter.m_sourceType = sourceType;
                filter.m_measurementTypes = getMeasurementTypes (params);
                getBool (params, "includeFrequencyBands", filter.m_includeFrequencyBands);
                filter.m_includeSpectra = true;   // their metadata and ids; bins by getAnalysisSpectrum

                // The summaries' measurements only on request: a session's results can be
                // larger than one message (getAnalysisSummary reads one result)
                bool includeSummary = false;
                getBool (params, "includeSummary", includeSummary);

                for (const auto& r : core.getAnalysisResults (sessionId, filter))
                {
                    auto json = MBoxAnalysisJson::toJson (r);

                    if (! includeSummary)
                        for (const auto* name : { "measurements", "frequencyBands", "spectra" })
                            json["summary"].getDynamicObject()->removeProperty (name);

                    list.add (json);
                }
            }

            set (result, "results", list);
            return Outcome::ok (result);
        }

        if (method == M::getAnalysisSummary)
        {
            std::int64_t resultId = 0;

            if (! getInt64 (params, "resultId", resultId))
                return badParameters ("resultId");

            MBoxAnalysisResultFilter filter;
            filter.m_measurementTypes = getMeasurementTypes (params);
            filter.m_includeSpectra = true;
            getBool (params, "includeFrequencyBands", filter.m_includeFrequencyBands);
            const auto r = core.getAnalysisResult (resultId, filter);

            if (! r.has_value())
                return Outcome::error (MBoxComAPI::rejected, "No analysis result " + juce::String (resultId));

            auto result = makeObject();
            set (result, "result", MBoxAnalysisJson::toJson (*r));
            return Outcome::ok (result);
        }

        if (method == M::getAnalysisFrames)
        {
            std::int64_t resultId = 0;

            if (! getInt64 (params, "resultId", resultId))
                return badParameters ("resultId");

            MBoxAnalysisFrameQuery query;
            MBoxAnalysisAggregationMode mode {};
            std::int64_t sample = 0;

            if (getEnum (params, "aggregationMode", mode))  query.m_aggregationMode = mode;
            if (getInt64 (params, "fromSample", sample))    query.m_fromSample = sample;
            if (getInt64 (params, "toSample", sample))      query.m_toSample = sample;
            query.m_measurementTypes = getMeasurementTypes (params);
            getBool (params, "includeFrequencyBands", query.m_includeFrequencyBands);
            query.m_limit = 50;
            getInt (params, "offset", query.m_offset);
            getInt (params, "limit", query.m_limit);
            query.m_offset = juce::jmax (0, query.m_offset);
            query.m_limit = juce::jlimit (1, 1000, query.m_limit);

            int total = 0;
            juce::Array<juce::var> frames;

            for (const auto& frame : core.getAnalysisFrames (resultId, query, &total))
                frames.add (MBoxAnalysisJson::toJson (frame));

            auto result = makeObject();
            set (result, "frames", frames);
            set (result, "total", total);
            set (result, "nextOffset", query.m_offset + query.m_limit < total ? juce::var (query.m_offset + query.m_limit) : juce::var());
            return Outcome::ok (result);
        }

        if (method == M::getAnalysisSpectrum)
        {
            std::int64_t spectrumId = 0;

            if (! getInt64 (params, "spectrumId", spectrumId))
                return badParameters ("spectrumId");

            const auto spectrum = core.getAnalysisSpectrum (spectrumId);

            if (! spectrum.has_value())
                return Outcome::error (MBoxComAPI::rejected, "No spectrum " + juce::String (spectrumId));

            auto result = makeObject();
            set (result, "spectrum", MBoxAnalysisJson::toJson (*spectrum, true));
            return Outcome::ok (result);
        }

        return std::nullopt;
    }

    Outcome dispatch (MBoxCoreAudio& core, const juce::String& method, const juce::var& params)
    {
        namespace M = MBoxComAPI::Method;

        auto badParameters = [&] (const juce::String& expected)
        {
            return Outcome::error (MBoxComAPI::badParameters, method + " needs " + expected);
        };

        if (method == M::ping)
            return Outcome::ok();

        if (method == M::getState)
        {
            const auto info = core.getTransportInfo();
            auto result = makeObject();
            set (result, "state", juce::String (info.m_state));
            set (result, "playlist", juce::String (info.m_playlist));
            set (result, "song", juce::String (info.m_song));
            set (result, "position", juce::String (info.m_position));
            set (result, "bpm", info.m_bpm);
            set (result, "numerator", info.m_numerator);
            set (result, "denominator", info.m_denominator);
            set (result, "loading", info.m_loading);
            set (result, "loadingProgress", info.m_loadingProgress);
            return Outcome::ok (result);
        }

        if (method == M::getPlaylists || method == M::getPlaylistNames)
        {
            auto result = makeObject();
            set (result, "playlists", namesToJson (core.getPlaylistNames()));
            return Outcome::ok (result);
        }

        if (method == M::getSongs)
        {
            std::string playlist;

            if (! getString (params, "playlist", playlist))
                return badParameters ("playlist");

            auto result = makeObject();
            set (result, "songs", namesToJson (core.getSongNames (playlist)));
            return Outcome::ok (result);
        }

        if (method == M::selectSong)
        {
            std::string playlist, song;

            if (! getString (params, "playlist", playlist) || ! getString (params, "song", song))
                return badParameters ("playlist and song");

            return Outcome::from (core.selectSong (playlist, song));
        }

        if (method == M::renamePlaylist)
        {
            std::string playlist, newName;

            if (! getString (params, "playlist", playlist) || ! getString (params, "newName", newName))
                return badParameters ("playlist and newName");

            return Outcome::from (core.renamePlaylist (playlist, newName));
        }

        if (method == M::renameSong)
        {
            std::string playlist, song, newName;

            if (! getString (params, "playlist", playlist) || ! getString (params, "song", song)
                || ! getString (params, "newName", newName))
                return badParameters ("playlist, song and newName");

            return Outcome::from (core.renameSong (playlist, song, newName));
        }

        if (method == M::playFrom)
        {
            std::string position;

            if (! getString (params, "position", position))
                return badParameters ("position");

            return Outcome::from (core.playFrom (position));
        }

        if (method == M::setMetronomeInMix)
        {
            int bus = 0;
            bool on = true;

            if (! getInt (params, "bus", bus) || ! getBool (params, "on", on))
                return badParameters ("bus and on");

            return Outcome::from (core.setMetronomeInMix (bus, on));
        }

        if (method == M::setTunerOn || method == M::setTunerOff || method == M::selectTunerInput)
        {
            auto outcome = Outcome::ok();

            if (method == M::selectTunerInput)
            {
                int input = 0;

                if (! getInt (params, "input", input))
                    return badParameters ("input");

                outcome = Outcome::from (core.selectTunerInput (input));
            }
            else
            {
                outcome = Outcome::from (method == M::setTunerOn ? core.setTunerOn() : core.setTunerOff());
            }

            if (outcome.m_code == 0)
            {
                set (outcome.m_result, "on", core.isTunerOn());
                set (outcome.m_result, "input", core.getTunerInput());
            }

            return outcome;
        }

        if (method == M::getPerformance)
            return Outcome::ok (MBoxServer::toJson (core.getPerformance()));

        if (method == M::resetPerformance)
        {
            if (const auto outcome = core.resetPerformance(); ! outcome.wasOk())
                return Outcome::from (outcome);

            return Outcome::ok (MBoxServer::toJson (core.getPerformance()));
        }

        if (method == M::getLatency)
            return Outcome::ok (MBoxServer::toJson (core.getLatency()));

        if (method == M::setLiveLatencyWarning)
        {
            int samples = 0;

            if (! getInt (params, "samples", samples))
                return badParameters ("samples");

            return Outcome::from (core.setLiveLatencyWarning (samples));
        }

        if (method == M::setLiveBypassesMaster)
        {
            int bus = 0;
            bool on = false;

            if (! getInt (params, "bus", bus) || ! getBool (params, "on", on))
                return badParameters ("bus and on");

            return Outcome::from (core.setLiveBypassesMaster (bus, on));
        }

        if (method == M::setTrackAlignmentGroup)
        {
            int track = 0, group = 0;

            if (! getInt (params, "track", track) || ! getInt (params, "group", group))
                return badParameters ("track and group");

            return Outcome::from (core.setTrackAlignmentGroup (track, group));
        }

        if (method == M::measureLoopbackLatency)
        {
            int output = 0, input = 0;

            if (! getInt (params, "output", output) || ! getInt (params, "input", input))
                return badParameters ("output and input");

            return Outcome::from (core.measureLoopbackLatency (output, input));
        }

        if (method == M::play)   return Outcome::from (core.play());
        if (method == M::pause)  return Outcome::from (core.pause());
        if (method == M::stop)   return Outcome::from (core.stop());

        if (method == M::getMix)
        {
            int bus = 0;

            if (! getInt (params, "bus", bus))
                return badParameters ("bus");

            juce::var tracks;
            juce::JSON::parse (juce::String (core.getMixJson (bus)), tracks);
            auto result = makeObject();
            set (result, "tracks", tracks);
            return Outcome::ok (result);
        }

        if (method == M::setTrackVolume || method == M::setTrackBalance || method == M::setTrackMute || method == M::setTrackSolo)
        {
            int bus = 0, track = 0;

            if (! getInt (params, "bus", bus) || ! getInt (params, "track", track))
                return badParameters ("bus and track");

            double number = 0.0;
            bool flag = false;

            if (method == M::setTrackVolume)
                return getDouble (params, "volume", number) ? Outcome::from (core.setTrackVolume (bus, track, number)) : badParameters ("volume");

            if (method == M::setTrackBalance)
                return getDouble (params, "balance", number) ? Outcome::from (core.setTrackBalance (bus, track, number)) : badParameters ("balance");

            if (method == M::setTrackMute)
                return getBool (params, "mute", flag) ? Outcome::from (core.setTrackMute (bus, track, flag)) : badParameters ("mute");

            return getBool (params, "solo", flag) ? Outcome::from (core.setTrackSolo (bus, track, flag)) : badParameters ("solo");
        }

        if (method == M::setTrackInstrument)
        {
            int track = 0;
            std::string name;
            MBoxInstrumentType instrument {};

            if (! getInt (params, "track", track) || ! getString (params, "instrument", name) || ! fromString (name, instrument))
                return badParameters ("track and instrument");

            return Outcome::from (core.setTrackInstrument (track, instrument));
        }

        if (method == M::setTrackMonitor)
        {
            int track = 0;
            bool on = false;

            if (! getInt (params, "track", track) || ! getBool (params, "on", on))
                return badParameters ("track and on");

            return Outcome::from (core.setTrackMonitor (track, on));
        }

        if (method == M::setTrackInput || method == M::setTrackDIOutput)
        {
            const auto input = method == M::setTrackInput;
            int track = 0, channel = 0;

            if (! getInt (params, "track", track) || ! getInt (params, input ? "input" : "output", channel))
                return badParameters (input ? "track and input" : "track and output");

            return Outcome::from (input ? core.setTrackInput (track, channel) : core.setTrackDIOutput (track, channel));
        }

        if (method == M::setBusVolume || method == M::setBusBalance || method == M::setMetronomeVolume)
        {
            int bus = 0;
            double number = 0.0;

            if (! getInt (params, "bus", bus))
                return badParameters ("bus");

            if (method == M::setBusBalance)
                return getDouble (params, "balance", number) ? Outcome::from (core.setBusBalance (bus, number)) : badParameters ("balance");

            if (! getDouble (params, "volume", number))
                return badParameters ("volume");

            return Outcome::from (method == M::setBusVolume ? core.setBusVolume (bus, number)
                                                                   : core.setMetronomeVolume (bus, number));
        }

        if (method == M::setMetronomeState)
        {
            std::string state;

            if (! getString (params, "state", state))
                return badParameters ("state");

            return Outcome::from (core.setMetronomeState (state));
        }

        if (method == M::getAvailableEffects)
        {
            juce::Array<juce::var> effects;

            for (const auto& effect : core.getAvailableEffects())
            {
                auto entry = makeObject();
                set (entry, "name", juce::String (effect.m_name));
                set (entry, "manufacturer", juce::String (effect.m_manufacturer));
                set (entry, "format", juce::String (effect.m_format));
                set (entry, "category", juce::String (effect.m_category));
                set (entry, "identifier", juce::String (effect.m_identifier));
                set (entry, "uniqueId", effect.m_uniqueId);
                set (entry, "numInputs", effect.m_numInputs);
                set (entry, "numOutputs", effect.m_numOutputs);
                effects.add (entry);
            }

            auto result = makeObject();
            set (result, "effects", effects);
            return Outcome::ok (result);
        }

        if (method == M::getEffects || method == M::getEffectParameters || method == M::setEffectParameter || method == M::setEffectBypass
            || method == M::setEffectParameters || method == M::addEffect || method == M::removeEffect || method == M::moveEffect
            || method == M::getEffectPresets || method == M::loadEffectPreset)
        {
            MBoxEffectTarget target;

            if (! getTarget (params, target))
                return badParameters ("target");

            if (method == M::getEffects)
            {
                juce::Array<juce::var> effects;

                for (const auto& effect : core.getEffects (target))
                {
                    auto entry = makeObject();
                    set (entry, "instanceId", juce::String (effect.m_instanceId));
                    set (entry, "name", juce::String (effect.m_name));
                    set (entry, "manufacturer", juce::String (effect.m_manufacturer));
                    set (entry, "format", juce::String (effect.m_format));
                    set (entry, "category", juce::String (effect.m_category));
                    set (entry, "position", effect.m_position);
                    set (entry, "bypassed", effect.m_bypassed);
                    set (entry, "latency", effect.m_latencySamples);
                    effects.add (entry);
                }

                const auto chain = core.getEffectChainLatency (target);
                auto result = makeObject();
                set (result, "effects", effects);
                set (result, "running", chain.m_running);
                set (result, "chainLatency", chain.m_running ? juce::var (chain.m_latencySamples) : juce::var());
                set (result, "chainPadding", chain.m_padding);
                set (result, "latencyWarning", chain.m_warning);
                return Outcome::ok (result);
            }

            if (method == M::addEffect)
            {
                const auto& pluginJson = params["plugin"];
                MBoxAvailableEffect plugin;
                int position = -1;

                if (! getString (pluginJson, "name", plugin.m_name) || ! getString (pluginJson, "manufacturer", plugin.m_manufacturer)
                    || ! getString (pluginJson, "format", plugin.m_format))
                    return badParameters ("plugin: {name, manufacturer, format}");

                getInt (pluginJson, "uniqueId", plugin.m_uniqueId);
                getInt (params, "position", position);
                std::string instanceId;
                auto outcome = Outcome::from (core.addEffect (target, plugin, position, &instanceId));

                if (outcome.m_code == 0)
                    set (outcome.m_result, "instanceId", juce::String (instanceId));

                return outcome;
            }

            // "effect": a 0-based index, or an instance id
            int effect = -1;

            if (params["effect"].isString())
                effect = core.findEffect (target, params["effect"].toString().toStdString());
            else if (! getInt (params, "effect", effect))
                return badParameters ("effect (an index or an instanceId)");

            if (effect < 0)
                return Outcome::error (MBoxComAPI::rejected, "No effect " + params["effect"].toString() + " there");

            if (method == M::getEffectParameters)
            {
                juce::Array<juce::var> parameters;

                for (const auto& parameter : core.getEffectParameters (target, effect))
                {
                    auto entry = makeObject();
                    set (entry, "id", juce::String (parameter.m_id));
                    set (entry, "name", juce::String (parameter.m_name));
                    set (entry, "value", parameter.m_value);
                    set (entry, "text", juce::String (parameter.m_text));
                    set (entry, "label", juce::String (parameter.m_label));
                    set (entry, "default", parameter.m_defaultValue);
                    set (entry, "numSteps", parameter.m_numSteps);
                    set (entry, "discrete", parameter.m_discrete);
                    set (entry, "boolean", parameter.m_boolean);
                    set (entry, "automatable", parameter.m_automatable);
                    set (entry, "valueStrings", namesToJson (parameter.m_valueStrings));
                    set (entry, "physicalValue", MBoxAnalysisJson::number (parameter.m_physicalValue));
                    set (entry, "physicalUnit", parameter.m_physicalValue.has_value() ? juce::var (juce::String (parameter.m_physicalUnit)) : juce::var());
                    parameters.add (entry);
                }

                auto result = makeObject();
                set (result, "parameters", parameters);
                return Outcome::ok (result);
            }

            if (method == M::setEffectBypass)
            {
                bool bypassed = false;
                return getBool (params, "bypassed", bypassed) ? Outcome::from (core.setEffectBypass (target, effect, bypassed))
                                                              : badParameters ("bypassed");
            }

            if (method == M::setEffectParameters)
            {
                std::vector<std::pair<std::string, float>> values;
                const auto* list = params["values"].getArray();

                if (list == nullptr)
                    return badParameters ("values: [{parameterId, value}]");

                for (const auto& item : *list)
                {
                    std::string id;
                    double value = 0.0;

                    if (! getString (item, "parameterId", id) || ! getDouble (item, "value", value))
                        return badParameters ("values: [{parameterId, value}]");

                    values.emplace_back (id, (float) value);
                }

                return Outcome::from (core.setEffectParameters (target, effect, values));
            }

            if (method == M::removeEffect)
                return Outcome::from (core.removeEffect (target, effect));

            if (method == M::moveEffect)
            {
                int position = 0;
                return getInt (params, "position", position) ? Outcome::from (core.moveEffect (target, effect, position))
                                                             : badParameters ("position");
            }

            if (method == M::getEffectPresets)
            {
                juce::Array<juce::var> presets;

                for (const auto& preset : core.getEffectPresets (target, effect))
                {
                    auto entry = makeObject();
                    set (entry, "index", preset.m_index);
                    set (entry, "name", juce::String (preset.m_name));
                    presets.add (entry);
                }

                auto result = makeObject();
                set (result, "presets", presets);
                return Outcome::ok (result);
            }

            if (method == M::loadEffectPreset)
            {
                int preset = 0;
                return getInt (params, "preset", preset) ? Outcome::from (core.loadEffectPreset (target, effect, preset))
                                                         : badParameters ("preset");
            }

            std::string parameterId;
            double value = 0.0;

            if (! getString (params, "parameterId", parameterId) || ! getDouble (params, "value", value))
                return badParameters ("parameterId and value");

            return Outcome::from (core.setEffectParameter (target, effect, parameterId, (float) value));
        }

        if (auto outcome = dispatchAnalysis (core, method, params))
            return *outcome;

        return Outcome::error (MBoxComAPI::unknownMethod, "Unknown method " + method);
    }
}

//==============================================================================
// Requests
//==============================================================================
juce::String MBoxServer::handleRequestLine (const juce::String& line, bool& helloDone)
{
    Session session;
    session.m_helloDone = helloDone;
    const auto response = handleRequestLine (line, session);
    helloDone = session.m_helloDone;
    return response;
}

juce::String MBoxServer::handleRequestLine (const juce::String& line, Session& session)
{
    auto& helloDone = session.m_helloDone;
    juce::var request;
    auto response = makeObject();

    auto sendError = [&] (int code, const juce::String& message)
    {
        auto error = makeObject();
        set (error, "code", code);
        set (error, "message", message);
        set (response, "error", error);
        return toCompactJson (response);
    };

    if (line.length() > MBoxComAPI::maxMessageBytes || juce::JSON::parse (line, request).failed() || ! request.isObject())
    {
        set (response, "id", {});
        return sendError (MBoxComAPI::parseError, "Expected one JSON object per line");
    }

    set (response, "id", request["id"]);
    const auto method = request["method"].toString();
    const auto params = request["params"];

    if (method.isEmpty())
        return sendError (MBoxComAPI::parseError, "Missing method");

    if (method == MBoxComAPI::Method::hello)
    {
        // With a secret, nothing else is answered until the client has shown it. A wrong one
        // closes the connection, so each guess costs a new connection.
        if (m_secret.isNotEmpty() && ! (params["secret"].isString() && secretsMatch (params["secret"].toString(), m_secret)))
        {
            juce::Logger::writeToLog ("MBoxServer: client " + juce::String (session.m_clientId) + " sent "
                                      + (params["secret"].isString() ? "a wrong secret" : "no secret") + " in hello: closing");
            helloDone = false;
            session.m_closeRequested = true;
            return sendError (MBoxComAPI::unauthorized, "Wrong or missing secret");
        }

        int version = 0;

        if (! getInt (params, "protocolVersion", version))
            return sendError (MBoxComAPI::badParameters, "hello needs protocolVersion");

        if (version != MBoxComAPI::protocolVersion)
            return sendError (MBoxComAPI::unsupportedVersion,
                              "Protocol version " + juce::String (version) + " is not supported (expected "
                                  + juce::String (MBoxComAPI::protocolVersion) + ")");

        helloDone = true;
        juce::Array<juce::var> accepted;

        if (const auto* features = params["features"].getArray())
        {
            for (const auto& feature : *features)
            {
                if (feature.toString() == MBoxComAPI::Feature::analysis)
                {
                    session.m_analysisEvents = true;
                    accepted.add (feature);
                }
            }
        }

        auto result = makeObject();
        set (result, "protocolVersion", MBoxComAPI::protocolVersion);
        set (result, "server", "MBox " MBOX_VERSION_STRING);
        set (result, "features", accepted);
        set (response, "result", result);
        return toCompactJson (response);
    }

    // ping is free before hello, unless a secret is needed
    if (! helloDone && (method != MBoxComAPI::Method::ping || m_secret.isNotEmpty()))
        return sendError (MBoxComAPI::helloRequired, "Send hello first");

    const auto outcome = dispatch (m_core, method, params);

    if (outcome.m_code != 0)
        return sendError (outcome.m_code, outcome.m_message);

    set (response, "result", outcome.m_result);
    const auto text = toCompactJson (response);

    // Never more than a client can take in one line
    if ((int) text.getNumBytesAsUTF8() > MBoxComAPI::maxMessageBytes)
        return response.getDynamicObject()->removeProperty ("result"), sendError (MBoxComAPI::responseTooLarge,
                          "Response too large (" + juce::String ((int) text.getNumBytesAsUTF8())
                              + " bytes): ask for less with offset/limit or measurementTypes");

    return text;
}

