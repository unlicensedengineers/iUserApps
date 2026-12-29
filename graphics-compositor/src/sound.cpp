// Quick settings, the tray's status button's panel (Figma "Screens · Shell",
// 05 Quick settings), and the sound behind its volume slider. audio-manager
// keeps the master volume, mute and the output; a thread asks it twice a
// second and pokes the compositor's queue when something changed, so changes
// made elsewhere (audioctl, a device plugged in) show too. The desktop's own
// changes (the slider, the wheel over the button, the volume keys) go to
// audio-manager at once and take its reply.
//
// The panel: the network, Bluetooth, Do not disturb, Night light, Airplane
// mode and Battery saver tiles; brightness and volume; the media card while
// something plays; the battery, edit, settings and power. What the computer
// cannot do (no Bluetooth, no battery) says so on its tile.
#include "common.hpp"

#include <instantos/audio.h>

#ifdef INSTANTOS_MLIBC
#include <pthread.h>
#endif

bool gSoundPopup = false;

namespace {

constexpr std::uint32_t kPollMs = 500;
constexpr int kStep = 5;           // percent per key press or wheel notch
constexpr int kCardWidth = 380;
// What the pointer is over (a part of the panel, below), -1 nothing.
constexpr int PartNone = -1, PartTile = 0, PartTileMore = 10, PartBright = 20, PartMute = 21, PartVolume = 22,
              PartVolumeMore = 23, PartEdit = 24, PartSettings = 25, PartPower = 26;
int gHover = PartNone;
int gDragging2 = 0;   // 1 brightness, 2 volume

SoundState gState = {};
std::uint32_t gGeneration = 0;
volatile int gLock = 0;
std::Handle gWakeQueue = fail;
bool gDragging = false;

std::uint32_t gUiGeneration = 0;

void lock() {
    while (__atomic_exchange_n(&gLock, 1, __ATOMIC_ACQUIRE)) {
    }
}
void unlock() { __atomic_store_n(&gLock, 0, __ATOMIC_RELEASE); }

void copy_text(char* dst, std::size_t size, const char* src) {
    std::size_t i = 0;
    for (; src[i] && i + 1 < size; ++i) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

// The state from audio-manager's reply (and the output's name).
SoundState state_from(const ia_reply& reply, bool ok) {
    SoundState s = {};
    s.available = ok && reply.has_device;
    s.muted = reply.master_mute != 0;
    s.automatic = reply.device_auto != 0;
    s.volume = reply.master_volume > 100 ? 100 : reply.master_volume;
    s.device = reply.device;
    if (s.available && reply.device != IA_KEEP) {
        ia_device_info info = {};
        if (ia_device(reply.device, &info) == IA_OK) {
            copy_text(s.label, sizeof(s.label), info.label);
            copy_text(s.driver, sizeof(s.driver), info.name);
            s.jacks = info.jacks;
        }
    }
    return s;
}

// Stores it; whether it differs from what was there.
bool store(const SoundState& s) {
    lock();
    const bool changed = std::memcmp(&s, &gState, sizeof(s)) != 0;
    if (changed) {
        gState = s;
        ++gGeneration;
    }
    unlock();
    return changed;
}

void ui_changed() {
    lock();
    ++gUiGeneration;
    unlock();
}

// volume / mute: IA_KEEP keeps it.
void set_master(std::uint32_t volume, std::uint32_t mute) {
    ia_reply reply = {};
    const bool ok = ia_master(volume, mute, &reply) == IA_OK;
    store(state_from(reply, ok));
}

void step(int delta) {
    volume_overlay_show();
    const SoundState s = sound_state();
    if (!s.available) {
        return;
    }
    int volume = static_cast<int>(s.volume) + delta;
    volume = volume < 0 ? 0 : volume > 100 ? 100 : volume;
    // Turning it up unmutes, as on Windows.
    set_master(static_cast<std::uint32_t>(volume), delta > 0 ? 0u : IA_KEEP);
}

void toggle_mute() {
    volume_overlay_show();
    const SoundState s = sound_state();
    if (s.available) {
        set_master(IA_KEEP, s.muted ? 0u : 1u);
    }
}


void watch_sound(void*) {
    for (;;) {
        ia_reply reply = {};
        const bool ok = ia_master(IA_KEEP, IA_KEEP, &reply) == IA_OK;
        if (store(state_from(reply, ok))) {
            std::IPCMessage wake = {};   // neither event nor request: just wakes the loop
            std::queue_send(gWakeQueue, &wake, false);
        }
        std::sleep(kPollMs);
    }
}

// The value (0..100) for a pointer at x on a track.
int value_at(const Rect& track, int x) {
    const int span = track.width;
    int at = x - track.x;
    at = at < 0 ? 0 : at > span ? span : at;
    return (at * 100 + span / 2) / span;
}

// Everything the panel may cover, before or after a change, and the bar.
Rect popup_dirty(const TaskbarLayout& layout, const Rect& before) {
    return sound_popup_layout(layout).card.unite(before).unite(layout.bar);
}

void close_popup() {
    gSoundPopup = false;
    gHover = PartNone;
    gDragging = false;
    gDragging2 = 0;
    ui_changed();
}

// The per-user settings behind the tiles.
void key_of(char* out, std::size_t size, const char* key) { user_key(out, size, key); }
bool setting_on(const char* key) {
    char k[96];
    key_of(k, sizeof(k), key);
    return is_get_int(k, 0) != 0;
}
void set_setting(const char* key, long value) {
    char k[96];
    key_of(k, sizeof(k), key);
    is_set_int(k, value);
}

// A tile: is it on, what its second line says, can it be used.
bool tile_on(int tile) {
    switch (tile) {
    case TileNetwork: return gNetworkOnline && !setting_on("network.airplane");
    case TileBluetooth: return false;
    case TileDnd: return setting_on("notifications.dnd");
    case TileNightLight: return gNightLight;
    case TileAirplane: return setting_on("network.airplane");
    case TileBatterySaver: return false;
    }
    return false;
}
bool tile_available(int tile) {
    if (tile == TileBluetooth) return false;                 // no Bluetooth stack yet
    if (tile == TileBatterySaver) return battery_present();
    return true;
}
const char* tile_title(int tile) {
    static const char* const kTitles[kQuickTiles] = { "Ethernet", "Bluetooth", "Do not disturb", "Night light",
                                                       "Airplane mode", "Battery saver" };
    return kTitles[tile];
}
void tile_state(int tile, char* out, std::size_t size) {
    if (!tile_available(tile)) {
        copy_text(out, size, "Unavailable");
        return;
    }
    switch (tile) {
    case TileNetwork:
        copy_text(out, size, setting_on("network.airplane") ? "Off"
                             : !gNetworkPresent             ? "No adapter"
                             : !gNetworkLinkUp              ? "Not connected"
                             : !gNetworkOnline              ? "Connecting"
                                                            : "Connected");
        return;
    case TileNightLight:
        copy_text(out, size, gNightLight ? "Until 07:00" : "Off");
        return;
    default:
        copy_text(out, size, tile_on(tile) ? "On" : "Off");
        return;
    }
}
// The tiles that split off a chevron strip while on (Figma: Wi-Fi, Bluetooth).
bool tile_split(int tile) { return (tile == TileNetwork || tile == TileBluetooth) && tile_on(tile); }

void toggle_tile(int tile) {
    if (!tile_available(tile)) return;
    switch (tile) {
    case TileNetwork:
    case TileAirplane: {
        // The network on or off: airplane mode takes the interface down.
        const bool airplane = tile == TileAirplane ? !setting_on("network.airplane") : tile_on(TileNetwork);
        set_setting("network.airplane", airplane ? 1 : 0);
        const char* argv[] = { "/bin/netcfg", airplane ? "down" : "dhcp", nullptr };
        std::spawn(argv[0], argv);
        break;
    }
    case TileDnd:
        set_setting("notifications.dnd", setting_on("notifications.dnd") ? 0 : 1);
        break;
    case TileNightLight:
        gNightLight = !gNightLight;
        set_setting("display.night-light", gNightLight ? 1 : 0);
        break;
    }
}

int part_at(const SoundPopupLayout& p, int x, int y) {
    for (int i = 0; i < kQuickTiles; ++i) {
        if (!p.tileMore[i].empty() && p.tileMore[i].contains(x, y)) return PartTileMore + i;
        if (p.tiles[i].contains(x, y)) return PartTile + i;
    }
    if (p.brightButton.contains(x, y) || p.brightSlider.contains(x, y)) return PartBright;
    if (p.muteButton.contains(x, y)) return PartMute;
    if (p.slider.contains(x, y)) return PartVolume;
    if (p.volumeMore.contains(x, y)) return PartVolumeMore;
    if (p.edit.contains(x, y)) return PartEdit;
    if (p.settings.contains(x, y)) return PartSettings;
    if (p.power.contains(x, y)) return PartPower;
    return PartNone;
}

}  // namespace

bool gNightLight = false;
int gBrightness = 100;

// Night light and brightness as the account left them (at sign-in).
int gPointerPixels = kMaxCursorSize;
std::uint64_t gFlashUntil = 0;

void load_display_settings() {
    gNightLight = setting_on("display.night-light");
    {
        char pk[96];
        key_of(pk, sizeof(pk), "pointer.size");
        const long size = is_get_int(pk, 1);
        gPointerPixels = size <= 0 ? 18 : size >= 2 ? 32 : kMaxCursorSize;
    }
    char k[96];
    key_of(k, sizeof(k), "display.brightness");
    const long b = is_get_int(k, 100);
    gBrightness = b < 30 ? 30 : b > 100 ? 100 : static_cast<int>(b);
}

SoundState sound_state() {
    lock();
    const SoundState s = gState;
    unlock();
    return s;
}

std::uint32_t sound_generation() {
    lock();
    const std::uint32_t g = gGeneration + (gUiGeneration << 16);
    unlock();
    return g;
}

void start_sound_watch(std::Handle wakeQueue) {
    gWakeQueue = wakeQueue;
#ifdef INSTANTOS_MLIBC
    pthread_t thread;
    if (pthread_create(&thread, nullptr, [](void*) -> void* { watch_sound(nullptr); return nullptr; }, nullptr) != 0) {
        write_str("[graphics.compositor] sound watch thread failed\n");
    }
#else
    if (std::thread_create(watch_sound) == fail) {
        write_str("[graphics.compositor] sound watch thread failed\n");
    }
#endif
}

bool sound_key(const std::Event& event, const TaskbarLayout& layout, Rect* dirty) {
    if (event.type != std::EventType::Key || event.key.action == std::KeyEventAction::Release) {
        return false;
    }
    switch (event.key.keycode) {
    case std::KeyVolumeUp: step(kStep); return true;
    case std::KeyVolumeDown: step(-kStep); return true;
    case std::KeyMute:
        if (event.key.action == std::KeyEventAction::Press) toggle_mute();
        return true;
    case std::KeyEscape: {
        if (!gSoundPopup) {
            return false;
        }
        const Rect before = sound_popup_layout(layout).card;
        close_popup();
        *dirty = popup_dirty(layout, before);
        return true;
    }
    default: return false;
    }
}

// The panel (Figma: 380 wide, 8 from the screen's right and above the bar;
// its content 17 in): tiles of 169 x 56, 8 apart; the sliders' rows of 32,
// 16 apart; the footer of 41 under a line.
SoundPopupLayout sound_popup_layout(const TaskbarLayout& layout) {
    SoundPopupLayout p = {};
    const bool media = false;   // no media sessions yet: the card is left out
    const int height = 17 + 3 * 56 + 2 * 8 + 16 + 32 + 16 + 32 + 16 + (media ? 72 + 16 : 0) + 41 + 17;
    p.card = { layout.bar.right() - 8 - kCardWidth, layout.bar.y - 8 - height, kCardWidth, height };
    const int x0 = p.card.x + 17;
    int y = p.card.y + 17;
    for (int i = 0; i < kQuickTiles; ++i) {
        p.tiles[i] = { x0 + (i % 2) * (169 + 8), y + (i / 2) * (56 + 8), 169, 56 };
        if (tile_split(i)) p.tileMore[i] = { p.tiles[i].right() - 32, p.tiles[i].y, 32, 56 };
    }
    y += 3 * 56 + 2 * 8 + 16;
    p.brightButton = { x0, y, 32, 32 };
    p.brightTrack = { x0 + 44, y + 14, 268, 4 };
    p.brightSlider = { p.brightTrack.x - 8, y, p.brightTrack.width + 16, 32 };
    p.brightValue = { x0 + 346 - 40, y + 8, 40, 16 };
    y += 32 + 16;
    p.muteButton = { x0, y, 32, 32 };
    p.track = { x0 + 44, y + 14, 228, 4 };
    p.slider = { p.track.x - 8, y, p.track.width + 16, 32 };
    p.percent = { x0 + 284 - 4, y + 8, 46, 16 };
    p.volumeMore = { x0 + 318, y + 2, 28, 28 };
    y += 32 + 16;
    if (media) {
        p.media = { x0, y, 346, 72 };
        y += 72 + 16;
    }
    p.footer = { x0, y, 346, 41 };
    p.edit = { x0 + 346 - 112, y + 9, 32, 32 };
    p.settings = { x0 + 346 - 72, y + 9, 32, 32 };
    p.power = { x0 + 346 - 32, y + 9, 32, 32 };
    return p;
}

bool sound_popup_contains(const TaskbarLayout& layout, int x, int y) {
    return gSoundPopup && sound_popup_layout(layout).card.contains(x, y);
}

bool sound_pointer(const std::Event& event, const TaskbarLayout& layout, std::uint16_t previousButtons, Rect* dirty) {
    if (event.type != std::EventType::Pointer) {
        return false;
    }
    const int x = event.pointer.x;
    const int y = event.pointer.y;
    const SoundPopupLayout popup = sound_popup_layout(layout);
    const Rect before = popup.card;
    const bool onIcon = layout.sound.contains(x, y);
    const bool onCard = gSoundPopup && popup.card.contains(x, y);

    if (event.pointer.action == std::PointerEventAction::Scroll) {
        if (!onIcon && !onCard) {
            return false;
        }
        step(event.pointer.deltaY > 0 ? kStep : -kStep);
        *dirty = popup_dirty(layout, before);
        return true;
    }

    const bool leftWasDown = (previousButtons & 0x1u) != 0;
    const bool leftIsDown = (event.pointer.buttons & 0x1u) != 0;
    if (gDragging2) {
        if (!leftIsDown) {
            gDragging2 = 0;
        } else if (gDragging2 == 1) {
            const int v = value_at(popup.brightTrack, x);
            const int b = v < 30 ? 30 : v;
            if (b != gBrightness) {
                gBrightness = b;
                set_setting("display.brightness", b);
                *dirty = { 0, 0, 1 << 15, 1 << 15 };   // the whole screen dims
            }
        } else if (static_cast<int>(sound_state().volume) != value_at(popup.track, x)) {
            set_master(static_cast<std::uint32_t>(value_at(popup.track, x)), IA_KEEP);
            *dirty = popup_dirty(layout, before);
        }
        return true;
    }
    if (leftWasDown || !leftIsDown) {
        // A move: the part under the pointer is lit.
        if (gSoundPopup) {
            const int hover = onCard ? part_at(popup, x, y) : PartNone;
            if (hover != gHover) {
                gHover = hover;
                ui_changed();
                *dirty = popup_dirty(layout, before);
            }
        }
        return onCard;
    }
    // A press.
    if (onIcon) {
        if (gSoundPopup) {
            close_popup();
        } else {
            gSoundPopup = true;
            ui_changed();
        }
        *dirty = popup_dirty(layout, before);
        return true;
    }
    if (!gSoundPopup) {
        return false;
    }
    if (!onCard) {
        close_popup();   // a press elsewhere closes it and goes on
        *dirty = popup_dirty(layout, before);
        return false;
    }
    const SoundState s = sound_state();
    const int part = part_at(popup, x, y);
    if (part >= PartTileMore && part < PartTileMore + kQuickTiles) {
        close_popup();
        launch_settings(part - PartTileMore == TileNetwork ? "ethernet" : "devices");
    } else if (part >= PartTile && part < PartTile + kQuickTiles) {
        toggle_tile(part - PartTile);
        if (part - PartTile == TileNightLight) *dirty = { 0, 0, 1 << 15, 1 << 15 };
        ui_changed();
    } else if (part == PartBright) {
        if (popup.brightSlider.contains(x, y)) {
            gDragging2 = 1;
            const int v = value_at(popup.brightTrack, x);
            gBrightness = v < 30 ? 30 : v;
            set_setting("display.brightness", gBrightness);
            *dirty = { 0, 0, 1 << 15, 1 << 15 };
        }
    } else if (part == PartMute) {
        toggle_mute();
    } else if (part == PartVolume && s.available) {
        gDragging2 = 2;
        set_master(static_cast<std::uint32_t>(value_at(popup.track, x)), IA_KEEP);
    } else if (part == PartVolumeMore) {
        close_popup();
        launch_settings("sound");
    } else if (part == PartEdit || part == PartSettings) {
        close_popup();
        launch_settings(nullptr);
    } else if (part == PartPower) {
        close_popup();
        power_dialog_open();
    }
    *dirty = dirty->unite(popup_dirty(layout, before));
    return true;
}

const IconPair* sound_tray_icon(const TaskbarAssets* assets, const SoundState& state) {
    if (!assets) {
        return nullptr;
    }
    if (!state.available || state.muted || state.volume == 0) {
        return &assets->volumeOff;
    }
    return state.volume < 50 ? &assets->volumeLow : &assets->volumeHigh;
}

namespace {
// A slider (Figma): a 4 px track in the strong line, its value in the
// accent, a 16 px thumb (the on-accent colour, a 4 px accent ring).
void draw_slider(ui::Canvas& canvas, const Rect& track, int value, bool enabled) {
    const ui::Theme& t = ui::theme();
    canvas.fill_rounded(track, 2, t.border);
    const int filled = track.width * value / 100;
    const ui::Color fill = enabled ? t.accent : t.textDisabled;
    if (filled > 0) canvas.fill_rounded({ track.x, track.y, filled, track.height }, 2, fill);
    if (enabled) {
        const ui::Point centre = { track.x + filled, track.y + track.height / 2 };
        canvas.fill_circle(centre, 8, fill);
        canvas.fill_circle(centre, 4, t.accentText);
    }
}

void percent_text(int value, char* out) {
    int n = 0;
    if (value >= 100) out[n++] = '1';
    if (value >= 10) out[n++] = static_cast<char>('0' + (value / 10) % 10);
    out[n++] = static_cast<char>('0' + value % 10);
    out[n++] = '%';
    out[n] = '\0';
}
}  // namespace

void draw_sound_popup(ui::Canvas& canvas, const TaskbarLayout& layout, const TaskbarAssets* assets) {
    const ui::Theme& t = ui::theme();
    const SoundPopupLayout p = sound_popup_layout(layout);
    const SoundState s = sound_state();
    const ui::Color ink = t.color("text/primary", t.text);
    const ui::Color strong = t.color("text/strong", t.text);
    draw_drop_shadow(canvas, p.card, t.windowRadius, 56, 24, t.shadow, 0.14f);
    draw_drop_shadow(canvas, p.card, t.windowRadius, 6, 2, t.shadow, 0.08f);
    canvas.fill_rounded(p.card, t.windowRadius, t.color("overlay/bg", t.window));
    canvas.frame(p.card, t.color("overlay/border", t.border), 1, t.windowRadius);
    auto icon = [&](const ui::Image& image, int x, int y) {
        if (image.valid()) canvas.image(image, ui::Point { x, y });
    };

    // The tiles: on in the accent (a split one's chevron strip in the deep
    // accent), off raised; the icon 18 px, the title (Medium 12) over its
    // state (Regular 12).
    for (int i = 0; i < kQuickTiles; ++i) {
        const Rect r = p.tiles[i];
        const bool on = tile_on(i);
        const bool hover = gHover == PartTile + i;
        canvas.fill_rounded(r, 12, on ? (hover ? t.accentHover : t.accent) : (hover ? t.controlHover : t.subtle));
        if (!p.tileMore[i].empty()) {
            const Rect m = p.tileMore[i];
            canvas.fill_rounded(m, 12, t.accentPressed);
            canvas.fill({ m.x, m.y, 12, m.height }, t.accentPressed);
            if (assets) icon(assets->qsChevronOn, m.x + 8, m.y + 20);
        }
        if (assets) icon(on ? assets->qsOn[i] : assets->qsOff[i], r.x + 12, r.y + 19);
        char state[32];
        tile_state(i, state, sizeof(state));
        const ui::Color title = !tile_available(i) ? t.textDim : on ? t.accentText : ink;
        canvas.text({ r.x + 40, r.y + 12, r.width - 48 - (p.tileMore[i].empty() ? 0 : 32), 16 }, tile_title(i),
                    t.fontSmallMedium(), title, ui::AlignLeft | ui::AlignMiddle);
        canvas.text({ r.x + 40, r.y + 28, r.width - 48 - (p.tileMore[i].empty() ? 0 : 32), 16 }, state, t.fontSmall(),
                    on ? t.accentText : t.textDim, ui::AlignLeft | ui::AlignMiddle);
    }

    // Brightness and volume: the 32 px button (raised), the slider, the
    // value in JetBrains Mono 12; volume's chevron opens Sound settings.
    char value[6];
    canvas.fill_rounded(p.brightButton, 8, gHover == PartBright ? t.controlHover : t.subtle);
    if (assets) icon(assets->qsSun, p.brightButton.x + 8, p.brightButton.y + 8);
    draw_slider(canvas, p.brightTrack, gBrightness, true);
    percent_text(gBrightness, value);
    canvas.text(p.brightValue, value, mono12(), strong, ui::AlignRight | ui::AlignMiddle);

    canvas.fill_rounded(p.muteButton, 8, gHover == PartMute ? t.controlHover : s.muted ? t.accentSoft : t.subtle);
    if (assets) {
        const int which = !s.available || s.muted || s.volume == 0 ? 0 : s.volume < 50 ? 1 : 2;
        icon(assets->qsVolume[which], p.muteButton.x + 8, p.muteButton.y + 8);
    }
    draw_slider(canvas, p.track, s.available ? static_cast<int>(s.volume) : 0, s.available && !s.muted);
    percent_text(s.available ? static_cast<int>(s.volume) : 0, value);
    canvas.text(p.percent, s.available ? value : "\xE2\x80\x94", mono12(), s.available ? strong : t.textDim,
                ui::AlignRight | ui::AlignMiddle);
    if (gHover == PartVolumeMore) canvas.fill_rounded(p.volumeMore, 8, t.controlHover);
    if (assets) icon(assets->qsChevron, p.volumeMore.x + 6, p.volumeMore.y + 6);

    // The footer: the battery (when there is one), then edit, settings and
    // power.
    canvas.fill({ p.footer.x, p.footer.y, p.footer.width, 1 }, t.color("overlay/border", t.border));
    if (battery_present() && assets) icon(assets->qsBattery, p.footer.x, p.footer.y + 17);
    const Rect buttons[3] = { p.edit, p.settings, p.power };
    const ui::Image* images[3] = { assets ? &assets->qsEdit : nullptr, assets ? &assets->qsSettings : nullptr,
                                   assets ? &assets->qsPower : nullptr };
    for (int i = 0; i < 3; ++i) {
        if (gHover == PartEdit + i) canvas.fill_rounded(buttons[i], 8, t.controlHover);
        if (images[i]) icon(*images[i], buttons[i].x + 8, buttons[i].y + 8);
    }
}

// Night light (warmer: less blue and green) and brightness, over what was
// just drawn into the scene (the canvas's clip).
void apply_display_filter(ui::Canvas& canvas) {
    if (!gNightLight && gBrightness >= 100) return;
    const Rect area = canvas.clip();
    std::uint32_t* pixels = canvas.pixels();
    const int pitch = canvas.pitch();
    const int b = gBrightness < 30 ? 30 : gBrightness > 100 ? 100 : gBrightness;
    const int kr = 256 * b / 100;
    const int kg = (gNightLight ? 232 : 256) * b / 100;
    const int kb = (gNightLight ? 184 : 256) * b / 100;
    for (int y = area.y; y < area.bottom(); ++y) {
        std::uint32_t* row = pixels + y * pitch;
        for (int x = area.x; x < area.right(); ++x) {
            const std::uint32_t p = row[x];
            const std::uint32_t r = (((p >> 16) & 0xFF) * kr) >> 8;
            const std::uint32_t g = (((p >> 8) & 0xFF) * kg) >> 8;
            const std::uint32_t bl = ((p & 0xFF) * kb) >> 8;
            row[x] = (p & 0xFF000000u) | (r << 16) | (g << 8) | bl;
        }
    }
}
