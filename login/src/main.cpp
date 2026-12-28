#include <cstdlib.hpp>
#include <cstring.hpp>
#include <new.hpp>
#include <service_protocol.hpp>

static void writeStr(const char* s) {
    std::serial_write(s, std::strlen(s));
}

static bool connectInputManager(std::Handle* outHandle) {
    if (outHandle == nullptr) {
        return false;
    }

    for (int attempt = 0; attempt < 500; ++attempt) {
        const std::Handle handle = std::service_connect(std::services::input_manager::NAME);
        if (handle != static_cast<std::Handle>(-1)) {
            *outHandle = handle;
            return true;
        }
        std::sleep(10);
    }

    return false;
}

static bool waitForService(const char* name, int attempts, int delayMs) {
    for (int attempt = 0; attempt < attempts; ++attempt) {
        const std::Handle handle = std::service_connect(name);
        if (handle != static_cast<std::Handle>(-1)) {
            std::close(handle);
            return true;
        }

        if (delayMs > 0) {
            std::sleep(static_cast<std::uint64_t>(delayMs));
        }
    }

    return false;
}

static std::uint64_t gCompositorPid = 0;   // 0: not ours (it was already there)

static bool ensureGraphicsCompositor(bool recovered = false, bool software = false, bool resized = false) {
    if (waitForService(std::services::graphics_compositor::NAME, 1, 0)) {
        return true;
    }

    // --greeter: the sign-in and lock screens (accounts); test images whose
    // /bin/login starts the compositor themselves get the desktop as root.
    const char* argv[6] = { "/bin/graphics-compositor", "--greeter" };
    int argc = 2;
    if (recovered) argv[argc++] = "--recovered";
    if (resized) argv[argc++] = "--resized";
    if (software) argv[argc++] = "--backend=software";
    argv[argc] = nullptr;
    gCompositorPid = 0;
    const std::uint64_t pid = std::spawn("/bin/graphics-compositor", argv);
    if (pid == static_cast<std::uint64_t>(-1)) {
        writeStr("Failed to start graphics-compositor.\n");
        return false;
    }
    gCompositorPid = pid;

    if (!waitForService(std::services::graphics_compositor::NAME, 100, 10)) {
        writeStr("Timed out waiting for graphics.compositor.\n");
        return false;
    }

    return true;
}

// The compositor ends by itself only to start again at another resolution
// (exit status kRestartStatus, its main.cpp); otherwise it crashed: start it
// again. Programs and their windows outlive it, and it puts the session back
// as it was, locked or not (greeter.cpp). Crashes within a minute of a start
// count: from the third on it draws without the GPU, and after the sixth it
// stays down, rather than flashing for good.
static void superviseCompositor() {
    constexpr std::uint64_t kSettledMs = 60000;
    constexpr int kSoftwareAfter = 3;
    constexpr int kGiveUpAfter = 6;
    constexpr int kRestartStatus = 75;
    int quick = 0;
    bool software = false;
    while (gCompositorPid != 0) {
        const std::uint64_t started = std::gettime();
        int status = 0;
        for (;;) {
            const std::int64_t r = static_cast<std::int64_t>(
                _syscall_impl(static_cast<std::uint64_t>(std::Syscall::Wait), gCompositorPid,
                              reinterpret_cast<std::uint64_t>(&status), 0));
            constexpr std::int64_t kNoChild = -10;
            if (r == static_cast<std::int64_t>(gCompositorPid) || r == kNoChild) break;
            std::sleep(100);   // interrupted
        }
        if ((status & 0x7f) == 0 && ((status >> 8) & 0xff) == kRestartStatus) {
            ensureGraphicsCompositor(true, software, true);
            continue;
        }
        quick = std::gettime() - started < kSettledMs ? quick + 1 : 1;
        if (quick >= kGiveUpAfter) {
            writeStr("[login] the desktop keeps crashing: not started again\n");
            return;
        }
        software = quick >= kSoftwareAfter;
        writeStr(software ? "[login] the desktop crashed: starting it again, without the GPU\n"
                          : "[login] the desktop crashed: starting it again\n");
        std::sleep(200);
        ensureGraphicsCompositor(true, software);
    }
}

// A one-shot test script: when the disk's root holds /autorun.sh (F:\AUTORUN.SH
// from Windows on the PC), it is renamed to /autorun.old, so it runs on this
// boot only, and bash runs it once the desktop has settled. tools/pc-run.ps1
// writes it (ending in `reboot`) and boots InstantOS once with BootNext, so
// the restart lands back in Windows.
static void runAutorun() {
    std::Stat st = {};
    if (static_cast<std::int64_t>(std::stat("/autorun.sh", &st)) < 0) {
        return;
    }
    std::unlink("/autorun.old");
    const std::uint64_t renamed = _syscall_impl(
        static_cast<std::uint64_t>(std::Syscall::Rename),
        reinterpret_cast<std::uint64_t>("/autorun.sh"),
        reinterpret_cast<std::uint64_t>("/autorun.old"));
    if (static_cast<std::int64_t>(renamed) < 0) {
        writeStr("[login] autorun: could not rename /autorun.sh; not running it\n");
        return;
    }
    std::sleep(3000);   // let the compositor, taskbar and services settle
    writeStr("[login] autorun: running /autorun.old\n");
    const char* const argv[] = { "/bin/bash", "/autorun.old", nullptr };
    const char* const env[] = { "PATH=/usr/local/bin:/usr/local/sbin:/usr/bin:/usr/sbin:/bin:/sbin", "LANG=en_US.UTF-8", nullptr };
    if (std::spawn("/bin/bash", argv, env) == static_cast<std::uint64_t>(-1)) {
        writeStr("[login] autorun: could not start /bin/bash\n");
    }
}

static char eventChar(const std::Event& event) {
    if (event.type != std::EventType::Key || event.key.action == std::KeyEventAction::Release) {
        return 0;
    }
    // Ctrl, Alt and Super combinations type nothing into a name or password.
    if ((event.key.modifiers & (std::KeyModifierControl | std::KeyModifierAlt | std::KeyModifierSuper)) != 0) {
        return 0;
    }

    if (event.key.keycode == std::KeyEnter || event.key.keycode == std::KeypadEnter) {
        return '\n';
    }
    if (event.key.keycode == std::KeyBackspace) {
        return '\b';
    }
    return event.key.text[0];
}

static int readLine(std::Handle inputQueue, char* buf, int maxLen, bool maskInput) {
    int n = 0;
    while (n < maxLen - 1) {
        std::Event event = {};
        if (std::event_wait(inputQueue, &event) != 0) {
            break;
        }

        const char c = eventChar(event);
        if (c == 0) {
            continue;
        }

        if (c == '\n' || c == '\r') break;
        if (c == '\b') {
            if (n > 0) {
                --n;
                writeStr("\b \b");
            }
            continue;
        }

        buf[n++] = c;
        if (maskInput) {
            writeStr("*");
        } else {
            char out[2] = { c, '\0' };
            writeStr(out);
        }
    }
    buf[n] = '\0';
    writeStr("\n");
    return n;
}

int main([[maybe_unused]] int argc, [[maybe_unused]] char** argv) {
    std::Handle inputQueue = static_cast<std::Handle>(-1);
    if (!connectInputManager(&inputQueue)) {
        writeStr("Failed to connect to input.manager.\n");
        return 1;
    }

    while (true) {
        char username[32];
        char password[64];
        std::memset(username, 0, sizeof(username));
        std::memset(password, 0, sizeof(password));

        //  writeStr("login: ");
        //  readLine(inputQueue, username, sizeof(username), false);

        //  writeStr("password: ");
        //  readLine(inputQueue, password, sizeof(password), true);

        std::LoginInfo info;
        std::memset(&info, 0, sizeof(info));
        std::memcpy(info.username, "root", sizeof(info.username));
        std::memcpy(info.password, "root", sizeof(info.password));

        std::uint64_t result = std::login(info);
        if (result != static_cast<std::uint64_t>(-1)) {
            writeStr("Login successful.\n");
            if (ensureGraphicsCompositor()) {
                runAutorun();
            }
            std::yield();
            std::close(inputQueue);
            superviseCompositor();
            std::exit(0);
        } else {
            writeStr("Login failed.\n");
        }
    }
}
