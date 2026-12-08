// instant-install: install InstantOS onto a partition, and make the PC boot
// it. The installer window (/Apps/Installer) runs it; so can a terminal on the
// live system (any boot that does not have the target as /):
//
//   instant-install                  every partition: file system, label, use
//   instant-install diskNpM          erase that partition and install onto it
//   instant-install --update diskNpM  put this image's system over an installed
//                                     one, keeping every other file
//   --erase-other   also another system's partition (Windows', Linux's ...)
//   --boot-first    put InstantOS first in the firmware's boot order
//   --yes           without asking
//   --account FILE  the first account (name=, display=, password=, auto=
//                   lines): copied to the new system's /config/first-account
//                   (0600), which its first start turns into the account
//   --hostname NAME the computer's name: /config/hostname on the new system
//   --progress      "@" lines for the window: @step N TOTAL what,
//                   @files DONE TOTAL BYTES, @fail why, @done
//   instant-install --need           the bytes an install takes
//
// Any partition can be chosen but the EFI system partition, Microsoft
// reserved, the one in use and one too small (--need). Installing gives it
// the InstantOS type (another system's is claimed: its read-only view under
// /XTDrives goes first), makes an ext4 file system on it (mke2fs, the
// features the kernel's driver is tested with), mounts it at /target, copies
// the system (/bin, /lib, /include, /netsurf, /System, /Apps), unpacks the
// toolchain and Ladybird when the image has them, makes the usual
// directories (/Users among them) and /test/logs, and writes /.installed,
// which tells the kernel at boot to use the partition's own.
//
// Then the boot menu: iboot, the kernel and a small INITRD (/System/Boot)
// go to the EFI system partition's \EFI\InstantOS (written beside, then
// renamed over), and a firmware boot entry "InstantOS" (Boot####, made
// again in place when there is one) starts \EFI\InstantOS\iboot.efi with the
// load options root=<the partition's GUID> kernel=... initrd=...; it goes
// first in BootOrder with --boot-first, else last (or stays where it was).
// The entry is read back. Nothing else on the ESP changes.
//
// An administrator who runs it becomes root for the install (the files are
// root's).
//
// Updating formats nothing and leaves the GPT type alone. It writes the files
// of those trees again, each to a temporary name that is then renamed over the
// old one, so one that is cut off leaves every file either old or new and can
// be run again. Files the image does not have stay. The toolchain and Ladybird
// are unpacked only when they are not the ones that are there (/.toolchain,
// /.ladybird). Files of those names changed by hand are replaced. The boot
// files and entry are written again too.
//
// What moved (plans/layout.md) moves on the disk too: /opt/ladybird becomes
// /Apps/Ladybird/stuff (renamed, so files added to it stay), and once the new
// copies are written the old ones go (/bin/icons, /bin/cursors,
// /bin/backgrounds, /bin/images, /bin/*.ttf, /lib/drivers, /bin/<app>); a file
// in those folders the system does not have (a wallpaper added by hand) is
// moved to the new folder first.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "instantos_net.h"

static const char* kTarget = "/target";

static void guid_text(const uint8_t g[16], char out[37]) {
    static const int order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    char* p = out;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) *p++ = '-';
        p += sprintf(p, "%02x", g[order[i]]);
    }
    *p = 0;
}

static long list_partitions(struct partition_record* parts, long cap) {
    long n = instantos_syscall(INSTANTOS_SYS_PARTITION_LIST, (long)parts, cap, 0);
    if (n < 0) {
        fprintf(stderr, "instant-install: PartitionList: %s\n", strerror((int)-n));
        exit(1);
    }
    return n < cap ? n : cap;
}

static int is_reserved(const struct partition_record* p);

static void print_partitions(const struct partition_record* parts, long n) {
    printf("%-10s %10s  %-8s %-20s %-36s  %s\n", "Device", "Size", "Type", "Label", "Partition GUID", "");
    for (long i = 0; i < n; i++) {
        const struct partition_record* p = &parts[i];
        char guid[37];
        guid_text(p->unique_guid, guid);
        char dev[16];
        snprintf(dev, sizeof(dev), "disk%up%u", p->disk, p->index);
        struct partition_details d;
        memset(&d, 0, sizeof(d));
        instantos_syscall(INSTANTOS_SYS_PARTITION_INFO, p->disk, p->index, (long)&d);
        const char* note = (p->flags & PARTITION_ESP)       ? "EFI system partition (boot files go here)"
                           : is_reserved(p)                  ? "Microsoft reserved"
                           : (p->flags & PARTITION_MOUNTED)  ? "in use"
                           : (p->flags & PARTITION_INSTANTOS) ? "InstantOS's"
                                                              : "another system's (--erase-other)";
        printf("%-10s %8llu M  %-8s %-20.20s %s  %s\n", dev, (unsigned long long)(p->length_byte >> 20),
               d.fs_type[0] ? d.fs_type : "-", d.label[0] ? d.label : (p->name[0] ? p->name : "-"), guid, note);
    }
}

static int run(char* const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        setenv("MKE2FS_CONFIG", "/lib/e2fsprogs/mke2fs.conf", 1);
        setenv("PATH", "/bin", 1);   // tar runs gzip
        execv(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static long gFiles, gBytes;
static int gUpdate;   // --update: files are replaced whole, by rename
static int gProgress;   // --progress: "@" lines for the installer window (outside/iUserApps/installer)
static long gTotalFiles;

// An "@" line for the installer window, when it asked for them.
static void progress(const char* format, ...) {
    if (!gProgress) return;
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
    fflush(stdout);
}

// "[n/total] what": the step for people, and "@step n total what" for the window.
static void step(int n, int total, const char* format, ...) {
    char text[200];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    printf("[%d/%d] %s\n", n, total, text);
    fflush(stdout);
    progress("@step %d %d %s", n, total, text);
}

// Why it stopped: on stderr, and "@fail why" for the window.
static void fail(const char* format, ...) {
    char text[400];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    fprintf(stderr, "instant-install: %s\n", text);
    fflush(stderr);
    progress("@fail %s", text);
}

// Microsoft reserved: e3c9e316-0b5c-4db8-817d-f92df00215ae (as GPT stores it).
static int is_reserved(const struct partition_record* p) {
    static const uint8_t kMsReserved[16] = {0x16, 0xE3, 0xC9, 0xE3, 0x5C, 0x0B, 0xB8, 0x4D,
                                            0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE};
    return memcmp(p->type_guid, kMsReserved, 16) == 0;
}

// The PC's INITRD carries these tarballs (tools/make-pc-initrd.sh); they are
// unpacked onto the partition, not copied with /lib.
static const char* kPayloadDir = "/lib/install";
struct payload {
    const char* tarball;
    const char* stamp;    // the file on the partition that says which one is there
    const char* probe;    // a file of it
    const char* name;
};
static const struct payload kPayloads[] = {
    {"/lib/install/instantos-dev.tar.gz", "/.toolchain", "/usr/bin/gcc", "the C/C++ toolchain"},
    {"/lib/install/ladybird.tar.gz", "/.ladybird", "/Apps/Ladybird/stuff/bin/ladybird", "the Ladybird browser"},
};
enum { kPayloadCount = sizeof(kPayloads) / sizeof(kPayloads[0]) };

// How many files a tree holds and their bytes (what copy_tree copies).
static void count_tree(const char* path, long* files, long long* bytes) {
    if (strcmp(path, kPayloadDir) == 0) return;
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR* dir = opendir(path);
        if (!dir) return;
        struct dirent* e;
        while ((e = readdir(dir)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            char child[1024];
            snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
            count_tree(child, files, bytes);
        }
        closedir(dir);
        return;
    }
    if (S_ISREG(st.st_mode)) {
        (*files)++;
        *bytes += st.st_size;
    }
}

// Copies a tree (files, directories, symlinks), modes kept.
static int copy_tree(const char* from, const char* to) {
    if (strcmp(from, kPayloadDir) == 0) return 0;
    struct stat st;
    if (lstat(from, &st) != 0) {
        fprintf(stderr, "instant-install: %s: %s\n", from, strerror(errno));
        return -1;
    }
    if (S_ISLNK(st.st_mode)) {
        char target[1024];
        ssize_t n = readlink(from, target, sizeof(target) - 1);
        if (n < 0) return -1;
        target[n] = 0;
        unlink(to);
        return symlink(target, to);
    }
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(to, st.st_mode & 07777) != 0 && errno != EEXIST) {
            fprintf(stderr, "instant-install: mkdir %s: %s\n", to, strerror(errno));
            return -1;
        }
        DIR* dir = opendir(from);
        if (!dir) return -1;
        struct dirent* e;
        int result = 0;
        while ((e = readdir(dir)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            char a[1024], b[1024];
            snprintf(a, sizeof(a), "%s/%s", from, e->d_name);
            snprintf(b, sizeof(b), "%s/%s", to, e->d_name);
            if (copy_tree(a, b) != 0) result = -1;
        }
        closedir(dir);
        return result;
    }
    int in = open(from, O_RDONLY);
    if (in < 0) {
        fprintf(stderr, "instant-install: %s: %s\n", from, strerror(errno));
        return -1;
    }
    char temporary[1100];
    snprintf(temporary, sizeof(temporary), "%s.instant-new", to);
    const char* path = gUpdate ? temporary : to;
    int out = open(path, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 07777);
    if (out < 0) {
        fprintf(stderr, "instant-install: %s: %s\n", path, strerror(errno));
        close(in);
        return -1;
    }
    static char buffer[1 << 20];
    ssize_t n;
    int result = 0;
    while ((n = read(in, buffer, sizeof(buffer))) > 0) {
        if (write(out, buffer, (size_t)n) != n) {
            fprintf(stderr, "instant-install: writing %s: %s\n", path, strerror(errno));
            result = -1;
            break;
        }
        gBytes += n;
    }
    if (n < 0) {
        fprintf(stderr, "instant-install: reading %s: %s\n", from, strerror(errno));
        result = -1;
    }
    close(in);
    close(out);
    if (gUpdate) {
        if (result == 0 && rename(temporary, to) != 0) {
            fprintf(stderr, "instant-install: replacing %s: %s\n", to, strerror(errno));
            result = -1;
        }
        if (result != 0) unlink(temporary);
    }
    gFiles++;
    if (gFiles % 25 == 0 || gFiles == gTotalFiles) progress("@files %ld %ld %ld", gFiles, gTotalFiles, gBytes);
    return result;
}

// The system's trees and the usual directories, onto the target.
static int copy_system(void) {
    static const char* trees[] = {"/bin", "/lib", "/include", "/netsurf", "/System", "/Apps"};
    int failed = 0;
    long long totalBytes = 0;
    gTotalFiles = 0;
    for (size_t i = 0; i < sizeof(trees) / sizeof(trees[0]); i++) count_tree(trees[i], &gTotalFiles, &totalBytes);
    for (size_t i = 0; i < sizeof(trees) / sizeof(trees[0]); i++) {
        struct stat st;
        if (stat(trees[i], &st) != 0) continue;
        char to[256];
        snprintf(to, sizeof(to), "%s%s", kTarget, trees[i]);
        printf("      %s\n", trees[i]);
        fflush(stdout);
        mkdir(to, 0755);   // the live /Apps is a read-only directory (0555)
        if (copy_tree(trees[i], to) != 0) failed = 1;
    }
    static const char* dirs[] = {"/tmp", "/etc", "/dev", "/sys", "/var", "/home", "/drivers", "/Users",
                                 "/test", "/test/logs"};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        char d[256];
        snprintf(d, sizeof(d), "%s%s", kTarget, dirs[i]);
        mkdir(d, 0755);
    }
    printf("      %ld files, %ld MiB\n", gFiles, gBytes >> 20);
    return failed ? -1 : 0;
}

// What identifies a tarball: gzip's trailer, the CRC32 and length of what it
// holds. False when it cannot be read.
static int tarball_stamp(const char* tarball, char out[32]) {
    unsigned char t[8];
    int fd = open(tarball, O_RDONLY);
    if (fd < 0) return 0;
    int ok = lseek(fd, -8, SEEK_END) >= 0 && read(fd, t, 8) == 8;
    close(fd);
    if (!ok) return 0;
    snprintf(out, 32, "%02x%02x%02x%02x-%02x%02x%02x%02x", t[3], t[2], t[1], t[0], t[7], t[6], t[5], t[4]);
    return 1;
}

static void target_path(char* out, size_t size, const char* name) {
    snprintf(out, size, "%s%s", kTarget, name);
}

// Unpacks one of the image's tarballs onto the target, and notes which one it
// is. 0 done (or none in the image, or it is there already), -1 failed.
static int install_payload(const struct payload* p) {
    struct stat payload;
    if (stat(p->tarball, &payload) != 0) {
        printf("      %s is not in this image, skipped\n", p->name);
        return 0;
    }
    char stamp[32] = "", path[256], have[32] = "";
    int stamped = tarball_stamp(p->tarball, stamp);
    target_path(path, sizeof(path), p->stamp);
    FILE* f = fopen(path, "r");
    if (f) {
        if (!fgets(have, sizeof(have), f)) have[0] = 0;
        have[strcspn(have, "\n")] = 0;
        fclose(f);
    }
    char probe[256];
    struct stat st;
    target_path(probe, sizeof(probe), p->probe);
    if (gUpdate && stamped && strcmp(have, stamp) == 0 && stat(probe, &st) == 0) {
        printf("      %s is this one already\n", p->name);
        return 0;
    }
    printf("      unpacking %s (%lld MiB, a minute or more on a hard disk)\n", p->name,
           (long long)payload.st_size >> 20);
    fflush(stdout);
    unlink(path);   // no stamp until it is whole
    char* tar[] = {"/bin/tar", "xzf", (char*)p->tarball, "-C", (char*)kTarget, NULL};
    if (run(tar) != 0) return -1;
    if (stamped && (f = fopen(path, "w")) != NULL) {
        fprintf(f, "%s\n", stamp);
        fclose(f);
    }
    return 0;
}

static int install_payloads(void) {
    int failed = 0;
    for (int i = 0; i < kPayloadCount; i++) {
        if (install_payload(&kPayloads[i]) != 0) {
            fail("unpacking %s failed", kPayloads[i].name);
            failed = 1;
        }
    }
    return failed ? -1 : 0;
}

// ---- what moved (plans/layout.md) -------------------------------------------

// /opt/ladybird -> /Apps/Ladybird/stuff, by rename (one directory entry, so
// nothing is copied and files added to it stay). 0 done or nothing to do.
static int move_ladybird(void) {
    char from[256], to[256], dir[256];
    struct stat st;
    target_path(from, sizeof(from), "/opt/ladybird");
    target_path(to, sizeof(to), "/Apps/Ladybird/stuff");
    if (lstat(from, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    if (lstat(to, &st) == 0) {
        fprintf(stderr, "instant-install: both /opt/ladybird and /Apps/Ladybird/stuff are there; left as they are\n");
        return -1;
    }
    target_path(dir, sizeof(dir), "/Apps");
    mkdir(dir, 0755);
    target_path(dir, sizeof(dir), "/Apps/Ladybird");
    mkdir(dir, 0755);
    if (rename(from, to) != 0) {
        fprintf(stderr, "instant-install: moving /opt/ladybird: %s\n", strerror(errno));
        return -1;
    }
    target_path(dir, sizeof(dir), "/opt");
    rmdir(dir);   // only when nothing else is in it
    printf("      moved /opt/ladybird to /Apps/Ladybird/stuff\n");
    return 0;
}

// Ladybird's bundle files (app.json, ladybird.app, the icon) beside a
// /Apps/Ladybird/stuff, from the image's /lib/install/Ladybird: a tarball of
// the old layout, or none in the image, leaves them missing.
static int complete_ladybird(void) {
    static const char* files[] = {"app.json", "ladybird.app", "ladybird.svg"};
    char stuff[256];
    struct stat st;
    target_path(stuff, sizeof(stuff), "/Apps/Ladybird/stuff");
    if (stat(stuff, &st) != 0) return 0;
    int failed = 0;
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        char from[256], to[256], rel[128];
        snprintf(from, sizeof(from), "/lib/install/Ladybird/%s", files[i]);
        snprintf(rel, sizeof(rel), "/Apps/Ladybird/%s", files[i]);
        target_path(to, sizeof(to), rel);
        if (stat(from, &st) != 0) {
            if (stat(to, &st) != 0) {
                fprintf(stderr, "instant-install: this image has no %s for Ladybird's bundle\n", from);
                failed = 1;
            }
            continue;
        }
        if (copy_tree(from, to) != 0) failed = 1;
    }
    return failed ? -1 : 0;
}

// Whether `name` is in the directory `dir`.
static int has_entry(const char* dir, const char* name) {
    char path[1100];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    return lstat(path, &st) == 0;
}

// Removes a tree the update replaced (unlink and rmdir, depth first).
static void remove_tree(const char* path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR* dir = opendir(path);
        if (dir) {
            struct dirent* e;
            while ((e = readdir(dir)) != NULL) {
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
                char child[1100];
                snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
                remove_tree(child);
            }
            closedir(dir);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

// The old copy of a moved folder: what the new one lacks is moved into it
// (yours), the rest removed (the system's, now written at the new place).
static void retire_folder(const char* oldRel, const char* newRel) {
    char oldDir[256], newDir[256];
    struct stat st;
    target_path(oldDir, sizeof(oldDir), oldRel);
    target_path(newDir, sizeof(newDir), newRel);
    if (lstat(oldDir, &st) != 0 || !S_ISDIR(st.st_mode) || stat(newDir, &st) != 0) return;
    DIR* dir = opendir(oldDir);
    if (!dir) return;
    int kept = 0;
    struct dirent* e;
    char names[64][256];
    int count = 0;
    while ((e = readdir(dir)) != NULL && count < 64) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        snprintf(names[count++], sizeof(names[0]), "%s", e->d_name);
    }
    closedir(dir);
    for (int i = 0; i < count; i++) {
        char from[1100], to[1100];
        snprintf(from, sizeof(from), "%s/%s", oldDir, names[i]);
        if (has_entry(newDir, names[i])) {
            remove_tree(from);
            continue;
        }
        snprintf(to, sizeof(to), "%s/%s", newDir, names[i]);
        if (rename(from, to) == 0) {
            printf("      kept %s%s/%s as %s/%s\n", "", oldRel, names[i], newRel, names[i]);
            kept++;
        } else {
            fprintf(stderr, "instant-install: moving %s: %s\n", from, strerror(errno));
        }
    }
    if (rmdir(oldDir) == 0) {
        printf("      %s is now %s\n", oldRel, newRel);
    } else if (count < 64) {
        fprintf(stderr, "instant-install: %s could not be removed: %s\n", oldDir, strerror(errno));
    }
    (void)kept;
}

// The old copies of what moved, once the new ones are written.
static void retire_old_layout(void) {
    static const char* folders[][2] = {
        {"/bin/icons", "/System/Assets/icons"},
        {"/bin/cursors", "/System/Assets/cursors"},
        {"/bin/backgrounds", "/System/Assets/backgrounds"},
        {"/bin/images", "/System/Assets/images"},
        {"/lib/drivers", "/System/Drivers"},
    };
    for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
        retire_folder(folders[i][0], folders[i][1]);
    }
    // /bin/NAME.ttf -> /System/Assets/fonts/NAME.ttf
    char fonts[256];
    target_path(fonts, sizeof(fonts), "/System/Assets/fonts");
    DIR* dir = opendir(fonts);
    if (dir) {
        struct dirent* e;
        while ((e = readdir(dir)) != NULL) {
            char old[1100];
            snprintf(old, sizeof(old), "%s/bin/%s", kTarget, e->d_name);
            if (e->d_name[0] != '.' && unlink(old) == 0) printf("      /bin/%s is now in /System/Assets/fonts\n", e->d_name);
        }
        closedir(dir);
    }
    // The desktop apps' programs, now in their bundles.
    static const char* apps[][2] = {
        {"terminal", "/Apps/Terminal/terminal.app"},
        {"file-browser", "/Apps/Files/files.app"},
        {"background-switcher", "/Apps/Wallpapers/wallpapers.app"},
        {"cube", "/Apps/Cube/cube.app"},
        {"notepad", "/Apps/Notepad/notepad.app"},
        {"netsurf", "/Apps/NetSurf/netsurf.app"},
    };
    for (size_t i = 0; i < sizeof(apps) / sizeof(apps[0]); i++) {
        char bundle[256], old[256];
        struct stat st;
        target_path(bundle, sizeof(bundle), apps[i][1]);
        snprintf(old, sizeof(old), "%s/bin/%s", kTarget, apps[i][0]);
        if (stat(bundle, &st) == 0 && unlink(old) == 0) printf("      /bin/%s is now %s\n", apps[i][0], apps[i][1]);
    }
}

// ---- the boot menu ----------------------------------------------------------
//
// An installed system boots from the EFI system partition: iboot, the kernel
// and a small INITRD (what the root lacks: /etc/ssl, /etc/vulkan) go to its
// \EFI\InstantOS, and a firmware boot entry "InstantOS" starts iboot there
// with the load options root=<the partition's GUID> kernel=... initrd=..., so
// nothing on the ESP names the partition and nothing else there changes. The
// entry goes first in BootOrder with --boot-first, else it is added last
// (or stays where it was).

static const char* kEspMount = "/target-esp";
static const char* kBootFrom = "/System/Boot";
static const char* kBootFiles[] = {"iboot.efi", "kernel.efi", "initrd"};
enum { kBootFileCount = 3 };

// EFI_GLOBAL_VARIABLE: 8be4df61-93ca-11d2-aa0d-00e098032b8c, as EFI_GUID lays it out.
static const uint8_t kEfiGlobal[16] = {0x61, 0xDF, 0xE4, 0x8B, 0xCA, 0x93, 0xD2, 0x11,
                                       0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C};
enum { kVarNonVolatile = 1, kVarBootService = 2, kVarRuntime = 4 };

static void wide(uint16_t* out, size_t cap, const char* text) {
    size_t n = 0;
    for (; text[n] && n + 1 < cap; n++) out[n] = (unsigned char)text[n];
    out[n] = 0;
}

static long efi_get(const char* name, void* data, uint64_t* size) {
    struct efi_variable_request req;
    memset(&req, 0, sizeof(req));
    wide(req.name, 128, name);
    memcpy(req.guid, kEfiGlobal, 16);
    req.data = (uint64_t)(uintptr_t)data;
    req.size = *size;
    long r = instantos_syscall(INSTANTOS_SYS_EFI_VARIABLE, EFI_VAR_GET, (long)&req, 0);
    *size = req.size;
    return r;
}

static long efi_set(const char* name, const void* data, uint64_t size) {
    struct efi_variable_request req;
    memset(&req, 0, sizeof(req));
    wide(req.name, 128, name);
    memcpy(req.guid, kEfiGlobal, 16);
    req.attributes = kVarNonVolatile | kVarBootService | kVarRuntime;
    req.data = (uint64_t)(uintptr_t)data;
    req.size = size;
    return instantos_syscall(INSTANTOS_SYS_EFI_VARIABLE, EFI_VAR_SET, (long)&req, 0);
}

// Whether Boot#### (`option`, `size` bytes) is one this installer made: its
// description is "InstantOS".
static int option_is_ours(const uint8_t* option, uint64_t size) {
    static const char kName[] = "InstantOS";
    if (size < 6 + sizeof(kName) * 2) return 0;
    const uint8_t* d = option + 6;
    for (size_t i = 0; i < sizeof(kName); i++) {
        uint16_t c = (uint16_t)(d[i * 2] | (d[i * 2 + 1] << 8));
        if (c != (uint16_t)(unsigned char)kName[i]) return 0;
    }
    return 1;
}

// Appends a device path node.
static size_t node(uint8_t* out, size_t at, uint8_t type, uint8_t subtype, const void* data, size_t length) {
    out[at] = type;
    out[at + 1] = subtype;
    out[at + 2] = (uint8_t)((length + 4) & 0xFF);
    out[at + 3] = (uint8_t)((length + 4) >> 8);
    memcpy(out + at + 4, data, length);
    return at + 4 + length;
}

// The EFI_LOAD_OPTION: active, "InstantOS", HD(esp)/\EFI\InstantOS\iboot.efi,
// and the load options iboot reads (UTF-16).
static size_t make_option(uint8_t* out, const struct partition_record* esp, const char* options) {
    static const char kDescription[] = "InstantOS";
    static const char kLoader[] = "\\EFI\\InstantOS\\iboot.efi";
    size_t at = 0;
    out[0] = 1;   // LOAD_OPTION_ACTIVE
    out[1] = out[2] = out[3] = 0;
    at = 6;       // the file path list's length goes at 4 once known
    for (size_t i = 0; i < sizeof(kDescription); i++) {
        out[at++] = (uint8_t)kDescription[i];
        out[at++] = 0;
    }
    const size_t paths = at;
    uint8_t hd[38];
    const uint32_t number = esp->index;
    const uint64_t start = esp->start_byte / 512, sectors = esp->length_byte / 512;
    memcpy(hd, &number, 4);
    memcpy(hd + 4, &start, 8);
    memcpy(hd + 12, &sectors, 8);
    memcpy(hd + 20, esp->unique_guid, 16);
    hd[36] = 2;   // GPT
    hd[37] = 2;   // a GUID signature
    at = node(out, at, 4, 1, hd, sizeof(hd));
    uint8_t file[2 * sizeof(kLoader)];
    for (size_t i = 0; i < sizeof(kLoader); i++) {
        file[i * 2] = (uint8_t)kLoader[i];
        file[i * 2 + 1] = 0;
    }
    at = node(out, at, 4, 4, file, sizeof(file));
    at = node(out, at, 0x7F, 0xFF, NULL, 0);
    const uint16_t listLength = (uint16_t)(at - paths);
    memcpy(out + 4, &listLength, 2);
    for (size_t i = 0; options[i]; i++) {
        out[at++] = (uint8_t)options[i];
        out[at++] = 0;
    }
    out[at++] = 0;
    out[at++] = 0;
    return at;
}

// Copies one boot file to the ESP: written beside, then renamed over.
static int copy_boot_file(const char* name, const char* dir) {
    char from[256], to[256], temporary[256];
    snprintf(from, sizeof(from), "%s/%s", kBootFrom, name);
    snprintf(to, sizeof(to), "%s/%s", dir, name);
    snprintf(temporary, sizeof(temporary), "%s/%s.new", dir, name);
    int in = open(from, O_RDONLY);
    if (in < 0) {
        fprintf(stderr, "instant-install: %s: %s (this image has no boot files)\n", from, strerror(errno));
        return -1;
    }
    unlink(temporary);
    int out = open(temporary, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        fprintf(stderr, "instant-install: %s: %s\n", temporary, strerror(errno));
        close(in);
        return -1;
    }
    static char buffer[1 << 16];
    ssize_t n;
    int result = 0;
    while ((n = read(in, buffer, sizeof(buffer))) > 0) {
        if (write(out, buffer, (size_t)n) != n) {
            fprintf(stderr, "instant-install: writing %s: %s\n", temporary, strerror(errno));
            result = -1;
            break;
        }
    }
    close(in);
    if (fsync(out) != 0) result = -1;
    close(out);
    if (result == 0 && rename(temporary, to) != 0) {
        fprintf(stderr, "instant-install: replacing %s: %s\n", to, strerror(errno));
        result = -1;
    }
    if (result != 0) unlink(temporary);
    return result;
}

static int install_boot(const struct partition_record* parts, long n, const struct partition_record* target,
                        int bootFirst) {
    if (instantos_syscall(INSTANTOS_SYS_EFI_VARIABLE, EFI_VAR_STATUS, 0, 0) != 1) {
        fail("the firmware's boot settings can't be reached (no UEFI runtime services)");
        return -1;
    }
    // The EFI system partition: the target's disk's, else the first one.
    const struct partition_record* esp = NULL;
    for (long i = 0; i < n; i++) {
        if (!(parts[i].flags & PARTITION_ESP)) continue;
        if (!esp || (parts[i].disk == target->disk && esp->disk != target->disk)) esp = &parts[i];
    }
    if (!esp) {
        fail("this PC has no EFI system partition to boot from");
        return -1;
    }
    char where[128];
    struct partition_details details;
    memset(&details, 0, sizeof(details));
    instantos_syscall(INSTANTOS_SYS_PARTITION_INFO, esp->disk, esp->index, (long)&details);
    if ((esp->flags & PARTITION_MOUNTED) && details.mount_path[0]) {
        snprintf(where, sizeof(where), "%s", details.mount_path);
    } else {
        snprintf(where, sizeof(where), "%s", kEspMount);
        mkdir(kEspMount, 0755);
        long r = instantos_syscall(INSTANTOS_SYS_PARTITION_MOUNT, esp->disk, esp->index, (long)kEspMount);
        if (r < 0) {
            fail("the EFI system partition (disk%up%u) could not be mounted: %s", esp->disk, esp->index,
                 strerror((int)-r));
            return -1;
        }
    }
    printf("      EFI system partition disk%up%u at %s\n", esp->disk, esp->index, where);

    // Room for the files (what they replace counts as free).
    long long need = 64 * 1024, have = 0;
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/EFI/InstantOS", where);
    for (int i = 0; i < kBootFileCount; i++) {
        char path[300];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", kBootFrom, kBootFiles[i]);
        if (stat(path, &st) == 0) need += st.st_size;
        snprintf(path, sizeof(path), "%s/%s", dir, kBootFiles[i]);
        if (stat(path, &st) == 0) have += st.st_size;
    }
    struct statvfs fs;
    if (statvfs(where, &fs) == 0) {
        const long long free = (long long)fs.f_bavail * (long long)fs.f_frsize + have;
        if (free < need) {
            fail("the EFI system partition has %lld KB free; InstantOS's boot files need %lld KB",
                 free / 1024, need / 1024);
            return -1;
        }
    }
    char efi[256];
    snprintf(efi, sizeof(efi), "%s/EFI", where);
    mkdir(efi, 0755);
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        fail("%s could not be made: %s", dir, strerror(errno));
        return -1;
    }
    for (int i = 0; i < kBootFileCount; i++) {
        if (copy_boot_file(kBootFiles[i], dir) != 0) {
            fail("the boot files could not be written to the EFI system partition");
            return -1;
        }
    }
    sync();
    printf("      \\EFI\\InstantOS: iboot.efi, kernel.efi, initrd\n");

    // The boot entry: ours again if there is one, else the first free number.
    static uint16_t order[512];
    uint64_t orderSize = sizeof(order);
    long r = efi_get("BootOrder", order, &orderSize);
    size_t count = r == 0 ? (size_t)(orderSize / 2) : 0;
    int number = -1;
    static uint8_t option[2048];
    for (int k = 0; k < 0x1000 && number < 0; k++) {
        char name[16];
        snprintf(name, sizeof(name), "Boot%04X", k);
        uint64_t size = sizeof(option);
        if (efi_get(name, option, &size) == 0 && option_is_ours(option, size)) number = k;
    }
    for (int k = 0; k < 0x1000 && number < 0; k++) {
        char name[16];
        snprintf(name, sizeof(name), "Boot%04X", k);
        uint64_t size = sizeof(option);
        long g = efi_get(name, option, &size);
        if (g == -ENOENT) number = k;
    }
    if (number < 0) {
        fail("the firmware has no free boot entry number");
        return -1;
    }
    char guid[37], options[200];
    guid_text(target->unique_guid, guid);
    snprintf(options, sizeof(options), "root=%s kernel=\\EFI\\InstantOS\\kernel.efi initrd=\\EFI\\InstantOS\\initrd",
             guid);
    const size_t optionSize = make_option(option, esp, options);
    char name[16];
    snprintf(name, sizeof(name), "Boot%04X", number);
    r = efi_set(name, option, optionSize);
    if (r < 0) {
        fail("the firmware refused the boot entry %s: %s", name, strerror((int)-r));
        return -1;
    }
    static uint8_t check[2048];
    uint64_t checkSize = sizeof(check);
    if (efi_get(name, check, &checkSize) != 0 || checkSize != optionSize || memcmp(check, option, optionSize) != 0) {
        fail("the firmware did not keep the boot entry %s", name);
        return -1;
    }
    // BootOrder: first, or kept where it was, or last.
    size_t at = count;
    for (size_t i = 0; i < count; i++) {
        if (order[i] == (uint16_t)number) at = i;
    }
    if (bootFirst || at == count) {
        if (at < count) {
            memmove(order + at, order + at + 1, (count - at - 1) * 2);
            count--;
        }
        if (count + 1 > sizeof(order) / 2) count = sizeof(order) / 2 - 1;
        if (bootFirst) {
            memmove(order + 1, order, count * 2);
            order[0] = (uint16_t)number;
        } else {
            order[count] = (uint16_t)number;
        }
        count++;
        r = efi_set("BootOrder", order, count * 2);
        if (r < 0) {
            fail("the firmware refused the boot order: %s", strerror((int)-r));
            return -1;
        }
    }
    printf("      boot entry %s \"InstantOS\"%s: %s\n", name, bootFirst ? ", first in the boot order" : "", options);
    return 0;
}

// ---- installing and updating ------------------------------------------------

static int update(const char* name, const struct partition_record* parts, long n, const struct partition_record* p,
                  int bootFirst) {
    gUpdate = 1;
    step(1, 5, "Opening InstantOS on %s", name);
    mkdir(kTarget, 0755);
    long r = instantos_syscall(INSTANTOS_SYS_PARTITION_MOUNT, p->disk, p->index, (long)kTarget);
    if (r < 0) {
        fail("%s could not be mounted: %s%s", name, strerror((int)-r),
             r == -EINVAL ? " (not an installed system's ext4 partition?)" : "");
        return 1;
    }
    char marker[256];
    struct stat st;
    target_path(marker, sizeof(marker), "/.installed");
    if (stat(marker, &st) != 0) {
        fail("%s has no installed InstantOS (no /.installed): nothing changed", name);
        return 1;
    }
    step(2, 5, "Replacing the system's files");
    const int moved = move_ladybird();
    if (copy_system() != 0) {
        sync();
        fail("some files were not updated (see above); run the update again");
        return 1;
    }
    retire_old_layout();
    step(3, 5, "Updating the toolchain and the browser");
    int payloads = install_payloads();
    if (move_ladybird() != 0 || moved != 0 || complete_ladybird() != 0) payloads = -1;
    step(4, 5, "Adding InstantOS to the boot menu");
    if (install_boot(parts, n, p, bootFirst) != 0) return 1;
    step(5, 5, "Finishing up");
    FILE* f = fopen(marker, "a");
    if (f) {
        time_t now = time(NULL);
        fprintf(f, "updated %s", ctime(&now));
        fclose(f);
    }
    sync();
    if (payloads != 0) {
        fail("the toolchain or the browser could not be unpacked; run the update again");
        return 1;
    }
    printf("\nUpdated. Your files are as they were. Restart: the PC boots InstantOS.\n");
    progress("@done");
    return 0;
}

// What an install takes: the system's files, the tarballs as unpacked (gzip
// keeps the size mod 4 GiB in its trailer: fine for these), a quarter more
// for the file system and 256 MiB for the user.
static long long space_needed(void) {
    static const char* trees[] = {"/bin", "/lib", "/include", "/netsurf", "/System", "/Apps"};
    long long bytes = 0;
    long files = 0;
    for (size_t i = 0; i < sizeof(trees) / sizeof(trees[0]); i++) count_tree(trees[i], &files, &bytes);
    for (int i = 0; i < kPayloadCount; i++) {
        unsigned char t[4];
        int fd = open(kPayloads[i].tarball, O_RDONLY);
        if (fd < 0) continue;
        if (lseek(fd, -4, SEEK_END) >= 0 && read(fd, t, 4) == 4) {
            bytes += (long long)((uint32_t)t[0] | ((uint32_t)t[1] << 8) | ((uint32_t)t[2] << 16) | ((uint32_t)t[3] << 24));
        }
        close(fd);
    }
    return bytes + bytes / 4 + (256LL << 20);
}

// What the installer window asked for, for the new system's first start: the
// account (its first start makes it, then deletes the file) and the name.
static int hand_over(const char* accountFile, const char* hostname) {
    char path[256];
    snprintf(path, sizeof(path), "%s/config", kTarget);
    mkdir(path, 0755);
    if (accountFile) {
        FILE* in = fopen(accountFile, "r");
        if (!in) {
            fail("%s: %s", accountFile, strerror(errno));
            return 1;
        }
        snprintf(path, sizeof(path), "%s/config/first-account", kTarget);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
        FILE* out = fd >= 0 ? fdopen(fd, "w") : NULL;
        if (!out) {
            if (fd >= 0) close(fd);
            fclose(in);
            fail("%s: %s", path, strerror(errno));
            return 1;
        }
        char buffer[512];
        size_t got;
        while ((got = fread(buffer, 1, sizeof(buffer), in)) > 0) fwrite(buffer, 1, got, out);
        fclose(in);
        if (fclose(out) != 0) {
            fail("%s: %s", path, strerror(errno));
            return 1;
        }
        chmod(path, 0600);
    }
    if (hostname && *hostname) {
        // Lower-case letters, digits and '-' only, as a host name may be.
        char clean[64];
        size_t n = 0;
        for (const char* c = hostname; *c && n + 1 < sizeof(clean); c++) {
            if ((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-') clean[n++] = *c;
            else if (*c >= 'A' && *c <= 'Z') clean[n++] = (char)(*c - 'A' + 'a');
        }
        clean[n] = 0;
        if (n) {
            snprintf(path, sizeof(path), "%s/config/hostname", kTarget);
            FILE* f = fopen(path, "w");
            if (!f) {
                fail("%s: %s", path, strerror(errno));
                return 1;
            }
            fprintf(f, "%s\n", clean);
            fclose(f);
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    static struct partition_record parts[64];
    int yes = 0, updating = 0, eraseOther = 0, bootFirst = 0, need = 0;
    const char* name = NULL;
    const char* accountFile = NULL;
    const char* hostname = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--account") == 0 && i + 1 < argc) accountFile = argv[++i];
        else if (strcmp(argv[i], "--hostname") == 0 && i + 1 < argc) hostname = argv[++i];
        else if (strcmp(argv[i], "--yes") == 0) yes = 1;
        else if (strcmp(argv[i], "--update") == 0) updating = 1;
        else if (strcmp(argv[i], "--erase-other") == 0) eraseOther = 1;
        else if (strcmp(argv[i], "--boot-first") == 0) bootFirst = 1;
        else if (strcmp(argv[i], "--progress") == 0) gProgress = 1;
        else if (strcmp(argv[i], "--need") == 0) need = 1;
        else if (!name && argv[i][0] != '-') name = argv[i];
        else {
            fprintf(stderr, "usage: instant-install [--update] [--yes] [--erase-other] [--boot-first] [--progress] "
                            "[--account FILE] [--hostname NAME] [diskNpM]\n       instant-install --need\n");
            return 2;
        }
    }
    if (need) {
        printf("%lld\n", space_needed());
        return 0;
    }
    long n = list_partitions(parts, 64);
    if (!name) {
        print_partitions(parts, n);
        printf("\nInstall with: instant-install diskNpM (erases it; --erase-other for another system's partition,\n"
               "--boot-first to start InstantOS first). Update an installed system, keeping your files:\n"
               "instant-install --update diskNpM\n");
        return 0;
    }

    unsigned disk = 0, index = 0;
    if (sscanf(name, "disk%up%u", &disk, &index) != 2) {
        fprintf(stderr, "instant-install: %s: expected a name like disk0p3 (run instant-install alone to list them)\n", name);
        return 2;
    }
    const struct partition_record* p = NULL;
    for (long i = 0; i < n; i++) {
        if (parts[i].disk == disk && parts[i].index == index) p = &parts[i];
    }
    if (!p) {
        fail("there is no partition %s", name);
        return 1;
    }
    if (p->flags & PARTITION_ESP) {
        fail("%s is the EFI system partition: InstantOS adds its boot files there, it can't be installed onto it", name);
        return 1;
    }
    if (is_reserved(p)) {
        fail("%s is Microsoft reserved: Windows needs it", name);
        return 1;
    }
    if (p->flags & PARTITION_MOUNTED) {
        fail("%s is in use (mounted as / or by an earlier run): restart the live system to install onto it", name);
        return 1;
    }
    const int another = !(p->flags & PARTITION_INSTANTOS);
    if (another && !updating && !eraseOther) {
        fail("%s belongs to another system: give --erase-other to erase it and install anyway", name);
        return 1;
    }
    if (another && updating) {
        fail("%s has no installed InstantOS", name);
        return 1;
    }
    if (!updating) {
        const long long needed = space_needed();
        if ((long long)p->length_byte < needed) {
            fail("%s is too small: %lld MiB, InstantOS needs %lld MiB", name, (long long)(p->length_byte >> 20),
                 needed >> 20);
            return 1;
        }
    }
    char guid[37];
    guid_text(p->unique_guid, guid);
    const unsigned long long blocks = p->length_byte / 4096;
    printf(updating ? "Updating InstantOS on %s (%llu MiB, partition %s).\n"
                    : "Installing InstantOS onto %s (%llu MiB, partition %s).\n", name,
           (unsigned long long)(p->length_byte >> 20), guid);
    if (!yes) {
        if (updating) printf("The system's own files on %s are replaced, yours are kept. Type YES to go on: ", name);
        else printf("Everything on %s%s will be erased. Type YES to go on: ", name,
                    another ? " (another system's partition)" : "");
        fflush(stdout);
        char answer[16] = {0};
        if (!fgets(answer, sizeof(answer), stdin) || strncmp(answer, "YES", 3) != 0) {
            printf("Nothing changed.\n");
            return 1;
        }
    }

    // The installed system's files are root's: an administrator (the live
    // account) becomes root for this, as the kernel lets it.
    if (getuid() != 0 && (instantos_syscall(INSTANTOS_SYS_SETGID, 0, 0, 0) != 0 ||
                          instantos_syscall(INSTANTOS_SYS_SETUID, 0, 0, 0) != 0)) {
        fail("installing needs an administrator");
        return 1;
    }

    if (updating) return update(name, parts, n, p, bootFirst);

    step(1, 6, "Erasing the partition");
    long r = instantos_syscall(INSTANTOS_SYS_PARTITION_SET_TYPE, disk, index, another ? PARTITION_CLAIM : 0);
    if (r < 0) {
        fail("%s could not be taken for InstantOS: %s", name,
             r == -EBUSY ? "it is in use (a file on it is open?)" : strerror((int)-r));
        return 1;
    }

    step(2, 6, "Making the file system");
    char dev[32], count[32];
    snprintf(dev, sizeof(dev), "/dev/%s", name);
    snprintf(count, sizeof(count), "%llu", blocks);
    char* mkfs[] = {"/bin/mke2fs", "-q", "-F", "-b", "4096", "-I", "256", "-O", "has_journal,extent",
                    "-E", "lazy_itable_init=0,lazy_journal_init=0", "-L", "InstantOS", dev, count, NULL};
    if (run(mkfs) != 0) {
        fail("mke2fs could not make the file system");
        return 1;
    }
    mkdir(kTarget, 0755);
    r = instantos_syscall(INSTANTOS_SYS_PARTITION_MOUNT, disk, index, (long)kTarget);
    if (r < 0) {
        fail("the new file system could not be mounted: %s", strerror((int)-r));
        return 1;
    }

    step(3, 6, "Copying the system");
    if (copy_system() != 0) {
        fail("some files were not copied (see above); the system is not marked installed");
        return 1;
    }

    step(4, 6, "Unpacking the toolchain and the browser");
    // Without them the system is still complete, so a failure is only reported.
    const int payloadFailed = install_payloads() != 0 || move_ladybird() != 0 || complete_ladybird() != 0;

    // Marked installed before the boot entry exists, so the entry never
    // points at a partition that is not a whole system.
    char marker[256];
    snprintf(marker, sizeof(marker), "%s/.installed", kTarget);
    FILE* f = fopen(marker, "w");
    if (!f) {
        fail("%s: %s", marker, strerror(errno));
        return 1;
    }
    time_t now = time(NULL);
    fprintf(f, "InstantOS installed %s", ctime(&now));
    fprintf(f, "partition %s\n", guid);
    fclose(f);
    if (hand_over(accountFile, hostname) != 0) return 1;
    sync();

    step(5, 6, "Adding InstantOS to the boot menu");
    if (install_boot(parts, n, p, bootFirst) != 0) return 1;

    step(6, 6, "Finishing up");
    sync();
    if (payloadFailed) {
        fprintf(stderr, "instant-install: the system is installed without what could not be unpacked (see above)\n");
    }
    printf("\nDone. Restart: the PC boots InstantOS from %s (partition %s).\n"
           "Once booted, `cat /.installed` or `dmesg | grep installed` confirms it.\n", name, guid);
    progress("@done");
    return 0;
}
