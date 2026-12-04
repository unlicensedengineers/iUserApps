// play: plays WAV files through audio-manager (audio plan step 5).
//
//   play [-v VOLUME] FILE.wav...
//   play [-v VOLUME] --tone [SECONDS]   a 440 Hz test tone (default 2 s)
//
// PCM 16-bit or 32-bit float, mono or stereo, any rate from 8 to 192 kHz
// (audio-manager resamples to the device's 48 kHz). VOLUME is the stream's,
// 0..1 (default 1); the master volume is audioctl's.

#include <cstdint.hpp>
#include <cstdio.hpp>
#include <cstring.hpp>
#include <fcntl.h>
#include <new.hpp>
#include <syscall.hpp>
#include <instantos/audio.h>

namespace {

void out(const char* text) { std::write(1, text, std::strlen(text)); }

template <typename... Args>
void outf(const char* format, Args... args) {
    char line[256];
    std::snprintf(line, sizeof(line), format, args...);
    out(line);
}

struct Wav {
    std::uint32_t rate = 0;
    std::uint32_t channels = 0;
    std::uint32_t format = 0;   // IA_FORMAT_*
    const std::uint8_t* data = nullptr;
    std::uint64_t frames = 0;
};

std::uint16_t le16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | p[1] << 8); }
std::uint32_t le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
           static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
}

// The fmt and data chunks of a RIFF/WAVE file; an error message or nullptr.
const char* parseWav(const std::uint8_t* file, std::uint64_t size, Wav* wav) {
    if (size < 12 || std::memcmp(file, "RIFF", 4) != 0 || std::memcmp(file + 8, "WAVE", 4) != 0) {
        return "not a WAV file";
    }
    std::uint16_t tag = 0, bits = 0, blockAlign = 0;
    bool haveFmt = false;
    std::uint64_t at = 12;
    while (at + 8 <= size) {
        const std::uint8_t* chunk = file + at;
        std::uint64_t length = le32(chunk + 4);
        const std::uint64_t body = at + 8;
        if (std::memcmp(chunk, "fmt ", 4) == 0 && length >= 16 && body + 16 <= size) {
            tag = le16(file + body);
            wav->channels = le16(file + body + 2);
            wav->rate = le32(file + body + 4);
            blockAlign = le16(file + body + 12);
            bits = le16(file + body + 14);
            if (tag == 0xFFFE && length >= 26) tag = le16(file + body + 24);   // WAVE_FORMAT_EXTENSIBLE
            haveFmt = true;
        } else if (std::memcmp(chunk, "data", 4) == 0) {
            if (!haveFmt) return "data before fmt";
            // A writer killed mid-file leaves 0 or too much: take what is there.
            if (length == 0 || body + length > size) length = size - body;
            if (tag == 1 && bits == 16) {
                wav->format = IA_FORMAT_S16;
            } else if (tag == 3 && bits == 32) {
                wav->format = IA_FORMAT_F32;
            } else {
                return "only 16-bit PCM and 32-bit float are played";
            }
            if (wav->channels < 1 || wav->channels > 2) return "only mono and stereo are played";
            if (wav->rate < 8000 || wav->rate > 192000) return "the rate must be 8000..192000 Hz";
            if (blockAlign != wav->channels * bits / 8) return "odd block alignment";
            wav->data = file + body;
            wav->frames = length / blockAlign;
            return nullptr;
        }
        at = body + length + (length & 1);
    }
    return "no data chunk";
}

const char* statusName(int status) {
    switch (status) {
    case IA_ERR_NO_SERVICE: return "audio-manager is not running";
    case IA_ERR_NO_DEVICE: return "no audio device";
    case IA_ERR_BUSY: return "the device is busy";
    case IA_ERR_INVALID: return "invalid stream";
    case IA_ERR_NO_MEMORY: return "out of memory";
    case IA_ERR_CLOSED: return "the stream was closed";
    default: return "I/O error";
    }
}

// "0.5" and friends, 0..1; -1 if it is not one.
float parseVolume(const char* text) {
    float value = 0.0f;
    float scale = 0.0f;
    bool digits = false;
    for (const char* p = text; *p; ++p) {
        if (*p >= '0' && *p <= '9') {
            digits = true;
            if (scale == 0.0f) {
                value = value * 10.0f + static_cast<float>(*p - '0');
            } else {
                value += static_cast<float>(*p - '0') * scale;
                scale /= 10.0f;
            }
        } else if (*p == '.' && scale == 0.0f) {
            scale = 0.1f;
        } else {
            return -1.0f;
        }
    }
    return digits && value <= 1.0f ? value : -1.0f;
}

int playPcm(const char* path, const Wav& wav, float volume);

int playFile(const char* path, float volume) {
    std::Stat st {};
    if (std::stat(path, &st) == static_cast<std::uint64_t>(-1) || st.st_size == 0) {
        outf("play: %s: cannot read it\n", path);
        return 1;
    }
    const std::uint64_t size = static_cast<std::uint64_t>(st.st_size);
    auto* file = new (std::nothrow) std::uint8_t[size];
    const std::FileHandle fd = std::open(path, O_RDONLY);
    if (!file || fd == static_cast<std::uint64_t>(-1)) {
        outf("play: %s: cannot read it\n", path);
        delete[] file;
        return 1;
    }
    std::uint64_t got = 0;
    while (got < size) {
        const std::uint64_t n = std::read(fd, file + got, size - got);
        if (n == 0 || n == static_cast<std::uint64_t>(-1)) break;
        got += n;
    }
    std::close(fd);

    Wav wav;
    if (const char* error = parseWav(file, got, &wav)) {
        outf("play: %s: %s\n", path, error);
        delete[] file;
        return 1;
    }
    const int result = playPcm(path, wav, volume);
    delete[] file;
    return result;
}

// A 440 Hz sine at -10 dB, 48 kHz stereo, faded in and out over 10 ms.
int playTone(std::uint32_t seconds, float volume) {
    const std::uint64_t frames = 48000ull * seconds;
    auto* pcm = new (std::nothrow) std::int16_t[frames * 2];
    if (!pcm) {
        out("play: out of memory\n");
        return 1;
    }
    // y[n] = 2 cos(w) y[n-1] - y[n-2], cos(w) by its series (w is small).
    const double w = 2.0 * 3.14159265358979 * 440.0 / 48000.0;
    const double c = 1.0 - w * w / 2.0 + w * w * w * w / 24.0;
    double y1 = 0.0;
    double y2 = -(w - w * w * w / 6.0);   // sin(-w)
    for (std::uint64_t n = 0; n < frames; ++n) {
        const double y = 2.0 * c * y1 - y2;
        y2 = y1;
        y1 = y;
        double env = 1.0;
        if (n < 480) env = static_cast<double>(n) / 480.0;
        if (frames - n < 480) env = static_cast<double>(frames - n) / 480.0;
        const auto v = static_cast<std::int16_t>(y2 * env * 0.316 * 32767.0);
        pcm[2 * n] = v;
        pcm[2 * n + 1] = v;
    }
    Wav wav;
    wav.rate = 48000;
    wav.channels = 2;
    wav.format = IA_FORMAT_S16;
    wav.data = reinterpret_cast<const std::uint8_t*>(pcm);
    wav.frames = frames;
    const int result = playPcm("tone", wav, volume);
    delete[] pcm;
    return result;
}

int playPcm(const char* path, const Wav& wav, float volume) {
    ia_stream stream;
    int status = ia_open(&stream, wav.rate, wav.channels, wav.format, 0);
    if (status == IA_OK && volume < 1.0f) status = ia_set_volume(&stream, volume, 0);
    if (status != IA_OK) {
        outf("play: %s: %s\n", path, statusName(status));
        return 1;
    }
    const std::uint32_t frameBytes = wav.channels * (wav.format == IA_FORMAT_F32 ? 4 : 2);
    std::uint64_t done = 0;
    while (done < wav.frames && status == IA_OK) {
        const std::uint64_t left = wav.frames - done;
        const std::uint32_t chunk = left > 4096 ? 4096 : static_cast<std::uint32_t>(left);
        const long n = ia_write(&stream, wav.data + done * frameBytes, chunk, 1);
        if (n < 0) {
            status = static_cast<int>(n);
            break;
        }
        done += static_cast<std::uint64_t>(n);
    }
    if (status == IA_OK) status = ia_drain(&stream, wav.frames * 1000 / wav.rate + 2000);
    const std::uint64_t underruns = stream.ring->underruns;
    ia_close(&stream);
    if (status != IA_OK) {
        outf("play: %s: %s\n", path, statusName(status));
        return 1;
    }
    outf("play: %s: %u Hz, %u ch, %s, %llu frames, %llu underruns\n", path, wav.rate, wav.channels,
         wav.format == IA_FORMAT_F32 ? "f32" : "s16", static_cast<unsigned long long>(wav.frames),
         static_cast<unsigned long long>(underruns));
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    float volume = 1.0f;
    int first = 1;
    if (argc > 2 && std::strcmp(argv[1], "-v") == 0) {
        volume = parseVolume(argv[2]);
        first = 3;
    }
    if (first < argc && volume >= 0.0f && std::strcmp(argv[first], "--tone") == 0 && argc - first <= 2) {
        std::uint32_t seconds = 2;
        if (argc - first == 2) {
            seconds = 0;
            for (const char* p = argv[first + 1]; *p; ++p) {
                if (*p < '0' || *p > '9' || seconds > 60) {
                    seconds = 0;
                    break;
                }
                seconds = seconds * 10 + static_cast<std::uint32_t>(*p - '0');
            }
        }
        if (seconds >= 1 && seconds <= 60) return playTone(seconds, volume);
    }
    if (first >= argc || volume < 0.0f) {
        out("usage: play [-v VOLUME 0..1] FILE.wav... | play [-v VOLUME] --tone [SECONDS 1..60]\n");
        return 2;
    }
    int result = 0;
    for (int i = first; i < argc; ++i) result |= playFile(argv[i], volume);
    return result;
}
