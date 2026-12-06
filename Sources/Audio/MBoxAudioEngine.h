#pragma once

#include "MBoxRenderer.h"

#include <juce_audio_devices/juce_audio_devices.h>

// Owns the audio device and forwards every audio block to the renderer.
// The callbacks are implemented privately so only the AudioDeviceManager can call them.
// Every method except the callbacks must be called on the message thread.
//
// The engine always runs either a device or the null device (see startWithoutDevice()), and
// only at 44100 Hz: a device that can't run at that rate is refused. When the open device is
// lost (it fails, disappears, is replaced, stops calling back, or restarts at another rate),
// the engine closes it, runs the null device and reports it through the device lost callback;
// the owner can then try reconnect().
class MBoxAudioEngine final : private juce::AudioIODeviceCallback,
                              private juce::ChangeListener,
                              private juce::AsyncUpdater
{
public:
    MBoxAudioEngine();

    // Unregisters the callback before closing the device, so no callback can run on a
    // partly destroyed object.
    ~MBoxAudioEngine() override;

    // Opens the saved device when there is one and it's connected, otherwise the system's
    // default device (on Windows, an ASIO device first when there is one), with all of its
    // physical inputs and outputs, at 44100 Hz and the saved (or a 32-sample) buffer size
    // where supported.
    //
    // The hardware is opened only once: each device is probed first (without staying open)
    // to learn its real channel counts, and those counts and settings are opened in one call.
    // Requires the JUCE MessageManager to exist (see MBoxCoreAudio). Returns an error when no
    // device could be opened (none found, or none that runs at 44100 Hz); the engine then runs
    // the null device and isDeviceLost() is true.
    juce::Result initialise (const MBoxDeviceSettings& savedSettings);

    // After a device was lost: opens the saved device again (the system default when the
    // settings are the default). Unlike initialise(), never falls back to another device.
    // On failure the null device keeps running. Scans the devices, so call it every few
    // seconds at most.
    juce::Result reconnect (const MBoxDeviceSettings& savedSettings);

    // Runs the renderer from a background thread in real time, with silent inputs and
    // discarded outputs, as if a 2-in/6-out device were open. Used when there is no audio
    // device (tests, or a device failure), so the transport still moves and commands are
    // still consumed. Closes the device if one is open. Opening a real device with
    // setDevice() stops it.
    void startWithoutDevice();
    bool isRunningWithoutDevice() const noexcept  { return m_nullDevice != nullptr; }

    // True while the engine runs the null device because the device it should run is missing:
    // initialise() opened none, or the open device was lost. Cleared when a device opens.
    bool isDeviceLost() const noexcept  { return m_deviceLost; }

    // Called on the message thread, with the reason, each time the open device is lost (not
    // by initialise()). The engine already runs the null device then.
    void setDeviceLostCallback (std::function<void (const juce::String& reason)> callback);

    // Closes the device, starts the null device, sets isDeviceLost() and calls the device
    // lost callback. The engine calls it when it detects a loss; tests call it to simulate one.
    void handleDeviceLost (const juce::String& reason);

    // Call regularly (every few hundred ms or more often): treats a device that is open but
    // stopped calling back for a few seconds, or that is no longer open, as lost.
    void checkDevice();

    MBoxRenderer& getRenderer() noexcept  { return m_renderer; }

    //==========================================================================
    // Devices

    juce::StringArray getAvailableDeviceTypes();
    juce::StringArray getAvailableDeviceNames (const juce::String& typeName, bool forInput);

    // The open device, as it would be saved. Empty names when no device is open.
    MBoxDeviceSettings getCurrentDeviceSettings() const;
    juce::Array<int> getAvailableBufferSizes() const;
    // The names of the open device's input or output channels (the engine opens all of them).
    // Without a device: the null device's ("Input 1", "Input 2", "Output 1"...).
    juce::StringArray getChannelNames (bool input) const;
    double getSampleRate() const;
    // The open device's input and output latency in samples, as its driver reports them when
    // it starts (one buffer each included). 0 when running without a device. Any thread.
    int getInputLatency() const noexcept   { return m_nullDevice != nullptr ? 0 : m_inputLatency.load(); }
    int getOutputLatency() const noexcept  { return m_nullDevice != nullptr ? 0 : m_outputLatency.load(); }

    // Opens another device. Empty names mean the type's default devices, an empty type the
    // current type, and a buffer size of 0 the preferred one. Fails when the device can't be
    // opened or doesn't support 44100 Hz: the device open before is then opened again, or the
    // null device runs when that fails too (and that counts as losing the device).
    juce::Result setDevice (const MBoxDeviceSettings& settings);

    // Reopens the current device with another buffer size, which must be one it supports.
    // On failure the previous buffer size is restored; if even that fails, the device is lost.
    juce::Result setBufferSize (int bufferSize);

private:
    // Real-time audio thread entry point, called by the device for every block.
    // - inputChannelData / outputChannelData: one non-interleaved float array per active
    //   channel. A channel that wasn't enabled when the device was opened has a null
    //   pointer and must be skipped.
    // - numSamples: the number of frames per channel in this block. It can vary from one
    //   call to the next, and is not guaranteed to equal the requested buffer size.
    // Output buffers start with undefined contents, so every output channel must be fully
    // written (zeros for silence) before returning. Must not allocate, lock, log, or do
    // any file or network I/O.
    void audioDeviceIOCallbackWithContext (const float* const* inputChannelData,
                                           int numInputChannels,
                                           float* const* outputChannelData,
                                           int numOutputChannels,
                                           int numSamples,
                                           const juce::AudioIODeviceCallbackContext& context) override;

    // Called on a non-audio thread before the first callback, and again whenever the
    // device restarts (sample rate, buffer size or device change). Prepares the renderer
    // for the device's sample rate; a rate other than 44100 Hz is handled as a lost device,
    // later on the message thread.
    void audioDeviceAboutToStart (juce::AudioIODevice* device) override;

    // Called when the device stops or is closed.
    void audioDeviceStopped() override;

    // Any thread (some drivers call it from the audio thread). Checks the device later on the
    // message thread.
    void audioDeviceError (const juce::String& errorMessage) override;

    // Message thread: the device manager changed (a device opened or closed, the device list
    // changed). Checks the device.
    void changeListenerCallback (juce::ChangeBroadcaster*) override;

    // Message thread, after audioDeviceAboutToStart or audioDeviceError: checks the device
    void handleAsyncUpdate() override;

    // =============================================================================
    // Private additional methods
    // =============================================================================
    // Logs the open device's names, current and supported sample rates and buffer sizes,
    // and active channel counts. Must not be called from the audio thread.
    void writeAudioEngineSetupToLogs();

    // Opens the given device of the current type with all its channels at 44100 Hz. Stops the
    // null device first. Fails, with no device open, when that isn't possible.
    juce::Result openDevice (const juce::String& inputName, const juce::String& outputName, int bufferSize);

    // Switches to the settings' device type (when given), then openDevice()
    juce::Result openSettings (const MBoxDeviceSettings& settings);

    // The system's default device, at 44100 Hz
    juce::Result openDefaultDevice();

    // The saved device, then (when allowed) the system default. Starts the null device when
    // nothing opens.
    juce::Result openSavedDevice (const MBoxDeviceSettings& savedSettings, bool fallBackToDefault);

    // Fails, closing the device, when the open device doesn't run at 44100 Hz
    juce::Result checkSampleRate();

    // Bookkeeping after a device opened: what was opened, not lost, the stall watchdog
    void deviceOpened();

    // Message thread. Handles the loss of the open device, if it's lost: none open, closed,
    // stopped, replaced by another one (JUCE opens the default device when the open one
    // disappears), or running at another rate than 44100 Hz. error: the driver's message, if any.
    void checkDeviceState (const juce::String& error);

    // =============================================================================
    // Variables
    // =============================================================================
    class NullDevice;

    juce::AudioDeviceManager m_deviceManager;
    MBoxRenderer m_renderer;
    std::unique_ptr<NullDevice> m_nullDevice;

    std::atomic<double> m_sampleRate { 44100.0 }; // set in audioDeviceAboutToStart
    std::atomic<int> m_inputLatency { 0 }, m_outputLatency { 0 };   // likewise

    // Device loss (message thread, except where noted)
    bool m_deviceLost { false };
    MBoxDeviceSettings m_openedSettings;   // the device opened last: another one open means it was replaced
    std::function<void (const juce::String&)> m_onDeviceLost;
    std::atomic<juce::uint32> m_callbackCount { 0 };  // incremented by the audio thread
    juce::uint32 m_lastCallbackCount { 0 };
    double m_lastCallbackTimeMs { 0.0 };
    juce::SpinLock m_errorLock;
    juce::String m_pendingError;           // from audioDeviceError, guarded by m_errorLock

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxAudioEngine)
};
