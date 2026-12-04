#include "MBoxTestUtilities.h"
#include "TCPServer/MBoxServer.h"

//==============================================================================
// The analysis and effects methods of the TCP protocol, the analysis events (only to clients
// that ask for them), and the effects management API with a real plugin (Apple AUDelay)
//==============================================================================
class MBoxAnalysisProtocolTests final : public juce::UnitTest
{
public:
    MBoxAnalysisProtocolTests() : juce::UnitTest ("MBoxAnalysisProtocol", "MBox") {}

    void runTest() override
    {
        beginTest ("Setup");
        MBoxTest::TemporaryDirectory temp;

       #if JUCE_MAC
        writeAUDelayPluginList (temp.m_directory.getChildFile ("plugins.xml"));
       #endif

        MBoxCoreOptions options;
        options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
        options.m_tcpPort = 0;
        options.m_openAudioDevice = false;

        {
            MBoxCoreAudio core (options);
            setUpSong (core, temp.m_directory);
            testAnalysisMethods (core);
            testEvents (core);
           #if JUCE_MAC
            testEffects (core);
           #endif
        }

       #if JUCE_MAC
        beginTest ("Effect instance ids are saved");
        {
            MBoxCoreAudio core (options);
            expect (core.selectSong ("Set", "Song").wasOk());
            expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "Song"; }));
            const auto effects = core.getEffects (insertTarget (core));
            expectEquals ((int) effects.size(), 1);
            expect (! effects.empty() && effects[0].m_instanceId == m_keptInstanceId);
        }
       #endif
    }

private:
    void setUpSong (MBoxCoreAudio& core, const juce::File& directory)
    {
        expect (core.getInitialisationResult().wasOk(), core.getInitialisationResult().m_message);
        expect (core.addPlaylist ("Set").wasOk());
        expect (core.addSong ("Set", "Song").wasOk());
        auto* song = core.getSongInstance ("Set", "Song");
        int audioId = 0;
        expect (song->addTrack (std::make_unique<MBoxAudioTrack> (0, "Backing"), &audioId).wasOk());
        const auto source = directory.getChildFile ("source.wav");
        expect (MBoxTest::writeWav (source, 8 * 44100, [] (auto i) { return std::pair { 0.4f * (float) std::sin ((double) i * 0.1), 0.2f }; }).wasOk());
        expect (core.importAudioFile ("Set", "Song", audioId, source.getFullPathName().toStdString()).wasOk());
        expect (core.selectSong ("Set", "Song").wasOk());
        expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "Song"; }));
    }

    static MBoxEffectTarget insertTarget (MBoxCoreAudio& core)
    {
        MBoxEffectTarget target;
        target.m_kind = MBoxEffectTarget::Kind::Insert;
        target.m_bus = 1;
        target.m_track = core.getSongInstance ("Set", "Song")->getTracks().front()->getId();
        return target;
    }

    //==========================================================================
    void testAnalysisMethods (MBoxCoreAudio& core)
    {
        MBoxServer server (core);
        MBoxServer::Session session;
        int nextId = 1;

        auto request = [&] (const juce::String& method, const juce::String& params = "{}")
        {
            return juce::JSON::parse (server.handleRequestLine ("{\"id\":" + juce::String (nextId++) + ",\"method\":\"" + method
                                                                + "\",\"params\":" + params + "}", session));
        };

        beginTest ("hello accepts the analysis feature");
        {
            const auto hello = request ("hello", R"({"protocolVersion":1,"features":["analysis","unknown"]})");
            expectEquals (hello["result"]["features"].size(), 1);
            expect (session.m_analysisEvents);
        }

        beginTest ("Profiles: paged, summaries by default, full on request");
        {
            const auto all = request ("getAnalysisProfiles");
            expectEquals ((int) all["result"]["total"], 20);
            expectEquals (all["result"]["profiles"].size(), 20);
            expect (all["result"]["nextOffset"].isVoid());
            expect (! all["result"]["profiles"][0].hasProperty ("algorithms"));

            const auto page = request ("getAnalysisProfiles", R"({"offset":5,"limit":5})");
            expectEquals (page["result"]["profiles"].size(), 5);
            expectEquals ((int) page["result"]["nextOffset"], 10);

            const auto kick = request ("getApplicableAnalysisProfiles", R"({"instrumentType":"kick","analysisPoint":"postTrackInserts"})");
            expectEquals (kick["result"]["profiles"][0]["key"].toString(), juce::String ("builtin.kick"));

            const auto id = (int) kick["result"]["profiles"][0]["profileId"];
            const auto full = request ("getAnalysisProfile", "{\"profileId\":" + juce::String (id) + "}");
            expectGreaterThan (full["result"]["profile"]["algorithms"].size(), 5);

            // A custom profile from JSON, then a new version of it
            auto custom = full["result"]["profile"];
            custom.getDynamicObject()->setProperty ("name", "Kick (custom)");
            custom.getDynamicObject()->removeProperty ("profileId");
            const auto created = request ("createAnalysisProfile", "{\"profile\":" + juce::JSON::toString (custom, true) + "}");
            const auto customId = (int) created["result"]["profile"]["profileId"];
            expectGreaterOrEqual (customId, 1000);

            const auto updated = request ("updateAnalysisProfile", "{\"profileId\":" + juce::String (customId)
                                                                   + ",\"profile\":" + juce::JSON::toString (custom, true) + "}");
            expectEquals ((int) updated["result"]["profile"]["version"], 2);

            const auto bad = request ("createAnalysisProfile", R"({"profile":{"name":"x","instrumentType":"kick","applicableAnalysisPoints":["diInput"],"algorithms":[{"type":"spectral"}]}})");
            expectEquals ((int) bad["error"]["code"], (int) MBoxComAPI::rejected);   // spectral needs an FFT
        }

        beginTest ("Configuration methods");
        {
            const auto configuration = request ("getAnalysisConfiguration", R"({"playlist":"Set","song":"Song"})");
            expectEquals (configuration["result"]["configuration"]["taps"].size(), 3);   // WAV, inserts, master
            expectEquals ((int) request ("getAnalysisConfiguration", R"({"playlist":"Set","song":"None"})")["error"]["code"],
                          (int) MBoxComAPI::rejected);

            expect (request ("setAnalysisRange", R"({"playlist":"Set","song":"Song","start":"2.1.1.0","end":"2.3.1.0"})").hasProperty ("result"));
            expectEquals ((int) request ("setAnalysisRange", R"({"playlist":"Set","song":"Song","start":"3.1.1.0","end":"2.1.1.0"})")["error"]["code"],
                          (int) MBoxComAPI::rejected);

            const auto taps = request ("getAnalysisTaps", R"({"playlist":"Set","song":"Song"})");
            expectEquals (taps["result"]["taps"].size(), 7);

            const auto wavTap = configuration["result"]["configuration"]["taps"][0]["tapId"].toString();
            expect (request ("setAnalysisTapProfile", "{\"playlist\":\"Set\",\"song\":\"Song\",\"tapId\":" + wavTap
                                                       + ",\"instrumentType\":\"synth\"}").hasProperty ("result"));

            // The whole configuration round-trips through JSON
            auto json = request ("getAnalysisConfiguration", R"({"playlist":"Set","song":"Song"})")["result"]["configuration"];
            expectEquals (json["taps"][0]["instrumentType"].toString(), juce::String ("synth"));
            json.getDynamicObject()->setProperty ("end", "2.4.1.0");
            const auto saved = request ("setAnalysisConfiguration", "{\"configuration\":" + juce::JSON::toString (json, true) + "}");
            expectEquals (saved["result"]["configuration"]["end"].toString(), juce::String ("2.4.1.0"));
            expectEquals (saved["result"]["configuration"]["taps"][0]["tapId"].toString(), wavTap);
        }

        beginTest ("A session over TCP, and its results read in pages");
        {
            expect (request ("enableAnalysis", R"({"enabled":true})").hasProperty ("result"));
            expect (request ("startAnalysis").hasProperty ("result"));
            expect (MBoxTest::waitUntil ([&] { return request ("getAnalysisState")["result"]["state"].toString() == "completed"; }, 15000));
            expect (request ("enableAnalysis", R"({"enabled":false})").hasProperty ("result"));

            const auto sessions = request ("getAnalysisSessions", R"({"playlist":"Set","song":"Song"})");
            expectEquals ((int) sessions["result"]["total"], 1);
            const auto sessionId = sessions["result"]["sessions"][0]["sessionId"].toString();

            const auto results = request ("getAnalysisResults", "{\"sessionId\":" + sessionId + "}");
            expectEquals (results["result"]["results"].size(), 3);
            expect (! results["result"]["results"][0]["summary"].hasProperty ("measurements"));

            const auto wav = request ("getAnalysisResults", "{\"sessionId\":" + sessionId
                                                            + ",\"analysisPoint\":\"wavSource\",\"includeSummary\":true,\"measurementTypes\":[\"rms\",\"samplePeak\"]}");
            expectEquals (wav["result"]["results"].size(), 1);
            const auto& summary = wav["result"]["results"][0]["summary"];
            expectEquals (summary["measurements"].size(), 2);
            const auto resultId = wav["result"]["results"][0]["resultId"].toString();

            const auto full = request ("getAnalysisSummary", "{\"resultId\":" + resultId + "}");
            expectGreaterThan (full["result"]["result"]["summary"]["measurements"].size(), 10);
            const auto spectrumId = full["result"]["result"]["summary"]["spectra"][0]["spectrumId"].toString();
            expect (! full["result"]["result"]["summary"]["spectra"][0].hasProperty ("bins"));

            // 1.5 s: 6 frames of 250 ms and 1 measure
            const auto frames = request ("getAnalysisFrames", "{\"resultId\":" + resultId + ",\"limit\":4}");
            expectEquals ((int) frames["result"]["total"], 7);
            expectEquals (frames["result"]["frames"].size(), 4);
            expectEquals ((int) frames["result"]["nextOffset"], 4);

            const auto rest = request ("getAnalysisFrames", "{\"resultId\":" + resultId + ",\"offset\":4,\"limit\":4,\"aggregationMode\":\"timeInterval\"}");
            expectEquals ((int) rest["result"]["total"], 6);
            expectEquals (rest["result"]["frames"].size(), 2);
            expect (rest["result"]["nextOffset"].isVoid());

            const auto spectrum = request ("getAnalysisSpectrum", "{\"spectrumId\":" + spectrumId + "}");
            expectEquals (spectrum["result"]["spectrum"]["encoding"].toString(), juce::String ("f32le-base64"));
            juce::MemoryOutputStream bins;
            expect (juce::Base64::convertFromBase64 (bins, spectrum["result"]["spectrum"]["bins"].toString()));
            expectEquals ((int) bins.getDataSize(), 2049 * 4);

            expectEquals ((int) request ("getAnalysisSession", R"({"sessionId":424242})")["error"]["code"], (int) MBoxComAPI::rejected);
            expect (request ("deleteAnalysisSession", "{\"sessionId\":" + sessionId + "}").hasProperty ("result"));
            expectEquals ((int) request ("getAnalysisSessions", R"({"playlist":"Set","song":"Song"})")["result"]["total"], 0);
        }

        beginTest ("Responses never exceed the message size");
        {
            // Every frame with every measurement: too long for one line, refused cleanly
            expect (request ("startAnalysis").hasProperty ("result"));
            expect (MBoxTest::waitUntil ([&] { return request ("getAnalysisState")["result"]["state"].toString() == "completed"; }, 15000));
            const auto sessionId = request ("getAnalysisSessions", R"({"playlist":"Set","song":"Song"})")["result"]["sessions"][0]["sessionId"].toString();
            const auto resultId = request ("getAnalysisResults", "{\"sessionId\":" + sessionId + "}")["result"]["results"][0]["resultId"].toString();
            const auto all = server.handleRequestLine ("{\"id\":1,\"method\":\"getAnalysisFrames\",\"params\":{\"resultId\":" + resultId
                                                       + ",\"limit\":1000}}", session);
            expectLessOrEqual ((int) all.getNumBytesAsUTF8(), MBoxComAPI::maxMessageBytes);
        }
    }

    //==========================================================================
    void testEvents (MBoxCoreAudio& core)
    {
        beginTest ("Analysis events only reach the clients that asked for them");

        MBoxServer server (core);
        expect (server.start (0).wasOk());

        struct Client
        {
            juce::StreamingSocket m_socket;
            juce::String m_received;

            void send (const juce::String& line)  { m_socket.write ((line + "\n").toRawUTF8(), (int) (line + "\n").getNumBytesAsUTF8()); }

            void pump()
            {
                char buffer[4096];

                while (m_socket.waitUntilReady (true, 0) == 1)
                {
                    const auto numRead = m_socket.read (buffer, (int) sizeof (buffer), false);

                    if (numRead <= 0)
                        return;

                    m_received += juce::String::fromUTF8 (buffer, numRead);
                }
            }
        };

        Client analysis, controller;
        expect (analysis.m_socket.connect ("127.0.0.1", server.getPort(), 2000));
        expect (controller.m_socket.connect ("127.0.0.1", server.getPort(), 2000));
        expect (MBoxTest::waitUntil ([&] { return server.getNumClients() == 2; }));

        analysis.send (R"({"id":1,"method":"hello","params":{"protocolVersion":1,"features":["analysis"]}})");
        controller.send (R"({"id":1,"method":"hello","params":{"protocolVersion":1}})");
        expect (MBoxTest::waitUntil ([&] { analysis.pump(); controller.pump(); return analysis.m_received.contains ("\"id\":1")
                                                                                     && controller.m_received.contains ("\"id\":1"); }));

        server.broadcast ({ "analysisState", R"({"state":"capturing"})" });
        server.broadcast ({ "transport", R"({"state":"playing"})" });
        expect (MBoxTest::waitUntil ([&] { analysis.pump(); controller.pump(); return controller.m_received.contains ("transport")
                                                                                     && analysis.m_received.contains ("transport"); }));

        expect (analysis.m_received.contains ("analysisState"));
        expect (! controller.m_received.contains ("analysisState"));
    }

    //==========================================================================
   #if JUCE_MAC
    void writeAUDelayPluginList (const juce::File& file)
    {
        juce::AudioUnitPluginFormat format;
        juce::OwnedArray<juce::PluginDescription> found;
        format.findAllTypesForFile (found, "AudioUnit:Effects/aufx,dely,appl");
        expect (! found.isEmpty(), "AUDelay isn't available");

        juce::KnownPluginList list;

        for (auto* description : found)
            list.addType (*description);

        expect (list.createXml()->writeTo (file));
    }

    void waitForRebuild (MBoxCoreAudio& core)
    {
        MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_loading; }, 500);
        expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading; }, 20000));
    }

    void testEffects (MBoxCoreAudio& core)
    {
        const auto target = insertTarget (core);
        MBoxAvailableEffect delay;

        beginTest ("Available effects come from the scanned list");
        {
            const auto available = core.getAvailableEffects();
            const auto it = std::find_if (available.begin(), available.end(), [] (const auto& e) { return e.m_name == "AUDelay"; });
            expect (it != available.end());

            if (it == available.end())
                return;

            delay = *it;
        }

        std::string first, second;

        beginTest ("Inserts are added, identified by instance id, moved and removed");
        {
            expect (core.getTransportInfo().m_state != "playing");
            expect (core.addEffect (target, delay, -1, &first).wasOk());
            waitForRebuild (core);
            expect (core.addEffect (target, delay, -1, &second).wasOk());
            waitForRebuild (core);

            auto effects = core.getEffects (target);
            expectEquals ((int) effects.size(), 2);
            expect (effects[0].m_instanceId == first && effects[1].m_instanceId == second);
            expectEquals (effects[1].m_position, 1);
            expectEquals (core.findEffect (target, second), 1);

            expect (core.moveEffect (target, 1, 0).wasOk());
            waitForRebuild (core);
            effects = core.getEffects (target);
            expect (effects[0].m_instanceId == second && effects[1].m_instanceId == first);
            expectEquals (core.findEffect (target, first), 1);

            expect (core.removeEffect (target, core.findEffect (target, second)).wasOk());
            waitForRebuild (core);
            expectEquals ((int) core.getEffects (target).size(), 1);
            expectEquals (core.findEffect (target, second), -1);
            m_keptInstanceId = first;

            expect (! core.moveEffect (target, 0, 3).wasOk());
            MBoxAvailableEffect missing;
            missing.m_name = "Nothing";
            missing.m_manufacturer = "Nobody";
            missing.m_format = "VST3";
            expect (! core.addEffect (target, missing).wasOk());
        }

        beginTest ("Parameters come with their metadata and can be set together");
        {
            const auto parameters = core.getEffectParameters (target, 0);
            expect (! parameters.empty());

            if (parameters.size() < 2)
                return;

            for (const auto& p : parameters)
            {
                expect (! p.m_text.empty(), p.m_name);

                if (p.m_physicalValue.has_value())
                    expect (! p.m_physicalUnit.empty());
            }

            expect (core.setEffectParameters (target, 0, { { parameters[0].m_id, 0.25f }, { parameters[1].m_id, 0.75f } }).wasOk());
            const auto after = core.getEffectParameters (target, 0);
            expectWithinAbsoluteError (after[0].m_value, 0.25f, 0.02f);
            expectWithinAbsoluteError (after[1].m_value, 0.75f, 0.02f);

            // All or nothing
            expect (! core.setEffectParameters (target, 0, { { parameters[0].m_id, 0.5f }, { "no such id", 0.5f } }).wasOk());
            expectWithinAbsoluteError (core.getEffectParameters (target, 0)[0].m_value, 0.25f, 0.02f);

            for (const auto& preset : core.getEffectPresets (target, 0))
                expect (! preset.m_name.empty());
        }

        beginTest ("Effects over TCP, by instance id");
        {
            MBoxServer server (core);
            bool hello = false;
            auto request = [&] (const juce::String& line) { return juce::JSON::parse (server.handleRequestLine (line, hello)); };
            request (R"({"id":1,"method":"hello","params":{"protocolVersion":1}})");
            const auto targetJson = "{\"insert\":{\"bus\":1,\"track\":" + juce::String (target.m_track) + "}}";

            const auto effects = request ("{\"id\":2,\"method\":\"getEffects\",\"params\":{\"target\":" + targetJson + "}}");
            expectEquals (effects["result"]["effects"][0]["instanceId"].toString(), juce::String (first));

            const auto parameters = request ("{\"id\":3,\"method\":\"getEffectParameters\",\"params\":{\"target\":" + targetJson
                                             + ",\"effect\":\"" + juce::String (first) + "\"}}");
            expect (parameters["result"]["parameters"][0].hasProperty ("text"));
            expect (parameters["result"]["parameters"][0].hasProperty ("physicalValue"));

            const auto id = parameters["result"]["parameters"][0]["id"].toString();
            expect (request ("{\"id\":4,\"method\":\"setEffectParameters\",\"params\":{\"target\":" + targetJson + ",\"effect\":\""
                             + juce::String (first) + "\",\"values\":[{\"parameterId\":\"" + id + "\",\"value\":0.5}]}}").hasProperty ("result"));
            expectEquals ((int) request ("{\"id\":5,\"method\":\"removeEffect\",\"params\":{\"target\":" + targetJson
                                         + ",\"effect\":\"missing\"}}")["error"]["code"], (int) MBoxComAPI::rejected);
            expect (request (R"({"id":6,"method":"getAvailableEffects"})")["result"]["effects"].size() > 0);
        }

        beginTest ("Structural changes wait for the transport to stop");
        {
            expect (core.playFrom ("1.1.1.0").wasOk());
            expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "playing"; }));
            expect (! core.addEffect (target, delay).wasOk());
            expect (core.stop().wasOk());
            expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "stopped"; }));
            expect (core.save().wasOk());
        }
    }
   #endif

    std::string m_keptInstanceId;
};

static MBoxAnalysisProtocolTests analysisProtocolTests;
