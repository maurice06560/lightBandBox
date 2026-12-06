#include <juce_events/juce_events.h>

#include "Audio/MBoxRenderer.h"
#include "Plugins/MBoxPluginScanner.h"

//==============================================================================
// Runs every JUCE UnitTest in the "MBox" category. Pass a test name to run only that test: any
// test, so one in another category (MBoxBenchmark) runs only when named. Returns the number of
// failures, so CTest reports them.
//
// The plugin scanner tests start this executable again as a scanner worker: it then serves
// the scan until the test is done with it.
//
// MBOX_TEST_PRERENDER=ondemand (or threads) makes every MBoxRenderer the tests create pre-render
// its recorded tracks that way (MBoxRenderer::setDefaultPreRender): a check that a group passes
// with the pre-render path too. Unset, they use the inline path unless a test opts in.
//
// MBOX_TEST_LIVE_THREADS=n (2 to 8) makes every MBoxRenderer the tests create run its live
// strips on a pool of n threads, with no automatic serial rule (MBoxRenderer::
// setDefaultLiveThreads): a check that a group passes with the parallel path too. (An
// MBoxCoreAudio still chooses its own, from MBoxCoreOptions::m_liveThreads.)
//==============================================================================
int main (int argc, char* argv[])
{
    juce::ScopedJuceInitialiser_GUI juceInitialiser;

    if (auto worker = MBoxPluginScannerWorker::startIfWorker (juce::StringArray (argv + 1, argc - 1).joinIntoString (" ")))
    {
        // Until the coordinator goes away. runDispatchLoop() returns at once in this console app.
        auto* messageManager = juce::MessageManager::getInstance();

        while (! messageManager->hasStopMessageBeenSent())
            messageManager->runDispatchLoopUntil (100);

        return 0;
    }

    if (const auto mode = juce::SystemStats::getEnvironmentVariable ("MBOX_TEST_PRERENDER", {}); mode.isNotEmpty())
    {
        MBoxRenderer::PreRenderOptions options;
        options.m_mode = mode.equalsIgnoreCase ("threads") ? MBoxRenderer::PreRenderMode::Threads : MBoxRenderer::PreRenderMode::OnDemand;
        MBoxRenderer::setDefaultPreRender (options);
        std::printf ("MBOX_TEST_PRERENDER: renderers pre-render (%s)\n", mode.toRawUTF8());
    }

    if (const auto threads = juce::SystemStats::getEnvironmentVariable ("MBOX_TEST_LIVE_THREADS", {}).getIntValue(); threads >= 2)
    {
        MBoxRenderer::setDefaultLiveThreads ({ threads, 0.0f });
        std::printf ("MBOX_TEST_LIVE_THREADS: renderers run their live strips on %d threads\n", threads);
    }

    juce::UnitTestRunner runner;
    runner.setAssertOnFailure (false);

    if (argc > 1)
    {
        for (auto* test : juce::UnitTest::getAllTests())
            if (test->getName() == argv[1])
                runner.runTests ({ test });
    }
    else
    {
        runner.runTestsInCategory ("MBox");
    }

    int failures = 0, passes = 0;

    for (int i = 0; i < runner.getNumResults(); ++i)
    {
        failures += runner.getResult (i)->failures;
        passes += runner.getResult (i)->passes;
    }

    std::printf ("\n%d test group(s), %d check(s) passed, %d failure(s)\n", runner.getNumResults(), passes, failures);
    return failures;
}
