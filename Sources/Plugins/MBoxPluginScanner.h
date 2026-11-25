#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

//==============================================================================
// Out-of-process plugin scanning.
//
// Scanning loads every installed plugin, and some of them crash, either while loading or
// later, from a callback they leave queued on the message thread after being destroyed (seen
// with Neural DSP's Archetype Gojira X AU). So the plugins are loaded in a worker process: a
// second copy of the app's own executable, started with a special command line. A crash there
// only costs that plugin.
//
// The app must make this possible: at the very start of its JUCEApplication::initialise(), it
// calls MBoxPluginScannerWorker::startIfWorker() and, when that returns a worker, keeps it and
// does nothing else (no window, no MBoxCoreAudio). The worker quits the app when its
// coordinator goes away. moreThanOneInstanceAllowed() must also return true for the worker's
// command line (see isWorkerCommandLine()). An app that never calls startIfWorker() (the rack
// app, the tests) can't scan.
//==============================================================================
class MBoxPluginScannerWorker final : private juce::ChildProcessWorker,
                                      private juce::AsyncUpdater
{
public:
    ~MBoxPluginScannerWorker() override;

    // Whether this command line starts a scanner worker, for moreThanOneInstanceAllowed(),
    // which runs before initialise(). Use juce::JUCEApplicationBase::getCommandLineParameters().
    static bool isWorkerCommandLine (const juce::String& commandLine);

    // Message thread, at app startup. Returns a worker when this process was started as one
    // (it then hides the Dock icon on macOS), nullptr otherwise. Either way, it records that
    // this app can run workers, which scanning needs.
    static std::unique_ptr<MBoxPluginScannerWorker> startIfWorker (const juce::String& commandLine);

    // Whether startIfWorker() was called in this process
    static bool isSupported();

private:
    MBoxPluginScannerWorker();

    void handleMessageFromCoordinator (const juce::MemoryBlock& message) override;
    void handleConnectionLost() override;
    void handleAsyncUpdate() override;

    void scanAndReply (const juce::MemoryBlock& request);

    juce::AudioPluginFormatManager m_formats;
    std::mutex m_mutex;
    std::queue<juce::MemoryBlock> m_pending;  // requests waiting for the message thread

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxPluginScannerWorker)
};

//==============================================================================
// The KnownPluginList scanner that sends each plugin file to a worker process and reads back
// its descriptions. The worker is started on first use and kept for the next files. When it
// dies, the file is tried once more in a fresh worker (the crash may come from a plugin
// scanned before), and only then reported as crashed, which blacklists it.
//
// Called from the thread that runs the scan; gives up (without blacklisting) when that thread
// is a juce::Thread asked to exit.
//==============================================================================
class MBoxOutOfProcessScanner final : public juce::KnownPluginList::CustomScanner
{
public:
    MBoxOutOfProcessScanner();
    ~MBoxOutOfProcessScanner() override;

    bool findPluginTypesFor (juce::AudioPluginFormat& format, juce::OwnedArray<juce::PluginDescription>& result,
                             const juce::String& fileOrIdentifier) override;
    void scanFinished() override;

    // Whether the worker process couldn't be started at all. The files tried meanwhile are
    // not blacklisted, and the scan should stop.
    bool failedToStartWorker() const noexcept  { return m_failedToStart; }

private:
    class Coordinator;

    enum class Outcome { found, crashed, cancelled, noWorker };
    Outcome scanInWorker (const juce::String& formatName, const juce::String& fileOrIdentifier,
                          juce::OwnedArray<juce::PluginDescription>& result);

    std::unique_ptr<Coordinator> m_coordinator;
    std::atomic<bool> m_failedToStart { false };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxOutOfProcessScanner)
};
