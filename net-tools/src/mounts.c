// mounts: what is mounted where, from /etc/mtab (written by the kernel at
// boot) and statvfs. Also installed as /bin/mount, which only lists: the
// kernel mounts every disk at boot (the other partitions read-only under /mnt).
//   mounts        mount point, type, ro/rw, size, used, free, device
//   mounts -h     usage
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/statvfs.h>

#define MAX_MOUNTS 64

struct mount_line {
    char device[64];
    char dir[128];
    char type[32];
    int read_only;
    int have_size;
    unsigned long long size, used, avail;
};

static void usage(FILE* out, const char* name) {
    fprintf(out,
            "usage: %s [-h]\n"
            "Lists the mounted file systems: mount point, type, ro/rw, size, used,\n"
            "free and device, from /etc/mtab. The kernel mounts every disk at boot,\n"
            "the other partitions read-only under /mnt.\n",
            name);
}

// "463.8G", "512.0K", "17B".
static void human(unsigned long long bytes, char* out, size_t size) {
    static const char units[] = "KMGTPE";
    if (bytes < 1024) {
        snprintf(out, size, "%lluB", bytes);
        return;
    }
    double value = (double)bytes / 1024.0;
    int unit = 0;
    while (value >= 1024.0 && units[unit + 1] != '\0') {
        value /= 1024.0;
        unit++;
    }
    snprintf(out, size, "%.1f%c", value, units[unit]);
}

// Whether the comma-separated OPTS has "ro".
static int has_ro(const char* opts) {
    for (const char* o = opts; *o;) {
        if (o[0] == 'r' && o[1] == 'o' && (o[2] == ',' || o[2] == '\0')) {
            return 1;
        }
        while (*o && *o != ',') {
            o++;
        }
        if (*o == ',') {
            o++;
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    const char* name = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    if (argc > 1) {
        if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
            usage(stdout, name);
            return 0;
        }
        if (strcmp(name, "mount") == 0) {
            fprintf(stderr, "mount: cannot mount by hand; the kernel mounts every disk at boot\n");
        }
        usage(stderr, name);
        return 2;
    }

    FILE* mtab = fopen("/etc/mtab", "r");
    if (!mtab) {
        fprintf(stderr, "%s: /etc/mtab: %s\n", name, strerror(errno));
        return 1;
    }
    static struct mount_line mounts[MAX_MOUNTS];
    int count = 0;
    char line[512];
    while (count < MAX_MOUNTS && fgets(line, sizeof(line), mtab)) {
        struct mount_line* m = &mounts[count];
        char opts[64];
        if (sscanf(line, "%63s %127s %31s %63s", m->device, m->dir, m->type, opts) != 4 || m->dir[0] != '/') {
            continue;
        }
        m->read_only = has_ro(opts);
        struct statvfs st;
        if (statvfs(m->dir, &st) == 0 && st.f_blocks > 0) {
            const unsigned long long unit = st.f_frsize ? st.f_frsize : st.f_bsize;
            m->have_size = 1;
            m->size = (unsigned long long)st.f_blocks * unit;
            m->used = (unsigned long long)(st.f_blocks - st.f_bfree) * unit;
            m->avail = (unsigned long long)st.f_bavail * unit;
        }
        count++;
    }
    fclose(mtab);

    int dirWidth = (int)strlen("Mounted on");
    int typeWidth = (int)strlen("Type");
    for (int i = 0; i < count; i++) {
        int n = (int)strlen(mounts[i].dir);
        if (n > dirWidth) dirWidth = n;
        n = (int)strlen(mounts[i].type);
        if (n > typeWidth) typeWidth = n;
    }
    printf("%-*s  %-*s  %-4s  %8s  %8s  %8s  %s\n", dirWidth, "Mounted on", typeWidth, "Type", "Mode", "Size",
           "Used", "Free", "Device");
    for (int i = 0; i < count; i++) {
        const struct mount_line* m = &mounts[i];
        char size[16] = "-", used[16] = "-", avail[16] = "-";
        if (m->have_size) {
            human(m->size, size, sizeof(size));
            human(m->used, used, sizeof(used));
            human(m->avail, avail, sizeof(avail));
        }
        printf("%-*s  %-*s  %-4s  %8s  %8s  %8s  %s\n", dirWidth, m->dir, typeWidth, m->type,
               m->read_only ? "ro" : "rw", size, used, avail, m->device);
    }
    return 0;
}
