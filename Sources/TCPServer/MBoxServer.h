#pragma once

#include "MBoxComAPI.h"
#include "../MBoxCoreAudio.h"

#include <juce_events/juce_events.h>

#include <optional>

//==============================================================================
// The TCP server for the ESP32 controller and other clients (see MBoxComAPI.h for the
// protocol).
//
// Threads:
// - The acceptor thread accepts connections.
// - One reader thread per client reads its lines and passes each to the message thread, where
//   it's handled with the MBoxCoreAudio public API.
// - The message thread never touches a socket: responses and events are only appended to the
//   client's bounded outbound queue (see Client::enqueue), which preserves their order.
// - One writer thread, shared by every client, drains the queues with non-blocking writes (so a
//   client that stops reading never holds up the others), disconnects the clients that stop
//   reading or whose queue overflows, and destroys dead clients, so joining their reader
//   thread never stalls the message thread.
// The audio thread is never involved.
//==============================================================================
class MBoxServer
{
public:
    explicit MBoxServer (MBoxCoreAudio& core);
    ~MBoxServer();

    // Message thread. Starts listening (stopping first if already started). Port 0 picks a free
    // port (see getPort()).
    // The interface comes from setBindAddress(), or else the environment variable
    // ONE_BOX_DATA_TCP_BIND; empty (the default) listens on every interface. The shared secret
    // comes from setSecret(), or else ONE_BOX_DATA_TCP_SECRET; empty (the default) asks for
    // none. Fails if the address is not an IPv4 address of this machine or the port is taken.
    juce::Result start (int port);

    // Message thread. Disconnects every client. When it returns, no server thread is running.
    void stop();

    int getPort() const noexcept  { return m_port; }

    // The connected clients, including those disconnected but not yet cleaned up (which takes
    // a few milliseconds)
    int getNumClients() const;

    // Message thread, before start(). Overrides the environment variable: an IPv4 address
    // ("127.0.0.1" or "localhost" for this machine only), or empty for every interface.
    void setBindAddress (const juce::String& address)  { m_bindAddressOverride = address; }

    // Message thread. Overrides the environment variable (also takes effect without a
    // restart, for the next hellos). Empty: no secret is needed.
    void setSecret (const juce::String& secret)        { m_secretOverride = secret; m_secret = secret; }

    // Message thread. Sends an event to every client that has said hello. Never blocks on the
    // network: the line is queued for the writer thread. Frequent state events (transport,
    // tuner, analysisProgress, performance, latency) still queued replace their previous unsent copy.
    void broadcast (const MBoxEvent& event);

    // The protocol's JSON for the getPerformance result and performance event, and for the
    // loopbackResult event (see MBoxComAPI.h). Any thread.
    static juce::var toJson (const MBoxPerformanceInfo& info);
    static juce::var toJson (const MBoxLoopbackResult& result);
    // The getLatency result and latency event (see MBoxComAPI.h). Any thread.
    static juce::var toJson (const MBoxLatencyInfo& info);

    // A client's session state, updated by "hello"
    struct Session
    {
        bool m_helloDone { false };
        bool m_analysisEvents { false };   // asked for the "analysis" feature
        bool m_closeRequested { false };   // the server closes the connection after the response (wrong secret)
        int m_clientId { 0 };              // for the log, 0 without a connection
    };

    // Message thread. Handles one request line and returns the response line (without the
    // '\n'). Public so the protocol can be tested without sockets.
    juce::String handleRequestLine (const juce::String& line, Session& session);
    juce::String handleRequestLine (const juce::String& line, bool& helloDone);

private:
    class Client;
    class Acceptor;
    class Writer;

    // Writer thread. Moves dead clients out of m_clients, destroys those nothing else holds,
    // and returns true while some are left to destroy.
    bool reapDeadClients();

    MBoxCoreAudio& m_core;
    int m_port { 0 };
    std::optional<juce::String> m_bindAddressOverride;
    std::optional<juce::String> m_secretOverride;
    juce::String m_secret;             // message thread
    juce::WaitableEvent m_writerWake;  // signalled when a queue gets a line or a client dies
    std::unique_ptr<Acceptor> m_acceptor;
    std::unique_ptr<Writer> m_writer;
    mutable juce::CriticalSection m_clientsLock;
    std::vector<std::shared_ptr<Client>> m_clients;
    std::vector<std::shared_ptr<Client>> m_deadClients;  // writer thread (or stop() once it's gone)
    int m_nextClientId { 1 };

    JUCE_DECLARE_WEAK_REFERENCEABLE (MBoxServer)
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxServer)
};
