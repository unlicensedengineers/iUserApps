// Music (Figma Apps 05 "Music · Library"): the music in ~/Music (WAV files:
// title, artist and album from their INFO tags, else from the folders
// Artist/Album/NN Title.wav), as albums, songs and artists, with recently
// played, liked songs and playlists (the account's settings music.*), and a
// player bar that streams through audio-manager.
#include <cstdint.hpp>
#include <cstring.hpp>
#include <fcntl.h>
#include <instantos/audio.h>
#include <instantos/paths.h>
#include <instantos/settings.h>
#include <stdlib.h>
#include <syscall.hpp>
#include <ui/app.hpp>
#include <ui/menu.hpp>
#include <ui/ui.hpp>

namespace {

constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);
constexpr int kMaxTracks = 512;
constexpr int kMaxAlbums = 128;
constexpr int kSidebar = 221;
constexpr int kPlayer = 72;

using ui::Color;
using ui::Rect;

void copy(char* out, std::size_t size, const char* text) {
    std::size_t i = 0;
    for (; text && text[i] && i + 1 < size; ++i) out[i] = text[i];
    if (size) out[i] = '\0';
}
void append(char* out, std::size_t size, const char* text) {
    std::size_t n = std::strlen(out);
    for (std::size_t i = 0; text && text[i] && n + 1 < size; ++i) out[n++] = text[i];
    out[n] = '\0';
}
void append_u64(char* out, std::size_t size, std::uint64_t v) {
    char d[24];
    int n = 0;
    do {
        d[n++] = static_cast<char>('0' + v % 10);
        v /= 10;
    } while (v);
    char t[24];
    for (int i = 0; i < n; ++i) t[i] = d[n - 1 - i];
    t[n] = '\0';
    append(out, size, t);
}
char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
bool contains_ci(const char* hay, const char* needle) {
    if (!needle[0]) return true;
    for (std::size_t i = 0; hay[i]; ++i) {
        std::size_t j = 0;
        while (needle[j] && lower(hay[i + j]) == lower(needle[j])) ++j;
        if (!needle[j]) return true;
    }
    return false;
}
int compare_ci(const char* a, const char* b) {
    for (;; ++a, ++b) {
        const char x = lower(*a), y = lower(*b);
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
}
// "m:ss".
void duration_text(char* out, std::size_t size, int seconds) {
    out[0] = '\0';
    append_u64(out, size, static_cast<std::uint64_t>(seconds / 60));
    append(out, size, ":");
    if (seconds % 60 < 10) append(out, size, "0");
    append_u64(out, size, static_cast<std::uint64_t>(seconds % 60));
}
std::uint32_t hash_of(const char* text) {
    std::uint32_t h = 2166136261u;
    for (; *text; ++text) h = (h ^ static_cast<unsigned char>(*text)) * 16777619u;
    return h;
}

const ui::Image* icon(const char* name, Color color, int size = 16) {
    struct Cached {
        char name[32];
        std::uint32_t color;
        int size;
        std::uint32_t generation;
        ui::Image image;
    };
    static Cached cache[64];
    static int next = 0;
    const std::uint32_t key = static_cast<std::uint32_t>(color.r) << 16 | static_cast<std::uint32_t>(color.g) << 8 | color.b;
    for (Cached& c : cache) {
        if (c.size == size && c.color == key && c.generation == ui::theme_generation() && std::strcmp(c.name, name) == 0) {
            return c.image.valid() ? &c.image : nullptr;
        }
    }
    Cached& c = cache[next];
    next = (next + 1) % 64;
    copy(c.name, sizeof(c.name), name);
    c.color = key;
    c.size = size;
    c.generation = ui::theme_generation();
    char path[96] = INSTANTOS_ICONS_DIR;
    append(path, sizeof(path), name);
    append(path, sizeof(path), ".svg");
    c.image.reset();
    if (c.image.load_svg(path, size, size)) c.image.tint(color);
    return c.image.valid() ? &c.image : nullptr;
}

const ui::Font& font_em(const char* file, float size, ui::Font& f, bool& tried, const ui::Font& fallback) {
    if (!tried) {
        tried = true;
        char path[128] = INSTANTOS_FONTS_DIR;
        append(path, sizeof(path), file);
        f.load_em(path, size);
    }
    return f.valid() ? f : fallback;
}
const ui::Font& semi13() {
    static ui::Font f;
    static bool t = false;
    return font_em("Inter-SemiBold.ttf", 13, f, t, ui::theme().fontMedium());
}
const ui::Font& semi24() {
    static ui::Font f;
    static bool t = false;
    return font_em("Inter-SemiBold.ttf", 24, f, t, ui::theme().fontHeading());
}
const ui::Font& mono11() {
    static ui::Font f;
    static bool t = false;
    return font_em("JetBrainsMono-Regular.ttf", 11, f, t, ui::theme().fontMono());
}

// The account's settings key "user.NAME.KEY" (HOME's last part).
void user_key(char* out, std::size_t size, const char* key) {
    out[0] = '\0';
    const char* home = getenv("HOME");
    if (home && std::strncmp(home, "/Users/", 7) == 0) {
        append(out, size, "user.");
        append(out, size, home + 7);
        append(out, size, ".");
    }
    append(out, size, key);
}

// ---- the library ------------------------------------------------------------

struct Track {
    char path[256];
    char title[96];
    char artist[64];
    char album[96];
    std::uint32_t rate;
    std::uint32_t channels;
    std::uint32_t format;      // IA_FORMAT_S16 or IA_FORMAT_F32
    std::uint32_t frameBytes;
    std::uint64_t dataOffset;
    std::uint64_t dataBytes;
    std::uint64_t added;       // the file's time (Recently added)
    int seconds;
    int album_index;
};

struct Album {
    char name[96];
    char artist[64];
    std::uint64_t added;
    int tracks[64];
    int count;
};

Track gTracks[kMaxTracks];
int gTrackCount = 0;
Album gAlbums[kMaxAlbums];
int gAlbumCount = 0;

std::uint16_t le16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | p[1] << 8); }
std::uint32_t le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 | static_cast<std::uint32_t>(p[2]) << 16 |
           static_cast<std::uint32_t>(p[3]) << 24;
}

// A WAV file's format, where its samples are and its INFO tags.
bool read_wav(const char* path, Track& t) {
    const std::FileHandle f = std::open(path, O_RDONLY);
    if (f == fail) return false;
    static std::uint8_t head[65536];
    const std::uint64_t n = std::read(f, head, sizeof(head));
    std::close(f);
    if (n == fail || n < 44 || std::memcmp(head, "RIFF", 4) != 0 || std::memcmp(head + 8, "WAVE", 4) != 0) return false;
    bool haveFmt = false;
    std::uint64_t at = 12;
    while (at + 8 <= n) {
        const std::uint8_t* chunk = head + at;
        const std::uint32_t size = le32(chunk + 4);
        if (std::memcmp(chunk, "fmt ", 4) == 0 && at + 8 + 16 <= n) {
            const std::uint16_t tag = le16(chunk + 8);
            t.channels = le16(chunk + 10);
            t.rate = le32(chunk + 12);
            const std::uint16_t bits = le16(chunk + 22);
            if ((tag == 1 || tag == 0xFFFE) && bits == 16) t.format = IA_FORMAT_S16;
            else if ((tag == 3 || tag == 0xFFFE) && bits == 32) t.format = IA_FORMAT_F32;
            else return false;
            t.frameBytes = t.channels * (bits / 8);
            haveFmt = t.channels >= 1 && t.channels <= 2 && t.rate >= 8000 && t.rate <= 192000;
        } else if (std::memcmp(chunk, "LIST", 4) == 0 && at + 12 <= n && std::memcmp(chunk + 8, "INFO", 4) == 0) {
            std::uint64_t i = at + 12;
            const std::uint64_t end = at + 8 + size < n ? at + 8 + size : n;
            while (i + 8 <= end) {
                const std::uint32_t s = le32(head + i + 4);
                char value[96] = {};
                for (std::uint32_t k = 0; k < s && k + 1 < sizeof(value) && i + 8 + k < end; ++k) value[k] = static_cast<char>(head[i + 8 + k]);
                if (std::memcmp(head + i, "INAM", 4) == 0 && value[0]) copy(t.title, sizeof(t.title), value);
                if (std::memcmp(head + i, "IART", 4) == 0 && value[0]) copy(t.artist, sizeof(t.artist), value);
                if (std::memcmp(head + i, "IPRD", 4) == 0 && value[0]) copy(t.album, sizeof(t.album), value);
                i += 8 + s + (s & 1);
            }
        } else if (std::memcmp(chunk, "data", 4) == 0) {
            if (!haveFmt) return false;
            t.dataOffset = at + 8;
            t.dataBytes = size;
            std::Stat st = {};
            if (std::stat(path, &st) != fail && t.dataOffset + t.dataBytes > st.st_size) t.dataBytes = st.st_size - t.dataOffset;
            t.seconds = static_cast<int>(t.dataBytes / t.frameBytes / t.rate);
            return true;
        }
        at += 8 + size + (size & 1);
    }
    return false;
}

void scan(const char* dir, int depth, const char* parent, const char* grand) {
    if (depth > 3) return;
    std::DirEntry found[96];
    const std::uint64_t n = std::readdir(dir, found, 96);
    for (std::uint64_t i = 0; n != fail && i < n && i < 96 && gTrackCount < kMaxTracks; ++i) {
        const std::DirEntry& e = found[i];
        if (e.name[0] == '.') continue;
        char path[256];
        copy(path, sizeof(path), dir);
        append(path, sizeof(path), "/");
        append(path, sizeof(path), e.name);
        if (e.type == std::FileType::Directory) {
            scan(path, depth + 1, e.name, parent);
            continue;
        }
        const std::size_t len = std::strlen(e.name);
        if (len < 5 || compare_ci(e.name + len - 4, ".wav") != 0) continue;
        Track& t = gTracks[gTrackCount];
        t = {};
        copy(t.path, sizeof(t.path), path);
        if (!read_wav(path, t)) continue;
        if (!t.title[0]) {
            // "03 Night Drive.wav" -> "Night Drive".
            char name[96];
            copy(name, sizeof(name), e.name);
            name[std::strlen(name) - 4] = '\0';
            const char* p = name;
            while (*p >= '0' && *p <= '9') ++p;
            while (*p == ' ' || *p == '-' || *p == '.' || *p == '_') ++p;
            copy(t.title, sizeof(t.title), *p ? p : name);
        }
        if (!t.album[0]) copy(t.album, sizeof(t.album), depth >= 1 ? parent : "Singles");
        if (!t.artist[0]) copy(t.artist, sizeof(t.artist), depth >= 2 ? grand : "Unknown artist");
        std::Stat st = {};
        if (std::stat(path, &st) != fail) t.added = st.st_mtime;
        ++gTrackCount;
    }
}

void load_library() {
    gTrackCount = 0;
    gAlbumCount = 0;
    const char* home = getenv("HOME");
    if (!home) return;
    char music[256];
    copy(music, sizeof(music), home);
    append(music, sizeof(music), "/Music");
    scan(music, 0, "", "");
    // Albums: the tracks by album and artist, in path order.
    for (int i = 0; i < gTrackCount; ++i) {
        Track& t = gTracks[i];
        int a = -1;
        for (int k = 0; k < gAlbumCount; ++k) {
            if (std::strcmp(gAlbums[k].name, t.album) == 0 && std::strcmp(gAlbums[k].artist, t.artist) == 0) a = k;
        }
        if (a < 0 && gAlbumCount < kMaxAlbums) {
            a = gAlbumCount++;
            gAlbums[a] = {};
            copy(gAlbums[a].name, sizeof(gAlbums[a].name), t.album);
            copy(gAlbums[a].artist, sizeof(gAlbums[a].artist), t.artist);
        }
        if (a < 0) continue;
        t.album_index = a;
        Album& al = gAlbums[a];
        if (al.count < 64) al.tracks[al.count++] = i;
        if (t.added > al.added) al.added = t.added;
    }
    // Each album's tracks by path (track numbers lead the names).
    for (int a = 0; a < gAlbumCount; ++a) {
        Album& al = gAlbums[a];
        for (int i = 1; i < al.count; ++i) {
            const int v = al.tracks[i];
            int j = i;
            while (j > 0 && std::strcmp(gTracks[al.tracks[j - 1]].path, gTracks[v].path) > 0) {
                al.tracks[j] = al.tracks[j - 1];
                --j;
            }
            al.tracks[j] = v;
        }
    }
}

// The settings lists (music.liked.N, music.recent.N, music.playlist.NAME.N).
int read_list(const char* key, char out[][256], int max) {
    char prefix[128] = {};
    user_key(prefix, sizeof(prefix), key);
    append(prefix, sizeof(prefix), ".");
    static char lines[16384];
    const int n = is_list(prefix, lines, sizeof(lines));
    int count = 0;
    for (const char* line = lines; n > 0 && *line && count < max;) {
        const char* end = line;
        while (*end && *end != '\n') ++end;
        const char* eq = line;
        while (eq < end && *eq != '=') ++eq;
        if (eq < end) {
            std::size_t m = static_cast<std::size_t>(end - eq - 1);
            if (m >= 256) m = 255;
            std::memcpy(out[count], eq + 1, m);
            out[count][m] = '\0';
            ++count;
        }
        line = *end ? end + 1 : end;
    }
    return count;
}
void write_list(const char* key, char items[][256], int count) {
    char prefix[128] = {};
    user_key(prefix, sizeof(prefix), key);
    char dotted[136];
    copy(dotted, sizeof(dotted), prefix);
    append(dotted, sizeof(dotted), ".");
    is_delete_prefix(dotted);
    for (int i = count - 1; i >= 0; --i) is_push(prefix, items[i], 200);
}
int track_by_path(const char* path) {
    for (int i = 0; i < gTrackCount; ++i) {
        if (std::strcmp(gTracks[i].path, path) == 0) return i;
    }
    return -1;
}

// An album's cover, made from its name (Figma's: a soft field, a disc and a
// band in the palette's colours).
void draw_cover(ui::Canvas& c, const Rect& r, const char* name, int radius) {
    static const std::uint32_t kSoft[] = { 0xe3eafc, 0xe3f5ec, 0xfbf3dc, 0xeeedfd, 0xfdeee6 };
    static const std::uint32_t kInk[] = { 0x2f6fc0, 0x2f8a52, 0xb0621c, 0x6a55c9, 0xc0473d, 0x13848a, 0x8a7612 };
    const std::uint32_t h = hash_of(name);
    const Color soft = ui::rgb(kSoft[h % 5]);
    const Color disc = ui::rgb(kInk[(h >> 3) % 7]);
    const Color band = ui::rgb(kInk[(h >> 7) % 7]);
    c.fill_rounded(r, radius, soft);
    ui::Canvas clip = c.clipped(r);
    const int d = r.width * 110 / 156;
    const int cx = r.x + static_cast<int>((h >> 11) % static_cast<std::uint32_t>(r.width - d / 2)) + d / 4;
    const int cy = r.y + static_cast<int>((h >> 17) % static_cast<std::uint32_t>(r.height - d / 2)) + d / 4;
    const int by = r.y + static_cast<int>((h >> 23) % static_cast<std::uint32_t>(r.height - r.height / 8));
    if ((h >> 29) & 1) {
        clip.fill({ r.x, by, r.width, r.height * 18 / 156 }, band);
        clip.fill_circle({ cx, cy }, d / 2, disc);
    } else {
        clip.fill_circle({ cx, cy }, d / 2, disc);
        clip.fill({ r.x, by, r.width, r.height * 18 / 156 }, band);
    }
    // Round the corners again (the shapes reach them).
    for (int dy = 0; dy < radius; ++dy) {
        for (int dx = 0; dx < radius; ++dx) {
            const int xs[2] = { r.x + dx, r.right() - 1 - dx };
            const int ys[2] = { r.y + dy, r.bottom() - 1 - dy };
            for (int x : xs) {
                for (int y : ys) {
                    if (!ui::in_rounded_rect(r, radius, x, y)) c.fill({ x, y, 1, 1 }, ui::theme().window);
                }
            }
        }
    }
}

// ---- the player ---------------------------------------------------------------

struct Player {
    int queue[kMaxTracks];
    int queueCount = 0;
    int at = -1;               // in the queue
    bool playing = false;
    bool shuffle = false;
    bool repeat = false;
    ia_stream stream = {};
    bool open = false;
    std::FileHandle file = fail;
    std::uint64_t sent = 0;       // bytes of the track's data written
    std::uint64_t startFrame = 0; // where the stream's position 0 is in the track
    std::uint64_t lastPlayed = 0; // the end check: the position last seen and since when
    std::uint64_t since = 0;
    int volume = 80;
    int current() const { return at >= 0 && at < queueCount ? queue[at] : -1; }
};
Player gPlayer;

void stop_stream() {
    if (gPlayer.open) {
        ia_close(&gPlayer.stream);
        gPlayer.open = false;
    }
    if (gPlayer.file != fail) {
        std::close(gPlayer.file);
        gPlayer.file = fail;
    }
}

bool start_track(int index, std::uint64_t fromFrame = 0) {
    stop_stream();
    if (index < 0) return false;
    const Track& t = gTracks[index];
    gPlayer.file = std::open(t.path, O_RDONLY);
    if (gPlayer.file == fail) return false;
    if (ia_open(&gPlayer.stream, t.rate, t.channels, t.format, 0) != IA_OK) {
        std::close(gPlayer.file);
        gPlayer.file = fail;
        return false;
    }
    gPlayer.open = true;
    ia_set_volume(&gPlayer.stream, static_cast<float>(gPlayer.volume) / 100.0f, 0);
    gPlayer.sent = fromFrame * t.frameBytes;
    gPlayer.startFrame = fromFrame;
    gPlayer.lastPlayed = 0;
    gPlayer.since = std::gettime();
    std::seek(gPlayer.file, static_cast<std::int64_t>(t.dataOffset + gPlayer.sent), 0);
    // Recently played remembers it.
    char key[96] = {};
    user_key(key, sizeof(key), "music.recent");
    is_push(key, t.path, 50);
    return true;
}

// Writes what the stream has room for; false at the track's end.
bool feed() {
    const int index = gPlayer.current();
    if (!gPlayer.open || index < 0) return false;
    const Track& t = gTracks[index];
    std::uint32_t room = ia_writable(&gPlayer.stream);
    static std::uint8_t buffer[65536];
    while (room > 0 && gPlayer.sent < t.dataBytes) {
        std::uint64_t want = static_cast<std::uint64_t>(room) * t.frameBytes;
        if (want > sizeof(buffer)) want = sizeof(buffer) / t.frameBytes * t.frameBytes;
        if (want > t.dataBytes - gPlayer.sent) want = t.dataBytes - gPlayer.sent;
        const std::uint64_t got = std::read(gPlayer.file, buffer, want);
        if (got == fail || got == 0) return false;
        const std::uint32_t frames = static_cast<std::uint32_t>(got / t.frameBytes);
        if (ia_write(&gPlayer.stream, buffer, frames, 0) < 0) return false;
        gPlayer.sent += static_cast<std::uint64_t>(frames) * t.frameBytes;
        room -= frames < room ? frames : room;
    }
    // Done once everything is written and the mixer has taken it: within a
    // quarter second of the end, or when the position stops moving (the
    // mixer may leave the ring's last part until more comes).
    if (gPlayer.sent >= t.dataBytes) {
        const std::uint64_t played = ia_position(&gPlayer.stream) + gPlayer.startFrame;
        const std::uint64_t total = t.dataBytes / t.frameBytes;
        if (played + t.rate / 4 >= total) return false;
        const std::uint64_t now = std::gettime();
        if (played != gPlayer.lastPlayed) {
            gPlayer.lastPlayed = played;
            gPlayer.since = now;
        } else if (now - gPlayer.since > 1500) {
            return false;
        }
    }
    return true;
}

int position_seconds() {
    const int index = gPlayer.current();
    if (!gPlayer.open || index < 0) return 0;
    const Track& t = gTracks[index];
    return static_cast<int>((ia_position(&gPlayer.stream) + gPlayer.startFrame) / t.rate);
}

// The sidebar's pages (Figma Apps 05).
struct NavItem {
    const char* id;
    const char* title;
    const char* icon;
};
constexpr NavItem kNav[] = {
    { "recent", "Recently played", "clock" },
    { "songs", "Songs", "music" },
    { "albums", "Albums", "grid" },
    { "artists", "Artists", "user" },
    { "liked", "Liked", "heart" },
};

}  // namespace

class MusicApp : public ui::Window {
public:
    MusicApp() : search_(this), view_(this), sort_(this), volume_(this), seek_(this) {}

    void open_page(const char* page) {
        copy(page_, sizeof(page_), page);
        build();
    }
    void play_list(const int* tracks, int count, int start) {
        gPlayer.queueCount = 0;
        for (int i = 0; i < count && gPlayer.queueCount < kMaxTracks; ++i) gPlayer.queue[gPlayer.queueCount++] = tracks[i];
        gPlayer.at = start;
        if (gPlayer.shuffle) shuffle_rest();
        gPlayer.playing = start_track(gPlayer.current());
        if (!gPlayer.playing) error_ = "The sound output isn't available";
        playerChanged();
    }
    void toggle_play() {
        if (gPlayer.current() < 0) {
            if (gTrackCount) {
                int all[kMaxTracks];
                for (int i = 0; i < gTrackCount; ++i) all[i] = i;
                play_list(all, gTrackCount, 0);
            }
            return;
        }
        if (!gPlayer.open) {
            gPlayer.playing = start_track(gPlayer.current());
        } else {
            gPlayer.playing = !gPlayer.playing;
            ia_pause(&gPlayer.stream, gPlayer.playing ? 0 : 1);
        }
        playerChanged();
    }
    void step(int by) {
        if (gPlayer.queueCount == 0) return;
        if (by < 0 && position_seconds() > 3) {
            gPlayer.playing = start_track(gPlayer.current());
        } else {
            int next = gPlayer.at + by;
            if (next >= gPlayer.queueCount) {
                if (!gPlayer.repeat) {
                    stop_stream();
                    gPlayer.playing = false;
                    gPlayer.at = 0;
                    seek_.set_value(0);
                    playerChanged();
                    return;
                }
                next = 0;
            }
            if (next < 0) next = 0;
            gPlayer.at = next;
            gPlayer.playing = start_track(gPlayer.current());
        }
        playerChanged();
    }
    void shuffle_rest() {
        // Fisher-Yates over what comes after the current one.
        std::uint32_t seed = static_cast<std::uint32_t>(std::gettime());
        for (int i = gPlayer.queueCount - 1; i > gPlayer.at + 1; --i) {
            seed = seed * 1103515245u + 12345u;
            const int j = gPlayer.at + 1 + static_cast<int>(seed % static_cast<std::uint32_t>(i - gPlayer.at));
            const int tmp = gPlayer.queue[i];
            gPlayer.queue[i] = gPlayer.queue[j];
            gPlayer.queue[j] = tmp;
        }
    }
    bool liked(int track) {
        static char items[200][256];
        const int n = read_list("music.liked", items, 200);
        for (int i = 0; i < n; ++i) {
            if (std::strcmp(items[i], gTracks[track].path) == 0) return true;
        }
        return false;
    }
    void set_liked(int track, bool on) {
        static char items[200][256];
        int n = read_list("music.liked", items, 199);
        int kept = 0;
        for (int i = 0; i < n; ++i) {
            if (std::strcmp(items[i], gTracks[track].path) != 0) {
                if (kept != i) copy(items[kept], 256, items[i]);
                ++kept;
            }
        }
        if (on) {
            for (int i = kept; i > 0; --i) copy(items[i], 256, items[i - 1]);
            copy(items[0], 256, gTracks[track].path);
            ++kept;
        }
        write_list("music.liked", items, kept);
        playerChanged();
        if (std::strcmp(page_, "liked") == 0) build();
    }
    void add_to_playlist(int track, const char* name) {
        char key[96] = "music.playlist.";
        append(key, sizeof(key), name);
        static char items[200][256];
        int n = read_list(key, items, 199);
        copy(items[n++], 256, gTracks[track].path);
        write_list(key, items, n);
    }
    const char* page() const { return page_; }
    int playlist_count() const { return playlistCount_; }
    const char* playlist(int i) const { return playlists_[i]; }
    void track_menu(int track, ui::Point at);
    void reload_playlists() { load_playlists(); }
    const char* error_ = nullptr;

protected:
    void on_create() override;
    void on_size(ui::Size) override {
        layout();
        build();
    }
    void on_paint(ui::Canvas& canvas, const Rect& dirty) override { canvas.fill(dirty, ui::theme().window); }
    void on_timer(int id) override;
    bool on_key_down(const ui::KeyEvent& key) override;

private:
    void layout();
    void build();
    void playerChanged();
    void load_playlists();
    template <class T> T* own(T* c) {
        if (ownedCount_ < 64) owned_[ownedCount_++] = c;
        return c;
    }
    void clear() {
        for (int i = ownedCount_ - 1; i >= 0; --i) delete owned_[i];
        ownedCount_ = 0;
    }

    ui::TextBox search_;
    ui::ScrollView view_;
    ui::Select sort_;
    ui::Slider volume_;
    ui::Slider seek_;
    ui::Control* nav_ = nullptr;
    ui::Control* player_ = nullptr;
    ui::Menu* menu_ = nullptr;
    ui::Control* owned_[64] = {};
    int ownedCount_ = 0;
    char page_[128] = "albums";
    int timer_ = 0;
    int sortMode_ = 0;   // 0 recently added, 1 name, 2 artist
    char playlists_[16][64] = {};
    int playlistCount_ = 0;
    bool seeking_ = false;
};

namespace {

class SideNav : public ui::Control {
public:
    SideNav(ui::Window* w, MusicApp* app) : ui::Control(w), app_(app) {}

protected:
    int count() const { return 5 + 1 + app_->playlist_count() + 1; }
    // Rows: the five pages (34 tall, 36 apart from 60), "Playlists", the
    // playlists (32 tall, 34 apart), "New playlist".
    Rect row(int i) const {
        if (i < 5) return { 12, 60 + i * 36, 195, 34 };
        if (i == 5) return { 12, 60 + 5 * 36, 195, 36 };
        return { 12, 60 + 5 * 36 + 38 + (i - 6) * 34, 195, 32 };
    }
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        c.fill({ 0, 0, bounds().width, bounds().height }, t.panel);
        c.fill({ bounds().width - 1, 0, 1, bounds().height }, t.divider);
        const Color strong = t.color("text/strong", t.text);
        for (int i = 0; i < count(); ++i) {
            const Rect r = row(i);
            if (i == 5) {
                c.text({ r.x + 8, r.y + 14, 180, 16 }, "Playlists", t.fontLabel(), t.textDim);
                continue;
            }
            const bool isNew = i == count() - 1;
            char id[96] = {};
            const char* title = "";
            const char* iconName = "list";
            if (i < 5) {
                copy(id, sizeof(id), kNav[i].id);
                title = kNav[i].title;
                iconName = kNav[i].icon;
            } else if (!isNew) {
                copy(id, sizeof(id), "playlist:");
                append(id, sizeof(id), app_->playlist(i - 6));
                title = app_->playlist(i - 6);
            } else {
                title = "New playlist";
                iconName = "plus";
            }
            const bool on = !isNew && std::strcmp(app_->page(), id) == 0;
            if (on) c.fill_rounded(r, 8, t.accentSoft);
            else if (i == hot_) c.fill_rounded(r, 8, t.controlHover);
            const Color ink = on ? t.color("accent/soft-text", t.accent) : i >= 6 ? t.textDim : strong;
            if (const ui::Image* im = icon(iconName, ink)) c.image(*im, ui::Point { r.x + 8, r.y + (r.height - 16) / 2 });
            c.text({ r.x + 34, r.y, r.width - 40, r.height }, title, on ? semi13() : t.font(), on ? t.text : strong,
                   ui::AlignLeft | ui::AlignMiddle);
        }
    }
    int hit(int x, int y) const {
        for (int i = 0; i < count(); ++i) {
            if (i != 5 && row(i).contains(x, y)) return i;
        }
        return -1;
    }
    void mouse_move(const ui::MouseEvent& m) override {
        const int h = hit(m.x, m.y);
        if (h != hot_) {
            hot_ = h;
            invalidate();
        }
    }
    void mouse_leave() override {
        hot_ = -1;
        invalidate();
    }
    void mouse_up(const ui::MouseEvent& m) override;

private:
    MusicApp* app_;
    int hot_ = -1;
};

// Albums as covers (Figma Apps 05 "Albums"): 156 px covers 16 apart, the
// name (SemiBold 13) and artist under; the play button on the one pointed at.
class AlbumGrid : public ui::Control {
public:
    AlbumGrid(ui::Control* parent, MusicApp* app, const int* albums, int count) : ui::Control(parent), app_(app), count_(count) {
        for (int i = 0; i < count && i < kMaxAlbums; ++i) albums_[i] = albums[i];
    }
    static int height_for(int count, int width) {
        const int cols = (width + 16) / 172 < 1 ? 1 : (width + 16) / 172;
        return ((count + cols - 1) / cols) * 228;
    }

protected:
    int cols() const { return (bounds().width + 16) / 172 < 1 ? 1 : (bounds().width + 16) / 172; }
    Rect cover(int i) const { return { (i % cols()) * 172, (i / cols()) * 228, 156, 156 }; }
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const int playingAlbum = gPlayer.current() >= 0 ? gTracks[gPlayer.current()].album_index : -1;
        for (int i = 0; i < count_; ++i) {
            const Album& a = gAlbums[albums_[i]];
            const Rect r = cover(i);
            draw_cover(c, r, a.name, 8);
            const bool playing = albums_[i] == playingAlbum && gPlayer.playing;
            if (i == hot_ || playing) {
                const ui::Point centre = { r.right() - 28, r.bottom() - 28 };
                c.fill_circle(centre, 18, t.accent);
                if (const ui::Image* im = icon(playing ? "pause" : "play", t.accentText)) c.image(*im, ui::Point { centre.x - 8, centre.y - 8 });
            }
            c.text({ r.x, r.bottom() + 8, 156, 20 }, a.name, semi13(), t.text, ui::AlignLeft | ui::AlignMiddle);
            c.text({ r.x, r.bottom() + 36, 156, 16 }, a.artist, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        }
    }
    int hit(int x, int y) const {
        for (int i = 0; i < count_; ++i) {
            const Rect r = cover(i);
            if (Rect { r.x, r.y, r.width, 208 }.contains(x, y)) return i;
        }
        return -1;
    }
    void mouse_move(const ui::MouseEvent& m) override {
        const int h = hit(m.x, m.y);
        if (h != hot_) {
            hot_ = h;
            invalidate();
        }
    }
    void mouse_leave() override {
        hot_ = -1;
        invalidate();
    }
    void mouse_up(const ui::MouseEvent& m) override {
        const int i = hit(m.x, m.y);
        if (i < 0 || m.button != ui::MouseLeft) return;
        const Rect r = cover(i);
        const Album& a = gAlbums[albums_[i]];
        // The button plays (or pauses); the rest opens the album.
        if (m.x > r.right() - 48 && m.y > r.bottom() - 48 && m.y < r.bottom()) {
            const int playingAlbum = gPlayer.current() >= 0 ? gTracks[gPlayer.current()].album_index : -1;
            if (playingAlbum == albums_[i]) app_->toggle_play();
            else app_->play_list(a.tracks, a.count, 0);
            invalidate();
            return;
        }
        char page[96] = "album:";
        append_u64(page, sizeof(page), static_cast<std::uint64_t>(albums_[i]));
        app_->open_page(page);
    }

private:
    MusicApp* app_;
    int albums_[kMaxAlbums] = {};
    int count_;
    int hot_ = -1;
};

// Songs as rows: number, title, artist, album, length; a double click plays
// from there; the playing one in the accent; a right click the song's menu.
class TrackList : public ui::Control {
public:
    TrackList(ui::Control* parent, MusicApp* app, const int* tracks, int count)
        : ui::Control(parent), app_(app), count_(count) {
        for (int i = 0; i < count && i < kMaxTracks; ++i) tracks_[i] = tracks[i];
    }
    static constexpr int kRow = 40;

protected:
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const int w = bounds().width;
        c.text({ 16, 0, 40, 28 }, "#", t.fontSmallMedium(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        c.text({ 56, 0, w / 3, 28 }, "Title", t.fontSmallMedium(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        c.text({ 56 + w / 3, 0, w / 4, 28 }, "Artist", t.fontSmallMedium(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        c.text({ 56 + w / 3 + w / 4, 0, w / 4, 28 }, "Album", t.fontSmallMedium(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        c.fill({ 0, 28, w, 1 }, t.divider);
        for (int i = 0; i < count_; ++i) {
            const Track& tr = gTracks[tracks_[i]];
            const int y = 30 + i * kRow;
            const bool current = tracks_[i] == gPlayer.current();
            if (i == selected_) c.fill_rounded({ 4, y, w - 8, kRow - 2 }, 8, t.selection);
            else if (i == hot_) c.fill_rounded({ 4, y, w - 8, kRow - 2 }, 8, t.subtle);
            const Color ink = current ? t.color("accent/soft-text", t.accent) : t.text;
            char num[8] = {};
            append_u64(num, sizeof(num), static_cast<std::uint64_t>(i + 1));
            if (current && gPlayer.playing) {
                if (const ui::Image* im = icon("volume", ink, 14)) c.image(*im, ui::Point { 16, y + 12 });
            } else {
                c.text({ 16, y, 36, kRow - 2 }, num, mono11(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
            }
            c.text({ 56, y, w / 3 - 12, kRow - 2 }, tr.title, current ? semi13() : t.font(), ink, ui::AlignLeft | ui::AlignMiddle);
            c.text({ 56 + w / 3, y, w / 4 - 12, kRow - 2 }, tr.artist, t.font(), t.color("text/strong", t.text), ui::AlignLeft | ui::AlignMiddle);
            c.text({ 56 + w / 3 + w / 4, y, w / 4 - 60, kRow - 2 }, tr.album, t.font(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
            char len[12];
            duration_text(len, sizeof(len), tr.seconds);
            c.text({ w - 76, y, 60, kRow - 2 }, len, mono11(), t.textDim, ui::AlignRight | ui::AlignMiddle);
        }
    }
    int hit(int y) const { return y < 30 ? -1 : (y - 30) / kRow < count_ ? (y - 30) / kRow : -1; }
    void mouse_move(const ui::MouseEvent& m) override {
        const int h = hit(m.y);
        if (h != hot_) {
            hot_ = h;
            invalidate();
        }
    }
    void mouse_leave() override {
        hot_ = -1;
        invalidate();
    }
    void mouse_down(const ui::MouseEvent& m) override {
        const int i = hit(m.y);
        if (i < 0) return;
        selected_ = i;
        invalidate();
        if (m.button == ui::MouseRight) {
            ui::Point at = { m.x, m.y };
            for (ui::Control* p = this; p; p = p->parent()) {
                at.x += p->bounds().x;
                at.y += p->bounds().y;
            }
            app_->track_menu(tracks_[i], at);
        } else if (m.button == ui::MouseLeft && m.clicks >= 2) {
            app_->play_list(tracks_, count_, i);
        }
    }

private:
    MusicApp* app_;
    int tracks_[kMaxTracks] = {};
    int count_;
    int hot_ = -1;
    int selected_ = -1;
};

// The player bar (Figma Apps 05 "Player"): the cover, title and artist with
// the heart; shuffle, back, play/pause, forward, repeat; the times around
// the scrubber; the queue and the volume.
class PlayerBar : public ui::Control {
public:
    PlayerBar(ui::Window* w, MusicApp* app) : ui::Control(w), app_(app) {}
    Rect buttons(int i) const {
        const int cx = 296 + (bounds().width - 296 - 220) / 2;
        static const int offsets[5] = { -98, -58, -18, 26, 66 };
        if (i == 2) return { cx - 18, 6, 36, 36 };
        return { cx + offsets[i], 8, 32, 32 };
    }
    Rect heart() const { return { 202, 26, 20, 20 }; }
    Rect scrubber() const {
        const Rect b = buttons(0);
        const int left = b.x - 112;
        return { left, 46, buttons(4).right() + 112 - left - 40, 20 };
    }

protected:
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const int w = bounds().width;
        c.fill({ 0, 0, w, bounds().height }, t.color("bg/chrome", t.canvas));
        c.fill({ 0, 0, w, 1 }, t.divider);
        const int index = gPlayer.current();
        const Color strong = t.color("text/strong", t.text);
        if (index >= 0) {
            const Track& tr = gTracks[index];
            draw_cover(c, { 20, 15, 44, 44 }, tr.album, 6);
            c.text({ 76, 19, 120, 20 }, tr.title, semi13(), t.text, ui::AlignLeft | ui::AlignMiddle);
            char line[160] = {};
            copy(line, sizeof(line), tr.artist);
            append(line, sizeof(line), " \xC2\xB7 ");
            append(line, sizeof(line), tr.album);
            c.text({ 76, 39, 120, 16 }, line, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
            const bool on = app_->liked(index);
            if (const ui::Image* im = icon("heart", on ? ui::rgb(0xc0473d) : t.textDim)) c.image(*im, ui::Point { heart().x + 2, heart().y + 2 });
        } else {
            c.fill_rounded({ 20, 15, 44, 44 }, 6, t.subtle);
            c.text({ 76, 15, 160, 44 }, app_->error_ ? app_->error_ : "Nothing playing", t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        }
        static const char* const kIcons[5] = { "shuffle", "skip-back", "play", "skip-forward", "repeat" };
        for (int i = 0; i < 5; ++i) {
            const Rect r = buttons(i);
            if (i == 2) {
                c.fill_circle({ r.x + 18, r.y + 18 }, 18, t.accent);
                if (const ui::Image* im = icon(gPlayer.playing ? "pause" : "play", t.accentText)) c.image(*im, ui::Point { r.x + 10, r.y + 10 });
                continue;
            }
            if (i == hot_) c.fill_rounded(r, 8, t.controlHover);
            const bool active = (i == 0 && gPlayer.shuffle) || (i == 4 && gPlayer.repeat);
            if (const ui::Image* im = icon(kIcons[i], active ? t.color("accent/soft-text", t.accent) : strong)) {
                c.image(*im, ui::Point { r.x + 8, r.y + 8 });
            }
        }
        // The times around the scrubber (the slider is the window's).
        char now[12] = {}, total[12] = {};
        duration_text(now, sizeof(now), position_seconds());
        duration_text(total, sizeof(total), index >= 0 ? gTracks[index].seconds : 0);
        const Rect scrub = scrubber();
        c.text({ scrub.x - 37, 48, 30, 16 }, now, mono11(), t.textDim, ui::AlignRight | ui::AlignMiddle);
        c.text({ scrub.right() + 10, 48, 40, 16 }, total, mono11(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        if (const ui::Image* im = icon("list", strong)) c.image(*im, ui::Point { w - 20 - 200 + 44, 28 });
        if (const ui::Image* im = icon(gPlayer.volume == 0 ? "volume-x" : "volume", strong)) c.image(*im, ui::Point { w - 20 - 124, 28 });
    }
    int hit(int x, int y) const {
        for (int i = 0; i < 5; ++i) {
            if (buttons(i).contains(x, y)) return i;
        }
        if (heart().contains(x, y)) return 10;
        return -1;
    }
    void mouse_move(const ui::MouseEvent& m) override {
        const int h = hit(m.x, m.y);
        if (h != hot_) {
            hot_ = h;
            invalidate();
        }
    }
    void mouse_leave() override {
        hot_ = -1;
        invalidate();
    }
    void mouse_up(const ui::MouseEvent& m) override {
        if (m.button != ui::MouseLeft) return;
        switch (hit(m.x, m.y)) {
        case 0:
            gPlayer.shuffle = !gPlayer.shuffle;
            if (gPlayer.shuffle) app_->shuffle_rest();
            break;
        case 1: app_->step(-1); break;
        case 2: app_->toggle_play(); break;
        case 3: app_->step(1); break;
        case 4: gPlayer.repeat = !gPlayer.repeat; break;
        case 10:
            if (gPlayer.current() >= 0) app_->set_liked(gPlayer.current(), !app_->liked(gPlayer.current()));
            break;
        default: break;
        }
        invalidate();
    }

private:
    MusicApp* app_;
    int hot_ = -1;
};

void SideNav::mouse_up(const ui::MouseEvent& m) {
    if (m.button != ui::MouseLeft) return;
    const int i = hit(m.x, m.y);
    if (i < 0) return;
    if (i < 5) {
        app_->open_page(kNav[i].id);
    } else if (i == count() - 1) {
        // A new playlist: "Playlist N", the first number free.
        char name[64] = {};
        for (int n = 1; n < 100; ++n) {
            copy(name, sizeof(name), "Playlist ");
            append_u64(name, sizeof(name), static_cast<std::uint64_t>(n));
            bool taken = false;
            for (int k = 0; k < app_->playlist_count(); ++k) taken = taken || std::strcmp(app_->playlist(k), name) == 0;
            if (!taken) break;
        }
        char key[128] = {};
        user_key(key, sizeof(key), "music.playlists");
        is_push(key, name, 16);
        app_->reload_playlists();
        char page[96] = "playlist:";
        append(page, sizeof(page), name);
        app_->open_page(page);
    } else {
        char page[96] = "playlist:";
        append(page, sizeof(page), app_->playlist(i - 6));
        app_->open_page(page);
    }
    invalidate();
}

// An empty page's message: an icon, a line, what to do.
class Empty : public ui::Control {
public:
    Empty(ui::Control* parent, const char* iconName, const char* head, const char* detail)
        : ui::Control(parent), icon_(iconName), head_(head), detail_(detail) {}

protected:
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const int w = bounds().width;
        c.fill_rounded({ (w - 64) / 2, 0, 64, 64 }, 16, t.subtle);
        if (const ui::Image* im = icon(icon_, t.textDim, 28)) c.image(*im, ui::Point { (w - 28) / 2, 18 });
        c.text({ 0, 80, w, 24 }, head_, semi13(), t.text, ui::AlignCenter | ui::AlignMiddle);
        c.text({ 0, 106, w, 20 }, detail_, t.font(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
    }

private:
    const char* icon_;
    const char* head_;
    const char* detail_;
};

// An album page's top: the cover, the name, the artist, songs and minutes.
class AlbumHead : public ui::Control {
public:
    AlbumHead(ui::Control* parent, const Album* album) : ui::Control(parent), album_(album) {}

protected:
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        draw_cover(c, { 0, 0, 156, 156 }, album_->name, 8);
        c.text({ 180, 30, bounds().width - 180, 32 }, album_->name, semi24(), t.text, ui::AlignLeft | ui::AlignMiddle);
        c.text({ 180, 66, bounds().width - 180, 20 }, album_->artist, t.font(), t.color("text/strong", t.text));
        int seconds = 0;
        for (int i = 0; i < album_->count; ++i) seconds += gTracks[album_->tracks[i]].seconds;
        char line[64] = {};
        append_u64(line, sizeof(line), static_cast<std::uint64_t>(album_->count));
        append(line, sizeof(line), album_->count == 1 ? " song \xC2\xB7 " : " songs \xC2\xB7 ");
        append_u64(line, sizeof(line), static_cast<std::uint64_t>((seconds + 30) / 60));
        append(line, sizeof(line), " min");
        c.text({ 180, 88, bounds().width - 180, 16 }, line, t.fontSmall(), t.textDim);
    }

private:
    const Album* album_;
};

}  // namespace

void MusicApp::on_create() {
    const ui::Theme& t = ui::theme();
    nav_ = new SideNav(this, this);
    player_ = new PlayerBar(this, this);
    search_.bring_to_front();
    search_.set_placeholder("Search music");
    search_.set_icon(icon("search", t.textDim));
    search_.on_change = [this](const char* text) {
        open_page(text[0] ? "search" : "albums");
        search_.focus();
    };
    sort_.add("Recently added").add("Name").add("Artist").set_selected(0);
    sort_.on_change = [this](int i) {
        sortMode_ = i;
        build();
    };
    volume_.set_range(0, 100).set_value(gPlayer.volume);
    volume_.on_change = [](int v) {
        gPlayer.volume = v;
        if (gPlayer.open) ia_set_volume(&gPlayer.stream, static_cast<float>(v) / 100.0f, 0);
    };
    seek_.set_range(0, 1000).set_value(0);
    seek_.on_change = [this](int) { seeking_ = true; };
    seek_.on_release = [this](int v) {
        seeking_ = false;
        const int index = gPlayer.current();
        if (index < 0) return;
        const Track& tr = gTracks[index];
        const std::uint64_t frames = tr.dataBytes / tr.frameBytes;
        const bool was = gPlayer.playing;
        gPlayer.playing = start_track(index, frames * static_cast<std::uint64_t>(v) / 1000);
        if (!was && gPlayer.open) {
            ia_pause(&gPlayer.stream, 1);
            gPlayer.playing = false;
        }
        playerChanged();
    };
    load_library();
    load_playlists();
    layout();
    build();
    timer_ = set_timer(40, true);
}

void MusicApp::load_playlists() {
    static char items[16][256];
    playlistCount_ = read_list("music.playlists", items, 16);
    for (int i = 0; i < playlistCount_; ++i) copy(playlists_[i], sizeof(playlists_[i]), items[i]);
    if (nav_) nav_->invalidate();
}

void MusicApp::layout() {
    const ui::Size size = client_size();
    nav_->set_bounds({ 0, 0, kSidebar, size.height });
    search_.set_bounds({ 12, 16, 195, 32 });
    player_->set_bounds({ kSidebar, size.height - kPlayer, size.width - kSidebar, kPlayer });
    view_.set_bounds({ kSidebar, 0, size.width - kSidebar, size.height - kPlayer });
    const Rect scrub = static_cast<PlayerBar*>(player_)->scrubber();
    seek_.set_bounds({ kSidebar + scrub.x, size.height - kPlayer + scrub.y, scrub.width, 20 });
    volume_.set_bounds({ size.width - 20 - 100, size.height - kPlayer + 26, 100, 20 });
    seek_.bring_to_front();
    volume_.bring_to_front();
    search_.bring_to_front();
}

void MusicApp::playerChanged() {
    const int index = gPlayer.current();
    if (index >= 0) error_ = nullptr;
    if (player_) player_->invalidate();
    for (int i = 0; i < ownedCount_; ++i) owned_[i]->invalidate();
    // What plays, for the desktop (Quick settings' media card).
    char key[96] = {};
    user_key(key, sizeof(key), "media.title");
    is_set(key, index >= 0 ? gTracks[index].title : "");
    user_key(key, sizeof(key), "media.artist");
    is_set(key, index >= 0 ? gTracks[index].artist : "");
    user_key(key, sizeof(key), "media.playing");
    is_set_int(key, gPlayer.playing ? 1 : 0);
}

void MusicApp::on_timer(int id) {
    if (id != timer_ || !gPlayer.playing) return;
    if (!feed()) {
        step(1);
        return;
    }
    const int index = gPlayer.current();
    if (index >= 0 && !seeking_) {
        const Track& tr = gTracks[index];
        const int total = tr.seconds > 0 ? tr.seconds : 1;
        seek_.set_value(position_seconds() * 1000 / total);
    }
    static int last = -1;
    if (position_seconds() != last) {
        last = position_seconds();
        player_->invalidate();
    }
}

bool MusicApp::on_key_down(const ui::KeyEvent& key) {
    if (focused_control() == &search_) return false;
    if (key.key == std::KeySpace) {
        toggle_play();
        return true;
    }
    if (key.ctrl() && key.key == std::KeyRight) {
        step(1);
        return true;
    }
    if (key.ctrl() && key.key == std::KeyLeft) {
        step(-1);
        return true;
    }
    if (key.ctrl() && key.key == std::KeyF) {
        search_.focus();
        return true;
    }
    return false;
}

void MusicApp::track_menu(int track, ui::Point at) {
    if (!menu_) menu_ = new ui::Menu(this);
    const ui::Theme& t = ui::theme();
    const bool on = liked(track);
    menu_->clear();
    menu_->add("Play", icon("play", t.text));
    menu_->add(on ? "Remove from Liked" : "Like", icon("heart", t.text));
    static char labels[6][80];
    for (int i = 0; i < playlistCount_ && i < 6; ++i) {
        copy(labels[i], sizeof(labels[i]), "Add to ");
        append(labels[i], sizeof(labels[i]), playlists_[i]);
        menu_->add(labels[i], icon("list", t.text));
    }
    static int chosenTrack;
    chosenTrack = track;
    menu_->on_choose = [this, on](int i) {
        if (i == 0) {
            const int one[1] = { chosenTrack };
            play_list(one, 1, 0);
        } else if (i == 1) {
            set_liked(chosenTrack, !on);
        } else if (i >= 2) {
            add_to_playlist(chosenTrack, playlists_[i - 2]);
        }
    };
    menu_->open_at(at);
}

void MusicApp::build() {
    clear();
    const ui::Theme& t = ui::theme();
    ui::Control* content = view_.content();
    const int x = 28, width = view_.bounds().width - 56;
    int y = 24;
    sort_.set_visible(false);
    auto title = [&](const char* text) {
        ui::Label* l = own(new ui::Label(content, text));
        l->set_font(&semi24());
        l->set_bounds({ x, y, width - 200, 32 });
        y += 32 + 20;
    };
    if (gTrackCount == 0) {
        title("Music");
        Empty* e = own(new Empty(content, "music", "No music yet",
                                 "Put WAV files in your Music folder (Artist/Album/Song.wav) and open Music again."));
        e->set_bounds({ x, y + 60, width, 140 });
        view_.set_content_height(y + 220);
        view_.layout();
        invalidate();
        return;
    }
    int list[kMaxTracks];
    int n = 0;
    if (std::strcmp(page_, "albums") == 0) {
        title("Albums");
        sort_.set_visible(true);
        sort_.set_selected(sortMode_);
        sort_.set_bounds({ kSidebar + x + width - 170, 24, 170, 32 });
        sort_.bring_to_front();
        int albums[kMaxAlbums];
        for (int i = 0; i < gAlbumCount; ++i) albums[i] = i;
        auto before = [this](int a, int b) {
            if (sortMode_ == 0) return gAlbums[a].added >= gAlbums[b].added;
            if (sortMode_ == 2) return compare_ci(gAlbums[a].artist, gAlbums[b].artist) <= 0;
            return compare_ci(gAlbums[a].name, gAlbums[b].name) <= 0;
        };
        for (int i = 1; i < gAlbumCount; ++i) {
            const int v = albums[i];
            int j = i;
            while (j > 0 && !before(albums[j - 1], v)) {
                albums[j] = albums[j - 1];
                --j;
            }
            albums[j] = v;
        }
        AlbumGrid* grid = own(new AlbumGrid(content, this, albums, gAlbumCount));
        const int h = AlbumGrid::height_for(gAlbumCount, width);
        grid->set_bounds({ x, y, width, h });
        y += h;
    } else if (std::strncmp(page_, "album:", 6) == 0) {
        const int a = atoi(page_ + 6);
        if (a >= 0 && a < gAlbumCount) {
            const Album& al = gAlbums[a];
            own(new AlbumHead(content, &al))->set_bounds({ x, y, width, 156 });
            ui::Button* play = own(new ui::Button(content, "Play"));
            play->set_style(ui::Button::Style::Primary);
            play->set_icon(icon("play", t.accentText));
            play->set_bounds({ x + 180, y + 116, 96, 32 });
            static int albumIndex;
            albumIndex = a;
            play->on_click = [this] { play_list(gAlbums[albumIndex].tracks, gAlbums[albumIndex].count, 0); };
            y += 156 + 24;
            for (int i = 0; i < al.count; ++i) list[n++] = al.tracks[i];
            TrackList* tl = own(new TrackList(content, this, list, n));
            tl->set_bounds({ x, y, width, 30 + n * TrackList::kRow });
            y += 30 + n * TrackList::kRow;
        }
    } else if (std::strcmp(page_, "artists") == 0) {
        title("Artists");
        // Each artist with their albums.
        static char seen[64][64];
        int artists = 0;
        for (int a = 0; a < gAlbumCount && artists < 64; ++a) {
            bool have = false;
            for (int k = 0; k < artists; ++k) have = have || std::strcmp(seen[k], gAlbums[a].artist) == 0;
            if (!have) copy(seen[artists++], 64, gAlbums[a].artist);
        }
        for (int k = 0; k < artists && ownedCount_ < 60; ++k) {
            ui::Label* l = own(new ui::Label(content, seen[k]));
            l->set_font(&semi13());
            l->set_bounds({ x, y, width, 20 });
            y += 28;
            int albums[kMaxAlbums];
            int count = 0;
            for (int a = 0; a < gAlbumCount; ++a) {
                if (std::strcmp(gAlbums[a].artist, seen[k]) == 0) albums[count++] = a;
            }
            AlbumGrid* grid = own(new AlbumGrid(content, this, albums, count));
            const int h = AlbumGrid::height_for(count, width);
            grid->set_bounds({ x, y, width, h });
            y += h + 8;
        }
    } else {
        // Song lists: all, recent, liked, a playlist, a search.
        static char items[200][256];
        if (std::strcmp(page_, "songs") == 0) {
            title("Songs");
            for (int i = 0; i < gTrackCount; ++i) list[n++] = i;
            for (int i = 1; i < n; ++i) {
                const int v = list[i];
                int j = i;
                while (j > 0 && compare_ci(gTracks[list[j - 1]].title, gTracks[v].title) > 0) {
                    list[j] = list[j - 1];
                    --j;
                }
                list[j] = v;
            }
        } else if (std::strcmp(page_, "search") == 0) {
            title("Search");
            for (int i = 0; i < gTrackCount; ++i) {
                const Track& tr = gTracks[i];
                if (contains_ci(tr.title, search_.text()) || contains_ci(tr.artist, search_.text()) || contains_ci(tr.album, search_.text())) {
                    list[n++] = i;
                }
            }
        } else {
            char key[96] = {};
            if (std::strcmp(page_, "recent") == 0) {
                title("Recently played");
                copy(key, sizeof(key), "music.recent");
            } else if (std::strcmp(page_, "liked") == 0) {
                title("Liked");
                copy(key, sizeof(key), "music.liked");
            } else if (std::strncmp(page_, "playlist:", 9) == 0) {
                title(page_ + 9);
                copy(key, sizeof(key), "music.playlist.");
                append(key, sizeof(key), page_ + 9);
            }
            const int count = key[0] ? read_list(key, items, 200) : 0;
            for (int i = 0; i < count; ++i) {
                const int k = track_by_path(items[i]);
                bool dup = false;
                for (int j = 0; j < n; ++j) dup = dup || list[j] == k;
                if (k >= 0 && !dup) list[n++] = k;
            }
        }
        if (n == 0) {
            const bool search = std::strcmp(page_, "search") == 0;
            Empty* e = own(new Empty(content, search ? "search" : "music", search ? "No songs match" : "Nothing here yet",
                                     search ? "Try another title, artist or album."
                                     : std::strncmp(page_, "playlist:", 9) == 0 ? "Right-click a song to add it to this playlist."
                                     : "Songs you play or like show up here."));
            e->set_bounds({ x, y + 40, width, 140 });
            y += 200;
        } else {
            TrackList* tl = own(new TrackList(content, this, list, n));
            tl->set_bounds({ x, y, width, 30 + n * TrackList::kRow });
            y += 30 + n * TrackList::kRow;
        }
    }
    view_.set_content_height(y + 24);
    view_.layout();
    if (nav_) nav_->invalidate();
    invalidate();
}

int main(int, char**) {
    return ui::run<MusicApp>({ .width = 1238, .height = 766, .title = "Music" });
}
