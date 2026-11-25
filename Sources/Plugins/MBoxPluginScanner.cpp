#include "MBoxPluginScanner.h"

namespace
{
    constexpr const char* workerProcessId = "mboxpluginscanner";

    std::atomic<bool> workerSupported { false };

    // Requests are {format name, file or identifier}; replies are a <LIST> of PluginDescriptions
    juce::MemoryBlock makeRequest (const juce::String& formatName, const juce::String& fileOrIdentifier)
    {
        juce::MemoryBlock block;
        juce::MemoryOutputStream stream (block, false);
        stream.writeString (formatName);
        stream.writeString (fileOrIdentifier);
        stream.flush();
        return block;
    }

    juce::MemoryBlock makeReply (const juce::OwnedArray<juce::PluginDescription>& descriptions)
    {
        juce::XmlElement xml ("LIST");

        for (auto* description : descriptions)
            xml.addChildElement (description->createXml().release());

        const auto text = xml.toString();
        return { text.toRawUTF8(), text.getNumBytesAsUTF8() };
    }
}

//==============================================================================
// Worker
//==============================================================================
MBoxPluginScannerWorker::MBoxPluginScannerWorker()
{
    juce::addDefaultFormatsToManager (m_formats);
}

MBoxPluginScannerWorker::~MBoxPluginScannerWorker()
{
    cancelPendingUpdate();
}

bool MBoxPluginScannerWorker::isWorkerCommandLine (const juce::String& commandLine)
{
    return commandLine.contains ("--" + juce::String (workerProcessId) + ":");
}

std::unique_ptr<MBoxPluginScannerWorker> MBoxPluginScannerWorker::startIfWorker (const juce::String& commandLine)
{
    JUCE_ASSERT_MESSAGE_THREAD

    workerSupported = true;

    if (! isWorkerCommandLine (commandLine))
        return nullptr;

    std::unique_ptr<MBoxPluginScannerWorker> worker (new MBoxPluginScannerWorker());

    if (! worker->initialiseFromCommandLine (commandLine, workerProcessId))
        return nullptr;

    juce::Process::setDockIconVisible (false);
    return worker;
}

bool MBoxPluginScannerWorker::isSupported()
{
    return workerSupported;
}

// On the connection's thread. Most plugins must be created on the message thread; the few
// that need it unblocked during creation (AUv3) are created here.
void MBoxPluginScannerWorker::handleMessageFromCoordinator (const juce::MemoryBlock& message)
{
    if (message.isEmpty())
        return;

    juce::MemoryInputStream stream (message, false);
    const auto formatName = stream.readString();
    const auto identifier = stream.readString();

    juce::PluginDescription description;
    description.fileOrIdentifier = identifier;

    for (auto* format : m_formats.getFormats())
    {
        if (format->getName() == formatName && format->requiresUnblockedMessageThreadDuringCreation (description))
        {
            scanAndReply (message);
            return;
        }
    }

    {
        const std::lock_guard lock (m_mutex);
        m_pending.push (message);
    }

    triggerAsyncUpdate();
}

void MBoxPluginScannerWorker::handleConnectionLost()
{
    juce::JUCEApplicationBase::quit();
}

void MBoxPluginScannerWorker::handleAsyncUpdate()
{
    for (;;)
    {
        juce::MemoryBlock request;

        {
            const std::lock_guard lock (m_mutex);

            if (m_pending.empty())
                return;

            request = std::move (m_pending.front());
            m_pending.pop();
        }

        scanAndReply (request);
    }
}

void MBoxPluginScannerWorker::scanAndReply (const juce::MemoryBlock& request)
{
    juce::MemoryInputStream stream (request, false);
    const auto formatName = stream.readString();
    const auto identifier = stream.readString();

    juce::OwnedArray<juce::PluginDescription> found;

    for (auto* format : m_formats.getFormats())
        if (format->getName() == formatName)
            format->findAllTypesForFile (found, identifier);

    sendMessageToCoordinator (makeReply (found));
}

//==============================================================================
// Coordinator: owns one worker process. Its callbacks come on the connection's thread.
//==============================================================================
class MBoxOutOfProcessScanner::Coordinator final : private juce::ChildProcessCoordinator
{
public:
    Coordinator() = default;

    bool launch()
    {
        return launchWorkerProcess (juce::File::getSpecialLocation (juce::File::currentExecutableFile), workerProcessId);
    }

    using juce::ChildProcessCoordinator::sendMessageToWorker;

    enum class State { waiting, gotReply, connectionLost };

    // Waits up to 50 ms for the reply to the last request
    State waitForReply (std::unique_ptr<juce::XmlElement>& reply)
    {
        std::unique_lock lock (m_mutex);

        if (! m_condition.wait_for (lock, std::chrono::milliseconds (50), [this] { return m_gotReply || m_connectionLost; }))
            return State::waiting;

        if (m_connectionLost)
            return State::connectionLost;

        m_gotReply = false;
        reply = std::move (m_reply);
        return State::gotReply;
    }

private:
    void handleMessageFromWorker (const juce::MemoryBlock& message) override
    {
        const std::lock_guard lock (m_mutex);
        m_reply = juce::parseXML (message.toString());
        m_gotReply = true;
        m_condition.notify_one();
    }

    void handleConnectionLost() override
    {
        const std::lock_guard lock (m_mutex);
        m_connectionLost = true;
        m_condition.notify_one();
    }

    std::mutex m_mutex;
    std::condition_variable m_condition;
    std::unique_ptr<juce::XmlElement> m_reply;
    bool m_gotReply { false };
    bool m_connectionLost { false };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (Coordinator)
};

//==============================================================================
// Scanner
//==============================================================================
MBoxOutOfProcessScanner::MBoxOutOfProcessScanner()  = default;
MBoxOutOfProcessScanner::~MBoxOutOfProcessScanner() = default;

bool MBoxOutOfProcessScanner::findPluginTypesFor (juce::AudioPluginFormat& format,
                                                  juce::OwnedArray<juce::PluginDescription>& result,
                                                  const juce::String& fileOrIdentifier)
{
    // A fresh worker is tried once after a crash, which may have come from an earlier plugin
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        switch (scanInWorker (format.getName(), fileOrIdentifier, result))
        {
            case Outcome::found:      return true;
            case Outcome::cancelled:  return true;  // not a crash: don't blacklist it
            case Outcome::noWorker:   return true;
            case Outcome::crashed:    break;
        }

        juce::Logger::writeToLog ("MBoxOutOfProcessScanner: the scanner process stopped while loading " + fileOrIdentifier);
        m_coordinator.reset();
    }

    return false;
}

void MBoxOutOfProcessScanner::scanFinished()
{
    m_coordinator.reset();
    m_failedToStart = false;
}

MBoxOutOfProcessScanner::Outcome MBoxOutOfProcessScanner::scanInWorker (const juce::String& formatName,
                                                                        const juce::String& fileOrIdentifier,
                                                                        juce::OwnedArray<juce::PluginDescription>& result)
{
    if (m_coordinator == nullptr)
    {
        m_coordinator = std::make_unique<Coordinator>();

        if (! m_coordinator->launch())
        {
            juce::Logger::writeToLog ("MBoxOutOfProcessScanner: can't start the scanner process");
            m_coordinator.reset();
            m_failedToStart = true;
            return Outcome::noWorker;
        }
    }

    if (! m_coordinator->sendMessageToWorker (makeRequest (formatName, fileOrIdentifier)))
        return Outcome::crashed;

    // No time limit: a plugin may show a licence dialog in the worker and wait for the user
    for (;;)
    {
        if (juce::Thread::currentThreadShouldExit())
            return Outcome::cancelled;

        std::unique_ptr<juce::XmlElement> reply;

        switch (m_coordinator->waitForReply (reply))
        {
            case Coordinator::State::waiting:
                continue;

            case Coordinator::State::connectionLost:
                return Outcome::crashed;

            case Coordinator::State::gotReply:
                if (reply != nullptr)
                {
                    for (auto* item : reply->getChildIterator())
                    {
                        auto description = std::make_unique<juce::PluginDescription>();

                        if (description->loadFromXml (*item))
                            result.add (std::move (description));
                    }
                }

                return Outcome::found;
        }
    }
}
