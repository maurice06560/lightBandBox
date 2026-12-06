#include "MBoxAudioEngine.h"

//==============================================================================
// Retrieve the information about an audio interface: the exact # of input and output
// channels instead of forcing 2 inputs and 2 outputs
//
// Force the sample rate to 44100Hz (a device that doesn't support it is refused)
// Force the buffer of sample per callback to 32, or the requested size (if the interface supports it)
//==============================================================================
namespace
{
    constexpr int preferredBufferSize = 32;

    // A device open but silent this long has stopped: it's handled as lost
    constexpr double stalledDeviceMs = 3000.0;

    // JUCE's name for the ASIO device type (juce_ASIO_windows.cpp)
    const juce::String asioTypeName { "ASIO" };

    juce::String getDeviceName (const juce::String& inputName, const juce::String& outputName)
    {
        return outputName.isNotEmpty() ? outputName : inputName;
    }

    juce::String unsupportedRateMessage (const juce::String& deviceName)
    {
        return deviceName + " doesn't support " + juce::String (supportedSampleRate, 0) + " Hz";
    }

    // The same type and devices (the buffer size aside)
    bool isSameDevice (const MBoxDeviceSettings& a, const MBoxDeviceSettings& b)
    {
        return a.m_typeName == b.m_typeName && a.m_inputDeviceName == b.m_inputDeviceName
               && a.m_outputDeviceName == b.m_outputDeviceName;
    }

    // The setup to open a device with, plus the channel counts to request.
    struct PreferredDeviceSetup
    {
        juce::AudioDeviceManager::AudioDeviceSetup setup;
        int numInputChannels  = 0;
        int numOutputChannels = 0;
    };

    // Returns the name of the type's default device in the given direction. The name list must not be empty.
    juce::String getDefaultDeviceName (juce::AudioIODeviceType& type, const juce::StringArray& names, bool forInput)
    {
        const auto index = type.getDefaultDeviceIndex (forInput);
        return names[juce::isPositiveAndBelow (index, names.size()) ? index : 0];
    }

    // Probes a device without leaving it open. Empty names mean the type's default devices.
    // Returns the device's names and channel counts, 44100 Hz, and the requested buffer size
    // where the device supports it. Returns nothing, with an error, when the device can't be
    // created or doesn't support 44100 Hz (the engine, the plugins and the WAVs all run at
    // that rate: another one would play the show at the wrong speed and pitch).
    std::optional<PreferredDeviceSetup> probeDevice (juce::AudioIODeviceType& type, juce::String inputName,
                                                     juce::String outputName, int bufferSize, juce::String& error)
    {
        type.scanForDevices();
        const auto inputNames  = type.getDeviceNames (true);
        const auto outputNames = type.getDeviceNames (false);

        if (inputName.isEmpty() && ! inputNames.isEmpty())
            inputName = getDefaultDeviceName (type, inputNames, true);

        if (outputName.isEmpty() && ! outputNames.isEmpty())
            outputName = getDefaultDeviceName (type, outputNames, false);

        if (inputName.isEmpty() && outputName.isEmpty())
        {
            error = "No " + type.getTypeName() + " audio device found";
            return std::nullopt;
        }

        std::unique_ptr<juce::AudioIODevice> device (type.createDevice (outputName, inputName));

        if (device == nullptr)
        {
            error = "Can't open the device " + getDeviceName (inputName, outputName);
            return std::nullopt;
        }

        if (! device->getAvailableSampleRates().contains (supportedSampleRate))
        {
            error = unsupportedRateMessage (getDeviceName (inputName, outputName));
            juce::Logger::writeToLog ("MBoxAudioEngine: " + error);
            return std::nullopt;
        }

        PreferredDeviceSetup preferred;
        preferred.setup.inputDeviceName  = inputName;
        preferred.setup.outputDeviceName = outputName;
        preferred.setup.sampleRate       = supportedSampleRate;
        preferred.numInputChannels       = device->getInputChannelNames().size();
        preferred.numOutputChannels      = device->getOutputChannelNames().size();

        const auto wantedBufferSize = bufferSize > 0 ? bufferSize : preferredBufferSize;

        if (device->getAvailableBufferSizes().contains (wantedBufferSize))
            preferred.setup.bufferSize = wantedBufferSize;
        else
            juce::Logger::writeToLog ("MBoxAudioEngine: device does not support " + juce::String (wantedBufferSize)
                                      + "-sample buffers, using the device default");

        return preferred;
    }

    // Probes the system's default audio device, of the type AudioDeviceManager::initialise()
    // opens: the current type if it has devices, otherwise the first type that has one
    std::optional<PreferredDeviceSetup> getPreferredDeviceSetup (juce::AudioDeviceManager& deviceManager, juce::String& error)
    {
        const auto hasDevices = [] (juce::AudioIODeviceType& type)
        {
            type.scanForDevices();
            return ! type.getDeviceNames (true).isEmpty() || ! type.getDeviceNames (false).isEmpty();
        };

        const auto& types = deviceManager.getAvailableDeviceTypes();

        if (auto* current = deviceManager.getCurrentDeviceTypeObject(); current != nullptr && hasDevices (*current))
            return probeDevice (*current, {}, {}, 0, error);

        for (auto* type : types)
            if (hasDevices (*type))
                return probeDevice (*type, {}, {}, 0, error);

        error = "No audio device found";
        return std::nullopt;
    }
}

//==============================================================================
// Write engine information
//==============================================================================
void MBoxAudioEngine::writeAudioEngineSetupToLogs()
{
    const auto setup = m_deviceManager.getAudioDeviceSetup();
    juce::Logger::writeToLog("MBoxAudioEngine: input device: " + setup.inputDeviceName);
    juce::Logger::writeToLog("MBoxAudioEngine: output device: " + setup.outputDeviceName);

    auto* device = m_deviceManager.getCurrentAudioDevice();

    if (device == nullptr)
    {
        juce::Logger::writeToLog("MBoxAudioEngine: no audio device is open");
        return;
    }

    juce::Logger::writeToLog("MBoxAudioEngine: sample rate: " + juce::String (device->getCurrentSampleRate(), 1) + " Hz");
    juce::Logger::writeToLog("MBoxAudioEngine: buffer size: " + juce::String (device->getCurrentBufferSizeSamples()) + " samples");

    juce::StringArray bufferSizeNames;

    for (const auto size : device->getAvailableBufferSizes())
        bufferSizeNames.add (juce::String (size));

    juce::Logger::writeToLog("MBoxAudioEngine: supported buffer sizes: " + bufferSizeNames.joinIntoString (", ") + " samples");

    juce::StringArray sampleRateNames;

    for (const auto rate : device->getAvailableSampleRates())
        sampleRateNames.add (juce::String (rate, 0));

    juce::Logger::writeToLog("MBoxAudioEngine: supported sample rates: " + sampleRateNames.joinIntoString (", ") + " Hz");
    juce::Logger::writeToLog("MBoxAudioEngine: input channels: " + juce::String (device->getActiveInputChannels().countNumberOfSetBits()));
    juce::Logger::writeToLog("MBoxAudioEngine: output channels: " + juce::String (device->getActiveOutputChannels().countNumberOfSetBits()));
}

//==============================================================================
// A thread standing in for an audio device: it calls the renderer with one chunk of silent
// input every chunk duration, so playback advances in real time without hardware
//==============================================================================
class MBoxAudioEngine::NullDevice final : private juce::Thread
{
public:
    explicit NullDevice (MBoxRenderer& renderer)
        : juce::Thread ("MBox null audio device"), m_renderer (renderer)
    {
        m_renderer.prepare (supportedSampleRate);
        m_inputs.setSize (2, MBoxRenderer::maxChunkSize);
        m_outputs.setSize (numberOfMixBus * 2, MBoxRenderer::maxChunkSize);
        m_inputs.clear();
        startThread (juce::Thread::Priority::high);
    }

    ~NullDevice() override
    {
        stopThread (2000);
    }

private:
    void run() override
    {
        const auto chunkMs = 1000.0 * MBoxRenderer::maxChunkSize / supportedSampleRate;
        auto nextTime = juce::Time::getMillisecondCounterHiRes();

        while (! threadShouldExit())
        {
            m_renderer.process (m_inputs.getArrayOfReadPointers(), m_inputs.getNumChannels(),
                                m_outputs.getArrayOfWritePointers(), m_outputs.getNumChannels(),
                                MBoxRenderer::maxChunkSize);

            nextTime += chunkMs;
            const auto waitMs = nextTime - juce::Time::getMillisecondCounterHiRes();

            if (waitMs > 0)
                wait ((int) std::ceil (waitMs));
            else
                nextTime = juce::Time::getMillisecondCounterHiRes();  // fell behind: don't try to catch up
        }
    }

    MBoxRenderer& m_renderer;
    juce::AudioBuffer<float> m_inputs, m_outputs;
};

//==============================================================================
// MBoxAudioEngine contructor and destructor
//==============================================================================
MBoxAudioEngine::MBoxAudioEngine()
{
    // Registered before any device opens, whichever way it's opened (initialise or setDevice)
    m_deviceManager.addAudioCallback (this);
    m_deviceManager.addChangeListener (this);
}

MBoxAudioEngine::~MBoxAudioEngine()
{
    m_onDeviceLost = nullptr;
    m_deviceManager.removeChangeListener (this);
    cancelPendingUpdate();
    m_nullDevice.reset();
    m_deviceManager.removeAudioCallback (this);
    m_deviceManager.closeAudioDevice();
}

void MBoxAudioEngine::startWithoutDevice()
{
    if (m_nullDevice != nullptr)
        return;

    // Never two threads rendering
    if (m_deviceManager.getCurrentAudioDevice() != nullptr)
        m_deviceManager.closeAudioDevice();

    m_sampleRate = supportedSampleRate;
    m_nullDevice = std::make_unique<NullDevice> (m_renderer);
}

//==============================================================================
// Initialize device manager: the saved device first, then the system default
//==============================================================================
juce::Result MBoxAudioEngine::initialise (const MBoxDeviceSettings& savedSettings)
{
    const auto result = openSavedDevice (savedSettings, true);

    if (result.failed())
    {
        juce::Logger::writeToLog ("MBoxAudioEngine: [Engine initialization]: ERROR - " + result.getErrorMessage());
        m_deviceLost = true;
        return result;
    }

    juce::Logger::writeToLog ("MBoxAudioEngine: [Engine initialization]: SUCCESS");
    return result;
}

juce::Result MBoxAudioEngine::reconnect (const MBoxDeviceSettings& savedSettings)
{
    return openSavedDevice (savedSettings, false);
}

juce::Result MBoxAudioEngine::openSavedDevice (const MBoxDeviceSettings& savedSettings, bool fallBackToDefault)
{
    // Lists the device types, which opening needs, without opening anything
    m_deviceManager.getAvailableDeviceTypes();

    auto result = juce::Result::ok();

    if (! savedSettings.isSystemDefault())
    {
        result = openSettings (savedSettings);

        if (result.failed() && fallBackToDefault)
        {
            juce::Logger::writeToLog ("MBoxAudioEngine: saved device unavailable (" + result.getErrorMessage()
                                      + "), using the system default");
            result = openDefaultDevice();
        }
    }
    else
    {
        result = openDefaultDevice();
    }

    if (result.failed())
        startWithoutDevice();

    return result;
}

juce::Result MBoxAudioEngine::openDefaultDevice()
{
    // On Windows the first device type is usually shared-mode WASAPI, with far more latency
    // than ASIO: an ASIO device comes first when there is one
    if (getAvailableDeviceTypes().contains (asioTypeName))
    {
        MBoxDeviceSettings asio;
        asio.m_typeName = asioTypeName;

        if (const auto result = openSettings (asio); result.wasOk())
            return result;
        else
            juce::Logger::writeToLog ("MBoxAudioEngine: no ASIO device (" + result.getErrorMessage() + "), trying the other types");

        // The type is ASIO now: try the others in their order, each with its default device
        juce::String firstError;

        for (const auto& typeName : getAvailableDeviceTypes())
        {
            if (typeName == asioTypeName)
                continue;

            MBoxDeviceSettings settings;
            settings.m_typeName = typeName;
            const auto result = openSettings (settings);

            if (result.wasOk())
                return result;

            if (firstError.isEmpty())
                firstError = result.getErrorMessage();
        }

        return juce::Result::fail (firstError.isNotEmpty() ? firstError : juce::String ("No audio device found"));
    }

    // Don't guess the number of inputs and outputs of the audio interface. Retrieve the
    // correct numbers from the default device, and open that device with the preferred
    // settings in one step so the hardware is only opened once.
    juce::String error;
    const auto preferred = getPreferredDeviceSetup (m_deviceManager, error);

    if (! preferred.has_value())
        return juce::Result::fail (error);

    m_nullDevice.reset();

    const auto startupError = m_deviceManager.initialise (preferred->numInputChannels,
                                                          preferred->numOutputChannels,
                                                          nullptr,
                                                          true,
                                                          juce::String(),
                                                          &preferred->setup);

    if (startupError.isNotEmpty())
    {
        m_deviceManager.closeAudioDevice();
        return juce::Result::fail (startupError);
    }

    if (const auto rate = checkSampleRate(); rate.failed())
        return rate;

    deviceOpened();
    return juce::Result::ok();
}

//==============================================================================
// Devices
//==============================================================================
juce::StringArray MBoxAudioEngine::getAvailableDeviceTypes()
{
    juce::StringArray names;

    for (auto* type : m_deviceManager.getAvailableDeviceTypes())
        names.add (type->getTypeName());

    return names;
}

juce::StringArray MBoxAudioEngine::getAvailableDeviceNames (const juce::String& typeName, bool forInput)
{
    for (auto* type : m_deviceManager.getAvailableDeviceTypes())
    {
        if (type->getTypeName() == typeName)
        {
            type->scanForDevices();
            return type->getDeviceNames (forInput);
        }
    }

    return {};
}

MBoxDeviceSettings MBoxAudioEngine::getCurrentDeviceSettings() const
{
    MBoxDeviceSettings settings;
    auto* device = m_deviceManager.getCurrentAudioDevice();

    if (device == nullptr)
        return settings;

    const auto setup = m_deviceManager.getAudioDeviceSetup();
    settings.m_typeName = m_deviceManager.getCurrentAudioDeviceType();
    settings.m_inputDeviceName = setup.inputDeviceName;
    settings.m_outputDeviceName = setup.outputDeviceName;
    settings.m_bufferSize = device->getCurrentBufferSizeSamples();
    return settings;
}

juce::StringArray MBoxAudioEngine::getChannelNames (bool input) const
{
    if (auto* device = m_deviceManager.getCurrentAudioDevice(); device != nullptr && m_nullDevice == nullptr)
        return input ? device->getInputChannelNames() : device->getOutputChannelNames();

    juce::StringArray names;

    for (int channel = 1; channel <= (input ? 2 : numberOfMixBus * 2); ++channel)
        names.add ((input ? "Input " : "Output ") + juce::String (channel));

    return names;
}

juce::Array<int> MBoxAudioEngine::getAvailableBufferSizes() const
{
    if (auto* device = m_deviceManager.getCurrentAudioDevice())
        return device->getAvailableBufferSizes();

    return {};
}

double MBoxAudioEngine::getSampleRate() const
{
    return m_sampleRate.load();
}

juce::Result MBoxAudioEngine::setDevice (const MBoxDeviceSettings& settings)
{
    const auto previous = getCurrentDeviceSettings();   // empty names on the null device
    const auto result = openSettings (settings);

    if (result.wasOk())
        return result;

    // Never left without audio: the previous device again, or else the null device
    if (previous.isSystemDefault())
    {
        startWithoutDevice();
    }
    else if (! isSameDevice (getCurrentDeviceSettings(), previous) || checkSampleRate().failed())
    {
        if (const auto restored = openSettings (previous); restored.failed())
            handleDeviceLost (getDeviceName (previous.m_inputDeviceName, previous.m_outputDeviceName)
                              + " couldn't be opened again: " + restored.getErrorMessage());
    }

    return result;
}

juce::Result MBoxAudioEngine::setBufferSize (int bufferSize)
{
    auto* device = m_deviceManager.getCurrentAudioDevice();

    if (device == nullptr || m_nullDevice != nullptr)
        return juce::Result::fail ("No audio device is open");

    if (! device->getAvailableBufferSizes().contains (bufferSize))
        return juce::Result::fail ("The device doesn't support " + juce::String (bufferSize) + "-sample buffers");

    const auto previous = m_deviceManager.getAudioDeviceSetup();
    auto setup = previous;
    setup.bufferSize = bufferSize;
    auto error = m_deviceManager.setAudioDeviceSetup (setup, true);

    if (error.isEmpty())
        if (const auto rate = checkSampleRate(); rate.failed())
            error = rate.getErrorMessage();

    if (error.isEmpty())
    {
        deviceOpened();
        return juce::Result::ok();
    }

    // A failed restart can leave the device closed: back to the previous buffer size
    if (m_deviceManager.getCurrentAudioDevice() == nullptr || checkSampleRate().failed())
    {
        const auto restoreError = m_deviceManager.setAudioDeviceSetup (previous, true);

        if (restoreError.isNotEmpty() || checkSampleRate().failed())
            handleDeviceLost (getDeviceName (previous.inputDeviceName, previous.outputDeviceName)
                              + " stopped after a buffer size change: " + error);
        else
            deviceOpened();
    }

    return juce::Result::fail (error);
}

juce::Result MBoxAudioEngine::openSettings (const MBoxDeviceSettings& settings)
{
    // Stopped before anything opens: the device would otherwise render at the same time
    m_nullDevice.reset();

    if (settings.m_typeName.isNotEmpty() && settings.m_typeName != m_deviceManager.getCurrentAudioDeviceType())
    {
        if (! getAvailableDeviceTypes().contains (settings.m_typeName))
            return juce::Result::fail ("Unknown device type " + settings.m_typeName);

        m_deviceManager.setCurrentAudioDeviceType (settings.m_typeName, true);
    }

    return openDevice (settings.m_inputDeviceName, settings.m_outputDeviceName, settings.m_bufferSize);
}

juce::Result MBoxAudioEngine::openDevice (const juce::String& inputName, const juce::String& outputName, int bufferSize)
{
    m_nullDevice.reset();

    auto* type = m_deviceManager.getCurrentDeviceTypeObject();

    if (type == nullptr)
        return juce::Result::fail ("No audio device type available");

    if ((inputName.isNotEmpty() && ! type->getDeviceNames (true).contains (inputName))
        || (outputName.isNotEmpty() && ! type->getDeviceNames (false).contains (outputName)))
    {
        type->scanForDevices();

        if ((inputName.isNotEmpty() && ! type->getDeviceNames (true).contains (inputName))
            || (outputName.isNotEmpty() && ! type->getDeviceNames (false).contains (outputName)))
            return juce::Result::fail ("Device not connected: " + getDeviceName (inputName, outputName));
    }

    // ASIO drivers can only be opened once at a time, so the probe can't run while the
    // current device is open
    m_deviceManager.closeAudioDevice();

    juce::String probeError;
    const auto preferred = probeDevice (*type, inputName, outputName, bufferSize, probeError);

    if (! preferred.has_value())
        return juce::Result::fail (probeError);

    auto setup = preferred->setup;
    setup.useDefaultInputChannels = false;
    setup.useDefaultOutputChannels = false;
    setup.inputChannels.setRange (0, preferred->numInputChannels, true);
    setup.outputChannels.setRange (0, preferred->numOutputChannels, true);

    const auto error = m_deviceManager.setAudioDeviceSetup (setup, true);

    if (error.isNotEmpty())
    {
        m_deviceManager.closeAudioDevice();
        return juce::Result::fail (error);
    }

    if (const auto rate = checkSampleRate(); rate.failed())
        return rate;

    deviceOpened();
    return juce::Result::ok();
}

juce::Result MBoxAudioEngine::checkSampleRate()
{
    auto* device = m_deviceManager.getCurrentAudioDevice();

    if (device == nullptr)
        return juce::Result::fail ("No audio device is open");

    if (juce::approximatelyEqual (device->getCurrentSampleRate(), supportedSampleRate))
        return juce::Result::ok();

    const auto message = unsupportedRateMessage (device->getName()) + " (it runs at "
                         + juce::String (device->getCurrentSampleRate(), 0) + " Hz)";
    juce::Logger::writeToLog ("MBoxAudioEngine: " + message);
    m_deviceManager.closeAudioDevice();
    return juce::Result::fail (message);
}

void MBoxAudioEngine::deviceOpened()
{
    m_deviceLost = false;
    m_openedSettings = getCurrentDeviceSettings();
    m_lastCallbackCount = m_callbackCount.load();
    m_lastCallbackTimeMs = juce::Time::getMillisecondCounterHiRes();
    writeAudioEngineSetupToLogs();
}

//==============================================================================
// Device loss: the device failed, disappeared, was replaced or stopped
//==============================================================================
void MBoxAudioEngine::setDeviceLostCallback (std::function<void (const juce::String&)> callback)
{
    m_onDeviceLost = std::move (callback);
}

void MBoxAudioEngine::handleDeviceLost (const juce::String& reason)
{
    JUCE_ASSERT_MESSAGE_THREAD
    juce::Logger::writeToLog ("MBoxAudioEngine: audio device lost: " + reason + ". Running without a device");

    m_deviceManager.closeAudioDevice();
    startWithoutDevice();
    m_deviceLost = true;

    if (m_onDeviceLost != nullptr)
        m_onDeviceLost (reason);
}

void MBoxAudioEngine::checkDevice()
{
    checkDeviceState ({});

    if (m_nullDevice != nullptr || m_deviceManager.getCurrentAudioDevice() == nullptr)
        return;

    // The watchdog: callbacks that stopped without any notice (some drivers, when unplugged)
    const auto now = juce::Time::getMillisecondCounterHiRes();
    const auto count = m_callbackCount.load();

    if (count != m_lastCallbackCount)
    {
        m_lastCallbackCount = count;
        m_lastCallbackTimeMs = now;
    }
    else if (now - m_lastCallbackTimeMs > stalledDeviceMs)
    {
        handleDeviceLost (getDeviceName (m_openedSettings.m_inputDeviceName, m_openedSettings.m_outputDeviceName)
                          + " stopped processing audio");
    }
}

void MBoxAudioEngine::checkDeviceState (const juce::String& error)
{
    // The null device runs: nothing is supposed to be open
    if (m_nullDevice != nullptr)
        return;

    const auto openedName = getDeviceName (m_openedSettings.m_inputDeviceName, m_openedSettings.m_outputDeviceName);
    auto* device = m_deviceManager.getCurrentAudioDevice();

    if (device == nullptr)
    {
        handleDeviceLost (error.isNotEmpty() ? error : openedName + " was closed");
        return;
    }

    // When the open device disappears, JUCE opens the system default instead: not the device
    // the rig is wired to, nor with its channels
    if (! isSameDevice (getCurrentDeviceSettings(), m_openedSettings))
    {
        handleDeviceLost (openedName + " is no longer available (" + device->getName() + " was opened instead)");
        return;
    }

    if (! device->isOpen() || ! device->isPlaying())
    {
        handleDeviceLost (error.isNotEmpty() ? error : openedName + " stopped");
        return;
    }

    if (! juce::approximatelyEqual (device->getCurrentSampleRate(), supportedSampleRate))
    {
        handleDeviceLost (openedName + " restarted at " + juce::String (device->getCurrentSampleRate(), 0)
                          + " Hz: only " + juce::String (supportedSampleRate, 0) + " Hz is supported");
        return;
    }

    if (error.isNotEmpty())
        juce::Logger::writeToLog ("MBoxAudioEngine: the device reported an error and still runs: " + error);
}

void MBoxAudioEngine::changeListenerCallback (juce::ChangeBroadcaster*)
{
    checkDeviceState ({});
}

void MBoxAudioEngine::handleAsyncUpdate()
{
    juce::String error;

    {
        const juce::SpinLock::ScopedLockType lock (m_errorLock);
        std::swap (error, m_pendingError);
    }

    checkDeviceState (error);
}

//==============================================================================
// Main JUCE callback
//==============================================================================
void MBoxAudioEngine::audioDeviceIOCallbackWithContext (const float* const* inputChannelData,
                                                        int numInputChannels,
                                                        float* const* outputChannelData,
                                                        int numOutputChannels,
                                                        int numSamples,
                                                        const juce::AudioIODeviceCallbackContext&)
{
    m_callbackCount.fetch_add (1, std::memory_order_relaxed);
    m_renderer.process (inputChannelData, numInputChannels, outputChannelData, numOutputChannels, numSamples);
}

void MBoxAudioEngine::audioDeviceAboutToStart (juce::AudioIODevice* device)
{
    // Called before the first callback, and again whenever the device restarts (for example after a sample rate change)
    const auto sampleRate = device->getCurrentSampleRate();
    m_sampleRate = sampleRate;
    m_inputLatency = device->getInputLatencyInSamples();
    m_outputLatency = device->getOutputLatencyInSamples();
    m_renderer.prepare (sampleRate);

    // Another rate is refused, but a device can't be closed from its own callback: the
    // message thread checks it
    if (! juce::approximatelyEqual (sampleRate, supportedSampleRate))
        triggerAsyncUpdate();
}

void MBoxAudioEngine::audioDeviceStopped()
{
}

void MBoxAudioEngine::audioDeviceError (const juce::String& errorMessage)
{
    {
        const juce::SpinLock::ScopedLockType lock (m_errorLock);
        m_pendingError = errorMessage;
    }

    triggerAsyncUpdate();
}
