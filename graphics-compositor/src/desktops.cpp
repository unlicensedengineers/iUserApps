// Virtual desktops (Figma "Screens · Shell", 07 Window switcher: Desktop 1,
// Desktop 2, +): each window is on the desktop that was showing when it
// first appeared. Switching minimizes the windows of the one left and brings
// back those it had minimized on the one entered. Super+Left/Right switch;
// the switcher shows the desktops and adds one with +. At most four.
#include "common.hpp"

namespace {

constexpr int kMaxDesktops = 4;
constexpr int kMaxPlaced = 128;
struct Placement { std::uint64_t id; int desktop; };
Placement gPlaced[kMaxPlaced];
int gPlacedCount = 0;
int gCount = 1;
int gCurrent = 0;
// The windows switching away minimized, per desktop.
std::uint64_t gHidden[kMaxDesktops][64];
int gHiddenCount[kMaxDesktops] = {};

int find(std::uint64_t id) {
    for (int i = 0; i < gPlacedCount; ++i) {
        if (gPlaced[i].id == id) return i;
    }
    return -1;
}

}  // namespace

int desktop_count() { return gCount; }
int desktop_current() { return gCurrent; }

// Puts windows not seen before on the current desktop; forgets closed ones.
void desktops_track(const std::WindowInfo* windows, std::uint64_t count) {
    int kept = 0;
    for (int i = 0; i < gPlacedCount; ++i) {
        bool alive = false;
        for (std::uint64_t k = 0; k < count && !alive; ++k) {
            alive = windows[k].id == gPlaced[i].id && (windows[k].state & std::WindowStateClosed) == 0;
        }
        if (alive) gPlaced[kept++] = gPlaced[i];
    }
    gPlacedCount = kept;
    for (std::uint64_t k = 0; k < count; ++k) {
        if ((windows[k].state & std::WindowStateClosed) != 0 || find(windows[k].id) >= 0) continue;
        if (gPlacedCount < kMaxPlaced) gPlaced[gPlacedCount++] = { windows[k].id, gCurrent };
    }
}

int desktop_of(std::uint64_t windowId) {
    const int i = find(windowId);
    return i >= 0 ? gPlaced[i].desktop : gCurrent;
}

void desktop_switch(int target) {
    if (target < 0 || target >= gCount || target == gCurrent) return;
    std::WindowInfo windows[64];
    const std::uint64_t count = fetch_windows(windows, 64);
    desktops_track(windows, count);
    // A window brought back from the taskbar while on another desktop has
    // come to this one.
    for (std::uint64_t k = 0; k < count; ++k) {
        const std::WindowInfo& w = windows[k];
        const int i = find(w.id);
        if (i >= 0 && (w.state & (std::WindowStateMinimized | std::WindowStateClosed)) == 0) gPlaced[i].desktop = gCurrent;
    }
    gHiddenCount[gCurrent] = 0;
    for (std::uint64_t k = 0; k < count; ++k) {
        const std::WindowInfo& w = windows[k];
        if ((w.state & (std::WindowStateClosed | std::WindowStateMinimized)) != 0 || is_popup(w) || !session_owns(w)) continue;
        if (desktop_of(w.id) != gCurrent) continue;
        std::compositor_control_window(w.id, std::WindowControlAction::Minimize);
        if (gHiddenCount[gCurrent] < 64) gHidden[gCurrent][gHiddenCount[gCurrent]++] = w.id;
    }
    gCurrent = target;
    for (int i = 0; i < gHiddenCount[target]; ++i) std::compositor_focus_window(gHidden[target][i]);
    gHiddenCount[target] = 0;
}

void desktop_add() {
    if (gCount >= kMaxDesktops) return;
    ++gCount;
    desktop_switch(gCount - 1);
}

bool desktops_key(const std::Event& event) {
    if (event.type != std::EventType::Key || event.key.action == std::KeyEventAction::Release) return false;
    if ((event.key.modifiers & std::KeyModifierSuper) == 0) return false;
    if (event.key.keycode == std::KeyLeft || event.key.keycode == std::KeyRight) start_super_used();
    if (event.key.keycode == std::KeyLeft) {
        desktop_switch(gCurrent - 1);
        return true;
    }
    if (event.key.keycode == std::KeyRight) {
        desktop_switch(gCurrent + 1);
        return true;
    }
    return false;
}
