// audioctl: audio-manager's state and the master volume (audio plan step 5).
//
//   audioctl                    show the state
//   audioctl volume PERCENT     set the master volume, 0..100
//   audioctl mute on|off|toggle
//   audioctl latency MS         how far ahead audio-manager mixes (0: default)
//   audioctl devices            the output devices (* the one playing)
//   audioctl device N|auto      play through device N, or the one plugged in last

#include <cstdint.hpp>
#include <cstdio.hpp>
#include <cstring.hpp>
#include <syscall.hpp>
#include <instantos/audio.h>

namespace {

void out(const char* text) { std::write(1, text, std::strlen(text)); }

int usage() {
    out("usage: audioctl [volume PERCENT | mute on|off|toggle | latency MS | devices | device N|auto]\n");
    return 2;
}

bool parsePercent(const char* text, std::uint32_t* value) {
    std::uint32_t v = 0;
    if (!*text) return false;
    for (const char* p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + static_cast<std::uint32_t>(*p - '0');
        if (v > 100) return false;
    }
    *value = v;
    return true;
}

int listDevices() {
    ia_reply state {};
    const bool manager = ia_master(IA_KEEP, IA_KEEP, &state) == IA_OK;
    int shown = 0;
    for (std::uint32_t i = 0; i < 8; ++i) {
        ia_device_info info {};
        if (ia_device(i, &info) != IA_OK) break;
        if (!info.present) continue;
        const bool current = manager && state.device == i;
        char line[192];
        std::snprintf(line, sizeof(line), "%u%s %s (%s), %u Hz %u ch", i,
                      current ? (state.device_auto ? " *auto" : " *") : "", info.label, info.name, info.rate,
                      info.channels);
        out(line);
        out("\n");
        ++shown;
    }
    if (!shown) out("audioctl: no audio devices\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::uint32_t volume = IA_KEEP;
    std::uint32_t mute = IA_KEEP;
    ia_reply state {};
    if (argc == 3 && std::strcmp(argv[1], "volume") == 0) {
        if (!parsePercent(argv[2], &volume)) return usage();
    } else if (argc == 3 && std::strcmp(argv[1], "mute") == 0) {
        if (std::strcmp(argv[2], "on") == 0) {
            mute = 1;
        } else if (std::strcmp(argv[2], "off") == 0) {
            mute = 0;
        } else if (std::strcmp(argv[2], "toggle") == 0) {
            if (ia_master(IA_KEEP, IA_KEEP, &state) != IA_OK) {
                out("audioctl: audio-manager is not running\n");
                return 1;
            }
            mute = state.master_mute ? 0 : 1;
        } else {
            return usage();
        }
    } else if (argc == 3 && std::strcmp(argv[1], "latency") == 0) {
        std::uint32_t ms = 0;
        for (const char* p = argv[2]; *p; ++p) {
            if (*p < '0' || *p > '9' || ms > 1000) return usage();
            ms = ms * 10 + static_cast<std::uint32_t>(*p - '0');
        }
        if (!*argv[2] || ia_set_latency(ms, &state) != IA_OK) {
            out("audioctl: audio-manager is not running\n");
            return 1;
        }
    } else if (argc == 2 && std::strcmp(argv[1], "devices") == 0) {
        return listDevices();
    } else if (argc == 3 && std::strcmp(argv[1], "device") == 0) {
        std::uint32_t index = IA_KEEP;
        if (std::strcmp(argv[2], "auto") != 0 && !parsePercent(argv[2], &index)) return usage();
        const int status = ia_set_device(index, &state);
        if (status == IA_ERR_NO_DEVICE) {
            out("audioctl: no such device (audioctl devices lists them)\n");
            return 1;
        }
        if (status != IA_OK) {
            out("audioctl: audio-manager is not running\n");
            return 1;
        }
    } else if (argc != 1) {
        return usage();
    }
    if (ia_master(volume, mute, &state) != IA_OK) {
        out("audioctl: audio-manager is not running\n");
        return 1;
    }
    char line[256];
    const char* jacks = state.jacks == 0 ? "none" : state.jacks == 1 ? "headphone" : state.jacks == 2 ? "line-out" : "headphone, line-out";
    std::snprintf(line, sizeof(line),
                  "audioctl: master %u%%%s, %s, %u streams, jacks: %s, latency %u ms, %u underruns\n",
                  state.master_volume, state.master_mute ? " muted" : "",
                  !state.has_device ? "no device" : state.device_open ? "device open" : "device idle",
                  state.streams, jacks, state.latency_frames * 1000 / state.device_rate, state.underruns);
    out(line);
    if (state.device != IA_KEEP) {
        ia_device_info info {};
        if (ia_device(state.device, &info) == IA_OK) {
            std::snprintf(line, sizeof(line), "audioctl: output %u: %s%s\n", state.device, info.label,
                          state.device_auto ? " (auto)" : "");
            out(line);
        }
    }
    return 0;
}
