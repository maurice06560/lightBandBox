#pragma once

#include "MBoxEffectChain.h"
#include "../Model/MBoxBank.h"

class MBoxOutOfProcessScanner;

//==============================================================================
// Finds and creates the plugins used by effect chains.
//
// The list of installed plugins is built by scanning (done by the UI app, since scanning is
// slow) and saved to plugins.xml in the data folder. The rack app only reads that list.
// Scanning loads the plugins in a worker process (see MBoxPluginScanner.h), since some of them
// crash: a plugin that crashes there is blacklisted in the list.
//
// An MBoxEffect is matched against the list by format, name, manufacturer and unique id, so a
// data folder works on any computer where the same plugins are installed, wherever they are.
//
// Plugins are created on the message thread, which most VST3 and AU plugins expect. Loader
// threads use createChainFromLoaderThread(), which runs the creation there and waits.
//==============================================================================
class MBoxPluginHost
{
public:
    explicit MBoxPluginHost (const juce::File& pluginListFile);
    ~MBoxPluginHost();

    // Reads plugins.xml. A missing file gives an empty list.
    juce::Result loadPluginList();

    // Scans the default plugin folders of every supported format and saves the list. Plugins
    // crashed in an earlier scan are tried again. Fails when the app doesn't run scanner
    // workers (MBoxPluginScannerWorker::startIfWorker), or when the worker can't start.
    // Slow (seconds to minutes) and blocks the calling thread: prefer startScan().
    juce::Result scanForPlugins();

    // Message thread. The pluginName being scanned and the progress (0 to 1)
    using ScanProgress = std::function<void (const juce::String& pluginName, float progress)>;
    // Message thread. The scan's result and the plugins that crashed while loading
    using ScanFinished = std::function<void (const juce::Result& result, const juce::StringArray& crashedPlugins)>;

    // Message thread. Runs scanForPlugins() on a background thread, with callbacks on the
    // message thread (none after this host is deleted, which cancels the scan). Fails when a
    // scan is already running.
    juce::Result startScan (ScanProgress onProgress, ScanFinished onFinished);
    bool isScanning() const;

    juce::Array<juce::PluginDescription> getKnownPlugins() const;

    // Finds the installed plugin matching an effect. Falls back to the effect's own
    // identifier when the list has no match.
    juce::PluginDescription findDescription (const MBoxEffect& effect) const;

    // Message thread. Creates a plugin and restores its saved state.
    std::unique_ptr<juce::AudioPluginInstance> createInstance (const MBoxEffect& effect, double sampleRate,
                                                              int blockSize, juce::String& error);

    // Message thread. Creates every plugin of a chain (not yet prepared). Fails on the first
    // plugin that can't be created.
    std::unique_ptr<MBoxEffectChain> createChain (const std::vector<MBoxEffect>& effects, int numChannels,
                                                  double sampleRate, int blockSize, juce::String& error);

    // Any thread except the message thread: runs createChain on the message thread and waits
    // for it, checking shouldCancel (when given) about every 20 ms. Returns nullptr with an
    // error if the message thread doesn't answer in time, or with the error "Cancelled" as
    // soon as shouldCancel returns true: the message thread may be the one waiting for this
    // thread (MBoxCoreAudio's destructor waits for the loader). An abandoned job creates
    // nothing, and is skipped safely if this host is deleted before the message thread runs it.
    std::unique_ptr<MBoxEffectChain> createChainFromLoaderThread (const std::vector<MBoxEffect>& effects, int numChannels,
                                                                  double sampleRate, int blockSize, juce::String& error,
                                                                  const std::function<bool()>& shouldCancel = {});

private:
    class ScanThread;

    // Any thread. onProgress is called on that thread.
    juce::Result scan (const ScanProgress& onProgress, juce::StringArray& crashedPlugins);

    juce::File m_pluginListFile;
    juce::AudioPluginFormatManager m_formats;
    juce::KnownPluginList m_knownPlugins;
    MBoxOutOfProcessScanner* m_scanner { nullptr };  // owned by m_knownPlugins
    std::unique_ptr<ScanThread> m_scanThread;

    JUCE_DECLARE_WEAK_REFERENCEABLE (MBoxPluginHost)
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxPluginHost)
};
