// The taskbar's tray popup (audio plan step 7; Aster, Figma 01/01b). audio-
// manager keeps the master volume, mute and the output; a thread asks it twice
// a second and pokes the compositor's queue when something changed, so
// changes made elsewhere (audioctl, a device plugged in) show too. The
// desktop's own changes (the popup, the wheel over the icon, the volume keys)
// go to audio-manager at once and take its reply.
//
// The popup (plans/settings-app.md 2.4a): "Sound", the output picker (the
// device's own icon; a click grows its border downward around the list of
// Auto and every device, and the popup grows upward), mute and the volume
// slider, then the network row, which opens Settings.
#include "common.hpp"

#include <instantos/audio.h>

#ifdef INSTANTOS_MLIBC
#include <pthread.h>
#endif

bool gSoundPopup = false;

namespace {

constexpr std::uint32_t kPollMs = 500;
constexpr int kStep = 5;           // percent per key press or wheel notch
constexpr int kCardWidth = 300;
constexpr int kPickerHeight = 36;
constexpr int kListRowHeight = 44;
constexpr int kListFootHeight = 40;
constexpr int kMaxOutputs = 8;

SoundState gState = {};
std::uint32_t gGeneration = 0;
volatile int gLock = 0;
std::Handle gWakeQueue = fail;
bool gDragging = false;

// The picker's list, read from the kernel when it opens.
struct Output {
    std::uint32_t slot;
    char label[64];
    char driver[16];
    std::uint32_t jacks;
};
bool gListOpen = false;
Output gOutputs[kMaxOutputs];
int gOutputCount = 0;
// What the pointer is over in the popup: -1 nothing, 0.. a list row (0 Auto),
// kHoverMore the list's foot, kHoverNetwork the network row.
constexpr int kHoverMore = 100;
constexpr int kHoverNetwork = 101;
int gHover = -1;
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
    const SoundState s = sound_state();
    if (s.available) {
        set_master(IA_KEEP, s.muted ? 0u : 1u);
    }
}

void choose_output(std::uint32_t slot) {
    ia_reply reply = {};
    const bool ok = ia_set_device(slot, &reply) == IA_OK;
    store(state_from(reply, ok));
}

void read_outputs() {
    gOutputCount = 0;
    for (std::uint32_t slot = 0; slot < kMaxOutputs && gOutputCount < kMaxOutputs; ++slot) {
        ia_device_info info = {};
        const int status = ia_device(slot, &info);
        if (status == IA_ERR_NO_DEVICE) {
            break;
        }
        if (status != IA_OK || !info.present) {
            continue;
        }
        Output& out = gOutputs[gOutputCount++];
        out.slot = slot;
        copy_text(out.label, sizeof(out.label), info.label[0] ? info.label : info.name);
        copy_text(out.driver, sizeof(out.driver), info.name);
        out.jacks = info.jacks;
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

// The slider's value for a pointer at x.
std::uint32_t volume_at(const SoundPopupLayout& popup, int x) {
    const int span = popup.track.width;
    int at = x - popup.track.x;
    at = at < 0 ? 0 : at > span ? span : at;
    return static_cast<std::uint32_t>((at * 100 + span / 2) / span);
}

// Everything the popup may cover, before or after a change, and the bar.
Rect popup_dirty(const TaskbarLayout& layout, const Rect& before) {
    return sound_popup_layout(layout).card.unite(before).unite(layout.bar);
}

bool contains(const char* text, const char* word) {
    for (; *text; ++text) {
        std::size_t i = 0;
        while (word[i] && text[i] && (text[i] | 0x20) == (word[i] | 0x20)) {
            ++i;
        }
        if (!word[i]) {
            return true;
        }
    }
    return false;
}

// The icon of an output's kind: a USB headset or headphones, headphones in
// the jack, else speakers. Never the volume glyph (that is the mute button's).
const IconPair& output_icon(const TaskbarAssets& assets, const char* driver, const char* label, std::uint32_t jacks) {
    if (contains(label, "headset")) {
        return assets.headset;
    }
    if (contains(label, "headphone") || (jacks & 1u) != 0 || contains(driver, "usb")) {
        return assets.headphones;
    }
    return assets.speaker;
}

const char* output_kind(const char* driver) {
    return contains(driver, "usb") ? "USB" : "Built-in";
}

void close_popup() {
    gSoundPopup = false;
    gListOpen = false;
    gHover = -1;
    gDragging = false;
    ui_changed();
}

// What the pointer is over (gHover's values).
int hover_at(const SoundPopupLayout& p, int x, int y) {
    if (p.rows > 0) {
        for (int i = 0; i < p.rows; ++i) {
            if (sound_picker_row(p, i).contains(x, y)) {
                return i;
            }
        }
        if (sound_picker_more(p).contains(x, y)) {
            return kHoverMore;
        }
    }
    if (p.network.contains(x, y)) {
        return kHoverNetwork;
    }
    return -1;
}

}  // namespace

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
        // The list first, then the popup.
        const Rect before = sound_popup_layout(layout).card;
        if (gListOpen) {
            gListOpen = false;
            gHover = -1;
            ui_changed();
        } else {
            close_popup();
        }
        *dirty = popup_dirty(layout, before);
        return true;
    }
    default: return false;
    }
}

SoundPopupLayout sound_popup_layout(const TaskbarLayout& layout) {
    SoundPopupLayout p = {};
    p.rows = gListOpen ? gOutputCount + 1 : 0;
    const int picker = gListOpen ? kPickerHeight + 1 + 4 + p.rows * kListRowHeight + 4 + kListFootHeight : kPickerHeight;
    // Sound title 40, the picker, 8, mute row 32, 12, divider, 6, the network
    // row 52, 6.
    const int height = 40 + picker + 8 + 32 + 12 + 1 + 6 + 52 + 6;
    p.card = { layout.bar.right() - kCardWidth, layout.bar.y - 8 - height, kCardWidth, height };
    p.title = { p.card.x + 16, p.card.y + 12, p.card.width - 32, 22 };
    p.picker = { p.card.x + 12, p.card.y + 40, p.card.width - 24, picker };
    p.mute = { p.card.x + 12, p.picker.bottom() + 8, 32, 32 };
    p.percent = { p.card.right() - 16 - 40, p.mute.y, 40, p.mute.height };
    p.track = { p.card.x + 56, p.mute.y + 14, 176, 4 };
    p.slider = { p.track.x - 10, p.mute.y, p.track.width + 20, p.mute.height };
    p.network = { p.card.x + 6, p.mute.bottom() + 12 + 1 + 6, p.card.width - 12, 52 };
    return p;
}

Rect sound_picker_row(const SoundPopupLayout& p, int i) {
    return { p.picker.x + 4, p.picker.y + kPickerHeight + 1 + 4 + i * kListRowHeight, p.picker.width - 8, kListRowHeight };
}

Rect sound_picker_more(const SoundPopupLayout& p) {
    return { p.picker.x + 1, p.picker.bottom() - kListFootHeight, p.picker.width - 2, kListFootHeight - 1 };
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
    const bool onIcon = layout.sound.contains(x, y) || layout.network.contains(x, y);
    const bool onCard = gSoundPopup && popup.card.contains(x, y);

    if (event.pointer.action == std::PointerEventAction::Scroll) {
        if (!onIcon && !(onCard && !popup.picker.contains(x, y))) {
            return onCard;
        }
        step(event.pointer.deltaY > 0 ? kStep : -kStep);
        *dirty = popup_dirty(layout, before);
        return true;
    }

    const bool leftWasDown = (previousButtons & 0x1u) != 0;
    const bool leftIsDown = (event.pointer.buttons & 0x1u) != 0;
    if (gDragging) {
        if (!leftIsDown) {
            gDragging = false;
        } else if (sound_state().volume != volume_at(popup, x)) {
            set_master(volume_at(popup, x), IA_KEEP);
            *dirty = popup_dirty(layout, before);
        }
        return true;
    }
    if (leftWasDown || !leftIsDown) {
        // A move: the row under the pointer is lit.
        if (gSoundPopup) {
            const int hover = onCard ? hover_at(popup, x, y) : -1;
            if (hover != gHover) {
                gHover = hover;
                ui_changed();
                *dirty = popup_dirty(layout, before);
            }
        }
        return onCard;   // moves over the popup are its own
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
    if (gListOpen) {
        const int hit = hover_at(popup, x, y);
        if (hit >= 0 && hit < popup.rows) {
            choose_output(hit == 0 ? IA_KEEP : gOutputs[hit - 1].slot);
            gListOpen = false;
            gHover = -1;
            ui_changed();
        } else if (hit == kHoverMore) {
            close_popup();
            launch_settings("sound");
        } else if (Rect { popup.picker.x, popup.picker.y, popup.picker.width, kPickerHeight }.contains(x, y) ||
                   !popup.picker.contains(x, y)) {
            gListOpen = false;   // the picker again, or anywhere outside the list: the list closes
            gHover = -1;
            ui_changed();
        }
        *dirty = popup_dirty(layout, before);
        return true;
    }
    if (popup.picker.contains(x, y) && s.available) {
        read_outputs();
        gListOpen = true;
        gHover = -1;
        ui_changed();
    } else if (popup.mute.contains(x, y)) {
        toggle_mute();
    } else if (popup.slider.contains(x, y) && s.available) {
        gDragging = true;
        set_master(volume_at(popup, x), IA_KEEP);
    } else if (popup.network.contains(x, y)) {
        close_popup();
        launch_settings(!gNetworkPresent ? "network" : "ethernet");
    }
    *dirty = popup_dirty(layout, before);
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

void draw_sound_popup(ui::Canvas& canvas, const TaskbarLayout& layout, const TaskbarAssets* assets) {
    const ui::Theme& t = ui::theme();
    const SoundPopupLayout p = sound_popup_layout(layout);
    const SoundState s = sound_state();
    canvas.fill_rounded(p.card, t.cardRadius, t.window);
    canvas.frame(p.card, t.border, 1, t.cardRadius);
    canvas.text(p.title, "Sound", t.fontTitle(), t.text, ui::AlignLeft | ui::AlignMiddle);

    auto icon = [&](const ui::Image& image, int x, int y) {
        if (image.valid()) {
            canvas.image(image, ui::Point { x, y });
        }
    };

    // The output picker: the device's icon and name, a chevron; while open,
    // the same border goes on around the list.
    const Rect head = { p.picker.x, p.picker.y, p.picker.width, kPickerHeight };
    canvas.fill_rounded(p.picker, t.radius, t.window);
    canvas.frame(p.picker, gListOpen ? t.accent : t.borderControl, gListOpen ? 2 : 1, t.radius);
    if (s.available) {
        if (assets) {
            icon(output_icon(*assets, s.driver, s.label, s.jacks).normal, head.x + 10, head.y + 10);
        }
        canvas.text({ head.x + 34, head.y, head.width - 34 - 36, head.height }, s.label[0] ? s.label : "Output",
                    t.fontMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
        if (assets) {
            icon(gListOpen ? assets->chevronUp : assets->chevronDown, head.right() - 28, head.y + 10);
        }
    } else {
        canvas.text({ head.x + 12, head.y, head.width - 24, head.height }, "No audio device", t.fontMedium(), t.textDim,
                    ui::AlignLeft | ui::AlignMiddle);
    }
    if (gListOpen) {
        canvas.fill({ p.picker.x + 2, head.bottom(), p.picker.width - 4, 1 }, t.divider);
        for (int i = 0; i < p.rows; ++i) {
            const Rect row = sound_picker_row(p, i);
            const bool chosen = i == 0 ? s.automatic : !s.automatic && gOutputs[i - 1].slot == s.device;
            if (chosen) {
                canvas.fill_rounded(row, t.rowRadius, t.selection);
                canvas.fill_rounded({ row.x, row.y + (row.height - 16) / 2, 3, 16 }, 2, t.selectionMarker);
            } else if (gHover == i) {
                canvas.fill_rounded(row, t.rowRadius, t.controlHover);
            }
            const char* label = i == 0 ? "Auto" : gOutputs[i - 1].label;
            char sub[64] = {};
            if (i == 0) {
                copy_text(sub, sizeof(sub), "Uses the device plugged in last");
            } else {
                copy_text(sub, sizeof(sub), output_kind(gOutputs[i - 1].driver));
                if (chosen || (s.automatic && gOutputs[i - 1].slot == s.device)) {
                    const std::size_t n = std::strlen(sub);
                    copy_text(sub + n, sizeof(sub) - n, " \xC2\xB7 in use");
                }
            }
            if (assets) {
                const IconPair& kind = i == 0 ? assets->plug
                                              : output_icon(*assets, gOutputs[i - 1].driver, gOutputs[i - 1].label,
                                                            gOutputs[i - 1].jacks);
                icon(kind.pick(chosen), row.x + 10, row.y + 14);
                if (chosen) {
                    icon(assets->check, row.right() - 32, row.y + 14);
                }
            }
            canvas.text({ row.x + 34, row.y + 5, row.width - 34 - 40, 17 }, label, chosen ? t.fontMedium() : t.font(),
                        chosen ? t.accent : t.text, ui::AlignLeft | ui::AlignMiddle);
            canvas.text({ row.x + 34, row.y + 23, row.width - 34 - 40, 15 }, sub, t.fontSmall(), t.textDim,
                        ui::AlignLeft | ui::AlignMiddle);
        }
        const Rect more = sound_picker_more(p);
        canvas.fill({ p.picker.x + 2, more.y, p.picker.width - 4, 1 }, t.divider);
        canvas.text({ more.x + 11, more.y + 1, more.width - 22, more.height - 1 }, "More sound settings",
                    t.fontMedium(), gHover == kHoverMore ? t.accentHover : t.accent, ui::AlignLeft | ui::AlignMiddle);
    }

    // Mute, the slider and its value.
    canvas.fill_rounded(p.mute, t.radius, s.muted ? t.accentSoft : t.window);
    canvas.frame(p.mute, t.borderControl, 1, t.radius);
    if (assets) {
        const int which = !s.available || s.muted || s.volume == 0 ? 0 : s.volume < 50 ? 1 : 2;
        icon(assets->soundButton[which], p.mute.x + (p.mute.width - 16) / 2, p.mute.y + (p.mute.height - 16) / 2);
    }
    canvas.fill_rounded(p.track, 2, t.subtle);
    canvas.frame(p.track, t.borderControl, 1, 2);
    const int filled = p.track.width * static_cast<int>(s.available ? s.volume : 0) / 100;
    const ui::Color fill = !s.available || s.muted ? t.textDisabled : t.accent;
    if (filled > 0) {
        canvas.fill_rounded({ p.track.x, p.track.y, filled, p.track.height }, 2, fill);
    }
    if (s.available) {
        // The thumb: a 20 px accent disc with a 4 px ring of the surface.
        const ui::Point centre = { p.track.x + filled, p.track.y + p.track.height / 2 };
        canvas.fill_circle(centre, 10, fill);
        canvas.fill_circle(centre, 6, fill);
        canvas.frame({ centre.x - 10, centre.y - 10, 20, 20 }, t.window, 4, 10);
    }
    char percent[6] = {};
    const std::uint32_t v = s.available ? s.volume : 0u;
    int n = 0;
    if (v >= 100) percent[n++] = '1';
    if (v >= 10) percent[n++] = static_cast<char>('0' + (v / 10) % 10);
    percent[n++] = static_cast<char>('0' + v % 10);
    percent[n++] = '%';
    canvas.text(p.percent, percent, t.fontTitle(), s.available ? t.text : t.textDim, ui::AlignRight | ui::AlignMiddle);

    // The network row: a link into Settings.
    canvas.fill({ p.card.x, p.network.y - 6 - 1, p.card.width, 1 }, t.divider);
    if (gHover == kHoverNetwork) {
        canvas.fill_rounded(p.network, t.radius, t.subtle);
    }
    const Rect tile = { p.network.x + 6, p.network.y + 10, 32, 32 };
    canvas.fill_rounded(tile, t.radius, t.accentSoft);
    if (assets) {
        icon(assets->networkRow, tile.x + 8, tile.y + 8);
    }
    char status[48] = {};
    if (!gNetworkPresent) {
        copy_text(status, sizeof(status), "No network adapter");
    } else if (!gNetworkLinkUp) {
        copy_text(status, sizeof(status), "Cable unplugged");
    } else if (!gNetworkOnline || gNetworkAddress == 0) {
        copy_text(status, sizeof(status), "Connecting\xE2\x80\xA6");
    } else {
        copy_text(status, sizeof(status), "Connected \xC2\xB7 ");
        std::size_t at = std::strlen(status);
        const std::uint32_t a = gNetworkAddress;
        for (int octet = 0; octet < 4; ++octet) {
            // NetConfig addresses are in network order: the first octet lowest.
            const std::uint32_t value = (a >> (8 * octet)) & 0xFF;
            char digits[4] = {};
            int k = 0;
            if (value >= 100) digits[k++] = static_cast<char>('0' + value / 100);
            if (value >= 10) digits[k++] = static_cast<char>('0' + (value / 10) % 10);
            digits[k++] = static_cast<char>('0' + value % 10);
            copy_text(status + at, sizeof(status) - at, digits);
            at = std::strlen(status);
            if (octet < 3 && at + 1 < sizeof(status)) {
                status[at++] = '.';
                status[at] = '\0';
            }
        }
    }
    canvas.text({ tile.right() + 12, p.network.y + 8, 200, 17 }, "Wired network", t.fontMedium(), t.text,
                ui::AlignLeft | ui::AlignMiddle);
    canvas.text({ tile.right() + 12, p.network.y + 27, 200, 15 }, status, t.fontSmall(), t.textDim,
                ui::AlignLeft | ui::AlignMiddle);
    if (assets) {
        icon(assets->chevronRight, p.network.right() - 30, p.network.y + 18);
    }
}
