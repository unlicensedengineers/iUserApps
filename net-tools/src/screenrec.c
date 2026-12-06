/* screenrec: records the screen (or one window) with the sound every program
 * plays to an MP4 file: H.264 (OpenH264) and AAC through the system FFmpeg.
 * The frames come from a capture session (<instantos/capture.h>), the sound
 * from audio-manager's loopback (<instantos/audio.h>, ia_open_monitor).
 *
 *   screenrec [-o FILE.mp4] [-f FPS] [-w WINDOW] [--no-audio] [--no-cursor]
 *             [-b KBITS] [-t SECONDS]
 *
 * The file is ~/Videos/recording_YYYY-MM-DD_HH-MM-SS.mp4 unless -o says
 * otherwise. It stops on SIGINT/SIGTERM (Win+Alt+R again, the compositor's
 * Stop), after -t seconds, or when the capture session ends (the taskbar's
 * Stop, the window closed), and finishes the file first. The compositor
 * starts it for Win+Alt+R (without asking: the user pressed the keys) and
 * follows its lines on stdout:
 *   @recording PATH WIDTHxHEIGHT FPS audio|no-audio
 *   @saved PATH SECONDS BYTES FRAMES
 *   @error TEXT
 * Exit 0 when the file was saved, 2 when the user said no, 1 otherwise. */
#include <instantos/audio.h>
#include <instantos/capture.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static int g_console = -1;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void say(const char* format, ...) {
    char line[600];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line, sizeof(line) - 1, format, args);
    va_end(args);
    if (n < 0) return;
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    fwrite(line, 1, (size_t)n, stdout);
    fflush(stdout);
    if (g_console < 0) g_console = open("/dev/console", O_WRONLY);
    if (g_console >= 0) {
        write(g_console, "[screenrec] ", 12);
        write(g_console, line, (size_t)n);
    }
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int make_dirs(const char* path) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s", path);
    for (char* p = dir + 1; *p; ++p) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(dir, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    return 0;
}

static void default_path(char* out, size_t size) {
    const char* home = getenv("HOME");
    if (!home || !*home) home = "/root";
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    char stamp[64];
    strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &tm);
    snprintf(out, size, "%s/Videos/recording_%s.mp4", home, stamp);
    for (int n = 2; access(out, F_OK) == 0 && n < 100; ++n) {
        snprintf(out, size, "%s/Videos/recording_%s_%d.mp4", home, stamp, n);
    }
}

typedef struct Recorder {
    AVFormatContext* fmt;
    AVCodecContext* venc;
    AVCodecContext* aenc;
    AVStream* vst;
    AVStream* ast;
    AVFrame* vframe;
    AVFrame* aframe;
    AVPacket* pkt;
    struct SwsContext* sws;
    uint32_t width, height;     /* encoded (even) */
    int64_t last_vpts;          /* ms */
    int64_t audio_samples;      /* written so far */
    float pending[2][4096];     /* planar samples not yet a whole AAC frame */
    int pending_count;
    uint64_t frames;
} Recorder;

static int drain(Recorder* r, AVCodecContext* enc, AVStream* st) {
    for (;;) {
        int e = avcodec_receive_packet(enc, r->pkt);
        if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) return 0;
        if (e < 0) return e;
        av_packet_rescale_ts(r->pkt, enc->time_base, st->time_base);
        r->pkt->stream_index = st->index;
        e = av_interleaved_write_frame(r->fmt, r->pkt);
        if (e < 0) return e;
    }
}

static int encode_video(Recorder* r, const isc_frame* f, int64_t pts_ms) {
    if (pts_ms <= r->last_vpts) pts_ms = r->last_vpts + 1;
    r->last_vpts = pts_ms;
    if (av_frame_make_writable(r->vframe) < 0) return -1;
    /* A window resized: scaled to the size the file started with. */
    const uint8_t* src[1] = { f->pixels };
    const int stride[1] = { (int)f->stride };
    r->sws = sws_getCachedContext(r->sws, (int)f->width, (int)f->height, AV_PIX_FMT_BGRA, (int)r->width,
                                  (int)r->height, AV_PIX_FMT_YUV420P, SWS_BILINEAR, NULL, NULL, NULL);
    if (!r->sws) return -1;
    sws_scale(r->sws, src, stride, 0, (int)f->height, r->vframe->data, r->vframe->linesize);
    r->vframe->pts = pts_ms;
    int e = avcodec_send_frame(r->venc, r->vframe);
    if (e < 0) return e;
    ++r->frames;
    return drain(r, r->venc, r->vst);
}

/* Interleaved stereo float in; whole AAC frames out. */
static int encode_audio(Recorder* r, const float* interleaved, int count) {
    const int size = r->aenc->frame_size;
    int at = 0;
    while (at < count) {
        int take = size - r->pending_count;
        if (take > count - at) take = count - at;
        for (int i = 0; i < take; ++i) {
            r->pending[0][r->pending_count + i] = interleaved ? interleaved[2 * (at + i)] : 0.0f;
            r->pending[1][r->pending_count + i] = interleaved ? interleaved[2 * (at + i) + 1] : 0.0f;
        }
        r->pending_count += take;
        at += take;
        if (r->pending_count < size) break;
        if (av_frame_make_writable(r->aframe) < 0) return -1;
        memcpy(r->aframe->data[0], r->pending[0], sizeof(float) * (size_t)size);
        memcpy(r->aframe->data[1], r->pending[1], sizeof(float) * (size_t)size);
        r->aframe->pts = r->audio_samples;
        r->audio_samples += size;
        r->pending_count = 0;
        int e = avcodec_send_frame(r->aenc, r->aframe);
        if (e < 0) return e;
        e = drain(r, r->aenc, r->ast);
        if (e < 0) return e;
    }
    return 0;
}

static const char* err_text(int e) {
    static char text[128];
    av_strerror(e, text, sizeof(text));
    return text;
}

static int open_output(Recorder* r, const char* path, uint32_t w, uint32_t h, int fps, int kbits, int audio) {
    if (avformat_alloc_output_context2(&r->fmt, NULL, "mp4", path) < 0 || !r->fmt) return -1;
    r->width = w & ~1u;
    r->height = h & ~1u;

    const AVCodec* vc = avcodec_find_encoder_by_name("libopenh264");
    if (!vc) {
        say("@error no H.264 encoder in this FFmpeg");
        return -1;
    }
    r->vst = avformat_new_stream(r->fmt, NULL);
    r->venc = avcodec_alloc_context3(vc);
    r->venc->width = (int)r->width;
    r->venc->height = (int)r->height;
    r->venc->pix_fmt = AV_PIX_FMT_YUV420P;
    r->venc->time_base = (AVRational){ 1, 1000 };
    r->venc->framerate = (AVRational){ fps, 1 };
    r->venc->gop_size = fps * 2;
    r->venc->max_b_frames = 0;
    r->venc->bit_rate = (int64_t)kbits * 1000;
    r->venc->thread_count = 2;
    if (r->fmt->oformat->flags & AVFMT_GLOBALHEADER) r->venc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_opt_set(r->venc->priv_data, "allow_skip_frames", "0", 0);
    int e = avcodec_open2(r->venc, vc, NULL);
    if (e < 0) {
        say("@error the H.264 encoder did not open: %s", err_text(e));
        return -1;
    }
    avcodec_parameters_from_context(r->vst->codecpar, r->venc);
    r->vst->time_base = r->venc->time_base;

    r->vframe = av_frame_alloc();
    r->vframe->format = AV_PIX_FMT_YUV420P;
    r->vframe->width = (int)r->width;
    r->vframe->height = (int)r->height;
    if (av_frame_get_buffer(r->vframe, 0) < 0) return -1;

    if (audio) {
        const AVCodec* ac = avcodec_find_encoder_by_name("aac");
        if (!ac) {
            say("@error no AAC encoder in this FFmpeg");
            return -1;
        }
        r->ast = avformat_new_stream(r->fmt, NULL);
        r->aenc = avcodec_alloc_context3(ac);
        r->aenc->sample_fmt = AV_SAMPLE_FMT_FLTP;
        r->aenc->sample_rate = 48000;
        av_channel_layout_default(&r->aenc->ch_layout, 2);
        r->aenc->bit_rate = 160000;
        r->aenc->time_base = (AVRational){ 1, 48000 };
        if (r->fmt->oformat->flags & AVFMT_GLOBALHEADER) r->aenc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        e = avcodec_open2(r->aenc, ac, NULL);
        if (e < 0) {
            say("@error the AAC encoder did not open: %s", err_text(e));
            return -1;
        }
        avcodec_parameters_from_context(r->ast->codecpar, r->aenc);
        r->ast->time_base = r->aenc->time_base;
        r->aframe = av_frame_alloc();
        r->aframe->format = AV_SAMPLE_FMT_FLTP;
        r->aframe->sample_rate = 48000;
        av_channel_layout_default(&r->aframe->ch_layout, 2);
        r->aframe->nb_samples = r->aenc->frame_size;
        if (av_frame_get_buffer(r->aframe, 0) < 0) return -1;
    }
    r->pkt = av_packet_alloc();
    e = avio_open(&r->fmt->pb, path, AVIO_FLAG_WRITE);
    if (e < 0) {
        say("@error cannot write %s: %s", path, err_text(e));
        return -1;
    }
    e = avformat_write_header(r->fmt, NULL);
    if (e < 0) {
        say("@error the MP4 header: %s", err_text(e));
        return -1;
    }
    return 0;
}

int main(int argc, char** argv) {
    char path[512] = {};
    int fps = 30, kbits = 0, audio = 1, cursor = 1;
    uint64_t window = 0;
    double limit = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) snprintf(path, sizeof(path), "%s", argv[++i]);
        else if (!strcmp(argv[i], "-f") && i + 1 < argc) fps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) window = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "-b") && i + 1 < argc) kbits = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-t") && i + 1 < argc) limit = atof(argv[++i]);
        else if (!strcmp(argv[i], "--no-audio")) audio = 0;
        else if (!strcmp(argv[i], "--no-cursor")) cursor = 0;
        else {
            fprintf(stderr, "usage: screenrec [-o FILE.mp4] [-f FPS] [-w WINDOW] [--no-audio] [--no-cursor] "
                            "[-b KBITS] [-t SECONDS]\n");
            return 1;
        }
    }
    if (fps < 1) fps = 1;
    if (fps > 60) fps = 60;
    if (!path[0]) default_path(path, sizeof(path));
    if (make_dirs(path) != 0) {
        say("@error cannot make the folder of %s", path);
        return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    isc_session s;
    isc_options o;
    memset(&o, 0, sizeof(o));
    o.window = window;
    o.max_fps = (uint32_t)fps;
    o.flags = cursor ? ISC_CURSOR : ISC_NO_CURSOR;
    int status = isc_open(&s, &o);
    if (status != ISC_OK) {
        say("@error capture: %s", status == ISC_ERR_DENIED ? "not allowed" : "the compositor said no");
        return status == ISC_ERR_DENIED ? 2 : 1;
    }
    isc_frame f;
    status = isc_next(&s, &f, 5000);
    if (status != ISC_OK) {
        say("@error no first frame");
        isc_close(&s);
        return 1;
    }
    ia_stream loop;
    if (audio && ia_open_monitor(&loop, 0) != IA_OK) audio = 0;
    if (!kbits) {
        /* About 0.1 bit a pixel at 30 frames a second. */
        kbits = (int)((uint64_t)f.width * f.height * (uint64_t)fps / 10000);
        if (kbits < 1000) kbits = 1000;
        if (kbits > 16000) kbits = 16000;
    }

    Recorder r;
    memset(&r, 0, sizeof(r));
    if (open_output(&r, path, f.width, f.height, fps, kbits, audio) != 0) {
        isc_close(&s);
        if (audio) ia_close(&loop);
        unlink(path);
        return 1;
    }
    say("@recording %s %ux%u %d %s", path, r.width, r.height, fps, audio ? "audio" : "no-audio");

    const uint64_t start = now_ns();
    int failed = 0;
    if (encode_video(&r, &f, 0) < 0) failed = 1;
    isc_release(&s);
    static float samples[2 * 4800];
    const char* why = "stopped";
    while (!g_stop && !failed) {
        const uint64_t t = now_ns();
        if (limit > 0 && (double)(t - start) / 1e9 >= limit) break;
        status = isc_next(&s, &f, 20);
        if (status == ISC_OK) {
            if (encode_video(&r, &f, (int64_t)((f.time_ns > start ? f.time_ns - start : 0) / 1000000ull)) < 0) {
                failed = 1;
            }
            isc_release(&s);
        } else if (status == ISC_ERR_ENDED) {
            why = "the capture ended";
            break;
        }
        if (audio) {
            long got;
            while ((got = ia_read(&loop, samples, 4800, 0)) > 0) {
                if (encode_audio(&r, samples, (int)got) < 0) failed = 1;
            }
            /* Nothing plays (or no device): silence, by the clock, so sound
             * and picture stay together; a loopback 100 ms late is filled. */
            const int64_t due = (int64_t)((now_ns() - start) * 48ull / 1000000ull);
            const int64_t have = r.audio_samples + r.pending_count;
            if (due - have > 4800) {
                const int64_t gap = due - have - 2400;
                for (int64_t done = 0; done < gap && !failed;) {
                    const int n = gap - done > 4800 ? 4800 : (int)(gap - done);
                    if (encode_audio(&r, NULL, n) < 0) failed = 1;
                    done += n;
                }
            }
        }
    }
    /* The last picture held to the end. */
    const int64_t end_ms = (int64_t)((now_ns() - start) / 1000000ull);
    if (!failed && isc_next(&s, &f, 0) == ISC_OK) {
        encode_video(&r, &f, end_ms);
        isc_release(&s);
    }
    isc_close(&s);
    if (audio) {
        if (r.pending_count) encode_audio(&r, NULL, r.aenc->frame_size - r.pending_count);
        ia_close(&loop);
        avcodec_send_frame(r.aenc, NULL);
        drain(&r, r.aenc, r.ast);
    }
    avcodec_send_frame(r.venc, NULL);
    drain(&r, r.venc, r.vst);
    const int trailer = av_write_trailer(r.fmt);
    avio_closep(&r.fmt->pb);
    struct stat st;
    const long long bytes = stat(path, &st) == 0 ? (long long)st.st_size : 0;
    if (failed || trailer < 0) {
        say("@error encoding failed after %.1f s", end_ms / 1000.0);
        return 1;
    }
    say("@saved %s %.1f %lld %llu (%s)", path, end_ms / 1000.0, bytes, (unsigned long long)r.frames, why);
    return 0;
}
