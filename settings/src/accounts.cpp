// Settings › Accounts (Figma "Sign-in & accounts" 07f/07g, Settings "Other
// users"): Your info, Sign-in options, Other users. The accounts are the
// kernel's (<instantos/accounts.h>); an administrator manages everyone's.
#include "app.hpp"

#include <instantos/accounts.h>
#include <ui/app.hpp>

namespace settings {

// ---- the form sheet ----------------------------------------------------------------

WrapLabel& WrapLabel::set_text(const char* text) {
    copy(text_, sizeof(text_), text);
    invalidate();
    return *this;
}

namespace {
// Each line of `text` that fits `width` in `font`: calls line(start, length).
template <class F> void wrap_lines(const char* text, const ui::Font& font, int width, F line) {
    const char* p = text;
    while (*p) {
        const char* end = p;
        const char* lastBreak = nullptr;
        char buf[200];
        for (;;) {
            if (!*end) {
                lastBreak = end;
                break;
            }
            const char* next = end;
            while (*next && *next != ' ') ++next;
            const std::size_t n = static_cast<std::size_t>(next - p);
            if (n >= sizeof(buf)) break;
            for (std::size_t i = 0; i < n; ++i) buf[i] = p[i];
            buf[n] = 0;
            if (font.width(buf) > width && lastBreak) break;
            lastBreak = next;
            if (!*next) break;
            end = next + 1;
        }
        if (!lastBreak || lastBreak == p) {
            lastBreak = p;
            while (*lastBreak && *lastBreak != ' ') ++lastBreak;
        }
        line(p, static_cast<std::size_t>(lastBreak - p));
        p = lastBreak;
        while (*p == ' ') ++p;
    }
}
}  // namespace

int WrapLabel::height_for(int width) const {
    int lines = 0;
    wrap_lines(text_, ui::theme().font(), width, [&lines](const char*, std::size_t) { ++lines; });
    return lines * 20;
}

void WrapLabel::paint(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    int y = 0;
    wrap_lines(text_, t.font(), bounds().width, [&](const char* start, std::size_t n) {
        char line[200] = {};
        for (std::size_t i = 0; i < n && i + 1 < sizeof(line); ++i) line[i] = start[i];
        canvas.text({ 0, y, bounds().width, 20 }, line, t.font(), t.color("text/strong", t.text));
        y += 20;
    });
}

void FieldNote::set(const char* text, bool error) {
    copy(text_, sizeof(text_), text ? text : "");
    error_ = error;
    invalidate();
}

void FieldNote::paint(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    if (!text_[0]) return;
    int x = 0;
    if (error_) {
        if (const ui::Image* i = icon("alert", t.danger, 14)) canvas.image(*i, ui::Point { 0, 1 });
        x = 20;
    }
    canvas.text({ x, 0, bounds().width - x, 16 }, text_, t.fontSmall(), error_ ? t.danger : t.textDim);
}

FormSheet::FormSheet(ui::Window* window)
    : ui::Sheet(window), title_(this), subtitle_(this), labels_ { ui::Label(this), ui::Label(this), ui::Label(this), ui::Label(this) },
      boxes_ { ui::TextBox(this), ui::TextBox(this), ui::TextBox(this), ui::TextBox(this) },
      notes_ { FieldNote(this), FieldNote(this), FieldNote(this), FieldNote(this) }, typeLabel_(this),
      standard_(this, "Standard user"), admin_(this, "Administrator"), standardNote_(this, "Can use apps and change their own settings"),
      adminNote_(this, "Can install apps and change settings for everyone"), cancel_(this, "Cancel"), ok_(this, "OK") {
    const ui::Theme& t = ui::theme();
    title_.set_font(&heading18());
    for (ui::Label& l : labels_) l.set_font(&t.fontSmallMedium()).set_color(&ui::Theme::text);
    typeLabel_.set_font(&t.fontSmallMedium()).set_text("Account type");
    standardNote_.set_font(&t.fontSmall()).set_color(&ui::Theme::textDim);
    adminNote_.set_font(&t.fontSmall()).set_color(&ui::Theme::textDim);
    ok_.set_style(ui::Button::Style::Primary);
    cancel_.on_click = [this] { close_sheet(); };
    ok_.on_click = [this] {
        if (ok_.enabled() && on_ok) on_ok();
    };
    for (int i = 0; i < 4; ++i) {
        boxes_[i].on_change = [this, i](const char*) {
            if (on_edit) on_edit(i);
        };
    }
    set_visible(false);
}

void FormSheet::begin(const char* title, const char* subtitle, const char* ok) {
    title_.set_text(title);
    subtitle_.set_text(subtitle ? subtitle : "");
    ok_.set_text(ok);
    ok_.set_enabled(true);
    count_ = 0;
    paired_ = -1;
    withType_ = false;
    on_edit = [](int) {};
    for (int i = 0; i < 4; ++i) {
        labels_[i].set_visible(false);
        boxes_[i].set_visible(false);
        boxes_[i].set_text("");
        boxes_[i].set_password(false);
        boxes_[i].set_error(false);
        notes_[i].set("", false);
        notes_[i].set_visible(false);
    }
    typeLabel_.set_visible(false);
    standard_.set_visible(false);
    admin_.set_visible(false);
    standardNote_.set_visible(false);
    adminNote_.set_visible(false);
}

void FormSheet::add_field(const char* label, bool password, const char* text) {
    if (count_ >= 4) return;
    labels_[count_].set_text(label).set_visible(true);
    boxes_[count_].set_visible(true);
    boxes_[count_].set_password(password);
    boxes_[count_].set_text(text ? text : "");
    notes_[count_].set_visible(true);
    ++count_;
}

void FormSheet::add_type_choice(bool admin) {
    withType_ = true;
    typeLabel_.set_visible(true);
    standard_.set_visible(true);
    admin_.set_visible(true);
    standardNote_.set_visible(true);
    adminNote_.set_visible(true);
    (admin ? admin_ : standard_).set_checked(true);
}

// A field's group: the label (16), 6, the box (32), its note (6 + 16).
int FormSheet::field_height(int i) const {
    const bool note = !notes_[i].empty() || (paired_ >= 0 && (i == paired_ || i == paired_ + 1) &&
                                             (!notes_[paired_].empty() || !notes_[paired_ + 1].empty()));
    return 54 + (note ? 22 : 0);
}

int FormSheet::height() const {
    int h = 24 + 24 + 6 + subtitle_.height_for(410) + 16;
    for (int i = 0; i < count_; ++i) {
        if (paired_ >= 0 && i == paired_ + 1) continue;
        h += field_height(i) + 16;
    }
    if (withType_) h += 104 + 4;
    return h + 4 + 61;
}

void FormSheet::show() {
    bring_to_front();
    set_footer(61);
    open_sheet({ 460, height() });
    window()->set_default_button(&ok_);
    window()->set_cancel_button(&cancel_);
    if (count_ > 0) boxes_[0].focus();
}

void FormSheet::set_error(const char* text, int field) {
    const int at = field >= 0 && field < count_ ? field : count_ - 1;
    for (int i = 0; i < count_; ++i) boxes_[i].set_error(i == field);
    if (at >= 0) notes_[at].set(text, text && text[0]);
    open_sheet({ 460, height() });
}

void FormSheet::set_help(int field, const char* text) {
    if (field < 0 || field >= count_) return;
    boxes_[field].set_error(false);
    notes_[field].set(text, false);
    open_sheet({ 460, height() });
}

void FormSheet::close() { close_sheet(); }

const char* FormSheet::field(int i) const { return i >= 0 && i < count_ ? boxes_[i].text() : ""; }
bool FormSheet::admin() const { return withType_ && admin_.checked(); }

void FormSheet::place() {
    const ui::Theme& t = ui::theme();
    const Rect c = card();
    const int x = c.x + 24;
    const int w = c.width - 48;
    title_.set_bounds({ x, c.y + 24, w, 24 });
    const int sh = subtitle_.height_for(w);
    subtitle_.set_bounds({ x, c.y + 54, w, sh });
    int y = c.y + 54 + sh + 16;
    for (int i = 0; i < count_; ++i) {
        const bool left = paired_ >= 0 && i == paired_;
        const bool right = paired_ >= 0 && i == paired_ + 1;
        const int half = (w - 12) / 2;
        const int fx = right ? x + half + 12 : x;
        const int fw = left || right ? half : w;
        const int fy = right ? y - field_height(i - 1) - 16 : y;
        labels_[i].set_bounds({ fx, fy, fw, 16 });
        boxes_[i].set_bounds({ fx, fy + 22, fw, 32 });
        notes_[i].set_bounds({ fx, fy + 60, fw, 16 });
        if (!right) y += field_height(i) + 16;
    }
    if (withType_) {
        typeLabel_.set_bounds({ x, y, w, 16 });
        standard_.set_bounds({ x, y + 24, w, 20 });
        standardNote_.set_bounds({ x + 28, y + 44, w - 28, 16 });
        admin_.set_bounds({ x, y + 68, w, 20 });
        adminNote_.set_bounds({ x + 28, y + 88, w - 28, 16 });
    }
    const int bandY = c.bottom() - 61;
    const int okWidth = t.fontMedium().width(ok_.text()) + 24;
    const int cancelWidth = t.fontMedium().width(cancel_.text()) + 26;
    ok_.set_bounds({ c.right() - 24 - okWidth, bandY + 15, okWidth, 32 });
    cancel_.set_bounds({ c.right() - 24 - okWidth - 8 - cancelWidth, bandY + 15, cancelWidth, 32 });
}

// ---- helpers --------------------------------------------------------------------------

namespace {

bool me(ac_account* out) {
    if (ac_me(out) == 0) return true;
    *out = {};
    copy(out->name, sizeof(out->name), "root");
    copy(out->display_name, sizeof(out->display_name), "root");
    out->flags = AC_ADMIN;
    return false;
}

void days_ago(char* out, std::size_t size, std::uint64_t unix) {
    const std::uint64_t now = _syscall_impl(static_cast<std::uint64_t>(std::Syscall::GetUnixTimeNs), 0, 0, 0) / 1000000000ull;
    const std::uint64_t days = unix && now > unix ? (now - unix) / 86400 : 0;
    copy(out, size, "Last changed ");
    if (days == 0) {
        append(out, size, "today");
    } else if (days == 1) {
        append(out, size, "yesterday");
    } else {
        append_u64(out, size, days);
        append(out, size, " days ago");
    }
}

const char* error_text(int status) {
    switch (status) {
    case -13: return "The current password isn't right.";
    case -17: return "That user name is taken.";
    case -22: return "Use 1-31 letters, numbers, - or _, starting with a letter.";
    case -1: return "Only an administrator can do that.";
    case -16: return "Not this account: it's yours, root, or the last administrator.";
    default: return "That didn't work.";
    }
}

}  // namespace

// ---- Your info ------------------------------------------------------------------------

void SettingsApp::build_your_info() {
    const ui::Theme& t = ui::theme();
    ac_account a = {};
    me(&a);
    char detail[128] = {};
    copy(detail, sizeof(detail), a.name);
    append(detail, sizeof(detail), (a.flags & AC_ADMIN) ? " \xC2\xB7 Administrator" : " \xC2\xB7 Standard user");
    append(detail, sizeof(detail), " \xC2\xB7 Local account");
    StatusCard* card = status("user", t.accentSoft, t.accent, a.display_name, detail, 112);
    ui::Button* change = own(new ui::Button(card, "Change name"));
    change->set_bounds({ columnWidth_ - 20 - 132, 38, 132, 36 });
    const std::uint32_t uid = a.uid;
    change->on_click = [this, uid] {
        ac_account who = {};
        ac_find_uid(uid, &who);
        form_.begin("Change your name", "It shows on the sign-in screen and in the start menu.", "Save");
        form_.add_field("Display name", false, who.display_name);
        form_.on_ok = [this, uid] {
            const int r = ac_set_display_name(uid, form_.field(0));
            if (r != 0) {
                form_.set_error(r == -22 ? "Type a name (without a colon)." : error_text(r), 0);
                return;
            }
            form_.close();
            rebuild();
        };
        form_.show();
    };
    card->set_text_right(columnWidth_ - 168);

    begin_card();
    row("user", "User name", "Used to sign in; it can't change")->set_value(a.name);
    Row* home = row("folder", "Home folder");
    home->set_value(a.home[0] ? a.home : "/root");
    static char homePath[128];
    copy(homePath, sizeof(homePath), a.home[0] ? a.home : "/root");
    button(home, "Open")->on_click = [] {
        ui::AppManifest manifest;
        if (ui::find_app("Files", manifest)) {
            const char* const argv[] = { manifest.launch, homePath, nullptr };
            std::spawn(manifest.launch, argv);
        }
    };
    row("shield", "Account type", "Administrators can change settings for everyone")
        ->set_value((a.flags & AC_ADMIN) ? "Administrator" : "Standard user");
    end_card();

    heading("Related");
    begin_card();
    Row* signin = row("key", "Sign-in options", "Password, signing in automatically");
    link(signin, "signin");
    signin->set_value((a.flags & AC_NO_PASSWORD) ? "No password" : "Password set");
    Row* users = row("users", "Other users", "Add, remove and reset people on this PC");
    link(users, "users");
    ac_account all[AC_MAX];
    const int n = ac_list(all, AC_MAX);
    int others = 0;
    for (int i = 0; i < n && i < AC_MAX; ++i) {
        if (all[i].uid != a.uid && !(all[i].flags & AC_HIDDEN)) ++others;
    }
    char more[24] = {};
    append_u64(more, sizeof(more), static_cast<std::uint64_t>(others));
    append(more, sizeof(more), " more");
    users->set_value(more);
    end_card();
}

// ---- Sign-in options ----------------------------------------------------------------

void SettingsApp::build_signin() {
    ac_account a = {};
    me(&a);
    const std::uint32_t uid = a.uid;
    const bool hasPassword = !(a.flags & AC_NO_PASSWORD);
    begin_card();
    char changed[64] = {};
    if (hasPassword) days_ago(changed, sizeof(changed), a.password_changed_unix);
    else copy(changed, sizeof(changed), "None: anyone at this PC can sign in as you");
    Row* password = row("key", "Password", changed);
    button(password, hasPassword ? "Change" : "Add")->on_click = [this, uid, hasPassword] {
        form_.begin(hasPassword ? "Change your password" : "Add a password",
                    "You'll use the new one the next time you sign in or unlock.", hasPassword ? "Change password" : "Add password");
        if (hasPassword) form_.add_field("Current password", true);
        form_.add_field("New password", true);
        form_.add_field("Confirm new password", true);
        form_.on_ok = [this, uid, hasPassword] {
            const int base = hasPassword ? 1 : 0;
            if (std::strcmp(form_.field(base), form_.field(base + 1)) != 0) {
                form_.set_error("The passwords don't match.", base + 1);
                return;
            }
            const int r = ac_set_password(uid, hasPassword ? form_.field(0) : "", form_.field(base));
            if (r != 0) {
                form_.set_error(error_text(r), r == -13 ? 0 : -1);
                return;
            }
            form_.close();
            rebuild();
        };
        form_.show();
    };
    Row* automatic = row("play", "Sign in automatically", "Starts the desktop without asking for your password");
    ui::Switch* sw = at_right(automatic, own(new ui::Switch(automatic, "")), 48, 32);
    sw->set_on((a.flags & AC_AUTO_LOGIN) != 0);
    sw->on_change = [this, uid](bool on) {
        ac_set_flags(uid, on ? AC_AUTO_LOGIN : 0u, AC_AUTO_LOGIN);
        rebuild();
    };
    row("lock", "Lock with Super+L", "Shows the lock screen; your apps keep running")->set_value("Always on");
    end_card();
}

// ---- Other users ----------------------------------------------------------------------

void SettingsApp::reset_password(std::uint32_t uid, const char* name) {
    char title[96] = "A new password for ";
    append(title, sizeof(title), name);
    form_.begin(title, "Tell them the new one; they can change it in Sign-in options.", "Set password");
    form_.add_field("New password", true);
    form_.add_field("Confirm", true);
    form_.pair_last_two();
    form_.on_edit = [this](int) {
        const bool match = std::strcmp(form_.field(0), form_.field(1)) == 0;
        if (form_.field(1)[0] && !match) form_.set_error("Passwords don\xE2\x80\x99t match", 1);
        else form_.set_help(1, "");
        form_.set_ok_enabled(form_.field(0)[0] && match);
    };
    form_.set_ok_enabled(false);
    form_.on_ok = [this, uid] {
        const int r2 = ac_set_password(uid, "", form_.field(0));
        if (r2 != 0) {
            form_.set_error(error_text(r2), -1);
            return;
        }
        form_.close();
        rebuild();
    };
    form_.show();
}

void SettingsApp::build_users() {
    const ui::Theme& t = ui::theme();
    ac_account self = {};
    me(&self);
    const bool admin = (self.flags & AC_ADMIN) != 0;
    // Add user: beside the title (Figma Settings 07).
    ui::Button* addButton = header_button("Add user", "user-plus");
    addButton->set_enabled(admin);
    addButton->on_click = [this] {
        form_.begin("Add a user", "They sign in with this name and password. You can change their access later.", "Add user");
        form_.add_field("User name", false);
        form_.add_field("Display name", false);
        form_.add_field("Password", true);
        form_.add_field("Confirm", true);
        form_.pair_last_two();
        form_.add_type_choice(false);
        form_.set_help(0, "Lowercase, no spaces. Used for their home folder.");
        form_.set_ok_enabled(false);
        form_.on_edit = [this](int) {
            // The name: lowercase letters, digits, - and _.
            const char* name = form_.field(0);
            bool nameOk = name[0] != '\0';
            for (const char* p = name; *p; ++p) {
                if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_')) nameOk = false;
            }
            if (name[0] && !nameOk) {
                form_.set_error("Use lowercase letters, digits, - or _ only", 0);
            } else {
                char help[120] = "Lowercase, no spaces. Used for their home folder: /home/";
                append(help, sizeof(help), name[0] ? name : "\xE2\x80\xA6");
                form_.set_help(0, help);
            }
            const bool both = form_.field(2)[0] && form_.field(3)[0];
            const bool match = std::strcmp(form_.field(2), form_.field(3)) == 0;
            if (form_.field(3)[0] && !match) form_.set_error("Passwords don\xE2\x80\x99t match", 3);
            else form_.set_help(3, "");
            form_.set_ok_enabled(nameOk && both && match);
        };
        form_.on_ok = [this] {
            if (std::strcmp(form_.field(2), form_.field(3)) != 0) {
                form_.set_error("The passwords don't match.", 3);
                return;
            }
            const int uid = ac_add(form_.field(0), form_.field(1)[0] ? form_.field(1) : form_.field(0), form_.field(2),
                                   form_.admin() ? AC_ADMIN : 0u);
            if (uid < 0) {
                form_.set_error(error_text(uid), uid == -17 || uid == -22 ? 0 : -1);
                return;
            }
            form_.close();
            rebuild();
        };
        form_.show();
    };
    // Everyone who can sign in (Figma Settings 07): initials, the name, the
    // kind of account; a row opens what an administrator can change.
    ac_account all[AC_MAX];
    const int n = ac_list(all, AC_MAX);
    static std::uint32_t uids[AC_MAX];
    static char names[AC_MAX][32];
    begin_card();
    for (int i = 0; i < n && i < AC_MAX; ++i) {
        const ac_account& a = all[i];
        uids[i] = a.uid;
        copy(names[i], sizeof(names[i]), a.display_name);
        char desc[128] = {};
        if (a.uid == 0) {
            copy(desc, sizeof(desc), (a.flags & AC_HIDDEN) ? "Maintenance \xC2\xB7 can't sign in until it has a password"
                                                         : "Maintenance");
        } else {
            copy(desc, sizeof(desc), (a.flags & AC_ADMIN) ? "Administrator" : "Standard user");
            if (a.uid == self.uid) append(desc, sizeof(desc), " \xC2\xB7 you");
            if (a.flags & AC_NO_PASSWORD) append(desc, sizeof(desc), " \xC2\xB7 no password");
        }
        Row* r = row(nullptr, a.display_name, desc);
        char initials[4] = {};
        int k = 0;
        for (const char* p = a.display_name; *p && k < 2; ++p) {
            if (p == a.display_name || p[-1] == ' ') {
                const char c = *p;
                initials[k++] = c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
            }
        }
        if (k == 1 && a.display_name[1]) initials[k++] = 0;
        r->set_avatar(initials);
        if (a.uid == self.uid) r->set_chip("circle-check", "Signed in", t.successSoft, t.success);
        else if (a.flags & AC_NO_PASSWORD) r->set_chip("info", "No password", t.warningSoft, t.warning);
        const std::uint32_t uid = a.uid;
        const char* name = names[i];
        const bool isAdmin = (a.flags & AC_ADMIN) != 0;
        if (a.uid == self.uid) {
            link(r, "your-info");
            continue;
        }
        if (!admin) continue;
        r->set_link(true);
        r->on_click = [this, uid, name, isAdmin, desc0 = a.uid == 0] {
            if (desc0) {
                reset_password(uid, name);
                return;
            }
            ask3(name, "Change their password or access, or remove them. Their home folder stays.", "Reset password",
                 isAdmin ? "Make standard user" : "Make administrator", "Remove",
                 [this, uid, name, isAdmin](int choice) {
                     if (choice == 0) {
                         reset_password(uid, name);
                     } else if (choice == 1) {
                         const int r2 = ac_set_flags(uid, isAdmin ? 0u : AC_ADMIN, AC_ADMIN);
                         if (r2 != 0) copy(saveError_, sizeof(saveError_), error_text(r2));
                         rebuild();
                     } else if (choice == 2) {
                         char question[96] = "Remove ";
                         append(question, sizeof(question), name);
                         append(question, sizeof(question), "?");
                         ask(question, "They can't sign in any more. Their home folder stays.", "Remove", "Cancel",
                             [this, uid](int c) {
                                 if (c == 0) {
                                     const int r3 = ac_remove(uid);
                                     if (r3 != 0) copy(saveError_, sizeof(saveError_), error_text(r3));
                                 }
                                 rebuild();
                             });
                     }
                 });
        };
    }
    end_card();
    if (saveError_[0]) note(saveError_, t.danger);
    if (!admin) note("Only an administrator can add, remove or change other people.", t.textDim);

    heading("Guest access");
    begin_card();
    Row* guest = row("users", "Guest account", "Coming in a future update: a sign-in without a password whose files go when they sign out");
    guest->set_unavailable(true);
    toggle(guest, false)->set_enabled(false);
    end_card();
}

}  // namespace settings
