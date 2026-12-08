// Timeline: geometry, seeking on the ruler, selecting, moving with snapping,
// trimming, groups, locked tracks, the razor tool, track flags, wheel zoom
// and painting, headless.

#include <cmath>
#include <cstdio>

#include "cfw/gfx/Painter.h"
#include "cfw/gfx/RasterPaintBackend.h"
#include "cfw/image/Image.h"
#include "cfw/test/Check.h"
#include "cfw/ui/Surface.h"
#include "cfw/ui/Timeline.h"

using namespace cfw;
using cfw::test::check;
using cfw::test::checkEqual;
using cfw::test::checkNear;

namespace {

PointerEvent pointer(PointerEvent::Type type, Vec2 at, PointerButton button = PointerButton::Left) {
    PointerEvent e;
    e.type = type;
    e.position = at;
    e.button = type == PointerEvent::Type::Move ? PointerButton::None : button;
    return e;
}

void dragTo(Surface &s, Vec2 from, Vec2 to) {
    s.dispatch(pointer(PointerEvent::Type::Move, from));
    s.dispatch(pointer(PointerEvent::Type::Press, from));
    s.dispatch(pointer(PointerEvent::Type::Move, {(from.x + to.x) / 2, to.y}));
    s.dispatch(pointer(PointerEvent::Type::Move, to));
    s.dispatch(pointer(PointerEvent::Type::Release, to));
}

void click(Surface &s, Vec2 at) {
    s.dispatch(pointer(PointerEvent::Type::Move, at));
    s.dispatch(pointer(PointerEvent::Type::Press, at));
    s.dispatch(pointer(PointerEvent::Type::Release, at));
}

struct Fixture {
    Surface surface;
    Timeline *tl = nullptr;
    Fixture() {
        surface.setSize({800, 300});
        tl = &surface.root().add<Timeline>();
        tl->setHeaderWidth(100);
        tl->setZoom(10); // 10 px per second
        tl->setTracks({{"V1", "Video", Color::fromRgba8(0x2f, 0x3e, 0x5c), 50.0f},
                       {"A1", "Audio", Color::fromRgba8(0x1b, 0x5a, 0x52), 40.0f, true}});
        tl->setClips({{1, 0, 0.0, 10.0, "one", {}, 7},
                      {2, 0, 20.0, 10.0, "two"},
                      {3, 1, 0.0, 10.0, "one audio", {}, 7}});
        surface.layout();
    }
    // A point inside clip `id`, `dx` px from its left edge.
    Vec2 in(std::uint64_t id, float dx = 30) const {
        const RectF r = tl->clipRect(*tl->clip(id));
        return {r.x + dx, r.y + r.height / 2};
    }
};

void geometry() {
    Fixture f;
    const RectF r = f.tl->rect();
    checkNear(f.tl->xAt(0), r.x + 100, 0.01, "time 0 is right of the headers");
    checkNear(f.tl->timeAt(r.x + 100 + 55), 5.5, 1e-6, "x back to time");
    const RectF c2 = f.tl->clipRect(*f.tl->clip(2));
    checkNear(c2.x, r.x + 300, 0.01, "a clip starts at start * zoom");
    checkNear(c2.width, 100, 0.01, "and is duration * zoom wide");
    checkNear(c2.y, r.y + Timeline::kRulerHeight + 3, 0.01, "inset 3 px in its track");
    checkNear(f.tl->duration(), 30.0, 1e-9, "duration is the last clip's end");
    checkNear(f.tl->fitZoom(), 16.5, 1e-9, "fit: the width over the duration plus 10 s, in halves");
}

void seekAndSelect() {
    Fixture f;
    double seeked = -1;
    ScopedConnection a = f.tl->seeked.connect([&](double t) { seeked = t; });
    std::optional<std::uint64_t> selected;
    int selections = 0;
    ScopedConnection b = f.tl->clipSelected.connect([&](std::optional<std::uint64_t> id) {
        selected = id;
        ++selections;
    });
    const RectF r = f.tl->rect();
    click(f.surface, {r.x + 100 + 125, r.y + 10});
    checkNear(seeked, 12.5, 1e-6, "a press on the ruler seeks");
    checkNear(f.tl->playhead(), 12.5, 1e-6, "and moves the playhead");
    dragTo(f.surface, {r.x + 100 + 125, r.y + 10}, {r.x + 100 + 200, r.y + 10});
    checkNear(seeked, 20.0, 1e-6, "dragging on the ruler scrubs");
    click(f.surface, f.in(2));
    check(selected == std::uint64_t(2), "a press on a clip selects it");
    check(f.tl->selectedClip() == std::uint64_t(2), "and the timeline shows it selected");
    click(f.surface, {r.x + 100 + 150, f.in(2).y});
    check(!selected.has_value() && !f.tl->selectedClip(), "a press on an empty lane deselects");
    checkEqual(selections, 2, "one signal per change");
}

void moveSnapAndGroups() {
    Fixture f;
    int started = 0, finished = 0, changes = 0;
    ScopedConnection a = f.tl->editStarted.connect([&] { ++started; });
    ScopedConnection b = f.tl->editFinished.connect([&](std::uint64_t) { ++finished; });
    ScopedConnection c = f.tl->clipChanged.connect([&](std::uint64_t) { ++changes; });
    click(f.surface, f.in(2));
    checkEqual(started, 0, "a press without movement edits nothing");
    // Drag clip 2 left by 94 px (9.4 s): its start 10.6 is within 8 px of
    // clip 1's end (10), so it snaps there.
    const Vec2 p = f.in(2);
    dragTo(f.surface, p, {p.x - 94, p.y});
    checkNear(f.tl->clip(2)->start, 10.0, 1e-9, "a moved clip snaps to a neighbour's edge");
    checkEqual(started, 1, "editStarted once");
    checkEqual(finished, 1, "editFinished once");
    check(changes >= 1, "clipChanged during the drag");
    // Without snapping it lands where dropped.
    f.tl->setSnapping(false);
    const Vec2 q = f.in(2);
    dragTo(f.surface, q, {q.x + 33, q.y});
    checkNear(f.tl->clip(2)->start, 13.3, 1e-9, "no snapping: where it was dropped");
    // Clip 1 and its audio (group 7) move together (clip 2 out of their way first).
    f.tl->setClips({{1, 0, 0.0, 10.0, "one", {}, 7}, {2, 0, 20.0, 10.0, "two"}, {3, 1, 0.0, 10.0, "one audio", {}, 7}});
    const Vec2 g = f.in(1);
    dragTo(f.surface, g, {g.x + 50, g.y});
    checkNear(f.tl->clip(1)->start, 5.0, 1e-9, "the dragged clip moves");
    checkNear(f.tl->clip(3)->start, 5.0, 1e-9, "and its group with it");
}

// A drag with modifiers held from the press.
void dragWith(Surface &s, Vec2 from, Vec2 to, Modifier mods) {
    const Vec2 mid{(from.x + to.x) / 2, to.y};
    const std::pair<PointerEvent::Type, Vec2> steps[] = {{PointerEvent::Type::Move, from},
                                                         {PointerEvent::Type::Press, from},
                                                         {PointerEvent::Type::Move, mid},
                                                         {PointerEvent::Type::Move, to},
                                                         {PointerEvent::Type::Release, to}};
    for (const auto &[type, at] : steps) {
        PointerEvent e = pointer(type, at);
        e.modifiers = mods;
        s.dispatch(e);
    }
}

void linkingWithAlt() {
    Fixture f;
    f.tl->setSnapping(false);
    f.tl->setLinking(Timeline::Linking::WithAlt);
    f.tl->setClips({{1, 0, 0.0, 10.0, "one", {}, 7}, {2, 0, 20.0, 10.0, "two"}, {3, 1, 0.0, 10.0, "one audio", {}, 7}});
    // Move: alone, then with Alt its group too.
    const Vec2 g = f.in(1);
    dragTo(f.surface, g, {g.x + 50, g.y});
    checkNear(f.tl->clip(1)->start, 5.0, 1e-9, "linking with Alt: a plain drag moves the clip");
    checkNear(f.tl->clip(3)->start, 0.0, 1e-9, "alone");
    const Vec2 h = f.in(1);
    dragWith(f.surface, h, {h.x + 50, h.y}, Modifier::Alt);
    checkNear(f.tl->clip(1)->start, 10.0, 1e-9, "Alt + drag moves it");
    checkNear(f.tl->clip(3)->start, 5.0, 1e-9, "and its group by as much");
    // Trim: the right edge alone, then with Alt the group's too.
    const RectF r = f.tl->clipRect(*f.tl->clip(1));
    const float y = r.y + r.height / 2;
    dragTo(f.surface, {r.right() - 2, y}, {r.right() - 22, y});
    checkNear(f.tl->clip(1)->duration, 8.0, 1e-9, "a plain trim shortens the clip");
    checkNear(f.tl->clip(3)->duration, 10.0, 1e-9, "and not its linked clip");
    const RectF r2 = f.tl->clipRect(*f.tl->clip(1));
    dragWith(f.surface, {r2.right() - 2, y}, {r2.right() - 22, y}, Modifier::Alt);
    checkNear(f.tl->clip(1)->duration, 6.0, 1e-9, "Alt + trim shortens it");
    checkNear(f.tl->clip(3)->duration, 8.0, 1e-9, "and its linked clip by as much");
}

void trim() {
    Fixture f;
    f.tl->setSnapping(false);
    const RectF r = f.tl->clipRect(*f.tl->clip(2));
    const float y = r.y + r.height / 2;
    dragTo(f.surface, {r.right() - 2, y}, {r.right() + 48, y});
    checkNear(f.tl->clip(2)->duration, 15.0, 1e-9, "the right handle trims the end");
    checkNear(f.tl->clip(2)->start, 20.0, 1e-9, "and keeps the start");
    const RectF r2 = f.tl->clipRect(*f.tl->clip(2));
    dragTo(f.surface, {r2.x + 2, y}, {r2.x + 32, y});
    checkNear(f.tl->clip(2)->start, 23.0, 1e-9, "the left handle moves the start");
    checkNear(f.tl->clip(2)->duration, 12.0, 1e-9, "and keeps the end");
    const RectF r3 = f.tl->clipRect(*f.tl->clip(2));
    dragTo(f.surface, {r3.x + 2, y}, {r3.x + 400, y});
    checkNear(f.tl->clip(2)->duration, 0.05, 1e-9, "a clip never trims below the shortest length (no frame rate: 0.05 s)");
}

void lockedRazorFlags() {
    Fixture f;
    // Lock the audio track from its header button (the icons make them).
    Icon dot = Icon::fromSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><circle cx="12" cy="12" r="6"/></svg>)");
    f.tl->setIcons({dot, dot, dot, dot, dot, dot});
    std::size_t flagTrack = 99;
    Timeline::TrackFlag flag = Timeline::TrackFlag::Hidden;
    ScopedConnection a = f.tl->trackFlagToggled.connect([&](std::size_t t, Timeline::TrackFlag fl) {
        flagTrack = t;
        flag = fl;
    });
    const RectF r = f.tl->rect();
    const float audioMid = r.y + Timeline::kRulerHeight + 50 + 19.5f;
    // The lock is the rightmost button: 6 px in from the header's edge.
    click(f.surface, {r.x + 100 - 1 - 6 - 11, audioMid});
    checkEqual(flagTrack, std::size_t(1), "the header button names its track");
    check(flag == Timeline::TrackFlag::Locked, "the rightmost button is the lock");
    check(f.tl->tracks()[1].locked, "and the track is now locked");
    click(f.surface, {r.x + 100 - 1 - 6 - 22 - 6 - 11, audioMid});
    check(f.tl->tracks()[1].muted, "an audio track's other button mutes");

    int lockedPresses = 0;
    ScopedConnection b = f.tl->lockedClipPressed.connect([&](std::uint64_t) { ++lockedPresses; });
    const Vec2 p = f.in(3);
    dragTo(f.surface, p, {p.x + 60, p.y});
    checkEqual(lockedPresses, 1, "a press on a locked track's clip is reported");
    checkNear(f.tl->clip(3)->start, 0.0, 1e-9, "and the clip stays");

    std::uint64_t cut = 0;
    double at = 0;
    ScopedConnection c = f.tl->razor.connect([&](std::uint64_t id, double t) {
        cut = id;
        at = t;
    });
    f.tl->setTool(Timeline::Tool::Razor);
    click(f.surface, f.in(2, 45));
    checkEqual(cut, std::uint64_t(2), "the razor names the clip");
    checkNear(at, 24.5, 1e-6, "and the time it was pressed at");
    checkNear(f.tl->clip(2)->duration, 10.0, 1e-9, "the timeline leaves the split to its owner");
}

void renaming() {
    Fixture f;
    std::size_t renamed = 99;
    String to;
    ScopedConnection a = f.tl->trackRenamed.connect([&](std::size_t t, const String &n) {
        renamed = t;
        to = n;
    });
    auto doubleClick = [&](Vec2 at) {
        f.surface.dispatch(pointer(PointerEvent::Type::Move, at));
        PointerEvent press = pointer(PointerEvent::Type::Press, at);
        f.surface.dispatch(press);
        f.surface.dispatch(pointer(PointerEvent::Type::Release, at));
        press.clickCount = 2;
        f.surface.dispatch(press);
        f.surface.dispatch(pointer(PointerEvent::Type::Release, at));
    };
    const RectF name = f.tl->trackNameRect(1);
    doubleClick({name.x + 10, name.y + name.height / 2});
    check(!f.tl->renamingTrack(), "names are not editable unless asked for");

    f.tl->setTrackNamesEditable(true);
    doubleClick({name.x + 10, name.y + name.height / 2});
    check(f.tl->renamingTrack() == std::optional<std::size_t>(1), "a double click on a name edits it");
    TextEvent typed;
    typed.text = "Audio - Game";
    f.surface.dispatch(typed); // replaces the selected old name
    KeyEvent enter;
    enter.key = Key::Enter;
    f.surface.dispatch(enter);
    check(!f.tl->renamingTrack(), "Enter finishes");
    checkEqual(renamed, std::size_t(1), "trackRenamed names the track");
    checkEqual(to, String("Audio - Game"), "and the new name");
    checkEqual(f.tl->tracks()[1].name, String("Audio - Game"), "which the track now has");

    renamed = 99;
    f.tl->renameTrack(0);
    TextEvent other;
    other.text = "Nope";
    f.surface.dispatch(other);
    KeyEvent escape;
    escape.key = Key::Escape;
    f.surface.dispatch(escape);
    check(!f.tl->renamingTrack(), "Escape cancels");
    checkEqual(f.tl->tracks()[0].name, String("Video"), "keeping the old name");
    checkEqual(renamed, std::size_t(99), "without a rename");

    f.tl->renameTrack(0);
    TextEvent third;
    third.text = "Video - Screen";
    f.surface.dispatch(third);
    click(f.surface, f.in(2)); // a click elsewhere keeps it
    checkEqual(f.tl->tracks()[0].name, String("Video - Screen"), "a click elsewhere keeps the name");
}

void multiSelect() {
    Fixture f;
    std::vector<std::uint64_t> last;
    ScopedConnection a = f.tl->selectionChanged.connect([&](const std::vector<std::uint64_t> &ids) { last = ids; });
    // A box from an empty spot over clips 1 and 2 on the video track
    // (clip 1 spans 0-10 s, clip 2 20-30 s; 10 px per second after a 100 px header).
    const RectF r = f.tl->rect();
    const float videoMid = r.y + Timeline::kRulerHeight + 25;
    const Vec2 from{r.x + 100 + 350, videoMid - 20};
    dragTo(f.surface, from, {r.x + 100 + 5, videoMid + 5});
    check(f.tl->isSelected(1) && f.tl->isSelected(2) && !f.tl->isSelected(3), "a box selects the clips it touches");
    checkEqual(last.size(), std::size_t(2), "and says so");

    // Ctrl + click adds the audio clip; again takes it out.
    PointerEvent press = pointer(PointerEvent::Type::Press, f.in(3));
    press.modifiers = Modifier::Control;
    f.surface.dispatch(pointer(PointerEvent::Type::Move, f.in(3)));
    f.surface.dispatch(press);
    f.surface.dispatch(pointer(PointerEvent::Type::Release, f.in(3)));
    check(f.tl->isSelected(3) && f.tl->selectedClips().size() == 3, "Ctrl + click adds a clip");
    f.surface.dispatch(press);
    f.surface.dispatch(pointer(PointerEvent::Type::Release, f.in(3)));
    check(!f.tl->isSelected(3) && f.tl->selectedClips().size() == 2, "and takes it out again");

    // A click (no drag) on one of the selected clips selects only it.
    {
        Fixture g;
        g.tl->setSelectedClips({1, 2, 3});
        click(g.surface, g.in(2));
        check(g.tl->selectedClips() == std::vector<std::uint64_t>{2}, "a click on one of several selects just it");
    }
    // Dragging one selected clip moves the others too.
    const Vec2 p = f.in(2);
    dragTo(f.surface, p, {p.x + 50, p.y});
    checkNear(f.tl->clip(2)->start, 25.0, 0.2, "the dragged clip moves");
    checkNear(f.tl->clip(1)->start, 5.0, 0.2, "and the other selected one with it");

    // A plain press on an empty spot clears the selection and seeks there.
    double seekedTo = -1;
    ScopedConnection b = f.tl->seeked.connect([&](double t) { seekedTo = t; });
    // (An empty spot on the audio track at 25 s: its clip moved to 5-15 s.)
    const Vec2 spot{r.x + 100 + 250, r.y + Timeline::kRulerHeight + 50 + 20};
    click(f.surface, spot);
    check(f.tl->selectedClips().empty(), "a press on an empty spot clears the selection");
    checkNear(seekedTo, f.tl->timeAt(spot.x), 0.05, "and moves the playhead there");
}

void wheelAndPaint() {
    Fixture f;
    double zoomed = 0;
    ScopedConnection a = f.tl->zoomChanged.connect([&](double z) { zoomed = z; });
    PointerEvent w = pointer(PointerEvent::Type::Wheel, {f.tl->xAt(10), f.tl->rect().y + 60});
    w.wheelDelta = {0, 1};
    w.modifiers = Modifier::Control;
    const float before = f.tl->xAt(10);
    f.surface.dispatch(w);
    checkNear(zoomed, 12.5, 1e-9, "Ctrl + wheel zooms in");
    checkNear(f.tl->xAt(10), before, 0.6, "around the pointer");

    // setWheelScrollsTime: the plain wheel goes forward in time, Shift + wheel scrolls the tracks.
    f.tl->setWheelScrollsTime(true);
    PointerEvent down = pointer(PointerEvent::Type::Wheel, {f.tl->xAt(10), f.tl->rect().y + 60});
    down.wheelDelta = {0, -40};
    const Vec2 was = f.tl->scrollOffset();
    f.surface.dispatch(down);
    check(f.tl->scrollOffset().x > was.x && f.tl->scrollOffset().y == was.y,
          "with wheel-scrolls-time, the wheel moves forward in time");
    const float forward = f.tl->scrollOffset().x;
    PointerEvent up = down;
    up.wheelDelta = {0, 40};
    f.surface.dispatch(up);
    check(f.tl->scrollOffset().x < forward, "and back");
    PointerEvent tracks = down;
    tracks.modifiers = Modifier::Shift;
    const float timeBefore = f.tl->scrollOffset().x;
    f.surface.dispatch(tracks);
    checkNear(f.tl->scrollOffset().x, timeBefore, 1e-6, "Shift + wheel leaves time where it is");
    f.tl->setWheelScrollsTime(false);

    f.tl->setSelectedClip(1);
    f.tl->setPlayhead(15.0);
    f.tl->setMarkers({{5.0, Color::fromRgba8(0xe3, 0x28, 0x3f), "Ace"}});
    f.tl->setBadges({{9, 0, 10.0, {}, "Crossfade"}});
    int bodies = 0;
    f.tl->paintClipBody = [&](Painter &, const Timeline::Clip &, const RectF &, const Theme &) { ++bodies; };
    Image image = Image::create(800, 300, AlphaMode::Premultiplied).value();
    {
        RasterPaintBackend backend(image);
        Painter painter(backend);
        f.surface.paint(painter);
    }
    checkEqual(bodies, 3, "every visible clip's body is painted by the owner");
    // The playhead is the error colour at the lanes' left edge.
    const std::size_t at = (std::uint32_t(f.tl->rect().y + 20) * image.width() + std::uint32_t(std::lround(f.tl->xAt(15.0)))) * 4u;
    check(image.pixels()[at] > image.pixels()[at + 2], "the playhead is drawn in the theme's red");

    std::uint64_t badge = 0;
    ScopedConnection b = f.tl->badgeSelected.connect([&](std::uint64_t id) { badge = id; });
    click(f.surface, {f.tl->xAt(10), f.tl->rect().y + Timeline::kRulerHeight + 24.5f});
    checkEqual(badge, std::uint64_t(9), "a press on a badge selects it");
    check(!f.tl->selectedClip(), "and deselects the clip");
}

// Presses and moves without the release (to look at a drag in progress).
void pressAt(Surface &s, Vec2 at, Modifier mods = Modifier::None) {
    s.dispatch(pointer(PointerEvent::Type::Move, at));
    PointerEvent p = pointer(PointerEvent::Type::Press, at);
    p.modifiers = mods;
    s.dispatch(p);
}

void ghostMoves() {
    // Two video tracks over an audio one; clip 1 on V1, clip 2 on V1 later,
    // clip 3 the audio.
    Surface surface;
    surface.setSize({800, 300});
    Timeline *tl = &surface.root().add<Timeline>();
    tl->setHeaderWidth(100);
    tl->setZoom(10);
    tl->setFrameRate(30);
    tl->setTracks({{"V2", "Top", Color::fromRgba8(0x2f, 0x3e, 0x5c), 50.0f},
                   {"V1", "Video", Color::fromRgba8(0x2f, 0x3e, 0x5c), 50.0f},
                   {"A1", "Audio", Color::fromRgba8(0x1b, 0x5a, 0x52), 40.0f, true}});
    tl->setClips({{1, 1, 0.0, 10.0, "one"}, {2, 1, 30.0, 10.0, "two"}, {3, 2, 0.0, 10.0, "sound"}});
    surface.layout();
    int started = 0, finished = 0, cancelled = 0;
    String rejected;
    ScopedConnection a = tl->editStarted.connect([&] { ++started; });
    ScopedConnection b = tl->editFinished.connect([&](std::uint64_t) { ++finished; });
    ScopedConnection c = tl->editCancelled.connect([&] { ++cancelled; });
    ScopedConnection d = tl->dropRejected.connect([&](const String &why) { rejected = why; });
    auto mid = [&](std::uint64_t id, float dx = 30) {
        const RectF r = tl->clipRect(*tl->clip(id));
        return Vec2{r.x + dx, r.y + r.height / 2};
    };
    const float topTrackY = tl->rect().y + Timeline::kRulerHeight + 25;

    // A small wobble (under the threshold) is still a click: nothing moves.
    const Vec2 p = mid(1);
    pressAt(surface, p);
    surface.dispatch(pointer(PointerEvent::Type::Move, {p.x + 3, p.y + 2}));
    surface.dispatch(pointer(PointerEvent::Type::Release, {p.x + 3, p.y + 2}));
    checkNear(tl->clip(1)->start, 0.0, 1e-9, "a press that wobbles under the threshold moves nothing");
    checkEqual(started, 0, "and edits nothing");

    // Dragging shows a ghost; the clip stays until the release.
    pressAt(surface, p);
    surface.dispatch(pointer(PointerEvent::Type::Move, {p.x + 40, p.y}));
    surface.dispatch(pointer(PointerEvent::Type::Move, {p.x + 51, topTrackY}));
    check(tl->dragging(), "a drag is in progress");
    checkNear(tl->clip(1)->start, 0.0, 1e-9, "while dragging, the clip stays where it was");
    checkEqual(tl->clip(1)->track, std::size_t(1), "and on its track");
    checkEqual(started, 0, "nothing is edited yet");
    surface.dispatch(pointer(PointerEvent::Type::Release, {p.x + 51, topTrackY}));
    checkNear(tl->clip(1)->start, 5.1, 1e-9, "on release it moves (on a whole frame)");
    checkEqual(tl->clip(1)->track, std::size_t(0), "dragged up, onto the track above");
    checkEqual(started, 1, "in one edit");
    checkEqual(finished, 1, "that finishes");

    // Escape during a drag: back where it was, no edit.
    const Vec2 q = mid(1);
    pressAt(surface, q);
    surface.dispatch(pointer(PointerEvent::Type::Move, {q.x + 100, q.y}));
    KeyEvent escape;
    escape.key = Key::Escape;
    surface.dispatch(escape);
    check(!tl->dragging(), "Escape ends the drag");
    surface.dispatch(pointer(PointerEvent::Type::Release, {q.x + 100, q.y}));
    checkNear(tl->clip(1)->start, 5.1, 1e-9, "and nothing moved");
    checkEqual(started, 1, "nor was edited");

    // A video clip let go over the audio track: refused.
    const float audioY = tl->rect().y + Timeline::kRulerHeight + 100 + 20;
    const Vec2 r2 = mid(2);
    dragTo(surface, r2, {r2.x, audioY});
    checkNear(tl->clip(2)->start, 30.0, 1e-9, "a video clip does not go on an audio track");
    checkEqual(tl->clip(2)->track, std::size_t(1), "it stays on its own");
    check(!rejected.empty(), "and the owner hears why");

    // Onto another clip: refused too (never on top of, or in place of, a clip).
    rejected.clear();
    tl->setSnapping(false);
    const Vec2 r3 = mid(2);
    dragTo(surface, r3, {r3.x - 250, r3.y}); // to 5 s on V1, where nothing is now
    checkNear(tl->clip(2)->start, 5.0, 1e-6, "onto a free place it goes");
    const Vec2 r4 = mid(2);
    dragTo(surface, r4, {r4.x, topTrackY}); // V2 has clip 1 at 5.1-15.1
    checkEqual(tl->clip(2)->track, std::size_t(1), "onto another clip it does not");
    check(rejected.find("overlap") != String::npos, "because they would overlap");
    tl->setSnapping(true);

    // Trimming: no further than the media allows.
    tl->setClips({{1, 1, 10.0, 10.0, "one"}});
    std::vector<Timeline::Clip> clips = tl->clips();
    clips[0].extendLeft = 2.0;  // 2 s of media before the clip
    clips[0].extendRight = 1.0; // and 1 s after
    tl->setClips(clips);
    surface.layout();
    tl->setSnapping(false);
    const RectF cr = tl->clipRect(*tl->clip(1));
    const float y = cr.y + cr.height / 2;
    dragTo(surface, {cr.x + 2, y}, {cr.x - 100, y});
    checkNear(tl->clip(1)->start, 8.0, 1e-9, "the left edge stops where the media starts");
    checkNear(tl->clip(1)->duration, 12.0, 1e-9, "and the right edge stays");
    const RectF cr2 = tl->clipRect(*tl->clip(1));
    dragTo(surface, {cr2.right() - 2, y}, {cr2.right() + 100, y});
    checkNear(tl->clip(1)->duration, 13.0, 1e-9, "the right edge stops where the media ends");
    checkNear(tl->clip(1)->start, 8.0, 1e-9, "and the left edge stays");
    // Escape during a trim puts it back and says so.
    const RectF cr3 = tl->clipRect(*tl->clip(1));
    pressAt(surface, {cr3.right() - 2, y});
    surface.dispatch(pointer(PointerEvent::Type::Move, {cr3.right() - 40, y}));
    checkNear(tl->clip(1)->duration, 9.2, 0.05, "a trim shows as it goes");
    surface.dispatch(escape);
    surface.dispatch(pointer(PointerEvent::Type::Release, {cr3.right() - 40, y}));
    checkNear(tl->clip(1)->duration, 13.0, 1e-9, "Escape puts the trim back");
    check(cancelled >= 1, "with editCancelled");
}

void snappingAndRange() {
    Fixture f;
    f.tl->setFrameRate(30);
    f.tl->setMarkers({{14.0, Color::fromRgba8(0xff, 0xcc, 0x00), "Marker"}});
    // Clip 2 (20-30 s) dragged so its start lands 0.5 s from the marker at
    // 14 s (5 px at 10 px/s): it snaps to it.
    const Vec2 p = f.in(2);
    dragTo(f.surface, p, {p.x - 55, p.y});
    checkNear(f.tl->clip(2)->start, 14.0, 1e-9, "a moved clip snaps to a marker");
    // The playhead dragged near a clip's edge snaps to it.
    double seeked = -1;
    ScopedConnection a = f.tl->seeked.connect([&](double t) { seeked = t; });
    const RectF r = f.tl->rect();
    dragTo(f.surface, {r.x + 100 + 50, r.y + 10}, {r.x + 100 + 97, r.y + 10});
    checkNear(seeked, 10.0, 1e-9, "the playhead snaps to a clip's end");
    // Shift + click selects everything between.
    click(f.surface, f.in(1));
    PointerEvent press = pointer(PointerEvent::Type::Press, f.in(2));
    press.modifiers = Modifier::Shift;
    f.surface.dispatch(pointer(PointerEvent::Type::Move, f.in(2)));
    f.surface.dispatch(press);
    f.surface.dispatch(pointer(PointerEvent::Type::Release, f.in(2)));
    check(f.tl->isSelected(1) && f.tl->isSelected(2), "Shift + click selects from the last clip to this one");
    check(!f.tl->isSelected(3), "on the tracks between them only");
    checkEqual(f.tl->selectedClip(), std::optional<std::uint64_t>(2), "the clicked one is the current one");
}

void dropsAndScrolling() {
    Fixture f;
    f.tl->setFrameRate(30);
    // A file dragged over the video track's empty part: a valid place.
    const float videoY = f.tl->rect().y + Timeline::kRulerHeight + 25;
    const float audioY = f.tl->rect().y + Timeline::kRulerHeight + 50 + 20;
    auto place = f.tl->previewDrop({f.tl->xAt(12.0), videoY}, 5.0, false, "file");
    check(place && place->valid && place->track == 0, "a drop over a free spot of a video track fits");
    checkNear(place ? place->start : -1, 12.0, 1e-9, "at the pointer");
    auto over = f.tl->previewDrop({f.tl->xAt(16.0), videoY}, 5.0, false, "file");
    check(over && !over->valid, "over a clip it does not (nothing is replaced)");
    auto wrong = f.tl->previewDrop({f.tl->xAt(40.0), audioY}, 5.0, false, "file");
    check(wrong && !wrong->valid, "a picture over an audio track does not");
    auto below = f.tl->previewDrop({f.tl->xAt(40.0), f.tl->rect().y + Timeline::kRulerHeight + 95}, 5.0, true, "sound");
    check(below && below->valid && below->newTrack, "below the tracks: a new track");
    check(!f.tl->previewDrop({5, videoY}, 5.0, false, "file"), "outside the lanes: nowhere");
    f.tl->clearDropPreview();
    // A transition near a cut between touching clips.
    f.tl->setClips({{1, 0, 0.0, 10.0, "one"}, {2, 0, 10.0, 10.0, "two"}});
    auto cut = f.tl->previewBoundary({f.tl->xAt(10.0) + 6, videoY});
    check(cut == std::optional<std::uint64_t>(1), "a cut between touching clips is found (the clip before it)");
    check(!f.tl->previewBoundary({f.tl->xAt(5.0), videoY}), "away from a cut: none");
    f.tl->clearDropPreview();
    // The horizontal scroll bar drags.
    f.tl->setClips({{1, 0, 0.0, 200.0, "long"}});
    f.surface.layout();
    const float barY = f.tl->rect().bottom() - 5;
    const float x0 = f.tl->rect().x + 100 + 10;
    dragTo(f.surface, {x0, barY}, {x0 + 200, barY});
    check(f.tl->scrollOffset().x > 100.0f, "dragging the scroll bar scrolls");
    // Quantizing: edits land on whole frames.
    checkNear(f.tl->quantize(1.0 / 30.0 * 7.4), 7.0 / 30.0, 1e-12, "times land on whole frames");
}

} // namespace

int main() {
    geometry();
    seekAndSelect();
    moveSnapAndGroups();
    trim();
    linkingWithAlt();
    lockedRazorFlags();
    renaming();
    multiSelect();
    wheelAndPaint();
    ghostMoves();
    snappingAndRange();
    dropsAndScrolling();
    return cfw::test::finish("TimelineTest");
}
