#pragma once

// A multi-track editing timeline (a video editor's, an audio sequencer's):
// a time ruler with markers and a playhead, track headers with mute / hide /
// lock buttons, and clips that are moved and trimmed by dragging, with
// magnetic snapping to the playhead, markers and other clips' edges.
//
//     Timeline &tl = root.add<Timeline>();
//     tl.setTracks({{"V1", "Gameplay", Color::fromRgba8(0x2f, 0x3e, 0x5c), 54.0f}});
//     tl.setClips({{1, 0, 0.0, 38.0, "Round 4"}});
//     tl.setZoom(6.0);                    // pixels per second
//     tl.setFrameRate(60.0);              // edits land on whole frames
//     tl.seeked.connect([&](double t) { player.seek(t); });
//     tl.editFinished.connect([&](std::uint64_t) { document.save(); });
//
// The timeline holds its own copy of the tracks and clips and edits that
// copy; it tells you through signals:
//
//   editStarted   before the first change of a gesture (take an undo
//                 snapshot here), then clipChanged during it and
//                 editFinished at the end. A press that does not move does
//                 none of the three. A gesture cancelled after editStarted
//                 (Escape) puts the clips back, then editCancelled.
//   clipSelected  a press on a clip, or nothing on an empty lane.
//   razor         a press with Tool::Razor: where to split (the timeline
//                 does not split; the owner does and calls setClips).
//
// Moving: a press on a clip's body does nothing until the pointer has gone
// kDragThreshold pixels, so a click never moves anything. Then a ghost shows
// where the clips would land (in time, and on another track of the same
// kind when dragged up or down) while they stay where they were; letting go
// moves them there, in one edit (editStarted, clipChanged, editFinished).
// A place that cannot take them (a track of the other kind, a locked one,
// on top of another clip) shows the ghost in red, and letting go there
// leaves everything as it was (dropRejected says why). Escape cancels.
//
// Trimming: each end of a clip has a handle. The left one moves the start and
// keeps the end; the right one the other way round. A clip's extendLeft and
// extendRight say how far its media lets each end go out. While trimming, the
// new length shows over the clip.
//
// A click on the ruler, or a drag of the playhead, moves the playhead there
// (seeked); a click on an empty part of the lanes too. Several clips can be
// selected: drag a box over them from an empty part of the lanes,
// Ctrl + click clips to add or remove them, or Shift + click to select
// everything from the last selected clip to this one (selectionChanged).
// Dragging one of them then moves them all.
//
// Clips in the same `group` (a video clip and its own audio) move and trim
// together; with setLinking(Linking::WithAlt) only while Alt is held at the
// press, so a plain drag changes just the clip under the pointer. A clip on a locked
// track does not move: lockedClipPressed tells you, so you can say why. A
// double click on a clip is clipDoubleClicked (after its press selected it).
//
// Things dragged in from elsewhere (a file from a media list, a transition)
// are the owner's drag; previewDrop and previewBoundary show where they
// would land, and clearDropPreview takes that away.
//
// What a clip shows under its name (frames, a waveform) is the owner's: set
// paintClipBody. Everything else is drawn from the theme and the colours
// given here.
//
// Track names can be renamed in place (setTrackNamesEditable): a double
// click on a name edits it; Enter or a click elsewhere keeps the new name
// (trackRenamed), Escape cancels.
//
// Input: the wheel scrolls the tracks, Shift + wheel (or a horizontal wheel)
// scrolls time, Ctrl + wheel zooms around the pointer (setWheelScrollsTime
// swaps the first two: the wheel goes back and forth in time). The scroll
// bars can be dragged.
//
// Threads: the surface's thread.

#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

#include "cfw/core/Color.h"
#include "cfw/core/Signal.h"
#include "cfw/text/TextLayout.h"
#include "cfw/ui/Element.h"
#include "cfw/ui/Icon.h"

namespace cfw {

class TextField;

class Timeline : public Element {
public:
    static constexpr double kUnbounded = 1e12;
    struct Track {
        String shortName; // "V1", drawn small before the name
        String name;      // "Gameplay"
        Color color;      // its clips' colour
        float height = 46.0f;
        bool audio = false; // a mute button instead of hide
        bool muted = false;
        bool hidden = false;
        bool locked = false;
    };
    struct Clip {
        std::uint64_t id = 0;
        std::size_t track = 0; // index into tracks()
        double start = 0.0;    // seconds
        double duration = 0.0;
        String label;
        Icon icon;              // before the label (optional)
        std::uint64_t group = 0; // non-zero: moves and trims with its group
        bool accent = false;     // a 2 px accent line on top (a suggestion)
        std::optional<Color> color; // its own colour (unset: its track's)
        // How far each end can be dragged out, in seconds: the media there is
        // before the clip's start and after its end (kUnbounded: no limit,
        // as for a picture or a title).
        double extendLeft = kUnbounded;
        double extendRight = kUnbounded;
    };
    struct Marker {
        double time = 0.0;
        Color color;
        String label; // its tooltip
    };
    // A small button on a track at a time (a transition between two clips).
    struct Badge {
        std::uint64_t id = 0;
        std::size_t track = 0;
        double time = 0.0;
        Icon icon;
        String toolTip;
        double span = 0.0; // seconds after `time` it covers (drawn as a band)
    };
    enum class Tool : std::uint8_t { Select, Razor };
    enum class TrackFlag : std::uint8_t { Muted, Hidden, Locked };
    // The header buttons' icons (none set: the buttons are not drawn).
    struct Icons {
        Icon audible, muted, visible, hidden, locked, unlocked;
    };

    Timeline();

    // ---- Content (setters do not emit) ----
    void setTracks(std::vector<Track> tracks);
    [[nodiscard]] const std::vector<Track> &tracks() const noexcept { return m_tracks; }
    void setClips(std::vector<Clip> clips);
    [[nodiscard]] const std::vector<Clip> &clips() const noexcept { return m_clips; }
    [[nodiscard]] const Clip *clip(std::uint64_t id) const;
    void setMarkers(std::vector<Marker> markers);
    void setBadges(std::vector<Badge> badges);
    void setIcons(Icons icons);
    // Double-clicking a track's name edits it (off by default).
    void setTrackNamesEditable(bool editable) noexcept { m_namesEditable = editable; }
    [[nodiscard]] bool trackNamesEditable() const noexcept { return m_namesEditable; }
    // Starts editing a track's name (as a double click does).
    void renameTrack(std::size_t track);
    [[nodiscard]] std::optional<std::size_t> renamingTrack() const noexcept { return m_renaming; }
    // Where a track's name is drawn (surface coordinates).
    [[nodiscard]] RectF trackNameRect(std::size_t track) const;
    // Draws what a clip shows below its name (frames, a waveform) in `body`.
    std::function<void(Painter &, const Clip &, const RectF &body, const Theme &)> paintClipBody;

    // ---- View ----
    void setPlayhead(double seconds);
    [[nodiscard]] double playhead() const noexcept { return m_playhead; }
    // Pixels per second, within [minimumZoom, maximumZoom].
    void setZoom(double pixelsPerSecond);
    [[nodiscard]] double zoom() const noexcept { return m_zoom; }
    static constexpr double kMinimumZoom = 0.5;
    static constexpr double kMaximumZoom = 600.0;
    // Frames per second edits land on (0: hundredths of a second). The ruler
    // shows frames when zoomed in that far.
    void setFrameRate(double fps) noexcept { m_fps = fps > 0.0 ? fps : 0.0; }
    [[nodiscard]] double frameRate() const noexcept { return m_fps; }
    // A time on the grid edits land on.
    [[nodiscard]] double quantize(double seconds) const noexcept;
    // The zoom that shows everything in the current width.
    [[nodiscard]] double fitZoom() const;
    // Whether dragging a clip moves the rest of its group along (it does by
    // default; trimming always does).
    // When a clip's group follows its moves and trims.
    enum class Linking : std::uint8_t { Always, WithAlt };
    void setLinking(Linking linking) noexcept { m_linking = linking; }
    [[nodiscard]] Linking linking() const noexcept { return m_linking; }
    // The plain wheel scrolls time (back and forth), Shift + wheel the tracks.
    void setWheelScrollsTime(bool time) noexcept { m_wheelTime = time; }
    [[nodiscard]] bool wheelScrollsTime() const noexcept { return m_wheelTime; }
    void setSnapping(bool snapping) noexcept { m_snapping = snapping; }
    [[nodiscard]] bool snapping() const noexcept { return m_snapping; }
    void setTool(Tool tool);
    [[nodiscard]] Tool tool() const noexcept { return m_tool; }
    // The selected clip (the one pressed last), and every selected clip.
    // Setting one clip selects only it.
    void setSelectedClip(std::optional<std::uint64_t> id);
    [[nodiscard]] std::optional<std::uint64_t> selectedClip() const noexcept { return m_selected; }
    void setSelectedClips(std::vector<std::uint64_t> ids);
    [[nodiscard]] const std::vector<std::uint64_t> &selectedClips() const noexcept { return m_selection; }
    [[nodiscard]] bool isSelected(std::uint64_t id) const;
    void setSelectedBadge(std::optional<std::uint64_t> id);
    void setHeaderWidth(float width);
    [[nodiscard]] float headerWidth() const noexcept { return m_headerWidth; }
    static constexpr float kRulerHeight = 26.0f;
    // The end of the last clip (at least 10 s).
    [[nodiscard]] double duration() const;
    // Scroll position: x in pixels of time, y in pixels of tracks.
    [[nodiscard]] Vec2 scrollOffset() const noexcept { return m_scroll; }
    void setScrollOffset(Vec2 offset);
    // Scrolls so the playhead is in view (playback follows it).
    void ensurePlayheadVisible();
    // Time at an x in surface coordinates, and back.
    [[nodiscard]] double timeAt(float x) const;
    [[nodiscard]] float xAt(double time) const;
    // A clip's rectangle in surface coordinates (empty when not shown).
    [[nodiscard]] RectF clipRect(const Clip &clip) const;
    // Whether a gesture is in progress (a drag of clips, the playhead, a box).
    [[nodiscard]] bool dragging() const noexcept { return m_drag != Drag::None; }
    // Ends the gesture in progress and puts everything back as it was before
    // it (as Escape does). False when there was none.
    bool cancelGesture();

    // ---- Drops from elsewhere ----
    struct Placement {
        std::size_t track = 0; // where it would go (when !newTrack)
        double start = 0.0;
        bool newTrack = false; // below (audio) or above (video) the tracks: a new one
        bool valid = false;
        String reason; // why not, when not valid
    };
    // Shows a ghost of a clip `duration` long that needs a video (or audio)
    // track where `position` (surface coordinates) is, snapped like a moved
    // clip; nothing (and no ghost) when the pointer is not over the lanes.
    std::optional<Placement> previewDrop(Vec2 position, double duration, bool audio, const String &label);
    // Highlights the cut between two touching clips on a video track near
    // `position` and returns the clip before it (for a transition).
    std::optional<std::uint64_t> previewBoundary(Vec2 position);
    void clearDropPreview();
    // An extra rule for where a clip may go (set it to refuse kinds of clip
    // on kinds of track); return a reason to refuse, empty to allow.
    std::function<String(const Clip &, std::size_t track)> placementRule;
    // ---- Signals ----
    Signal<double> seeked;                                // the user moved the playhead
    Signal<std::optional<std::uint64_t>> clipSelected;    // a press on a clip / on an empty lane
    Signal<const std::vector<std::uint64_t> &> selectionChanged; // after any change to the selection
    Signal<std::uint64_t> badgeSelected;
    Signal<> editStarted;                                 // a drag is about to change clips
    Signal<std::uint64_t> clipChanged;                    // during the drag
    Signal<std::uint64_t> editFinished;                   // the drag ended
    Signal<> editCancelled;                               // after editStarted, put back (Escape)
    Signal<const String &> dropRejected;                  // a move let go where it could not go
    Signal<std::uint64_t, double> razor;                  // Tool::Razor pressed a clip at a time
    Signal<std::uint64_t> lockedClipPressed;
    Signal<std::size_t, TrackFlag> trackFlagToggled;      // after the flag changed
    Signal<std::uint64_t, Vec2> clipContextMenuRequested; // surface position
    Signal<std::uint64_t> clipDoubleClicked;
    Signal<double> zoomChanged;                           // Ctrl + wheel
    Signal<std::size_t, const String &> trackRenamed;     // a new, non-empty name (already set)

    void paint(Painter &painter, const Theme &theme) override;
    bool onPointer(const PointerEvent &event) override;
    bool onKey(const KeyEvent &event) override;
    [[nodiscard]] std::optional<Cursor> cursorAt(Vec2 position) const override;
    void describeAccessible(AccessibleNode &node) const override;

    static constexpr float kHandle = 7.0f;   // trim handles at each end
    static constexpr float kSnapPixels = 8.0f;
    static constexpr float kDragThreshold = 5.0f; // pixels before a press becomes a drag

protected:
    Vec2 measureContent(Vec2 available) override;
    void arrangeContent(const RectF &rect) override;

private:
    enum class Part : std::uint8_t {
        None, Ruler, Header, Lane, Clip, LeftHandle, RightHandle, Badge, FlagButton, Playhead, ScrollX, ScrollY
    };
    struct Hit {
        Part part = Part::None;
        std::size_t track = 0;
        std::size_t clip = 0; // index into m_clips
        std::size_t badge = 0;
        TrackFlag flag = TrackFlag::Locked;
    };
    [[nodiscard]] Hit hitTest(Vec2 position) const;
    [[nodiscard]] float trackTop(std::size_t track) const; // surface y, scrolled
    [[nodiscard]] float tracksHeight() const;
    [[nodiscard]] RectF lanesRect() const;
    [[nodiscard]] RectF flagRect(std::size_t track, TrackFlag flag) const;
    [[nodiscard]] Vec2 maxScroll() const;
    // The nearest snap point within kSnapPixels of `time` (or `time`), and
    // whether one was found. `playhead`: the playhead is one.
    [[nodiscard]] std::pair<double, bool> snapPoint(double time, bool playhead = true) const;
    [[nodiscard]] double snap(double time, double pps) const;
    [[nodiscard]] std::optional<std::size_t> trackAtY(float y) const;
    [[nodiscard]] RectF scrollBarRect(bool horizontal, bool thumb) const;
    [[nodiscard]] double minimumLength() const;
    void drag(Vec2 position);
    void moveGhosts(Vec2 position);
    void commitMove();
    void selectRange(std::size_t from, std::size_t to);
    void clampScroll();
    const TextLayout &textLayout(StringView text, const std::shared_ptr<const FontFace> &font, float size,
                                 const Theme &theme);
    void paintRuler(Painter &painter, const Theme &theme, const RectF &lanes);
    void paintClip(Painter &painter, const Theme &theme, const Clip &clip, bool dimmed);
    void paintGhost(Painter &painter, const Theme &theme, const Clip &clip, std::size_t track, double start, bool valid);
    void paintOverlays(Painter &painter, const Theme &theme, const RectF &lanes);
    void finishRename(bool keep);

    std::vector<Track> m_tracks;
    std::vector<Clip> m_clips;
    std::vector<Marker> m_markers;
    std::vector<Badge> m_badges;
    Icons m_icons;
    double m_playhead = 0.0;
    double m_zoom = 6.0;
    bool m_snapping = true;
    bool m_wheelTime = false;
    Linking m_linking = Linking::Always;
    double m_fps = 0.0;
    Tool m_tool = Tool::Select;
    std::optional<std::uint64_t> m_selected;
    std::optional<std::uint64_t> m_selectedBadge;
    float m_headerWidth = 176.0f;
    Vec2 m_scroll;

    // The gesture in progress.
    enum class Drag : std::uint8_t { None, Seek, Move, TrimLeft, TrimRight, Box, ScrollX, ScrollY };
    Drag m_drag = Drag::None;
    float m_pressX = 0.0f, m_pressY = 0.0f;
    float m_scrollGrab = 0.0f; // where on a scroll bar's thumb it was pressed
    bool m_moved = false;
    struct Original {
        std::size_t index;
        double start, duration;
        std::size_t track;
    };
    std::vector<Original> m_original; // the dragged clip first, then its group
    // A move in progress: where each dragged clip would land.
    struct Ghost {
        std::size_t index; // into m_clips
        std::size_t track;
        double start;
    };
    std::vector<Ghost> m_ghosts;
    bool m_ghostsValid = true;
    String m_ghostReason;
    std::optional<double> m_snapLine; // the time a drag snapped to, drawn as a guide
    // A drop from elsewhere being shown.
    struct DropGhost {
        Clip clip;
        Placement place;
        bool audio = false;
    };
    std::optional<DropGhost> m_dropGhost;
    std::optional<std::pair<std::size_t, double>> m_boundary; // track, time of the highlighted cut
    std::vector<std::uint64_t> m_selection;    // every selected clip
    std::vector<std::uint64_t> m_boxBase;      // selected before a box drag that adds (Shift)
    bool m_pressedInMany = false;              // the press was on one of several selected clips
    Vec2 m_boxFrom, m_boxTo;                   // the selection box, surface coordinates
    void selectionDidChange();
    void boxSelect();

    std::unordered_map<std::string, TextLayout> m_text;

    // Renaming a track: a child field over the name, hidden otherwise.
    TextField *m_nameEditor = nullptr;
    std::optional<std::size_t> m_renaming;
    bool m_namesEditable = false;
};

} // namespace cfw
