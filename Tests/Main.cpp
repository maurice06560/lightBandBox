#include <juce_events/juce_events.h>

#include "Plugins/MBoxPluginScanner.h"

//==============================================================================
// Runs every JUCE UnitTest in the "MBox" category. Pass a test name to run only that test.
// Returns the number of failures, so CTest reports them.
//
// The plugin scanner tests start this executable again as a scanner worker: it then serves
// the scan until the test is done with it.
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

    juce::UnitTestRunner runner;
    runner.setAssertOnFailure (false);

    if (argc > 1)
    {
        for (auto* test : juce::UnitTest::getTestsInCategory ("MBox"))
            if (test->getName() == argv[1])
                runner.runTests ({ test });
    }
    else
    {
        runner.runTestsInCategory ("MBox");
    }

    int failures = 0;

    for (int i = 0; i < runner.getNumResults(); ++i)
        failures += runner.getResult (i)->failures;

    std::printf ("\n%d test group(s), %d failure(s)\n", runner.getNumResults(), failures);
    return failures;
}
