// The power dialog (Figma "Screens · Shell", 10 Power dialog): over the
// dimmed desktop, "Turn off <device>?", the choices Sleep, Restart, Shut down
// and Sign out (Shut down picked), Cancel and the choice's button. The footer
// of the launcher and of Quick settings open it.
//
// Not yet: the list of apps with unsaved work (apps cannot tell the desktop
// yet) and the update note (there are no updates yet); Sleep, until the
// system can suspend.
#include "common.hpp"

namespace {

constexpr int ChoiceSleep = 0, ChoiceRestart = 1, ChoiceShutDown = 2, ChoiceSignOut = 3, kChoices = 4;
enum Part { PartNone = -1, PartChoice = 0, PartCancel = 10, PartGo };

bool gOpen = false;
int gChoice = ChoiceShutDown;
int gHover = PartNone;
int gW = 0, gH = 0;
ui::Image gIcon, gChoiceIcons[kChoices], gChoiceIconsOn[kChoices], gChoiceIconsOff[kChoices];
bool gIconsLoaded = false;

void load_icons() {
    if (gIconsLoaded) return;
    gIconsLoaded = true;
    const ui::Theme& t = ui::theme();
    static const char* const kNames[kChoices] = { "moon", "rotate-ccw", "power", "log-out" };
    load_line_icon(&gIcon, "power", 20, t.color("text/primary", t.text));
    for (int i = 0; i < kChoices; ++i) {
        load_line_icon(&gChoiceIcons[i], kNames[i], 20, t.color("text/strong", t.text));
        load_line_icon(&gChoiceIconsOn[i], kNames[i], 20, t.color("accent/soft-text", t.accent));
        load_line_icon(&gChoiceIconsOff[i], kNames[i], 20, t.textDisabled);
    }
}

bool can_sleep() { return false; }   // no suspend yet
bool can_sign_out() { return greeter_enabled() && session_account() != nullptr; }
bool available(int choice) {
    return choice == ChoiceSleep ? can_sleep() : choice == ChoiceSignOut ? can_sign_out() : true;
}

void device_name(char* out, std::size_t size) {
    out[0] = '\0';
    if (is_get("device.name", out, static_cast<std::uint32_t>(size)) <= 0 || !out[0]) {
        const char kDefault[] = "zandex";
        std::size_t n = 0;
        for (; kDefault[n] && n + 1 < size; ++n) out[n] = kDefault[n];
        out[n] = '\0';
    }
}

const char* kLabels[kChoices] = { "Sleep", "Restart", "Shut down", "Sign out" };
const char* kUpdateLabels[kChoices] = { "Sleep", "Update and restart", "Update and shut down", "Sign out" };
constexpr const char* kLine = "Open apps will close. Save your work first.";
constexpr const char* kUpdateLine = "An update installs as Zandex restarts. Save your work first.";

// The card (Figma: 480 wide, centred; content 24 in): the 40 px icon tile,
// the title (SemiBold 18) 16 under it, the line (Regular 13) 6 under that,
// the choices 16 under it, then 20 and the footer (61: chrome, a line).
Rect card() {
    const int height = 1 + 24 + 40 + 16 + 24 + 6 + 20 + 16 + 70 + 20 + 61 + 1;
    return { (gW - 480) / 2, (gH - kTaskbarHeight - height) / 2, 480, height };   // centred above the bar
}
int content_top() { return card().y + 1 + 24; }
Rect choice_rect(int i) {
    const Rect c = card();
    const int y = content_top() + 40 + 16 + 24 + 6 + 20 + 16;
    const int x = c.x + 25 + (i * (430 - 101) + 1) / 3;
    return { x, y, 101, 66 };
}
Rect footer() { const Rect c = card(); return { c.x + 1, c.bottom() - 1 - 61, c.width - 2, 61 }; }
const char* go_label() { return (update_ready() ? kUpdateLabels : kLabels)[gChoice]; }
Rect go_button() {
    const Rect f = footer();
    const int w = ui::theme().fontMedium().width(go_label()) + 24;
    return { f.right() - 24 - w, f.y + 15, w, 32 };
}
Rect cancel_button() {
    const Rect go = go_button();
    const int w = ui::theme().fontMedium().width("Cancel") + 26;
    return { go.x - 8 - w, go.y, w, 32 };
}

int part_at(int x, int y) {
    for (int i = 0; i < kChoices; ++i) {
        if (choice_rect(i).contains(x, y)) return PartChoice + i;
    }
    if (cancel_button().contains(x, y)) return PartCancel;
    if (go_button().contains(x, y)) return PartGo;
    return PartNone;
}

void close() {
    gOpen = false;
    gHover = PartNone;
}

void go() {
    const int choice = gChoice;
    close();
    switch (choice) {
    case ChoiceRestart: system_power(true); break;
    case ChoiceShutDown: system_power(false); break;
    case ChoiceSignOut: session_sign_out(); break;
    default: break;
    }
}

}  // namespace

bool update_ready() {
    char state[16] = {};
    return is_get("update.state", state, sizeof(state)) > 0 && std::strcmp(state, "ready") == 0;
}

void system_power(bool restart) {
    if (update_ready()) {
        // "restart N" / "shutdown N", N above the last request
        char last[64] = {};
        std::uint64_t n = std::gettime() * 1000 + 1;
        if (is_get("update.request", last, sizeof(last)) > 0) {
            const char* c = last;
            while (*c && *c != ' ') ++c;
            std::uint64_t prev = 0;
            for (++c; *c >= '0' && *c <= '9'; ++c) prev = prev * 10 + static_cast<std::uint64_t>(*c - '0');
            if (prev >= n) n = prev + 1;
        }
        char request[64] = {};
        std::size_t at = 0;
        for (const char* v = restart ? "restart " : "shutdown "; *v; ++v) request[at++] = *v;
        char digits[24];
        int k = 0;
        do { digits[k++] = static_cast<char>('0' + n % 10); n /= 10; } while (n);
        while (k) request[at++] = digits[--k];
        request[at] = '\0';
        write_str("[graphics.compositor] power: an update is ready, update-manager restarts\n");
        if (is_set("update.request", request) == IS_OK) {
            // update-manager writes the boot files (seconds on a hard disk), then
            // restarts; if it is gone, restart anyway after 60 s
            for (int i = 0; i < 600; ++i) std::sleep(100);
        }
    }
    std::reboot(restart ? std::RebootMode::Restart : std::RebootMode::PowerOff);
}

void power_dialog_open() {
    gOpen = true;
    gChoice = ChoiceShutDown;
    gHover = PartNone;
}

bool power_dialog_active() { return gOpen; }

bool power_dialog_key(const std::Event& event) {
    if (!gOpen || event.type != std::EventType::Key) return false;
    if (event.key.action == std::KeyEventAction::Release) return true;
    switch (event.key.keycode) {
    case std::KeyEscape: close(); break;
    case std::KeyEnter:
    case std::KeypadEnter: go(); break;
    case std::KeyLeft:
    case std::KeyRight: {
        const int step = event.key.keycode == std::KeyLeft ? kChoices - 1 : 1;
        int next = gChoice;
        do {
            next = (next + step) % kChoices;
        } while (!available(next) && next != gChoice);
        gChoice = next;
        break;
    }
    default: break;
    }
    return true;
}

// The dialog's part of a pointer event (all of them while it is open).
bool power_dialog_pointer(const std::Event& event, std::uint16_t previousButtons) {
    if (!gOpen || event.type != std::EventType::Pointer) return false;
    const int part = part_at(event.pointer.x, event.pointer.y);
    gHover = part;
    const bool pressed = (event.pointer.buttons & 0x1u) && !(previousButtons & 0x1u);
    if (!pressed) return true;
    if (part >= PartChoice && part < PartChoice + kChoices) {
        if (available(part - PartChoice)) gChoice = part - PartChoice;
    } else if (part == PartCancel) {
        close();
    } else if (part == PartGo) {
        go();
    } else if (!card().contains(event.pointer.x, event.pointer.y)) {
        close();   // a press on the scrim
    }
    return true;
}

Rect power_dialog_rect(std::uint32_t width, std::uint32_t height) {
    gW = static_cast<int>(width);
    gH = static_cast<int>(height);
    return card();
}

void draw_power_dialog(ui::Canvas& canvas, std::uint32_t width, std::uint32_t height) {
    if (!gOpen) return;
    gW = static_cast<int>(width);
    gH = static_cast<int>(height);
    load_icons();
    const ui::Theme& t = ui::theme();
    const ui::Color ink = t.color("text/primary", t.text);
    const ui::Color strong = t.color("text/strong", t.text);
    ui::Color scrim = ink;
    scrim.a = 61;   // 24%
    canvas.fill({ 0, 0, gW, gH }, scrim);
    const Rect c = card();
    draw_drop_shadow(canvas, c, t.windowRadius, 56, 24, t.shadow, 0.14f);
    draw_drop_shadow(canvas, c, t.windowRadius, 6, 2, t.shadow, 0.08f);
    canvas.fill_rounded(c, t.windowRadius, t.color("overlay/bg", t.window));
    const int x = c.x + 25;
    int y = content_top();
    canvas.fill_rounded({ x, y, 40, 40 }, 10, t.subtle);
    if (gIcon.valid()) canvas.image(gIcon, ui::Point { x + 10, y + 10 });
    y += 40 + 16;
    char device[64];
    device_name(device, sizeof(device));
    char title[96] = "Turn off ";
    std::size_t n = std::strlen(title);
    for (std::size_t i = 0; device[i] && n + 2 < sizeof(title); ++i) title[n++] = device[i];
    title[n++] = '?';
    title[n] = '\0';
    canvas.text({ x, y, 430, 24 }, title, semi18_font(), ink, ui::AlignLeft | ui::AlignMiddle, -0.27f);
    y += 24 + 6;
    canvas.text({ x, y, 430, 20 }, update_ready() ? kUpdateLine : kLine, t.font(), strong, ui::AlignLeft | ui::AlignMiddle);
    // The choices: raised tiles, the picked one in the soft selection with a
    // 2 px accent ring (2 px bigger each way), its icon in the deep accent.
    for (int i = 0; i < kChoices; ++i) {
        Rect r = choice_rect(i);
        const bool on = i == gChoice;
        const bool can = available(i);
        if (on) {
            r = { r.x - 2, r.y, r.width + 4, r.height + 4 };
            canvas.fill_rounded(r, 10, t.selection);
            canvas.frame(r, t.accent, 2, 10);
        } else {
            canvas.fill_rounded(r, 10, gHover == PartChoice + i && can ? t.controlHover : t.subtle);
        }
        const ui::Image& image = on ? gChoiceIconsOn[i] : can ? gChoiceIcons[i] : gChoiceIconsOff[i];
        if (image.valid()) canvas.image(image, ui::Point { r.x + (r.width - 20) / 2, r.y + (on ? 14 : 12) });
        canvas.text({ r.x, r.y + (on ? 40 : 38), r.width, 16 }, kLabels[i], t.fontSmallMedium(),
                    on ? ink : can ? strong : t.textDisabled, ui::AlignCenter | ui::AlignMiddle);
    }
    // The footer: Cancel, then the choice's button.
    const Rect f = footer();
    const ui::Color chrome = t.color("bg/chrome", t.canvas);
    canvas.fill_rounded(f, t.windowRadius - 1, chrome);
    canvas.fill({ f.x, f.y, f.width, t.windowRadius }, chrome);
    canvas.fill({ f.x, f.y, f.width, 1 }, t.color("overlay/border", t.border));
    const Rect cancel = cancel_button();
    canvas.fill_rounded(cancel, t.radius, gHover == PartCancel ? t.controlHover : t.subtle);
    canvas.frame(cancel, t.border, 1, t.radius);
    canvas.text(cancel, "Cancel", t.fontMedium(), ink, ui::AlignCenter | ui::AlignMiddle);
    const Rect goRect = go_button();
    canvas.fill_rounded(goRect, t.radius, gHover == PartGo ? t.accentHover : t.accent);
    canvas.text(goRect, go_label(), t.fontMedium(), t.accentText, ui::AlignCenter | ui::AlignMiddle);
    canvas.frame(c, t.color("overlay/border", t.border), 1, t.windowRadius);
}
