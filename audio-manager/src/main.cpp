// audio-manager (audio plan steps 5 and 6): mixes every program's sound into
// one output device. Clients talk to it through <instantos/audio.h>: each
// stream is a ring in shared memory that the client writes and this service
// reads at the device's pace, resampled to the device's rate when needed,
// scaled by the stream's volume, summed in float and clamped. The master
// volume is the device's hardware volume when it has one.
//
// Devices (the Audio syscall's slots) come and go: a USB headset plugged in or
// out. The output is the user's choice (audioctl device N) when that device is
// there, else "auto": the device plugged in last, or at start a USB one over
// the built-in HDA, as Windows switches to a new headset. When the output
// goes away mid-stream the streams carry on on the next one.
//
// Two threads: this one answers requests on the service queue; the mixer
// thread keeps the device's ring (mapped here) g_lead periods ahead of the
// hardware and looks for new or gone devices twice a second. The device is
// opened when the first stream opens and closed again after 2 s without
// streams, so AudioTest (/bin/audio-test) can still use it.

// syscall.hpp first: pthread.h's signal macros (SIGKILL, NSIG) would break its constants.
#include <syscall.hpp>
#include <cstdint.hpp>
#include <cstring.hpp>
#include <pthread.h>
#include <time.h>
#include <instantos/audio.h>
#include <instantos/settings.h>
#include <zandex/process.h>
#include <math.h>

namespace {

constexpr std::uint64_t kFail = static_cast<std::uint64_t>(-1);
constexpr std::uint32_t kMaxStreams = 16;
constexpr std::uint32_t kMaxDevices = 8;
constexpr std::uint32_t kPeriods = 8;   // an 80 ms ring (10 ms periods)...
// ...of which g_lead periods are written ahead of the hardware: the latency.
// 30 ms to start with; every device underrun adds a period (PulseAudio does
// the same), up to the ring less one. Real HDA reads ahead only by its FIFO;
// QEMU's model reads ~21 ms ahead and in bursts of up to 8 KiB, so its suite
// sets 70 ms (audioctl latency).
constexpr std::uint32_t kDefaultLead = 3;
constexpr std::uint32_t kMaxLead = kPeriods - 1;
constexpr std::uint32_t kMaxPeriodFrames = 1920;   // 10 ms at 192 kHz
constexpr std::uint64_t kIdleCloseMs = 2000;
constexpr std::uint64_t kLivenessMs = 1000;
constexpr std::uint64_t kScanMs = 500;

bool isError(std::uint64_t value) { return static_cast<std::int64_t>(value) < 0; }

// ---- Logging -------------------------------------------------------------

struct Line {
    char text[200];
    std::size_t n = 0;
    Line& s(const char* t) {
        while (*t && n + 2 < sizeof(text)) text[n++] = *t++;
        return *this;
    }
    Line& d(std::uint64_t v) {
        char digits[21];
        int k = 0;
        do {
            digits[k++] = static_cast<char>('0' + v % 10);
            v /= 10;
        } while (v);
        while (k && n + 2 < sizeof(text)) text[n++] = digits[--k];
        return *this;
    }
    Line& i(std::int64_t v) {
        if (v < 0) {
            s("-");
            return d(static_cast<std::uint64_t>(-v));
        }
        return d(static_cast<std::uint64_t>(v));
    }
    void end() {
        text[n++] = '\n';
        std::serial_write(text, n);
    }
};

Line log() { return Line().s("[audio.manager] "); }

std::uint64_t nowMs() {
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000 + static_cast<std::uint64_t>(ts.tv_nsec) / 1000000;
}

// ln(x) for x > 0 (libinstant has no log): x = m * 2^e with m in [0.5, 1),
// ln m = 2 atanh((m - 1) / (m + 1)).
double naturalLog(double x) {
    int e = 0;
    const double m = frexp(x, &e);
    const double t = (m - 1.0) / (m + 1.0);
    const double t2 = t * t;
    double term = t;
    double sum = 0.0;
    for (int k = 1; k < 40; k += 2) {
        sum += term / k;
        term *= t2;
    }
    return 2.0 * sum + e * 0.69314718055994530942;
}

// ---- Streams -------------------------------------------------------------------

struct Stream {
    bool used;
    std::uint32_t id;
    std::uint32_t tgid;          // the client process
    std::Handle shm;
    ia_ring* ring;
    std::uint8_t* data;
    float gain;                  // volume, 0 when muted
    double sourcePos;            // resampling: the source frame the next output frame starts at
    bool playing;                // has had data since it opened (for underrun counting)
    bool monitor;                // a loopback: audio-manager writes the mix into it
    char app[32];                // the client's program name (the volume mixer's row)
    float appGain;               // the app's volume in the mixer (setting audio.app.NAME)
};

Stream g_streams[kMaxStreams];
std::uint32_t g_nextId = 1;
pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
volatile int g_wake = 0;         // futex: bumped when a stream opens or the output changes

// The master volume (0..100) and mute.
std::uint32_t g_master = 50;
bool g_masterMute = false;
std::uint32_t g_lead = kDefaultLead;

// ---- Devices ---------------------------------------------------------------------

// What the Audio syscall says about each slot, refreshed by scanDevices.
struct Known {
    bool present;
    std::AudioDeviceInfo info;
};
Known g_known[kMaxDevices];
std::uint32_t g_knownCount = 0;
bool g_scanned = false;
int g_choice = -1;      // the user's output (audioctl device N), or -1: auto
int g_auto = -1;        // auto's pick
int g_current = -1;     // the output in use, or to open next

// The output device while open.
struct Device {
    bool open;
    int index;
    std::uint64_t handle;
    std::uint8_t* ring;
    std::uint32_t ringBytes;
    std::uint32_t rate;
    std::uint32_t channels;
    std::uint32_t periodBytes;
    std::uint32_t periodFrames;
    std::uint64_t written;       // stream bytes written since Start
    std::uint64_t underruns;     // the kernel's count at the last look
    std::uint64_t underrunsBefore;   // from earlier opens
    std::uint64_t lastBusyMs;    // the last time a stream existed
    std::AudioDeviceInfo info;
};
Device g_device;

std::uint32_t streamCount() {
    std::uint32_t n = 0;
    for (const Stream& s : g_streams) n += s.used && !s.monitor ? 1 : 0;
    return n;
}

Stream* findStream(std::uint32_t id) {
    for (Stream& s : g_streams) {
        if (s.used && s.id == id) return &s;
    }
    return nullptr;
}

bool presentAt(int index) {
    return index >= 0 && static_cast<std::uint32_t>(index) < g_knownCount && g_known[index].present;
}

const char* labelOf(int index) {
    return presentAt(index) || (index >= 0 && static_cast<std::uint32_t>(index) < g_knownCount)
               ? g_known[index].info.label
               : "none";
}

// Auto's pick when nothing was plugged in since start: a USB device (a
// headset someone plugged in on purpose) over the built-in HDA.
int defaultAuto() {
    int firstPresent = -1;
    for (std::uint32_t i = 0; i < g_knownCount; ++i) {
        if (!g_known[i].present) continue;
        if (firstPresent < 0) firstPresent = static_cast<int>(i);
        if (std::strcmp(g_known[i].info.name, "hda") != 0) return static_cast<int>(i);
    }
    return firstPresent;
}

// The output to use now: the user's choice if it is there, else auto's.
int pickOutput() {
    if (presentAt(g_choice)) return g_choice;
    if (!presentAt(g_auto)) g_auto = defaultAuto();
    return g_auto;
}

// Reads every slot; a device that is present now and was not before (after
// the first scan) becomes auto's pick. Returns whether anything changed.
bool scanDevices() {
    bool changed = false;
    std::uint32_t count = 0;
    for (std::uint32_t i = 0; i < kMaxDevices; ++i) {
        std::AudioDeviceInfo info {};
        if (isError(std::audio(std::AudioCommand::Info, i, reinterpret_cast<std::uint64_t>(&info)))) break;
        info.label[sizeof(info.label) - 1] = '\0';
        const bool present = info.present != 0;
        const bool was = i < g_knownCount && g_known[i].present;
        if (present != was) {
            changed = true;
            log().s(present ? "device " : "device gone: ").d(i).s(present ? " here: " : " ").s(info.label).end();
            if (present && g_scanned) g_auto = static_cast<int>(i);   // just plugged in
        }
        g_known[i].present = present;
        g_known[i].info = info;
        count = i + 1;
    }
    for (std::uint32_t i = count; i < g_knownCount; ++i) g_known[i].present = false;
    g_knownCount = count;
    g_scanned = true;
    return changed;
}

// The master volume on the device's hardware volume: 40 log10(percent / 100)
// dB (50 % is -12 dB, 10 % is -40 dB), in its steps; 0 % mutes.
void applyMaster() {
    if (!g_device.open || g_device.info.volumeSteps == 0) return;
    const std::AudioDeviceInfo& info = g_device.info;
    std::int64_t step = info.volumeZeroDbStep;
    if (g_master < 100 && g_master > 0) {
        const double db = 40.0 * naturalLog(g_master / 100.0) / 2.30258509299404568402;
        const double steps = db * 100.0 / (info.volumeStepCentiDb > 0 ? info.volumeStepCentiDb : 1);
        step += static_cast<std::int64_t>(steps - 0.5);   // steps is negative: round to nearest
    }
    if (step < 0) step = 0;
    if (step >= static_cast<std::int64_t>(info.volumeSteps)) step = info.volumeSteps - 1;
    const bool mute = g_masterMute || g_master == 0;
    std::audio(std::AudioCommand::SetVolume, g_device.handle, static_cast<std::uint64_t>(step), mute ? 1 : 0);
}

// Software master gain, for a device without a hardware volume.
float softwareMaster() {
    if (g_device.info.volumeSteps != 0) return 1.0f;
    if (g_masterMute) return 0.0f;
    const float p = g_master / 100.0f;
    return p * p;   // close to the hardware curve's shape at the top
}

void mixPeriod(std::int16_t* out);

int openDevice() {
    if (g_device.open) return IA_OK;
    if (!g_scanned) scanDevices();
    g_current = pickOutput();
    if (g_current < 0) return IA_ERR_NO_DEVICE;
    std::AudioOpenArgs args {};
    args.periods = kPeriods;   // 10 ms periods and the device's own format
    const std::uint64_t r =
        std::audio(std::AudioCommand::Open, static_cast<std::uint64_t>(g_current), reinterpret_cast<std::uint64_t>(&args));
    if (isError(r)) {
        log().s("device ").d(static_cast<std::uint64_t>(g_current)).s(" open failed: ").i(static_cast<std::int64_t>(r)).end();
        return static_cast<int>(static_cast<std::int64_t>(r));
    }
    const std::uint32_t frameBytes = args.channels * 2;
    if (args.channels < 1 || args.periodBytes / frameBytes > kMaxPeriodFrames) {
        std::close(args.handle);
        std::munmap(reinterpret_cast<void*>(args.ring), (args.ringBytes + 4095) & ~4095u);
        log().s("device ").d(static_cast<std::uint64_t>(g_current)).s(": a format this mixer cannot fill").end();
        return IA_ERR_INVALID;
    }
    std::audio(std::AudioCommand::Info, static_cast<std::uint64_t>(g_current), reinterpret_cast<std::uint64_t>(&g_device.info));
    g_device.open = true;
    g_device.index = g_current;
    g_device.handle = args.handle;
    g_device.ring = reinterpret_cast<std::uint8_t*>(args.ring);
    g_device.ringBytes = args.ringBytes;
    g_device.rate = args.rate;
    g_device.channels = args.channels;
    g_device.periodBytes = args.periodBytes;
    g_device.periodFrames = args.periodBytes / frameBytes;
    g_device.underruns = 0;
    std::memset(g_device.ring, 0, g_device.ringBytes);
    applyMaster();
    // The ring starts with g_lead periods mixed from the streams: silence for
    // a first stream that has written nothing yet, the next part of what
    // plays when the output moves here from another device.
    g_device.written = 0;
    for (std::uint32_t i = 0; i < g_lead; ++i) {
        mixPeriod(reinterpret_cast<std::int16_t*>(g_device.ring + g_device.written));
        g_device.written += g_device.periodBytes;
    }
    std::audio(std::AudioCommand::Start, g_device.handle, g_device.written);
    g_device.lastBusyMs = nowMs();
    log().s("device ").d(static_cast<std::uint64_t>(g_current)).s(" open: ").s(g_device.info.label).s(", ")
        .d(g_device.rate).s(" Hz ").d(g_device.channels).s(" ch, ").d(g_lead * 10).s(" ms ahead, master ")
        .d(g_master).s(g_masterMute ? "% muted" : "%").end();
    return IA_OK;
}

void closeDevice(const char* why) {
    if (!g_device.open) return;
    std::audio(std::AudioCommand::Stop, g_device.handle);
    g_device.underrunsBefore += g_device.underruns;
    std::close(g_device.handle);
    std::munmap(g_device.ring, (g_device.ringBytes + 4095) & ~4095u);
    g_device.open = false;
    log().s("device ").d(static_cast<std::uint64_t>(g_device.index)).s(" closed (").s(why).s("), ")
        .d(g_device.underrunsBefore).s(" underruns so far").end();
}

// Moves the output to pickOutput()'s device if it is not there already.
void followOutput(const char* why) {
    const int want = pickOutput();
    if (g_device.open && g_device.index == want) return;
    if (g_device.open) {
        closeDevice(why);
    }
    g_current = want;
    if (want >= 0 && streamCount()) {
        openDevice();
    }
    __atomic_add_fetch(&g_wake, 1, __ATOMIC_RELEASE);
    std::futex_wake(&g_wake, 1);
}

// ---- The volume mixer ---------------------------------------------------------
// Each app's volume is the setting audio.app.NAME (0..100, 100 when unset);
// what plays is published as audio.playing ("music,netsurf") for Settings.

void appendText(char* out, std::size_t size, const char* text) {
    std::size_t n = std::strlen(out);
    while (*text && n + 1 < size) out[n++] = *text++;
    out[n] = 0;
}

void appNameOf(std::uint32_t tgid, char* out, std::size_t size) {
    static std::ProcStatsEntry entries[128];
    out[0] = '\0';
    std::uint64_t total = 0;
    const std::uint64_t got = std::proc_stats(entries, 128, &total);
    if (got > 128) return;
    for (std::uint64_t i = 0; i < got; ++i) {
        if (entries[i].pid != tgid) continue;
        const char* name = entries[i].name;
        for (const char* p = name; *p; ++p) {
            if (*p == '/') name = p + 1;
        }
        std::size_t n = 0;
        for (; name[n] && n + 1 < size; ++n) {
            const char c = name[n];
            // A plain name only: it becomes part of a settings key.
            out[n] = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ? c
                     : (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : '-';
        }
        out[n] = '\0';
        return;
    }
}

float appGainOf(const char* app) {
    if (!app[0]) return 1.0f;
    char key[64] = "audio.app.";
    appendText(key, sizeof(key), app);
    long v = is_get_int(key, 100);
    v = v < 0 ? 0 : v > 100 ? 100 : v;
    return static_cast<float>(v) / 100.0f;
}

// Called with g_lock held.
void publishPlaying() {
    static char last[256] = "\x01";
    char list[256] = {};
    for (const Stream& s : g_streams) {
        if (!s.used || s.monitor || !s.app[0]) continue;
        // Once per app.
        bool seen = false;
        for (const Stream* t = g_streams; t != &s; ++t) {
            if (t->used && !t->monitor && std::strcmp(t->app, s.app) == 0) seen = true;
        }
        if (seen) continue;
        if (list[0]) appendText(list, sizeof(list), ",");
        appendText(list, sizeof(list), s.app);
    }
    if (std::strcmp(list, last) == 0) return;
    std::strncpy(last, list, sizeof(last) - 1);
    is_set("audio.playing", list);
}

// When the settings change: each stream's app volume again.
bool g_mono = false;   // Accessibility › Mono audio (audio.mono)

void refreshAppGains() {
    static std::int32_t seen = -1;
    const std::int32_t now = is_sequence();
    if (now == seen) return;
    seen = now;
    g_mono = is_get_int("audio.mono", 0) != 0;
    for (Stream& s : g_streams) {
        if (s.used && !s.monitor) s.appGain = appGainOf(s.app);
    }
}

// The client keeps its own mapping of the ring (and sees `closed`); this
// process lets go of it.
void dropStream(Stream& s, const char* why) {
    const std::uint64_t underruns = s.ring->underruns;
    s.ring->closed = 1;
    __atomic_add_fetch(&s.ring->read_seq, 1, __ATOMIC_RELEASE);
    std::futex_wake(&s.ring->read_seq, 1u << 30);
    log().s("stream ").d(s.id).s(" of ").d(s.tgid).s(" closed (").s(why).s("), ").d(underruns)
        .s(" underruns").end();
    std::shared_free(s.shm);
    std::memset(&s, 0, sizeof(s));
    publishPlaying();
}

// ---- Mixing ----------------------------------------------------------------------

float sampleAt(const Stream& s, std::uint64_t frame, std::uint32_t channel) {
    const ia_ring* ring = s.ring;
    const std::uint32_t ch = ring->channels == 1 ? 0 : channel;
    const std::uint8_t* at = s.data + (frame % ring->capacity) * ring->frame_bytes;
    if (ring->format == IA_FORMAT_F32) {
        float v;
        std::memcpy(&v, at + ch * 4, 4);
        return v;
    }
    std::int16_t v;
    std::memcpy(&v, at + ch * 2, 2);
    return v / 32768.0f;
}

// Adds up to `frames` output frames (stereo, at `rate`) of one stream into
// acc; returns how many.
std::uint32_t mixStream(Stream& s, float* acc, std::uint32_t frames, std::uint32_t rate) {
    ia_ring* ring = s.ring;
    if (ring->paused) return frames;   // silence, nothing consumed
    const std::uint64_t writePos = __atomic_load_n(&ring->write_pos, __ATOMIC_ACQUIRE);
    std::uint64_t readPos = ring->read_pos;
    std::uint32_t produced = 0;
    const float gain = s.gain * s.appGain * softwareMaster();
    if (ring->rate == rate) {
        const std::uint64_t avail = writePos - readPos;
        produced = avail < frames ? static_cast<std::uint32_t>(avail) : frames;
        for (std::uint32_t k = 0; k < produced; ++k) {
            acc[2 * k] += sampleAt(s, readPos + k, 0) * gain;
            acc[2 * k + 1] += sampleAt(s, readPos + k, 1) * gain;
        }
        readPos += produced;
        s.sourcePos = static_cast<double>(readPos);
    } else {
        // Linear interpolation between source frames: frame k of the output
        // is at source position sourcePos, which moves by the rates' ratio.
        const double step = static_cast<double>(ring->rate) / rate;
        double pos = s.sourcePos < static_cast<double>(readPos) ? static_cast<double>(readPos) : s.sourcePos;
        for (; produced < frames; ++produced) {
            const std::uint64_t i0 = static_cast<std::uint64_t>(pos);
            if (i0 + 1 >= writePos) break;   // needs frames i0 and i0 + 1
            const float frac = static_cast<float>(pos - static_cast<double>(i0));
            for (std::uint32_t c = 0; c < 2; ++c) {
                const float a = sampleAt(s, i0, c);
                const float b = sampleAt(s, i0 + 1, c);
                acc[2 * produced + c] += (a + (b - a) * frac) * gain;
            }
            pos += step;
        }
        s.sourcePos = pos;
        // Frame floor(pos) is still needed by the next output frame, unless
        // the client said no more is coming: then the last frame is done
        // (it has no successor to interpolate with), or drain never ends.
        const std::uint64_t keep = static_cast<std::uint64_t>(pos);
        readPos = keep < writePos ? keep : writePos;
        if (ring->draining && readPos + 1 >= writePos) {
            readPos = writePos;
            s.sourcePos = static_cast<double>(writePos);
        }
    }
    if (readPos != ring->read_pos) {
        __atomic_store_n(&ring->read_pos, readPos, __ATOMIC_RELEASE);
        __atomic_add_fetch(&ring->read_seq, 1, __ATOMIC_RELEASE);
        std::futex_wake(&ring->read_seq, 1u << 30);
        s.playing = true;
    }
    if (produced < frames && s.playing && !ring->draining) {
        __atomic_add_fetch(&ring->underruns, 1, __ATOMIC_RELAXED);
    }
    return produced;
}

float g_acc[kMaxPeriodFrames * 2];

std::int16_t toSample(float v) {
    v *= 32768.0f;
    if (v > 32767.0f) v = 32767.0f;
    if (v < -32768.0f) v = -32768.0f;
    return static_cast<std::int16_t>(v >= 0.0f ? v + 0.5f : v - 0.5f);
}

// The mix before the master volume (what the programs play, whatever the
// volume or mute) into every loopback (IA_OP_OPEN_MONITOR: 48 kHz stereo
// float). A reader that falls a whole ring behind loses the period; it is
// counted in the ring's underruns.
void feedMonitors(std::uint32_t frames) {
    if (g_device.rate != IA_DEVICE_RATE) return;
    for (Stream& s : g_streams) {
        if (!s.used || !s.monitor) continue;
        ia_ring* ring = s.ring;
        const std::uint64_t at = ring->write_pos;
        if (at - __atomic_load_n(&ring->read_pos, __ATOMIC_ACQUIRE) + frames > ring->capacity) {
            ring->underruns = ring->underruns + 1;
            continue;
        }
        float* data = reinterpret_cast<float*>(s.data);
        for (std::uint32_t k = 0; k < frames; ++k) {
            const std::uint64_t i = (at + k) % ring->capacity;
            for (int c = 0; c < 2; ++c) {
                float v = g_acc[2 * k + c];
                data[2 * i + c] = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
            }
        }
        __atomic_store_n(&ring->write_pos, at + frames, __ATOMIC_RELEASE);
        __atomic_add_fetch(&ring->read_seq, 1, __ATOMIC_RELEASE);
        std::futex_wake(&ring->read_seq, 1);
    }
}

// One period in the device's format (mono: the average of left and right;
// more than two channels: left and right, the rest silent).
void mixPeriod(std::int16_t* out) {
    const std::uint32_t frames = g_device.periodFrames;
    for (std::uint32_t i = 0; i < frames * 2; ++i) g_acc[i] = 0.0f;
    for (Stream& s : g_streams) {
        if (s.used && !s.monitor) mixStream(s, g_acc, frames, g_device.rate);
    }
    feedMonitors(frames);
    const std::uint32_t channels = g_device.channels;
    for (std::uint32_t k = 0; k < frames; ++k) {
        std::int16_t* frame = out + k * channels;
        if (channels == 1) {
            frame[0] = toSample((g_acc[2 * k] + g_acc[2 * k + 1]) * 0.5f);
            continue;
        }
        if (g_mono) {   // both ears hear both channels
            const std::int16_t m = toSample((g_acc[2 * k] + g_acc[2 * k + 1]) * 0.5f);
            frame[0] = frame[1] = m;
        } else {
            frame[0] = toSample(g_acc[2 * k]);
            frame[1] = toSample(g_acc[2 * k + 1]);
        }
        for (std::uint32_t c = 2; c < channels; ++c) frame[c] = 0;
    }
}

void checkClients() {
    for (Stream& s : g_streams) {
        if (s.used && !zdex_process_alive(static_cast<std::uint32_t>(s.tgid))) dropStream(s, "the client exited");
    }
}

void* mixerThread(void*) {
    std::uint64_t lastLiveness = nowMs();
    std::uint64_t lastScan = 0;
    for (;;) {
        const std::uint64_t now0 = nowMs();
        if (now0 - lastScan >= kScanMs) {
            lastScan = now0;
            pthread_mutex_lock(&g_lock);
            if (scanDevices()) followOutput("the output changed");
            pthread_mutex_unlock(&g_lock);
        }
        {
            // The mixer's levels as Settings left them (four times a second).
            static std::uint64_t lastGains = 0;
            if (now0 - lastGains >= 250) {
                lastGains = now0;
                pthread_mutex_lock(&g_lock);
                refreshAppGains();
                pthread_mutex_unlock(&g_lock);
            }
        }

        pthread_mutex_lock(&g_lock);
        const bool open = g_device.open;
        const std::uint64_t handle = g_device.handle;
        const std::uint64_t written = g_device.written;
        pthread_mutex_unlock(&g_lock);

        if (!open) {
            const int seen = g_wake;
            std::futex_wait(&g_wake, seen, kScanMs * 1000000ull);
            continue;
        }

        std::AudioWaitArgs wait {};
        wait.written = written;
        wait.timeoutMs = 100;
        const std::uint64_t r = std::audio(std::AudioCommand::Wait, handle, reinterpret_cast<std::uint64_t>(&wait));

        pthread_mutex_lock(&g_lock);
        if (g_device.open && g_device.handle == handle) {
            if (isError(r) && static_cast<std::int64_t>(r) == IA_ERR_NO_DEVICE) {
                // Unplugged: carry on on the next output.
                closeDevice("unplugged");
                scanDevices();
                followOutput("unplugged");
            } else if (!isError(r)) {
                if (wait.underruns != g_device.underruns) {
                    g_device.underruns = wait.underruns;
                    if (g_lead < kMaxLead) ++g_lead;
                    log().s("device underrun ").d(g_device.underrunsBefore + wait.underruns).s(": now ")
                        .d(g_lead * 10).s(" ms ahead").end();
                }
                const std::uint64_t period = g_device.periodBytes;
                // After an underrun the kernel silenced the ring: go on from
                // where the hardware is, at the next period.
                if (wait.played > g_device.written) {
                    g_device.written = wait.played + period - wait.played % period;
                }
                while (g_device.written + period <= wait.played + static_cast<std::uint64_t>(g_lead) * period) {
                    mixPeriod(reinterpret_cast<std::int16_t*>(g_device.ring + g_device.written % g_device.ringBytes));
                    g_device.written += period;
                }
            }
        }
        const std::uint64_t now = nowMs();
        if (now - lastLiveness >= kLivenessMs) {
            lastLiveness = now;
            checkClients();
        }
        if (streamCount()) {
            g_device.lastBusyMs = now;
        } else if (g_device.open && now - g_device.lastBusyMs >= kIdleCloseMs) {
            closeDevice("idle");
        }
        pthread_mutex_unlock(&g_lock);
    }
    return nullptr;
}

// ---- Requests ---------------------------------------------------------------------

void fillState(ia_reply& reply) {
    reply.master_volume = g_master;
    reply.master_mute = g_masterMute ? 1 : 0;
    reply.device_rate = g_device.open ? g_device.rate : 48000;
    reply.has_device = pickOutput() >= 0 ? 1 : 0;
    reply.device_open = g_device.open ? 1 : 0;
    reply.streams = streamCount();
    reply.latency_frames = g_lead * (g_device.open ? g_device.periodFrames : 480);
    reply.underruns = static_cast<std::uint32_t>(g_device.underrunsBefore + g_device.underruns);
    const int output = g_device.open ? g_device.index : pickOutput();
    reply.device = output < 0 ? IA_KEEP : static_cast<std::uint32_t>(output);
    reply.device_auto = g_choice < 0 ? 1 : 0;
    if (output >= 0) {
        std::AudioDeviceInfo info {};
        if (!isError(std::audio(std::AudioCommand::Info, static_cast<std::uint64_t>(output),
                                reinterpret_cast<std::uint64_t>(&info)))) {
            reply.jacks = info.jacks;
        }
    }
}

void openStream(const ia_request& request, std::uint32_t senderPid, ia_reply& reply) {
    if (request.rate < 8000 || request.rate > 192000 || request.channels < 1 || request.channels > 2 ||
        (request.format != IA_FORMAT_S16 && request.format != IA_FORMAT_F32)) {
        reply.status = IA_ERR_INVALID;
        return;
    }
    std::uint32_t frames = request.frames ? request.frames : request.rate / 5;
    if (frames < 1024) frames = 1024;
    if (frames > request.rate * 2) frames = request.rate * 2;
    Stream* slot = nullptr;
    for (Stream& s : g_streams) {
        if (!s.used) {
            slot = &s;
            break;
        }
    }
    if (!slot) {
        reply.status = IA_ERR_BUSY;
        return;
    }
    const bool monitor = request.op == IA_OP_OPEN_MONITOR;
    const int opened = monitor ? IA_OK : openDevice();   // a loopback alone keeps no device open
    if (opened != IA_OK) {
        reply.status = opened;
        return;
    }
    const std::uint32_t frameBytes = request.channels * (request.format == IA_FORMAT_F32 ? 4 : 2);
    const std::uint64_t bytes = IA_RING_DATA_OFFSET + static_cast<std::uint64_t>(frames) * frameBytes;
    const std::Handle shm = std::shared_alloc(bytes);
    void* mapped = shm == kFail ? nullptr : std::shared_map(shm);
    if (!mapped || mapped == reinterpret_cast<void*>(kFail)) {
        if (shm != kFail) std::shared_free(shm);
        reply.status = IA_ERR_NO_MEMORY;
        return;
    }
    // The client's own handle to it.
    const std::uint64_t granted = std::shared_grant(shm, senderPid);
    if (isError(granted)) {
        std::shared_free(shm);
        reply.status = IA_ERR_NO_MEMORY;
        return;
    }
    ia_ring* ring = static_cast<ia_ring*>(mapped);
    std::memset(ring, 0, IA_RING_DATA_OFFSET);
    ring->version = IA_VERSION;
    ring->rate = request.rate;
    ring->channels = request.channels;
    ring->format = request.format;
    ring->frame_bytes = frameBytes;
    ring->capacity = frames;
    ring->data_offset = IA_RING_DATA_OFFSET;
    __atomic_store_n(&ring->magic, IA_RING_MAGIC, __ATOMIC_RELEASE);

    std::memset(slot, 0, sizeof(*slot));
    slot->used = true;
    slot->id = g_nextId++;
    slot->tgid = request.tgid ? request.tgid : senderPid;
    slot->shm = shm;
    slot->ring = ring;
    slot->data = static_cast<std::uint8_t*>(mapped) + IA_RING_DATA_OFFSET;
    slot->gain = 1.0f;
    slot->monitor = monitor;
    if (!monitor) appNameOf(slot->tgid, slot->app, sizeof(slot->app));
    slot->appGain = appGainOf(slot->app);
    publishPlaying();
    reply.status = IA_OK;
    reply.stream = slot->id;
    reply.ring_handle = granted;
    reply.ring_bytes = static_cast<std::uint32_t>(bytes);
    log().s(monitor ? "loopback " : "stream ").d(slot->id).s(" of ").d(slot->tgid).s(": ").d(request.rate).s(" Hz, ").d(request.channels)
        .s(request.format == IA_FORMAT_F32 ? " ch f32, " : " ch s16, ").d(frames).s(" frames").end();
    __atomic_add_fetch(&g_wake, 1, __ATOMIC_RELEASE);
    std::futex_wake(&g_wake, 1);
}

void handleRequest(const std::IPCMessage& message, ia_reply& reply) {
    ia_request request {};
    if (message.size < sizeof(request)) {
        reply.status = IA_ERR_INVALID;
        return;
    }
    std::memcpy(&request, message.data, sizeof(request));
    if (request.version != IA_VERSION) {
        reply.status = IA_ERR_INVALID;
        return;
    }
    pthread_mutex_lock(&g_lock);
    switch (request.op) {
    case IA_OP_HELLO:
    case IA_OP_GET_STATE:
        reply.status = IA_OK;
        break;
    case IA_OP_OPEN:
        openStream(request, message.senderPID, reply);
        break;
    case IA_OP_OPEN_MONITOR: {
        ia_request loop = request;
        loop.rate = IA_DEVICE_RATE;
        loop.channels = 2;
        loop.format = IA_FORMAT_F32;
        loop.frames = request.frames ? request.frames : IA_DEVICE_RATE;   // 1 s
        openStream(loop, message.senderPID, reply);
        break;
    }
    case IA_OP_CLOSE: {
        Stream* s = findStream(request.stream);
        if (s) {
            const std::uint64_t underruns = s->ring->underruns;
            dropStream(*s, "closed by the client");
            reply.underruns = static_cast<std::uint32_t>(underruns);
        }
        reply.status = s ? IA_OK : IA_ERR_INVALID;
        break;
    }
    case IA_OP_STREAM_VOLUME: {
        Stream* s = findStream(request.stream);
        if (s) s->gain = request.mute ? 0.0f : static_cast<float>(request.volume > 65536 ? 65536 : request.volume) / 65536.0f;
        reply.status = s ? IA_OK : IA_ERR_INVALID;
        break;
    }
    case IA_OP_SET_LATENCY: {
        // In ms, rounded up to periods; 0 goes back to the default.
        std::uint32_t lead = request.frames ? (request.frames + 9) / 10 : kDefaultLead;
        if (lead < 2) lead = 2;
        if (lead > kMaxLead) lead = kMaxLead;
        g_lead = lead;
        log().s("latency ").d(g_lead * 10).s(" ms").end();
        is_set_int("sound.latency-ms", static_cast<long>(g_lead * 10));   // kept (settings-manager)
        reply.status = IA_OK;
        break;
    }
    case IA_OP_SET_DEVICE:
        // IA_KEEP: auto; else a device slot that is there now.
        scanDevices();
        if (request.stream == IA_KEEP) {
            g_choice = -1;
            reply.status = IA_OK;
        } else if (presentAt(static_cast<int>(request.stream))) {
            g_choice = static_cast<int>(request.stream);
            reply.status = IA_OK;
        } else {
            reply.status = IA_ERR_NO_DEVICE;
            break;
        }
        log().s("output: ").s(g_choice < 0 ? "auto, " : "").s(labelOf(pickOutput())).end();
        is_set("sound.output", g_choice < 0 ? "auto" : labelOf(g_choice));
        followOutput("switched");
        break;
    case IA_OP_SET_MASTER:
        if (request.volume != IA_KEEP) g_master = request.volume > 100 ? 100 : request.volume;
        if (request.mute != IA_KEEP) g_masterMute = request.mute != 0;
        applyMaster();
        is_set_int("sound.volume", static_cast<long>(g_master));
        is_set_int("sound.mute", g_masterMute ? 1 : 0);
        log().s("master ").d(g_master).s(g_masterMute ? "% muted" : "%").end();
        reply.status = IA_OK;
        break;
    default:
        reply.status = IA_ERR_INVALID;
        break;
    }
    fillState(reply);
    pthread_mutex_unlock(&g_lock);
}

// What was set before the last restart (settings-manager): the master
// volume and mute, the latency, and the output chosen by its name.
void restoreSettings() {
    const long volume = is_get_int("sound.volume", -1);
    if (volume >= 0) g_master = volume > 100 ? 100 : static_cast<std::uint32_t>(volume);
    g_masterMute = is_get_int("sound.mute", 0) != 0;
    const long latency = is_get_int("sound.latency-ms", 0);
    if (latency > 0) {
        std::uint32_t lead = static_cast<std::uint32_t>((latency + 9) / 10);
        g_lead = lead < 2 ? 2 : lead > kMaxLead ? kMaxLead : lead;
    }
    char output[IS_VALUE_MAX] = {};
    if (is_get("sound.output", output, sizeof(output)) > 0 && std::strcmp(output, "auto") != 0) {
        for (std::uint32_t i = 0; i < g_knownCount; ++i) {
            if (g_known[i].present && std::strcmp(g_known[i].info.label, output) == 0) {
                g_choice = static_cast<int>(i);
            }
        }
    }
    log().s("restored: master ").d(g_master).s(g_masterMute ? "% muted" : "%").s(", latency ").d(g_lead * 10)
        .s(" ms, output ").s(g_choice < 0 ? "auto" : output).end();
}

} // namespace

int main(int, char**) {
    const std::Handle queue = std::queue_create();
    if (queue == kFail || std::service_register(IA_SERVICE, queue) == kFail) {
        log().s("cannot register the service").end();
        return 1;
    }
    scanDevices();
    restoreSettings();
    const int output = pickOutput();
    if (output >= 0) {
        log().s("ready: output ").d(static_cast<std::uint64_t>(output)).s(" ").s(g_known[output].info.label)
            .s(" (").s(g_known[output].info.name).s("), master ").d(g_master).s("%").end();
    } else {
        log().s("ready: no audio device").end();
    }

    pthread_t mixer;
    if (pthread_create(&mixer, nullptr, mixerThread, nullptr) != 0) {
        log().s("cannot start the mixer thread").end();
        return 1;
    }

    for (;;) {
        std::IPCMessage message {};
        if (std::queue_receive(queue, &message, true) == kFail) {
            log().s("queue_receive failed").end();
            return 1;
        }
        if ((message.flags & std::IPC_MESSAGE_REQUEST) == 0) continue;
        ia_reply reply {};
        handleRequest(message, reply);
        std::queue_reply(queue, message.id, &reply, sizeof(reply));
    }
}
