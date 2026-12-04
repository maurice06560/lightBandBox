# Analysis UI plan

The UI for the analysis engine (`Docs/AnalysisEnginePlan.md`) in the JUCE UI app (`Applications/UI`).
Status: **implemented** (2026-12-03), with the differences listed in §9.

Where the code is:
- `Session` holds the analysis mode, range and state.
- The rest is in `TransportBar` and `ArrangementView` (mode, range), the list editor's Track tab
  (Instrument) and `AnalysisTab`, `AnalysisProfilesWindow`, and the results window:
  `AnalysisResultsWindow`, `AnalysisResultsModel`, `AnalysisResultsViews`.
- Shared helpers are in `AnalysisHelpers.h` and `AnalysisTable.h`.
- Tests: `Tests/UIAnalysisSessionTests.cpp`.

## 0. Decisions

| # | Decision |
|---|----------|
| U1 | An **Analysis** toggle button sits right of Tuner in the transport bar. It is enabled only when the song is stopped. |
| U2 | In analysis mode the edit cursor turns **red** and is the analysis start. Play, Pause and Stop are grayed. Play becomes available once an end is set. |
| U3 | The end is set by **dragging in the ruler**. It can never be at or left of the start, and the range is at least one bar. |
| U4 | Pause stays grayed for the whole analysis (button, space bar, TCP clients excepted: see B1). |
| U5 | The analysis ends at the end locator, or when Stop is pressed. **Stop keeps the results** captured so far, marked incomplete. |
| U6 | Sources: the **default taps** (bus 1: inputs, slots, WAVs, inserts, master). There is no tap or profile setup UI in v1. |
| U7 | The results window has **4 views**: Overview (table), Timeline, Spectrum and Masking. |
| U8 | Results open automatically when an analysis completes. Past sessions are listed in a new **Analysis** tab of the list editor. |
| U9 | Physical and audio tracks get an **instrument type**, stored on the track in the song JSON. Each tap's profile follows from the instrument and the analysis point. |
| U10 | The instrument is chosen in an **Instrument** dropdown in the list editor's Track tab. A type guessed from the track name is offered while the instrument is Generic, and never applied without a click. |
| U11 | The Analysis tab shows the song's **configuration, read-only**: taps, range and aggregations. |
| U12 | A **Profiles window**, read-only in v1, shows each profile's bands, algorithms and parameters, and which taps use it. |

## 1. Backend changes (library)

**B1. Stop finishes early instead of cancelling.**
- A Stop during capture becomes a new `MBoxAnalysisCapturePlan::Stopped` interruption. It records the song frame where it happened. The renderer sets it in `interruptAnalysis`, and only Stop does this: Pause, play-from and seek still cancel.
- `MBoxAnalyzer` treats `Stopped` like reaching the end:
  - it drains, finalizes and persists;
  - the session's end becomes the stop frame;
  - quality is `Incomplete` and the session state is `Completed`.
- If the stop comes before the first full aggregation frame or before the start (during the count-in), the session is cancelled as today.
- The aggregation frames are already per position: the last measure frame is cut at the stop frame and marked `Incomplete`.
- Tests: stop mid-range gives completed results with the truncated end; stop during the count-in cancels.

**B2. Default cross-track pairs.**
- `makeDefaultConfiguration` adds one cross-track configuration (band overlap and spectral correlation, the default bands) for **each pair** of post-insert taps on bus 1:
  - physical tracks at `postTrackInserts`;
  - audio tracks at `postTrackInserts`.
- Post-insert is what each source puts into the mix, which is where masking happens. With 8 sources that's 28 pairs. They are computed from the stored band results after the capture, so they cost nothing on the audio or worker thread.
- Configurations already saved don't change. The UI's "reset to default" (on entering analysis mode, see §2) regenerates them.

**B3. Range from the UI.**
- `setAnalysisRange` already exists and takes Bar positions (D8).
- The configuration's `m_start` / `m_end` default to the song locators. In analysis mode the UI always sets both before arming.

**B4. Track instrument type (U9).**
- **Model:** `MBoxTrack` gets `m_instrumentType`, used by physical and audio tracks only. `MBoxStorage` reads and writes it under the key `"instrument"`, a lowerCamel name. A missing or unknown key reads as `unknown`, so existing data folders load unchanged. A song copy keeps it.
- **Profiles:** `MBoxAnalyzer::getAvailableTaps` gives each track tap the track's instrument and `findDefaultProfileId (instrument, point)`. When no profile of that instrument applies at that point, it falls back to the generic profile. For example, a *Distorted guitar* track gets the `guitarDI` profile at its input and `distortedGuitar` after its slot and inserts. Masters keep `MixBus`.
- **Saved configurations:** each tap's instrument and profile are refreshed from the track when the analysis starts. A configuration saved before an instrument change still measures with the current one. The session snapshot records what was used.
- **Name guess:** `MBOX_EXPORT MBoxInstrumentType suggestInstrumentType (const std::string& trackName)` matches whole words, case-insensitive, and returns `Unknown` when nothing matches:

  | Words | Instrument |
  |---|---|
  | kick, kik, bd | Kick |
  | snare, snr, sd | Snare |
  | tom, floor tom | Tom |
  | hh, hat, hihat | HiHat |
  | oh, overhead | Overhead |
  | room | Room |
  | bass, bss | Bass |
  | gtr, guitar, with "dist", "crunch", "lead" | DistortedGuitar |
  | gtr, guitar, with "clean" | CleanGuitar |
  | gtr, guitar, with "ac", "acoustic" | AcousticGuitar |
  | gtr, guitar, otherwise | Guitar |
  | vox, vocal, voc, lead vox | LeadVocal |
  | bv, bvs, backing, choir | BackingVocal |
  | synth, pad | Synth |
  | keys, piano, organ, rhodes | Keys |
  | click, cue | Click |
  | bt, backing track, playback | BackingTrack |

- **TCP:** `getSongs` returns `instrument` for each track. A new `setTrackInstrument {playlist, song, trackId, instrument}` sets it, refused while playing like other edits.
- **Tests:** a storage round trip, a missing key, tap profiles per point for an instrument, and the name guesses.
- **Docs:** `Docs/DataModel.md` and `MBoxComAPI.h`.

**B5. Nothing else.**
- Arming is `setAnalysisEnabled`, and play is `play()`.
- Progress comes from the `analysisState`, `analysisProgress` and `analysisCompleted` events.
- Results come from `getAnalysisSessions`, `getAnalysisResults`, `getAnalysisFrames` and `getCrossTrackResults`.

## 2. Analysis mode (`Session`, `TransportBar`, `ArrangementView`)

### Session (UI)

New state, message thread only:
- `isAnalysisMode()` / `setAnalysisMode (bool)`.
- `getAnalysisStart()` (the edit cursor while in the mode).
- `std::optional<Bar> getAnalysisEnd()` / `setAnalysisEnd (std::optional<Bar>)`.
- `getAnalysisState()` and `getAnalysisProgress()`, mirrored from the library events.

New listener callback: `sessionAnalysisChanged()`. It fires on mode, range, state and progress changes.

**Entering the mode** (allowed only when stopped, a song is loaded, the tuner is off and no session is saving):
- The end is cleared.
- The song's saved configuration is replaced by the default one, so new tracks are included. U6 means there is nothing user-set to keep.
- The song is not armed yet.

**Setting the end:**
- Validates `end >= start + 1 bar`.
- Calls `setAnalysisRange (start, end)` then `setAnalysisEnabled (true)`.
- Moving the start (a click) re-validates. If the end is now invalid, it is cleared and the song is disarmed.

**Leaving the mode:**
- Disarms the song.
- If a capture is running, it first asks "Stop the analysis? Results captured so far are kept." and stops, as with B1.

The mode also ends when:
- another song is selected;
- the playlist reloads;
- the analysis completes or fails. After completing, playback ends paused at the analysis start (D2), so the user can see where it ran.

### Transport bar

Button states:

| State | Analysis | Play | Pause | Stop | Tuner |
|---|---|---|---|---|---|
| Normal, stopped | enabled | ✓ | ✓ | ✓ | ✓ |
| Normal, playing or paused | **grayed** | ✓ | ✓ | ✓ | ✓ |
| Mode, no end | on (red) | grayed | grayed | grayed | grayed |
| Mode, end set | on | **✓ (starts the analysis)** | grayed | grayed | grayed |
| Capturing (count-in included) | on | grayed | grayed | **✓ (ends early)** | grayed |
| Finalizing / saving | grayed | grayed | grayed | grayed | grayed |

Other parts of the bar:
- **Play and Pause share one button** (`m_play` swaps its icon). In analysis mode it shows Play and is enabled only to start the analysis. During the capture it is grayed, which is the "pause stays grayed" rule.
- **Song caption** shows "Analysis bars 17–49" while armed. While capturing it shows "Analysing… 45%" (playback progress), then "Saving results…" (processing progress), then "Results saved".
- **Keyboard and the hardware control:**
  - In analysis mode the space bar acts as Play (only when the end is set). During the capture it does nothing.
  - Ctrl-Space and `ControlSpaceMonitor` follow the same rules.
  - **S** stops (ends early).
- **TCP clients** can still pause or seek. That cancels the analysis as today. They are told so by the `analysisState` event.

### Arrangement view

**Red cursor.** In analysis mode `paintPlayheadAndCursor` draws the edit cursor and its flag in `palette.accentWarm`, the red used for the START and END locators. Clicking in the ruler or lanes moves it as today.

**Range band.** The ruler's song band, `palette.accent` at 0.22 alpha, is replaced by a red band from start to end. Outside it, a darker veil than `paintPastEnd` covers everything. There is also a red end flag labelled "END".

**Drag in the ruler** (only in analysis mode, while not capturing):
- mouse-down near the end flag (±5 px): drags the end;
- mouse-down anywhere else in the ruler: moves the start (the cursor), as a click does today;
- dragging more than 3 px from a mouse-down that moved the start: sets the end at the mouse position and keeps it updated while the drag continues.

Snapping and limits:
- The end snaps to beats; Shift snaps to bars.
- It is clamped to `start + 1 bar` at minimum and to the song end at maximum. The band never shows an invalid range.
- `Session::setAnalysisEnd` is called on mouse-up only, so dragging doesn't rewrite the configuration 60 times a second.

**While capturing:**
- The playhead follows as usual.
- The part already captured is tinted inside the band.
- The ruler ignores clicks.

## 3. Results window (`AnalysisResultsWindow`)

The window is a `ui::Window` like the Tuner's, but resizable: 1000 × 640 by default, 720 × 480 minimum. It shows one session at a time:

```
┌ Kick Song · 03 Dec 14:32 · bars 17–49 · Incomplete ▾ ┐   [Overview][Timeline][Spectrum][Masking]
├───────────────────┬──────────────────────────────────────────────────────────────┤
│ Sources           │                                                              │
│ ▾ Kick            │                                                              │
│    ☐ input        │                       view                                   │
│    ☐ slot         │                                                              │
│    ☑ inserts  ●   │                                                              │
│ ▾ Bass            │                                                              │
│    ☑ inserts  ●   │                                                              │
│ ▸ Guitar          │                                                              │
│ ☑ Master 1    ●   │                                                              │
└───────────────────┴──────────────────────────────────────────────────────────────┘
```

**Session selector.** A combo listing the song's sessions, newest first. A banner explains `Incomplete` (stopped early), `Discontinuous` (samples were dropped) and failed or cancelled sessions.

**Sources panel.** Results are grouped by track and then by analysis point (input, slot, inserts). Master comes last.
- Each checked source gets a fixed colour from an 8-colour palette, shown as ●. Its colour stays the same across views.
- By default the inserts point of each track and the master are checked.
- The Overview ignores the checks: it lists every source, with the checked ones highlighted.

### Views

**1. Overview.** A `juce::TableListBox` with one row per result.

Columns:
- source, point and profile;
- sample peak, true peak, RMS, LUFS-I, LRA, PLR, crest factor;
- clipped samples, noise floor, SNR;
- spectral centroid, f0 and its deviation;
- stereo correlation (stereo sources only).

Behaviour:
- **Sorting:** columns are sortable.
- **Warning cells:** red when there are clipped samples, a true peak above −1 dBTP or a discontinuity; amber when the stereo correlation is below 0.
- **Missing values:** a measurement with no value shows "—" with its quality as the tooltip, for example "insufficient data".
- **Data source:** the summaries only, from one `getAnalysisResults` call with bands and no frames.

**2. Timeline.** A line graph of one measurement over time.
- **X axis:** bars and beats over the session range, drawn with the same `TempoMap` as the arrangement, so bar 17 here is bar 17 there.
- **Measurement picker:** grouped as Level, Loudness, Dynamics, Spectral, Pitch and Stereo. Only measurements that at least one checked source has are offered.
- **Resolution:** 250 ms or per bar (the two stored aggregations).
- **Curves:** one per checked source, up to 8. The Y axis is in the measurement's unit (dB, LUFS, Hz on a log scale, cents, ratio).
- **Gaps:** no value means a gap in the line, not a zero. Discontinuous frames get a hatched mark.
- **Bank slot changes:** physical tracks show them as small ticks along the bottom, from the frame's bank and slot.
- **Hover:** a crosshair with every value at that time.
- **Click:** selects that frame for the Spectrum view.
- **Data:** `getAnalysisFrames` with the aggregation mode and the single measurement type, paged through in chunks of 500. Each source and measurement is fetched once and cached for the session.

**3. Spectrum.**
- **Whole range** (the default): the full long-term spectrum of each checked source, overlaid. Frequency runs on a log scale from 20 Hz to 20 kHz, the level in dB is smoothed to 1/6 octave, and the band levels sit underneath as translucent bars.
- **Selected frame** (after a click in the Timeline): the bars only, from that frame's per-band levels. Full spectra are stored only for the whole range (`storeFullSpectrum` is off for 250 ms and per-bar frames: about 8 KB per frame per tap). The view says "Band levels at bar 23" with a "Back to whole range" link.

**4. Masking.**
- **Matrix:** a heatmap of the checked post-insert sources, one cell per pair coloured by band overlap. Values run from 0 (no overlap) to 1 (the same balance) on a sequential red scale, and each cell is labelled with its value.
- **Pair detail:** clicking a cell shows a bar chart of each band's shared energy (the smaller share), from low to high, with both sources' levels drawn as lines and their spectral correlation in the caption.
- **Over time:** a small strip under the bars shows that pair's overlap per bar, from the cross-track frames.
- **Data:** `getCrossTrackResults`, using the B2 pairs. A session recorded before B2 shows "No masking data: run the analysis again".

### Code layout

All of this is new in `Applications/UI`:
- `AnalysisResultsWindow.{h,cpp}`: the window, the session selector, the sources panel and the tabs.
- `AnalysisResultsModel.{h,cpp}`: loads and caches results, frames and cross-track data for one session; assigns source colours. Message thread; it reads SQLite through the library. A 3-minute song gives about 720 frames per source per measurement, which is fast to load lazily.
- Views:
  - `AnalysisOverviewTable.{h,cpp}`
  - `AnalysisTimelineView.{h,cpp}`
  - `AnalysisSpectrumView.{h,cpp}`
  - `AnalysisMaskingView.{h,cpp}`
- `AnalysisGraphHelpers.h`: axes (log-frequency, dB, bar and beat), the source palette and value formatting by unit.

**Opening the window:**
- On `analysisCompleted`, for that session.
- From the Analysis tab, with Open or a double-click.

There is only one window. Opening another session switches it.

## 4. Instrument dropdown (Track tab)

The list editor's Track tab gets an **Instrument** combo for physical and audio tracks, next to the existing Input and DI output combos.

**Items:**
- **Generic** (`unknown`) comes first.
- Then the instrument types that have at least one profile in the database, from `getAnalysisProfiles`, grouped under section headings:
  - Guitars: Guitar, Clean, Distorted, Acoustic
  - Bass
  - Drums: Kick, Snare, Tom, Hi-hat, Overhead, Room
  - Vocals: Lead, Backing
  - Keys and Synth: Keys, Synth
  - Other: Backing track, Click
- `MixBus` is left out because it is for masters only.

**Tooltip:** each item names the profile used at each of the track's points, for example "Input: Guitar DI · Slot and inserts: Distorted guitar".

**Suggestion:** while the instrument is Generic and `suggestInstrumentType` finds one, a small link button next to the combo offers it, for example "Suggest: Kick". One click applies it. Nothing is ever set without that click.

**Editing:** changes go through `Session::editTrack`, so they are refused while the song plays or is paused, like other edits. A TCP change refreshes the combo through `sessionChanged`.

**Arrangement view:** the track header shows the instrument as a caption under the track name, and nothing when it is Generic.

## 5. Analysis tab (list editor)

`Session::ListTab::Analysis` and its tab in `ListEditorPanel` have three parts.

### Configuration (read-only)

- **Summary lines:**
  - the range in bars: the armed range, or "not set";
  - the aggregations: 250 ms, per bar and whole range, and what each one stores (values, bands, full spectrum);
  - the number of masking pairs.
- **Taps table:** columns Track · Point · Instrument · Profile · Bus, grouped by track and then by point, with the masters last. It is built from `getAnalysisConfiguration`, or from `getAvailableAnalysisTaps` when the song has none saved.
- **Profile names** are links that open that profile in the Profiles window.
- **A footnote:** "Instruments are set per track in the Track tab."

### Profiles button

Opens the Profiles window (§6).

### Sessions

Lists the song's sessions: date, range in bars, state and quality, and the number of sources.

Actions:
- **Open:** in the results window.
- **Delete:** `deleteAnalysisSession`, after a confirmation.
- **Delete all:** for the song, also confirmed.

The list refreshes on `analysisCompleted`. While a session is capturing or saving, it appears at the top with its progress.

## 6. Profiles window (`AnalysisProfilesWindow`, read-only)

A `ui::Window` opened from the Analysis tab, or from a profile link with that profile selected. There is one window, and it is resizable.

```
┌ Profiles ──────────────────┬───────────────────────────────────────────────────────────┐
│ ▾ Guitars                  │ Distorted guitar  🔒 builtin.distortedGuitar · v1 ▾        │
│    Guitar DI 🔒            │ Instrument: Distorted guitar · Points: slot, inserts       │
│    Clean guitar 🔒         │ Description …                                              │
│  ▸ Distorted guitar 🔒     ├───────────────────────────────────────────────────────────┤
│    Acoustic guitar 🔒      │  Bands   20    100     1k      10k   20k                   │
│ ▾ Bass                     │          [low][body ][ mid  ][pres][air]                   │
│ ▾ Drums                    ├───────────────────────────────────────────────────────────┤
│ …                          │ Algorithm   On  Window/hop  FFT   Window  Parameters       │
│ ▾ User                     │ Level       ✓   default     –     –       clip −0.01 dBFS │
│                            │ FFT         ✓   –           4096  Hann    overlap 0.5      │
│                            ├───────────────────────────────────────────────────────────┤
│                            │ Used by (this song): Gtr L · slot, inserts; Gtr R · …     │
└────────────────────────────┴───────────────────────────────────────────────────────────┘
```

**Left list:**
- Profiles are grouped by instrument, in the same groups as the Track tab dropdown, with a lock icon on built-ins.
- User profiles come in a last group, "User". It stays empty until profile editing exists.

**Header:** name, key, instrument, the points it applies to, and the description. A version combo appears when there are several versions, from `getAnalysisProfile (id, version)`.

**Bands chart:**
- The frequency-band algorithm's bands, drawn as labelled blocks on a log-frequency axis from 20 Hz to 20 kHz.
- Overlapping bands are stacked on rows.
- This is the most telling picture of a profile.

**Algorithms table:**
- **Columns:** algorithm, on, window and hop (or "default"), FFT size, window function.
- **Parameters:** only the ones that apply to that algorithm's type, for example a pitch range, transient sensitivity or true-peak oversampling.

**Used by:** the selected song's taps that use this profile.

No editing in v1. Later, "Duplicate as user profile" will lead to an editor, using the existing `createAnalysisProfile` and `updateAnalysisProfile`. Built-in profiles stay immutable.

## 7. Order of work

1. B1 (Stop keeps results) and B2 (default cross-track pairs), with engine tests.
2. B4: the track instrument (model, storage, tap profiles, name guess, TCP), with tests.
3. `Session` analysis state and events, the transport bar button and enabling rules, the keyboard rules.
4. Arrangement view: red cursor, range band, drag, instrument caption in track headers.
5. Instrument dropdown and suggestion in the Track tab.
6. Analysis tab: configuration, sessions, Profiles button.
7. Profiles window.
8. Results model and Overview table, opened when an analysis completes.
9. Timeline view.
10. Spectrum view.
11. Masking view.
12. Docs: `Docs/ImplementationPlan.md` (a new phase), `Docs/DataModel.md`, `CLAUDE.md` (the UI files) and this file's status.

Steps 3 and 4 give a usable capture flow. Results can be checked over TCP until step 8 lands.

## 8. Open points (defaults chosen, change if needed)

- **Clean and distorted slots:** with a track-level instrument, a guitar switching between clean and distorted bank slots keeps one profile. A per-slot instrument override is left for later.

- **End cleared on entering the mode:** following U2, the end is cleared each time. Remembering the last range per song is a one-line change.
- **Mix moves during capture:** faders are allowed. They don't affect the track taps (pre-fader) but do change the master measurements.
- **Source colours:** a fixed palette by order in the sources list, not per instrument type.

## 9. Differences from the plan, decided while implementing

- **Editing in the mode:** editing is locked while in analysis mode (live mixing excepted), so
  the configuration taken on entering the mode stays valid.
- **Instrument tooltip:** it shows the profiles of the selected instrument, not one per item:
  combo box items have no tooltips.
- **Masking bands:** masking compares the sources on common "mix bands" that each source also
  measures (see `Docs/AnalysisEnginePlan.md` §0). Profile bands differ between instruments, so
  comparing those left almost nothing in common.
- **Mix bands in the Spectrum view:** a frame's band levels use the mix bands where measured,
  so the sources' bars line up.
- **Snapshots:** the app takes `--no-audio` (the library's null device) and analysis snapshot
  options for checking the layout: `--analysis-mode`, `--analysis-run <tab>`,
  `--analysis-profiles` and `--analysis-tab`.
- **Known library race (not new):** an edit made while a playlist's first load is still running
  doesn't reach the loaded player until the next edit. An analysis started then fails with
  "No track". The loading overlay normally prevents it in the UI.

