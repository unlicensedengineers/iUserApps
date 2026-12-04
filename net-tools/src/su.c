// su [USER] [-c COMMAND]: a shell (or COMMAND, through bash) as USER, root
// by default, after USER's password. System files and other people's files
// need root; its password is set at the first start (Figma 10c) and in
// Settings › Accounts. The kernel checks the password and changes the
// process's user (the Accounts syscall's Become); a wrong one waits 2 s.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include "instantos_net.h"

enum { SYS_ACCOUNTS = 186, ACCOUNTS_BECOME = 8 };

// Mirrors struct AccountRequest (include/cpu/syscall/syscall.hpp).
struct account_request {
    uint32_t uid;
    uint32_t flags;
    char name[32];
    char display_name[64];
    char password[128];
    char old_password[128];
};

static void wipe(void* p, size_t n) {
    volatile char* c = p;
    while (n--) *c++ = 0;
}

// The password from the terminal without echo ("" at end of input).
static void read_password(const char* prompt, char* out, size_t size) {
    struct termios old, quiet;
    const int tty = tcgetattr(0, &old) == 0;
    if (tty) {
        quiet = old;
        quiet.c_lflag &= ~(ECHO | ECHOE | ECHOK | ECHONL);
        tcsetattr(0, TCSANOW, &quiet);
    }
    fputs(prompt, stderr);
    fflush(stderr);
    size_t n = 0;
    char c;
    while (read(0, &c, 1) == 1 && c != '\n' && c != '\r') {
        if (n + 1 < size) out[n++] = c;
    }
    out[n] = '\0';
    if (tty) tcsetattr(0, TCSANOW, &old);
    fputc('\n', stderr);
}

int main(int argc, char** argv) {
    const char* user = "root";
    const char* command = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            command = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            fprintf(stderr, "usage: su [USER] [-c COMMAND]\n  a shell as USER (root by default), after USER's password\n");
            return 0;
        } else if (strcmp(argv[i], "-") == 0 || strcmp(argv[i], "-l") == 0) {
            // (a login shell: the environment below is the target's anyway)
        } else {
            user = argv[i];
        }
    }
    struct account_request request;
    memset(&request, 0, sizeof(request));
    if (strlen(user) >= sizeof(request.name)) {
        fprintf(stderr, "su: no account named %s\n", user);
        return 1;
    }
    strcpy(request.name, user);
    read_password("Password: ", request.password, sizeof(request.password));
    const long r = instantos_syscall(SYS_ACCOUNTS, ACCOUNTS_BECOME, (long)&request, 0);
    wipe(&request, sizeof(request));
    if (r == -2) {
        fprintf(stderr, "su: no account named %s\n", user);
        return 1;
    }
    if (r != 0) {
        sleep(2);
        fprintf(stderr, "su: that password isn't right\n");
        return 1;
    }
    // The target's environment.
    char home[160];
    if (strcmp(user, "root") == 0) snprintf(home, sizeof(home), "/root");
    else snprintf(home, sizeof(home), "/Users/%s", user);
    setenv("HOME", home, 1);
    setenv("USER", user, 1);
    setenv("LOGNAME", user, 1);
    setenv("SHELL", "/bin/bash", 1);
    if (command) {
        execl("/bin/bash", "bash", "-c", command, (char*)NULL);
    } else {
        execl("/bin/bash", "bash", (char*)NULL);
    }
    perror("su: /bin/bash");
    return 1;
}
