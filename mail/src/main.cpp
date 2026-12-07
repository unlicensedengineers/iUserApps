// Mail (Figma Apps 13 "Mail · Inbox"): the mail in ~/Mail, a folder each
// (Inbox, Sent, Drafts, Archive, Spam, Trash) of .eml files; read, starred,
// filed and deleted here. Zandex has no mail service yet (no IMAP or SMTP),
// so new mail does not arrive and nothing is sent: the app says so, and
// keeps what you write in Drafts.
#include <cstdint.hpp>
#include <cstdio.hpp>
#include <cstring.hpp>
#include <fcntl.h>
#include <instantos/paths.h>
#include <stdlib.h>
#include <syscall.hpp>
#include <time.hpp>
#include <timezone.hpp>
#include <ui/app.hpp>
#include <ui/dialogs.hpp>
#include <ui/menu.hpp>
#include <ui/textedit.hpp>
#include <ui/ui.hpp>

namespace {

constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);
constexpr int kSide = 212;
constexpr int kList = 372;
constexpr int kToolbar = 49;
constexpr int kRowH = 83;
constexpr int kMaxMessages = 256;
constexpr int kMaxAttachments = 4;
constexpr int kFolders = 6;

using ui::Color;
using ui::Rect;

enum Folder : int { Inbox, Sent, Drafts, Archive, Spam, Trash, Starred };
const char* const kFolderDirs[kFolders] = { "Inbox", "Sent", "Drafts", "Archive", "Spam", "Trash" };

void copy(char* out, std::size_t size, const char* text) {
    std::size_t i = 0;
    for (; text && text[i] && i + 1 < size; ++i) out[i] = text[i];
    if (size) out[i] = '\0';
}
void copy_n(char* out, std::size_t size, const char* text, std::size_t n) {
    std::size_t i = 0;
    for (; i < n && text[i] && i + 1 < size; ++i) out[i] = text[i];
    if (size) out[i] = '\0';
}
char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
bool starts_ci(const char* s, const char* prefix) {
    for (; *prefix; ++s, ++prefix) {
        if (lower(*s) != lower(*prefix)) return false;
    }
    return true;
}
bool contains_ci(const char* hay, const char* needle) {
    if (!needle[0]) return true;
    for (std::size_t i = 0; hay[i]; ++i) {
        if (starts_ci(hay + i, needle)) return true;
    }
    return false;
}

const ui::Image* icon(const char* name, Color color, int size = 16) {
    struct Cached {
        char name[32];
        std::uint32_t color;
        int size;
        std::uint32_t generation;
        ui::Image image;
    };
    static Cached cache[48];
    static int next = 0;
    const std::uint32_t key = static_cast<std::uint32_t>(color.r) << 16 | static_cast<std::uint32_t>(color.g) << 8 | color.b;
    for (Cached& c : cache) {
        if (c.size == size && c.color == key && c.generation == ui::theme_generation() && std::strcmp(c.name, name) == 0) {
            return c.image.valid() ? &c.image : nullptr;
        }
    }
    Cached& c = cache[next];
    next = (next + 1) % 48;
    copy(c.name, sizeof(c.name), name);
    c.color = key;
    c.size = size;
    c.generation = ui::theme_generation();
    char path[96];
    std::snprintf(path, sizeof(path), "%s%s.svg", INSTANTOS_ICONS_DIR, name);
    c.image.reset();
    if (c.image.load_svg(path, size, size)) c.image.tint(color);
    return c.image.valid() ? &c.image : nullptr;
}

const ui::Font& em(const char* file, float size, ui::Font& f, bool& tried, const ui::Font& fallback) {
    if (!tried) {
        tried = true;
        char path[128];
        std::snprintf(path, sizeof(path), "%s%s", INSTANTOS_FONTS_DIR, file);
        f.load_em(path, size);
    }
    return f.valid() ? f : fallback;
}
const ui::Font& semi24() { static ui::Font f; static bool t = false; return em("Inter-SemiBold.ttf", 24, f, t, ui::theme().fontHeading()); }
const ui::Font& semi18() { static ui::Font f; static bool t = false; return em("Inter-SemiBold.ttf", 18, f, t, ui::theme().fontHeading()); }
const ui::Font& semi13() { static ui::Font f; static bool t = false; return em("Inter-SemiBold.ttf", 13, f, t, ui::theme().fontMedium()); }
const ui::Font& mono11() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Regular.ttf", 11, f, t, ui::theme().fontMono()); }

// ---- files ------------------------------------------------------------------------

char gRoot[256];

void root_path() {
    const char* home = getenv("HOME");
    std::snprintf(gRoot, sizeof(gRoot), "%s/Mail", home ? home : "");
}
void make_dirs() {
    std::mkdir(gRoot, 0700);
    char dir[300];
    for (const char* f : kFolderDirs) {
        std::snprintf(dir, sizeof(dir), "%s/%s", gRoot, f);
        std::mkdir(dir, 0700);
    }
}
std::size_t read_file(const char* path, char* out, std::size_t size) {
    const std::FileHandle f = std::open(path, O_RDONLY);
    if (f == fail) return 0;
    std::uint64_t total = 0;
    while (total + 1 < size) {
        const std::uint64_t n = std::read(f, out + total, size - 1 - total);
        if (n == fail || n == 0) break;
        total += n;
    }
    std::close(f);
    out[total] = '\0';
    return static_cast<std::size_t>(total);
}
bool write_file(const char* path, const char* data, std::size_t length) {
    const std::FileHandle f = std::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (f == fail) return false;
    std::write(f, data, length);
    std::close(f);
    return true;
}

// ---- decoding ----------------------------------------------------------------------

int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
// Base64 into out; returns the length.
std::size_t b64_decode(const char* in, std::size_t n, char* out, std::size_t size) {
    std::size_t o = 0;
    unsigned acc = 0;
    int bits = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const int v = b64_value(in[i]);
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<unsigned>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o < size) out[o++] = static_cast<char>((acc >> bits) & 0xFF);
        }
    }
    return o;
}
int hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}
std::size_t qp_decode(const char* in, std::size_t n, char* out, std::size_t size, bool underscoreSpace) {
    std::size_t o = 0;
    for (std::size_t i = 0; i < n && o < size; ++i) {
        if (in[i] == '=' && i + 1 < n && (in[i + 1] == '\n' || in[i + 1] == '\r')) {
            ++i;
            if (in[i] == '\r' && i + 1 < n && in[i + 1] == '\n') ++i;
        } else if (in[i] == '=' && i + 2 < n && hex(in[i + 1]) >= 0 && hex(in[i + 2]) >= 0) {
            out[o++] = static_cast<char>(hex(in[i + 1]) * 16 + hex(in[i + 2]));
            i += 2;
        } else if (underscoreSpace && in[i] == '_') {
            out[o++] = ' ';
        } else {
            out[o++] = in[i];
        }
    }
    return o;
}
// "=?utf-8?Q?Caf=C3=A9?=" words in a header.
void decode_words(const char* in, char* out, std::size_t size) {
    std::size_t o = 0;
    for (const char* p = in; *p && o + 1 < size;) {
        if (p[0] == '=' && p[1] == '?') {
            const char* q1 = p + 2;
            while (*q1 && *q1 != '?') ++q1;
            if (*q1 == '?' && q1[1] && q1[2] == '?') {
                const char enc = lower(q1[1]);
                const char* text = q1 + 3;
                const char* end = text;
                while (*end && !(end[0] == '?' && end[1] == '=')) ++end;
                if (*end) {
                    const std::size_t n = enc == 'b' ? b64_decode(text, static_cast<std::size_t>(end - text), out + o, size - 1 - o)
                                                     : qp_decode(text, static_cast<std::size_t>(end - text), out + o, size - 1 - o, true);
                    o += n;
                    p = end + 2;
                    // Between two encoded words the space goes.
                    const char* s = p;
                    while (*s == ' ' || *s == '\t') ++s;
                    if (s[0] == '=' && s[1] == '?') p = s;
                    continue;
                }
            }
        }
        out[o++] = *p++;
    }
    out[o] = '\0';
}

// A header's value (unfolded), "" if missing.
void header(const char* head, std::size_t headLen, const char* name, char* out, std::size_t size) {
    out[0] = '\0';
    const std::size_t nl = std::strlen(name);
    for (std::size_t i = 0; i < headLen;) {
        const char* line = head + i;
        if (starts_ci(line, name) && line[nl] == ':') {
            std::size_t o = 0;
            const char* p = line + nl + 1;
            while (*p == ' ' || *p == '\t') ++p;
            while (p < head + headLen && o + 1 < size) {
                if (*p == '\r') {
                    ++p;
                    continue;
                }
                if (*p == '\n') {
                    if (p + 1 < head + headLen && (p[1] == ' ' || p[1] == '\t')) {
                        ++p;
                        while (*p == ' ' || *p == '\t') ++p;
                        out[o++] = ' ';
                        continue;
                    }
                    break;
                }
                out[o++] = *p++;
            }
            out[o] = '\0';
            return;
        }
        while (i < headLen && head[i] != '\n') ++i;
        ++i;
    }
}
// A parameter of a header value: boundary="abc", filename=x.pdf.
void param(const char* value, const char* name, char* out, std::size_t size) {
    out[0] = '\0';
    for (const char* p = value; *p; ++p) {
        if (!starts_ci(p, name)) continue;
        const char* q = p + std::strlen(name);
        while (*q == ' ') ++q;
        if (*q != '=') continue;
        ++q;
        while (*q == ' ') ++q;
        std::size_t o = 0;
        if (*q == '"') {
            ++q;
            while (*q && *q != '"' && o + 1 < size) out[o++] = *q++;
        } else {
            while (*q && *q != ';' && *q != ' ' && o + 1 < size) out[o++] = *q++;
        }
        out[o] = '\0';
        return;
    }
}

// HTML to plain text, roughly (tags out, paragraphs kept, a few entities).
std::size_t strip_html(char* text, std::size_t n) {
    std::size_t o = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (text[i] == '<') {
            const bool block = starts_ci(text + i, "<br") || starts_ci(text + i, "<p") || starts_ci(text + i, "</p") ||
                               starts_ci(text + i, "<div") || starts_ci(text + i, "</div");
            while (i < n && text[i] != '>') ++i;
            if (block && o && text[o - 1] != '\n') text[o++] = '\n';
            continue;
        }
        if (text[i] == '&') {
            struct E { const char* name; char c; };
            static const E kEntities[] = { { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&nbsp;", ' ' }, { "&quot;", '"' } };
            bool done = false;
            for (const E& e : kEntities) {
                if (starts_ci(text + i, e.name)) {
                    text[o++] = e.c;
                    i += std::strlen(e.name) - 1;
                    done = true;
                    break;
                }
            }
            if (done) continue;
        }
        if (text[i] == '\r') continue;
        text[o++] = text[i];
    }
    text[o] = '\0';
    return o;
}

// ---- messages ----------------------------------------------------------------------

struct Attachment {
    char name[96];
    std::uint64_t size;
};

struct Message {
    char file[128];          // within its folder
    int folder;
    bool seen, flagged;
    char from[96];           // the name
    char address[96];
    int toCount;
    char subject[160];
    std::int64_t when;       // unix seconds
    char preview[200];
    int attachments;
    Attachment attach[kMaxAttachments];
};
Message gMessages[kMaxMessages];
int gMessageCount = 0;

// The last message read: its raw text, its body, where its files are.
char gRaw[512 * 1024];
std::size_t gRawLen = 0;
char gBody[64 * 1024];
struct PartRef {
    std::size_t start, end;   // the encoded body in gRaw
    bool base64, qp;
};
PartRef gParts[kMaxAttachments];

// Parses an entity (headers and body) between start and end of gRaw; the
// first text part goes to body (plain text wins over HTML), files to the
// message's attachments.
void parse_entity(Message& m, std::size_t start, std::size_t end, char* body, std::size_t bodySize, bool* haveText, int depth) {
    if (depth > 4 || start >= end) return;
    // The headers end at the first empty line.
    std::size_t headEnd = start;
    while (headEnd < end) {
        if (gRaw[headEnd] == '\n' &&
            (headEnd + 1 >= end || gRaw[headEnd + 1] == '\n' || (gRaw[headEnd + 1] == '\r' && headEnd + 2 < end && gRaw[headEnd + 2] == '\n'))) {
            break;
        }
        ++headEnd;
    }
    const char* head = gRaw + start;
    const std::size_t headLen = headEnd - start;
    std::size_t bodyStart = headEnd + 1;
    if (bodyStart < end && gRaw[bodyStart] == '\r') ++bodyStart;
    if (bodyStart < end && gRaw[bodyStart] == '\n') ++bodyStart;
    char type[256], encoding[64], disposition[256], name[128];
    header(head, headLen, "Content-Type", type, sizeof(type));
    header(head, headLen, "Content-Transfer-Encoding", encoding, sizeof(encoding));
    header(head, headLen, "Content-Disposition", disposition, sizeof(disposition));
    if (starts_ci(type, "multipart/")) {
        char boundary[128];
        param(type, "boundary", boundary, sizeof(boundary));
        if (!boundary[0]) return;
        char marker[136];
        std::snprintf(marker, sizeof(marker), "--%s", boundary);
        const std::size_t ml = std::strlen(marker);
        std::size_t partStart = 0;
        for (std::size_t i = bodyStart; i + ml <= end; ++i) {
            if ((i == bodyStart || gRaw[i - 1] == '\n') && std::strncmp(gRaw + i, marker, ml) == 0) {
                if (partStart) parse_entity(m, partStart, i, body, bodySize, haveText, depth + 1);
                if (gRaw[i + ml] == '-' && gRaw[i + ml + 1] == '-') return;
                i += ml;
                while (i < end && gRaw[i] != '\n') ++i;
                partStart = i + 1;
            }
        }
        return;
    }
    const bool base64 = starts_ci(encoding, "base64");
    const bool qp = starts_ci(encoding, "quoted-printable");
    name[0] = '\0';
    param(disposition, "filename", name, sizeof(name));
    if (!name[0]) param(type, "name", name, sizeof(name));
    const bool text = !type[0] || starts_ci(type, "text/plain") || starts_ci(type, "text/html");
    if (name[0] || starts_ci(disposition, "attachment") || !text) {
        if (m.attachments < kMaxAttachments) {
            Attachment& a = m.attach[m.attachments];
            char decoded[128];
            decode_words(name[0] ? name : "attachment", decoded, sizeof(decoded));
            copy(a.name, sizeof(a.name), decoded);
            std::size_t n = 0;
            for (std::size_t i = bodyStart; i < end; ++i) {
                if (b64_value(gRaw[i]) >= 0) ++n;
            }
            a.size = base64 ? n * 3 / 4 : end - bodyStart;
            gParts[m.attachments] = { bodyStart, end, base64, qp };
            ++m.attachments;
        }
        return;
    }
    if (*haveText) return;
    std::size_t n;
    if (base64) n = b64_decode(gRaw + bodyStart, end - bodyStart, body, bodySize - 1);
    else if (qp) n = qp_decode(gRaw + bodyStart, end - bodyStart, body, bodySize - 1, false);
    else {
        n = end - bodyStart < bodySize - 1 ? end - bodyStart : bodySize - 1;
        std::memcpy(body, gRaw + bodyStart, n);
    }
    body[n] = '\0';
    if (starts_ci(type, "text/html")) {
        strip_html(body, n);
    } else {
        std::size_t o = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (body[i] != '\r') body[o++] = body[i];
        }
        body[o] = '\0';
    }
    *haveText = !starts_ci(type, "text/html");
}

// "Fri, 27 Nov 2026 10:12:00 +0100" to unix seconds; 0 if unreadable.
std::int64_t parse_date(const char* s) {
    static const char* const kMon[12] = { "jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec" };
    const char* p = s;
    while (*p && !(*p >= '0' && *p <= '9')) ++p;
    int day = 0;
    while (*p >= '0' && *p <= '9') day = day * 10 + (*p++ - '0');
    while (*p == ' ') ++p;
    int mon = 0;
    for (int i = 0; i < 12; ++i) {
        if (starts_ci(p, kMon[i])) mon = i + 1;
    }
    while (*p && *p != ' ') ++p;
    while (*p == ' ') ++p;
    int year = 0;
    while (*p >= '0' && *p <= '9') year = year * 10 + (*p++ - '0');
    while (*p == ' ') ++p;
    int hms[3] = {};
    for (int k = 0; k < 3; ++k) {
        while (*p >= '0' && *p <= '9') hms[k] = hms[k] * 10 + (*p++ - '0');
        if (*p == ':') ++p;
        else break;
    }
    while (*p == ' ') ++p;
    int zone = 0;
    if (*p == '+' || *p == '-') {
        const int sign = *p == '-' ? -1 : 1;
        ++p;
        int v = 0;
        for (int k = 0; k < 4 && *p >= '0' && *p <= '9'; ++k) v = v * 10 + (*p++ - '0');
        zone = sign * ((v / 100) * 60 + v % 100);
    }
    if (!mon || !day || year < 1970) return 0;
    return std::tz::days_from_civil(year, static_cast<unsigned>(mon), static_cast<unsigned>(day)) * 86400 + hms[0] * 3600 + hms[1] * 60 +
           hms[2] - zone * 60;
}

// "Jo Okafor <jo@zandex.org>" into name and address.
void split_address(const char* value, char* name, std::size_t nameSize, char* addr, std::size_t addrSize) {
    char decoded[192];
    decode_words(value, decoded, sizeof(decoded));
    const char* lt = decoded;
    while (*lt && *lt != '<') ++lt;
    name[0] = '\0';
    if (*lt == '<') {
        const char* gt = lt + 1;
        while (*gt && *gt != '>') ++gt;
        copy_n(addr, addrSize, lt + 1, static_cast<std::size_t>(gt - lt - 1));
        // The name before it, without spaces or quotes round it.
        const char* a = decoded;
        const char* b = lt;
        while (a < b && (*a == ' ' || *a == '"')) ++a;
        while (b > a && (b[-1] == ' ' || b[-1] == '"')) --b;
        copy_n(name, nameSize, a, static_cast<std::size_t>(b - a));
    } else {
        copy(addr, addrSize, decoded);
    }
    if (!name[0]) {
        // The address' local part.
        std::size_t n = 0;
        while (addr[n] && addr[n] != '@') ++n;
        copy_n(name, nameSize, addr, n);
    }
}

// Reads a message: its headers into m, its body into gBody, where its
// files are into gParts.
bool load_message(Message& m) {
    char path[400];
    std::snprintf(path, sizeof(path), "%s/%s/%s", gRoot, kFolderDirs[m.folder], m.file);
    gRawLen = read_file(path, gRaw, sizeof(gRaw));
    if (!gRawLen) return false;
    std::size_t headEnd = 0;
    while (headEnd < gRawLen && !(gRaw[headEnd] == '\n' && (gRaw[headEnd + 1] == '\n' || (gRaw[headEnd + 1] == '\r' && gRaw[headEnd + 2] == '\n')))) {
        ++headEnd;
    }
    char value[400];
    header(gRaw, headEnd, "From", value, sizeof(value));
    split_address(value, m.from, sizeof(m.from), m.address, sizeof(m.address));
    header(gRaw, headEnd, "Subject", value, sizeof(value));
    decode_words(value, m.subject, sizeof(m.subject));
    if (!m.subject[0]) copy(m.subject, sizeof(m.subject), "(no subject)");
    header(gRaw, headEnd, "Date", value, sizeof(value));
    m.when = parse_date(value);
    m.toCount = 0;
    const char* fields[2] = { "To", "Cc" };
    for (const char* f : fields) {
        header(gRaw, headEnd, f, value, sizeof(value));
        if (!value[0]) continue;
        ++m.toCount;
        for (const char* p = value; *p; ++p) {
            if (*p == ',') ++m.toCount;
        }
    }
    m.attachments = 0;
    bool haveText = false;
    gBody[0] = '\0';
    parse_entity(m, 0, gRawLen, gBody, sizeof(gBody), &haveText, 0);
    // The preview: the first words that say something (past a short greeting).
    std::size_t o = 0;
    const char* p = gBody;
    while (*p == '\n' || *p == ' ') ++p;
    const char* firstLineEnd = p;
    while (*firstLineEnd && *firstLineEnd != '\n') ++firstLineEnd;
    if (firstLineEnd - p < 24 && firstLineEnd > p && firstLineEnd[-1] == ',') p = firstLineEnd;
    for (; *p && o + 1 < sizeof(m.preview); ++p) {
        const char c = *p == '\n' || *p == '\t' ? ' ' : *p;
        if (c == ' ' && (o == 0 || m.preview[o - 1] == ' ')) continue;
        m.preview[o++] = c;
    }
    m.preview[o] = '\0';
    return true;
}

// Seen and starred, per message: ~/Mail/.state ("Inbox/x.eml\tS\tF").
void load_state() {
    static char text[32 * 1024];
    char path[300];
    std::snprintf(path, sizeof(path), "%s/.state", gRoot);
    if (!read_file(path, text, sizeof(text))) return;
    for (char* line = text; *line;) {
        char* end = line;
        while (*end && *end != '\n') ++end;
        const bool more = *end != '\0';
        *end = '\0';
        char* tab = line;
        while (*tab && *tab != '\t') ++tab;
        if (*tab) {
            *tab = '\0';
            const bool seen = tab[1] == 'S';
            const bool flagged = tab[2] == '\t' && tab[3] == 'F';
            for (int i = 0; i < gMessageCount; ++i) {
                char key[200];
                std::snprintf(key, sizeof(key), "%s/%s", kFolderDirs[gMessages[i].folder], gMessages[i].file);
                if (std::strcmp(key, line) == 0) {
                    gMessages[i].seen = seen;
                    gMessages[i].flagged = flagged;
                }
            }
        }
        line = more ? end + 1 : end;
    }
}
void save_state() {
    static char text[32 * 1024];
    std::size_t n = 0;
    text[0] = '\0';
    for (int i = 0; i < gMessageCount; ++i) {
        const Message& m = gMessages[i];
        if (!m.seen && !m.flagged) continue;
        const int w = std::snprintf(text + n, sizeof(text) - n, "%s/%s\t%c\t%c\n", kFolderDirs[m.folder], m.file, m.seen ? 'S' : '-',
                                    m.flagged ? 'F' : '-');
        if (w > 0 && n + static_cast<std::size_t>(w) < sizeof(text)) n += static_cast<std::size_t>(w);
    }
    char path[300];
    std::snprintf(path, sizeof(path), "%s/.state", gRoot);
    write_file(path, text, n);
}

void load_all() {
    gMessageCount = 0;
    static std::DirEntry entries[kMaxMessages];
    for (int f = 0; f < kFolders; ++f) {
        char dir[300];
        std::snprintf(dir, sizeof(dir), "%s/%s", gRoot, kFolderDirs[f]);
        const std::uint64_t n = std::readdir(dir, entries, kMaxMessages);
        for (std::uint64_t i = 0; n != fail && i < n && gMessageCount < kMaxMessages; ++i) {
            if (entries[i].type != std::FileType::Regular) continue;
            const std::size_t len = std::strlen(entries[i].name);
            if (len < 5 || std::strcmp(entries[i].name + len - 4, ".eml") != 0) continue;
            Message& m = gMessages[gMessageCount];
            m = Message {};
            copy(m.file, sizeof(m.file), entries[i].name);
            m.folder = f;
            // Drafts and Sent are yours: read.
            m.seen = f == Sent || f == Drafts;
            if (load_message(m)) ++gMessageCount;
        }
    }
    load_state();
}

void initials(const char* name, char* out) {
    int n = 0;
    bool next = true;
    for (const char* p = name; *p && n < 2; ++p) {
        if (*p == ' ' || *p == '.' || *p == '-') {
            next = true;
            continue;
        }
        if (next && static_cast<unsigned char>(*p) < 0x80) {
            out[n++] = *p >= 'a' && *p <= 'z' ? static_cast<char>(*p - 32) : *p;
            next = false;
        }
    }
    out[n] = '\0';
}

// "10:12" today, "Yesterday", else "25 Nov".
void when_text(std::int64_t when, char* out, std::size_t size) {
    static const char* const kMonths[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    out[0] = '\0';
    if (!when) return;
    const std::int64_t local = std::tz::local(when);
    const std::int64_t today = std::tz::local_now() / 86400;
    if (local / 86400 == today) {
        std::tz::clock_text(out, size, local, false);
    } else if (local / 86400 + 1 == today) {
        copy(out, size, "Yesterday");
    } else {
        const std::Time::DateTime d = std::Time::from_unix(static_cast<std::uint64_t>(local));
        std::snprintf(out, size, "%u %s", d.day, d.month >= 1 && d.month <= 12 ? kMonths[d.month - 1] : "");
    }
}

void size_text(std::uint64_t bytes, char* out, std::size_t size) {
    if (bytes >= 1024 * 1024) std::snprintf(out, size, "%llu.%llu MB", bytes / (1024 * 1024), bytes % (1024 * 1024) * 10 / (1024 * 1024));
    else if (bytes >= 1024) std::snprintf(out, size, "%llu KB", (bytes + 512) / 1024);
    else std::snprintf(out, size, "%llu B", bytes);
}

// ---- compose -------------------------------------------------------------------------

class ComposeSheet : public ui::Sheet {
public:
    explicit ComposeSheet(ui::Window* w)
        : ui::Sheet(w), heading_(this), toLabel_(this), to_(this), subjectLabel_(this), subject_(this), body_(this), note_(this),
          discard_(this), draft_(this), send_(this) {
        heading_.set_font(&ui::theme().fontTitle());
        heading_.set_text("New message");
        toLabel_.set_text("To");
        subjectLabel_.set_text("Subject");
        toLabel_.set_font(&ui::theme().fontSmallMedium());
        subjectLabel_.set_font(&ui::theme().fontSmallMedium());
        note_.set_color(&ui::Theme::textDim);
        discard_.set_text("Discard");
        draft_.set_text("Save draft");
        send_.set_text("Send").set_style(ui::Button::Style::Primary);
        discard_.on_click = [this] { close_sheet(); };
        draft_.on_click = [this] {
            close_sheet();
            if (on_draft) on_draft(to_.text(), subject_.text(), body_.text());
        };
        send_.on_click = [this] {
            // No mail service: say so, and keep it.
            note_.set_color(&ui::Theme::danger);
            note_.set_text("Zandex can't send mail yet (no mail account). Save it as a draft.");
        };
        set_footer(64);
    }
    void show(const char* to, const char* subject, const char* body) {
        to_.set_text(to);
        subject_.set_text(subject);
        body_.set_text(body);
        note_.set_color(&ui::Theme::textDim);
        note_.set_text("");
        open_sheet({ 600, 520 });
        window()->set_cancel_button(&discard_);
        if (to[0]) window()->focus(&body_);
        else window()->focus(&to_);
    }
    ui::Callback<void(const char*, const char*, const char*)> on_draft;

protected:
    void place() override {
        const Rect c = card();
        const int x = c.x + 24, field = c.x + 24 + 70, w = c.width - 48 - 70;
        heading_.set_bounds({ x, c.y + 20, c.width - 48, 22 });
        toLabel_.set_bounds({ x, c.y + 58, 66, 32 });
        to_.set_bounds({ field, c.y + 58, w, 32 });
        subjectLabel_.set_bounds({ x, c.y + 98, 66, 32 });
        subject_.set_bounds({ field, c.y + 98, w, 32 });
        body_.set_bounds({ x, c.y + 142, c.width - 48, c.height - 142 - 64 - 40 });
        note_.set_bounds({ x, c.bottom() - 64 - 32, c.width - 48, 24 });
        const int by = c.bottom() - 16 - 32;
        send_.set_bounds({ c.right() - 24 - 80, by, 80, 32 });
        draft_.set_bounds({ c.right() - 24 - 80 - 8 - 104, by, 104, 32 });
        discard_.set_bounds({ x, by, 88, 32 });
    }

private:
    ui::Label heading_;
    ui::Label toLabel_;
    ui::TextBox to_;
    ui::Label subjectLabel_;
    ui::TextBox subject_;
    ui::TextEdit body_;
    ui::Label note_;
    ui::Button discard_;
    ui::Button draft_;
    ui::Button send_;
};

}  // namespace

// ---- the window ----------------------------------------------------------------------

class MailApp : public ui::Window {
public:
    MailApp() : compose_(this), search_(this), reply_(this), send_(this), composeSheet_(this), notice_(this) {}

protected:
    void on_create() override;
    void on_size(ui::Size) override { place(); }
    void on_paint(ui::Canvas& c, const Rect& dirty) override;
    void on_mouse_down(const ui::MouseEvent& m) override;
    void on_mouse_move(const ui::MouseEvent& m) override;
    void on_wheel(const ui::MouseEvent& m, int delta) override;
    void on_timer(int id) override;
    bool on_key_down(const ui::KeyEvent& key) override;

private:
    void place();
    int shown(int* out) const;
    void open(int index);
    void select_folder(int folder);
    void move_to(int folder);
    void toast(const char* text);
    void save_draft(const char* to, const char* subject, const char* body);
    void download(int attachment);
    void more_menu();
    void paint_side(ui::Canvas& c);
    void paint_list(ui::Canvas& c);
    void paint_reader(ui::Canvas& c);
    int paint_wrapped(ui::Canvas& c, const char* text, int x, int y, int width, int bottom);
    Rect folder_rect(int i) const { return { 12, 63 + i * 36, kSide - 25, 32 }; }
    Rect segment(int i) const { return { kSide + 356 - 115 + 4 + (i ? 50 : 0), 18, i ? 57 : 50, 24 }; }
    Rect tool(int i) const { return { client_size().width - 40 - (3 - i) * 36, 9, 30, 30 }; }
    Rect attachment_rect(int i) const;
    int unread(int folder) const;
    int count(int folder) const;

    ui::Button compose_;
    ui::TextBox search_;
    ui::TextBox reply_;
    ui::Button send_;
    ComposeSheet composeSheet_;
    ui::MessageSheet notice_;
    ui::Menu* menu_ = nullptr;
    int folder_ = Inbox;
    bool unreadOnly_ = false;
    int selected_ = -1;        // in gMessages
    int scroll_ = 0;           // the list's
    int hoverRow_ = -1;
    char toast_[96] = {};
    int toastTimer_ = 0;
    int attachmentsY_ = 0;     // where the open message's files are painted
    char replyHint_[96] = {};
};

void MailApp::on_create() {
    const ui::Theme& t = ui::theme();
    root_path();
    make_dirs();
    load_all();
    compose_.set_text("Compose").set_style(ui::Button::Style::Primary);
    compose_.set_icon(icon("pencil", t.accentText));
    compose_.on_click = [this] { composeSheet_.show("", "", ""); };
    search_.set_placeholder("Search mail");
    search_.set_icon(icon("search", t.textDim));
    search_.on_change = [this](const char*) {
        scroll_ = 0;
        invalidate();
    };
    reply_.set_placeholder("Reply");
    send_.set_text("Send").set_style(ui::Button::Style::Primary);
    send_.set_icon(icon("send", t.accentText));
    send_.on_click = [this] {
        if (selected_ < 0 || !reply_.text()[0]) {
            reply_.focus();
            return;
        }
        const Message& m = gMessages[selected_];
        char subject[200];
        std::snprintf(subject, sizeof(subject), "%s%s", starts_ci(m.subject, "Re:") ? "" : "Re: ", m.subject);
        save_draft(m.address, subject, reply_.text());
        reply_.set_text("");
        toast("Zandex can't send mail yet: your reply is in Drafts.");
    };
    composeSheet_.on_draft = [this](const char* to, const char* subject, const char* body) {
        save_draft(to, subject, body);
        toast("Saved to Drafts.");
    };
    place();
    int list[kMaxMessages];
    open(shown(list) > 0 ? list[0] : -1);
}

void MailApp::place() {
    const ui::Size s = client_size();
    const int x1 = kSide + kList;
    compose_.set_bounds({ 12, 16, kSide - 25, 32 });
    search_.set_bounds({ kSide + 14, 56, kList - 29, 32 });
    reply_.set_bounds({ x1 + 16, s.height - 52, s.width - x1 - 16 - 16 - 78 - 56, 40 });
    send_.set_bounds({ s.width - 16 - 78, s.height - 52, 78, 40 });
    invalidate();
}

int MailApp::count(int folder) const {
    int n = 0;
    for (int i = 0; i < gMessageCount; ++i) {
        if (gMessages[i].folder == folder) ++n;
    }
    return n;
}
int MailApp::unread(int folder) const {
    int n = 0;
    for (int i = 0; i < gMessageCount; ++i) {
        if (gMessages[i].folder == folder && !gMessages[i].seen) ++n;
    }
    return n;
}

// The messages of the folder (Starred: flagged ones anywhere but Trash),
// newest first, filtered.
int MailApp::shown(int* out) const {
    int n = 0;
    for (int i = 0; i < gMessageCount; ++i) {
        const Message& m = gMessages[i];
        const bool in = folder_ == Starred ? m.flagged && m.folder != Trash : m.folder == folder_;
        if (!in || (unreadOnly_ && m.seen)) continue;
        const char* q = search_.text();
        if (q[0] && !contains_ci(m.from, q) && !contains_ci(m.subject, q) && !contains_ci(m.preview, q) && !contains_ci(m.address, q)) continue;
        out[n++] = i;
    }
    for (int a = 1; a < n; ++a) {
        const int v = out[a];
        int j = a;
        while (j > 0 && gMessages[out[j - 1]].when < gMessages[v].when) {
            out[j] = out[j - 1];
            --j;
        }
        out[j] = v;
    }
    return n;
}

void MailApp::open(int index) {
    selected_ = index;
    if (index >= 0) {
        Message& m = gMessages[index];
        load_message(m);
        if (!m.seen) {
            m.seen = true;
            save_state();
        }
        int n = 0;
        while (m.from[n] && m.from[n] != ' ' && n < 40) ++n;
        char first[64];
        copy_n(first, sizeof(first), m.from, static_cast<std::size_t>(n));
        std::snprintf(replyHint_, sizeof(replyHint_), "Reply to %s\xE2\x80\xA6", first);
        reply_.set_placeholder(replyHint_);
    }
    reply_.set_visible(index >= 0);
    send_.set_visible(index >= 0);
    invalidate();
}

void MailApp::select_folder(int folder) {
    folder_ = folder;
    scroll_ = 0;
    int list[kMaxMessages];
    const int n = shown(list);
    open(n ? list[0] : -1);
}

// Files the open message (the file moves to the folder's directory).
void MailApp::move_to(int folder) {
    if (selected_ < 0) return;
    Message& m = gMessages[selected_];
    char from[400], to[400];
    std::snprintf(from, sizeof(from), "%s/%s/%s", gRoot, kFolderDirs[m.folder], m.file);
    std::snprintf(to, sizeof(to), "%s/%s/%s", gRoot, kFolderDirs[folder], m.file);
    if (_syscall_impl(static_cast<std::uint64_t>(std::Syscall::Rename), reinterpret_cast<std::uint64_t>(from),
                      reinterpret_cast<std::uint64_t>(to), 0) == fail) {
        toast("Couldn't move the message.");
        return;
    }
    m.folder = folder;
    save_state();
    char text[64];
    std::snprintf(text, sizeof(text), "Moved to %s.", kFolderDirs[folder]);
    toast(text);
    int list[kMaxMessages];
    const int n = shown(list);
    open(n ? list[0] : -1);
}

void MailApp::toast(const char* text) {
    copy(toast_, sizeof(toast_), text);
    if (toastTimer_) kill_timer(toastTimer_);
    toastTimer_ = set_timer(3500, false);
    invalidate();
}

void MailApp::on_timer(int id) {
    if (id == toastTimer_) {
        toastTimer_ = 0;
        toast_[0] = '\0';
        invalidate();
    }
}

// A draft: a plain .eml in Drafts.
void MailApp::save_draft(const char* to, const char* subject, const char* body) {
    char path[400];
    char name[64];
    const std::uint64_t now = std::getunixtime();
    for (int k = 0; k < 100; ++k) {
        std::snprintf(name, sizeof(name), "draft-%llu-%d.eml", now, k);
        std::snprintf(path, sizeof(path), "%s/Drafts/%s", gRoot, name);
        std::Stat st = {};
        if (std::stat(path, &st) == fail) break;
    }
    static const char* const kDays[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char* const kMonths[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    const std::Time::DateTime d = std::Time::from_unix(now);
    static char text[64 * 1024];
    const int n = std::snprintf(text, sizeof(text),
                                "From: Me <me@localhost>\nTo: %s\nSubject: %s\nDate: %s, %u %s %u %02u:%02u:%02u +0000\n"
                                "Content-Type: text/plain; charset=utf-8\n\n%s\n",
                                to, subject, kDays[std::tz::weekday(static_cast<std::int64_t>(now / 86400))], d.day,
                                d.month >= 1 && d.month <= 12 ? kMonths[d.month - 1] : "Jan", d.year, d.hour, d.minute, d.second, body);
    if (n <= 0 || !write_file(path, text, static_cast<std::size_t>(n))) {
        toast("Couldn't save the draft.");
        return;
    }
    if (gMessageCount < kMaxMessages) {
        Message& m = gMessages[gMessageCount];
        m = Message {};
        copy(m.file, sizeof(m.file), name);
        m.folder = Drafts;
        m.seen = true;
        if (load_message(m)) ++gMessageCount;
    }
    // The open message is read again (load_message shares its buffers).
    if (selected_ >= 0) load_message(gMessages[selected_]);
    invalidate();
}

// An attachment to ~/Downloads.
void MailApp::download(int i) {
    if (selected_ < 0 || i >= gMessages[selected_].attachments) return;
    Message& m = gMessages[selected_];
    load_message(m);
    const PartRef& part = gParts[i];
    static char data[512 * 1024];
    std::size_t n;
    if (part.base64) n = b64_decode(gRaw + part.start, part.end - part.start, data, sizeof(data));
    else if (part.qp) n = qp_decode(gRaw + part.start, part.end - part.start, data, sizeof(data), false);
    else {
        n = part.end - part.start < sizeof(data) ? part.end - part.start : sizeof(data);
        std::memcpy(data, gRaw + part.start, n);
    }
    const char* home = getenv("HOME");
    char path[400];
    std::snprintf(path, sizeof(path), "%s/Downloads", home ? home : "");
    std::mkdir(path, 0755);
    // No folders from the sender in the name.
    char name[96];
    copy(name, sizeof(name), m.attach[i].name);
    for (char* p = name; *p; ++p) {
        if (*p == '/' || *p == '\\') *p = '_';
    }
    std::snprintf(path, sizeof(path), "%s/Downloads/%s", home ? home : "", name);
    if (write_file(path, data, n)) {
        char text[140];
        std::snprintf(text, sizeof(text), "Saved %s to Downloads.", name);
        toast(text);
    } else {
        toast("Couldn't save the file.");
    }
}

void MailApp::more_menu() {
    if (selected_ < 0) return;
    const ui::Theme& t = ui::theme();
    const Message& msg = gMessages[selected_];
    if (!menu_) menu_ = new ui::Menu(this);
    menu_->clear();
    menu_->add("Mark as unread", icon("mail", t.text));
    menu_->add(msg.folder == Spam ? "Not spam" : "Move to Spam", icon("alert", t.text));
    menu_->add("Move to Inbox", icon("inbox", t.text), false, msg.folder != Inbox);
    menu_->on_choose = [this](int choice) {
        if (selected_ < 0) return;
        Message& m = gMessages[selected_];
        if (choice == 0) {
            m.seen = false;
            save_state();
            invalidate();
        } else if (choice == 1) {
            move_to(m.folder == Spam ? Inbox : Spam);
        } else if (choice == 2) {
            move_to(Inbox);
        }
    };
    menu_->open_at({ tool(3).right(), tool(3).bottom() + 4 }, true);
}

// ---- painting ------------------------------------------------------------------------------

void MailApp::paint_side(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    c.fill({ 0, 0, kSide, s.height }, t.panel);
    c.fill({ kSide - 1, 0, 1, s.height }, t.divider);
    struct F { const char* name; const char* icon; int folder; };
    static const F kRows[7] = { { "Inbox", "inbox", Inbox },       { "Starred", "star", Starred },     { "Sent", "send", Sent },
                                { "Drafts", "file-text", Drafts }, { "Archive", "archive", Archive }, { "Spam", "alert", Spam },
                                { "Trash", "trash", Trash } };
    const Color strong = t.color("text/strong", t.text);
    const Color soft = t.color("accent/soft-text", t.accent);
    for (int i = 0; i < 7; ++i) {
        const Rect r = folder_rect(i);
        const bool on = folder_ == kRows[i].folder;
        if (on) c.fill_rounded(r, 8, t.accentSoft);
        if (const ui::Image* im = icon(kRows[i].icon, on ? soft : strong)) c.image(*im, ui::Point { r.x + 8, r.y + 8 });
        c.text({ r.x + 34, r.y, r.width - 70, r.height }, kRows[i].name, on ? semi13() : t.font(), on ? t.text : strong,
               ui::AlignLeft | ui::AlignMiddle);
        int n = 0;
        if (kRows[i].folder == Inbox) n = unread(Inbox);
        else if (kRows[i].folder == Drafts) n = count(Drafts);
        if (n) {
            char num[12];
            std::snprintf(num, sizeof(num), "%d", n);
            c.text({ r.right() - 40, r.y, 32, r.height }, num, t.fontSmall(), on ? soft : t.textDim, ui::AlignRight | ui::AlignMiddle);
        }
    }
    // Accounts: none can be added yet; the mail is the folder's.
    c.text({ 20, 326, kSide - 40, 22 }, "Accounts", t.fontSmallMedium(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    c.text({ 20, 356, kSide - 40, 18 }, "On this computer", t.font(), t.text, ui::AlignLeft | ui::AlignMiddle);
    c.text({ 20, 375, kSide - 40, 16 }, "~/Mail", t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    c.text({ 20, 404, kSide - 40, 18 }, "Add account", t.fontMedium(), t.accent, ui::AlignLeft | ui::AlignMiddle);
}

void MailApp::paint_list(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    const int x0 = kSide;
    c.fill({ x0, 0, kList, s.height }, t.window);
    c.fill({ x0 + kList - 1, 0, 1, s.height }, t.divider);
    static const char* const kTitles[7] = { "Inbox", "Sent", "Drafts", "Archive", "Spam", "Trash", "Starred" };
    c.text({ x0 + 14, 14, 200, 32 }, kTitles[folder_], semi18(), t.text, ui::AlignLeft | ui::AlignMiddle);
    // All / Unread.
    const Rect well = { segment(0).x - 4, 14, segment(1).right() - segment(0).x + 8, 32 };
    c.fill_rounded(well, 8, t.subtle);
    static const char* const kSeg[2] = { "All", "Unread" };
    for (int i = 0; i < 2; ++i) {
        const Rect r = segment(i);
        const bool on = unreadOnly_ == (i == 1);
        if (on) {
            c.fill_rounded(r, 6, t.window);
            c.frame(r, t.border, 1, 6);
        }
        c.text(r, kSeg[i], on ? t.fontMedium() : t.font(), on ? t.text : t.color("text/strong", t.text), ui::AlignCenter | ui::AlignMiddle);
    }
    int list[kMaxMessages];
    const int n = shown(list);
    const int top = 98;
    ui::Canvas rows = c.clipped({ x0, top, kList - 1, s.height - top });
    rows.fill({ x0, top - 1, kList - 1, 1 }, t.divider);
    if (n == 0) {
        const char* empty = search_.text()[0] ? "No mail matches" : folder_ == Inbox ? "No mail here yet" : "Nothing here";
        rows.text({ x0 + 14, top + 16, kList - 28, 20 }, empty, t.font(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        if (folder_ == Inbox && !search_.text()[0]) {
            rows.text({ x0 + 14, top + 38, kList - 28, 18 }, "Mail in ~/Mail/Inbox (.eml files) shows here.", t.fontSmall(), t.textDim,
                       ui::AlignLeft | ui::AlignMiddle);
        }
        return;
    }
    const Color soft = t.color("accent/soft-text", t.accent);
    for (int k = 0; k < n; ++k) {
        const int y = top + k * kRowH - scroll_;
        if (y + kRowH < top || y > s.height) continue;
        const Message& m = gMessages[list[k]];
        const Rect r = { x0, y, kList - 1, kRowH };
        if (list[k] == selected_) rows.fill(r, t.accentSoft);
        else if (k == hoverRow_) rows.fill(r, t.controlHover);
        rows.fill({ x0, y + kRowH - 1, kList - 1, 1 }, t.divider);
        if (!m.seen) rows.fill({ x0 + 14, y + 12, 3, kRowH - 24 }, t.accent);
        char ini[4];
        initials(m.from, ini);
        rows.fill_circle({ x0 + 45, y + 27 }, 15, ui::blend(t.window, t.accent, 30));
        rows.text({ x0 + 30, y + 12, 30, 30 }, ini, t.fontSmallMedium(), soft, ui::AlignCenter | ui::AlignMiddle);
        char when[24];
        when_text(m.when, when, sizeof(when));
        const int ww = mono11().width(when);
        rows.text({ x0 + kList - 15 - ww, y + 12, ww, 20 }, when, mono11(), m.seen ? t.textDim : t.accent, ui::AlignRight | ui::AlignMiddle);
        int nameRight = x0 + kList - 15 - ww - 8;
        if (m.attachments) {
            if (const ui::Image* im = icon("paperclip", t.textDim, 13)) rows.image(*im, ui::Point { nameRight - 13, y + 15 });
            nameRight -= 21;
        }
        rows.text({ x0 + 73, y + 12, nameRight - x0 - 73, 20 }, m.from, m.seen ? t.font() : semi13(), t.text, ui::AlignLeft | ui::AlignMiddle);
        rows.text({ x0 + 73, y + 32, kList - 73 - 15, 20 }, m.subject, m.seen ? t.font() : t.fontMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
        rows.text({ x0 + 73, y + 52, kList - 73 - 15, 20 }, m.preview, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    }
}

// Words to the width; returns where the text ended.
int MailApp::paint_wrapped(ui::Canvas& c, const char* text, int x, int y, int width, int bottom) {
    const ui::Theme& t = ui::theme();
    const ui::Font& f = t.font();
    const int lineH = 22;
    const char* p = text;
    while (*p == '\n') ++p;
    char line[512];
    while (*p && y < bottom) {
        if (*p == '\n') {
            // A paragraph's end: a gap.
            ++p;
            if (*p == '\n') {
                while (*p == '\n') ++p;
                y += 12;
            }
            continue;
        }
        // As many words as fit.
        std::size_t n = 0, lastSpace = 0;
        const char* start = p;
        while (start[n] && start[n] != '\n' && n + 1 < sizeof(line)) {
            line[n] = start[n];
            line[n + 1] = '\0';
            if (start[n] == ' ') lastSpace = n;
            if (f.width(line) > width && n > 0) {
                if (lastSpace) n = lastSpace;
                break;
            }
            ++n;
        }
        line[n] = '\0';
        c.text({ x, y, width, lineH }, line, f, t.text, ui::AlignLeft | ui::AlignMiddle);
        y += lineH;
        p = start + n;
        while (*p == ' ') ++p;
    }
    return y;
}

Rect MailApp::attachment_rect(int i) const {
    const int x1 = kSide + kList;
    return { x1 + 32 + (i % 2) * 312, attachmentsY_ + (i / 2) * 68, 300, 58 };
}

void MailApp::paint_reader(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    const int x1 = kSide + kList;
    const int w = s.width - x1;
    c.fill({ x1, 0, w, s.height }, t.window);
    if (selected_ < 0) {
        c.text({ x1, 0, w, s.height }, "Choose a message to read it", t.font(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
        return;
    }
    const Message& m = gMessages[selected_];
    const Color strong = t.color("text/strong", t.text);
    const Color soft = t.color("accent/soft-text", t.accent);
    // The toolbar: Reply, Forward; archive, flag, trash, more.
    c.fill({ x1, kToolbar - 1, w, 1 }, t.divider);
    if (const ui::Image* im = icon("reply", strong)) c.image(*im, ui::Point { x1 + 28, 17 });
    c.text({ x1 + 50, 0, 60, kToolbar - 1 }, "Reply", t.fontMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
    if (const ui::Image* im = icon("forward", strong)) c.image(*im, ui::Point { x1 + 113, 17 });
    c.text({ x1 + 135, 0, 70, kToolbar - 1 }, "Forward", t.fontMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
    static const char* const kTools[4] = { "archive", "flag", "trash", "more-v" };
    for (int i = 0; i < 4; ++i) {
        const Rect r = tool(i);
        const bool on = i == 1 && m.flagged;
        if (const ui::Image* im = icon(kTools[i], on ? t.accent : strong)) c.image(*im, ui::Point { r.x + 7, r.y + 7 });
    }
    const int bottomBar = s.height - 65;
    ui::Canvas page = c.clipped({ x1, kToolbar, w, bottomBar - kToolbar });
    // The subject; a chip when starred.
    page.text({ x1 + 32, 70, w - 64 - 100, 40 }, m.subject, semi24(), t.text, ui::AlignLeft | ui::AlignMiddle);
    if (m.flagged) {
        const int cw = t.fontSmallMedium().width("Starred") + 34;
        const Rect chip = { s.width - 32 - cw, 78, cw, 24 };
        page.fill_rounded(chip, 6, t.accentSoft);
        if (const ui::Image* im = icon("star", soft, 13)) page.image(*im, ui::Point { chip.x + 9, chip.y + 6 });
        page.text({ chip.x + 26, chip.y, cw - 30, 24 }, "Starred", t.fontSmallMedium(), soft, ui::AlignLeft | ui::AlignMiddle);
    }
    // From, to, when.
    char ini[4];
    initials(m.from, ini);
    page.fill_circle({ x1 + 50, 141 }, 18, ui::blend(t.window, t.accent, 30));
    page.text({ x1 + 32, 123, 36, 36 }, ini, t.fontMedium(), soft, ui::AlignCenter | ui::AlignMiddle);
    const int nw = semi13().width(m.from);
    page.text({ x1 + 84, 124, nw + 2, 20 }, m.from, semi13(), t.text, ui::AlignLeft | ui::AlignMiddle);
    page.text({ x1 + 84 + nw + 7, 124, w - 300, 20 }, m.address, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    char to[64];
    if (m.toCount <= 1) copy(to, sizeof(to), "To you");
    else std::snprintf(to, sizeof(to), "To you and %d other%s", m.toCount - 1, m.toCount == 2 ? "" : "s");
    page.text({ x1 + 84, 144, w - 200, 18 }, to, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    if (m.when) {
        static const char* const kDays[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        static const char* const kMonths[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
        const std::int64_t local = std::tz::local(m.when);
        const std::Time::DateTime d = std::Time::from_unix(static_cast<std::uint64_t>(local));
        char clock[16], date[48];
        std::tz::clock_text(clock, sizeof(clock), local, false);
        std::snprintf(date, sizeof(date), "%s %u %s %s", kDays[std::tz::weekday(local / 86400)], d.day,
                      d.month >= 1 && d.month <= 12 ? kMonths[d.month - 1] : "", clock);
        page.text({ s.width - 32 - 200, 132, 200, 20 }, date, mono11(), t.textDim, ui::AlignRight | ui::AlignMiddle);
    }
    // The text and the files.
    const int y = paint_wrapped(page, gBody, x1 + 32, 180, w - 64, bottomBar - 70);
    attachmentsY_ = y + 18;
    const Color orange = t.color("app/orange", t.accent);
    for (int i = 0; i < m.attachments; ++i) {
        const Rect r = attachment_rect(i);
        if (r.bottom() > bottomBar) break;
        page.fill_rounded(r, 8, t.window);
        page.frame(r, t.border, 1, 8);
        page.fill_rounded({ r.x + 12, r.y + 12, 34, 34 }, 8, ui::blend(t.window, orange, 30));
        if (const ui::Image* im = icon("file-text", orange)) page.image(*im, ui::Point { r.x + 21, r.y + 21 });
        page.text({ r.x + 60, r.y + 11, r.width - 100, 20 }, m.attach[i].name, t.font(), t.text, ui::AlignLeft | ui::AlignMiddle);
        char size[24];
        size_text(m.attach[i].size, size, sizeof(size));
        page.text({ r.x + 60, r.y + 31, 120, 16 }, size, mono11(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        if (const ui::Image* im = icon("download", strong)) page.image(*im, ui::Point { r.right() - 30, r.y + 21 });
    }
    // The reply bar (no files can be attached to a reply yet).
    c.fill({ x1, bottomBar, w, 1 }, t.divider);
    if (const ui::Image* im = icon("paperclip", t.textDisabled, 18)) c.image(*im, ui::Point { s.width - 16 - 78 - 38, s.height - 41 });
}

void MailApp::on_paint(ui::Canvas& c, const Rect& dirty) {
    (void)dirty;
    paint_side(c);
    paint_list(c);
    paint_reader(c);
    if (toast_[0]) {
        const ui::Theme& t = ui::theme();
        const int x1 = kSide + kList;
        const int w = t.font().width(toast_) + 32;
        const Rect r = { x1 + (client_size().width - x1 - w) / 2, client_size().height - 65 - 52, w, 36 };
        // The text's colour as the fill: dark in light, light in dark.
        c.fill_rounded(r, 8, t.text);
        c.text(r, toast_, t.font(), t.window, ui::AlignCenter | ui::AlignMiddle);
    }
}

// ---- input ----------------------------------------------------------------------------------

void MailApp::on_mouse_down(const ui::MouseEvent& m) {
    if (m.button != ui::MouseLeft) return;
    if (m.x < kSide) {
        static const int kFolderOf[7] = { Inbox, Starred, Sent, Drafts, Archive, Spam, Trash };
        for (int i = 0; i < 7; ++i) {
            if (folder_rect(i).contains(m.x, m.y)) {
                select_folder(kFolderOf[i]);
                return;
            }
        }
        if (m.y >= 396 && m.y < 430 && m.x < 120) {
            notice_.show("Mail accounts aren't available yet",
                         "Zandex can't connect to a mail server (IMAP and SMTP) yet. Mail in ~/Mail is read and filed here.", "OK");
        }
        return;
    }
    if (m.x < kSide + kList) {
        for (int i = 0; i < 2; ++i) {
            if (segment(i).contains(m.x, m.y)) {
                unreadOnly_ = i == 1;
                scroll_ = 0;
                invalidate();
                return;
            }
        }
        if (m.y < 98) return;
        int list[kMaxMessages];
        const int n = shown(list);
        const int k = (m.y - 98 + scroll_) / kRowH;
        if (k >= 0 && k < n) open(list[k]);
        return;
    }
    if (selected_ < 0) return;
    const int x1 = kSide + kList;
    Message& msg = gMessages[selected_];
    if (m.y < kToolbar) {
        if (m.x >= x1 + 20 && m.x < x1 + 100) {
            reply_.focus();
            return;
        }
        if (m.x >= x1 + 105 && m.x < x1 + 200) {
            char subject[200];
            static char body[40 * 1024];
            std::snprintf(subject, sizeof(subject), "%s%s", starts_ci(msg.subject, "Fwd:") ? "" : "Fwd: ", msg.subject);
            std::snprintf(body, sizeof(body), "\n\n---------- Forwarded message ----------\nFrom: %s <%s>\nSubject: %s\n\n%s", msg.from,
                          msg.address, msg.subject, gBody);
            composeSheet_.show("", subject, body);
            return;
        }
        for (int i = 0; i < 4; ++i) {
            if (!tool(i).contains(m.x, m.y)) continue;
            if (i == 0) {
                move_to(Archive);
            } else if (i == 1) {
                msg.flagged = !msg.flagged;
                save_state();
                invalidate();
            } else if (i == 2) {
                if (msg.folder == Trash) {
                    // In the Trash already: gone for good.
                    char path[400];
                    std::snprintf(path, sizeof(path), "%s/Trash/%s", gRoot, msg.file);
                    std::unlink(path);
                    for (int k = selected_; k + 1 < gMessageCount; ++k) gMessages[k] = gMessages[k + 1];
                    --gMessageCount;
                    selected_ = -1;
                    save_state();
                    toast("Deleted for good.");
                    int list[kMaxMessages];
                    const int n = shown(list);
                    open(n ? list[0] : -1);
                } else {
                    move_to(Trash);
                }
            } else {
                more_menu();
            }
            return;
        }
        return;
    }
    for (int i = 0; i < msg.attachments; ++i) {
        if (attachment_rect(i).contains(m.x, m.y)) {
            download(i);
            return;
        }
    }
}

void MailApp::on_mouse_move(const ui::MouseEvent& m) {
    int h = -1;
    if (m.x >= kSide && m.x < kSide + kList && m.y >= 98) {
        int list[kMaxMessages];
        const int n = shown(list);
        const int k = (m.y - 98 + scroll_) / kRowH;
        if (k < n) h = k;
    }
    if (h != hoverRow_) {
        hoverRow_ = h;
        invalidate();
    }
}

void MailApp::on_wheel(const ui::MouseEvent& m, int delta) {
    if (m.x < kSide || m.x >= kSide + kList) return;
    int list[kMaxMessages];
    const int n = shown(list);
    const int max = n * kRowH - (client_size().height - 98);
    scroll_ -= delta * 60;
    if (scroll_ > max) scroll_ = max;
    if (scroll_ < 0) scroll_ = 0;
    invalidate();
}

bool MailApp::on_key_down(const ui::KeyEvent& key) {
    if (key.ctrl() && key.key == std::KeyN) {
        compose_.click();
        return true;
    }
    if (key.ctrl() && key.key == std::KeyF) {
        search_.focus();
        return true;
    }
    // Up and down through the list when no field has the keys.
    if ((key.key == std::KeyUp || key.key == std::KeyDown) && !search_.focused() && !reply_.focused()) {
        int list[kMaxMessages];
        const int n = shown(list);
        int at = -1;
        for (int k = 0; k < n; ++k) {
            if (list[k] == selected_) at = k;
        }
        at += key.key == std::KeyDown ? 1 : -1;
        if (at >= 0 && at < n) open(list[at]);
        return true;
    }
    if (key.key == std::KeyDelete && !search_.focused() && !reply_.focused() && selected_ >= 0) {
        move_to(Trash);
        return true;
    }
    return false;
}

int main(int, char**) {
    return ui::run<MailApp>({ .width = 1238, .height = 766, .title = "Mail" });
}
