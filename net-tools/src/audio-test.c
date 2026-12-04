// audio-test: plays test signals on the first audio device through the
// root-only AudioTest syscall (181), for the audio suite
// (tools/run-audio-suite.sh), whose host side checks the captured WAV with
// tools/audio-suite/analyze.py. The signals here and the checks there must
// agree, so change them together.
//
//   audio-test info                          the device and the stream Play uses
//   audio-test tone [HZ=997] [SECS=1] [AMP=0.5]   the same sine on both channels
//   audio-test stereo                        0.5 s 440 Hz left, 0.2 s zeros, 0.5 s 880 Hz right
//   audio-test sweep [SECS=2]                log sweep 100 Hz -> 10 kHz, both channels
//   audio-test counter [SECS=5]              frame counter (bit-exact: catches lost or repeated frames)
//   audio-test levels                        997 Hz at 0.5, 0.25, 0.125, 0.0625 with 0.1 s zeros between
//
// The stream-* modes play through the Audio syscall (182) instead, as
// audio-manager does: the device's ring mapped here, written ahead of the
// hardware, Wait between periods.
//
//   audio-test stream-counter [SECS=3]       the frame counter
//   audio-test stream-volume STEP            997 Hz at 0.5 for 1 s at hardware volume STEP
//   audio-test stream-mute                   the same tone with the hardware mute on (silence)
//   audio-test stream-underrun               a muted tone whose writer stops for 300 ms (must underrun)
//   audio-test volume STEP|max [mute]        sets the hardware volume (it stays set)
//
// The stream is always 48000 Hz, 16-bit, stereo, interleaved. Every signal is
// wrapped in 100 ms of zeros on each side so the host can cut the capture into
// segments at the silences.
//
// HOST_TEST builds it for the host: Play appends the PCM to the file named by
// AUDIO_TEST_OUT instead, so the generator can be checked against analyze.py.
#include <errno.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { kRate = 48000, kChannels = 2, kPadFrames = kRate / 10 };
enum { kSysAudioTest = 181, kAudioInfo = 0, kAudioPlay = 1 };
enum { kSysClose = 6, kSysAudio = 182 };
enum { kOpInfo = 0, kOpOpen = 1, kOpStart = 2, kOpStop = 3, kOpWait = 4, kOpSetVolume = 5 };
enum { kPeriodBytes = 1920 };

// Mirror include/cpu/syscall/syscall.hpp's AudioDeviceInfo, AudioOpenArgs, AudioWaitArgs.
struct audio_device_info {
    char name[32];
    uint32_t rate, channels, bits, busy;
    uint32_t volume_steps;
    int32_t volume_step_cdb;
    uint32_t volume_zero_step, has_mute, volume_step, muted, jacks, present;
    char label[64];
    uint32_t index, reserved;
};
_Static_assert(sizeof(struct audio_device_info) == 152, "AudioDeviceInfo is shared with the kernel");
struct audio_open_args {
    uint32_t period_bytes, periods, rate, channels;
    uint64_t handle, ring;
    uint32_t ring_bytes, reserved;
};
_Static_assert(sizeof(struct audio_open_args) == 40, "AudioOpenArgs is shared with the kernel");
struct audio_wait_args {
    uint64_t written, timeout_ms, jack_events;
    uint64_t played, periods, underruns, jack_events_now;
    uint32_t jacks, running;
};
_Static_assert(sizeof(struct audio_wait_args) == 64, "AudioWaitArgs is shared with the kernel");

// Mirrors struct AudioTestResult in include/cpu/syscall/syscall.hpp.
struct audio_test_result {
    uint64_t frames_played;   // frames of our PCM the device read
    uint64_t interrupts;      // period interrupts during the play
    uint64_t underruns;       // times the hardware passed what was written
    uint64_t elapsed_us;      // start .. stop
    uint32_t rate, channels, bits, period_bytes, periods, ring_bytes;
    char device[32];
    uint64_t wakes;           // period interrupts that woke the kernel's writer
};
_Static_assert(sizeof(struct audio_test_result) == 96, "AudioTestResult is shared with the kernel");

#ifndef HOST_TEST
// num in rax, arguments in rbx, r10, rdx, r8, r9; -errno on failure.
static long raw_syscall(long nr, long command, long a, long b, long c, long d) {
    long r;
    register long rbx __asm__("rbx") = command;
    register long r10 __asm__("r10") = a;
    register long rdx __asm__("rdx") = b;
    register long r8 __asm__("r8") = c;
    register long r9 __asm__("r9") = d;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(nr), "r"(rbx), "r"(r10), "r"(rdx), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
static long audio_syscall(long command, long a, long b, long c, long d) {
    return raw_syscall(kSysAudioTest, command, a, b, c, d);
}
static long audio_op(long op, long a, long b, long c) { return raw_syscall(kSysAudio, op, a, b, c, 0); }
#else
// The host stand-in: the PCM goes to a file, as if the device had read all of it.
static long audio_syscall(long command, long a, long b, long c, long d) {
    (void)d;
    struct audio_test_result* out = (struct audio_test_result*)(command == kAudioInfo ? a : c);
    memset(out, 0, sizeof(*out));
    out->rate = kRate;
    out->channels = kChannels;
    out->bits = 16;
    out->period_bytes = 1920;
    out->periods = 8;
    out->ring_bytes = 1920 * 8;
    strcpy(out->device, "host");
    if (command == kAudioInfo) return 0;
    const char* path = getenv("AUDIO_TEST_OUT");
    FILE* f = fopen(path ? path : "audio-test.pcm", "ab");
    if (!f || fwrite((const void*)a, 1, (size_t)b, f) != (size_t)b) return -EIO;
    fclose(f);
    out->frames_played = (uint64_t)b / 4;
    out->interrupts = (uint64_t)b / 1920;
    out->wakes = out->interrupts;
    out->elapsed_us = (uint64_t)b * 1000000 / (kRate * 4);
    return 0;
}
#endif

static int16_t* pcm;          // interleaved L, R
static size_t pcm_frames;     // frames written so far
static size_t pcm_capacity;   // frames allocated

// Room for `frames` more; the buffer is sized up front, so this only checks.
static int16_t* take(size_t frames) {
    if (pcm_frames + frames > pcm_capacity) {
        fprintf(stderr, "audio-test: internal error: signal longer than planned\n");
        exit(1);
    }
    int16_t* p = pcm + pcm_frames * kChannels;
    pcm_frames += frames;
    return p;
}

static size_t frames_of(double seconds) { return (size_t)lrint(seconds * kRate); }

static void zeros(double seconds) {
    size_t n = frames_of(seconds);
    memset(take(n), 0, n * kChannels * sizeof(int16_t));
}

static int16_t sine_sample(double amp, double phase) { return (int16_t)lrint(amp * 32767.0 * sin(phase)); }

// A sine from phase 0; mask bit 0 = left, bit 1 = right (the other side stays 0).
static void sine(double hz, double seconds, double amp, int mask) {
    size_t n = frames_of(seconds);
    int16_t* p = take(n);
    for (size_t i = 0; i < n; i++) {
        // From the frame number rather than an accumulator: no drift over long tones.
        int16_t s = sine_sample(amp, 2.0 * M_PI * hz * (double)i / kRate);
        p[2 * i] = (mask & 1) ? s : 0;
        p[2 * i + 1] = (mask & 2) ? s : 0;
    }
}

// Exponential sweep with a continuous phase: frame i plays f0 * (f1/f0)^(i/n).
static void sweep(double f0, double f1, double seconds, double amp) {
    size_t n = frames_of(seconds);
    int16_t* p = take(n);
    double phase = 0.0;
    for (size_t i = 0; i < n; i++) {
        int16_t s = sine_sample(amp, phase);
        p[2 * i] = s;
        p[2 * i + 1] = s;
        double f = f0 * pow(f1 / f0, (double)i / (double)n);
        phase = fmod(phase + 2.0 * M_PI * f / kRate, 2.0 * M_PI);
    }
}

// Frame n: m = n + 4096 (so the counter never looks like silence), left the
// low 15 bits, right the next 15. Any lost, repeated or changed frame shows.
static void counter(double seconds) {
    size_t n = frames_of(seconds);
    int16_t* p = take(n);
    for (size_t i = 0; i < n; i++) {
        uint32_t m = (uint32_t)i + 4096;
        p[2 * i] = (int16_t)(m & 0x7FFF);
        p[2 * i + 1] = (int16_t)((m >> 15) & 0x7FFF);
    }
}

static const char* errno_name(long e) {
    switch (e) {
    case EPERM: return "EPERM";
    case EINTR: return "EINTR";
    case EIO: return "EIO";
    case ENOMEM: return "ENOMEM";
    case EFAULT: return "EFAULT";
    case EBUSY: return "EBUSY";
    case ENODEV: return "ENODEV";
    case EINVAL: return "EINVAL";
    case ENOSYS: return "ENOSYS";
    case ETIMEDOUT: return "ETIMEDOUT";
    default: break;
    }
    static char other[32];
    snprintf(other, sizeof(other), "error %ld", e);
    return other;
}

struct stream_report {
    uint64_t frames;       // frames of the PCM the hardware read
    uint64_t ms;
    uint64_t periods;
    uint64_t underruns;
};

#ifndef HOST_TEST
// Writes the stream's bytes [*written, limit) into the ring (wrapping at its
// end, never past a period boundary in one go): the PCM where there is some,
// zeros past its end.
static void write_until(uint8_t* ring, uint64_t ring_bytes, uint64_t period, const int16_t* data, uint64_t bytes,
                        uint64_t* written, uint64_t limit) {
    while (*written < limit) {
        const uint64_t at = *written;
        const uint64_t off = at % ring_bytes;
        uint64_t n = period - at % period;
        if (n > ring_bytes - off) n = ring_bytes - off;
        uint64_t have = at < bytes ? bytes - at : 0;
        if (have > n) have = n;
        if (have) memcpy(ring + off, (const uint8_t*)data + at, have);
        if (have < n) memset(ring + off + have, 0, n - have);
        *written = at + n;
    }
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
#endif

// Plays the PCM through the Audio syscall as audio-manager will: the ring is
// mapped here; keep it written a period short of full ahead of what the
// hardware has played, Wait between periods. volume_step < 0 keeps the
// device's volume; with one (or mute), the old setting comes back afterwards.
// pause_at/pause_ms make the writer stop for a while (to provoke an underrun).
static long stream_play(const int16_t* data, uint64_t bytes, long volume_step, int mute, uint64_t pause_at,
                        unsigned pause_ms, struct stream_report* report) {
    memset(report, 0, sizeof(*report));
#ifdef HOST_TEST
    (void)volume_step; (void)pause_at; (void)pause_ms;
    report->frames = bytes / 4;
    report->periods = bytes / kPeriodBytes;
    if (mute) return 0;   // the device plays zeros: nothing reaches the capture
    const char* path = getenv("AUDIO_TEST_OUT");
    FILE* f = fopen(path ? path : "audio-test.pcm", "ab");
    if (!f || fwrite(data, 1, (size_t)bytes, f) != (size_t)bytes) return -EIO;
    fclose(f);
    return 0;
#else
    struct audio_device_info info;
    long r = audio_op(kOpInfo, 0, (long)&info, 0);
    if (r < 0) return r;
    struct audio_open_args open_args;
    memset(&open_args, 0, sizeof(open_args));
    r = audio_op(kOpOpen, 0, (long)&open_args, 0);
    if (r < 0) return r;
    const long handle = (long)open_args.handle;
    uint8_t* ring = (uint8_t*)(uintptr_t)open_args.ring;
    const uint64_t ring_bytes = open_args.ring_bytes;
    const uint64_t period = open_args.period_bytes;
    const int set_volume = volume_step >= 0 || mute;
    long status = 0;
    if (set_volume) {
        const long step = volume_step >= 0 ? volume_step : (long)info.volume_step;
        status = audio_op(kOpSetVolume, handle, step, mute);
    }

    uint64_t written = 0;
    struct audio_wait_args w;
    memset(&w, 0, sizeof(w));
    if (status == 0) {
        write_until(ring, ring_bytes, period, data, bytes, &written, ring_bytes);
        status = audio_op(kOpStart, handle, (long)written, 0);
    }
    const uint64_t tail = 4 * period;
    int paused = pause_ms == 0;
    const uint64_t t0 = now_ms();
    uint64_t periods = 0;   // as of the last Wait while running (Stop resets the count)
    while (status == 0) {
        w.written = written;
        w.timeout_ms = 200;
        const long rw = audio_op(kOpWait, handle, (long)&w, 0);
        if (rw < 0) {
            status = rw;
            break;
        }
        periods = w.periods;
        // After an underrun the kernel silenced the ring: carry on from where
        // the hardware is, from the next period.
        if (w.played > written) written = w.played + period - w.played % period;
        if (w.played >= bytes + tail) break;
        if (!paused && written >= pause_at) {
            usleep(pause_ms * 1000u);
            paused = 1;
            continue;
        }
        write_until(ring, ring_bytes, period, data, bytes, &written, w.played + ring_bytes - period);
    }
    audio_op(kOpStop, handle, 0, 0);
    report->ms = now_ms() - t0;
    w.timeout_ms = 0;
    if (audio_op(kOpWait, handle, (long)&w, 0) == 0) report->underruns = w.underruns;
    report->periods = periods;
    report->frames = (w.played < bytes ? w.played : bytes) / 4;
    if (set_volume) audio_op(kOpSetVolume, handle, (long)info.volume_step, (long)info.muted);
    raw_syscall(kSysClose, handle, 0, 0, 0, 0);
    munmap(ring, (size_t)((ring_bytes + 4095) & ~(uint64_t)4095));
    return status;
#endif
}

static int usage(void) {
    fprintf(stderr,
            "usage: audio-test info\n"
            "       audio-test tone [HZ=997] [SECS=1] [AMP=0.5]\n"
            "       audio-test stereo\n"
            "       audio-test sweep [SECS=2]\n"
            "       audio-test counter [SECS=5]\n"
            "       audio-test levels\n"
            "       audio-test stream-counter [SECS=3]\n"
            "       audio-test stream-volume STEP\n"
            "       audio-test stream-mute\n"
            "       audio-test stream-underrun\n"
            "       audio-test volume STEP|max [mute]\n");
    return 2;
}

// A positive number argument, or the default when it is absent.
static int arg_number(int argc, char** argv, int index, double fallback, double max, double* out) {
    if (index >= argc) {
        *out = fallback;
        return 1;
    }
    char* end = NULL;
    double v = strtod(argv[index], &end);
    if (end == argv[index] || *end != '\0' || !(v > 0.0) || v > max) return 0;
    *out = v;
    return 1;
}

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    const char* mode = argv[1];
    struct audio_test_result result;
    memset(&result, 0, sizeof(result));

    if (strcmp(mode, "info") == 0) {
        if (argc != 2) return usage();
        long r = audio_syscall(kAudioInfo, (long)&result, 0, 0, 0);
        if (r < 0) {
            printf("audio-test: info failed: %s\n", errno_name(-r));
            return 1;
        }
        result.device[sizeof(result.device) - 1] = '\0';
        printf("audio-test: device %s, %u Hz, %u ch, %u-bit, period %u B x %u\n", result.device, result.rate,
               result.channels, result.bits, result.period_bytes, result.periods);
#ifndef HOST_TEST
        struct audio_device_info info;
        r = audio_op(kOpInfo, 0, (long)&info, 0);
        if (r < 0) {
            printf("audio-test: Audio info failed: %s\n", errno_name(-r));
            return 1;
        }
        info.name[sizeof(info.name) - 1] = '\0';
        printf("audio-test: %s volume %u steps of %d.%02d dB, 0 dB at %u, now %u%s; jacks:%s%s%s\n", info.name,
               info.volume_steps, info.volume_step_cdb / 100, info.volume_step_cdb % 100, info.volume_zero_step,
               info.volume_step, info.muted ? " muted" : "", (info.jacks & 1) ? " headphone" : "",
               (info.jacks & 2) ? " line-out" : "", info.jacks ? "" : " none");
#endif
        return 0;
    }

    // Sets the first device's hardware volume (it stays after the program):
    // the audio suite's USB configuration plays at the top step, which is
    // QEMU usb-audio's unity gain.
    if (strcmp(mode, "volume") == 0) {
        if (argc < 3 || argc > 4 || (argc == 4 && strcmp(argv[3], "mute") != 0)) return usage();
#ifndef HOST_TEST
        struct audio_device_info info;
        long r = audio_op(kOpInfo, 0, (long)&info, 0);
        if (r < 0) {
            printf("audio-test: Audio info failed: %s\n", errno_name(-r));
            return 1;
        }
        long step = 0;
        if (strcmp(argv[2], "max") == 0) {
            step = info.volume_steps ? (long)info.volume_steps - 1 : 0;
        } else {
            char* end = NULL;
            step = strtol(argv[2], &end, 10);
            if (end == argv[2] || *end != '\0' || step < 0) return usage();
        }
        const int mute = argc == 4;
        struct audio_open_args open_args;
        memset(&open_args, 0, sizeof(open_args));
        r = audio_op(kOpOpen, 0, (long)&open_args, 0);
        if (r < 0) {
            printf("audio-test: volume: open failed: %s\n", errno_name(-r));
            return 1;
        }
        r = audio_op(kOpSetVolume, (long)open_args.handle, step, mute);
        raw_syscall(kSysClose, (long)open_args.handle, 0, 0, 0, 0);
        munmap((void*)(uintptr_t)open_args.ring, (size_t)((open_args.ring_bytes + 4095) & ~(uint64_t)4095));
        if (r < 0) {
            printf("audio-test: volume failed: %s\n", errno_name(-r));
            return 1;
        }
        info.name[sizeof(info.name) - 1] = '\0';
        printf("audio-test: %s volume step %ld of %u%s\n", info.name, step, info.volume_steps, mute ? ", muted" : "");
#endif
        return 0;
    }

    // Plan the length first, then fill one buffer: 100 ms zeros + signal + 100 ms zeros.
    double hz = 997, secs = 1, amp = 0.5, signal_secs;
    long volume_step = -1;
    if (strcmp(mode, "tone") == 0) {
        if (argc > 5 || !arg_number(argc, argv, 2, 997, 23999, &hz) || !arg_number(argc, argv, 3, 1, 600, &secs) ||
            !arg_number(argc, argv, 4, 0.5, 1.0, &amp))
            return usage();
        signal_secs = secs;
    } else if (strcmp(mode, "stereo") == 0) {
        if (argc != 2) return usage();
        signal_secs = 0.5 + 0.2 + 0.5;
    } else if (strcmp(mode, "sweep") == 0) {
        if (argc > 3 || !arg_number(argc, argv, 2, 2, 600, &secs)) return usage();
        signal_secs = secs;
    } else if (strcmp(mode, "counter") == 0) {
        // 600 s keeps m below 2^30, so right's 15 bits never wrap either.
        if (argc > 3 || !arg_number(argc, argv, 2, 5, 600, &secs)) return usage();
        signal_secs = secs;
    } else if (strcmp(mode, "levels") == 0) {
        if (argc != 2) return usage();
        signal_secs = 4 * 0.4 + 3 * 0.1;
    } else if (strcmp(mode, "stream-counter") == 0) {
        if (argc > 3 || !arg_number(argc, argv, 2, 3, 600, &secs)) return usage();
        signal_secs = secs;
    } else if (strcmp(mode, "stream-volume") == 0) {
        double step;
        if (argc != 3 || !arg_number(argc, argv, 2, 0, 127, &step)) return usage();
        volume_step = (long)step;
        signal_secs = 1;
    } else if (strcmp(mode, "stream-mute") == 0 || strcmp(mode, "stream-underrun") == 0) {
        if (argc != 2) return usage();
        signal_secs = 1;
    } else {
        return usage();
    }
    pcm_capacity = 2 * kPadFrames + frames_of(signal_secs) + 16;   // + rounding of the pieces
    pcm = calloc(pcm_capacity * kChannels, sizeof(int16_t));
    if (!pcm) {
        printf("audio-test: %s failed: out of memory\n", mode);
        return 1;
    }

    zeros(0.1);
    if (strcmp(mode, "tone") == 0) {
        sine(hz, secs, amp, 3);
    } else if (strcmp(mode, "stereo") == 0) {
        sine(440, 0.5, 0.5, 1);
        zeros(0.2);
        sine(880, 0.5, 0.5, 2);
    } else if (strcmp(mode, "sweep") == 0) {
        sweep(100, 10000, secs, 0.5);
    } else if (strcmp(mode, "counter") == 0 || strcmp(mode, "stream-counter") == 0) {
        counter(secs);
    } else if (strncmp(mode, "stream-", 7) == 0) {
        sine(997, 1, 0.5, 3);
    } else {
        static const double levels[4] = {0.5, 0.25, 0.125, 0.0625};
        for (int i = 0; i < 4; i++) {
            if (i) zeros(0.1);
            sine(997, 0.4, levels[i], 3);
        }
    }
    zeros(0.1);

    if (strncmp(mode, "stream-", 7) == 0) {
        const int mute = strcmp(mode, "stream-mute") == 0 || strcmp(mode, "stream-underrun") == 0;
        const int underrun = strcmp(mode, "stream-underrun") == 0;
        struct stream_report rep;
        const uint64_t bytes = (uint64_t)pcm_frames * kChannels * sizeof(int16_t);
        const long rs = stream_play(pcm, bytes, volume_step, mute, underrun ? bytes * 3 / 10 : 0,
                                    underrun ? 300 : 0, &rep);
        if (rs < 0) {
            printf("audio-test: %s failed: %s\n", mode, errno_name(-rs));
            return 1;
        }
        printf("audio-test: %s played %llu frames in %llu ms, %llu periods, %llu underruns\n", mode,
               (unsigned long long)rep.frames, (unsigned long long)rep.ms, (unsigned long long)rep.periods,
               (unsigned long long)rep.underruns);
        if (underrun) return rep.underruns > 0 ? 0 : 1;
        return rep.frames == pcm_frames && rep.underruns == 0 ? 0 : 1;
    }

    long r = audio_syscall(kAudioPlay, (long)pcm, (long)(pcm_frames * kChannels * sizeof(int16_t)), (long)&result, 0);
    if (r < 0) {
        printf("audio-test: %s failed: %s\n", mode, errno_name(-r));
        return 1;
    }
    printf("audio-test: %s played %llu frames in %llu ms, %llu interrupts, %llu wakes, %llu underruns\n", mode,
           (unsigned long long)result.frames_played, (unsigned long long)(result.elapsed_us / 1000),
           (unsigned long long)result.interrupts, (unsigned long long)result.wakes,
           (unsigned long long)result.underruns);
    // The device must have played every frame we passed (frames an underrun
    // replaced with stale data do not count); the line above says how many.
    return result.frames_played == pcm_frames ? 0 : 1;
}
