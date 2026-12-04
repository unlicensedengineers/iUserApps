// Settings › Accounts (Figma "Sign-in & accounts" 07f/07g, Settings "Other
// users"): Your info, Sign-in options, Other users. The accounts are the
// kernel's (<instantos/accounts.h>); an administrator manages everyone's.
#include "app.hpp"

#include <instantos/accounts.h>
#include <ui/app.hpp>

namespace settings {

// ---- the form sheet ----------------------------------------------------------------

FormSheet::FormSheet(ui::Window* window)
    : ui::Sheet(window), title_(this), subtitle_(this), labels_ { ui::Label(this), ui::Label(this), ui::Label(this), ui::Label(this) },
      boxes_ { ui::TextBox(this), ui::TextBox(this), ui::TextBox(this), ui::TextBox(this) }, typeLabel_(this),
      standard_(this, "Standard user"), admin_(this, "Administrator: can change settings for everyone"), error_(this),
      cancel_(this, "Cancel"), ok_(this, "OK") {
    const ui::Theme& t = ui::theme();
    title_.set_font(&t.fontTitle());
    subtitle_.set_font(&t.fontSmall()).set_color(&ui::Theme::textDim);
    for (ui::Label& l : labels_) l.set_font(&t.fontSmallMedium());
    typeLabel_.set_font(&t.fontSmallMedium()).set_text("Account type");
    error_.set_font(&t.fontSmall()).set_color(&ui::Theme::danger);
    ok_.set_style(ui::Button::Style::Primary);
    cancel_.on_click = [this] { close_sheet(); };
    ok_.on_click = [this] {
        if (on_ok) on_ok();
    };
    set_visible(false);
}

void FormSheet::begin(const char* title, const char* subtitle, const char* ok) {
    title_.set_text(title);
    subtitle_.set_text(subtitle ? subtitle : "");
    ok_.set_text(ok);
    count_ = 0;
    withType_ = false;
    error_.set_text("");
    for (int i = 0; i < 4; ++i) {
        labels_[i].set_visible(false);
        boxes_[i].set_visible(false);
        boxes_[i].set_text("");
        boxes_[i].set_password(false);
        boxes_[i].set_error(false);
    }
    typeLabel_.set_visible(false);
    standard_.set_visible(false);
    admin_.set_visible(false);
}

void FormSheet::add_field(const char* label, bool password, const char* text) {
    if (count_ >= 4) return;
    labels_[count_].set_text(label).set_visible(true);
    boxes_[count_].set_visible(true);
    boxes_[count_].set_password(password);
    boxes_[count_].set_text(text ? text : "");
    ++count_;
}

void FormSheet::add_type_choice(bool admin) {
    withType_ = true;
    typeLabel_.set_visible(true);
    standard_.set_visible(true);
    admin_.set_visible(true);
    (admin ? admin_ : standard_).set_checked(true);
}

int FormSheet::height() const { return 120 + count_ * 72 + (withType_ ? 96 : 0); }

void FormSheet::show() {
    bring_to_front();
    open_sheet({ 416, height() });
    window()->set_default_button(&ok_);
    window()->set_cancel_button(&cancel_);
    if (count_ > 0) boxes_[0].focus();
}

void FormSheet::set_error(const char* text, int field) {
    error_.set_text(text);
    for (int i = 0; i < count_; ++i) boxes_[i].set_error(i == field);
    place();
}

void FormSheet::close() { close_sheet(); }

const char* FormSheet::field(int i) const { return i >= 0 && i < count_ ? boxes_[i].text() : ""; }
bool FormSheet::admin() const { return withType_ && admin_.checked(); }

void FormSheet::place() {
    const ui::Theme& t = ui::theme();
    const Rect c = card();
    title_.set_bounds({ c.x + 24, c.y + 22, c.width - 48, 26 });
    subtitle_.set_bounds({ c.x + 24, c.y + 50, c.width - 48, 18 });
    int y = c.y + 82;
    for (int i = 0; i < count_; ++i) {
        labels_[i].set_bounds({ c.x + 24, y, c.width - 48, 18 });
        boxes_[i].set_bounds({ c.x + 24, y + 20, c.width - 48, 40 });
        y += 72;
    }
    if (withType_) {
        typeLabel_.set_bounds({ c.x + 24, y, c.width - 48, 18 });
        standard_.set_bounds({ c.x + 24, y + 22, c.width - 48, 32 });
        admin_.set_bounds({ c.x + 24, y + 56, c.width - 48, 32 });
        y += 96;
    }
    error_.set_bounds({ c.x + 24, y - 4, c.width - 48, 18 });
    const int okWidth = t.fontMedium().width(ok_.text()) + 40;
    ok_.set_bounds({ c.right() - 24 - okWidth, c.bottom() - 20 - 36, okWidth, 36 });
    cancel_.set_bounds({ c.right() - 24 - okWidth - 8 - 92, c.bottom() - 20 - 36, 92, 36 });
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

void SettingsApp::build_users() {
    const ui::Theme& t = ui::theme();
    ac_account self = {};
    me(&self);
    const bool admin = (self.flags & AC_ADMIN) != 0;
    begin_card();
    Row* add = row("users", "Add another user", "They sign in with their own name and password");
    ui::Button* addButton = button(add, "Add user");
    addButton->set_enabled(admin);
    if (!admin) unavailable(add, "Needs an administrator");
    addButton->on_click = [this] {
        form_.begin("Add a user", "They can sign in with this name and password.", "Add user");
        form_.add_field("User name", false);
        form_.add_field("Display name", false);
        form_.add_field("Password", true);
        form_.add_field("Confirm password", true);
        form_.add_type_choice(false);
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
    end_card();

    heading("Users on this PC");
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
        copy(desc, sizeof(desc), a.name);
        if (a.uid == 0) {
            append(desc, sizeof(desc), (a.flags & AC_HIDDEN) ? " \xC2\xB7 Maintenance: can't sign in until it has a password of its own"
                                                             : " \xC2\xB7 Maintenance");
        } else {
            append(desc, sizeof(desc), (a.flags & AC_ADMIN) ? " \xC2\xB7 Administrator" : " \xC2\xB7 Standard user");
            if (a.flags & AC_NO_PASSWORD) append(desc, sizeof(desc), " \xC2\xB7 no password");
        }
        Row* r = row("user", a.display_name, desc);
        if (a.uid == self.uid) r->set_value("You");
        if (!admin) continue;
        const std::uint32_t uid = a.uid;
        const char* name = names[i];
        if (a.uid != self.uid && a.uid != 0) {
            button(r, "Remove", ui::Button::Style::Danger)->on_click = [this, uid, name] {
                char question[96] = "Remove ";
                append(question, sizeof(question), name);
                append(question, sizeof(question), "?");
                ask(question, "They can't sign in any more. Their home folder stays.", "Remove", "Cancel",
                    [this, uid](int choice) {
                        if (choice == 0) {
                            const int r2 = ac_remove(uid);
                            if (r2 != 0) copy(saveError_, sizeof(saveError_), error_text(r2));
                        }
                        rebuild();
                    });
            };
        }
        if (a.uid != self.uid) {
            button(r, a.uid == 0 ? "Set password" : "Reset password")->on_click = [this, uid, name] {
                char title[96] = "A new password for ";
                append(title, sizeof(title), name);
                form_.begin(title, "Tell them the new one; they can change it in Sign-in options.", "Set password");
                form_.add_field("New password", true);
                form_.add_field("Confirm new password", true);
                form_.on_ok = [this, uid] {
                    if (std::strcmp(form_.field(0), form_.field(1)) != 0) {
                        form_.set_error("The passwords don't match.", 1);
                        return;
                    }
                    const int r2 = ac_set_password(uid, "", form_.field(0));
                    if (r2 != 0) {
                        form_.set_error(error_text(r2), -1);
                        return;
                    }
                    form_.close();
                    rebuild();
                };
                form_.show();
            };
        }
        if (a.uid != 0 && a.uid != self.uid) {
            const bool isAdmin = (a.flags & AC_ADMIN) != 0;
            button(r, isAdmin ? "Make standard" : "Make administrator")->on_click = [this, uid, isAdmin] {
                const int r2 = ac_set_flags(uid, isAdmin ? 0u : AC_ADMIN, AC_ADMIN);
                if (r2 != 0) copy(saveError_, sizeof(saveError_), error_text(r2));
                rebuild();
            };
        }
    }
    end_card();
    if (saveError_[0]) note(saveError_, t.danger);
    if (!admin) note("Only an administrator can add, remove or change other people.", t.textDim);
}

}  // namespace settings
