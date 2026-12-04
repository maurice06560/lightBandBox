namespace onebox::ui
{

Knob::Knob (const juce::String& name, bool bipolar)
{
    LookAndFeel::styleKnob (*this, name, bipolar);
    setRange (bipolar ? -1.0 : 0.0, 1.0);   // a normalised default; call setRange() for real units
}

Knob::~Knob() = default;

void Knob::setAccentColour (juce::Colour colour)
{
    setColour (juce::Slider::rotarySliderFillColourId, colour);
}

//==============================================================================
void Knob::mouseDoubleClick (const juce::MouseEvent&)
{
    if (isEnabled())
        showValueEditor();
}

void Knob::showValueEditor()
{
    if (valueEditor != nullptr)
        return;

    const auto& palette = LookAndFeel::getShared().getPalette();

    valueEditor = std::make_unique<juce::TextEditor>();
    auto& editor = *valueEditor;
    editor.setJustification (juce::Justification::centred);
    editor.setFont (LookAndFeel::makeFont (12.0f, true));
    editor.setIndents (2, 1);
    editor.setColour (juce::TextEditor::backgroundColourId, palette.arcTrack);
    editor.setColour (juce::TextEditor::textColourId, palette.text.brighter (0.4f));
    editor.setColour (juce::TextEditor::highlightColourId, findColour (juce::Slider::rotarySliderFillColourId).withAlpha (0.4f));
    editor.setColour (juce::TextEditor::outlineColourId, findColour (juce::Slider::rotarySliderFillColourId));
    editor.setColour (juce::TextEditor::focusedOutlineColourId, findColour (juce::Slider::rotarySliderFillColourId));
    editor.setText (getTextFromValue (getValue()), false);
    editor.onReturnKey = [this] { hideValueEditor (true); };
    editor.onEscapeKey = [this] { hideValueEditor (false); };
    editor.onFocusLost = [this] { hideValueEditor (true); };

    addAndMakeVisible (editor);
    editor.setBounds (getValueEditorBounds());
    editor.selectAll();
    editor.grabKeyboardFocus();
}

void Knob::hideValueEditor (bool commit)
{
    if (valueEditor == nullptr)
        return;

    // The editor calls this from its own callbacks: delete it once they have returned
    auto editor = std::shared_ptr<juce::TextEditor> (std::move (valueEditor));
    removeChildComponent (editor.get());

    if (commit)
    {
        const auto text = editor->getText().trim();

        if (text.isNotEmpty())
            setValue (getValueFromText (text), juce::sendNotificationSync);   // setValue() clamps to the range
    }

    juce::MessageManager::callAsync ([editor] {});
}

juce::Rectangle<int> Knob::getValueEditorBounds() const
{
    // Across the cap, as wide as the knob allows
    return getLocalBounds().withSizeKeepingCentre (juce::jmin (getWidth(), 44), 18);
}

void Knob::resized()
{
    juce::Slider::resized();

    if (valueEditor != nullptr)
        valueEditor->setBounds (getValueEditorBounds());
}

} // namespace onebox::ui
