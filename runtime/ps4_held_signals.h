// Between ps4_stdio.cpp and ps4_runtime.cpp: signals kept while a thread is in the heap or in stdio
// (ps4_hold_signal, ps4_kit.h). Each looks at the word as it is left for good.
#pragma once
#include <stdint.h>

extern __attribute__((tls_model("initial-exec"))) __thread volatile uint64_t ps4rt_held_signals;
void ps4rt_send_held_signals();
