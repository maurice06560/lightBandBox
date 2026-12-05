#pragma once

#include "PlayheadFollow.h"
#include "Session.h"
#include "UIHelpers.h"
#include "TempoMap.h"
#include "WavSyncPanel.h"

#include <juce_audio_utils/juce_audio_utils.h>

#include <map>

/** The song editor, in the style of Logic's tracks area:

        [ corner tools ][ ruler with bar numbers, cursor and playhead             ]
        [ Tempo         ][ tempo steps, filled, with a value at every change       ]
        [ Signature     ][ time-signature changes                                  ]
        [ track header  ][ lane: WAV region with waveform, bankslot regions, cue clicks,
                           MIDI notes and events, or DMX fades                      ]
        ...

    The horizontal axis is in beats (constant tempo = constant speed), so bars of different
    signatures have different widths, as in Logic.

    Analysis mode (Docs/AnalysisUIPlan.md §2): the edit cursor is red (the analysis start); a drag in
    the ruler sets the analysis end, its flag can be dragged, and outside the range is darkened.

    Click: select a track / move the edit cursor. Shift-click adds the range of tracks from the last
    clicked one; Cmd-click adds or removes one track (the mixer's selected faders move together). Drag a WAV region left or right to move it (smoothly, to the
    tick; hold Shift to snap to beats). Double-click a lane to add an entry there (tempo, signature,
    bankslot switch, cue clicks, a MIDI note, a DMX fade) or to place a WAV; double-click a track header to rename the track.
    Wheel scrolls; shift-wheel scrolls sideways; cmd/ctrl-wheel zooms. Zoom goes from the whole song
    (fully out) to one bar across the view (fully in), always around the edit cursor.
*/
class ArrangementView final : public juce::Component,
                              private Session::Listener,
                              private juce::Timer,
                              private juce::ChangeListener,
                              private juce::ScrollBar::Listener
{
public:
    explicit ArrangementView (Session& session);
    ~ArrangementView() override;

    static constexpr int headerWidth = 240;
    static constexpr int rulerHeight = 36;
    static constexpr int tempoLaneHeight = 96;
    static constexpr int signatureLaneHeight = 30;
    static constexpr int trackHeight = 68;
    static constexpr int scrollBarSize = 10;

    /** Shows or collapses the Tempo and Signature lanes (the button right of the zoom, G). */
    void setGlobalLanesShown (bool shouldShow);
    bool areGlobalLanesShown() const noexcept { return m_globalLanesShown; }

    void paint (juce::Graphics&) override;
    void resized() override;

    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseDoubleClick (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;

private:
    enum class Zone
    {
        None,
        Ruler,
        TempoLane,
        SignatureLane,
        TrackHeader,
        TrackLane
    };

    struct Hit
    {
        Zone zone = Zone::None;
        int trackIndex = -1;
        double beats = 0.0;
    };

    void sessionChanged() override;
    void sessionAnalysisChanged() override  { repaint(); }

    /** Track headers show the volume and mute / solo; muted regions are greyed. */

    void sessionMixChanged() override { repaint(); }
    void timerCallback() override;
    void changeListenerCallback (juce::ChangeBroadcaster*) override;
    void scrollBarMoved (juce::ScrollBar*, double newRangeStart) override;

    // Geometry
    juce::Rectangle<int> timelineArea() const;   // right of the headers, left of the vertical scrollbar, above the horizontal one
    int tracksTop() const noexcept { return rulerHeight + tempoHeight() + signatureHeight(); }
    /** The tempo and signature lanes' heights as shown: 0 while collapsed. */
    int tempoHeight() const noexcept     { return m_globalLanesShown ? tempoLaneHeight : 0; }
    int signatureHeight() const noexcept { return m_globalLanesShown ? signatureLaneHeight : 0; }
    float xForBeats (double beats) const;
    double beatsForX (float x) const;
    double visibleBeats() const;
    double totalBeats() const;
    juce::Rectangle<int> trackRowBounds (int index) const;
    Hit hitAt (juce::Point<float>) const;
    Bar barAt (double beats, bool snapToBeat) const;
    void updateScrollBars();
    void setZoom (double pixelsPerBeat, float anchorX);
    void setZoomProportion (double proportion, float anchorX);
    double minZoom() const;   // pixels per beat that fit the whole song
    double maxZoom() const;   // pixels per beat that fit one (the longest) bar
    double zoomProportion() const;

    /** The WAV region of a track at a given start position, in this component's coordinates. */
    juce::Rectangle<float> wavRegionBounds (juce::Rectangle<int> lane, const MBoxAudioTrack&, const Bar& start);
    /** The audio track whose region is under the point, or nullptr. */
    const MBoxAudioTrack* wavRegionAt (juce::Point<float>);

    // Painting
    void paintRuler (juce::Graphics&, juce::Rectangle<int> area);
    void paintTempoLane (juce::Graphics&, juce::Rectangle<int> header, juce::Rectangle<int> lane);
    void paintSignatureLane (juce::Graphics&, juce::Rectangle<int> header, juce::Rectangle<int> lane);
    void paintTracks (juce::Graphics&);
    void paintTrackHeader (juce::Graphics&, juce::Rectangle<int> area, const MBoxTrack&, int index, bool selected);
    void paintTrackLane (juce::Graphics&, juce::Rectangle<int> area, const MBoxTrack&, bool selected);
    void paintWavRegion (juce::Graphics&, juce::Rectangle<int> lane, const MBoxAudioTrack&, bool greyed);
    /** Asks for a new physical track's name, instrument (suggested by the name) and input (the
        lowest one the song's physical tracks leave free, else the last), then adds it.
    */
    void askForPhysicalTrack();
    void paintBankRegions (juce::Graphics&, juce::Rectangle<int> lane, const MBoxPhysicalTrack&, bool greyed);
    void paintInfoClicks (juce::Graphics&, juce::Rectangle<int> lane, const MBoxInfoTrack&, bool greyed);
    /** Notes as a piano roll over the track's range of notes; other events as labelled markers along the bottom. */
    void paintMidiEvents (juce::Graphics&, juce::Rectangle<int> lane, const MBoxMidiTrack&);
    /** Each cue's value over time: its fade, then its hold until the channel's next cue. */
    void paintDmxCues (juce::Graphics&, juce::Rectangle<int> lane, const MBoxDMXTrack&);
    void paintEmptyLane (juce::Graphics&, juce::Rectangle<int> lane, const juce::String& text);

    /** The track header's buttons, right to left: S (solo), M (mute), and I (input monitoring, physical tracks only). */
    enum class HeaderButton { solo, mute, monitor };
    juce::Rectangle<float> headerButtonBounds (juce::Rectangle<int> row, HeaderButton button) const;
    /** The header button at a position, if any. */
    std::optional<HeaderButton> headerButtonAt (juce::Rectangle<int> row, const MBoxTrack&, juce::Point<float> position) const;
    void paintHeaderButton (juce::Graphics&, juce::Rectangle<float>, const juce::String& text, bool on, juce::Colour onColour);
    void paintGrid (juce::Graphics&, juce::Rectangle<int> area, bool strong);
    void paintPastEnd (juce::Graphics&, juce::Rectangle<int> area);
    void paintPlayheadAndCursor (juce::Graphics&);

    // Actions
    void addTrack();
    void removeSelectedTrack();
    /** The sync button: analyses the audible WAVs around the edit cursor and opens the WAV sync
        card (WavSyncPanel). Only while stopped.
    */
    void startWavSync();
    void updateSyncButton();
    void chooseWavFor (int trackId, const Bar& start);

    juce::AudioThumbnail* getThumbnail (const juce::File&);
    /** Draws the visible part of a WAV region's waveform from cached image tiles (see m_waveTiles). */
    void paintWaveform (juce::Graphics&, juce::AudioThumbnail&, const MBoxAudioTrack&, juce::Rectangle<float> waveArea,
                        juce::Rectangle<int> lane, double startBeats, double startSeconds, double endBeats, juce::Colour colour);
    double getWavLengthSeconds (const juce::File&);
    static juce::File wavFileFor (const MBoxAudioTrack&);
    float playheadX() const;
    /** While playing, scrolls so the playhead settles in the middle of the timeline and stays there.
        Returns true when it scrolled (the whole view needs repainting).
    */
    bool followPlayhead();
    /** The playhead in beats while playing or paused, past any count-in; -1 otherwise (no region is highlighted then). */
    double activePlayBeats() const;
    /** For each track, the index of the bankslot region the playhead is in (-1 for none / audio tracks). */
    std::vector<int> activeRegions() const;
    /** Where the edit cursor is drawn: every zoom pivots on it, so it (and its beat) stays put. */
    float cursorX() const;

    Session& m_session;
    std::unique_ptr<TempoMap> m_tempoMap;

    double m_pixelsPerBeat = 14.0;
    juce::String m_zoomedSong;   // the song the zoom was fitted to; a new song starts zoomed out

    struct WavDrag
    {
        int trackId;
        Bar original;
        Bar preview;
        double grabOffsetBeats;   // mouse position minus region start, so the region doesn't jump
    };

    std::optional<WavDrag> m_wavDrag;

    /** Analysis mode: a drag in the ruler sets the analysis end (or moves it, from its flag). */
    struct AnalysisDrag
    {
        bool active = false;   // past the 3-pixel threshold (or grabbed by the end flag)
        std::optional<Bar> preview;
    };

    std::optional<AnalysisDrag> m_analysisDrag;
    /** The analysis end drawn: the drag's preview while dragging, else the session's. */
    std::optional<Bar> shownAnalysisEnd() const;
    /** The analysis end flag's x, if any end is shown. */
    std::optional<float> analysisEndX() const;
    /** The end under a ruler drag: snapped to beats (to bars with Shift), constrained by the session. */
    std::optional<Bar> analysisEndAt (const juce::MouseEvent&);
    double m_scrollBeats = 0.0;
    int m_scrollY = 0;
    float m_lastPlayheadX = -1.0f;
    PlayheadFollow m_follow;
    double m_lastViewGestureMs = 0.0;   // the user's last scroll or zoom (Time::getMillisecondCounterHiRes)
    std::vector<int> m_lastActiveRegions;   // per track, which bankslot region was drawn highlighted (-1 = none)

    juce::ScrollBar m_horizontal { false };
    juce::ScrollBar m_vertical { true };

    ui::IconButton m_addTrack { ui::IconButton::Icon::Plus };
    ui::IconButton m_removeTrack { ui::IconButton::Icon::Minus };
    ui::Label m_zoomCaption { "Zoom", ui::Label::Style::Caption };
    ui::Fader m_zoom { ui::Fader::Orientation::Horizontal };
    ui::IconButton m_syncWavs { ui::IconButton::Icon::Sync };
    std::unique_ptr<WavSyncPanel> m_syncPanel;   // while the WAV sync card is open
    ui::IconButton m_globalLanesToggle { ui::IconButton::Icon::Expand, ui::Button::Variant::Standard, true };
    bool m_globalLanesShown = false;   // the Tempo and Signature lanes; collapsed at startup

    juce::AudioFormatManager m_formats;
    juce::AudioThumbnailCache m_thumbnailCache { 32 };
    std::map<juce::String, std::unique_ptr<juce::AudioThumbnail>> m_thumbnails;

    /** A WAV region's waveform as image tiles, so that following the playhead (a full repaint 30 times
        a second) blits images instead of recomputing the waveform. Tied to what they were drawn for
        (file, zoom, height, colour, start, tempos): anything else, and they are drawn again.
    */
    struct WaveTiles
    {
        static constexpr int width = 256;
        static constexpr size_t maxTiles = 48;
        juce::String key;
        std::map<int, juce::Image> tiles;   // tile index (from the region's start) -> image
    };

    std::map<int, WaveTiles> m_waveTiles;   // per track id

    std::unique_ptr<juce::FileChooser> m_fileChooser;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ArrangementView)
};
