// schedlat [-H HOGS] [-t SECONDS] [-p PERIOD_MS] [-w WORK_MS]: how a media
// thread fares beside CPU hogs (a compiler). HOGS processes spin; this one
// wakes every PERIOD ms (an absolute deadline, as a player's frame clock),
// does WORK ms of computing, and must be done before the next period. It
// prints the wake-up latency (how late after its deadline it ran) and how
// many periods it missed. Run it bare and with -H 8 to compare.
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static volatile uint64_t sink;

static void spin_us(uint64_t us) {
    const uint64_t end = now_us() + us;
    while (now_us() < end) {
        for (int i = 0; i < 1000; ++i) sink += (uint64_t)i * 2654435761u;
    }
}

int main(int argc, char** argv) {
    int hogs = 0, seconds = 10, period = 10, work = 3;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "-H")) hogs = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-t")) seconds = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-p")) period = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-w")) work = atoi(argv[i + 1]);
    }
    pid_t children[64];
    if (hogs > 64) hogs = 64;
    for (int i = 0; i < hogs; ++i) {
        children[i] = fork();
        if (children[i] == 0) {
            for (;;) sink += 1;   // a compiler, as far as the scheduler can tell
        }
    }
    usleep(300000);   // the hogs get going

    const uint64_t start = now_us();
    const uint64_t periodUs = (uint64_t)period * 1000;
    uint64_t wakes = 0, late2 = 0, missed = 0, maxLate = 0, sumLate = 0, maxWork = 0, sumWork = 0;
    for (uint64_t k = 1; now_us() - start < (uint64_t)seconds * 1000000ull; ++k) {
        const uint64_t deadline = start + k * periodUs;
        const uint64_t t = now_us();
        if (t < deadline) {
            struct timespec d = { (time_t)((deadline - t) / 1000000ull), (long)((deadline - t) % 1000000ull) * 1000 };
            nanosleep(&d, NULL);
        }
        const uint64_t woke = now_us();
        const uint64_t late = woke > deadline ? woke - deadline : 0;
        ++wakes;
        sumLate += late;
        if (late > maxLate) maxLate = late;
        if (late > 2000) ++late2;
        const uint64_t w0 = now_us();
        spin_us((uint64_t)work * 1000);
        const uint64_t took = now_us() - w0;
        sumWork += took;
        if (took > maxWork) maxWork = took;
        if (now_us() > deadline + periodUs) {
            ++missed;
            // Catch up: the next deadline is one still ahead.
            while (start + (k + 1) * periodUs < now_us()) ++k;
        }
    }
    for (int i = 0; i < hogs; ++i) {
        kill(children[i], SIGKILL);
        waitpid(children[i], NULL, 0);
    }
    printf("schedlat hogs=%d period=%dms work=%dms: wakes=%llu late>2ms=%llu max=%lluus avg=%lluus missed=%llu work avg=%lluus max=%lluus\n",
           hogs, period, work, (unsigned long long)wakes, (unsigned long long)late2, (unsigned long long)maxLate,
           (unsigned long long)(wakes ? sumLate / wakes : 0), (unsigned long long)missed,
           (unsigned long long)(wakes ? sumWork / wakes : 0), (unsigned long long)maxWork);
    return 0;
}
