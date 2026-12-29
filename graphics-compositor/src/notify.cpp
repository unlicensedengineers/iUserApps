// The notification centre and calendar (Figma "Screens · Shell", 06
// Notifications & calendar): the clock or the bell opens it. Notifications
// are what apps posted with ui::notify (ui/notify.hpp), newest first; the
// calendar is the month with today marked.
//
// Not yet: the calendar's events (they come with the Calendar app).
#include "common.hpp"
#include <timezone.hpp>

#include <ui/notify.hpp>

namespace {

constexpr int kMaxNotes = 12;
constexpr int kPanelW = 400;

struct Note {
    char id[24];
    char app[64];
    char icon[48];
    char title[96];
    char body[184];
    char status[48];
    char action[48];
    char run[128];
    std::uint64_t time;
    ui::Image image;
};

bool gOpen = false;
Note gNotes[kMaxNotes];
int gNoteCount = 0;
int gMonthShift = 0;     // months from today's
int gHover = -1;
long gUnread = -1;       // the badge's count (-1: not read yet)
std::int32_t gUnreadSeq = -1;
ui::Image gCloseIcon, gDndIcon, gChevUp, gChevDown, gAlertIcon;
bool gIcons = false;

constexpr int HitClear = 1, HitDnd = 2, HitPrev = 3, HitNext = 4, HitClose = 100, HitAction = 200;

void load_icons() {
    if (gIcons) return;
    gIcons = true;
    const ui::Theme& t = ui::theme();
    const ui::Color strong = t.color("text/strong", t.text);
    load_line_icon(&gCloseIcon, "x", 14, t.textDim);
    load_line_icon(&gDndIcon, "bell-off", 16, strong);
    load_line_icon(&gChevUp, "chevron-up", 16, strong);
    load_line_icon(&gChevDown, "chevron-down", 16, strong);
    load_line_icon(&gAlertIcon, "alert", 14, t.warning);
}

void key(char* out, std::size_t size, const char* rest) {
    ui::notify_key(out, static_cast<unsigned>(size), rest, session_user()[0] ? session_user() : nullptr);
}

void field(const char* id, const char* name, char* out, std::size_t size) {
    char rest[64] = {};
    append_text(rest, sizeof(rest), id);
    append_text(rest, sizeof(rest), ".");
    append_text(rest, sizeof(rest), name);
    char k[128];
    key(k, sizeof(k), rest);
    out[0] = '\0';
    if (is_get(k, out, static_cast<std::uint32_t>(size)) <= 0) out[0] = '\0';
}

// The colour of an app's icon (the design's app colours), by its icon.
ui::Color icon_colour(const char* icon) {
    const ui::Theme& t = ui::theme();
    struct Pick { const char* icon; const char* token; };
    static const Pick kPicks[] = { { "mail", "app/blue" },     { "folder", "app/blue" },   { "terminal", "app/green" },
                                   { "globe", "app/teal" },    { "package", "app/violet" }, { "music", "app/coral" },
                                   { "image", "app/orange" },  { "calendar", "app/coral" }, { "file-text", "app/yellow" },
                                   { "activity", "app/green" } };
    for (const Pick& p : kPicks) {
        if (std::strcmp(p.icon, icon) == 0) return t.color(p.token, t.text);
    }
    return t.color("text/strong", t.text);
}

// A notification is data any program may write (the settings store does not
// check who writes an account's keys), so nothing in it is trusted: its icon
// must be a plain icon name, and its button may only open an installed app.
bool plain_name(const char* text, bool spaces) {
    int n = 0;
    for (const char* p = text; *p; ++p, ++n) {
        const char c = *p;
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
                        (spaces && ((c >= 'A' && c <= 'Z') || c == ' '));
        if (!ok || n >= 32) return false;
    }
    return n > 0;
}

void load_notes() {
    gNoteCount = 0;
    for (int i = 0; i < 30 && gNoteCount < kMaxNotes; ++i) {
        char rest[24] = "ids.";
        char n[4] = { static_cast<char>('0' + i / 10), static_cast<char>('0' + i % 10), 0, 0 };
        if (i < 10) { n[0] = static_cast<char>('0' + i); n[1] = 0; }
        append_text(rest, sizeof(rest), n);
        char k[128];
        key(k, sizeof(k), rest);
        Note& note = gNotes[gNoteCount];
        note.id[0] = '\0';
        if (is_get(k, note.id, sizeof(note.id)) <= 0 || !note.id[0]) continue;
        field(note.id, "app", note.app, sizeof(note.app));
        field(note.id, "icon", note.icon, sizeof(note.icon));
        field(note.id, "title", note.title, sizeof(note.title));
        field(note.id, "body", note.body, sizeof(note.body));
        field(note.id, "status", note.status, sizeof(note.status));
        field(note.id, "action", note.action, sizeof(note.action));
        field(note.id, "run", note.run, sizeof(note.run));
        char time[24];
        field(note.id, "time", time, sizeof(time));
        note.time = 0;
        for (const char* p = time; *p >= '0' && *p <= '9'; ++p) note.time = note.time * 10 + static_cast<std::uint64_t>(*p - '0');
        if (!plain_name(note.icon, false)) note.icon[0] = '\0';           // not a plain icon name: none
        if (!plain_name(note.run, true)) note.run[0] = '\0';                  // not an app's name: no button
        if (!note.run[0]) note.action[0] = '\0';
        note.image = ui::Image();
        load_line_icon(&note.image, note.icon[0] ? note.icon : "bell", 14, icon_colour(note.icon));
        ++gNoteCount;
    }
}

// Rewrites the id list without `id` (and drops its fields); all of them
// when id is null.
void dismiss(const char* id) {
    char prefix[160];
    if (!id) {
        key(prefix, sizeof(prefix), "");
        is_delete_prefix(prefix);
    } else {
        char rest[40] = {};
        append_text(rest, sizeof(rest), id);
        append_text(rest, sizeof(rest), ".");
        key(prefix, sizeof(prefix), rest);
        is_delete_prefix(prefix);
        char ids[30][24];
        int n = 0;
        for (int i = 0; i < 30; ++i) {
            char r[24] = "ids.";
            char d[4] = {};
            if (i < 10) d[0] = static_cast<char>('0' + i);
            else { d[0] = static_cast<char>('0' + i / 10); d[1] = static_cast<char>('0' + i % 10); }
            append_text(r, sizeof(r), d);
            char k[128];
            key(k, sizeof(k), r);
            if (is_get(k, ids[n], sizeof(ids[n])) > 0 && ids[n][0] && std::strcmp(ids[n], id) != 0) ++n;
        }
        char list[128];
        key(list, sizeof(list), "ids.");
        is_delete_prefix(list);
        key(list, sizeof(list), "ids");
        for (int i = n - 1; i >= 0; --i) is_push(list, ids[i], 30);
    }
    load_notes();
}

bool dnd_on() {
    char k[96];
    user_key(k, sizeof(k), "notifications.dnd");
    return is_get_int(k, 0) != 0;
}

// ---- layout (Figma: 400 wide, 8 from the screen's top and right and above
// the bar; content 17 in) ---------------------------------------------------

Rect panel(const TaskbarLayout& layout) {
    return { layout.bar.right() - 8 - kPanelW, 8, kPanelW, layout.bar.y - 16 };
}
Rect clear_button(const Rect& p) { return { p.right() - 17 - 51, p.y + 17, 51, 28 }; }
Rect dnd_row(const Rect& p) { return { p.x + 17, p.y + 57, 366, 40 }; }

int body_lines(const Note& n) {
    if (!n.body[0]) return 0;
    // Words wrapped to 340 at Regular 13.
    const ui::Font& font = ui::theme().font();
    int lines = 0;
    const char* p = n.body;
    while (*p) {
        const char* end = p;
        const char* scan = p;
        while (*scan) {
            const char* w = scan;
            while (*w && *w != ' ') ++w;
            if (end != p && font.width(p, static_cast<std::size_t>(w - p)) > 340) break;
            end = w;
            scan = *w ? w + 1 : w;
        }
        ++lines;
        p = end;
        while (*p == ' ') ++p;
    }
    return lines;
}
int card_height(const Note& n) {
    const int lines = body_lines(n);
    return 13 + 20 + 8 + (n.status[0] ? 22 : 20) + (lines ? 8 + lines * 20 : 0) + (n.action[0] ? 8 + 28 : 0) + 13;
}

// The calendar card at the bottom: its head, the weekdays, six weeks, then
// today's events (a row of 20 each, 6 apart).
int events_today() { return 0; }   // the Calendar app is not there yet
int today_height() { const int n = events_today() > 0 ? events_today() : 1; return 9 + n * 20 + (n - 1) * 6; }
Rect calendar(const Rect& p) {
    const int h = 291 + today_height() + 15;
    return { p.x + 17, p.bottom() - 17 - h, 366, h };
}
Rect prev_button(const Rect& c) { return { c.right() - 75, c.y + 15, 28, 28 }; }
Rect next_button(const Rect& c) { return { c.right() - 43, c.y + 15, 28, 28 }; }

// The cards from the top, as many as fit above the calendar.
int cards_shown(const Rect& p, Rect* rects) {
    const Rect cal = calendar(p);
    int y = p.y + 109;
    int n = 0;
    for (int i = 0; i < gNoteCount; ++i) {
        const int h = card_height(gNotes[i]);
        if (y + h > cal.y - 12) break;
        rects[n++] = { p.x + 17, y, 366, h };
        y += h + 12;
    }
    return n;
}
Rect close_rect(const Rect& card) { return { card.x + 333, card.y + 13, 20, 20 }; }
Rect action_rect(const Note& n, const Rect& card) {
    const int w = ui::theme().fontMedium().width(n.action) + 26;
    return { card.x + 13, card.bottom() - 13 - 28, w, 28 };
}

int hit_at(const TaskbarLayout& layout, int x, int y) {
    const Rect p = panel(layout);
    if (clear_button(p).contains(x, y)) return HitClear;
    if (dnd_row(p).contains(x, y)) return HitDnd;
    const Rect cal = calendar(p);
    if (prev_button(cal).contains(x, y)) return HitPrev;
    if (next_button(cal).contains(x, y)) return HitNext;
    Rect cards[kMaxNotes];
    const int n = cards_shown(p, cards);
    for (int i = 0; i < n; ++i) {
        if (close_rect(cards[i]).contains(x, y)) return HitClose + i;
        if (gNotes[i].action[0] && action_rect(gNotes[i], cards[i]).contains(x, y)) return HitAction + i;
    }
    return -1;
}

void set_open(bool open) {
    gOpen = open;
    gHover = -1;
    gMonthShift = 0;
    if (open) {
        load_icons();
        load_notes();
        char k[128];
        key(k, sizeof(k), "unread");
        is_set_int(k, 0);
        gUnread = 0;
    }
}

// The month `shift` months from today's: its year, month (1-12), the
// weekday of its first day (0 Monday) and its length.
void month_of(int shift, int* year, int* month, int* firstWeekday, int* days, int* today) {
    const std::Time::DateTime now = std::Time::from_unix(static_cast<std::uint64_t>(std::tz::local_now()));
    int y = now.year, m = now.month + shift;
    while (m > 12) { m -= 12; ++y; }
    while (m < 1) { m += 12; --y; }
    static const int kDays[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    *days = kDays[m - 1] + (m == 2 && leap ? 1 : 0);
    // Day of the week of the first (Zeller-like, 0 Monday).
    int yy = y, mm = m;
    if (mm < 3) { mm += 12; --yy; }
    const int k = yy % 100, j = yy / 100;
    const int h = (1 + (13 * (mm + 1)) / 5 + k + k / 4 + j / 4 + 5 * j) % 7;   // 0 Saturday
    *firstWeekday = (h + 5) % 7;
    if (std::tz::prefs().sundayFirst) *firstWeekday = (*firstWeekday + 1) % 7;   // the week starts on Sunday
    *year = y;
    *month = m;
    *today = shift == 0 ? now.day : 0;
}

void when_text(std::uint64_t time, char* out, std::size_t size) {
    out[0] = '\0';
    if (!time) return;
    const std::int64_t local = std::tz::local(static_cast<std::int64_t>(time));
    const std::Time::DateTime at = std::Time::from_unix(static_cast<std::uint64_t>(local));
    if (local / 86400 == std::tz::local_now() / 86400) {
        char text[16] = {};
        std::tz::clock_text(text, sizeof(text), local, false);
        append_text(out, size, text);
    } else {
        static const char* const kMonths[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                               "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
        char d[4] = {};
        if (at.day >= 10) { d[0] = static_cast<char>('0' + at.day / 10); d[1] = static_cast<char>('0' + at.day % 10); }
        else d[0] = static_cast<char>('0' + at.day);
        append_text(out, size, d);
        append_text(out, size, " ");
        append_text(out, size, kMonths[(at.month + 11) % 12]);
    }
}

}  // namespace

bool notify_center_open() { return gOpen; }

long notify_unread() {
    const std::int32_t seq = is_sequence();
    if (seq != gUnreadSeq || gUnread < 0) {
        gUnreadSeq = seq;
        char k[128];
        key(k, sizeof(k), "unread");
        gUnread = is_get_int(k, 0);
    }
    return gUnread;
}

Rect notify_center_rect(const TaskbarLayout& layout) { return panel(layout); }

bool notify_key(const std::Event& event, Rect* dirty, const TaskbarLayout& layout) {
    if (!gOpen || event.type != std::EventType::Key || event.key.action == std::KeyEventAction::Release) return false;
    if (event.key.keycode != std::KeyEscape) return false;
    set_open(false);
    *dirty = panel(layout).unite(layout.bar);
    return true;
}

bool notify_pointer(const std::Event& event, const TaskbarLayout& layout, std::uint16_t previousButtons, Rect* dirty) {
    if (event.type != std::EventType::Pointer) return false;
    const int x = event.pointer.x, y = event.pointer.y;
    const bool onButton = layout.clock.contains(x, y) || layout.bell.contains(x, y);
    const Rect p = panel(layout);
    const bool onPanel = gOpen && p.contains(x, y);
    const bool pressed = (event.pointer.buttons & 0x1u) && !(previousButtons & 0x1u);
    if (!pressed) {
        if (gOpen) {
            const int hover = onPanel ? hit_at(layout, x, y) : -1;
            if (hover != gHover) {
                gHover = hover;
                *dirty = p;
            }
        }
        return onPanel;
    }
    if (onButton) {
        set_open(!gOpen);
        *dirty = p.unite(layout.bar);
        return true;
    }
    if (!gOpen) return false;
    if (!onPanel) {
        set_open(false);   // a press elsewhere closes it and goes on
        *dirty = p.unite(layout.bar);
        return false;
    }
    const int hit = hit_at(layout, x, y);
    if (hit == HitClear) {
        dismiss(nullptr);
    } else if (hit == HitDnd) {
        char k[96];
        user_key(k, sizeof(k), "notifications.dnd");
        is_set_int(k, dnd_on() ? 0 : 1);
    } else if (hit == HitPrev) {
        --gMonthShift;
    } else if (hit == HitNext) {
        ++gMonthShift;
    } else if (hit >= HitClose && hit < HitClose + kMaxNotes) {
        char id[24];
        std::memcpy(id, gNotes[hit - HitClose].id, sizeof(id));
        dismiss(id);
    } else if (hit >= HitAction && hit < HitAction + kMaxNotes) {
        Note& n = gNotes[hit - HitAction];
        if (n.run[0]) launch_app_bundle(n.run);   // an installed app, by its verified manifest
        char id[24];
        std::memcpy(id, n.id, sizeof(id));
        set_open(false);
        dismiss(id);
    }
    *dirty = p.unite(layout.bar);
    return true;
}

void draw_notify_center(ui::Canvas& canvas, const TaskbarLayout& layout) {
    if (!gOpen) return;
    load_icons();
    const ui::Theme& t = ui::theme();
    const ui::Color ink = t.color("text/primary", t.text);
    const ui::Color strong = t.color("text/strong", t.text);
    const Rect p = panel(layout);
    draw_drop_shadow(canvas, p, t.windowRadius, 56, 24, t.shadow, 0.14f);
    draw_drop_shadow(canvas, p, t.windowRadius, 6, 2, t.shadow, 0.08f);
    canvas.fill_rounded(p, t.windowRadius, t.color("overlay/bg", t.window));
    canvas.frame(p, t.color("overlay/border", t.border), 1, t.windowRadius);
    // Head: the title and Clear all.
    canvas.text({ p.x + 17, p.y + 19, 300, 24 }, "Notifications", semi18_font(), ink, ui::AlignLeft | ui::AlignMiddle, -0.27f);
    const Rect clear = clear_button(p);
    if (gHover == HitClear) canvas.fill_rounded(clear.inset(-6), t.radius, t.subtle);
    canvas.text({ clear.x, clear.y + 6, clear.width + 6, 16 }, "Clear all", t.fontMedium(),
                t.color("accent/soft-text", t.accent), ui::AlignLeft | ui::AlignMiddle);
    // Do not disturb: the row and its toggle.
    const Rect dnd = dnd_row(p);
    const bool on = dnd_on();
    canvas.fill_rounded(dnd, t.radius, gHover == HitDnd ? t.controlHover : t.subtle);
    if (gDndIcon.valid()) canvas.image(gDndIcon, ui::Point { dnd.x + 12, dnd.y + 12 });
    canvas.text({ dnd.x + 38, dnd.y + 10, 240, 20 }, "Do not disturb", t.font(), ink, ui::AlignLeft | ui::AlignMiddle);
    canvas.text({ dnd.x + 289, dnd.y + 12, 19, 16 }, on ? "On" : "Off", t.fontSmallMedium(), strong,
                ui::AlignLeft | ui::AlignMiddle);
    const Rect toggle = { dnd.x + 318, dnd.y + 10, 36, 20 };
    canvas.fill_rounded(toggle, 10, on ? t.accent : t.subtle);
    if (!on) canvas.frame(toggle, t.borderControl, 1, 10);
    canvas.fill_circle({ on ? toggle.right() - 10 : toggle.x + 10, toggle.y + 10 }, 7, on ? t.accentText : strong);
    // The notifications.
    Rect cards[kMaxNotes];
    const int shown = cards_shown(p, cards);
    if (gNoteCount == 0) {
        canvas.text({ p.x + 17, p.y + 125, 366, 20 }, "No new notifications", t.font(), t.textDim,
                    ui::AlignLeft | ui::AlignMiddle);
    }
    for (int i = 0; i < shown; ++i) {
        const Note& n = gNotes[i];
        const Rect c = cards[i];
        canvas.fill_rounded(c, 12, t.color("overlay/bg", t.window));
        canvas.frame(c, t.border, 1, 12);
        if (n.image.valid()) canvas.image(n.image, ui::Point { c.x + 13, c.y + 16 });
        canvas.text({ c.x + 35, c.y + 15, 240, 16 }, n.app, t.fontSmallMedium(), strong, ui::AlignLeft | ui::AlignMiddle);
        char when[16];
        when_text(n.time, when, sizeof(when));
        canvas.text({ c.x + 200, c.y + 15, 125, 16 }, when, mono_small(), t.textDim, ui::AlignRight | ui::AlignMiddle);
        const Rect x = close_rect(c);
        if (gHover == HitClose + i) canvas.fill_rounded(x, 4, t.subtle);
        if (gCloseIcon.valid()) canvas.image(gCloseIcon, ui::Point { x.x + 3, x.y + 3 });
        int y = c.y + 13 + 20 + 8;
        int titleW = 340;
        if (n.status[0]) {
            const int w = 24 + t.fontSmallMedium().width(n.status) + 8;
            const Rect chip = { c.x + 13 + 340 - w, y, w, 22 };
            canvas.fill_rounded(chip, 4, t.warningSoft);
            if (gAlertIcon.valid()) canvas.image(gAlertIcon, ui::Point { chip.x + 6, chip.y + 4 });
            canvas.text({ chip.x + 24, chip.y + 3, w - 28, 16 }, n.status, t.fontSmallMedium(), t.warning,
                        ui::AlignLeft | ui::AlignMiddle);
            titleW = 340 - w - 8;
        }
        canvas.text({ c.x + 13, y + (n.status[0] ? 1 : 0), titleW, 20 }, n.title, semi13_font(), ink,
                    ui::AlignLeft | ui::AlignMiddle);
        y += (n.status[0] ? 22 : 20) + 8;
        // The body, wrapped to 340.
        const char* s = n.body;
        while (*s) {
            const char* end = s;
            const char* scan = s;
            while (*scan) {
                const char* w = scan;
                while (*w && *w != ' ') ++w;
                if (end != s && t.font().width(s, static_cast<std::size_t>(w - s)) > 340) break;
                end = w;
                scan = *w ? w + 1 : w;
            }
            char line[184];
            std::size_t len = static_cast<std::size_t>(end - s);
            if (len > sizeof(line) - 1) len = sizeof(line) - 1;
            std::memcpy(line, s, len);
            line[len] = '\0';
            canvas.text({ c.x + 13, y, 340, 20 }, line, t.font(), strong, ui::AlignLeft | ui::AlignMiddle);
            y += 20;
            s = end;
            while (*s == ' ') ++s;
        }
        if (n.action[0]) {
            const Rect a = action_rect(n, c);
            canvas.fill_rounded(a, t.radius, gHover == HitAction + i ? t.controlHover : t.subtle);
            canvas.frame(a, t.border, 1, t.radius);
            canvas.text(a, n.action, t.fontMedium(), ink, ui::AlignCenter | ui::AlignMiddle);
        }
    }
    // The calendar.
    const Rect cal = calendar(p);
    canvas.fill_rounded(cal, 12, t.color("overlay/bg", t.window));
    canvas.frame(cal, t.border, 1, 12);
    int year, month, first, days, today;
    month_of(gMonthShift, &year, &month, &first, &days, &today);
    static const char* const kMonthNames[] = { "January", "February", "March", "April", "May", "June", "July",
                                               "August", "September", "October", "November", "December" };
    char head[32] = {};
    append_text(head, sizeof(head), kMonthNames[month - 1]);
    append_text(head, sizeof(head), " ");
    char yearText[8] = { static_cast<char>('0' + year / 1000 % 10), static_cast<char>('0' + year / 100 % 10),
                         static_cast<char>('0' + year / 10 % 10), static_cast<char>('0' + year % 10), 0 };
    append_text(head, sizeof(head), yearText);
    canvas.text({ cal.x + 15, cal.y + 19, 270, 20 }, head, t.fontTitle(), ink, ui::AlignLeft | ui::AlignMiddle, -0.07f);
    const Rect prev = prev_button(cal), next = next_button(cal);
    if (gHover == HitPrev) canvas.fill_rounded(prev, t.radius, t.subtle);
    if (gHover == HitNext) canvas.fill_rounded(next, t.radius, t.subtle);
    if (gChevUp.valid()) canvas.image(gChevUp, ui::Point { prev.x + 6, prev.y + 6 });
    if (gChevDown.valid()) canvas.image(gChevDown, ui::Point { next.x + 6, next.y + 6 });
    static const char* const kWeekdays[] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
    const bool sundayFirst = std::tz::prefs().sundayFirst;
    for (int d = 0; d < 7; ++d) {
        canvas.text({ cal.x + 15 + d * 48, cal.y + 57, 48, 16 }, kWeekdays[sundayFirst ? (d + 6) % 7 : d], t.fontSmallMedium(), t.textDim,
                    ui::AlignCenter | ui::AlignMiddle);
    }
    // Six weeks from the Monday on or before the first; the days of the
    // months around it dim; today on the accent.
    int prevYear, prevMonth, prevFirst, prevDays, prevToday;
    month_of(gMonthShift - 1, &prevYear, &prevMonth, &prevFirst, &prevDays, &prevToday);
    for (int cell = 0; cell < 42; ++cell) {
        const int col = cell % 7, row = cell / 7;
        int day = cell - first + 1;
        bool inMonth = true;
        if (day < 1) { day += prevDays; inMonth = false; }
        else if (day > days) { day -= days; inMonth = false; }
        const Rect box = { cal.x + 15 + col * 48 + 10, cal.y + 79 + row * 34 + 4, 28, 24 };
        const bool isToday = inMonth && day == today;
        if (isToday) canvas.fill_rounded(box, 6, t.accent);
        char text[4] = {};
        if (day >= 10) { text[0] = static_cast<char>('0' + day / 10); text[1] = static_cast<char>('0' + day % 10); }
        else text[0] = static_cast<char>('0' + day);
        canvas.text({ box.x, box.y + 4, box.width, 16 }, text, mono12(),
                    isToday ? t.accentText : inMonth ? ink : t.textDisabled, ui::AlignCenter | ui::AlignMiddle);
    }
    // Today's events under a quiet line.
    const int todayY = cal.y + 291;
    canvas.fill({ cal.x + 15, todayY, 336, 1 }, t.divider);
    if (events_today() == 0) {
        canvas.text({ cal.x + 15, todayY + 9, 336, 20 }, "No events today", t.font(), t.textDim,
                    ui::AlignLeft | ui::AlignMiddle);
    }
}
