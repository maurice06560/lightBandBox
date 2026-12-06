#pragma once

#include "MBoxLoopbackProbe.h"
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
    // physical inputs and outputs, at 44100 Hz and the saved (or a 64-sample) buffer size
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

    // The buffer size asked for when the device was last opened: the saved one, or
    // preferredBufferSize (64). The device may run another one (see getCurrentDeviceSettings()).
    // 0 without a device.
    int getRequestedBufferSize() const noexcept  { return m_nullDevice != nullptr ? 0 : m_requestedBufferSize; }

    //==========================================================================
    // Callback telemetry. Every block (device callback or null device) is timed around the
    // renderer with a monotonic clock; the audio thread only writes atomics. Figures over a
    // window are published once about a second of audio has been processed.

    struct Performance
    {
        bool m_device { false };          // a real device runs (false: the null device)
        double m_sampleRate { 0.0 };
        int m_bufferSize { 0 };           // the device's buffer (the null device's chunk: 256)
        int m_requestedBufferSize { 0 };  // 0 for the null device
        int m_inputLatency { 0 };         // as the driver reports them, in samples (0 for the null device)
        int m_outputLatency { 0 };
        // The last window (about 1 s of audio). m_windowValid is false until the first one ends.
        bool m_windowValid { false };
        double m_callbackMeanUs { 0.0 };  // microseconds per block
        double m_callbackMaxUs { 0.0 };
        double m_load { 0.0 };            // time spent / audio time, over the window (1.0 = the whole period)
        double m_peakLoad { 0.0 };        // the highest single block's load in the window
        // Since the device opened (or resetPerformance())
        double m_allTimeMaxUs { 0.0 };
        juce::int64 m_overruns { 0 };     // blocks that took longer than their own duration
        juce::int64 m_blocks { 0 };       // blocks processed
        int m_driverXruns { -1 };         // the driver's own count; -1 when it doesn't report one (CoreAudio, ALSA)
        int m_juceXruns { 0 };            // AudioDeviceManager::getXRunCount(): the driver's count plus JUCE's estimate
        double m_cpuUsage { 0.0 };        // AudioDeviceManager::getCpuUsage(), 0 to 1 (0 for the null device)
        // Live strips in parallel (MBoxRenderer::startLivePool): the pool's threads now (the audio
        // thread included; 1: serial) and the workers in the device's audio workgroup; over the
        // last window, the share of the live stages run on the pool and of the live jobs the
        // workers took (both 0 to 1)
        int m_liveThreads { 1 };
        int m_liveWorkgroupThreads { 0 };
        double m_liveParallelShare { 0.0 };
        double m_liveWorkerShare { 0.0 };
    };

    // Message thread
    Performance getPerformance() const;

    // Message thread. Restarts the figures counted since the device opened: the all-time
    // maximum, the overruns, the block count and the xrun counts.
    void resetPerformance();

    //==========================================================================
    // Loopback latency measurement (see MBoxLoopbackProbe). Message thread.

    // Plays a burst train on an output and records an input (0-based channels) for about a
    // second. Fails when no real device is open, a channel doesn't exist, or a measurement runs.
    juce::Result startLoopbackMeasurement (int outputChannel, int inputChannel);
    bool isMeasuringLoopback() const noexcept  { return m_loopbackActive; }
    // Abandons the measurement: the next takeLoopbackResult() reports this reason
    void cancelLoopbackMeasurement (const juce::String& reason);

    struct LoopbackOutcome
    {
        bool m_ok { false };
        juce::String m_message;           // why it failed, or a summary
        int m_outputChannel { 0 };        // 0-based
        int m_inputChannel { 0 };
        double m_sampleRate { 0.0 };
        int m_bufferSize { 0 };
        int m_reportedSamples { 0 };      // the driver's input + output latency
        MBoxLoopback::Detection m_detection;
    };

    // Call regularly (the 50 ms timer). Once the measurement in progress has ended (captured
    // and analysed, timed out after loopbackTimeoutMs, cancelled, or interrupted by a device
    // restart or loss), returns its outcome, once.
    std::optional<LoopbackOutcome> takeLoopbackResult();

    // A measurement that hasn't captured its second of audio after this long fails
    static constexpr double loopbackTimeoutMs = 2000.0;

    //==========================================================================
    // Audio thread: one block, as the device callback and the null device run it: the
    // renderer, then the loopback probe, timed for the telemetry. Public so tests can drive
    // it without a device. Never allocates, locks or logs.
    void processBlock (const float* const* inputs, int numInputs, float* const* outputs, int numOutputs,
                       int numSamples) noexcept MBOX_NONBLOCKING;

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
                                           const juce::AudioIODeviceCallbackContext& context) MBOX_NONBLOCKING override;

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

    // Bookkeeping after a device opened: what was opened, not lost, the stall watchdog, the
    // telemetry restarted, and one log line with the actual settings and driver latencies
    void deviceOpened();

    // Audio thread: adds one block's duration to the telemetry
    void recordBlock (double durationUs, int numSamples) noexcept MBOX_NONBLOCKING;

    // Any thread except the audio thread: the telemetry's window and all-time figures start
    // again (the audio thread clears its window at its next block)
    void restartTelemetry() noexcept;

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

    // Telemetry. The window accumulates on the audio thread (only one thread renders at a
    // time: the null device stops before a device opens); the results are published in atomics.
    struct TelemetryWindow
    {
        double m_durationUs { 0.0 }, m_periodUs { 0.0 }, m_maxUs { 0.0 }, m_peakLoad { 0.0 };
        int m_blocks { 0 }, m_frames { 0 };
    };

    int m_requestedBufferSize { 0 };       // message thread
    TelemetryWindow m_window;              // audio thread
    juce::uint32 m_telemetryResetSeen { 0 };            // audio thread
    std::atomic<juce::uint32> m_telemetryResetRequest { 0 };
    std::atomic<bool> m_windowValid { false };
    std::atomic<double> m_windowMeanUs { 0.0 }, m_windowMaxUs { 0.0 }, m_windowLoad { 0.0 }, m_windowPeakLoad { 0.0 };
    std::atomic<double> m_allTimeMaxUs { 0.0 };
    std::atomic<juce::int64> m_overruns { 0 }, m_blocks { 0 };
    MBoxRenderer::LiveStats m_liveStatsAtWindowStart;   // audio thread
    std::atomic<double> m_windowLiveParallelShare { 0.0 }, m_windowLiveWorkerShare { 0.0 };
    int m_driverXrunBaseline { 0 }, m_juceXrunBaseline { 0 };   // message thread

    // Loopback measurement (message thread, except the probe's audio half)
    MBoxLoopbackProbe m_loopback;
    bool m_loopbackActive { false };
    std::optional<LoopbackOutcome> m_loopbackPending;   // its settings, until it ends
    double m_loopbackStartMs { 0.0 };
    juce::String m_loopbackCancelReason;
    std::atomic<bool> m_loopbackInterrupted { false };  // set when the device restarts

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxAudioEngine)
};
