// mic-test (MICT00001): is there a microphone the PS4 lets an app read, and which way of opening it works?
//
// At the start it tries every way of opening the microphone (sceAudioInOpen's types, the system user,
// sceAudioInHqOpen at 48 kHz), reads half a second from each and writes what happened to
// /data/mic-test/mic-test.log. Then it listens live on the first way that worked and shows the level and
// the waveform.
//   Square    next way of opening it
//   Cross     loopback on/off (hear the mic through the TV; mind the feedback)
//   Triangle  record 5 seconds to /data/mic-test/record.wav
//   Options   quit
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "menu_font.h"

#ifndef MIC_TEST_VERSION
#define MIC_TEST_VERSION "00.00"
#endif

extern "C" {
int sceAudioInOpen(int userId, unsigned type, unsigned index, unsigned len, unsigned freq, unsigned param);
int sceAudioInHqOpen(int userId, unsigned type, unsigned index, unsigned timeMode, unsigned len, unsigned freq, unsigned param);
int sceAudioInInput(int handle, void *dest);
int sceAudioInClose(int handle);
int sceAudioInGetSilentState(int handle);
int sceAudioOutInit(void);
int sceAudioOutOpen(int userId, int type, int index, unsigned len, unsigned freq, unsigned param);
int sceAudioOutOutput(int handle, const void *buf);
int sceAudioOutClose(int handle);
int sceUserServiceInitialize(void *params);
int sceUserServiceGetInitialUser(int *user);
int scePadInit(void);
int scePadOpen(int userId, int type, int index, void *param);
int scePadReadState(int handle, void *data);
int sceVideoOutOpen(int userId, int type, int index, const void *param);
void sceVideoOutSetBufferAttribute(void *attr, uint32_t format, uint32_t tiling, uint32_t aspect, uint32_t w, uint32_t h, uint32_t pitch);
int sceVideoOutRegisterBuffers(int handle, int start, void *const *addrs, int count, const void *attr);
int sceVideoOutSubmitFlip(int handle, int index, unsigned mode, int64_t arg);
int sceVideoOutGetFlipStatus(int handle, void *status);
int sceSystemServiceHideSplashScreen(void);
int sceKernelAllocateDirectMemory(off_t start, off_t end, size_t len, size_t align, int type, off_t *phys);
int sceKernelMapDirectMemory(void **addr, size_t len, int prot, int flags, off_t phys, size_t align);
size_t sceKernelGetDirectMemorySize(void);
}

namespace {

constexpr int W = 1920, H = 1080;
constexpr unsigned GRAIN = 256;
const char *const DIR = "/data/mic-test";

// ---- log ----------------------------------------------------------------------------------------
std::mutex g_log_mutex;
std::vector<std::string> g_lines;  // the screen's copy of the log (last lines)
FILE *g_log = nullptr;

void say(const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lock(g_log_mutex);
    printf("[mic-test] %s\n", line);
    fflush(stdout);
    if (g_log) {
        fprintf(g_log, "%s\n", line);
        fflush(g_log);
    }
    g_lines.emplace_back(line);
    if (g_lines.size() > 14)
        g_lines.erase(g_lines.begin());
}

// ---- the ways of opening the microphone -----------------------------------------------------------
struct Way {
    const char *name;
    int user;  // -1: the initial user, else this id
    unsigned type;
    bool hq;
    unsigned freq;
};
const Way WAYS[] = {
    {"Open VoiceChat (type 0), user, 16 kHz", -1, 0, false, 16000},
    {"Open General (type 1), user, 16 kHz", -1, 1, false, 16000},
    {"Open VoiceRecognition (type 5), user, 16 kHz", -1, 5, false, 16000},
    {"Open General (type 1), system user 255, 16 kHz", 255, 1, false, 16000},
    {"HqOpen VoiceChat (type 0), user, 48 kHz", -1, 0, true, 48000},
    {"HqOpen General (type 1), user, 48 kHz", -1, 1, true, 48000},
};
constexpr int NWAYS = sizeof WAYS / sizeof WAYS[0];

int g_user = -1;
int open_way(int i) {
    const Way &w = WAYS[i];
    const int user = w.user < 0 ? g_user : w.user;
    return w.hq ? sceAudioInHqOpen(user, w.type, 0, 0, GRAIN, w.freq, 0) : sceAudioInOpen(user, w.type, 0, GRAIN, w.freq, 0);
}

struct Result {
    int open_rc = 0;      // the handle, or the error
    int input_rc = 0;     // the last sceAudioInInput result
    int silent = 0;       // sceAudioInGetSilentState
    int peak = -1;        // the loudest sample in the probe; -1 not probed
    bool probed = false;
};
Result g_results[NWAYS];

// ---- capture --------------------------------------------------------------------------------------
std::atomic<int> g_way{-1};      // the way listened to now; -1 still probing
std::atomic<int> g_want{-1};     // the way asked for (Square)
std::atomic<int> g_open_rc{0};
std::atomic<int> g_input_rc{0};
std::atomic<int> g_silent{0};
std::atomic<int> g_level{0};     // the last grain's peak, 0..32767
std::atomic<int> g_rms{0};
std::atomic<uint64_t> g_grains{0};
std::atomic<bool> g_quit{false};
std::atomic<bool> g_loopback{false};
std::atomic<int> g_rate{16000};

std::mutex g_wave_mutex;
int16_t g_wave[2048];            // the newest samples, for the waveform
std::vector<int16_t> g_loop;     // samples waiting for the loopback (at g_rate)
std::vector<int16_t> g_rec;      // the recording
std::atomic<int> g_rec_left{0};  // samples still to record

void write_wav(const std::vector<int16_t> &s, int rate) {
    char path[128];
    snprintf(path, sizeof path, "%s/record.wav", DIR);
    FILE *f = fopen(path, "wb");
    if (!f) {
        say("record: cannot write %s", path);
        return;
    }
    const uint32_t bytes = static_cast<uint32_t>(s.size() * 2), riff = 36 + bytes, fmt_len = 16, byte_rate = rate * 2;
    const uint16_t pcm = 1, ch = 1, align = 2, bits = 16;
    const uint32_t urate = rate;
    fwrite("RIFF", 1, 4, f), fwrite(&riff, 4, 1, f), fwrite("WAVEfmt ", 1, 8, f), fwrite(&fmt_len, 4, 1, f);
    fwrite(&pcm, 2, 1, f), fwrite(&ch, 2, 1, f), fwrite(&urate, 4, 1, f), fwrite(&byte_rate, 4, 1, f);
    fwrite(&align, 2, 1, f), fwrite(&bits, 2, 1, f), fwrite("data", 1, 4, f), fwrite(&bytes, 4, 1, f);
    fwrite(s.data(), 2, s.size(), f);
    fclose(f);
    say("record: %u samples (%.1f s, %d Hz) in %s", static_cast<unsigned>(s.size()), s.size() / double(rate), rate, path);
}

void take(const int16_t *g, int n) {
    int peak = 0;
    double sq = 0;
    for (int i = 0; i < n; i++) {
        const int a = g[i] < 0 ? -g[i] : g[i];
        peak = a > peak ? a : peak;
        sq += double(g[i]) * g[i];
    }
    g_level.store(peak);
    g_rms.store(n ? static_cast<int>(std::sqrt(sq / n)) : 0);
    g_grains.fetch_add(1);
    std::lock_guard<std::mutex> lock(g_wave_mutex);
    memmove(g_wave, g_wave + n, (2048 - n) * 2);
    memcpy(g_wave + 2048 - n, g, n * 2);
    if (g_loopback.load()) {
        g_loop.insert(g_loop.end(), g, g + n);
        const size_t most = g_rate.load() / 4;  // keep the delay under 1/4 s
        if (g_loop.size() > most)
            g_loop.erase(g_loop.begin(), g_loop.end() - most / 4);
    }
    if (g_rec_left.load() > 0) {
        const int k = n < g_rec_left.load() ? n : g_rec_left.load();
        g_rec.insert(g_rec.end(), g, g + k);
        if (g_rec_left.fetch_sub(k) == k) {
            std::vector<int16_t> done;
            done.swap(g_rec);
            const int rate = g_rate.load();
            std::thread([done, rate] { write_wav(done, rate); }).detach();
        }
    }
}

double ms_now() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

void capture_thread() {
    int16_t grain[GRAIN * 2];
    // 1. the probe: every way, half a second each
    for (int i = 0; i < NWAYS && !g_quit.load(); i++) {
        Result &r = g_results[i];
        r.open_rc = open_way(i);
        if (r.open_rc < 0) {
            r.probed = true;
            say("%d. %s: open failed 0x%08x", i + 1, WAYS[i].name, static_cast<unsigned>(r.open_rc));
            continue;
        }
        g_open_rc.store(r.open_rc);
        r.silent = sceAudioInGetSilentState(r.open_rc);
        int peak = 0, reads = 0, fails = 0;
        const double end = ms_now() + 500;
        while (ms_now() < end && reads < 400) {
            const int n = sceAudioInInput(r.open_rc, grain);
            r.input_rc = n;
            reads++;
            if (n <= 0) {
                fails++;
                usleep(5000);
                continue;
            }
            for (int k = 0; k < n && k < static_cast<int>(GRAIN); k++)
                peak = std::max(peak, std::abs(static_cast<int>(grain[k])));
        }
        r.peak = peak;
        r.probed = true;
        say("%d. %s: opened (handle %d), silent state 0x%x, %d reads (%d failed, last 0x%x), peak %d", i + 1, WAYS[i].name,
            r.open_rc, static_cast<unsigned>(r.silent), reads, fails, static_cast<unsigned>(r.input_rc), peak);
        sceAudioInClose(r.open_rc);
    }
    int first = -1;
    for (int i = 0; i < NWAYS; i++)
        if (g_results[i].open_rc >= 0) {
            first = i;
            break;
        }
    say(first < 0 ? "== no way of opening the microphone worked" : "== listening on way %d", first + 1);
    if (first < 0)
        first = 0;
    g_want.store(first);

    // 2. live, on the way asked for
    while (!g_quit.load()) {
        const int way = g_want.load();
        const int h = open_way(way);
        g_way.store(way);
        g_open_rc.store(h);
        g_rate.store(WAYS[way].freq);
        if (h < 0) {
            g_level.store(0);
            g_rms.store(0);
            while (g_want.load() == way && !g_quit.load())
                usleep(20000);
            continue;
        }
        double next_silent = 0;
        while (g_want.load() == way && !g_quit.load()) {
            const int n = sceAudioInInput(h, grain);
            g_input_rc.store(n);
            if (ms_now() > next_silent) {
                g_silent.store(sceAudioInGetSilentState(h));
                next_silent = ms_now() + 250;
            }
            if (n <= 0) {
                usleep(5000);
                continue;
            }
            take(grain, n < static_cast<int>(GRAIN) ? n : static_cast<int>(GRAIN));
        }
        sceAudioInClose(h);
    }
}

// the loopback: the mic's samples at 48 kHz on the main output, silence when there are none
void output_thread() {
    sceAudioOutInit();
    const int out = sceAudioOutOpen(g_user, 0 /* main */, 0, GRAIN, 48000, 0 /* S16 mono */);
    say("loopback output: sceAudioOutOpen = 0x%08x", static_cast<unsigned>(out));
    if (out < 0)
        return;
    int16_t buf[GRAIN];
    double pos = 0;
    while (!g_quit.load()) {
        memset(buf, 0, sizeof buf);
        if (g_loopback.load()) {
            const double step = g_rate.load() / 48000.0;
            std::lock_guard<std::mutex> lock(g_wave_mutex);
            const size_t have = g_loop.size();
            unsigned i = 0;
            for (; i < GRAIN && static_cast<size_t>(pos) + 1 < have; i++, pos += step) {
                const size_t a = static_cast<size_t>(pos);
                const double f = pos - a;
                buf[i] = static_cast<int16_t>(g_loop[a] * (1 - f) + g_loop[a + 1] * f);
            }
            const size_t used = static_cast<size_t>(pos);
            g_loop.erase(g_loop.begin(), g_loop.begin() + std::min(used, have));
            pos -= used;
        } else {
            std::lock_guard<std::mutex> lock(g_wave_mutex);
            g_loop.clear();
            pos = 0;
        }
        sceAudioOutOutput(out, buf);  // blocks for the grain (5.3 ms)
    }
    sceAudioOutClose(out);
}

// ---- screen ---------------------------------------------------------------------------------------
int g_video = -1;
uint32_t *g_buffers[2];
std::vector<uint32_t> g_canvas(static_cast<size_t>(W) * H);
int g_current = 0;
int64_t g_flips = 0;

bool screen_open() {
    g_video = sceVideoOutOpen(0xff, 0, 0, nullptr);
    if (g_video < 0)
        return false;
    constexpr size_t SIZE = 8ull << 20;
    off_t phys = 0;
    void *base = nullptr;
    if (sceKernelAllocateDirectMemory(0, static_cast<off_t>(sceKernelGetDirectMemorySize()), 2 * SIZE, 2 << 20, 3 /* WC garlic */, &phys) != 0 ||
        sceKernelMapDirectMemory(&base, 2 * SIZE, 0x33, 0, phys, 2 << 20) != 0)
        return false;
    g_buffers[0] = static_cast<uint32_t *>(base);
    g_buffers[1] = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(base) + SIZE);
    void *addrs[2] = {g_buffers[0], g_buffers[1]};
    alignas(16) uint8_t attr[64] = {};
    sceVideoOutSetBufferAttribute(attr, 0x80000000u /* A8B8G8R8 sRGB */, 1 /* linear */, 0, W, H, W);
    return sceVideoOutRegisterBuffers(g_video, 0, addrs, 2, attr) >= 0;
}

void screen_flip() {
    if (g_flips) {
        for (int i = 0; i < 80; i++) {
            struct {
                uint64_t count, processTime, tsc;
                int64_t flipArg;
                uint64_t submitTsc, reserved0;
                int32_t gcQueueNum, flipPendingNum, currentBuffer;
                uint32_t reserved1;
            } st{};
            if (sceVideoOutGetFlipStatus(g_video, &st) < 0 || st.flipArg >= g_flips)
                break;
            usleep(500);
        }
    }
    memcpy(g_buffers[g_current], g_canvas.data(), g_canvas.size() * 4);
    __builtin_ia32_sfence();
    sceVideoOutSubmitFlip(g_video, g_current, 1 /* vsync */, ++g_flips);
    if (g_flips == 1)
        sceSystemServiceHideSplashScreen();
    g_current ^= 1;
}

// colours as 0xRRGGBB; the buffer holds 0xAABBGGRR
uint32_t px(uint32_t rgb) { return 0xff000000u | ((rgb & 0xff) << 16) | (rgb & 0xff00) | ((rgb >> 16) & 0xff); }

void fill(int x, int y, int w, int h, uint32_t rgb) {
    const uint32_t c = px(rgb);
    for (int j = std::max(0, y); j < std::min(H, y + h); j++)
        for (int i = std::max(0, x); i < std::min(W, x + w); i++)
            g_canvas[static_cast<size_t>(j) * W + i] = c;
}

int text(const MenuFont &f, int x, int y, uint32_t rgb, const char *fmt, ...) {
    char s[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    const uint32_t r = (rgb >> 16) & 0xff, g = (rgb >> 8) & 0xff, b = rgb & 0xff;
    for (const char *p = s; *p; p++) {
        if (*p < 32 || *p > 126)
            continue;
        const MenuGlyph &gl = f.glyphs[*p - 32];
        for (int j = 0; j < gl.h; j++) {
            const int py = y + gl.yoff + j;
            if (py < 0 || py >= H)
                continue;
            const uint8_t *src = f.atlas + static_cast<size_t>(gl.y + j) * f.width + gl.x;
            for (int i = 0; i < gl.w; i++) {
                const int pxx = x + gl.xoff + i;
                const unsigned a = src[i];
                if (!a || pxx < 0 || pxx >= W)
                    continue;
                uint32_t &d = g_canvas[static_cast<size_t>(py) * W + pxx];
                const unsigned dr = d & 0xff, dg = (d >> 8) & 0xff, db = (d >> 16) & 0xff;
                d = 0xff000000u | (((b * a + db * (255 - a)) / 255) << 16) | (((g * a + dg * (255 - a)) / 255) << 8) |
                    ((r * a + dr * (255 - a)) / 255);
            }
        }
        x += gl.adv;
    }
    return x;
}

double db(int v) { return v > 0 ? 20 * std::log10(v / 32767.0) : -96; }

void draw(int hold) {
    fill(0, 0, W, H, 0x10141c);
    text(font_title, 80, 50, 0xffffff, "Microphone test");
    text(font_small, 82, 140, 0x8090a8, "v" MIC_TEST_VERSION "   user %d   log: /data/mic-test/mic-test.log", g_user);

    const int way = g_way.load();
    if (way < 0) {
        int done = 0;
        for (auto &r : g_results)
            done += r.probed;
        text(font_item, 80, 220, 0xffd060, "Trying every way of opening the microphone (%d of %d)...", done, NWAYS);
    } else {
        const int rc = g_open_rc.load();
        text(font_item, 80, 210, 0xffffff, "Way %d: %s", way + 1, WAYS[way].name);
        if (rc < 0)
            text(font_item, 80, 270, 0xff6060, "Open failed: 0x%08X", static_cast<unsigned>(rc));
        else
            text(font_item, 80, 270, 0x80e080, "Open: handle %d   input: %d   silent state: 0x%X   grains: %llu", rc,
                 g_input_rc.load(), static_cast<unsigned>(g_silent.load()), static_cast<unsigned long long>(g_grains.load()));

        // level bar
        const int lvl = g_level.load(), bx = 80, by = 350, bw = 1760, bh = 60;
        fill(bx, by, bw, bh, 0x252c3a);
        const auto pos = [&](int v) { return static_cast<int>(bw * std::max(0.0, (db(v) + 60) / 60)); };
        const int lw = pos(lvl);
        fill(bx, by, lw, bh, lvl > 29000 ? 0xff5040 : lvl > 8000 ? 0xffc040 : 0x40d070);
        fill(bx + pos(hold) - 3, by, 6, bh, 0xffffff);
        text(font_small, bx, by + bh + 12, 0xc0c8d8, "peak %d (%.1f dB)   rms %d   hold %.1f dB", lvl, db(lvl), g_rms.load(), db(hold));

        // waveform
        const int wy = 560, wh = 220;
        fill(bx, wy - wh / 2, bw, wh, 0x181e28);
        fill(bx, wy, bw, 1, 0x404858);
        std::lock_guard<std::mutex> lock(g_wave_mutex);
        for (int x = 0; x < bw; x++) {
            const int v = g_wave[x * 2048 / bw];
            const int y = wy - v * (wh / 2) / 32768;
            fill(bx + x, std::min(y, wy), 1, std::abs(y - wy) + 1, 0x60a0ff);
        }
    }

    int y = 690;
    {
        std::lock_guard<std::mutex> lock(g_log_mutex);
        const size_t from = g_lines.size() > 8 ? g_lines.size() - 8 : 0;
        for (size_t i = from; i < g_lines.size(); i++, y += 34)
            text(font_label, 80, y, 0xa8b0c0, "%s", g_lines[i].c_str());
    }
    const int rec = g_rec_left.load();
    text(font_small, 80, 1000, 0xffffff, "[] next way     X loopback: %s     /\\ %s     OPTIONS quit",
         g_loopback.load() ? "ON" : "off", rec > 0 ? "recording..." : "record 5 s");
}

} // namespace

int main() {
    mkdir(DIR, 0777);
    g_log = fopen("/data/mic-test/mic-test.log", "w");
    say("mic-test v" MIC_TEST_VERSION);
    const int us = sceUserServiceInitialize(nullptr);
    const int ur = sceUserServiceGetInitialUser(&g_user);
    say("sceUserServiceInitialize 0x%08x, initial user 0x%08x (rc 0x%08x)", static_cast<unsigned>(us), static_cast<unsigned>(g_user),
        static_cast<unsigned>(ur));
    if (!screen_open())
        say("no screen (VideoOut %d)", g_video);
    scePadInit();
    const int pad = scePadOpen(g_user, 0, 0, nullptr);
    say("scePadOpen 0x%08x", static_cast<unsigned>(pad));

    std::thread cap(capture_thread), out(output_thread);
    uint32_t last = 0;
    int hold = 0;
    double hold_until = 0;
    while (!g_quit.load()) {
        alignas(16) uint8_t data[128] = {};
        uint32_t buttons = 0;
        if (pad >= 0 && scePadReadState(pad, data) == 0)
            memcpy(&buttons, data, 4);
        const uint32_t pressed = buttons & ~last;
        last = buttons;
        if (pressed & 0x0008)  // Options
            g_quit.store(true);
        if ((pressed & 0x8000) && g_way.load() >= 0) {  // Square
            g_want.store((g_want.load() + 1) % NWAYS);
            say("switching to way %d", g_want.load() + 1);
        }
        if (pressed & 0x4000) {  // Cross
            g_loopback.store(!g_loopback.load());
            say("loopback %s", g_loopback.load() ? "on" : "off");
        }
        if ((pressed & 0x1000) && g_way.load() >= 0 && g_rec_left.load() <= 0) {  // Triangle
            {
                std::lock_guard<std::mutex> lock(g_wave_mutex);
                g_rec.clear();
            }
            g_rec_left.store(g_rate.load() * 5);
            say("recording 5 s at %d Hz", g_rate.load());
        }
        const int lvl = g_level.load();
        if (lvl >= hold || ms_now() > hold_until) {
            hold = lvl;
            hold_until = ms_now() + 1500;
        }
        if (g_video >= 0) {
            draw(hold);
            screen_flip();
        } else {
            usleep(16000);
        }
    }
    // sceAudioInInput can block for good when the device goes away: don't wait for the threads, the kit's
    // exit ends the process (sceSystemServiceLoadExec "exit")
    say("quit");
    if (g_log)
        fclose(g_log), g_log = nullptr;
    cap.detach();
    out.detach();
    return 0;
}
