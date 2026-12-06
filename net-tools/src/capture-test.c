/* capture-test: drives screen capture sessions (<instantos/capture.h>) for
 * the checks (tools/capture-check) and by hand.
 *
 *   capture-test list                          the windows that can be shared
 *   capture-test grab [-w ID] [-n N] [-f FPS] [-o FILE.ppm] [-t SECONDS]
 *                                              N frames (1), the last written as a PPM
 *   capture-test idle SECONDS                  frames made while nothing changes
 *   capture-test watch SECONDS [-w ID] [-f FPS] frames a second, and the copy's cost
 *   capture-test hold                          a session until it is stopped (Stop)
 *
 * Every line it prints starts with "[capture-test]", on stdout and the
 * console (the serial log). Exit 0 when it did what was asked; 2 when the
 * user said no; 3 when the session ended; 1 on anything else. */
#include <instantos/capture.h>

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_console = -1;

static void say(const char* format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line, sizeof(line) - 1, format, args);
    va_end(args);
    if (n < 0) return;
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    fwrite("[capture-test] ", 1, 15, stdout);
    fwrite(line, 1, (size_t)n, stdout);
    fflush(stdout);
    if (g_console < 0) g_console = open("/dev/console", O_WRONLY);
    if (g_console >= 0) {
        write(g_console, "[capture-test] ", 15);
        write(g_console, line, (size_t)n);
    }
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static const char* status_text(int status) {
    switch (status) {
    case ISC_OK: return "ok";
    case ISC_ERR_NO_SERVICE: return "no compositor";
    case ISC_ERR_DENIED: return "denied";
    case ISC_ERR_NOT_FOUND: return "no such window";
    case ISC_ERR_BUSY: return "busy";
    case ISC_ERR_NO_MEMORY: return "no memory";
    case ISC_ERR_TIMEOUT: return "timeout";
    case ISC_ERR_ENDED: return "ended";
    default: return "invalid";
    }
}

static int exit_for(int status) {
    return status == ISC_ERR_DENIED ? 2 : status == ISC_ERR_ENDED ? 3 : 1;
}

static int write_ppm(const char* path, const isc_frame* f) {
    FILE* out = fopen(path, "wb");
    if (!out) return -1;
    fprintf(out, "P6\n%u %u\n255\n", f->width, f->height);
    unsigned char* row = malloc((size_t)f->width * 3);
    if (!row) {
        fclose(out);
        return -1;
    }
    for (uint32_t y = 0; y < f->height; ++y) {
        const uint8_t* p = f->pixels + (size_t)y * f->stride;
        for (uint32_t x = 0; x < f->width; ++x) {
            row[x * 3 + 0] = p[x * 4 + 2];
            row[x * 3 + 1] = p[x * 4 + 1];
            row[x * 3 + 2] = p[x * 4 + 0];
        }
        fwrite(row, 1, (size_t)f->width * 3, out);
    }
    free(row);
    fclose(out);
    return 0;
}

static int open_session(isc_session* s, uint64_t window, uint32_t fps) {
    isc_options o;
    memset(&o, 0, sizeof(o));
    o.window = window;
    o.max_fps = fps;
    const double t0 = now_s();
    const int status = isc_open(s, &o);
    say("open %s: %s (%.1f s) max %ux%u", window ? "window" : "screen", status_text(status), now_s() - t0,
        status == ISC_OK ? s->header->max_width : 0, status == ISC_OK ? s->header->max_height : 0);
    return status;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: capture-test list | grab [-w ID] [-n N] [-f FPS] [-o FILE] [-t S] | idle S | "
                        "watch S [-w ID] [-f FPS] | hold\n");
        return 1;
    }
    const char* mode = argv[1];
    uint64_t window = 0;
    int frames = 1;
    uint32_t fps = 0;
    const char* out = NULL;
    double timeout = 20;
    double seconds = argc > 2 && argv[2][0] != '-' ? atof(argv[2]) : 5;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "-w") && i + 1 < argc) window = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-f") && i + 1 < argc) fps = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "-t") && i + 1 < argc) timeout = atof(argv[++i]);
    }

    if (!strcmp(mode, "list")) {
        isc_window list[64];
        const int n = isc_windows(list, 64);
        if (n < 0) {
            say("list: %s", status_text(n));
            return 1;
        }
        say("%d windows", n);
        for (int i = 0; i < n && i < 64; ++i) {
            say("window %llu %ux%u app=%s title=%s%s", (unsigned long long)list[i].id, list[i].width, list[i].height,
                list[i].app, list[i].title, (list[i].flags & ISC_WINDOW_FOCUSED) ? " (focused)" : "");
        }
        return 0;
    }

    isc_session s;
    int status = open_session(&s, window, fps);
    if (status != ISC_OK) return exit_for(status);
    isc_frame f;

    if (!strcmp(mode, "grab")) {
        int got = 0;
        const double t0 = now_s();
        while (got < frames) {
            const double left = timeout - (now_s() - t0);
            if (left <= 0) {
                status = ISC_ERR_TIMEOUT;
                break;
            }
            status = isc_next(&s, &f, (uint32_t)(left * 1000));
            if (status != ISC_OK) break;
            ++got;
            say("frame %llu %ux%u damage %d,%d %dx%d skipped %u cursor %d,%d%s", (unsigned long long)f.frame,
                f.width, f.height, f.damage_x, f.damage_y, f.damage_w, f.damage_h, f.skipped, f.cursor_x, f.cursor_y,
                (f.flags & ISC_FRAME_CURSOR_DRAWN) ? " (pointer drawn)" : "");
            if (got == frames && out) {
                say(write_ppm(out, &f) == 0 ? "wrote %s" : "cannot write %s", out);
            }
            if (got < frames) isc_release(&s);
        }
        say("grab: %d frames, %llu made, %llu KiB copied: %s", got, (unsigned long long)s.header->frames,
            (unsigned long long)(s.header->bytes_copied >> 10), status_text(status));
        isc_close(&s);
        return got == frames ? 0 : exit_for(status);
    }

    if (!strcmp(mode, "idle")) {
        status = isc_next(&s, &f, 5000);
        const unsigned long long before = s.header->frames, copied = s.header->bytes_copied;
        isc_release(&s);
        const double t0 = now_s();
        /* What changes while "nothing" does (a caret, the clock). */
        while (now_s() - t0 < seconds) {
            const unsigned long long was = s.header->bytes_copied;
            if (isc_next(&s, &f, 100) == ISC_OK) {
                say("idle frame %llu: damage %d,%d %dx%d, %llu bytes copied", (unsigned long long)f.frame, f.damage_x,
                    f.damage_y, f.damage_w, f.damage_h, (unsigned long long)(s.header->bytes_copied - was));
                isc_release(&s);
            }
        }
        say("idle: %llu frames and %llu bytes copied in %.1f s (first frame %s)", s.header->frames - before,
            (unsigned long long)(s.header->bytes_copied - copied), seconds, status_text(status));
        isc_close(&s);
        return 0;
    }

    if (!strcmp(mode, "watch")) {
        const double t0 = now_s();
        unsigned long long got = 0, skipped = 0, area = 0;
        while (now_s() - t0 < seconds) {
            status = isc_next(&s, &f, 200);
            if (status == ISC_ERR_TIMEOUT) continue;
            if (status != ISC_OK) break;
            ++got;
            skipped += f.skipped;
            area += (unsigned long long)f.damage_w * (unsigned long long)f.damage_h;
        }
        const double elapsed = now_s() - t0;
        say("watch: %llu frames in %.1f s (%.1f a second), %llu skipped, %llu made, %llu KiB copied, "
            "mean damage %llu px, %.2f ms a frame to copy",
            got, elapsed, got / elapsed, skipped, (unsigned long long)s.header->frames,
            (unsigned long long)(s.header->bytes_copied >> 10), got ? area / got : 0,
            s.header->frames ? s.header->copy_ns / 1e6 / (double)s.header->frames : 0.0);
        isc_close(&s);
        return status == ISC_OK || status == ISC_ERR_TIMEOUT ? 0 : exit_for(status);
    }

    if (!strcmp(mode, "hold")) {
        for (;;) {
            status = isc_next(&s, &f, 1000);
            if (status == ISC_ERR_ENDED) {
                say("hold: ended (state %u)", s.header->state);
                isc_close(&s);
                return 3;
            }
        }
    }

    isc_close(&s);
    fprintf(stderr, "capture-test: unknown mode %s\n", mode);
    return 1;
}
