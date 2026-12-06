#include "MBoxTestUtilities.h"
#include "TCPServer/MBoxServer.h"

//==============================================================================
// The public API end to end (with the null audio device) and the TCP protocol, both through
// handleRequestLine and through a real socket
//==============================================================================
class MBoxServerTests final : public juce::UnitTest
{
public:
    MBoxServerTests() : juce::UnitTest ("MBoxServer", "MBox") {}

    void runTest() override
    {
        MBoxTest::TemporaryDirectory temp;
        MBoxCoreOptions options;
        options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
        options.m_tcpPort = 0;
        options.m_openAudioDevice = false;

        {
            MBoxCoreAudio core (options);

            beginTest ("Only one instance per process");
            {
                expect (core.getInitialisationResult().wasOk(), core.getInitialisationResult().m_message);
                MBoxCoreAudio second (options);
                expect (! second.getInitialisationResult().wasOk());
            }

            testProtocol (core);
            testPlayback (core, temp.m_directory);
            testLatencyProtocol (core);
            testSocket (core);
            testStalledClient (core);
            testOrdering (core);
            testCoalescing (core);
            testTooLong (core);
            testAccess (core);
        }

        beginTest ("Data is saved on destruction and loaded by the next instance");
        {
            MBoxCoreAudio core (options);
            expect (core.getInitialisationResult().wasOk(), core.getInitialisationResult().m_message);
            expect (core.getPlaylistNames() == std::vector<std::string> { "Set" });
            expect (core.getSongNames ("Set") == std::vector<std::string> { "First", "Second" });
        }
    }

private:
    void testProtocol (MBoxCoreAudio& core)
    {
        beginTest ("Protocol: hello first, versions, errors");

        MBoxServer server (core);
        bool hello = false;

        auto request = [&] (const juce::String& line)
        {
            return juce::JSON::parse (server.handleRequestLine (line, hello));
        };

        expectEquals ((int) request ("{\"id\":1,\"method\":\"getPlaylists\"}")["error"]["code"], (int) MBoxComAPI::helloRequired);
        expect (request ("{\"id\":2,\"method\":\"ping\"}").hasProperty ("result"));
        expectEquals ((int) request ("not json")["error"]["code"], (int) MBoxComAPI::parseError);
        expectEquals ((int) request ("{\"id\":3,\"method\":\"hello\",\"params\":{\"protocolVersion\":2}}")["error"]["code"],
                      (int) MBoxComAPI::unsupportedVersion);

        const auto helloResponse = request ("{\"id\":4,\"method\":\"hello\",\"params\":{\"protocolVersion\":1,\"client\":\"test\"}}");
        expectEquals ((int) helloResponse["id"], 4);
        expectEquals ((int) helloResponse["result"]["protocolVersion"], 1);
        expect (hello);

        expectEquals ((int) request ("{\"id\":5,\"method\":\"nope\"}")["error"]["code"], (int) MBoxComAPI::unknownMethod);
        expectEquals ((int) request ("{\"id\":6,\"method\":\"getSongs\",\"params\":{}}")["error"]["code"], (int) MBoxComAPI::badParameters);
        expectEquals ((int) request ("{\"id\":7,\"method\":\"setTrackVolume\",\"params\":{\"bus\":1,\"track\":1,\"volume\":\"loud\"}}")["error"]["code"],
                      (int) MBoxComAPI::badParameters);
        expectEquals ((int) request ("{\"id\":8,\"method\":\"selectSong\",\"params\":{\"playlist\":\"x\",\"song\":\"y\"}}")["error"]["code"],
                      (int) MBoxComAPI::rejected);
        expect (request ("{\"id\":9,\"method\":\"getPlaylists\"}")["result"]["playlists"].isArray());

        beginTest ("Protocol: getPlaylistNames, renamePlaylist, renameSong");

        expect (core.addPlaylist ("RenameMe").wasOk());
        expect (core.addSong ("RenameMe", "OldSong").wasOk());
        expect (core.addPlaylist ("Taken").wasOk());

        auto contains = [] (const juce::var& names, const juce::String& name)
        {
            if (auto* array = names.getArray())
                return array->contains (name);

            return false;
        };

        expect (contains (request ("{\"id\":10,\"method\":\"getPlaylistNames\"}")["result"]["playlists"], "RenameMe"));

        expectEquals ((int) request ("{\"id\":11,\"method\":\"renamePlaylist\",\"params\":{\"playlist\":\"RenameMe\"}}")["error"]["code"],
                      (int) MBoxComAPI::badParameters);
        expectEquals ((int) request ("{\"id\":12,\"method\":\"renamePlaylist\",\"params\":{\"playlist\":\"RenameMe\",\"newName\":\"Taken\"}}")["error"]["code"],
                      (int) MBoxComAPI::rejected);
        expect (request ("{\"id\":13,\"method\":\"renamePlaylist\",\"params\":{\"playlist\":\"RenameMe\",\"newName\":\"Renamed\"}}").hasProperty ("result"));

        const auto names = request ("{\"id\":14,\"method\":\"getPlaylistNames\"}")["result"]["playlists"];
        expect (contains (names, "Renamed"));
        expect (! contains (names, "RenameMe"));

        expectEquals ((int) request ("{\"id\":15,\"method\":\"renameSong\",\"params\":{\"playlist\":\"Renamed\",\"song\":\"OldSong\"}}")["error"]["code"],
                      (int) MBoxComAPI::badParameters);
        expect (request ("{\"id\":16,\"method\":\"renameSong\",\"params\":{\"playlist\":\"Renamed\",\"song\":\"OldSong\",\"newName\":\"NewSong\"}}").hasProperty ("result"));
        expect (contains (request ("{\"id\":17,\"method\":\"getSongs\",\"params\":{\"playlist\":\"Renamed\"}}")["result"]["songs"], "NewSong"));
        expectEquals ((int) request ("{\"id\":18,\"method\":\"renameSong\",\"params\":{\"playlist\":\"Renamed\",\"song\":\"Missing\",\"newName\":\"X\"}}")["error"]["code"],
                      (int) MBoxComAPI::rejected);

        // Leave the data as the following tests expect it
        expect (core.removePlaylist ("Renamed").wasOk());
        expect (core.removePlaylist ("Taken").wasOk());
    }

    void testPlayback (MBoxCoreAudio& core, const juce::File& dataDirectory)
    {
        beginTest ("API: build a playlist, load it, play, mix");

        std::vector<MBoxEvent> events;
        const auto listener = core.addEventListener ([&] (const MBoxEvent& event) { events.push_back (event); });
        auto hasEvent = [&] (const std::string& name, const std::string& fragment = {})
        {
            return std::any_of (events.begin(), events.end(), [&] (const auto& event)
                                { return event.m_name == name && event.m_json.find (fragment) != std::string::npos; });
        };

        expect (core.addPlaylist ("Set").wasOk());
        expect (! core.addPlaylist ("set").wasOk());
        expect (core.addSong ("Set", "First").wasOk());
        expect (core.addSong ("Set", "Second").wasOk());

        const auto wav = dataDirectory.getChildFile ("playlists/Set/songs/First/tracks/media/backing.wav");
        expect (MBoxTest::writeWav (wav, 44100, [] (auto) { return std::pair { 0.1f, 0.1f }; }).wasOk());

        auto* song = core.getSongInstance ("Set", "First");
        int trackId = 0;
        expect (song->addTrack (std::make_unique<MBoxAudioTrack> (0, "Backing"), &trackId).wasOk());
        expect (song->setAudioFile (trackId, wav).wasOk());
        expect (core.songChanged ("Set", "First").wasOk());

        expect (! core.play().wasOk());  // nothing loaded yet
        expect (core.selectSong ("Set", "First").wasOk());
        expect (MBoxTest::waitUntil ([&] { return hasEvent (MBoxComAPI::Event::playlistLoaded, "\"ok\":true"); }));
        expectEquals (juce::String (core.getTransportInfo().m_song), juce::String ("First"));

        expect (core.play().wasOk());
        expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "playing"
                                                  && core.getTransportInfo().m_position != "1.1.1.0"; }));
        expect (MBoxTest::waitUntil ([&] { return hasEvent (MBoxComAPI::Event::transport, "\"state\":\"playing\""); }));

        expect (core.setTrackVolume (2, trackId, -12.0).wasOk());
        expect (hasEvent (MBoxComAPI::Event::mixChanged, "\"volume\":-12"));
        expect (core.getMixJson (2).find ("\"volume\":-12") != std::string::npos);
        expect (! core.setTrackVolume (4, trackId, 0.0).wasOk());
        expect (! core.setMetronomeState ("loud").wasOk());

        expect (core.stop().wasOk());
        expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "stopped"; }));

        // Within the loaded playlist, selecting is immediate
        expect (core.selectSong ("Set", "Second").wasOk());
        expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_song == "Second"; }));

        // Renaming moves the folder and the WAV path with it
        expect (core.renameSong ("Set", "First", "Opener").wasOk());
        expect (core.getSongInstance ("Set", "Opener") != nullptr);
        const auto* audio = dynamic_cast<MBoxAudioTrack*> (core.getSongInstance ("Set", "Opener")->getTrack (trackId));
        expect (audio->getFilename().existsAsFile());
        expect (core.renameSong ("Set", "Opener", "First").wasOk());

        expect (core.save().wasOk());
        expect (dataDirectory.getChildFile ("playlists/Set/songs/First/song.json").existsAsFile());
        core.removeEventListener (listener);
    }

    void testLatencyProtocol (MBoxCoreAudio& core)
    {
        beginTest ("Protocol: getLatency, the latency policy methods and the latency event");

        MBoxServer server (core);
        bool hello = true;
        auto request = [&] (const juce::String& line) { return juce::JSON::parse (server.handleRequestLine (line, hello)); };
        std::vector<MBoxEvent> events;
        const auto listener = core.addEventListener ([&] (const MBoxEvent& event) { events.push_back (event); });
        auto hasEvent = [&] (const std::string& name, const std::string& fragment)
        {
            return std::any_of (events.begin(), events.end(), [&] (const auto& event)
                                { return event.m_name == name && event.m_json.find (fragment) != std::string::npos; });
        };

        // Set is loaded (testPlayback): no live input, no warning
        const auto latency = request ("{\"id\":1,\"method\":\"getLatency\"}")["result"];
        expect ((bool) latency["playlistLoaded"]);
        expect (latency["liveInputs"].isArray() && latency["liveInputs"].size() == 0);
        expect (latency["warnings"].isArray() && latency["warnings"].size() == 0);
        expectEquals (latency["masterChains"].size(), numberOfMixBus);
        expectEquals (latency["totalSamples"].size(), numberOfMixBus);

        expectEquals ((int) request ("{\"id\":2,\"method\":\"setLiveBypassesMaster\",\"params\":{\"bus\":1}}")["error"]["code"],
                      (int) MBoxComAPI::badParameters);
        expectEquals ((int) request ("{\"id\":3,\"method\":\"setTrackAlignmentGroup\",\"params\":{\"track\":1}}")["error"]["code"],
                      (int) MBoxComAPI::badParameters);
        expectEquals ((int) request ("{\"id\":4,\"method\":\"setTrackAlignmentGroup\",\"params\":{\"track\":1,\"group\":1}}")["error"]["code"],
                      (int) MBoxComAPI::rejected);   // no physical track
        expectEquals ((int) request ("{\"id\":5,\"method\":\"setLiveLatencyWarning\",\"params\":{\"samples\":5000}}")["error"]["code"],
                      (int) MBoxComAPI::rejected);

        // A bypass: the mixChanged event, then a latency event with the new figures
        expect (request ("{\"id\":6,\"method\":\"setLiveBypassesMaster\",\"params\":{\"bus\":1,\"on\":true}}").hasProperty ("result"));
        expect (hasEvent (MBoxComAPI::Event::mixChanged, "\"liveBypassesMaster\":true"));
        expect (MBoxTest::waitUntil ([&] { return hasEvent (MBoxComAPI::Event::latency, "\"liveBypassesMaster\":[true,false]"); }, 3000));
        expect ((bool) request ("{\"id\":7,\"method\":\"getLatency\"}")["result"]["liveBypassesMaster"][0]);
        expect (request ("{\"id\":8,\"method\":\"setLiveBypassesMaster\",\"params\":{\"bus\":1,\"on\":false}}").hasProperty ("result"));
        core.removeEventListener (listener);
    }

    void testSocket (MBoxCoreAudio& core)
    {
        beginTest ("Protocol over a real TCP socket");

        // The defaults (whatever the environment says): every interface, no secret
        MBoxServer server (core);
        server.setBindAddress ({});
        server.setSecret ({});
        expect (server.start (0).wasOk());

        juce::StreamingSocket client;
        expect (client.connect ("127.0.0.1", server.getPort(), 2000));

        juce::String received;

        auto readLine = [&]
        {
            const auto gotLine = MBoxTest::waitUntil ([&]
            {
                char buffer[1024];

                while (client.waitUntilReady (true, 0) == 1)
                {
                    const auto numRead = client.read (buffer, (int) sizeof (buffer), false);

                    if (numRead <= 0)
                        return true;

                    received += juce::String::fromUTF8 (buffer, numRead);
                }

                return received.containsChar ('\n');
            }, 5000);

            const auto line = received.upToFirstOccurrenceOf ("\n", false, false);
            received = received.fromFirstOccurrenceOf ("\n", false, false);
            return gotLine ? juce::JSON::parse (line) : juce::var();
        };

        const juce::String hello ("{\"id\":1,\"method\":\"hello\",\"params\":{\"protocolVersion\":1}}\n");
        client.write (hello.toRawUTF8(), (int) hello.getNumBytesAsUTF8());
        expectEquals ((int) readLine()["result"]["protocolVersion"], 1);

        server.broadcast ({ "test", "{\"value\":3}" });
        const auto event = readLine();
        expectEquals (event["event"].toString(), juce::String ("test"));
        expectEquals ((int) event["data"]["value"], 3);

        expect (MBoxTest::waitUntil ([&] { return server.getNumClients() == 1; }));
        client.close();
    }

    //==========================================================================
    // A client over a real socket, reading without blocking the message thread
    struct TestClient
    {
        juce::StreamingSocket m_socket;
        std::string m_received;
        bool m_closed { false };

        bool connect (int port)  { return m_socket.connect ("127.0.0.1", port, 2000); }

        void sendLine (const juce::String& line)
        {
            const auto data = line + "\n";
            m_socket.write (data.toRawUTF8(), (int) data.getNumBytesAsUTF8());
        }

        // Takes what has arrived, without waiting
        void poll()
        {
            char buffer[65536];

            while (! m_closed && m_socket.waitUntilReady (true, 0) == 1)
            {
                const auto numRead = m_socket.read (buffer, (int) sizeof (buffer), false);

                if (numRead <= 0)
                    m_closed = true;
                else
                    m_received.append (buffer, (size_t) numRead);
            }
        }

        // The next line, or void after timeoutMs or once closed
        juce::var readLine (int timeoutMs = 5000)
        {
            MBoxTest::waitUntil ([&] { poll(); return m_closed || m_received.find ('\n') != std::string::npos; }, timeoutMs);
            const auto end = m_received.find ('\n');

            if (end == std::string::npos)
                return {};

            const auto line = juce::String::fromUTF8 (m_received.data(), (int) end);
            m_received.erase (0, end + 1);
            return juce::JSON::parse (line);
        }

        // The next event, skipping responses (to the pings)
        juce::var readEvent (int timeoutMs = 5000)
        {
            for (;;)
            {
                auto line = readLine (timeoutMs);

                if (! line.isObject() || line.hasProperty ("event"))
                    return line;
            }
        }

        // Keeps the server from dropping the client for silence (clientTimeoutMs)
        void ping()  { sendLine ("{\"id\":0,\"method\":\"ping\"}"); }

        bool waitUntilClosed (int timeoutMs = 5000)
        {
            return MBoxTest::waitUntil ([&] { poll(); m_received.clear(); return m_closed; }, timeoutMs);
        }

        bool hello (const juce::String& extraParams = {})
        {
            sendLine ("{\"id\":1,\"method\":\"hello\",\"params\":{\"protocolVersion\":1" + extraParams + "}}");
            return readLine().hasProperty ("result");
        }
    };

    // A server on 127.0.0.1 without a secret, whatever the environment says
    void startLocal (MBoxServer& server)
    {
        server.setBindAddress ("127.0.0.1");
        server.setSecret ({});
        expect (server.start (0).wasOk());
    }

    static std::string padding (int size)  { return std::string ((size_t) size, 'x'); }

    //==========================================================================
    void testStalledClient (MBoxCoreAudio& core)
    {
        beginTest ("A client that stops reading doesn't block broadcast and is disconnected");

        MBoxServer server (core);
        startLocal (server);

        TestClient stalled, healthy;
        expect (stalled.connect (server.getPort()) && healthy.connect (server.getPort()));
        expect (stalled.hello());
        expect (healthy.hello());
        expect (MBoxTest::waitUntil ([&] { return server.getNumClients() == 2; }));

        // 200 events of 60 kB (12 MB, much more than the socket buffers and the queue take).
        // The healthy client reads each one before the next goes out. Both keep pinging, so
        // only the stalled one's queue can get it disconnected.
        const auto pad = padding (60000);
        double longestMs = 0.0, totalMs = 0.0;
        int healthyReceived = 0;

        for (int i = 0; i < 200; ++i)
        {
            if (i % 10 == 0)
            {
                // (Not once dropped: writing to a closed socket would raise SIGPIPE here)
                if (server.getNumClients() == 2)
                    stalled.ping();

                healthy.ping();
            }

            const auto start = juce::Time::getMillisecondCounterHiRes();
            server.broadcast ({ MBoxComAPI::Event::error, "{\"seq\":" + std::to_string (i) + ",\"message\":\"" + pad + "\"}" });
            const auto elapsed = juce::Time::getMillisecondCounterHiRes() - start;
            longestMs = juce::jmax (longestMs, elapsed);
            totalMs += elapsed;

            if ((int) healthy.readEvent()["data"]["seq"] == i)
                ++healthyReceived;
        }

        logMessage ("broadcast: longest " + juce::String (longestMs, 1) + " ms, total " + juce::String (totalMs, 1) + " ms");
        expect (longestMs < 250.0, "a broadcast took " + juce::String (longestMs) + " ms");
        expectEquals (healthyReceived, 200);

        // The stalled client is dropped (its queue overflowed), the healthy one isn't
        expect (MBoxTest::waitUntil ([&] { return server.getNumClients() == 1; }));
        expect (stalled.waitUntilClosed());

        server.broadcast ({ "test", "{\"value\":4}" });
        expectEquals ((int) healthy.readEvent()["data"]["value"], 4);

        // Stopping disconnects everyone and leaves no client behind
        server.stop();
        expectEquals (server.getNumClients(), 0);
        expect (healthy.waitUntilClosed());
    }

    //==========================================================================
    void testOrdering (MBoxCoreAudio& core)
    {
        beginTest ("Responses and events reach a client in the order they were sent");

        MBoxServer server (core);
        startLocal (server);

        TestClient client;
        expect (client.connect (server.getPort()));
        expect (client.hello());

        for (int i = 0; i < 20; ++i)
            server.broadcast ({ "test", "{\"seq\":" + std::to_string (i) + "}" });

        // Answered once the message loop runs (in readLine), so after the 20 events
        client.sendLine ("{\"id\":7,\"method\":\"ping\"}");

        for (int i = 0; i < 20; ++i)
            expectEquals ((int) client.readLine()["data"]["seq"], i);

        const auto response = client.readLine();
        expectEquals ((int) response["id"], 7);
        expect (response.hasProperty ("result"));

        for (int i = 20; i < 40; ++i)
            server.broadcast ({ "test", "{\"seq\":" + std::to_string (i) + "}" });

        for (int i = 20; i < 40; ++i)
            expectEquals ((int) client.readLine()["data"]["seq"], i);
    }

    //==========================================================================
    void testCoalescing (MBoxCoreAudio& core)
    {
        beginTest ("Unsent transport events are replaced by the newest");

        MBoxServer server (core);
        startLocal (server);

        TestClient client;
        expect (client.connect (server.getPort()));
        expect (client.hello());

        // 12 MB of transport events while the client doesn't read: only the newest waits in
        // the queue, so the client is not disconnected
        const auto pad = padding (60000);

        for (int i = 0; i < 200; ++i)
        {
            if (i % 10 == 0)
                client.ping();

            server.broadcast ({ MBoxComAPI::Event::transport, "{\"seq\":" + std::to_string (i) + ",\"pad\":\"" + pad + "\"}" });
        }

        MBoxTest::waitUntil ([] { return false; }, 200);
        expectEquals (server.getNumClients(), 1);

        int received = 0, last = -1;
        bool increasing = true;

        while (last < 199)
        {
            const auto event = client.readEvent();

            if (! event.isObject())
                break;

            const auto seq = (int) event["data"]["seq"];
            increasing = increasing && seq > last;
            last = seq;
            ++received;
        }

        logMessage ("received " + juce::String (received) + " of 200 transport events");
        expectEquals (last, 199);
        expect (increasing);
        expect (received < 200);
    }

    //==========================================================================
    void testTooLong (MBoxCoreAudio& core)
    {
        beginTest ("A line that is too long gets an error, then the connection closes");

        MBoxServer server (core);
        startLocal (server);

        TestClient client;
        expect (client.connect (server.getPort()));
        const auto junk = padding (MBoxComAPI::maxMessageBytes + 10000);
        client.m_socket.write (junk.data(), (int) junk.size());

        expectEquals ((int) client.readLine()["error"]["code"], (int) MBoxComAPI::parseError);
        expect (client.waitUntilClosed());
        expect (MBoxTest::waitUntil ([&] { return server.getNumClients() == 0; }));
    }

    //==========================================================================
    void testAccess (MBoxCoreAudio& core)
    {
        beginTest ("Bind address");
        {
            MBoxServer server (core);
            server.setSecret ({});
            server.setBindAddress ("not an address");
            expect (server.start (0).failed());

            server.setBindAddress ("localhost");
            expect (server.start (0).wasOk());

            TestClient client;
            expect (client.connect (server.getPort()));
            expect (client.hello());
        }

        beginTest ("Without a secret, hello needs none and ping works before it");
        {
            MBoxServer server (core);
            server.setSecret ({});
            MBoxServer::Session session;
            expect (juce::JSON::parse (server.handleRequestLine ("{\"id\":1,\"method\":\"ping\"}", session)).hasProperty ("result"));
            expect (juce::JSON::parse (server.handleRequestLine ("{\"id\":2,\"method\":\"hello\",\"params\":{\"protocolVersion\":1,\"secret\":\"anything\"}}", session)).hasProperty ("result"));
            expect (session.m_helloDone && ! session.m_closeRequested);
        }

        beginTest ("With a secret, only a hello carrying it opens the session");
        {
            MBoxServer server (core);
            server.setBindAddress ("127.0.0.1");
            server.setSecret ("open sesame");
            expect (server.start (0).wasOk());

            auto errorCode = [] (const juce::var& response) { return (int) response["error"]["code"]; };

            // Before hello, nothing is answered, not even ping. No secret: refused and closed.
            {
                TestClient client;
                expect (client.connect (server.getPort()));
                client.sendLine ("{\"id\":1,\"method\":\"ping\"}");
                expectEquals (errorCode (client.readLine()), (int) MBoxComAPI::helloRequired);
                client.sendLine ("{\"id\":2,\"method\":\"getPlaylists\"}");
                expectEquals (errorCode (client.readLine()), (int) MBoxComAPI::helloRequired);
                client.sendLine ("{\"id\":3,\"method\":\"hello\",\"params\":{\"protocolVersion\":1}}");
                expectEquals (errorCode (client.readLine()), (int) MBoxComAPI::unauthorized);
                expect (client.waitUntilClosed());
            }

            // A wrong secret (same length, last character different): refused and closed
            {
                TestClient client;
                expect (client.connect (server.getPort()));
                expect (! client.hello (",\"secret\":\"open sesamf\""));
                expect (client.waitUntilClosed());
            }

            // The right secret
            {
                TestClient client;
                expect (client.connect (server.getPort()));
                expect (client.hello (",\"secret\":\"open sesame\""));
                client.sendLine ("{\"id\":2,\"method\":\"getPlaylists\"}");
                expect (client.readLine()["result"]["playlists"].isArray());

                server.broadcast ({ "test", "{\"value\":5}" });
                expectEquals ((int) client.readLine()["data"]["value"], 5);
            }

            expect (MBoxTest::waitUntil ([&] { return server.getNumClients() == 0; }));

            // Without sockets
            MBoxServer::Session session;
            expectEquals ((int) juce::JSON::parse (server.handleRequestLine ("{\"id\":1,\"method\":\"hello\",\"params\":{\"protocolVersion\":1,\"secret\":\"open\"}}", session))["error"]["code"],
                          (int) MBoxComAPI::unauthorized);
            expect (! session.m_helloDone && session.m_closeRequested);
        }
    }
};

static MBoxServerTests serverTests;
