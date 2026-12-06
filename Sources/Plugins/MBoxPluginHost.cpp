#include "MBoxPluginHost.h"

#include "MBoxPluginScanner.h"

//==============================================================================
// Runs one scan, then posts its result to the message thread
//==============================================================================
class MBoxPluginHost::ScanThread final : public juce::Thread
{
public:
    ScanThread (MBoxPluginHost& host, ScanProgress onProgress, ScanFinished onFinished)
        : juce::Thread ("MBox plugin scan"),
          m_host (host),
          m_onProgress (std::move (onProgress)),
          m_onFinished (std::move (onFinished))
    {
    }

    void run() override
    {
        const juce::WeakReference<MBoxPluginHost> host (&m_host);

        juce::StringArray crashed;
        const auto result = m_host.scan ([this, host] (const juce::String& pluginName, float progress)
        {
            juce::MessageManager::callAsync ([host, onProgress = m_onProgress, pluginName, progress]
            {
                if (host != nullptr && onProgress != nullptr)
                    onProgress (pluginName, progress);
            });
        }, crashed);

        if (threadShouldExit())
            return;

        juce::MessageManager::callAsync ([host, onFinished = m_onFinished, result, crashed]
        {
            if (host == nullptr)
                return;

            host->m_scanThread->waitForThreadToExit (-1);  // run() has nothing left to do
            host->m_scanThread.reset();

            if (onFinished != nullptr)
                onFinished (result, crashed);
        });
    }

private:
    MBoxPluginHost& m_host;
    ScanProgress m_onProgress;
    ScanFinished m_onFinished;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ScanThread)
};

//==============================================================================
MBoxPluginHost::MBoxPluginHost (const juce::File& pluginListFile)
    : m_pluginListFile (pluginListFile)
{
    // The formats with editors (not the headless ones), so the UI app can show plugin windows.
    // The rack app never opens one.
    juce::addDefaultFormatsToManager (m_formats);

    auto scanner = std::make_unique<MBoxOutOfProcessScanner>();
    m_scanner = scanner.get();
    m_knownPlugins.setCustomScanner (std::move (scanner));

    // Creates the weak reference's shared pointer now: other threads (the loader in
    // createChainFromLoaderThread, the scan thread) only read it then, which is thread-safe
    const juce::WeakReference<MBoxPluginHost> initialiseWeakReference (this);
}

MBoxPluginHost::~MBoxPluginHost()
{
    // The scanner gives up within 50 ms of being asked, even while a plugin loads in the worker
    if (m_scanThread != nullptr)
        m_scanThread->stopThread (10000);
}

juce::Result MBoxPluginHost::loadPluginList()
{
    m_knownPlugins.clear();

    if (! m_pluginListFile.existsAsFile())
        return juce::Result::ok();

    if (auto xml = juce::parseXML (m_pluginListFile))
    {
        m_knownPlugins.recreateFromXml (*xml);
        return juce::Result::ok();
    }

    return juce::Result::fail ("Can't read " + m_pluginListFile.getFullPathName());
}

//==============================================================================
// Scanning
//==============================================================================
juce::Result MBoxPluginHost::scanForPlugins()
{
    if (isScanning())
        return juce::Result::fail ("A plugin scan is already running");

    juce::StringArray crashed;
    return scan ([] (const juce::String&, float) {}, crashed);
}

juce::Result MBoxPluginHost::startScan (ScanProgress onProgress, ScanFinished onFinished)
{
    JUCE_ASSERT_MESSAGE_THREAD

    if (isScanning())
        return juce::Result::fail ("A plugin scan is already running");

    m_scanThread = std::make_unique<ScanThread> (*this, std::move (onProgress), std::move (onFinished));
    m_scanThread->startThread();
    return juce::Result::ok();
}

bool MBoxPluginHost::isScanning() const
{
    return m_scanThread != nullptr;
}

juce::Result MBoxPluginHost::scan (const ScanProgress& onProgress, juce::StringArray& crashedPlugins)
{
    if (! MBoxPluginScannerWorker::isSupported())
        return juce::Result::fail ("This app can't scan plugins (it doesn't run the scanner process)");

    // A rescan gives the plugins that crashed last time another chance (they may have been updated)
    m_knownPlugins.clearBlacklistedFiles();

    const auto formats = m_formats.getFormats();
    const auto deadMansPedal = m_pluginListFile.getSiblingFile ("plugins-dead-mans-pedal.txt");

    for (int i = 0; i < formats.size(); ++i)
    {
        auto& format = *formats[i];
        juce::PluginDirectoryScanner scanner (m_knownPlugins, format, format.getDefaultLocationsToSearch(), true, deadMansPedal);
        juce::String pluginName;

        for (bool more = true; more;)
        {
            onProgress (scanner.getNextPluginFileThatWillBeScanned(), ((float) i + scanner.getProgress()) / (float) formats.size());
            more = scanner.scanNextFile (true, pluginName);

            if (pluginName.isNotEmpty())
                juce::Logger::writeToLog ("MBoxPluginHost: scanned " + pluginName);

            pluginName.clear();

            if (m_scanner->failedToStartWorker())
                return juce::Result::fail ("Can't start the plugin scanner process");

            if (juce::Thread::currentThreadShouldExit())
                return juce::Result::fail ("The plugin scan was cancelled");
        }
    }

    for (const auto& file : m_knownPlugins.getBlacklistedFiles())
    {
        juce::Logger::writeToLog ("MBoxPluginHost: crashed while scanning " + file);
        crashedPlugins.add (file);
    }

    if (auto xml = m_knownPlugins.createXml(); xml == nullptr || ! xml->writeTo (m_pluginListFile))
        return juce::Result::fail ("Can't write " + m_pluginListFile.getFullPathName());

    return juce::Result::ok();
}

juce::Array<juce::PluginDescription> MBoxPluginHost::getKnownPlugins() const
{
    return m_knownPlugins.getTypes();
}

//==============================================================================
// Matching: the exact identity first, then name and manufacturer only (the unique id can
// change between plugin versions), then the stored identifier as is
//==============================================================================
juce::PluginDescription MBoxPluginHost::findDescription (const MBoxEffect& effect) const
{
    const auto types = m_knownPlugins.getTypes();

    for (const auto& type : types)
        if (type.pluginFormatName == effect.m_format && type.name == effect.m_name
            && type.manufacturerName == effect.m_manufacturer && type.uniqueId == effect.m_uniqueId)
            return type;

    for (const auto& type : types)
        if (type.pluginFormatName == effect.m_format && type.name == effect.m_name
            && type.manufacturerName == effect.m_manufacturer)
            return type;

    return effect.toDescription();
}

std::unique_ptr<juce::AudioPluginInstance> MBoxPluginHost::createInstance (const MBoxEffect& effect, double sampleRate,
                                                                          int blockSize, juce::String& error)
{
    JUCE_ASSERT_MESSAGE_THREAD

    auto instance = m_formats.createPluginInstance (findDescription (effect), sampleRate, blockSize, error);

    if (instance == nullptr)
    {
        error = "Can't load plugin " + effect.m_name + " (" + effect.m_format + "): " + error;
        return nullptr;
    }

    if (effect.m_state.getSize() > 0)
        instance->setStateInformation (effect.m_state.getData(), (int) effect.m_state.getSize());

    return instance;
}

std::unique_ptr<MBoxEffectChain> MBoxPluginHost::createChain (const std::vector<MBoxEffect>& effects, int numChannels,
                                                              double sampleRate, int blockSize, juce::String& error)
{
    auto chain = std::make_unique<MBoxEffectChain> (numChannels);

    for (const auto& effect : effects)
    {
        auto instance = createInstance (effect, sampleRate, blockSize, error);

        if (instance == nullptr)
            return nullptr;

        chain->addPlugin (std::move (instance), effect.m_bypassed);
    }

    return chain;
}

std::unique_ptr<MBoxEffectChain> MBoxPluginHost::createChainFromLoaderThread (const std::vector<MBoxEffect>& effects, int numChannels,
                                                                              double sampleRate, int blockSize, juce::String& error,
                                                                              const std::function<bool()>& shouldCancel)
{
    jassert (! juce::MessageManager::getInstance()->isThisTheMessageThread());

    // Chains without plugins need nothing from the message thread
    if (effects.empty())
        return std::make_unique<MBoxEffectChain> (numChannels);

    // Shared with the message-thread job, which may still run after this thread gave up
    struct Job
    {
        std::unique_ptr<MBoxEffectChain> m_chain;
        juce::String m_error;
        juce::WaitableEvent m_done;
        std::atomic<bool> m_abandoned { false };   // the caller no longer waits: create nothing
    };

    auto job = std::make_shared<Job>();
    const juce::WeakReference<MBoxPluginHost> host (this);

    const auto posted = juce::MessageManager::callAsync ([host, job, effects, numChannels, sampleRate, blockSize]
    {
        if (host == nullptr)
            job->m_error = "The plugin host was deleted";
        else if (! job->m_abandoned)
            job->m_chain = host->createChain (effects, numChannels, sampleRate, blockSize, job->m_error);

        job->m_done.signal();
    });

    if (! posted)
    {
        error = "The message thread isn't running: can't create plugins";
        return nullptr;
    }

    const auto giveUp = [&job, &error] (const juce::String& message) -> std::unique_ptr<MBoxEffectChain>
    {
        job->m_abandoned = true;
        error = message;
        return nullptr;
    };

    constexpr int sliceMs = 20, timeoutMs = 60000;
    const auto start = juce::Time::getMillisecondCounter();

    while (! job->m_done.wait (sliceMs))
    {
        if (shouldCancel != nullptr && shouldCancel())
            return giveUp ("Cancelled");

        if (juce::Time::getMillisecondCounter() - start >= (juce::uint32) timeoutMs)
            return giveUp ("Timed out waiting for the message thread to create plugins");
    }

    error = job->m_error;
    return std::move (job->m_chain);
}
