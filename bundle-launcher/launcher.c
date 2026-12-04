// NAME.app of an app bundle whose program keeps its own tree under stuff/
// (plans/layout.md; Ladybird: /Apps/Ladybird/ladybird.app): runs
// stuff/bin/NAME beside it with the same arguments, so the program finds its
// lib/, libexec/ and share/ next to itself as it always did. NAME is this
// file's name less ".app"; the bundle's folder is where this file is
// (argv[0], made absolute). A stuff/share/fonts.conf (Ladybird's fontconfig
// file) becomes FONTCONFIG_FILE unless one is set.
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char** argv) {
    (void)argc;
    char self[PATH_MAX];
    const char* start = argv[0] ? argv[0] : "";
    if (start[0] == '/') {
        snprintf(self, sizeof(self), "%s", start);
    } else {
        char cwd[PATH_MAX];
        if (!strchr(start, '/') || !getcwd(cwd, sizeof(cwd))) {
            fprintf(stderr, "bundle-launcher: cannot tell where %s is (start it by its path)\n", start);
            return 127;
        }
        snprintf(self, sizeof(self), "%s/%s", cwd, start);
    }
    char* slash = strrchr(self, '/');
    if (!slash) return 127;
    *slash = '\0';
    char name[256];
    snprintf(name, sizeof(name), "%s", slash + 1);
    const size_t length = strlen(name);
    if (length > 4 && strcmp(name + length - 4, ".app") == 0) name[length - 4] = '\0';

    char target[PATH_MAX];
    char fonts[PATH_MAX];
    snprintf(target, sizeof(target), "%s/stuff/bin/%s", self, name);
    snprintf(fonts, sizeof(fonts), "%s/stuff/share/fonts.conf", self);
    if (access(fonts, R_OK) == 0) setenv("FONTCONFIG_FILE", fonts, 0);
    argv[0] = target;
    execv(target, argv);
    perror(target);
    return 127;
}
