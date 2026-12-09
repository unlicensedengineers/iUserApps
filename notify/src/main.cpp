// notify: posts a notification to the notification centre (ui/notify.hpp),
// as the account that runs it.
//
//   notify [-a APP] [-i ICON] [-s STATUS] TITLE [BODY...]
//
// APP is the name shown on it ("Terminal" when left out), ICON a line icon
// of /System/Assets/icons, STATUS a warning chip ("Needs a look"); the words
// of BODY are joined by spaces.
#include <cstring.hpp>
#include <syscall.hpp>
#include <ui/notify.hpp>

namespace {

void err(const char* text) { std::write(2, text, std::strlen(text)); }

int usage() {
    err("usage: notify [-a APP] [-i ICON] [-s STATUS] TITLE [BODY...]\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    ui::Notification note;
    note.app = "Terminal";
    note.icon = "terminal";
    int i = 1;
    for (; i + 1 < argc && argv[i][0] == '-'; i += 2) {
        if (std::strcmp(argv[i], "-a") == 0) note.app = argv[i + 1];
        else if (std::strcmp(argv[i], "-i") == 0) note.icon = argv[i + 1];
        else if (std::strcmp(argv[i], "-s") == 0) note.status = argv[i + 1];
        else return usage();
    }
    if (i >= argc) return usage();
    note.title = argv[i++];
    static char body[184];
    body[0] = '\0';
    std::size_t n = 0;
    for (; i < argc; ++i) {
        for (const char* p = argv[i]; *p && n + 2 < sizeof(body); ++p) body[n++] = *p;
        if (i + 1 < argc && n + 2 < sizeof(body)) body[n++] = ' ';
    }
    body[n] = '\0';
    note.body = body;
    if (!ui::notify(note)) {
        err("notify: the settings store is not running\n");
        return 1;
    }
    return 0;
}
