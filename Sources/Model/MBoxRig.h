#pragma once

#include "MBoxBank.h"

#include <juce_core/juce_core.h>

#include <array>
#include <utility>

//==============================================================================
// How one mix bus hears the click (metronome and count-in): its level in dB, and whether it
// plays there at all (a bus with m_on false never hears it). Whether the click sounds is set
// per song (MBoxSong::getMetronomeState()), for every bus.
//==============================================================================
struct MBoxClickSend
{
    double m_volume { 0.0 };
    bool m_on { true };
};

//==============================================================================
// The rack-wide part of a mix bus: where it goes and its master section. The per-song part
// (each track's volume, balance, mute, solo and inserts) is in MBoxSong.
// m_outputs holds 0-based output channels. The bus is mono when the second one is -1, and
// silent when the first one is -1.
//==============================================================================
class MBoxMixBus
{
public:
    explicit MBoxMixBus (const int id = 1);

    int getId() const noexcept  { return m_busId; }

    bool rename (const juce::String& name);
    juce::String getName() const;

    // Fails for channels below -1, or a second channel without a first one
    bool setOutputs (const std::pair<int, int>& outputs);
    std::pair<int, int> getOutputs() const;

    void setMasterVolume (double volumeDb) noexcept;
    double getMasterVolume() const noexcept  { return m_masterVolume; }
    void setMasterBalance (double balance) noexcept;
    double getMasterBalance() const noexcept  { return m_masterBalance; }
    // The click send: the bus's level of the song's click, and whether it hears it at all
    void setClickVolume (double volumeDb) noexcept;
    double getClickVolume() const noexcept  { return m_clickSend.m_volume; }
    void setClickOn (bool on) noexcept      { m_clickSend.m_on = on; }
    bool isClickOn() const noexcept         { return m_clickSend.m_on; }

    // Whether the live inputs bypass the master chain (off by default). For a monitor (in-ear)
    // mix with a latent master (a limiter's look-ahead, a linear-phase EQ): the master chain
    // then processes the recorded material (WAVs, clicks, the metronome) only, and the live
    // inputs join after it, so they get none of its latency and none of its processing. They
    // still get the bus's master volume and balance. Recorded material stays on the transport
    // position. Applied live with a 10 ms crossfade (MBoxCoreAudio::setLiveBypassesMaster).
    void setLiveBypassesMaster (bool bypass) noexcept  { m_liveBypassesMaster = bypass; }
    bool doesLiveBypassMaster() const noexcept         { return m_liveBypassesMaster; }

    std::vector<MBoxEffect>& getMasterEffectChain() noexcept              { return m_masterEffectChain; }
    const std::vector<MBoxEffect>& getMasterEffectChain() const noexcept  { return m_masterEffectChain; }

private:
    int m_busId { 1 };
    juce::String m_name;
    std::vector<MBoxEffect> m_masterEffectChain;
    double m_masterVolume { 0.0 };
    double m_masterBalance { 0.0 };
    std::pair<int, int> m_outputs { 0, 1 };
    MBoxClickSend m_clickSend;
    bool m_liveBypassesMaster { false };
};

//==============================================================================
// The audio device to open. Empty names mean the system's default device. A buffer size of
// 0 means the preferred size (64 samples where the device supports it).
//==============================================================================
struct MBoxDeviceSettings
{
    juce::String m_typeName;
    juce::String m_inputDeviceName;
    juce::String m_outputDeviceName;
    int m_bufferSize { 0 };

    bool isSystemDefault() const noexcept  { return m_typeName.isEmpty() && m_inputDeviceName.isEmpty() && m_outputDeviceName.isEmpty(); }
};

//==============================================================================
// Where the DMX tracks' lighting state goes, and what it does when the transport stops.
// Art-Net sends universe u (1-based) as Art-Net port-address u - 1 to m_artNetAddress (an IP
// address, a broadcast address such as 2.255.255.255, or empty for no Art-Net output).
//==============================================================================
struct MBoxDmxSettings
{
    bool m_blackoutOnStop { false };  // false: the lights hold their state when stopped
    juce::String m_artNetAddress;
};

//==============================================================================
// Everything describing the rack itself rather than a song, saved in rig.json
//==============================================================================
struct MBoxRig
{
    MBoxRig();

    std::array<MBoxMixBus, numberOfMixBus> m_mixBuses;  // m_mixBuses[i] has id i + 1
    MBoxDeviceSettings m_device;
    MBoxDmxSettings m_dmx;

    // The insert latency budget, in samples (0 to maxInsertLatencyBudget): the least read-ahead
    // of every playlist's recorded tracks (WAV, info...), whose inserts are padded to it.
    // Adding or changing a recorded track's insert whose chain fits in it rebuilds only its
    // song; a longer chain rebuilds the whole playlist. It costs live inputs nothing (they
    // aren't padded); it only lengthens the priming after a jump by that much.
    int m_insertLatencyBudget { 0 };
    static constexpr int maxInsertLatencyBudget = 4096;

    // The bank slot latency budget: no longer used. Slot chains aren't padded any more (a live
    // input carries only its own latency), so a new slot chain never needs room and never
    // forces a full build. Kept, saved and loaded so stored rigs keep their value.
    int m_slotLatencyBudget { 0 };
    static constexpr int maxSlotLatencyBudget = 4096;

    // The live latency warning threshold, in samples (0 disables the warnings, at most
    // maxLiveLatencyWarning): a plugin chain on a live path (a bank slot chain a live input
    // uses, a physical track's inserts, the master chain of a bus with live inputs that don't
    // bypass it) whose latency exceeds it is reported (MBoxLatencyInfo::m_warnings) and logged.
    int m_liveLatencyWarningSamples { 32 };
    static constexpr int maxLiveLatencyWarning = 4096;
};

// Converts between a volume in dB and a linear gain. Volumes at or below minVolumeDb are silent.
float volumeDbToGain (double volumeDb) noexcept;
