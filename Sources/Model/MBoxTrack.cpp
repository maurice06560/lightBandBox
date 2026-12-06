#include "MBoxTrack.h"

#include <algorithm>

//==============================================================================
// TrackType names
//==============================================================================
const char* toString (TrackType type)
{
    switch (type)
    {
        case TrackType::Physical: return "physical";
        case TrackType::Info:     return "info";
        case TrackType::Midi:     return "midi";
        case TrackType::Dmx:      return "dmx";
        case TrackType::Audio:    break;
    }

    return "audio";
}

bool fromString (const std::string& text, TrackType& result)
{
    if (text == "audio")    { result = TrackType::Audio;    return true; }
    if (text == "physical") { result = TrackType::Physical; return true; }
    if (text == "info")     { result = TrackType::Info;     return true; }
    if (text == "midi")     { result = TrackType::Midi;     return true; }
    if (text == "dmx")      { result = TrackType::Dmx;      return true; }
    return false;
}

//==============================================================================
// MBoxTrack
//==============================================================================
MBoxTrack::MBoxTrack (int id, const juce::String& name)
    : m_id (id), m_name (name)
{
}

void MBoxTrack::setName (const juce::String& name)  { m_name = name; }
juce::String MBoxTrack::getName() const             { return m_name; }

//==============================================================================
// MBoxAudioTrack
//==============================================================================
MBoxAudioTrack::MBoxAudioTrack (int id, const juce::String& name)
    : MBoxTrack (id, name)
{
}

std::unique_ptr<MBoxTrack> MBoxAudioTrack::clone() const  { return std::make_unique<MBoxAudioTrack> (*this); }

void MBoxAudioTrack::setAudioStart (const Bar& bar)  { m_audioStart = bar; }
Bar MBoxAudioTrack::getAudioStart() const            { return m_audioStart; }

void MBoxAudioTrack::setFilename (const juce::File& filename, std::int64_t lengthInFrames)
{
    m_filename = filename;
    m_lengthInFrames = lengthInFrames;
}

juce::File MBoxAudioTrack::getFilename() const  { return m_filename; }

//==============================================================================
// MBoxPhysicalTrack
//==============================================================================
MBoxPhysicalTrack::MBoxPhysicalTrack (int id, const juce::String& name)
    : MBoxTrack (id, name)
{
}

std::unique_ptr<MBoxTrack> MBoxPhysicalTrack::clone() const  { return std::make_unique<MBoxPhysicalTrack> (*this); }

void MBoxPhysicalTrack::setPhysicalInput (const int physicalInput)  { m_physicalInput = juce::jmax (0, physicalInput); }
int MBoxPhysicalTrack::getPhysicalInput() const                     { return m_physicalInput; }
void MBoxPhysicalTrack::setDIOutput (const int DIOutput)            { m_DIOutput = juce::jmax (-1, DIOutput); }
int MBoxPhysicalTrack::getDIOutput() const                          { return m_DIOutput; }
void MBoxPhysicalTrack::setAlignmentGroup (int group) noexcept      { m_alignmentGroup = juce::jlimit (0, maxAlignmentGroups, group); }

void MBoxPhysicalTrack::setBankSlotChange (const Bar& position, const MBoxSlotRef& slot)
{
    auto it = std::lower_bound (m_bankSlots.begin(), m_bankSlots.end(), position,
                                [] (const auto& entry, const Bar& value) { return entry.first < value; });

    if (it != m_bankSlots.end() && it->first == position)
        it->second = slot;
    else
        m_bankSlots.insert (it, { position, slot });
}

bool MBoxPhysicalTrack::removeBankSlotChange (const Bar& position)
{
    const auto sizeBefore = m_bankSlots.size();
    m_bankSlots.erase (std::remove_if (m_bankSlots.begin(), m_bankSlots.end(),
                                       [&] (const auto& entry) { return entry.first == position; }),
                       m_bankSlots.end());
    return m_bankSlots.size() != sizeBefore;
}

std::optional<MBoxSlotRef> MBoxPhysicalTrack::getSlotAt (const Bar& position) const
{
    if (m_bankSlots.empty())
        return std::nullopt;

    // The last change at or before the position, or the first change when none is
    auto it = std::upper_bound (m_bankSlots.begin(), m_bankSlots.end(), position,
                                [] (const Bar& value, const auto& entry) { return value < entry.first; });
    return it == m_bankSlots.begin() ? it->second : std::prev (it)->second;
}

//==============================================================================
// MBoxInfoTrack
//==============================================================================
MBoxInfoTrack::MBoxInfoTrack (int id, const juce::String& name)
    : MBoxTrack (id, name)
{
}

std::unique_ptr<MBoxTrack> MBoxInfoTrack::clone() const  { return std::make_unique<MBoxInfoTrack> (*this); }

void MBoxInfoTrack::addInfoClick (const Bar& position)
{
    auto it = std::lower_bound (m_infoClicks.begin(), m_infoClicks.end(), position);

    if (it == m_infoClicks.end() || *it != position)
        m_infoClicks.insert (it, position);
}

bool MBoxInfoTrack::removeInfoClick (const Bar& position)
{
    auto it = std::find (m_infoClicks.begin(), m_infoClicks.end(), position);

    if (it == m_infoClicks.end())
        return false;

    m_infoClicks.erase (it);
    return true;
}

//==============================================================================
// MBoxMidiTrack
//==============================================================================
MBoxMidiTrack::MBoxMidiTrack (int id, const juce::String& name)
    : MBoxTrack (id, name)
{
}

std::unique_ptr<MBoxTrack> MBoxMidiTrack::clone() const  { return std::make_unique<MBoxMidiTrack> (*this); }

bool MBoxMidiTrack::isSupported (const juce::MidiMessage& message)
{
    const auto size = message.getRawDataSize();
    return size >= 1 && size <= 3 && message.getChannel() >= 1 && ! message.isSysEx() && ! message.isMetaEvent();
}

juce::Result MBoxMidiTrack::addEvent (const Bar& position, const juce::MidiMessage& message)
{
    if (! isSupported (message))
        return juce::Result::fail ("Only MIDI channel messages (notes, controllers, programs, pitch bend...) are supported");

    // After the events already at that position
    auto it = std::upper_bound (m_events.begin(), m_events.end(), position,
                                [] (const Bar& value, const MBoxMidiEvent& event) { return value < event.m_position; });
    m_events.insert (it, { position, message });
    return juce::Result::ok();
}

juce::Result MBoxMidiTrack::replaceEvent (int index, const Bar& position, const juce::MidiMessage& message)
{
    if (! juce::isPositiveAndBelow (index, (int) m_events.size()))
        return juce::Result::fail ("No MIDI event " + juce::String (index + 1));

    if (! isSupported (message))
        return juce::Result::fail ("Only MIDI channel messages (notes, controllers, programs, pitch bend...) are supported");

    if (m_events[(size_t) index].m_position == position)
    {
        m_events[(size_t) index].m_message = message;
        return juce::Result::ok();
    }

    removeEvent (index);
    return addEvent (position, message);
}

bool MBoxMidiTrack::removeEvent (int index)
{
    if (! juce::isPositiveAndBelow (index, (int) m_events.size()))
        return false;

    m_events.erase (m_events.begin() + index);
    return true;
}

int MBoxMidiTrack::removeEventsAt (const Bar& position)
{
    const auto sizeBefore = m_events.size();
    m_events.erase (std::remove_if (m_events.begin(), m_events.end(),
                                    [&] (const MBoxMidiEvent& event) { return event.m_position == position; }),
                    m_events.end());
    return (int) (sizeBefore - m_events.size());
}

//==============================================================================
// MBoxDmxCue
//==============================================================================
bool MBoxDmxCue::isValid() const noexcept
{
    return m_universe >= 1 && m_universe <= maxDmxUniverses
        && m_channel >= 1 && m_channel <= dmxChannelsPerUniverse
        && m_start <= m_end;
}

const char* toString (MBoxDmxCue::Curve curve)
{
    switch (curve)
    {
        case MBoxDmxCue::Curve::Step:   return "step";
        case MBoxDmxCue::Curve::Smooth: return "smooth";
        case MBoxDmxCue::Curve::Linear: break;
    }

    return "linear";
}

bool fromString (const std::string& text, MBoxDmxCue::Curve& result)
{
    if (text == "step")   { result = MBoxDmxCue::Curve::Step;   return true; }
    if (text == "linear") { result = MBoxDmxCue::Curve::Linear; return true; }
    if (text == "smooth") { result = MBoxDmxCue::Curve::Smooth; return true; }
    return false;
}

//==============================================================================
// MBoxDMXTrack
//==============================================================================
MBoxDMXTrack::MBoxDMXTrack (int id, const juce::String& name)
    : MBoxTrack (id, name)
{
}

std::unique_ptr<MBoxTrack> MBoxDMXTrack::clone() const  { return std::make_unique<MBoxDMXTrack> (*this); }

juce::Result MBoxDMXTrack::addCue (const MBoxDmxCue& cue)
{
    if (! cue.isValid())
        return juce::Result::fail ("Invalid DMX cue: universe 1 to " + juce::String (maxDmxUniverses) + ", channel 1 to "
                                   + juce::String (dmxChannelsPerUniverse) + ", and an end at or after the start");

    // After the cues already starting there, so it wins over them
    auto it = std::upper_bound (m_cues.begin(), m_cues.end(), cue.m_start,
                                [] (const Bar& value, const MBoxDmxCue& entry) { return value < entry.m_start; });
    m_cues.insert (it, cue);
    return juce::Result::ok();
}

juce::Result MBoxDMXTrack::replaceCue (int index, const MBoxDmxCue& cue)
{
    if (! juce::isPositiveAndBelow (index, (int) m_cues.size()))
        return juce::Result::fail ("No DMX cue " + juce::String (index + 1));

    if (m_cues[(size_t) index].m_start == cue.m_start)
    {
        if (! cue.isValid())
            return addCue (cue);   // fails with the reason

        m_cues[(size_t) index] = cue;
        return juce::Result::ok();
    }

    const auto old = m_cues[(size_t) index];
    removeCue (index);

    if (auto result = addCue (cue); result.failed())
    {
        m_cues.insert (m_cues.begin() + index, old);
        return result;
    }

    return juce::Result::ok();
}

bool MBoxDMXTrack::removeCue (int index)
{
    if (! juce::isPositiveAndBelow (index, (int) m_cues.size()))
        return false;

    m_cues.erase (m_cues.begin() + index);
    return true;
}

int MBoxDMXTrack::removeCuesAt (const Bar& start, int universe, int channel)
{
    const auto sizeBefore = m_cues.size();
    m_cues.erase (std::remove_if (m_cues.begin(), m_cues.end(), [&] (const MBoxDmxCue& cue)
                                  { return cue.m_start == start && cue.m_universe == universe && cue.m_channel == channel; }),
                  m_cues.end());
    return (int) (sizeBefore - m_cues.size());
}
