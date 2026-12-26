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
 * The starvation guard: the PS4 schedules strictly by priority - one queue for all the cores, the ready thread of the
 * highest priority runs (sched_rt.c in the kernel, read in 14.04's image) - and gives threads of one priority no
 * turns unless they are round robin ones - a busy thread keeps its core until it blocks - nor does it ever raise a
 * thread that has waited long for one (Windows does both: quantum ends, and its starvation boost after ~4 s). Ported programs'
 * busy waits were written for that: on the PS4 a spinning thread can hold a core for good while the thread
 * it waits for stands ready behind it (WinePS4 v00.70; God of War: Ascension v00.04 and v00.05, whose
 * every thread then stood behind a starved holder of the stdio lock). The guard, a thread at the highest
 * priority, reads the kernel view every period: a thread of the app that stood ready with no core and no
 * CPU time since the pass before, for starve_ms, is raised to the boost priority until the next pass. Its
 * passes also count which threads were on a core: a sampled CPU share per thread (ps4_guard_report).
 *
 * A guard reaches the threads of its own process only: rtprio_thread looks a thread up with tdfind(lwpid,
 * curproc->p_pid), as FreeBSD 9's (ESRCH for another process's; read in the 5.05, 7.02, 11.50, 13.52, 14.02 and 14.04
 * kernels). An app that runs processes of its own starts one in each (ps4_kit_start_guard).
 *
 * A quarter second in every 1.25 is little for a thread that has seconds of work (WinePS4 v01.53: Granny Remake's
 * shader compiler threads, below the normal priority, behind the game's busy ones: no frame for 110 s).
 * ps4_kit_start_guard's steps: a starved thread goes to the priority of the app's normal threads, round robin with
 * them, and stays there until it has slept or hold_ms are over; one that starves there too goes above them all for
 * turn_ms. */

#include <errno.h>
#include <pthread.h>
#include <signal.h>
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

#ifdef KS_HOST_TEST /* (tests/guard: a PS4 scheduler in virtual time) */
unsigned long long ks_now_us(void);
void ks_sleep_ms(int ms);
long ks_sysctl(int* mib, unsigned int len, void* old, size_t* oldlen);
struct ks_rtprio {
    unsigned short type, prio;
};
long ks_rtprio_thread(int function, int lwpid, struct ks_rtprio* rtp);
#define KS_RTP_LOOKUP 0
#define KS_RTP_SET 1
#else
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
#endif /* !KS_HOST_TEST */

/* --- the records ----------------------------------------------------------------------------------- */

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

/* the records' buffer (under s_init_lock) */
static int map_buffer(void) {
    void* buffer = NULL;
    if (s_buf) return 1;
    if (sceKernelMapFlexibleMemory(&buffer, KS_BUFFER, PROT_READ | PROT_WRITE, 0) != 0) return 0;
    s_buf = (unsigned char*)buffer;
    s_buf_size = KS_BUFFER;
    memset(s_buf, 0, s_buf_size);
    return 1;
}

int ps4_kstate_init(const char* own_name) {
    pthread_mutex_lock(&s_init_lock);
    if (!s_ready) {
        if (map_buffer()) {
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
    unsigned long long look; /* the last look that saw it */
    unsigned char ready;     /* ready with no core at the last look */
    unsigned char asleep;    /* asleep at the last look */
    unsigned char level;     /* raised to step[level - 1]; 0: at its own priority */
    unsigned char told;      /* its "left alone" line written */
    int own;                 /* (raised) the priority it had */
    int ready_ms;            /* how long it has stood ready with (almost) no CPU time */
    int raised_ms;           /* how long it has been raised */
    int top_ms;              /* ... to step[1] */
    /* sampled since the last ps4_guard_report */
    unsigned on_core, passes_seen, starved, boosts;
    unsigned boosts_all;
    char name[32];
} guard_entry;

#define KS_TOP_MAX 3 /* this many at step[1] at once */
static guard_entry s_g[KS_MAX];
static int s_gn;
static volatile int s_g_lock; /* the guard's table: its thread and ps4_guard_report */
static struct {
    ps4_guard_options_t o;
    int steps; /* 1: ps4_kit_start_guard's way; 0: every raise until the next look, a line each (4 a second) */
    unsigned long long passes, report_passes, boosts, read_us, read_us_max;
    int self_tid;
    volatile int on;
} s_guard;

/* (ps4_guard_own_priority) tid << 32 | priority, by the thread id's low bits */
static unsigned long long s_own[1024];

/* not for good: a caller of ps4_guard_report may stand with no core itself while it holds it */
static int g_lock(int wait_ms) {
    for (int i = 0; __atomic_exchange_n(&s_g_lock, 1, __ATOMIC_ACQUIRE); i++) {
        if (i >= wait_ms) return 0;
        ks_sleep_ms(1);
    }
    return 1;
}
static void g_unlock(void) { __atomic_store_n(&s_g_lock, 0, __ATOMIC_RELEASE); }

static guard_entry* g_find(int tid, int add) {
    for (int i = 0; i < s_gn; i++)
        if (s_g[i].tid == tid) return &s_g[i];
    if (!add) return NULL;
    guard_entry* e = NULL;
    if (s_gn < KS_MAX) {
        e = &s_g[s_gn++];
    } else {
        /* full: the place of a thread that has ended (not at this look nor the one before; the longest gone) */
        for (int i = 0; i < s_gn; i++)
            if (s_g[i].look + 1 < s_guard.passes && (!e || s_g[i].look < e->look)) e = &s_g[i];
        if (!e) return NULL;
    }
    memset(e, 0, sizeof *e);
    e->tid = tid;
    return e;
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

void ps4_guard_own_priority(int tid, int priority) {
    if (tid > 0 && priority >= 256 && priority <= 767)
        __atomic_store_n(&s_own[tid & 1023], (unsigned long long)(unsigned)tid << 32 | (unsigned)priority, __ATOMIC_SEQ_CST);
}

void ps4_guard_thread_began(int tid) {
    unsigned long long said = __atomic_load_n(&s_own[tid & 1023], __ATOMIC_SEQ_CST);
    if (said && (int)(said >> 32) == tid)
        __atomic_compare_exchange_n(&s_own[tid & 1023], &said, 0, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

/* The guard's raise and its undo. By rtprio_thread when the calibration checked its numbers: any thread of this
 * process, and no lock (s_rtp_ok); else through the kit's thread watch (scePthreadSetprio: the kit's threads only,
 * and it can block on a starved thread's lock). */
static int g_priority(int tid) {
    struct ks_rtprio r = {0, 0};
    return ks_rtprio_thread(KS_RTP_LOOKUP, tid, &r) ? -1 : (int)r.prio + s_rtp_off;
}
static int g_set(int tid, int priority) {
    struct ks_rtprio r = {0, 0};
    if (ks_rtprio_thread(KS_RTP_LOOKUP, tid, &r)) return -1;
    r.prio = (unsigned short)(priority - s_rtp_off);
    return ks_rtprio_thread(KS_RTP_SET, tid, &r) ? -1 : 0;
}

/* to the next step above where it is: 0 raised, 1 above every step already, 2 its turn above them all comes later, -1 not to be raised; *had: where it was */
static int g_raise(guard_entry* e, int* had) {
    *had = -1;
    if (!s_rtp_ok) {
        const int set = ps4_watched_set_priority(e->tid, s_guard.o.step[0], had, 1);
        if (set) return set;
        e->own = *had;
        e->level = 1;
    } else {
        const int now = g_priority(e->tid);
        if (now < 0) return -1;
        *had = now;
        /* (raised, and not where the raise put it: it got a priority of its own meanwhile) */
        if (e->level && now != s_guard.o.step[e->level - 1]) e->level = 0;
        int k = 0;
        while (k < 2 && (!s_guard.o.step[k] || s_guard.o.step[k] >= now)) k++;
        if (k == 2) return 1;
        if (k == 1) {
            /* above them all a few at a time: the cores left are for the app's own threads above normal (its sound) */
            int top = 0;
            for (int i = 0; i < s_gn; i++) top += s_g[i].level == 2;
            if (top >= KS_TOP_MAX) return 2;
        }
        if (g_set(e->tid, s_guard.o.step[k])) return -1;
        if (!e->level) {
            e->own = now;
            e->raised_ms = 0;
        }
        e->level = (unsigned char)(k + 1);
    }
    e->top_ms = 0;
    e->asleep = 0;
    return 0;
}
/* back to its own priority, or (step 0) from step[1] to step[0] if that is above its own */
static void g_undo(guard_entry* e, int to_first) {
    if (!e->level) return;
    if (!s_rtp_ok) {
        ps4_watched_set_priority(e->tid, e->own, NULL, 0);
        e->level = 0;
        return;
    }
    /* only if it is still where the raise put it: a thread that got a priority meanwhile keeps that */
    const int step = s_guard.o.step[e->level - 1];
    e->level = 0;
    if (g_priority(e->tid) != step) return;
    int own = e->own;
    unsigned long long said = __atomic_load_n(&s_own[e->tid & 1023], __ATOMIC_SEQ_CST);
    if ((int)(said >> 32) == e->tid) own = (int)(said & 0xffffffff);
    if (to_first && own > s_guard.o.step[0]) {
        if (!g_set(e->tid, s_guard.o.step[0])) e->level = 1;
        return;
    }
    if (own != step) g_set(e->tid, own);
    /* a priority the app gave it between the two reads above and that set: that one (libkernel, which keeps what it
     * set last, would drop the app's next set to the same number) */
    for (int i = 0; i < 4; i++) {
        const unsigned long long again = __atomic_load_n(&s_own[e->tid & 1023], __ATOMIC_SEQ_CST);
        if (again == said || (int)(again >> 32) != e->tid) break;
        said = again;
        g_set(e->tid, (int)(again & 0xffffffff));
    }
}

static void put_label(ks_line* l) {
    ks_str(l, "[guard");
    if (s_guard.o.label[0]) ks_str(l, " ");
    ks_str(l, s_guard.o.label);
    ks_str(l, "] ");
}

/* "; on the cores: 'name' priority, ..." */
static void put_on_cores(ks_line* l, const ps4_kstate_thread_t* cur, int n) {
    int shown = 0;
    ks_str(l, "; on the cores:");
    for (int k = 0; k < n && shown < 8; k++)
        if (cur[k].stat == 2 && cur[k].oncpu != 0xff && cur[k].tid != s_guard.self_tid) {
            guard_entry* h = g_find(cur[k].tid, 0);
            ks_str(l, shown ? ", '" : " '");
            if (h && h->name[0]) ks_name(l, h->name, 31);
            else ks_num(l, cur[k].tid);
            ks_str(l, "' ");
            if (cur[k].priority > 0) ks_num(l, cur[k].priority);
            shown++;
        }
    ks_str(l, "\n");
}

/* A raise's line. Every raise until the next look (steps 0): the first boosts, then at most 4 a second. In steps:
 * the first 8, then one every 10 s with how many there were. */
static void log_raise(const guard_entry* e, int had, const ps4_kstate_thread_t* cur, int n, unsigned long long now) {
    static unsigned long long last_log;
    static unsigned logged, quiet;
    ks_line l = {.len = 0};

    if (!s_guard.steps && now - last_log >= 1000000ull) {
        last_log = now;
        if (quiet) {
            ks_str(&l, "[guard] (");
            ks_num(&l, quiet);
            ks_str(&l, " more raised in the second before)\n");
            ks_put(s_guard.o.log_fd, &l);
        }
        logged = 0;
        quiet = 0;
    }
    if (s_guard.steps ? logged >= 8 && now - last_log < 10000000ull : logged >= 4) {
        quiet++;
        return;
    }
    logged++;
    if (s_guard.steps) last_log = now;
    put_label(&l);
    ks_str(&l, "'");
    ks_name(&l, e->name, 31);
    ks_str(&l, "' (tid ");
    ks_num(&l, e->tid);
    ks_str(&l, ", priority ");
    ks_num(&l, had);
    ks_str(&l, ") stood ready with no core for ");
    ks_num(&l, e->ready_ms);
    ks_str(&l, " ms: raised to ");
    ks_num(&l, s_guard.o.step[e->level - 1]);
    if (!s_guard.steps) {
        ks_str(&l, " for ");
        ks_num(&l, s_guard.o.period_ms);
        ks_str(&l, " ms");
    } else {
        ks_str(&l, e->level == 1 ? " until it sleeps, for " : " for ");
        ks_num(&l, e->level == 1 ? s_guard.o.hold_ms : s_guard.o.turn_ms);
        ks_str(&l, " ms at most");
        if (quiet) {
            ks_str(&l, " (");
            ks_num(&l, quiet);
            ks_str(&l, " more raises since the last line)");
            quiet = 0;
        }
    }
    put_on_cores(&l, cur, n);
    ks_put(s_guard.o.log_fd, &l);
}

static void log_left_alone(guard_entry* e, int set, int had) {
    ks_line l = {.len = 0};
    if (e->told) return; /* (once a thread: the report shows who) */
    e->told = 1;
    put_label(&l);
    ks_str(&l, "'");
    ks_name(&l, e->name, 31);
    ks_str(&l, "' (tid ");
    ks_num(&l, e->tid);
    ks_str(&l, set == 1 ? ", priority " : "");
    if (set == 1) ks_num(&l, had);
    ks_str(&l, ") stood ready with no core for ");
    ks_num(&l, e->ready_ms);
    ks_str(&l, set == 1    ? " ms at or above the boost's priority: left alone\n"
               : s_rtp_ok ? " ms and rtprio_thread could not raise it: left alone\n"
                          : " ms and is not one of the kit's threads: left alone\n");
    ks_put(s_guard.o.log_fd, &l);
}

static void (*volatile s_look)(const ps4_kstate_thread_t*, int, unsigned long long); /* (ps4_guard_set_look) */

/* one look: 1 if a thread stands with no core or is raised (the next look comes sooner) */
static int guard_look(unsigned long long* last_us) {
    static ps4_kstate_thread_t cur[KS_MAX];
    const ps4_guard_options_t* o = &s_guard.o;
    const unsigned long long t0 = ks_now_us();
    const int n = read_threads(cur, KS_MAX, 50, 1);
    const unsigned long long now = ks_now_us(), cost = now - t0;
    int busy = 0;

    void (*look)(const ps4_kstate_thread_t*, int, unsigned long long) = s_look;
    if (look && n > 0) look(cur, n, t0);
    if (n < 0 || !g_lock(50)) return 1;
    const unsigned long long us = *last_us ? t0 - *last_us : 0;
    const int ms = !s_guard.steps ? o->period_ms : (int)(us / 1000);
    *last_us = t0;
    s_guard.passes++;
    s_guard.report_passes++;
    s_guard.read_us += cost;
    if (cost > s_guard.read_us_max) s_guard.read_us_max = cost;
    for (int i = 0; i < n; i++) {
        const ps4_kstate_thread_t* t = &cur[i];
        if (t->tid == s_guard.self_tid) continue;
        guard_entry* e = g_find(t->tid, 1);
        if (!e) continue;
        if (t->runtime_us < e->runtime) { /* its thread id went to a new thread, which has its own priority */
            memset(e, 0, sizeof *e);
            e->tid = t->tid;
        }
        if (!e->name[0] || e->passes_seen == 0) entry_name(e, t);
        const int first = !e->look || e->look + 1 < s_guard.passes; /* (nothing known of the time since the last look) */
        const unsigned long long gained = t->runtime_us - e->runtime;
        const int ready = t->stat == 2 && t->oncpu == 0xff && !t->on_lock;
        const int asleep = t->stat == 3 && !t->on_lock;
        const int slept = !first && asleep && e->asleep && !gained;
        e->look = s_guard.passes;
        e->passes_seen++;
        if (t->stat == 2 && t->oncpu != 0xff) e->on_core++;
        if (!first && ready && e->ready && gained * 100 <= us * (unsigned)o->low_share)
            e->ready_ms += ms;
        else
            e->ready_ms = 0;
        e->runtime = t->runtime_us;
        e->ready = (unsigned char)ready;
        e->asleep = (unsigned char)asleep;
        if (ready) busy = 1;
        if (e->level) {
            e->raised_ms += ms;
            if (e->level == 2) e->top_ms += ms;
            if (slept || e->raised_ms >= o->hold_ms) {
                g_undo(e, 0);
                e->ready_ms = 0;
            } else if (e->level == 2 && e->top_ms >= o->turn_ms) {
                g_undo(e, 1);
                e->ready_ms = 0;
            }
        }
        if (e->ready_ms >= o->starve_ms) {
            int had = -1;
            const int set = g_raise(e, &had);
            if (set == 2) continue; /* (its ready_ms stay: the next free turn is its) */
            e->starved++;
            if (set) {
                log_left_alone(e, set, had);
            } else {
                e->boosts++;
                e->boosts_all++;
                s_guard.boosts++;
                log_raise(e, had, cur, n, now);
            }
            e->ready_ms = 0; /* a whole starve_ms again before the next step */
        }
        if (e->level) busy = 1;
    }
    /* raised ones that have ended */
    for (int i = 0; i < s_gn; i++)
        if (s_g[i].level && s_g[i].look != s_guard.passes && s_rtp_ok && g_priority(s_g[i].tid) < 0) s_g[i].level = 0;
    g_unlock();
    return busy;
}

static void* guard_thread(void* arg) {
    (void)arg;
    unsigned long long last_us = 0;
    int busy = 0;
    ps4_kit_name_thread("ps4 guard");
    ps4_kstate_init("ps4 guard");
    ps4_kit_set_thread_priority(256);
    s_guard.self_tid = pthread_getthreadid_np();
    {
        ks_line l = {.len = 0};
        if (!s_guard.steps || s_ready <= 0 || !s_rtp_ok) {
            put_label(&l);
            ks_str(&l, s_calibration);
            ks_str(&l, s_ready > 0 ? "\n" : " - the starvation guard is off\n");
            ks_put(s_guard.o.log_fd, &l);
        }
        put_label(&l);
        ks_str(&l, "on: every ");
        ks_num(&l, s_guard.o.period_ms);
        ks_str(&l, " ms, a thread ready with no core for ");
        ks_num(&l, s_guard.o.starve_ms);
        ks_str(&l, " ms is raised to priority ");
        ks_num(&l, s_guard.o.step[0]);
        if (s_guard.steps) {
            ks_str(&l, " until it sleeps (");
            ks_num(&l, s_guard.o.hold_ms);
            ks_str(&l, " ms at most), then to ");
            ks_num(&l, s_guard.o.step[1]);
            ks_str(&l, " for ");
            ks_num(&l, s_guard.o.turn_ms);
            ks_str(&l, " ms");
        } else {
            ks_str(&l, " until the next pass");
        }
        ks_str(&l, s_rtp_ok ? " (rtprio_thread: this process's threads, no lock)\n"
                            : " (scePthreadSetprio: the kit's threads)\n");
        if (s_ready > 0) ks_put(s_guard.o.log_fd, &l);
    }
    if (s_ready <= 0) return NULL;
    for (;;) {
        ks_sleep_ms(busy && s_guard.steps ? s_guard.o.busy_ms : s_guard.o.period_ms);
        if (!s_guard.steps || !s_guard.on) {
            /* the last pass's raised threads back first */
            for (int i = 0; i < s_gn; i++) g_undo(&s_g[i], 0);
            busy = 0;
        }
        if (!s_guard.on) {
            last_us = 0;
            continue;
        }
        busy = guard_look(&last_us);
    }
    return NULL;
}

static int guard_priority(int priority, int otherwise) {
    return priority >= 256 && priority <= 767 ? priority : otherwise;
}

static int guard_start(void) {
    pthread_t t;
    sigset_t all, old;
    int err;

    /* (its memory now, by the caller: a program that lays out its address space after this finds it settled) */
    pthread_mutex_lock(&s_init_lock);
    if (!s_ready) map_buffer();
    pthread_mutex_unlock(&s_init_lock);
    s_guard.on = 1;
    /* no signal of the process's on this thread: a handler may expect one of the app's own */
    if (s_guard.steps) {
        sigfillset(&all);
        pthread_sigmask(SIG_BLOCK, &all, &old);
    }
    err = pthread_create(&t, NULL, guard_thread, NULL);
    if (s_guard.steps) pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (err) {
        s_guard.o.period_ms = 0;
        return -1;
    }
    pthread_detach(t);
    return 0;
}

void ps4_kit_start_starvation_guard(int period_ms, int starve_ms, int boost_priority, int log_fd) {
    if (s_guard.o.period_ms) return;
    memset(&s_guard.o, 0, sizeof s_guard.o);
    s_guard.steps = 0;
    s_guard.o.period_ms = period_ms > 10 ? period_ms : 10;
    s_guard.o.starve_ms = starve_ms > s_guard.o.period_ms ? starve_ms : s_guard.o.period_ms;
    s_guard.o.step[0] = guard_priority(boost_priority, 500);
    s_guard.o.log_fd = log_fd;
    guard_start();
}

int ps4_kit_start_guard(const ps4_guard_options_t* options) {
    if (!options || s_guard.o.period_ms) return -1;
    s_guard.o = *options;
    ps4_guard_options_t* o = &s_guard.o;
    o->label[sizeof o->label - 1] = 0;
    if (o->period_ms < 10) o->period_ms = 10;
    if (o->busy_ms < 10 || o->busy_ms > o->period_ms) o->busy_ms = o->period_ms;
    if (o->starve_ms < o->busy_ms) o->starve_ms = o->busy_ms;
    if (o->low_share < 0) o->low_share = 0;
    o->step[0] = guard_priority(o->step[0], 700);
    o->step[1] = guard_priority(o->step[1], 0);
    if (o->hold_ms < o->busy_ms) o->hold_ms = o->busy_ms;
    if (o->turn_ms < o->busy_ms) o->turn_ms = o->busy_ms;
    s_guard.steps = 1;
    return guard_start();
}

void ps4_guard_set_enabled(int on) { s_guard.on = on != 0; }
void ps4_guard_watch(int (*watch_pid)(int pid)) { s_watch_pid = watch_pid; }
int ps4_guard_set_look(void (*look)(const ps4_kstate_thread_t*, int, unsigned long long)) {
    s_look = look;
    return s_guard.o.period_ms ? 0 : -1;
}

/* "name 97%, name 85%, ..." by the passes that found each on a core since the last call, then the
 * raised ones; the read's cost */
void ps4_guard_report(char* out, size_t size, int top) {
    if (!out || !size) return;
    out[0] = 0;
    if (!s_guard.o.period_ms || s_ready <= 0) return;
    ks_line l = {.len = 0};
    if (!g_lock(1000)) return;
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
