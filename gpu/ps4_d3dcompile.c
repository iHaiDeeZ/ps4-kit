// ps4-kit: D3DCompile on the PS4 (ps4_d3d12.h: ps4_d3dcompile_setup; scripts/d3dcompile-helper.py).
//
// vkd3d's HLSL compiler covers part of the language (no GetDimensions on a RWTexture2D: the first compute
// shader of God of War: Ascension's renderer stopped it) and is slow on the Jaguar (3-33 s a shader in
// TTT2). So the shaders an app compiles are compiled by Microsoft's compiler (d3dcompiler_47) on a PC, and
// the console keeps the bytecode. D3DCompile looks in turn at:
//   1. the package's pack (scripts/d3dcompile-helper.py pack: everything the helper compiled, in one file)
//   2. the cache folder on the console: <key>.dxbc, one per shader compiled for this console
//   3. a helper on the PC (scripts/d3dcompile-helper.py serve <console address>): it connects to the app's
//      port (up to 8 connections, one compile each at a time), compiles the request with d3dcompiler_47
//      and answers with the bytecode or the compiler's messages. The bytecode goes into (2); the helper
//      keeps the request and the result for the next pack.
//   4. vkd3d's compiler, when no helper is connected (PS4_D3DCOMPILE_VKD3D=0: not even that). Its result
//      goes into (2) marked as vkd3d's (a helper replaces it when one is connected), and the request is
//      saved as src/<key>.req in the cache folder, for the helper's "compile" pass.
// A shader is known by two 64-bit hashes of its request: source, entry point, target, both flag words,
// macros and file name. An include handler's files are not part of it and are not sent: the source must
// stand alone (the helper compiles without includes).
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifndef COM_NO_WINDOWS_H
#define COM_NO_WINDOWS_H
#endif
#include <vkd3d_windows.h>
#include <vkd3d_d3dcommon.h>  // ID3DBlob, D3D_SHADER_MACRO, ID3DInclude
#include <vkd3d_d3dcompiler.h>

#include "ps4_d3d12.h"

void ps4_boot_trace(const char* line);  // ps4-kit runtime (a weak no-op without ps4_crashlog.cpp)

#define HELLO_MAGIC 0x48433344u   // "D3CH": a helper's greeting, and the answer
#define REQ_MAGIC 0x51433344u     // "D3CQ": a request
#define ANS_MAGIC 0x41433344u     // "D3CA": an answer
#define PROTOCOL 1u
#define FILE_MAGIC 0x42584450u    // "PDXB": a cache file
#define FILE_VERSION 1u
#define REQ_HEADER 24u            // magic, body size, key, check
#define FILE_HEADER 32u           // magic, version, compiler, size, key, check
#define MAX_LANES 8
#define MAX_CODE (64u << 20)
#define MAX_MESSAGE (1u << 20)

static void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char* fmt, ...) {
    char line[320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[d3dcompile] %s\n", line);
    ps4_boot_trace(line);
}

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

// --- Requests -------------------------------------------------------------------------------------------
// Little-endian, as the helper reads them:
//   u32 magic "D3CQ", u32 body size, u64 key, u64 check, then the body:
//   u32 version, flags1, flags2, include handler given (0/1), profile size, entry size, macros size,
//       source size, file name size; then the profile, entry point, macros ("name\0definition\0" each),
//       source and file name.
// key: FNV-1a 64 of the body; check: FNV-1a 64 of the body read backwards.

typedef struct {
    unsigned char* bytes;
    size_t size;
    uint64_t key, check;
} request_t;

static uint64_t fnv1a(const unsigned char* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static uint64_t fnv1a_backwards(const unsigned char* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    while (n) {
        h ^= p[--n];
        h *= 0x100000001b3ull;
    }
    return h;
}

static unsigned char* put32(unsigned char* p, uint32_t v) {
    memcpy(p, &v, 4);
    return p + 4;
}

static unsigned char* put(unsigned char* p, const void* bytes, size_t n) {
    if (n) memcpy(p, bytes, n);
    return p + n;
}

static int build_request(request_t* r, const void* data, size_t data_size, const char* filename,
                         const D3D_SHADER_MACRO* macros, int include, const char* entry, const char* profile,
                         UINT flags1, UINT flags2) {
    const size_t name_size = filename ? strlen(filename) : 0;
    const size_t entry_size = entry ? strlen(entry) : 0;
    const size_t profile_size = profile ? strlen(profile) : 0;
    size_t macros_size = 0;
    for (const D3D_SHADER_MACRO* m = macros; m && m->Name; m++)
        macros_size += strlen(m->Name) + 1 + (m->Definition ? strlen(m->Definition) : 0) + 1;
    const size_t body = 9 * 4 + profile_size + entry_size + macros_size + data_size + name_size;
    if (body > 0xffffffffu - REQ_HEADER) return 0;
    r->size = REQ_HEADER + body;
    r->bytes = (unsigned char*)malloc(r->size);
    if (!r->bytes) return 0;
    unsigned char* p = r->bytes + REQ_HEADER;
    p = put32(p, PROTOCOL);
    p = put32(p, flags1);
    p = put32(p, flags2);
    p = put32(p, include ? 1u : 0u);
    p = put32(p, (uint32_t)profile_size);
    p = put32(p, (uint32_t)entry_size);
    p = put32(p, (uint32_t)macros_size);
    p = put32(p, (uint32_t)data_size);
    p = put32(p, (uint32_t)name_size);
    p = put(p, profile, profile_size);
    p = put(p, entry, entry_size);
    for (const D3D_SHADER_MACRO* m = macros; m && m->Name; m++) {
        p = put(p, m->Name, strlen(m->Name) + 1);
        if (m->Definition) p = put(p, m->Definition, strlen(m->Definition));
        *p++ = 0;
    }
    p = put(p, data, data_size);
    p = put(p, filename, name_size);
    r->key = fnv1a(r->bytes + REQ_HEADER, body);
    r->check = fnv1a_backwards(r->bytes + REQ_HEADER, body);
    unsigned char* h = r->bytes;
    h = put32(h, REQ_MAGIC);
    h = put32(h, (uint32_t)body);
    h = put(h, &r->key, 8);
    put(h, &r->check, 8);
    return 1;
}

// --- The package's pack ---------------------------------------------------------------------------------
// "PDXBPAK1", u32 count, u32 0, then count entries {u64 key, u64 check, u32 offset, u32 size} in key order,
// then the bytecode.

typedef struct {
    uint64_t key, check;
    uint32_t offset, size;
} pack_entry_t;

static unsigned char* s_pack;
static const pack_entry_t* s_pack_index;
static uint32_t s_pack_count;

static void load_pack(const char* path) {
    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        say("no pack at %s: every shader from the cache, a helper or vkd3d", path);
        return;
    }
    struct stat st;
    unsigned char* bytes = NULL;
    size_t size = 0;
    if (fstat(fd, &st) == 0 && st.st_size >= 16) {
        size = (size_t)st.st_size;
        bytes = (unsigned char*)malloc(size);
        size_t at = 0;
        while (bytes && at < size) {
            const ssize_t n = read(fd, bytes + at, size - at);
            if (n <= 0) break;
            at += (size_t)n;
        }
        if (bytes && at != size) {
            free(bytes);
            bytes = NULL;
        }
    }
    close(fd);
    uint32_t count = 0;
    int ok = bytes && memcmp(bytes, "PDXBPAK1", 8) == 0;
    if (ok) {
        memcpy(&count, bytes + 8, 4);
        ok = 16 + (uint64_t)count * sizeof(pack_entry_t) <= size;
    }
    const pack_entry_t* index = ok ? (const pack_entry_t*)(bytes + 16) : NULL;
    for (uint32_t i = 0; ok && i < count; i++)
        ok = (uint64_t)index[i].offset + index[i].size <= size && (i == 0 || index[i - 1].key < index[i].key);
    if (!ok) {
        say("%s is not a shader pack (or is cut short): not used", path);
        free(bytes);
        return;
    }
    s_pack = bytes;
    s_pack_index = index;
    s_pack_count = count;
    say("pack %s: %u shaders (%zu KiB)", path, count, size >> 10);
}

static const pack_entry_t* pack_find(uint64_t key, uint64_t check) {
    uint32_t lo = 0, hi = s_pack_count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (s_pack_index[mid].key < key) lo = mid + 1;
        else hi = mid;
    }
    return lo < s_pack_count && s_pack_index[lo].key == key && s_pack_index[lo].check == check ? &s_pack_index[lo]
                                                                                              : NULL;
}

// --- The cache folder -----------------------------------------------------------------------------------
// <key>.dxbc: u32 "PDXB", u8 version, u8 compiler ('M' d3dcompiler_47, 'V' vkd3d), u16 0, u32 size, u32 0,
// u64 key, u64 check, then the bytecode. The helper's files are the same.

static char s_dir[200];

static void cache_path(char* out, size_t size, const char* sub, uint64_t key, const char* ext) {
    snprintf(out, size, "%s/%s%016llx%s", s_dir, sub, (unsigned long long)key, ext);
}

// The compiler that made the cached bytecode ('M' or 'V'; 0: none or not this request's), with it.
static int cache_read(const request_t* r, unsigned char** code, uint32_t* size) {
    char path[256];
    if (!s_dir[0]) return 0;
    cache_path(path, sizeof path, "", r->key, ".dxbc");
    const int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char h[FILE_HEADER];
    uint32_t magic = 0, n = 0;
    uint64_t key = 0, check = 0;
    int compiler = 0;
    if (read(fd, h, sizeof h) == (ssize_t)sizeof h) {
        memcpy(&magic, h, 4);
        memcpy(&n, h + 8, 4);
        memcpy(&key, h + 16, 8);
        memcpy(&check, h + 24, 8);
        if (magic == FILE_MAGIC && h[4] == FILE_VERSION && key == r->key && check == r->check && n &&
            n <= MAX_CODE && (h[5] == 'M' || h[5] == 'V')) {
            unsigned char* bytes = (unsigned char*)malloc(n);
            uint32_t at = 0;
            while (bytes && at < n) {
                const ssize_t got = read(fd, bytes + at, n - at);
                if (got <= 0) break;
                at += (uint32_t)got;
            }
            if (bytes && at == n) {
                *code = bytes;
                *size = n;
                compiler = h[5];
            } else {
                free(bytes);
            }
        }
    }
    close(fd);
    return compiler;
}

static int write_file(const char* path, const void* a, size_t a_size, const void* b, size_t b_size) {
    char temp[272];
    snprintf(temp, sizeof temp, "%s.%lx.tmp", path, (unsigned long)(uintptr_t)pthread_self());
    const int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return 0;
    const int ok = write(fd, a, a_size) == (ssize_t)a_size && (!b_size || write(fd, b, b_size) == (ssize_t)b_size);
    close(fd);
    if (!ok || rename(temp, path) != 0) {
        unlink(temp);
        return 0;
    }
    return 1;
}

static void cache_write(const request_t* r, char compiler, const void* code, uint32_t size) {
    char path[256];
    if (!s_dir[0]) return;
    unsigned char h[FILE_HEADER];
    memset(h, 0, sizeof h);
    put32(h, FILE_MAGIC);
    h[4] = FILE_VERSION;
    h[5] = (unsigned char)compiler;
    put32(h + 8, size);
    memcpy(h + 16, &r->key, 8);
    memcpy(h + 24, &r->check, 8);
    cache_path(path, sizeof path, "", r->key, ".dxbc");
    if (!write_file(path, h, sizeof h, code, size)) say("cannot write %s (errno %d)", path, errno);
}

static void save_request(const request_t* r) {
    char path[256];
    struct stat st;
    if (!s_dir[0]) return;
    cache_path(path, sizeof path, "src/", r->key, ".req");
    if (stat(path, &st) == 0) return;
    write_file(path, r->bytes, r->size, NULL, 0);
}

// --- Helpers --------------------------------------------------------------------------------------------

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_changed = PTHREAD_COND_INITIALIZER;
static int s_lane_fd[MAX_LANES] = {-1, -1, -1, -1, -1, -1, -1, -1};
static int s_lane_busy[MAX_LANES];
static int s_lanes;           // connected
static int s_listen_fd = -1;  // -1: not listening
static int s_wait_ms;         // how long the first compile without a helper waits for one
static int s_waited;
static int s_vkd3d = 1;

static volatile unsigned long long s_count_pack, s_count_cache, s_count_helper, s_count_helper_failed,
    s_count_vkd3d, s_count_vkd3d_failed;

static int send_all(int fd, const void* p, size_t n) {
    const unsigned char* s = (const unsigned char*)p;
    while (n) {
        const ssize_t sent = send(fd, s, n, 0);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) return 0;
        s += sent;
        n -= (size_t)sent;
    }
    return 1;
}

static int recv_all(int fd, void* p, size_t n) {
    unsigned char* s = (unsigned char*)p;
    while (n) {
        const ssize_t got = recv(fd, s, n, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return 0;
        s += got;
        n -= (size_t)got;
    }
    return 1;
}

static void set_timeouts(int fd, int receive_s, int send_s) {
    struct timeval t;
    t.tv_sec = receive_s;
    t.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
    t.tv_sec = send_s;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t);
}

static void* accept_helpers(void* unused) {
    (void)unused;
    for (;;) {
        struct sockaddr_in from;
        socklen_t length = sizeof from;
        const int fd = accept(s_listen_fd, (struct sockaddr*)&from, &length);
        if (fd < 0) {
            usleep(200 * 1000);
            continue;
        }
        const int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);  // a helper gone: an error, not SIGPIPE
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        set_timeouts(fd, 5, 5);
        uint32_t hello[2] = {0, 0};
        if (!recv_all(fd, hello, sizeof hello) || hello[0] != HELLO_MAGIC || hello[1] != PROTOCOL ||
            !send_all(fd, hello, sizeof hello)) {
            close(fd);
            continue;
        }
        set_timeouts(fd, 300, 60);  // a compile on the PC: seconds at most
        pthread_mutex_lock(&s_lock);
        int lane = -1;
        for (int i = 0; i < MAX_LANES && lane < 0; i++)
            if (s_lane_fd[i] < 0) lane = i;
        if (lane >= 0) {
            s_lane_fd[lane] = fd;
            s_lane_busy[lane] = 0;
            s_lanes++;
            pthread_cond_broadcast(&s_changed);
        }
        const int lanes = s_lanes;
        pthread_mutex_unlock(&s_lock);
        if (lane < 0) {
            close(fd);
            continue;
        }
        char address[32];
        inet_ntop(AF_INET, &from.sin_addr, address, sizeof address);
        say("helper connected from %s (%d connection%s)", address, lanes, lanes == 1 ? "" : "s");
    }
    return NULL;
}

// A free helper connection (busy until give_lane), or -1 when none is connected.
static int take_lane(void) {
    pthread_mutex_lock(&s_lock);
    if (!s_lanes && s_listen_fd >= 0 && !s_waited && s_wait_ms > 0) {
        // the first shader no cache has: a helper started with the app may not have connected yet
        s_waited = 1;
        say("no helper connected yet: waiting up to %d ms for one", s_wait_ms);
        const uint64_t until = now_us() + (uint64_t)s_wait_ms * 1000u;
        while (!s_lanes && now_us() < until) {
            struct timespec t;
            clock_gettime(CLOCK_REALTIME, &t);
            t.tv_nsec += 100 * 1000 * 1000;
            if (t.tv_nsec >= 1000000000) {
                t.tv_sec++;
                t.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&s_changed, &s_lock, &t);  // (its result's errno values are FreeBSD's)
        }
        if (!s_lanes) say("no helper: shaders without a cached compile go to vkd3d's compiler");
    }
    int lane = -1;
    while (s_lanes && lane < 0) {
        for (int i = 0; i < MAX_LANES && lane < 0; i++)
            if (s_lane_fd[i] >= 0 && !s_lane_busy[i]) lane = i;
        if (lane < 0) pthread_cond_wait(&s_changed, &s_lock);
    }
    if (lane >= 0) s_lane_busy[lane] = 1;
    pthread_mutex_unlock(&s_lock);
    return lane;
}

static void give_lane(int lane, int broken) {
    pthread_mutex_lock(&s_lock);
    if (broken) {
        close(s_lane_fd[lane]);
        s_lane_fd[lane] = -1;
        s_lanes--;
    }
    s_lane_busy[lane] = 0;
    const int lanes = s_lanes;
    pthread_cond_broadcast(&s_changed);
    pthread_mutex_unlock(&s_lock);
    if (broken) say("a helper connection closed (%d left)", lanes);
}

// 1: the helper answered (*hr, and the bytecode or its messages); 0: the connection failed.
static int helper_compile(int fd, const request_t* r, HRESULT* hr, unsigned char** code, uint32_t* code_size,
                          char** message) {
    uint32_t h[4];
    *code = NULL;
    *message = NULL;
    *code_size = 0;
    if (!send_all(fd, r->bytes, r->size) || !recv_all(fd, h, sizeof h) || h[0] != ANS_MAGIC || h[2] > MAX_CODE ||
        h[3] > MAX_MESSAGE)
        return 0;
    *hr = (HRESULT)h[1];
    if (h[2]) *code = (unsigned char*)malloc(h[2]);
    if (h[3]) *message = (char*)malloc(h[3] + 1);
    if ((h[2] && (!*code || !recv_all(fd, *code, h[2]))) || (h[3] && (!*message || !recv_all(fd, *message, h[3])))) {
        free(*code);
        free(*message);
        *code = NULL;
        *message = NULL;
        return 0;
    }
    if (*message) (*message)[h[3]] = 0;
    *code_size = h[2];
    return 1;
}

// --- D3DCompile -----------------------------------------------------------------------------------------

static HRESULT make_blob(const void* bytes, size_t size, ID3DBlob** out) {
    ID3DBlob* blob = NULL;
    const HRESULT hr = D3DCreateBlob(size, &blob);
    if (FAILED(hr) || !blob) return FAILED(hr) ? hr : E_OUTOFMEMORY;
    memcpy(blob->lpVtbl->GetBufferPointer(blob), bytes, size);
    *out = blob;
    return S_OK;
}

static void make_message(ID3DBlob** out, const char* text) {
    if (out && text && *text) make_blob(text, strlen(text) + 1, out);
}

typedef struct {
    char text[96];
} shader_name_t;

static shader_name_t name_of(const char* profile, const char* entry, const char* filename) {
    shader_name_t name;
    snprintf(name.text, sizeof name.text, "%s %s%s%s", profile ? profile : "?", entry ? entry : "?",
             filename ? " " : "", filename ? filename : "");
    return name;
}

HRESULT WINAPI D3DCompile(const void* data, SIZE_T data_size, const char* filename, const D3D_SHADER_MACRO* macros,
                          ID3DInclude* include, const char* entry, const char* profile, UINT flags1, UINT flags2,
                          ID3DBlob** shader, ID3DBlob** messages) {
    request_t r;
    unsigned char* code = NULL;
    uint32_t code_size = 0;
    HRESULT hr;
    if (shader) *shader = NULL;
    if (messages) *messages = NULL;
    if (!data || !shader) return E_INVALIDARG;
    if (!build_request(&r, data, data_size, filename, macros, include != NULL, entry, profile, flags1, flags2))
        return E_OUTOFMEMORY;

    const pack_entry_t* packed = s_pack ? pack_find(r.key, r.check) : NULL;
    if (packed) {
        free(r.bytes);
        __atomic_add_fetch(&s_count_pack, 1, __ATOMIC_RELAXED);
        return make_blob(s_pack + packed->offset, packed->size, shader);
    }

    const int cached = cache_read(&r, &code, &code_size);
    if (cached == 'M' || (cached == 'V' && (s_listen_fd < 0 || !__atomic_load_n(&s_lanes, __ATOMIC_RELAXED)))) {
        hr = make_blob(code, code_size, shader);
        free(code);
        free(r.bytes);
        __atomic_add_fetch(&s_count_cache, 1, __ATOMIC_RELAXED);
        return hr;
    }

    const int lane = s_listen_fd >= 0 ? take_lane() : -1;
    if (lane >= 0) {
        unsigned char* answer = NULL;
        uint32_t answer_size = 0;
        char* message = NULL;
        const uint64_t t0 = now_us();
        const int answered = helper_compile(s_lane_fd[lane], &r, &hr, &answer, &answer_size, &message);
        give_lane(lane, !answered);
        if (answered) {
            const unsigned long long n = __atomic_add_fetch(&s_count_helper, 1, __ATOMIC_RELAXED);
            if (SUCCEEDED(hr) && answer_size) {
                cache_write(&r, 'M', answer, answer_size);
                if (n <= 16 || n % 200 == 0)
                    say("helper compiled %s in %llu ms (%u bytes; %llu so far)", name_of(profile, entry, filename).text,
                        (unsigned long long)((now_us() - t0) / 1000), answer_size, n);
                free(code);
                code = answer;
                code_size = answer_size;
                hr = make_blob(code, code_size, shader);
            } else {
                if (SUCCEEDED(hr)) hr = E_FAIL;
                const unsigned long long f = __atomic_add_fetch(&s_count_helper_failed, 1, __ATOMIC_RELAXED);
                if (f <= 32)
                    say("helper: %s does not compile (hr %#x): %.200s", name_of(profile, entry, filename).text,
                        (unsigned)hr, message ? message : "no message");
                free(answer);
            }
            make_message(messages, message);
            free(message);
            free(code);
            free(r.bytes);
            return hr;
        }
    }

    if (cached == 'V') {  // the helper's connection failed: vkd3d's compile from before
        hr = make_blob(code, code_size, shader);
        free(code);
        free(r.bytes);
        __atomic_add_fetch(&s_count_cache, 1, __ATOMIC_RELAXED);
        return hr;
    }
    free(code);

    save_request(&r);
    if (!s_vkd3d) {
        free(r.bytes);
        make_message(messages, "no compiled copy of this shader and no helper (PS4_D3DCOMPILE_VKD3D=0)");
        __atomic_add_fetch(&s_count_vkd3d_failed, 1, __ATOMIC_RELAXED);
        return E_FAIL;
    }
    const uint64_t t0 = now_us();
    hr = D3DCompile2(data, data_size, filename, macros, include, entry, profile, flags1, flags2, 0, NULL, 0, shader,
                     messages);
    const unsigned long long ms = (now_us() - t0) / 1000;
    if (SUCCEEDED(hr) && *shader) {
        const unsigned long long n = __atomic_add_fetch(&s_count_vkd3d, 1, __ATOMIC_RELAXED);
        cache_write(&r, 'V', (*shader)->lpVtbl->GetBufferPointer(*shader),
                    (uint32_t)(*shader)->lpVtbl->GetBufferSize(*shader));
        if (n <= 16 || n % 100 == 0)
            say("vkd3d compiled %s in %llu ms (%llu so far)", name_of(profile, entry, filename).text, ms, n);
    } else {
        const unsigned long long f = __atomic_add_fetch(&s_count_vkd3d_failed, 1, __ATOMIC_RELAXED);
        if (f <= 32)
            say("vkd3d: %s does not compile (hr %#x, %llu ms): %.200s", name_of(profile, entry, filename).text,
                (unsigned)hr, ms,
                messages && *messages ? (const char*)(*messages)->lpVtbl->GetBufferPointer(*messages) : "no message");
    }
    free(r.bytes);
    return hr;
}

// --- Setup ----------------------------------------------------------------------------------------------

static int env_int(const char* name, int fallback) {
    const char* v = getenv(name);
    return v && *v ? atoi(v) : fallback;
}

void ps4_d3dcompile_setup(const char* cache_dir, const char* pack, int port) {
    static int s_done;
    if (s_done++) return;
    s_vkd3d = env_int("PS4_D3DCOMPILE_VKD3D", 1) != 0;
    port = env_int("PS4_D3DCOMPILE_PORT", port);
    if (cache_dir && *cache_dir) {
        char sub[240];
        snprintf(s_dir, sizeof s_dir, "%s", cache_dir);
        mkdir(s_dir, 0777);
        snprintf(sub, sizeof sub, "%s/src", s_dir);
        mkdir(sub, 0777);
    }
    if (pack && *pack) load_pack(pack);
    if (port > 0) {
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        const int one = 1;
        struct sockaddr_in at;
        memset(&at, 0, sizeof at);
        at.sin_family = AF_INET;
        at.sin_port = htons((uint16_t)port);
        at.sin_addr.s_addr = htonl(INADDR_ANY);
        if (fd >= 0) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        pthread_t thread;
        if (fd < 0 || bind(fd, (struct sockaddr*)&at, sizeof at) != 0 || listen(fd, MAX_LANES) != 0) {
            say("cannot take port %d for helpers (errno %d): no helper this run", port, errno);
            if (fd >= 0) close(fd);
        } else {
            s_listen_fd = fd;
            s_wait_ms = env_int("PS4_D3DCOMPILE_WAIT_MS", 10000);
            if (pthread_create(&thread, NULL, accept_helpers, NULL) == 0) {
                pthread_detach(thread);
                say("helpers: port %d (scripts/d3dcompile-helper.py serve <console address>)", port);
            } else {
                close(fd);
                s_listen_fd = -1;
                say("no thread for helpers: none this run");
            }
        }
    }
    say("shaders: pack %u, cache %s, helpers %s, vkd3d's compiler %s", s_pack_count, s_dir[0] ? s_dir : "none",
        s_listen_fd >= 0 ? "on" : "off", s_vkd3d ? "on" : "off");
}

void ps4_d3dcompile_stats(ps4_d3dcompile_stats_t* out) {
    out->pack = __atomic_load_n(&s_count_pack, __ATOMIC_RELAXED);
    out->cache = __atomic_load_n(&s_count_cache, __ATOMIC_RELAXED);
    out->helper = __atomic_load_n(&s_count_helper, __ATOMIC_RELAXED);
    out->helper_failed = __atomic_load_n(&s_count_helper_failed, __ATOMIC_RELAXED);
    out->vkd3d = __atomic_load_n(&s_count_vkd3d, __ATOMIC_RELAXED);
    out->vkd3d_failed = __atomic_load_n(&s_count_vkd3d_failed, __ATOMIC_RELAXED);
    out->helpers = (unsigned)__atomic_load_n(&s_lanes, __ATOMIC_RELAXED);
}
