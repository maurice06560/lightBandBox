#include "MBoxTestUtilities.h"
#include "Plugins/MBoxPluginHost.h"
#include "Plugins/MBoxPluginScanner.h"

//==============================================================================
// Out-of-process plugin scanning, with this test runner as the worker (see Main.cpp)
//==============================================================================
class MBoxPluginScannerTests final : public juce::UnitTest
{
public:
    MBoxPluginScannerTests() : juce::UnitTest ("MBoxPluginScanner", "MBox") {}

    void runTest() override
    {
        beginTest ("Worker command lines are recognised");
        {
            expect (MBoxPluginScannerWorker::isWorkerCommandLine ("--mboxpluginscanner:p1234abcd"));
            expect (! MBoxPluginScannerWorker::isWorkerCommandLine ("--snapshot out.png"));
            expect (MBoxPluginScannerWorker::isSupported());
        }

       #if JUCE_MAC
        beginTest ("A plugin is scanned in a worker process (Apple AUDelay)");
        {
            juce::AudioPluginFormatManager formats;
            juce::addDefaultFormatsToManager (formats);

            juce::AudioPluginFormat* auFormat = nullptr;

            for (auto* format : formats.getFormats())
                if (format->getName() == "AudioUnit")
                    auFormat = format;

            expect (auFormat != nullptr);

            if (auFormat != nullptr)
            {
                MBoxOutOfProcessScanner scanner;
                juce::OwnedArray<juce::PluginDescription> found;

                expect (scanner.findPluginTypesFor (*auFormat, found, "AudioUnit:Effects/aufx,dely,appl"));
                expect (! scanner.failedToStartWorker());
                expectEquals (found.size(), 1);

                if (found.size() == 1)
                {
                    expectEquals (found[0]->name, juce::String ("AUDelay"));
                    expectEquals (found[0]->manufacturerName, juce::String ("Apple"));
                }

                // The same worker serves the next file
                found.clear();
                expect (scanner.findPluginTypesFor (*auFormat, found, "AudioUnit:Effects/aufx,dely,appl"));
                expectEquals (found.size(), 1);

                scanner.scanFinished();
            }
        }

        // Scans every plugin installed on this computer (minutes): only with MBOX_TEST_PLUGIN_SCAN=1
        if (juce::SystemStats::getEnvironmentVariable ("MBOX_TEST_PLUGIN_SCAN", {}) == "1")
        {
            beginTest ("A background scan reports on the message thread and saves the list");
            MBoxTest::TemporaryDirectory temp;
            MBoxPluginHost host (temp.m_directory.getChildFile ("plugins.xml"));
            std::optional<juce::Result> result;
            bool progressOnMessageThread = true;

            expect (host.startScan ([&] (const juce::String&, float)
                                    {
                                        progressOnMessageThread &= juce::MessageManager::getInstance()->isThisTheMessageThread();
                                    },
                                    [&] (const juce::Result& scanResult, const juce::StringArray&) { result = scanResult; })
                        .wasOk());
            expect (host.isScanning());
            expect (host.startScan ({}, {}).failed(), "A second scan must wait for the first");

            // A full scan of the machine's plugins can take minutes
            for (int i = 0; i < 6000 && ! result.has_value(); ++i)
                juce::MessageManager::getInstance()->runDispatchLoopUntil (100);

            expect (result.has_value(), "The scan didn't finish");
            expect (result.has_value() && result->wasOk(), result.has_value() ? result->getErrorMessage() : juce::String());
            expect (progressOnMessageThread);
            expect (! host.isScanning());
            expect (temp.m_directory.getChildFile ("plugins.xml").existsAsFile());

            const auto plugins = host.getKnownPlugins();
            expect (std::any_of (plugins.begin(), plugins.end(), [] (const auto& p) { return p.name == "AUDelay"; }));
        }
       #endif
    }
};

static MBoxPluginScannerTests pluginScannerTests;
