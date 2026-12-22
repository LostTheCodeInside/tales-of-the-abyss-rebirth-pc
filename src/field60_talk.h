// f60-talk-1219 (GitHub issue 20): a dialogue or scene opening / closing (the field map object's talk bit +8 bit 0 or
// its lock bits +0x264) costs a few slow frames (the window, the voice, the camera). At 60 that spike landed in the open
// guard window and fell back to 30. A change of the flag while the field runs at 60 now settles as after a step up (the
// guard's kStepSettle frames, where only a stall falls back) and starts the open window again. A dialogue that stays slow
// is judged by the windows after the settle as before, and a flag that flips often settles at most once per kSceneGap
// field frames (a settle, the window whose sound is not judged, one full judged window), so a slow
// scene can never hide behind its own edges. Pure (no clock, no I/O): the unit test feeds it frame sequences.
#pragma once

namespace toa::field60::rules
{
constexpr int kSceneGap = 30 + 2 * 60; // field frames from one edge settle to the next one

struct SceneEdge
{
    bool was = false, known = false; // the last field frame's flag; known: there was a field frame since the field was left
    int since = kSceneGap;           // field frames since the last edge settle (capped)
};

// Every frame, before any branch of the guard: whether the talk / scene flag changed since the last field frame. Outside
// the field the baseline is dropped: the first field frame after a battle / menu / load only sets it (the entry has its
// own settle).
inline bool sceneEdge(SceneEdge &e, bool field, bool scene)
{
    if (!field)
    {
        e.known = false;
        return false;
    }
    if (e.since < kSceneGap)
        ++e.since;
    const bool edge = e.known && scene != e.was;
    e.was = scene;
    e.known = true;
    return edge;
}

// Where the settle would be applied: an edge of this frame at 60 (at60) settles unless one did within kSceneGap; only
// a settle that is applied starts the gap.
inline bool sceneSettles(SceneEdge &e, bool edge, bool at60)
{
    if (!edge || !at60 || e.since < kSceneGap)
        return false;
    e.since = 0;
    return true;
}
} // namespace toa::field60::rules
