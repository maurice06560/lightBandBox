#pragma once

#include <Model/MBoxBank.h>
#include <Model/MBoxSong.h>

#include <onebox_ui/onebox_ui.h>

#include <optional>
#include <span>

namespace ui = onebox::ui;

namespace UIHelpers
{
    /** A bankslot by its names, e.g. "Guitar / Clean": the bank's m_name and the slot's m_name. */
    inline juce::String bankSlotName (std::span<const MBoxBank> banks, MBoxSlotRef ref)
    {
        if (! ref.isValid() || ref.m_bank > (int) banks.size())
            return "Bank " + juce::String (ref.m_bank) + " / Slot " + juce::String (ref.m_slot);

        const auto& bank = banks[(size_t) ref.m_bank - 1];
        return bank.m_name + " / " + bank.m_bankSlots[(size_t) ref.m_slot - 1].m_name;
    }

    /** The effects of a bankslot, "dry" when it has none. */
    inline juce::String bankSlotEffects (std::span<const MBoxBank> banks, MBoxSlotRef ref, const juce::String& separator = ", ")
    {
        if (! ref.isValid() || ref.m_bank > (int) banks.size())
            return "dry";

        juce::StringArray names;

        for (const auto& effect : banks[(size_t) ref.m_bank - 1].m_bankSlots[(size_t) ref.m_slot - 1].m_effectChain)
            names.add (effect.m_name);

        return names.isEmpty() ? juce::String ("dry") : names.joinIntoString (separator);
    }

    /** Logic-style position text: "9 1 1 0" (bar beat division tick). */
    inline juce::String positionText (const Bar& bar)
    {
        return juce::String (bar.m_bar) + " " + juce::String (bar.m_beat) + " " + juce::String (bar.m_division) + " " + juce::String (bar.m_tick);
    }

    /** Accepts "9", "9 2", "9 2 1 0" or "9.2.1.0"; missing fields are the start of the bar or beat. */
    inline std::optional<Bar> parsePosition (const juce::String& text)
    {
        auto fields = juce::StringArray::fromTokens (text.trim().replaceCharacter ('.', ' '), " ", {});
        fields.removeEmptyStrings();

        if (fields.isEmpty() || fields.size() > 4)
            return std::nullopt;

        for (const auto& field : fields)
            if (! field.containsOnly ("0123456789"))
                return std::nullopt;

        Bar bar;
        bar.m_bar = fields[0].getIntValue();
        bar.m_beat = fields.size() > 1 ? fields[1].getIntValue() : 1;
        bar.m_division = fields.size() > 2 ? fields[2].getIntValue() : 1;
        bar.m_tick = fields.size() > 3 ? fields[3].getIntValue() : 0;
        return bar;
    }

    inline juce::String signatureText (const Signature& signature)
    {
        return juce::String (signature.m_numerator) + "/" + juce::String (signature.m_denominator);
    }

    /** "7/8" -> 7/8, if valid. */
    inline std::optional<Signature> parseSignature (const juce::String& text)
    {
        const auto numerator = text.upToFirstOccurrenceOf ("/", false, false).trim();
        const auto denominator = text.fromFirstOccurrenceOf ("/", false, false).trim();

        if (! numerator.containsOnly ("0123456789") || ! denominator.containsOnly ("0123456789")
            || numerator.isEmpty() || denominator.isEmpty())
            return std::nullopt;

        const Signature signature { numerator.getIntValue(), denominator.getIntValue() };
        return signature.isValid() ? std::optional<Signature> (signature) : std::nullopt;
    }

    //==========================================================================
    // Volumes. The model treats minVolumeDb and below as silent; the faders show -inf for it.
    inline float toFaderDb (double volumeDb)
    {
        return volumeDb <= minVolumeDb ? -std::numeric_limits<float>::infinity() : (float) volumeDb;
    }

    inline double fromFaderDb (float decibels)
    {
        return std::isinf (decibels) || decibels <= (float) minVolumeDb ? minVolumeDb : juce::jmin ((double) decibels, maxVolumeDb);
    }

    inline juce::String volumeText (double volumeDb)
    {
        if (volumeDb <= minVolumeDb)
            return juce::String (juce::CharPointer_UTF8 ("-\xe2\x88\x9e dB"));

        return (volumeDb > 0.0 ? "+" : "") + juce::String (volumeDb, 1) + " dB";
    }

    /** Balance -1..+1 as "L 40", "C" or "R 25" (percent). */
    inline juce::String balanceText (double balance)
    {
        const auto percent = juce::roundToInt (std::abs (balance) * 100.0);
        return percent == 0 ? juce::String ("C") : (balance < 0.0 ? "L " : "R ") + juce::String (percent);
    }

    inline juce::String timeText (double seconds)
    {
        seconds = juce::jmax (0.0, seconds);
        const auto minutes = (int) (seconds / 60.0);
        return juce::String (minutes).paddedLeft ('0', 2) + ":" + juce::String (seconds - minutes * 60.0, 1).paddedLeft ('0', 4);
    }

    /** Whether a track is heard in a bus: not muted, and soloed when any track of the bus is. */
    inline bool isAudible (const MBoxSong& song, int bus, int trackId)
    {
        const auto* mix = song.getTrackMix (bus, trackId);

        if (mix == nullptr || mix->m_mute)
            return false;

        const auto& all = song.getMix (bus);
        const auto anySolo = std::any_of (all.begin(), all.end(), [] (const MBoxTrackMix& m) { return m.m_solo; });
        return ! anySolo || mix->m_solo;
    }

    /** "Audio", "Physical", "Info", "MIDI" or "DMX". */
    inline juce::String trackTypeName (TrackType type)
    {
        switch (type)
        {
            case TrackType::Audio:    return "Audio";
            case TrackType::Physical: return "Physical";
            case TrackType::Midi:     return "MIDI";
            case TrackType::Dmx:      return "DMX";
            case TrackType::Info:     break;
        }

        return "Info";
    }

    /** One colour per bank (1-based), used for bankslot regions and list badges. None is blue: blue is for audio regions. */
    inline juce::Colour bankColour (int bank)
    {
        static const juce::Colour colours[] { juce::Colour (0xffd9a441), juce::Colour (0xff3fb39a), juce::Colour (0xff9b7be0),
                                              juce::Colour (0xffd9706a), juce::Colour (0xff7fbf5a) };
        return colours[(size_t) juce::jlimit (0, 4, bank - 1)];
    }

    /** Whether a track's mix (volume, mute, solo) does anything: not for MIDI and DMX tracks. */
    inline bool hasMix (TrackType type)
    {
        return type != TrackType::Midi && type != TrackType::Dmx;
    }

    //==========================================================================
    // MIDI events, as the list editor shows them: a kind, a channel (1-16) and up to two values

    enum class MidiKind { NoteOn, NoteOff, Controller, Program, PitchBend, ChannelPressure, PolyPressure };

    inline const juce::StringArray& midiKindNames()
    {
        static const juce::StringArray names { "Note on", "Note off", "Controller", "Program", "Pitch bend", "Pressure", "Poly pressure" };
        return names;
    }

    inline MidiKind midiKind (const juce::MidiMessage& message)
    {
        switch (message.getRawData()[0] & 0xf0)
        {
            case 0x80: return MidiKind::NoteOff;
            case 0xa0: return MidiKind::PolyPressure;
            case 0xb0: return MidiKind::Controller;
            case 0xc0: return MidiKind::Program;
            case 0xd0: return MidiKind::ChannelPressure;
            case 0xe0: return MidiKind::PitchBend;
            default:   return message.getVelocity() == 0 ? MidiKind::NoteOff : MidiKind::NoteOn;
        }
    }

    /** Whether a kind has a second value (velocity, controller value, pressure). */
    inline bool midiHasSecondValue (MidiKind kind)
    {
        return kind == MidiKind::NoteOn || kind == MidiKind::NoteOff || kind == MidiKind::Controller || kind == MidiKind::PolyPressure;
    }

    inline bool midiIsNoteKind (MidiKind kind)
    {
        return kind == MidiKind::NoteOn || kind == MidiKind::NoteOff || kind == MidiKind::PolyPressure;
    }

    /** "C4" for 60 (middle C is C4, as in the tuner). */
    inline juce::String noteName (int note)
    {
        return juce::MidiMessage::getMidiNoteName (note, true, true, 4);
    }

    /** A note number, or a name like "C4", "F#2", "Bb-1" (middle C is C4). */
    inline std::optional<int> parseNote (const juce::String& text)
    {
        const auto trimmed = text.trim();

        if (trimmed.containsOnly ("0123456789") && trimmed.isNotEmpty())
            return juce::isPositiveAndBelow (trimmed.getIntValue(), 128) ? std::optional<int> (trimmed.getIntValue()) : std::nullopt;

        static const juce::String letters ("C D EF G A B");
        const auto letter = letters.indexOfChar (juce::CharacterFunctions::toUpperCase (trimmed[0]));

        if (trimmed.isEmpty() || letter < 0 || trimmed[0] == ' ')
            return std::nullopt;

        auto rest = trimmed.substring (1);
        auto note = letter;

        if (rest.startsWithChar ('#'))       { ++note; rest = rest.substring (1); }
        else if (rest.startsWithChar ('b'))  { --note; rest = rest.substring (1); }

        if (rest.isEmpty() || ! rest.trimCharactersAtStart ("-").containsOnly ("0123456789"))
            return std::nullopt;

        const auto number = note + (rest.getIntValue() + 1) * 12;
        return juce::isPositiveAndBelow (number, 128) ? std::optional<int> (number) : std::nullopt;
    }

    /** The first value: the note, controller number, program (0-127), pressure, or the pitch bend (-8192..8191). */
    inline juce::String midiFirstValueText (const juce::MidiMessage& message)
    {
        const auto kind = midiKind (message);

        if (midiIsNoteKind (kind))
            return noteName (message.getNoteNumber()) + " (" + juce::String (message.getNoteNumber()) + ")";

        switch (kind)
        {
            case MidiKind::Controller:      return juce::String (message.getControllerNumber());
            case MidiKind::Program:         return juce::String (message.getProgramChangeNumber());
            case MidiKind::PitchBend:       return juce::String (message.getPitchWheelValue() - 8192);
            case MidiKind::ChannelPressure: return juce::String (message.getChannelPressureValue());
            case MidiKind::NoteOn:
            case MidiKind::NoteOff:
            case MidiKind::PolyPressure:    break;
        }

        return {};
    }

    /** The second value: velocity, controller value or pressure; empty for the other kinds. */
    inline juce::String midiSecondValueText (const juce::MidiMessage& message)
    {
        const auto kind = midiKind (message);

        if (! midiHasSecondValue (kind))
            return {};

        return juce::String (message.getRawDataSize() >= 3 ? (int) message.getRawData()[2] : 0);
    }

    /** Builds a message; values out of range are clamped. */
    inline juce::MidiMessage makeMidi (MidiKind kind, int channel, int first, int second)
    {
        channel = juce::jlimit (1, 16, channel);
        auto byte = [] (int v) { return juce::jlimit (0, 127, v); };

        switch (kind)
        {
            case MidiKind::NoteOff:         return juce::MidiMessage::noteOff (channel, byte (first), (std::uint8_t) byte (second));
            case MidiKind::Controller:      return juce::MidiMessage::controllerEvent (channel, byte (first), byte (second));
            case MidiKind::Program:         return juce::MidiMessage::programChange (channel, byte (first));
            case MidiKind::PitchBend:       return juce::MidiMessage::pitchWheel (channel, juce::jlimit (0, 16383, first + 8192));
            case MidiKind::ChannelPressure: return juce::MidiMessage::channelPressureChange (channel, byte (first));
            case MidiKind::PolyPressure:    return juce::MidiMessage::aftertouchChange (channel, byte (first), byte (second));
            case MidiKind::NoteOn:          break;
        }

        return juce::MidiMessage::noteOn (channel, byte (first), (std::uint8_t) juce::jlimit (1, 127, second));
    }

    /** The two values of a message, as makeMidi() takes them. */
    inline std::pair<int, int> midiValues (const juce::MidiMessage& message)
    {
        const auto kind = midiKind (message);

        if (kind == MidiKind::PitchBend)
            return { message.getPitchWheelValue() - 8192, 0 };

        const auto* data = message.getRawData();
        return { message.getRawDataSize() >= 2 ? (int) data[1] : 0, message.getRawDataSize() >= 3 ? (int) data[2] : 0 };
    }

    /** A short label for the arrangement: "PC 6", "CC7 64", "Bend -512", "Pres 40". */
    inline juce::String midiShortText (const juce::MidiMessage& message)
    {
        const auto [first, second] = midiValues (message);

        switch (midiKind (message))
        {
            case MidiKind::Controller:      return "CC" + juce::String (first) + " " + juce::String (second);
            case MidiKind::Program:         return "PC " + juce::String (first);
            case MidiKind::PitchBend:       return "Bend " + juce::String (first);
            case MidiKind::ChannelPressure: return "Pres " + juce::String (first);
            case MidiKind::PolyPressure:    return "PPres " + noteName (first);
            case MidiKind::NoteOn:
            case MidiKind::NoteOff:         break;
        }

        return noteName (first);
    }

    //==========================================================================
    // DMX

    inline const juce::StringArray& dmxCurveNames()
    {
        static const juce::StringArray names { "Step", "Linear", "Smooth" };   // in MBoxDmxCue::Curve order
        return names;
    }

    /** "U1 Ch 12", or "Ch 12" in universe 1. */
    inline juce::String dmxChannelText (int universe, int channel)
    {
        return (universe > 1 ? "U" + juce::String (universe) + " " : juce::String()) + "Ch " + juce::String (channel);
    }

    /** A colour per DMX channel, so a lane's cues of one channel look alike. */
    inline juce::Colour dmxChannelColour (int universe, int channel)
    {
        const auto hue = std::fmod (0.12f + (float) channel * 0.137f + (float) universe * 0.31f, 1.0f);
        return juce::Colour::fromHSV (hue, 0.55f, 0.92f, 1.0f);
    }

    /** Track colours: audio, physical, info, MIDI, DMX (mixer plates, arrangement icons). */
    inline juce::Colour midiColour() { return juce::Colour (0xff4fc08a); }
    inline juce::Colour dmxColour()  { return juce::Colour (0xffe0b84a); }

    /** Regions of a muted track, or of tracks silenced by a solo. */
    inline juce::Colour mutedRegionColour() { return juce::Colour (0xff5f6675); }

    /** Asks for a line of text. onDone runs only when the user confirms with a non-empty value. */
    inline void askForText (const juce::String& title, const juce::String& message, const juce::String& initialText,
                            const juce::String& confirmText, std::function<void (const juce::String&)> onDone)
    {
        auto* window = new juce::AlertWindow (title, message, juce::MessageBoxIconType::NoIcon);
        window->addTextEditor ("text", initialText);
        window->addButton (confirmText, 1, juce::KeyPress (juce::KeyPress::returnKey));
        window->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));

        if (auto* editor = window->getTextEditor ("text"))
            editor->selectAll();

        window->enterModalState (true, juce::ModalCallbackFunction::create ([window, callback = std::move (onDone)] (int result)
        {
            const auto text = window->getTextEditorContents ("text").trim();

            if (result == 1 && text.isNotEmpty())
                callback (text);
        }), true);
    }

    /** Asks for a set of choices with checkboxes (all unchecked); onDone receives one flag per
        choice, only when confirmed.
    */
    inline void askForChoices (const juce::String& title, const juce::String& message, const juce::StringArray& choices,
                               const juce::String& confirmText, std::function<void (std::vector<bool>)> onDone)
    {
        auto* window = new juce::AlertWindow (title, message, juce::MessageBoxIconType::NoIcon);

        // The checkboxes outlive the window's use of them: a deleted component leaves its parent
        auto boxes = std::make_shared<std::vector<std::unique_ptr<juce::ToggleButton>>>();

        for (const auto& choice : choices)
        {
            auto box = std::make_unique<juce::ToggleButton> (choice);
            box->setSize (260, 26);
            window->addCustomComponent (box.get());
            boxes->push_back (std::move (box));
        }

        window->addButton (confirmText, 1, juce::KeyPress (juce::KeyPress::returnKey));
        window->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));

        window->enterModalState (true, juce::ModalCallbackFunction::create ([boxes, callback = std::move (onDone)] (int result)
        {
            if (result != 1)
                return;

            std::vector<bool> flags;

            for (const auto& box : *boxes)
                flags.push_back (box->getToggleState());

            callback (std::move (flags));
        }), true);
    }

    /** Asks a question with up to three buttons; onDone receives the 0-based index of the button pressed. */
    inline void ask (const juce::String& title, const juce::String& message, const juce::StringArray& buttons,
                     std::function<void (int)> onDone)
    {
        auto options = juce::MessageBoxOptions().withIconType (juce::MessageBoxIconType::NoIcon)
                                                .withTitle (title)
                                                .withMessage (message);

        // Result codes are the button indices + 1, so 0 (the window closed otherwise) is "the last button"
        for (int i = 0; i < buttons.size(); ++i)
            options = options.withButton (buttons[i], i + 1);

        juce::AlertWindow::showAsync (options, [count = buttons.size(), callback = std::move (onDone)] (int result)
        {
            callback (result == 0 ? count - 1 : result - 1);
        });
    }
}
