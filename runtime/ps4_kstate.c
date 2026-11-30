/* ps4-kit: the kernel's view of the app's threads, and the starvation guard.
 *
 * The kernel view: each thread of this process as the kernel has it - running on which core, ready for
 * one, asleep in what (umtxn a mutex, ucond a condition variable, nanslp, sbwait a socket, ...), blocked
 * on which kernel lock, its CPU time and priority - read with sysctl kern.proc.all (the PS4 refuses
 * kern.proc.pid with threads: ENOENT), with no signal, no stdio and no heap, so a freeze report gets it
 * whatever the stuck threads hold. The records are FreeBSD 9's kinfo_proc, 1096 bytes here (8 more than
 * FreeBSD 9's: the priority, four 16-bit fields); the layout is checked against the calling thread's own
 * record at ps4_kstate_init (WinePS4 v00.67-v00.70 found FreeBSD 9's offsets: pid 72, thread id 600,
 * name 394).
 *
 * The starvation guard: the PS4 schedules strictly by priority and gives threads of one priority no
 * turns - a busy thread keeps its core until it blocks - nor does it ever raise a thread that has waited
 * long for one (Windows does both: quantum ends, and its starvation boost after ~4 s). Ported programs'
 * busy waits were written for that: on the PS4 a spinning thread can hold a core for good while the thread
 * it waits for stands ready behind it (WinePS4 v00.70; God of War: Ascension v00.04 and v00.05, whose
 * every thread then stood behind a starved holder of the stdio lock). The guard, a thread at the highest
 * priority, reads the kernel view every period: a thread of the app that stood ready with no core and no
 * CPU time since the pass before, for starve_ms, is raised to the boost priority until the next pass. Its
 * passes also count which threads were on a core: a sampled CPU share per thread (ps4_guard_report). */

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>

#include "ps4_kit.h"
#include "ps4_kit_diag.h"

int sceKernelMapFlexibleMemory(void** addr, size_t len, int prot, int flags);
int pthread_getthreadid_np(void);
int ps4ks_scePthreadRename(void* thread, const char* name) __asm__("scePthreadRename");
void* ps4ks_scePthreadSelf(void) __asm__("scePthreadSelf");

/* --- lines without the C library ------------------------------------------------------------------- */

typedef struct {
    char text[640];
    int len;
} ks_line;

static void ks_str(ks_line* l, const char* s) {
    while (s && *s && l->len < (int)sizeof(l->text) - 1) l->text[l->len++] = *s++;
}
static void ks_name(ks_line* l, const char* s, int max) {
    for (int i = 0; i < max && s[i]; i++)
        if (l->len < (int)sizeof(l->text) - 1) l->text[l->len++] = s[i] >= 0x20 && s[i] < 0x7f ? s[i] : '?';
}
static void ks_num(ks_line* l, long long v) {
    char d[24];
    unsigned long long u = v < 0 ? 0ull - (unsigned long long)v : (unsigned long long)v;
    int n = 0;
    if (v < 0) ks_str(l, "-");
    do d[n++] = (char)('0' + u % 10); while ((u /= 10) && n < (int)sizeof(d));
    while (n && l->len < (int)sizeof(l->text) - 1) l->text[l->len++] = d[--n];
}
static void ks_hex(ks_line* l, unsigned long long v) {
    char d[16];
    int n = 0;
    ks_str(l, "0x");
    do d[n++] = "0123456789abcdef"[v & 15]; while ((v >>= 4) && n < (int)sizeof(d));
    while (n && l->len < (int)sizeof(l->text) - 1) l->text[l->len++] = d[--n];
}
/* ms with one decimal */
static void ks_ms(ks_line* l, unsigned long long us) {
    ks_num(l, (long long)(us / 1000));
    ks_str(l, ".");
    ks_num(l, (long long)(us / 100 % 10));
}
static void ks_put(int fd, ks_line* l) {
    if (fd >= 0 && l->len > 0) (void)!write(fd, l->text, (size_t)l->len);
    l->len = 0;
}

static unsigned long long ks_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000u;
}
static void ks_sleep_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

/* --- the records ----------------------------------------------------------------------------------- */

static long ks_sysctl(int* mib, unsigned int len, void* old, size_t* oldlen) {
    register long r10 __asm__("r10") = (long)oldlen;
    register long r8 __asm__("r8") = 0;
    register long r9 __asm__("r9") = 0;
    long rax = 202 /* SYS___sysctl */, rdx = (long)old, rdi = (long)mib, rsi = (long)len;
    unsigned char failed;
    /* every argument register in and out: a FreeBSD syscall's fast return restores none of r8-r11 (nor rcx) */
    __asm__ volatile("syscall\n\tsetc %1"
                     : "+a"(rax), "=qm"(failed), "+d"(rdx), "+r"(r10), "+r"(r8), "+r"(r9), "+D"(rdi), "+S"(rsi)
                     :
                     : "rcx", "r11", "memory", "cc");
    return failed ? -rax : 0;
}

/* rtprio_thread(2), the system call under scePthreadSetprio and scePthreadGetprio. Those two take the target
 * thread's lock in libkernel first, and a thread that stands ready with no core while it holds that lock (it was
 * changing its own priority, say) then blocks the caller for as long as it starves: the guard, the one thing that
 * would have given it a core, sat asleep in umtxn while 33 threads stood ready with no core and God of War:
 * Ascension froze for good (v00.18 on the PS4 Pro, six SPU workers, 2026-11-27). The system call takes no lock in
 * the app. Its numbers are checked against the kernel view at ks_calibrate (s_rtp_ok). */
struct ks_rtprio {
    unsigned short type, prio;
};
#define KS_RTP_LOOKUP 0
#define KS_RTP_SET 1
static long ks_rtprio_thread(int function, int lwpid, struct ks_rtprio* rtp) {
    register long r10 __asm__("r10") = 0;
    register long r8 __asm__("r8") = 0;
    register long r9 __asm__("r9") = 0;
    long rax = 466 /* SYS_rtprio_thread */, rdx = (long)rtp, rdi = function, rsi = lwpid;
    unsigned char failed;
    __asm__ volatile("syscall\n\tsetc %1"
                     : "+a"(rax), "=qm"(failed), "+d"(rdx), "+r"(r10), "+r"(r8), "+r"(r9), "+D"(rdi), "+S"(rsi)
                     :
                     : "rcx", "r11", "memory", "cc");
    return failed ? -rax : 0;
}
static int s_rtp_ok;  /* 1: rtprio_thread's prio + s_rtp_off = the kernel view's priority (256..767), and a set came back */
static int s_rtp_off;

/* FreeBSD 9's struct kinfo_proc (amd64, sys/user.h); checked and moved by ks_calibrate */
static struct {
    int size, pid, tid, tdname, wmesg, lockname, stat, oncpu, lastcpu, kiflag, slptime, runtime;
} kl = {1096, 72, 600, 394, 411, 438, 388, 392, 393, 376, 316, 328};
#define KI_LOCKBLOCK 0x4 /* ki_kiflag: blocked on a kernel lock (ki_lockname) */
#define KS_BUFFER (2u << 20)

static unsigned char* s_buf;
static size_t s_buf_size;
static int s_ready;          /* 1 init done (layout found or FreeBSD 9's kept), -1 no kernel view */
static int s_pri_field = -1; /* which 16-bit priority field holds the priority (calibration) */
static int s_pri_raw256, s_pri_raw700;
static volatile int s_buf_lock; /* one reader of s_buf at a time */
static pthread_mutex_t s_init_lock = PTHREAD_MUTEX_INITIALIZER;
static char s_calibration[400];

static int rec_int(const unsigned char* e, int off) {
    int v;
    memcpy(&v, e + off, sizeof v);
    return v;
}
static unsigned short rec_pri(const unsigned char* e, int i) {
    unsigned short v = 0;
    if (kl.tid + 4 + 2 * i + 2 <= kl.size) memcpy(&v, e + kl.tid + 4 + 2 * i, sizeof v);
    return v;
}

static int buf_lock(int wait_ms) {
    for (int i = 0; __atomic_exchange_n(&s_buf_lock, 1, __ATOMIC_ACQUIRE); i++) {
        if (i >= wait_ms) return 0;
        ks_sleep_ms(1);
    }
    return 1;
}
static void buf_unlock(void) { __atomic_store_n(&s_buf_lock, 0, __ATOMIC_RELEASE); }

/* every record of the system into s_buf; how many (0: none) */
static int read_all(void) {
    int mib[3] = {1 /* CTL_KERN */, 14 /* KERN_PROC */, 0 /* KERN_PROC_ALL */};
    size_t len = s_buf_size;
    const long err = ks_sysctl(mib, 3, s_buf, &len);
    if ((err && err != -ENOMEM) || !kl.size) return 0;
    return (int)(len / (size_t)kl.size);
}

/* the calling thread's own record: its pid, thread id and name (unique: set just before) show where
 * they are; the fields around the name move with it */
static const unsigned char* find_own(int n, const char* own) {
    const int pid = getpid(), tid = pthread_getthreadid_np(), name_len = (int)strlen(own);
    for (int i = 0; i < n; i++) {
        const unsigned char* e = s_buf + (size_t)i * kl.size;
        if (rec_int(e, kl.pid) == pid && rec_int(e, kl.tid) == tid && !memcmp(e + kl.tdname, own, (size_t)name_len + 1))
            return e;
    }
    return NULL;
}

static void ks_calibrate(const char* restore_name) {
    static const char own[] = "kstate calib";
    ks_line l = {.len = 0};
    int mib[3] = {1, 14, 0};
    size_t len = s_buf_size;
    long err = ks_sysctl(mib, 3, s_buf, &len);
    int size = 0;
    ks_str(&l, "kernel view: kern.proc.all ");
    if (err && err != -ENOMEM) {
        ks_str(&l, "error ");
        ks_num(&l, -err);
        ks_str(&l, ": no kernel view");
        s_ready = -1;
        goto done;
    }
    if (len >= sizeof size) memcpy(&size, s_buf, sizeof size);
    if (size < 1024 || size > 4096) {
        ks_str(&l, "records of ");
        ks_num(&l, size);
        ks_str(&l, " bytes: not kinfo_proc, no kernel view");
        s_ready = -1;
        goto done;
    }
    kl.size = size;
    ks_num(&l, (long long)(len / (size_t)size));
    ks_str(&l, " records of ");
    ks_num(&l, size);
    ks_str(&l, " bytes");

    /* this thread under a name of its own, as written to the kernel */
    ps4ks_scePthreadRename(ps4ks_scePthreadSelf(), own);
    int n = read_all();
    const unsigned char* e = find_own(n, own);
    if (!e) {
        /* the name elsewhere: look for it in this process's records */
        const int pid = getpid(), tid = pthread_getthreadid_np();
        for (int i = 0; i < n && !e; i++) {
            const unsigned char* r = s_buf + (size_t)i * kl.size;
            for (int off = 300; off + (int)sizeof own < kl.size && off < 800; off++)
                if (!memcmp(r + off, own, sizeof own)) {
                    const int shift = off - 394;
                    int pid_at = -1, tid_at = -1;
                    for (int o = 40; o < 160 && pid_at < 0; o += 4)
                        if (rec_int(r, o) == pid) pid_at = o;
                    for (int o = 520; o + 4 <= kl.size && tid_at < 0; o += 4)
                        if (rec_int(r, o) == tid) tid_at = o;
                    if (pid_at < 0 || tid_at < 0) continue;
                    kl.pid = pid_at;
                    kl.tid = tid_at;
                    kl.tdname = off;
                    kl.wmesg = 411 + shift;
                    kl.lockname = 438 + shift;
                    kl.stat = 388 + shift;
                    kl.oncpu = 392 + shift;
                    kl.lastcpu = 393 + shift;
                    kl.kiflag = 376 + shift;
                    kl.slptime = 316 + shift;
                    kl.runtime = 328 + shift;
                    e = r;
                    break;
                }
        }
    }
    if (!e) {
        ks_str(&l, "; this thread's own record not found: FreeBSD 9's layout kept");
    } else {
        ks_str(&l, "; pid at ");
        ks_num(&l, kl.pid);
        ks_str(&l, ", thread id at ");
        ks_num(&l, kl.tid);
        ks_str(&l, ", name at ");
        ks_num(&l, kl.tdname);
        ks_str(&l, " (FreeBSD 9: 72, 600, 394), state ");
        ks_num(&l, e[kl.stat]);
        ks_str(&l, e[kl.stat] == 2 ? " (running: the layout holds)" : " (not running: states may be misread)");
        /* the priority: this thread at 700, then at 256 - the 16-bit field that follows it */
        unsigned short at700[4], at256[4];
        struct ks_rtprio r700 = {0, 0}, r256 = {0, 0};
        const int was = ps4_kit_thread_priority();
        ps4_kit_set_thread_priority(700);
        const long e700 = ks_rtprio_thread(KS_RTP_LOOKUP, 0, &r700);
        n = read_all();
        e = find_own(n, own);
        for (int i = 0; i < 4; i++) at700[i] = e ? rec_pri(e, i) : 0;
        ps4_kit_set_thread_priority(256);
        const long e256 = ks_rtprio_thread(KS_RTP_LOOKUP, 0, &r256);
        n = read_all();
        e = find_own(n, own);
        for (int i = 0; i < 4; i++) at256[i] = e ? rec_pri(e, i) : 0;
        for (int i = 0; i < 4 && s_pri_field < 0; i++)
            if (at700[i] != at256[i]) {
                s_pri_field = i;
                s_pri_raw256 = at256[i];
                s_pri_raw700 = at700[i];
            }
        /* rtprio_thread's numbers: one offset from the kernel view's (700 and 256 apart as much there), and a set
         * to 257 by the system call that the kernel view then shows */
        long e257 = 1; /* 1 not tried, 0 set, < 0 its error */
        int seen257 = -1;
        if (!e700 && !e256 && r700.type == r256.type && (int)r700.prio - (int)r256.prio == 700 - 256 &&
            s_pri_field >= 0) {
            const int off = 700 - (int)r700.prio;
            struct ks_rtprio t = {r256.type, (unsigned short)(257 - off)}, back = {0, 0};
            e257 = ks_rtprio_thread(KS_RTP_SET, 0, &t);
            if (!e257 && !ks_rtprio_thread(KS_RTP_LOOKUP, 0, &back) && back.prio == t.prio) {
                n = read_all();
                e = find_own(n, own);
                const int raw = e ? rec_pri(e, s_pri_field) : -1;
                if (raw >= 0 && s_pri_raw700 != s_pri_raw256)
                    seen257 = 256 + (raw - s_pri_raw256) * (700 - 256) / (s_pri_raw700 - s_pri_raw256);
                if (seen257 == 257) {
                    s_rtp_off = off;
                    s_rtp_ok = 1;
                }
            }
        }
        if (was > 0) ps4_kit_set_thread_priority(was);
        ks_str(&l, "; priority fields at 700: ");
        for (int i = 0; i < 4; i++) {
            if (i) ks_str(&l, "/");
            ks_num(&l, at700[i]);
        }
        ks_str(&l, ", at 256: ");
        for (int i = 0; i < 4; i++) {
            if (i) ks_str(&l, "/");
            ks_num(&l, at256[i]);
        }
        if (s_pri_field >= 0) {
            ks_str(&l, " (field ");
            ks_num(&l, s_pri_field);
            ks_str(&l, ")");
        }
        ks_str(&l, "; rtprio_thread: ");
        if (e700 || e256) {
            ks_str(&l, "error ");
            ks_num(&l, -(e700 ? e700 : e256));
        } else {
            ks_str(&l, "type ");
            ks_num(&l, r700.type);
            ks_str(&l, ", prio ");
            ks_num(&l, r700.prio);
            ks_str(&l, " at 700, ");
            ks_num(&l, r256.prio);
            ks_str(&l, " at 256");
            if (s_rtp_ok) {
                ks_str(&l, ", a set to 257 shows as 257: the guard raises by it (no lock)");
            } else if (e257 == 1) {
                ks_str(&l, ": no one offset, not used");
            } else if (e257 < 0) {
                ks_str(&l, ", a set to 257 failed (error ");
                ks_num(&l, -e257);
                ks_str(&l, "): not used");
            } else {
                ks_str(&l, ", a set to 257 shows as ");
                ks_num(&l, seen257);
                ks_str(&l, ": not used");
            }
        }
    }
    {
        char k[17];
        size_t rn = restore_name ? strlen(restore_name) : 0;
        if (rn > 16) rn = 16;
        memcpy(k, restore_name ? restore_name : "", rn);
        k[rn] = 0;
        ps4ks_scePthreadRename(ps4ks_scePthreadSelf(), rn ? k : "(unnamed)");
    }
    s_ready = 1;
done:
    l.text[l.len] = 0;
    memcpy(s_calibration, l.text, (size_t)l.len + 1 < sizeof s_calibration ? (size_t)l.len + 1 : sizeof s_calibration);
    s_calibration[sizeof s_calibration - 1] = 0;
}

int ps4_kstate_init(const char* own_name) {
    pthread_mutex_lock(&s_init_lock);
    if (!s_ready) {
        void* buffer = NULL;
        if (sceKernelMapFlexibleMemory(&buffer, KS_BUFFER, PROT_READ | PROT_WRITE, 0) == 0) {
            s_buf = (unsigned char*)buffer;
            s_buf_size = KS_BUFFER;
            memset(s_buf, 0, s_buf_size);
            ks_calibrate(own_name);
        } else {
            s_ready = -1;
            memcpy(s_calibration, "kernel view: no memory for its buffer", 38);
        }
    }
    pthread_mutex_unlock(&s_init_lock);
    return s_ready > 0 ? 0 : -1;
}

const char* ps4_kstate_calibration(void) { return s_calibration; }

static int decode_priority(const unsigned char* e) {
    if (s_pri_field < 0 || s_pri_raw700 == s_pri_raw256) return -1;
    const int raw = rec_pri(e, s_pri_field);
    return 256 + (raw - s_pri_raw256) * (700 - 256) / (s_pri_raw700 - s_pri_raw256);
}

static void fill(ps4_kstate_thread_t* t, const unsigned char* e) {
    memset(t, 0, sizeof *t);
    t->tid = rec_int(e, kl.tid);
    memcpy(t->name, e + kl.tdname, 16);
    t->name[16] = 0;
    t->stat = e[kl.stat];
    t->oncpu = e[kl.oncpu];
    t->lastcpu = e[kl.lastcpu];
    memcpy(t->wmesg, e + kl.wmesg, 8);
    t->wmesg[8] = 0;
    memcpy(t->lockname, e + kl.lockname, 8);
    t->lockname[8] = 0;
    long kiflag;
    memcpy(&kiflag, e + kl.kiflag, sizeof kiflag);
    t->on_lock = t->stat == 7 || (kiflag & KI_LOCKBLOCK);
    t->slptime = (unsigned)rec_int(e, kl.slptime);
    memcpy(&t->runtime_us, e + kl.runtime, sizeof t->runtime_us);
    for (int i = 0; i < 4; i++) t->pri_raw[i] = rec_pri(e, i);
    t->priority = decode_priority(e);
}

/* (ps4_guard_watch) the app's other processes the guard looks after too */
static int (*s_watch_pid)(int pid);

/* this process's threads, and with watched the other processes' watch_pid takes */
static int read_threads(ps4_kstate_thread_t* out, int max, int wait_ms, int watched) {
    if (s_ready <= 0 || !buf_lock(wait_ms)) return -1;
    const int n = read_all(), pid = getpid();
    int (*watch)(int) = watched ? s_watch_pid : NULL;
    int count = 0;
    for (int i = 0; i < n && count < max; i++) {
        const unsigned char* e = s_buf + (size_t)i * kl.size;
        const int p = rec_int(e, kl.pid);
        if (p == pid || (watch && p > 0 && watch(p))) fill(&out[count++], e);
    }
    buf_unlock();
    return n ? count : -1;
}
static int read_own(ps4_kstate_thread_t* out, int max, int wait_ms) { return read_threads(out, max, wait_ms, 0); }

int ps4_kstate_read(ps4_kstate_thread_t* out, int max) { return read_own(out, max, 1000); }

/* a thread's name for a report: the kernel's, else the one it gave the kit's thread watch */
static void put_thread_name(ks_line* l, const ps4_kstate_thread_t* t) {
    char watched[32];
    if (t->name[0] && strcmp(t->name, "(unnamed)")) {
        ks_name(l, t->name, 16);
    } else if (ps4_watched_name(t->tid, watched, sizeof watched) == 0 && watched[0] && strcmp(watched, "(unnamed)")) {
        ks_name(l, watched, 31);
    } else {
        ks_str(l, "thread ");
        ks_num(l, t->tid);
    }
}

static void put_state(ks_line* l, const ps4_kstate_thread_t* t) {
    if (t->on_lock) {
        ks_str(l, "on the kernel lock '");
        ks_name(l, t->lockname, 8);
        ks_str(l, "'");
    } else if (t->stat == 3) {
        ks_str(l, "asleep in ");
        ks_name(l, t->wmesg, 8);
        ks_str(l, " ");
        ks_num(l, t->slptime);
        ks_str(l, " s");
    } else if (t->stat == 2) {
        if (t->oncpu != 0xff) {
            ks_str(l, "running on core ");
            ks_num(l, t->oncpu);
        } else {
            ks_str(l, "READY, no core (last core ");
            ks_num(l, t->lastcpu);
            ks_str(l, ")");
        }
    } else {
        ks_str(l, t->stat == 4 ? "stopped" : t->stat == 5 ? "ended" : t->stat == 6 ? "waiting" : "state ");
        if (t->stat < 4 || t->stat > 6) ks_num(l, t->stat);
    }
}

#define KS_MAX 512  /* (threads: the guard may watch the app's other processes too, ps4_guard_watch) */

void ps4_kstate_report(int fd, const char* title, int interval_ms) {
    static ps4_kstate_thread_t a[KS_MAX], b[KS_MAX]; /* (one report at a time: the caller's watchdog) */
    ks_line l = {.len = 0};
    ks_str(&l, "==== ");
    ks_str(&l, title);
    ks_str(&l, ": the kernel's view of the app's threads, twice ");
    ks_num(&l, interval_ms);
    ks_str(&l, " ms apart (ps4-kit ps4_kstate.c)\n");
    ks_put(fd, &l);
    if (s_calibration[0]) {
        ks_str(&l, s_calibration);
        ks_str(&l, "\n");
        ks_put(fd, &l);
    }
    const int na = read_own(a, KS_MAX, 2000);
    if (interval_ms > 0) ks_sleep_ms(interval_ms);
    const int nb = read_own(b, KS_MAX, 2000);
    if (na < 0 || nb < 0) {
        ks_str(&l, "(the kernel told nothing)\n");
        ks_put(fd, &l);
        return;
    }
    int running = 0, ready = 0, asleep = 0, lock = 0;
    for (int i = 0; i < nb; i++) {
        const ps4_kstate_thread_t* t = &b[i];
        const ps4_kstate_thread_t* was = NULL;
        for (int j = 0; j < na && !was; j++)
            if (a[j].tid == t->tid) was = &a[j];
        if (t->on_lock) lock++;
        else if (t->stat == 3) asleep++;
        else if (t->stat == 2 && t->oncpu != 0xff) running++;
        else if (t->stat == 2) ready++;
        ks_str(&l, "-- ");
        put_thread_name(&l, t);
        ks_str(&l, " (tid ");
        ks_num(&l, t->tid);
        ks_str(&l, ", priority ");
        if (t->priority > 0) ks_num(&l, t->priority);
        else {
            for (int k = 0; k < 4; k++) {
                if (k) ks_str(&l, "/");
                ks_num(&l, t->pri_raw[k]);
            }
        }
        ks_str(&l, "): ");
        if (was) {
            put_state(&l, was);
            ks_str(&l, " -> ");
        }
        put_state(&l, t);
        ks_str(&l, "; CPU ");
        ks_ms(&l, t->runtime_us);
        ks_str(&l, " ms");
        if (was) {
            ks_str(&l, was->runtime_us != t->runtime_us ? " (+" : " (none in between");
            if (was->runtime_us != t->runtime_us) {
                ks_ms(&l, t->runtime_us - was->runtime_us);
                ks_str(&l, " ms");
            }
            ks_str(&l, ")");
            if (was->stat == 2 && was->oncpu == 0xff && t->stat == 2 && t->oncpu == 0xff &&
                was->runtime_us == t->runtime_us)
                ks_str(&l, " STARVED");
        }
        ks_str(&l, "\n");
        ks_put(fd, &l);
    }
    ks_str(&l, "== ");
    ks_num(&l, nb);
    ks_str(&l, " threads: ");
    ks_num(&l, running);
    ks_str(&l, " running, ");
    ks_num(&l, ready);
    ks_str(&l, " ready with no core, ");
    ks_num(&l, asleep);
    ks_str(&l, " asleep, ");
    ks_num(&l, lock);
    ks_str(&l, " on kernel locks\n");
    ks_put(fd, &l);
}

/* --- the starvation guard -------------------------------------------------------------------------- */

typedef struct {
    int tid;
    unsigned long long runtime;
    unsigned char ready; /* ready with no core at this pass */
    int ready_ms;        /* how long it has stood ready with no CPU time */
    /* sampled since the last ps4_guard_report */
    unsigned on_core, passes_seen, starved, boosts;
    unsigned boosts_all;
    unsigned char told; /* its "left alone" line written */
    char name[32];
} guard_entry;

static guard_entry s_g[KS_MAX];
static int s_gn;
static volatile int s_g_lock; /* the guard's table: its thread and ps4_guard_report */
static struct {
    int period_ms, starve_ms, boost, log_fd;
    unsigned long long passes, report_passes, boosts, read_us, read_us_max;
    int self_tid;
    volatile int on;
} s_guard;

static void g_lock(void) {
    while (__atomic_exchange_n(&s_g_lock, 1, __ATOMIC_ACQUIRE)) ks_sleep_ms(1);
}
static void g_unlock(void) { __atomic_store_n(&s_g_lock, 0, __ATOMIC_RELEASE); }

static guard_entry* g_find(int tid, int add) {
    for (int i = 0; i < s_gn; i++)
        if (s_g[i].tid == tid) return &s_g[i];
    if (!add) return NULL;
    if (s_gn < KS_MAX) {
        guard_entry* e = &s_g[s_gn++];
        memset(e, 0, sizeof *e);
        e->tid = tid;
        return e;
    }
    /* full: reuse an entry not seen at the last pass */
    for (int i = 0; i < s_gn; i++)
        if (!s_g[i].passes_seen && !s_g[i].boosts_all) {
            memset(&s_g[i], 0, sizeof s_g[i]);
            s_g[i].tid = tid;
            return &s_g[i];
        }
    return NULL;
}

static void entry_name(guard_entry* e, const ps4_kstate_thread_t* t) {
    char watched[32];
    if (t->name[0] && strcmp(t->name, "(unnamed)")) {
        memcpy(e->name, t->name, 17);
    } else if (ps4_watched_name(t->tid, watched, sizeof watched) == 0 && watched[0] && strcmp(watched, "(unnamed)")) {
        memcpy(e->name, watched, sizeof e->name);
        e->name[sizeof e->name - 1] = 0;
    } else {
        ks_line l = {.len = 0};
        ks_str(&l, "tid ");
        ks_num(&l, t->tid);
        l.text[l.len] = 0;
        memcpy(e->name, l.text, (size_t)l.len + 1);
    }
}

/* The guard's raise and its undo. By rtprio_thread when the calibration checked its numbers: any thread of the
 * app, and no lock (s_rtp_ok); else through the kit's thread watch (scePthreadSetprio: the kit's threads only,
 * and it can block on a starved thread's lock). 0 raised, 1 at or above the boost already, -1 not raised. */
static int g_raise(int tid, int boost, int* old, struct ks_rtprio* old_rtp) {
    *old = -1;
    if (s_rtp_ok) {
        if (ks_rtprio_thread(KS_RTP_LOOKUP, tid, old_rtp)) return -1;
        *old = (int)old_rtp->prio + s_rtp_off;
        if (*old > 0 && *old <= boost) return 1;
        struct ks_rtprio b = {old_rtp->type, (unsigned short)(boost - s_rtp_off)};
        return ks_rtprio_thread(KS_RTP_SET, tid, &b) ? -1 : 0;
    }
    return ps4_watched_set_priority(tid, boost, old, 1);
}
static void g_undo(int tid, int boost, int old, const struct ks_rtprio* old_rtp) {
    if (s_rtp_ok) {
        /* only if it is still at the boost: a thread that set its own priority meanwhile keeps that */
        struct ks_rtprio now;
        if (!ks_rtprio_thread(KS_RTP_LOOKUP, tid, &now) && (int)now.prio + s_rtp_off == boost) {
            struct ks_rtprio back = *old_rtp;
            ks_rtprio_thread(KS_RTP_SET, tid, &back);
        }
        return;
    }
    ps4_watched_set_priority(tid, old, NULL, 0);
}

static void* guard_thread(void* arg) {
    (void)arg;
    static ps4_kstate_thread_t cur[KS_MAX];
    static struct {
        int tid, old;
        struct ks_rtprio old_rtp;
    } boosted[KS_MAX];
    int nboosted = 0;
    ps4_kit_name_thread("ps4 guard");
    ps4_kstate_init("ps4 guard");
    ps4_kit_set_thread_priority(256);
    s_guard.self_tid = pthread_getthreadid_np();
    {
        ks_line l = {.len = 0};
        ks_str(&l, "[guard] ");
        ks_str(&l, s_calibration);
        ks_str(&l, s_ready > 0 ? "\n" : " - the starvation guard is off\n");
        ks_put(s_guard.log_fd, &l);
        ks_str(&l, "[guard] on: every ");
        ks_num(&l, s_guard.period_ms);
        ks_str(&l, " ms, a thread ready with no core for ");
        ks_num(&l, s_guard.starve_ms);
        ks_str(&l, " ms is raised to priority ");
        ks_num(&l, s_guard.boost);
        ks_str(&l, s_rtp_ok ? " until the next pass (rtprio_thread: any thread, no lock)\n"
                            : " until the next pass (scePthreadSetprio: the kit's threads)\n");
        if (s_ready > 0) ks_put(s_guard.log_fd, &l);
    }
    if (s_ready <= 0) return NULL;
    unsigned long long last_log = 0;
    unsigned logged_this_second = 0, quiet = 0;
    for (;;) {
        ks_sleep_ms(s_guard.period_ms);
        /* the last pass's raised threads back first */
        for (int i = 0; i < nboosted; i++) g_undo(boosted[i].tid, s_guard.boost, boosted[i].old, &boosted[i].old_rtp);
        nboosted = 0;
        if (!s_guard.on) continue;
        const unsigned long long t0 = ks_now_us();
        const int n = read_threads(cur, KS_MAX, 50, 1);
        const unsigned long long cost = ks_now_us() - t0;
        if (n < 0) continue;
        s_guard.passes++;
        s_guard.read_us += cost;
        if (cost > s_guard.read_us_max) s_guard.read_us_max = cost;
        g_lock();
        s_guard.report_passes++;
        for (int i = 0; i < s_gn; i++) s_g[i].ready = 0;
        for (int i = 0; i < n; i++) {
            const ps4_kstate_thread_t* t = &cur[i];
            if (t->tid == s_guard.self_tid) continue;
            guard_entry* e = g_find(t->tid, 1);
            if (!e) continue;
            if (!e->name[0] || e->passes_seen == 0) entry_name(e, t);
            e->passes_seen++;
            if (t->stat == 2 && t->oncpu != 0xff) e->on_core++;
            const int ready = t->stat == 2 && t->oncpu == 0xff && !t->on_lock;
            if (ready && e->runtime == t->runtime_us && e->ready_ms >= 0) {
                e->ready_ms += s_guard.period_ms;
            } else {
                e->ready_ms = ready ? 0 : -1;
            }
            e->runtime = t->runtime_us;
            e->ready = (unsigned char)ready;
            if (e->ready_ms >= s_guard.starve_ms) {
                e->starved++;
                int old = -1;
                struct ks_rtprio old_rtp = {0, 0};
                const int set = nboosted < KS_MAX ? g_raise(t->tid, s_guard.boost, &old, &old_rtp) : -2;
                if (set == -1 || set == 1) {
                    /* starved, and not to be raised: not one of the kit's threads, or already at or above the
                     * boost (once a thread: the report shows who) */
                    if (!e->told) {
                        e->told = 1;
                        ks_line l = {.len = 0};
                        ks_str(&l, "[guard] '");
                        ks_name(&l, e->name, 31);
                        ks_str(&l, "' (tid ");
                        ks_num(&l, t->tid);
                        ks_str(&l, set == 1 ? ", priority " : "");
                        if (set == 1) ks_num(&l, old);
                        ks_str(&l, ") stood ready with no core for ");
                        ks_num(&l, e->ready_ms);
                        ks_str(&l, set == 1    ? " ms at or above the boost's priority: left alone\n"
                                   : s_rtp_ok ? " ms and rtprio_thread could not raise it: left alone\n"
                                              : " ms and is not one of the kit's threads: left alone\n");
                        ks_put(s_guard.log_fd, &l);
                    }
                }
                if (set == 0) {
                    boosted[nboosted].tid = t->tid;
                    boosted[nboosted].old = old;
                    boosted[nboosted].old_rtp = old_rtp;
                    nboosted++;
                    e->boosts++;
                    e->boosts_all++;
                    s_guard.boosts++;
                    /* a line for the first boosts, then at most 4 a second */
                    const unsigned long long now = ks_now_us();
                    if (now - last_log >= 1000000ull) {
                        last_log = now;
                        if (quiet) {
                            ks_line l = {.len = 0};
                            ks_str(&l, "[guard] (");
                            ks_num(&l, quiet);
                            ks_str(&l, " more raised in the second before)\n");
                            ks_put(s_guard.log_fd, &l);
                        }
                        logged_this_second = 0;
                        quiet = 0;
                    }
                    if (logged_this_second < 4) {
                        logged_this_second++;
                        ks_line l = {.len = 0};
                        ks_str(&l, "[guard] '");
                        ks_name(&l, e->name, 31);
                        ks_str(&l, "' (tid ");
                        ks_num(&l, t->tid);
                        ks_str(&l, ", priority ");
                        ks_num(&l, old);
                        ks_str(&l, ") stood ready with no core for ");
                        ks_num(&l, e->ready_ms);
                        ks_str(&l, " ms: raised to ");
                        ks_num(&l, s_guard.boost);
                        ks_str(&l, " for ");
                        ks_num(&l, s_guard.period_ms);
                        ks_str(&l, " ms; on the cores:");
                        int shown = 0;
                        for (int k = 0; k < n && shown < 8; k++)
                            if (cur[k].stat == 2 && cur[k].oncpu != 0xff && cur[k].tid != s_guard.self_tid) {
                                guard_entry* h = g_find(cur[k].tid, 0);
                                ks_str(&l, shown ? ", '" : " '");
                                if (h && h->name[0]) ks_name(&l, h->name, 31);
                                else ks_num(&l, cur[k].tid);
                                ks_str(&l, "' ");
                                if (cur[k].priority > 0) ks_num(&l, cur[k].priority);
                                shown++;
                            }
                        ks_str(&l, "\n");
                        ks_put(s_guard.log_fd, &l);
                    } else {
                        quiet++;
                    }
                }
                e->ready_ms = 0; /* a whole starve_ms again before the next boost */
            }
        }
        g_unlock();
    }
    return NULL;
}

void ps4_kit_start_starvation_guard(int period_ms, int starve_ms, int boost_priority, int log_fd) {
    if (s_guard.period_ms) return;
    s_guard.period_ms = period_ms > 10 ? period_ms : 10;
    s_guard.starve_ms = starve_ms > s_guard.period_ms ? starve_ms : s_guard.period_ms;
    s_guard.boost = boost_priority >= 256 && boost_priority <= 767 ? boost_priority : 500;
    s_guard.log_fd = log_fd;
    s_guard.on = 1;
    pthread_t t;
    if (pthread_create(&t, NULL, guard_thread, NULL) == 0) pthread_detach(t);
}

void ps4_guard_set_enabled(int on) { s_guard.on = on != 0; }
void ps4_guard_watch(int (*watch_pid)(int pid)) { s_watch_pid = watch_pid; }

/* "name 97%, name 85%, ..." by the passes that found each on a core since the last call, then the
 * raised ones; the read's cost */
void ps4_guard_report(char* out, size_t size, int top) {
    if (!out || !size) return;
    out[0] = 0;
    if (!s_guard.period_ms || s_ready <= 0) return;
    ks_line l = {.len = 0};
    g_lock();
    const unsigned long long passes = s_guard.report_passes;
    int order[KS_MAX], m = 0;
    for (int i = 0; i < s_gn; i++)
        if (s_g[i].on_core) order[m++] = i;
    for (int i = 0; i < m; i++)
        for (int j = i + 1; j < m; j++)
            if (s_g[order[j]].on_core > s_g[order[i]].on_core) {
                const int x = order[i];
                order[i] = order[j];
                order[j] = x;
            }
    ks_str(&l, "cores (");
    ks_num(&l, (long long)passes);
    ks_str(&l, " looks):");
    for (int i = 0; i < m && i < top; i++) {
        const guard_entry* e = &s_g[order[i]];
        ks_str(&l, i ? ", " : " ");
        ks_name(&l, e->name, 31);
        ks_str(&l, " ");
        ks_num(&l, passes ? (long long)(e->on_core * 100ull / passes) : 0);
        ks_str(&l, "%");
    }
    unsigned long long boosts = 0;
    for (int i = 0; i < s_gn; i++) boosts += s_g[i].boosts;
    ks_str(&l, "; starved and raised ");
    ks_num(&l, (long long)boosts);
    if (boosts) {
        ks_str(&l, " (");
        int shown = 0;
        for (int i = 0; i < s_gn && shown < 6; i++)
            if (s_g[i].boosts) {
                ks_str(&l, shown++ ? ", " : "");
                ks_name(&l, s_g[i].name, 31);
                ks_str(&l, " x");
                ks_num(&l, s_g[i].boosts);
            }
        ks_str(&l, ")");
    }
    ks_str(&l, "; look ");
    ks_num(&l, s_guard.passes ? (long long)(s_guard.read_us / s_guard.passes) : 0);
    ks_str(&l, " us (max ");
    ks_num(&l, (long long)s_guard.read_us_max);
    ks_str(&l, ")");
    for (int i = 0; i < s_gn; i++) {
        s_g[i].on_core = 0;
        s_g[i].boosts = 0;
        s_g[i].starved = 0;
        s_g[i].passes_seen = 0;
    }
    s_guard.report_passes = 0;
    g_unlock();
    l.text[l.len] = 0;
    const size_t n = (size_t)l.len < size - 1 ? (size_t)l.len : size - 1;
    memcpy(out, l.text, n);
    out[n] = 0;
}

void ps4_kit_name_thread(const char* name) {
    if (!name) return;
    char k[17];
    size_t n = strlen(name);
    if (n > 16) n = 16;
    memcpy(k, name, n);
    k[n] = 0;
    ps4ks_scePthreadRename(ps4ks_scePthreadSelf(), k);
    ps4_watch_thread(name);
}
