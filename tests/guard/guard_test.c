/* ps4-kit: the starvation guard (runtime/ps4_kstate.c, the file itself) against a PS4 scheduler in virtual time.
 *
 * The scheduler is the PS4 kernel's as read in 14.04's image (sched_rt.c): one queue for all the cores, the ready thread
 * of the highest priority runs (256 highest), a preempted one goes to the head of its priority's list, a round robin
 * one whose slice is over to the tail; raising a ready thread moves it at once. rtprio_thread finds the caller's
 * process's threads only. ASSUMED: a tick of 1 ms (a slice is 4 ticks), a look's 2 ms (measured: God of War's logs).
 *
 *   gcc -O2 -DKS_HOST_TEST -Dpthread_create=__wrap_pthread_create -Dpthread_detach=__wrap_pthread_detach \
 *       -Wno-attribute-alias -I ../../runtime -o guard_test guard_test.c ../../runtime/ps4_kstate.c && ./guard_test
 *
 * No arguments: the tests of the guard's states (exit 1 if one fails). "model": the scenarios' table. */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ps4_kit.h"
#include "ps4_kit_diag.h"

struct ks_rtprio { unsigned short type, prio; };

#define STEP 100 /* us */
#define MAXT 2048
enum { SLEEP, READY, RUN, DEAD };
typedef struct thr thr;
struct thr {
    int tid, pid, prio, type, state, k;
    long long seq;             /* its place in its priority's list */
    long long wake;            /* asleep until (-1: until an event) */
    long long left;            /* of what it runs now */
    int slice, core;
    unsigned long long runtime;
    void (*next)(thr*);        /* what it does when `left` is over */
    long long a, b, c;
    int raises;                /* sets by the guard */
    char name[20];
};
static thr T[MAXT];
static int nt, cores = 7, slice_us = 4000, look_us = 2000, looks;
static long long now_us = 1000000, tail = 1, head = -1, end_us;
static thr* guard;
static jmp_buf done;
static int next_tid = 100001;
static void (*every)(void); /* called each step */

static thr* add(const char* name, int prio, void (*next)(thr*)) {
    thr* t = &T[nt++];
    memset(t, 0, sizeof *t);
    t->tid = next_tid++;
    t->pid = getpid();
    t->prio = prio;
    t->type = 2;
    t->state = READY;
    t->seq = tail++;
    t->slice = slice_us;
    t->core = -1;
    t->next = next;
    snprintf(t->name, sizeof t->name, "%s", name);
    return t;
}
static void sleep_for(thr* t, long long us) { t->state = SLEEP; t->wake = us < 0 ? -1 : now_us + us; t->core = -1; }
static void wake(thr* t) {
    if (t->state != SLEEP) return;
    t->state = READY;
    t->seq = tail++;
    t->slice = slice_us;
}
static void run_for(thr* t, long long us) { t->left = us; }
static void yield(thr* t) { t->seq = tail++; if (t->state == RUN) t->state = READY; }
static void set_prio(thr* t, int prio) {
    if (t->state == READY && prio != t->prio) t->seq = tail++;
    t->prio = prio;
}
static int before(const thr* a, const thr* b) {
    if (a->prio != b->prio) return a->prio < b->prio;
    if ((a->state == RUN) != (b->state == RUN)) return a->state == RUN;
    return a->seq < b->seq;
}
static void step(int free_cores) {
    thr* pick[16];
    int n = 0;
    now_us += STEP;
    if (every) every();
    for (int i = 0; i < nt; i++) {
        thr* t = &T[i];
        if (t->state == SLEEP && t->wake >= 0 && t->wake <= now_us) wake(t);
        if (t->state == RUN && t->type == 2 && t->slice <= 0) { t->state = READY; t->seq = tail++; t->slice = slice_us; }
    }
    for (int i = 0; i < nt; i++) {
        thr* t = &T[i];
        if (t == guard || (t->state != READY && t->state != RUN)) continue;
        int at = n;
        while (at > 0 && before(t, pick[at - 1])) at--;
        if (at >= free_cores) continue;
        if (n < free_cores) n++;
        for (int j = n - 1; j > at; j--) pick[j] = pick[j - 1];
        pick[at] = t;
    }
    for (int i = 0; i < nt; i++) {
        thr* t = &T[i];
        int on = 0;
        for (int j = 0; j < n && !on; j++) on = pick[j] == t;
        if (t->state == RUN && !on) { t->state = READY; t->seq = head--; t->core = -1; }
    }
    for (int j = 0; j < n; j++) { pick[j]->state = RUN; pick[j]->core = j; }
    for (int j = 0; j < n; j++) {
        thr* t = pick[j];
        t->runtime += STEP;
        t->slice -= STEP;
        t->left -= STEP;
        if (t->left <= 0) t->next(t);
    }
}
static void sim(long long us, int guard_runs) {
    for (long long e = now_us + us; now_us < e;) {
        if (now_us >= end_us) longjmp(done, 1);
        step(cores - guard_runs);
    }
}
static thr* by_tid(int tid) {
    for (int i = 0; i < nt; i++) if (T[i].tid == tid && T[i].state != DEAD) return &T[i];
    return NULL;
}

/* --- what ps4_kstate.c calls ---------------------------------------------------------------------- */
unsigned long long ks_now_us(void) { return (unsigned long long)now_us; }
void ks_sleep_ms(int ms) { sim(ms * 1000LL, 0); }
long ks_sysctl(int* mib, unsigned int len, void* old, size_t* oldlen) {
    unsigned char* p = old;
    size_t room = *oldlen, n = 0;
    (void)mib; (void)len;
    if (looks++) sim(look_us, 1);
    for (int i = 0; i < nt && n + 1096 <= room; i++) {
        const thr* t = &T[i];
        if (t->state == DEAD) continue;
        unsigned char* e = p + n;
        memset(e, 0, 1096);
        int size = 1096;
        unsigned short pri[4] = {(unsigned short)t->type, (unsigned short)t->prio, (unsigned short)t->prio, (unsigned short)t->prio};
        memcpy(e, &size, 4); memcpy(e + 72, &t->pid, 4); memcpy(e + 600, &t->tid, 4); memcpy(e + 604, pri, 8);
        memcpy(e + 328, &t->runtime, 8);
        memcpy(e + 394, t->name, strlen(t->name) + 1);
        e[388] = t->state == SLEEP ? 3 : 2;
        e[392] = t == guard ? 7 : t->state == RUN ? (unsigned char)t->core : 0xff;
        n += 1096;
    }
    *oldlen = n;
    return 0;
}
static int refuse_set, race_hit;
static void race_hook(thr* t);
long ks_rtprio_thread(int function, int lwpid, struct ks_rtprio* r) {
    thr* t = lwpid ? by_tid(lwpid) : guard;
    if (!t || t->pid != getpid()) return -3; /* ESRCH */
    if (function == 0) { r->type = (unsigned short)t->type; r->prio = (unsigned short)t->prio; race_hook(t); return 0; }
    if (refuse_set && t != guard) return -1;
    if (t != guard) t->raises++;
    t->type = r->type;
    set_prio(t, r->prio);
    return 0;
}
int sceKernelMapFlexibleMemory(void** a, size_t len, int prot, int flags) { (void)prot; (void)flags; *a = malloc(len); return 0; }
int pthread_getthreadid_np(void) { return guard->tid; }
void* scePthreadSelf(void) { return guard; }
int scePthreadRename(void* t, const char* n) { snprintf(((thr*)t)->name, 20, "%s", n); return 0; }
int ps4_kit_thread_priority(void) { return guard->prio; }
void ps4_kit_set_thread_priority(int p) { guard->prio = p; }
void ps4_watch_thread(const char* n) { (void)n; }
int ps4_watched_name(int tid, char* o, size_t s) { (void)tid; (void)o; (void)s; return -1; }
int ps4_watched_set_priority(int tid, int p, int* old, int r) { (void)tid; (void)p; (void)old; (void)r; return -1; }
static void* (*guard_main)(void*);
static void* guard_arg;
int __wrap_pthread_create(pthread_t* t, const void* a, void* (*f)(void*), void* arg) { (void)t; (void)a; guard_main = f; guard_arg = arg; return 0; }
int __wrap_pthread_detach(pthread_t t) { (void)t; return 0; }

/* --- running ---------------------------------------------------------------------------------------- */
static int share = 5, yield_nap = 1, job_w = 1000;
enum { NONE, OLD, NEW }; /* no guard; v01.53's way were it in the program (480 for a look); the steps */
static int log_fd = -1;
static void never(thr* t) { t->left = 1LL << 60; }
static void go(int kind, long long ms) {
    static const ps4_guard_options_t opt = {.period_ms = 250, .busy_ms = 100, .starve_ms = 250, .low_share = 5,
        .step = {700, 645}, .hold_ms = 2000, .turn_ms = 250, .label = "test"};
    end_us = now_us + ms * 1000;
    if (setjmp(done)) return;
    if (kind != NONE) {
        guard = add("guard", 256, never);
        guard->state = RUN;
        if (kind == OLD) ps4_kit_start_starvation_guard(250, 1000, 480, log_fd);
        else { ps4_guard_options_t o = opt; o.log_fd = log_fd; o.low_share = share; ps4_kit_start_guard(&o); }
        guard_main(guard_arg);
    }
    sim(1LL << 60, 0);
}

/* behaviours */
static int jobs, jobs_done, job_us = 300000;
static long long all_done_at;
static void spin(thr* t) {            /* a busy wait for the jobs; b: it yields; c: sleeps this long each 64 yields */
    if (jobs_done >= jobs) { sleep_for(t, -1); return; }
    run_for(t, STEP);
    if (t->b) yield(t);
    if (t->c && ++t->a >= t->c) { t->a = 0; sleep_for(t, STEP * yield_nap); }
}
static void compile(thr* t) {         /* takes a job, works, takes the next; asleep with none */
    if (t->a) { t->a = 0; if (++jobs_done == jobs) all_done_at = now_us; }
    static int taken;
    if (taken >= jobs) { sleep_for(t, -1); return; }
    taken++;
    t->a = 1;
    run_for(t, job_us);
}
static void forever(thr* t) { run_for(t, 1000); }

static int fails;
#define CHECK(x) do { if (!(x)) { printf("  FAILED line %d: %s\n", __LINE__, #x); fails++; } } while (0)

/* --- the tests ---------------------------------------------------------------------------------------- */
static thr *w0, *w1;
static void nap(thr* t) { if (t->a++ & 1) run_for(t, 200); else sleep_for(t, 5000); }

static long long back_at;
static void watch_back(void) { if (all_done_at && !back_at && w0->prio == 720) back_at = now_us; }
static void t_raise_and_sleep(void) { /* raised to 700, not above; back at 720 once its work is done */
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    jobs = 1; job_us = 700000;
    w0 = add("low", 720, compile);
    every = watch_back;
    go(NEW, 6000);
    CHECK(jobs_done == 1 && back_at - all_done_at < 350000);
    CHECK(all_done_at - 1000000 < 2200000);
    CHECK(w0->prio == 720 && w0->state == SLEEP);
    CHECK(w0->raises == 2);
}
static int top_seen;
static void watch_top(void) { if (w0->prio < 700) top_seen = 1; }
static void t_above_normal(void) { /* seven busy at 690: the first step is not enough */
    for (int i = 0; i < 7; i++) add("spin", 690, forever);
    jobs = 1; job_us = 700000;
    w0 = add("low", 720, compile);
    every = watch_top;
    go(NEW, 8000);
    CHECK(top_seen && jobs_done == 1 && w0->prio == 720);
}
static void t_normal_starved(void) { /* a normal thread behind seven at 690: above them for a turn, back to 700 */
    for (int i = 0; i < 7; i++) add("spin", 690, forever);
    jobs = 1; job_us = 400000;
    w0 = add("normal", 700, compile);
    go(NEW, 6000);
    CHECK(jobs_done == 1 && w0->prio == 700);
}
static void t_quiet(void) { /* cores free or shared: nothing is raised */
    for (int i = 0; i < 6; i++) add("busy", 700, forever);
    w0 = add("low", 720, nap); w1 = add("low busy", 740, forever);
    go(NEW, 5000);
    CHECK(w0->raises == 0 && w1->raises == 0 && w1->runtime > 4000000);
}
/* (ps4_guard_set_look) every look is handed on as it was read */
static int looked; static unsigned long long look_at, look_run;
static void on_look(const ps4_kstate_thread_t* t, int n, unsigned long long at) {
    looked++;
    CHECK(at > look_at);
    look_at = at;
    for (int i = 0; i < n; i++) if (t[i].tid == w0->tid) { CHECK(t[i].runtime_us >= look_run); look_run = t[i].runtime_us; }
}
static void t_look(void) {
    CHECK(ps4_guard_set_look(on_look) == -1); /* (no guard yet: kept for one that starts) */
    w0 = add("busy", 700, forever);
    go(NEW, 5000);
    CHECK(looked >= 18 && looked <= 21 && look_run > 4500000);
    CHECK(ps4_guard_set_look(NULL) == 0);
}
static void t_round_robin_not_starved(void) { /* 30 busy at 700 share: no raise */
    for (int i = 0; i < 30; i++) add("busy", 700, forever);
    go(NEW, 5000);
    for (int i = 0; i < 30; i++) CHECK(T[i].raises == 0 && T[i].runtime > 900000);
}
/* the app sets a raised thread's priority itself */
static int set_to, set_done, unsaid;
static void set_it(void) {
    if (!set_done && w0->prio == 700) { if (!unsaid) ps4_guard_own_priority(w0->tid, set_to); set_prio(w0, set_to); set_done = 1; }
}
static void own(int to) {
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    jobs = 1; job_us = 300000;
    w0 = add("low", 720, compile);
    set_to = to; every = set_it;
    go(NEW, 6000);
    CHECK(set_done && w0->prio == to && jobs_done == 1);
}
static void t_own_same(void) { own(700); }   /* to the very step: it stays there */
static void t_own_other(void) { own(690); }
static void t_own_lower(void) { own(740); }
static void t_own_unsaid(void) { /* a change nobody told: kept too (unless to the step itself) */
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    jobs = 1; job_us = 300000; w0 = add("low", 720, compile);
    set_to = 680; unsaid = 1; every = set_it;
    go(NEW, 5000);
    CHECK(w0->prio == 680);
}
/* a raised thread ends and its id goes to a new one at 700 */
static void reuse(void) {
    if (set_done == 0 && w0->prio == 700 && (!unsaid || w0->runtime > 500000)) {
        const int tid = w0->tid;
        w0->state = DEAD; w0->tid = 0;
        w1 = add("new", 700, forever);
        w1->tid = tid;
        if (!unsaid) ps4_guard_own_priority(tid, 700); /* (as Wine's threads do as they start) */
        set_done = 1;
    }
}
static void t_tid_reuse(void) {
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    w0 = add("low", 720, forever);
    every = reuse;
    go(NEW, 6000);
    CHECK(set_done && w1->prio == 700 && w1->raises == 0);
}
static void t_tid_reuse_unsaid(void) { unsaid = 1; t_tid_reuse(); }
/* a thread that told its priority has ended, and its id is a new one's that tells none (one Wine didn't start: WinePS4's
 * vk-commands): put back to its own after a raise, not to the ended one's */
static void t_tid_reuse_told(void) {
    for (int i = 0; i < 7; i++) add("spin", 690, forever);
    jobs = 1; job_us = 400000;
    w0 = add("new", 700, compile);
    ps4_guard_own_priority(w0->tid, 720);
    if (!unsaid) ps4_guard_thread_began(w0->tid); /* (the kit's ps4_thread_entry) */
    go(NEW, 6000);
    CHECK(jobs_done == 1 && w0->raises && w0->prio == (unsaid ? 720 : 700));
}
static void t_tid_reuse_hidden(void) { unsaid = 1; t_tid_reuse_told(); }
static void ends(void) { if (!set_done && w0->prio == 700) { w0->state = DEAD; set_done = 1; } }
static void t_ends(void) {
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    w0 = add("low", 720, forever); w1 = add("low2", 720, forever);
    every = ends;
    go(NEW, 6000);
    CHECK(set_done && w1->runtime > 1000000);
}
/* more thread ids over its life than the table holds */
static void churn(void) {
    if (w0->state == DEAD && now_us > 9000000) { w0->state = READY; w0->tid = next_tid++; }
    static long long last;
    if (now_us - last < 5000) return;
    last = now_us;
    static int at = -1;
    if (at < 0) { at = nt; for (int i = 0; i < 40; i++) add("short", 700, nap); return; }
    thr* t = &T[at + (now_us / 5000) % 40];
    t->tid = next_tid++; t->runtime = 0;
}
static void t_many(void) {
    for (int i = 0; i < 7; i++) add("spin", 690, forever);
    every = churn;
    jobs = 1; job_us = 100000;
    w0 = add("late", 720, compile);
    w0->state = DEAD; /* it starts after ~1600 other thread ids */
    go(NEW, 14000);
    CHECK(jobs_done == 1);
}
static void t_idle_busy(void) { /* one that never sleeps: it gets most of a core's share, in turns, and goes back */
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    w0 = add("idle", 740, forever);
    go(NEW, 20000);
    if (log_fd > 0) printf("raises %d runtime %llu\n", w0->raises, w0->runtime);
    CHECK(w0->raises >= 14 && w0->runtime > 10000000);
}
static int any_pid(int pid) { return pid > 0; }
static void t_other_process(void) { /* what run3 had: the desktop's guard and the game's thread */
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    w0 = add("low", 720, forever);
    for (int i = 0; i < 8; i++) T[i].pid = getpid() + 1;
    ps4_guard_watch(any_pid);
    go(OLD, 5000);
    CHECK(w0->runtime == 0 && w0->prio == 720);
}
static void t_refused(void) {
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    w0 = add("low", 720, forever);
    refuse_set = 1;
    go(NEW, 4000);
    CHECK(w0->prio == 720);
}
static void t_old_way(void) { /* the other apps' guard: 480 for a look, about every 1.5 s */
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    w0 = add("low", 720, forever);
    go(OLD, 20000);
    CHECK(w0->prio == 720 || w0->prio == 480);
    CHECK(w0->runtime > 2500000 && w0->runtime < 5000000);
}
static void gap(thr* t) { if (t->a++ & 1) run_for(t, 98000); else sleep_for(t, 2000); }
static void t_trickle(void) { /* a low thread that gets 2% of a core is starved too */
    for (int i = 0; i < 7; i++) add("spin", 690, i < 6 ? forever : gap);
    jobs = 1; job_us = 500000;
    w0 = add("low", 720, compile);
    go(NEW, 6000);
    CHECK(jobs_done == 1 && all_done_at - 1000000 < 3000000);
}

/* --- the model: how long a level's shaders take behind busy threads, what play pays ------------------- */
static int res[2]; /* pipe */
static long long frames[4096]; static int nframes;
static thr *G, *R, *H, *W[6];
static int wdone;
/* a frame: the game thread, the render thread, the RHI thread, each in 3 parts with 6 workers' jobs between; two
 * frames in flight, 33.3 ms apart at least (about 2 of the 7 cores: run3's 26-30%) */
static int part[3], waitw[3], qlen[3];
static const int work[3] = {3000, 3300, 2700};
static long long start_next;
static void worker(thr* t) {
    if (t->a) { t->a = 0; if (--wdone == 0) for (int i = 0; i < 3; i++) if (waitw[i]) { waitw[i] = 0; wake(i == 0 ? G : i == 1 ? R : H); } }
    if (t->b > 0) { t->b--; t->a = 1; run_for(t, job_w); } else sleep_for(t, -1);
}
static void stagef(thr* t) {
    const int s = (int)t->c;
    if (waitw[s]) { sleep_for(t, -1); return; }
    if (part[s] == 0) {
        if (s == 0) {
            if (qlen[1] >= 2) { sleep_for(t, 500); return; }
            if (now_us < start_next) { sleep_for(t, start_next - now_us); return; }
            start_next = (now_us > start_next + 33300 ? now_us : start_next) + 33300;
        } else if (!qlen[s]) { sleep_for(t, -1); return; }
    }
    if (part[s] < 6) {
        if (part[s] & 1) { /* a fork and join */
            if (wdone == 0 && s < 2) {
                part[s]++;
                wdone = 6;
                for (int i = 0; i < 6; i++) { W[i]->b++; wake(W[i]); }
                waitw[s] = 1;
                sleep_for(t, -1);
                return;
            }
        }
        part[s]++;
        run_for(t, work[s]);
        return;
    }
    part[s] = 0;
    if (s) qlen[s]--;
    if (s < 2) { qlen[s + 1]++; wake(s ? H : R); }
    else if (nframes < 4096) frames[nframes++] = now_us;
    run_for(t, STEP);
}
static void game(void) {
    G = add("game", 700, stagef); G->c = 0;
    R = add("render", 690, stagef); R->c = 1;
    H = add("rhi", 690, stagef); H->c = 2;
    for (int i = 0; i < 6; i++) W[i] = add("worker", 700, worker);
}
static int cmp(const void* a, const void* b) { long long x = *(const long long*)a, y = *(const long long*)b; return (x > y) - (x < y); }

typedef struct { const char* name; int guard, low, yields, ysleep, share; } policy;
static const policy pol[] = {
    {"v01.53 as it is (no raise)", NONE, 720, 0, 0},
    {"480 for 250 ms after 1000 (v01.53's, in the program)", OLD, 720, 0, 0},
    {"steps: 700 till it sleeps, 645 for 250 ms", NEW, 720, 0, 0},
    {"below normal = 700, no guard", NONE, 700, 0, 0},
    {"yields sleep 0.1 ms every 0.2, no guard", NONE, 720, 1, 2},
    {"yields sleep 1 ms every 0.2, no guard", NONE, 720, 10, 2},
    {"the steps, starved below 20% of a core", NEW, 720, 0, 0, 20},
};
static void wedge(const policy* p, int spinners, int prio, int yielding, int cap_s, int slice) {
    if (pipe(res)) exit(2);
    if (!fork()) {
        slice_us = slice;
        if (p->share) share = p->share;
        if (p->yields) yield_nap = p->yields;
        jobs = 101; job_us = 300000;
        for (int i = 0; i < spinners; i++) { thr* t = add("spin", prio, spin); t->b = yielding; t->c = yielding ? p->ysleep : 0; }
        for (int i = 0; i < 7; i++) add("compile", p->low, compile);
        go(p->guard, cap_s * 1000);
        double v = jobs_done >= jobs ? (all_done_at - 1000000) / 1e6 : -(double)jobs_done;
        if (write(res[1], &v, sizeof v)) {}
        _exit(0);
    }
    double v = 0;
    if (read(res[0], &v, sizeof v)) {}
    wait(NULL); close(res[0]); close(res[1]);
    if (v > 0) printf(" %8.1f s", v); else printf("  never(%d)", (int)-v);
}
static void play(const policy* p, int compiling, int w) {
    fflush(stdout);
    if (!fork()) {
        job_w = w;
        if (p->share) share = p->share;
        jobs = compiling ? 1000000 : 0; job_us = 300000;
        game();
        if (compiling) for (int i = 0; i < 7; i++) add("compile", p->low, compile);
        go(p->guard, 30000);
        for (int i = nframes - 1; i > 0; i--) frames[i] -= frames[i - 1];
        qsort(frames + 1, nframes - 1, 8, cmp);
        long long work_us = 0, game_us = 0;
        for (int i = 0; i < nt; i++) if (&T[i] != guard) *(strcmp(T[i].name, "compile") ? &game_us : &work_us) += (long long)T[i].runtime;
        printf("  %5.1f fps, frame median %5.1f, 99%% %5.1f, longest %5.1f ms; the game %.1f cores, compiling %.1f\n", nframes / 30.0,
               frames[nframes / 2] / 1e3, frames[nframes * 99 / 100] / 1e3, frames[nframes - 1] / 1e3, game_us / 30e6, work_us / 30e6);
        fflush(stdout);
        _exit(0);
    }
    wait(NULL);
}
static void model(void) {
    static const struct { const char* name; int n, prio, y; } sc[] = {
        {"7 at 700", 7, 700, 0}, {"9 at 700", 9, 700, 0}, {"16 at 700", 16, 700, 0}, {"7 at 690", 7, 690, 0}, {"9 yielding", 9, 700, 1}, {"6 at 700", 6, 700, 0} };
    printf("101 shaders of 300 ms (30.3 s of a core) on 7 threads behind N busy ones that wait for them:\n%-54s", "");
    for (unsigned i = 0; i < 6; i++) printf(" %10s", sc[i].name);
    printf("\n");
    for (unsigned j = 0; j < 7; j++) {
        printf("%-54s", pol[j].name);
        for (unsigned i = 0; i < 6; i++) { fflush(stdout); wedge(&pol[j], sc[i].n, sc[i].prio, sc[i].y, 300, 4000); }
        printf("\n");
    }
    printf("%-54s", "the steps with slices of 40 ms");
    for (unsigned i = 0; i < 6; i++) { fflush(stdout); wedge(&pol[2], sc[i].n, sc[i].prio, sc[i].y, 300, 40000); }
    static const int w[3] = {1000, 3000, 4300}; /* the workers' jobs: about 2.4, 4.6 and 6 cores of game */
    static const int rows[] = {0, 1, 2, 6, 3};
    for (int k = 0; k < 3; k++) {
        printf("\n\nplay, workers' jobs of %.1f ms, nothing compiled, then 7 threads compiling without a pause:\n", w[k] / 1e3);
        for (unsigned j = 0; j < 5; j++) { printf("%-54s", pol[rows[j]].name); if (j == 0 || j == 2) { play(&pol[rows[j]], 0, w[k]); printf("%-54s", " ... compiling"); } play(&pol[rows[j]], 1, w[k]); }
    }
}

/* the check: the app changes the priority between the guard's look at it and its set */
static void t_race_undo(void) { /* the app sets 690 in the middle of the undo */
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    jobs = 1; job_us = 300000; w0 = add("low", 720, compile);
    race_hit = 1; go(NEW, 6000);
    printf("  race undo: hit %d, prio now %d (the app said 690)\n", race_hit, w0->prio);
    CHECK(race_hit == 2 && w0->prio == 690);
}
static void t_race_raise(void) {
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    jobs = 1; job_us = 300000; w0 = add("low", 720, compile);
    race_hit = 11; go(NEW, 6000);
    printf("  race raise: hit %d, prio now %d (the app said 690)\n", race_hit, w0->prio);
    CHECK(race_hit == 12 && w0->prio == 690);
}
/* a thread at 640: work every 5 ms for 1 ms; the longest wait for a core */
static long long mix_due, mix_worst; static int mixn;
static void mixer(thr* t) {
    long long w = now_us - mix_due - 1000;
    if (mixn++ > 2 && t->a == 1 && w > mix_worst) mix_worst = w;
    if (t->a) { t->a = 0; mix_due = now_us + 4000; sleep_for(t, 4000); } else { t->a = 1; run_for(t, 1000); }
}
static void t_mixer(void) {
    for (int i = 0; i < 16; i++) add("spin", 700, forever);
    for (int i = 0; i < 9; i++) add("low", 720, forever);
    w0 = add("mixer", 640, mixer);
    go(NEW, 20000);
    printf("  a 640 thread: longest wait for a core %lld us over %d turns\n", mix_worst, mixn / 2);
    CHECK(mix_worst < 5000);
}
/* the same at 680 (the game's audio thread) behind many starved ones */
static void t_audio(void) {
    for (int i = 0; i < 16; i++) add("spin", 690, forever);
    for (int i = 0; i < 9; i++) add("low", 720, forever);
    w0 = add("audio", 680, mixer);
    go(NEW, 20000);
    printf("  a 680 thread with nine raised to 645: longest wait for a core %lld us over %d turns\n", mix_worst, mixn / 2);
}
/* Unreal's background worker: 710 for each task, 700 between, 400 times a second */
static int said = 700; static long long flip; static int wrong;
static void toggler(void) {
    if (w0->prio != said && w0->prio != 700 && w0->prio != 645) wrong++;
    if (now_us - flip < 2500) return;
    flip = now_us; said = said == 700 ? 710 : 700;
    ps4_guard_own_priority(w0->tid, said); set_prio(w0, said);
}
static void t_toggle(void) {
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    w0 = add("bg", 700, forever); every = toggler; go(NEW, 20000);
    printf("  toggling thread: %d raises, runtime %llu ms, wrong %d\n", w0->raises, w0->runtime / 1000, wrong);
    CHECK(!wrong && w0->runtime > 3000000);
}
/* short jobs of a low thread that the seven wait for, again and again */
static int rounds; static long long nap_us;
static void ch_low(thr* t) { if (t->a) { rounds++; t->a = 0; sleep_for(t, nap_us); } else { t->a = 1; run_for(t, 1000); } }
static void chain(long long nap, int least) {
    nap_us = nap;
    for (int i = 0; i < 7; i++) add("spin", 700, forever);
    w0 = add("low", 720, ch_low);
    go(NEW, 20000);
    printf("  1 ms jobs %lld ms apart behind 7 spinners: %d in 20 s, raises %d\n", nap / 1000, rounds, w0->raises);
    CHECK(rounds > least);
}
static void t_chain(void) { chain(3000, 1000); }
static void t_rare(void) { chain(400000, 15); }
/* a thread of the kit's that set 660 itself after ntdll said 700, behind seven at 650 */
static void t_direct(void) {
    for (int i = 0; i < 7; i++) add("spin", 650, forever);
    w0 = add("drv", 660, forever);
    ps4_guard_own_priority(w0->tid, 700); go(NEW, 3000);
    printf("  set 660 past ntdll, said 700: prio %d, sets %d\n", w0->prio, w0->raises);
}
/* the avalanche: normal threads run 2 ms, sleep 6; now and then one takes the lock (a futex queue's: pause only) that
 * a low thread takes too, 50 us at a time; how long until seven stand in it */
static thr* held; static int stuck_max; static unsigned rnd = 12345; static long long stuck_at;
static unsigned rn(void) { rnd = rnd * 1103515245u + 12345u; return rnd >> 16; }
static void lk_low(thr* t) { if (t->a) { held = NULL; t->a = 0; run_for(t, 1000); } else if (!held) { held = t; t->a = 1; run_for(t, 100); } else run_for(t, 100); }
static void lk_norm(thr* t) {
    if (t->b) { if (held) { run_for(t, 100); return; } t->b = 0; }     /* it spins in the lock */
    if (rn() % 4 == 0) { t->b = 1; run_for(t, 100); return; }
    if (t->a ^= 1) run_for(t, 3000); else sleep_for(t, 2000 + rn() % 3000);
}
static void lk_watch(void) { int n = 0; for (int i = 0; i < nt; i++) n += T[i].next == lk_norm && T[i].b && held; if (n > stuck_max) stuck_max = n; if (n >= 7 && !stuck_at) stuck_at = now_us; }
static void lk(int kind) {
    for (int i = 0; i < 14; i++) add("normal", 700, lk_norm);
    for (int i = 0; i < 7; i++) add("low", 720, lk_low);
    every = lk_watch; go(kind, 60000);
    long long done_all = 0; for (int i = 0; i < 7; i++) done_all += T[14 + i].runtime;
    printf("  one pause-only lock, guard %d: most in it at once %d of 14, seven after %.2f s; the low threads ran %.1f s of 60\n",
           kind, stuck_max, stuck_at ? (stuck_at - 1000000) / 1e6 : -1.0, done_all / 1e6);
}
static void t_lock_none(void) { lk(NONE); }
static void t_lock_new(void) { lk(NEW); }

static void race_hook(thr* t) {
    static int n;
    if (t != w0) return;
    if (race_hit == 11 && t->prio == 720) { race_hit = 12; ps4_guard_own_priority(t->tid, 690); set_prio(t, 690); }
    /* the undo: the job done, at 700; the second lookup there is g_set's own, after what the app said was read */
    if (race_hit == 1 && jobs_done == 1 && t->prio == 700 && ++n == 2) { race_hit = 2; ps4_guard_own_priority(t->tid, 690); set_prio(t, 690); }
}

/* Wine's Sleep: a yield first, then the rest of the time asleep (0: as now), or asleep at once (1) */
static int at_once; static long long nap_len;
static void poll(thr* t) {
    if (t->a == 2) { t->a = 0; if (now_us < t->b) { sleep_for(t, t->b - now_us); return; } }
    if (t->a == 0) { t->a = 1; run_for(t, STEP); return; }
    t->b = now_us + nap_len;
    if (at_once) { t->a = 0; run_for(t, STEP); sleep_for(t, nap_len); return; }
    t->a = 2; run_for(t, STEP); yield(t);
}
static void polls(int once, long long nap, int busy, int n) {
    if (fork()) { wait(NULL); return; }
    at_once = once; nap_len = nap;
    for (int i = 0; i < busy; i++) add("busy", 700, forever);
    for (int i = 0; i < n; i++) add("poll", 700, poll);
    w0 = add("low", 720, forever);
    go(NONE, 10000);
    printf("  %d busy + %d polling with Sleep(%lld us), %s: the low thread ran %.2f s of 10\n", busy, n, nap, once ? "asleep at once" : "yield first", w0->runtime / 1e6);
    fflush(stdout); _exit(0);
}
static void t_yield(void) { for (int o = 0; o < 2; o++) { polls(o, 1000, 6, 2); polls(o, 1000, 6, 4); polls(o, 1000, 5, 8); polls(o, 1000, 0, 30); polls(o, 50, 0, 14); } }

int main(int argc, char** argv) {
    static const struct { const char* name; void (*f)(void); } tests[] = {
        {"a low thread raised to 700 until it sleeps", t_raise_and_sleep}, {"behind threads above normal", t_above_normal},
        {"a normal thread behind threads above normal", t_normal_starved}, {"nothing starved, nothing raised", t_quiet},
        {"round robin's shares are not starvation", t_round_robin_not_starved},
        {"raised, then given 700 by the app", t_own_same}, {"raised, then given 690", t_own_other},
        {"raised, then given 740", t_own_lower}, {"raised, then set to 680", t_own_unsaid},
        {"a raised thread's id reused", t_tid_reuse}, {"the same, by a thread nobody told of", t_tid_reuse_unsaid},
        {"a raised thread ends", t_ends}, {"an ended thread's word isn't its id's next one's", t_tid_reuse_told}, {"X without the kit's word", t_tid_reuse_hidden},
        {"1600 thread ids in one life", t_many}, {"a low thread that never sleeps", t_idle_busy},
        {"another process's threads are out of reach", t_other_process}, {"the kernel refuses the raise", t_refused},
        {"the one-step guard of the other apps", t_old_way}, {"X race undo", t_race_undo}, {"X race raise", t_race_raise}, {"X 640 thread", t_mixer}, {"X 680 thread", t_audio}, {"X toggling", t_toggle}, {"X chain", t_chain}, {"X rare", t_rare}, {"X direct", t_direct}, {"X sleep", t_yield}, {"X lock, no guard", t_lock_none}, {"X lock, guard", t_lock_new}, {"2% of a core is starved too", t_trickle}, {"a look is handed on", t_look},
    };
    if (argc > 1 && !strcmp(argv[1], "model")) { model(); return 0; }
    if (argc > 1) log_fd = 1;
    int bad = 0;
    for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        if (argc > 1 && atoi(argv[1]) != (int)i) continue;
        fflush(stdout);
        if (!fork()) { tests[i].f(); fflush(stdout); _exit(fails ? 1 : 0); }
        int st = 0;
        wait(&st);
        printf("%s %u %s\n", st ? "FAIL" : "ok  ", i, tests[i].name);
        bad |= st;
    }
    return bad ? 1 : 0;
}
