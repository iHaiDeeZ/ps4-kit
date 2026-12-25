/* ps4-kit: ps4_hold_signal (runtime/ps4_stdio.cpp, the file itself): threads that print and allocate are parked, or
 * ended, by a signal at any moment, as Windows' SuspendThread and TerminateThread do in WinePS4; the thread that
 * stopped them then prints and allocates itself. Without ps4_hold_signal it soon waits for good for a lock a
 * stopped thread holds. The heap here is a lock and a depth, as ps4_runtime.cpp's HeapDepth keeps it.
 *
 * A thread ended as it leaves unwinds its stack (pthread_exit) through the lock's own destructor, which must let it.
 *
 *   clang++ -std=c++20 -O2 -I ../../runtime -o hold_test hold_test.cpp ../../runtime/ps4_stdio.cpp -lpthread &&
 *       ./hold_test && ./hold_test old   (old: stands still; clang, as for the PS4: a program of g++'s ends at
 *       once when a thread is ended at any place in a C++ function without a call) */
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ps4_held_signals.h"
#include "ps4_kit.h"

extern "C" {
size_t __wrap_fwrite(const void*, size_t, size_t, FILE*);
int __real_vfprintf(FILE* f, const char* fmt, va_list ap) { return vfprintf(f, fmt, ap); }
int __real_vprintf(const char* fmt, va_list ap) { return vprintf(fmt, ap); }
int __real_fputs(const char* s, FILE* f) { return fputs(s, f); }
int __real_puts(const char* s) { return puts(s); }
int __real_fputc(int c, FILE* f) { return fputc(c, f); }
int __real_putc(int c, FILE* f) { return putc(c, f); }
int __real_putchar(int c) { return putchar(c); }
size_t __real_fwrite(const void* p, size_t size, size_t n, FILE* f) { return fwrite_unlocked(p, size, n, f); }
int __real_fflush(FILE* f) { return fflush(f); }
void __real_perror(const char* s) { perror(s); }
}
static __thread volatile int heapDepth;
extern "C" int ps4_heap_depth(void) { return heapDepth; }
static pthread_mutex_t heapLock = PTHREAD_MUTEX_INITIALIZER;
static int cells[64];
static void heap() {
    heapDepth++;
    pthread_mutex_lock(&heapLock);
    for (int& cell : cells) cell++;
    pthread_mutex_unlock(&heapLock);
    if (--heapDepth == 0 && ps4rt_held_signals) ps4rt_send_held_signals();
}

static FILE* out;
static bool holdSignals = true;
static volatile int parked, ended;
static volatile long held;
static const char* part;

static void onPark(int sig) {
    if (holdSignals && ps4_hold_signal(sig)) { held++; return; }
    sigset_t wait;
    sigfillset(&wait);
    sigdelset(&wait, SIGUSR2);
    sigdelset(&wait, SIGALRM);
    parked = 1;
    sigsuspend(&wait);
    parked = 0;
}
static void onEnd(int sig) {
    if (holdSignals && ps4_hold_signal(sig)) { held++; return; }
    ended = 1;
    pthread_exit(nullptr); // (as Wine: it unwinds the stack, through the function the signal was sent from)
}
static void onResume(int) {}
static void tooLong(int) {
    static const char text[] = ": FAILED: stands still behind a stopped thread\n";
    (void)!write(1, part, strlen(part));
    (void)!write(1, text, sizeof(text) - 1);
    _exit(1);
}
static void work() {
    static const char line[] = "a line of the log\n";
    heap();
    __wrap_fwrite(line, 1, sizeof(line) - 1, out);
}
static void* worker(void*) {
    sigset_t resume; // (only while parked: one that came before would be lost)
    sigemptyset(&resume);
    sigaddset(&resume, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &resume, nullptr);
    for (;;) work();
}

int main(int argc, char** argv) {
    pthread_t thread;
    holdSignals = argc < 2;
    setvbuf(stdout, nullptr, _IONBF, 0);
    out = fopen("/dev/null", "w");
    signal(SIGALRM, tooLong);
    signal(SIGUSR1, onPark);
    signal(SIGUSR2, onResume);
    signal(SIGQUIT, onEnd);

    part = "suspended";
    pthread_create(&thread, nullptr, worker, nullptr);
    for (int i = 0; i < 20000; i++) {
        alarm(5);
        pthread_kill(thread, SIGUSR1);
        while (!parked) ;
        work(); // the collector, with the world stopped
        pthread_kill(thread, SIGUSR2);
        while (parked) ;
    }
    printf("suspended 20000 times: the others go on (%ld times it was inside, and stopped as it left)\n", held);

    part = "ended";
    held = 0;
    for (int i = 0; i < 5000; i++) {
        alarm(5);
        ended = 0;
        pthread_create(&thread, nullptr, worker, nullptr);
        pthread_detach(thread);
        usleep(rand() % 100);
        pthread_kill(thread, SIGQUIT);
        while (!ended) ;
        work();
    }
    printf("5000 threads ended: the others go on (%ld were inside, and ended as they left)\n", held);
    return 0;
}
