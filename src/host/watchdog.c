/*
 * watchdog.c - hang diagnosis: with PUNISHER_WATCHDOG=N, after N seconds the main thread prints
 * its native stack (lifted functions sub_XXXXXXXX) for 3 samples 1 s apart, then exits.
 * Identical samples = a stuck wait; different samples in the same area = a loop.
 * Always on: on SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGABRT it prints the signal, the address (also as a guest VA),
 * the guest registers, the last lifted function entered and the native stack, then exits with 70.
 */
#include <execinfo.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "recomp_types.h"

static pthread_t g_main;
static volatile int g_sample;

static void on_sample(int sig) {
    (void)sig;
    void *frames[64];
    int n = backtrace(frames, 64);
    char head[160];
    int len = snprintf(head, sizeof head, "\n[watchdog] sample %d: esp=0x%08X eax=0x%08X ecx=0x%08X\n",
                       g_sample, g_esp, g_eax, g_ecx);
    if (write(2, head, (size_t)len) < 0) {}
    backtrace_symbols_fd(frames, n, 2);
}

static void *watch(void *arg) {
    unsigned secs = (unsigned)(uintptr_t)arg;
    sleep(secs);
    for (g_sample = 1; g_sample <= 3; g_sample++) {
        pthread_kill(g_main, SIGUSR1);
        sleep(1);
    }
    fprintf(stderr, "[watchdog] end after %u s\n", secs + 3);
    _exit(75);
}

static void on_crash(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    char head[320];
    uintptr_t a = (uintptr_t)si->si_addr, base = (uintptr_t)g_mem_base;
    int len = snprintf(head, sizeof head,
        "\n[crash] signal %d at address %p (guest VA 0x%08lX)\n[crash] lifted function 0x%08X, esp=0x%08X eax=0x%08X ebx=0x%08X ecx=0x%08X edx=0x%08X esi=0x%08X edi=0x%08X\n",
        sig, si->si_addr, (unsigned long)(a - base), g_cur_func, g_esp, g_eax, g_ebx, g_ecx, g_edx, g_esi, g_edi);
    if (write(2, head, (size_t)len) < 0) {}
    /* last indirect calls (vtables): most recent first */
    for (int i = 1; i <= 12 && (uint32_t)i <= g_icall_trace_idx; i++) {
        uint32_t k = (g_icall_trace_idx - (uint32_t)i) & (ICALL_TRACE_SIZE - 1);
        len = snprintf(head, sizeof head, "[crash] icall -%d: 0x%08X from 0x%08X\n", i, g_icall_trace[k], g_icall_from[k]);
        if (write(2, head, (size_t)len) < 0) {}
    }
    void *frames[64];
    int n = backtrace(frames, 64);
    backtrace_symbols_fd(frames, n, 2);
    _exit(70);
}

void punisher_watchdog_start(void) {
    struct sigaction sa = { 0 };
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    static char altstack[1 << 16];
    stack_t ss = { .ss_sp = altstack, .ss_size = sizeof altstack };
    sigaltstack(&ss, NULL);
    int sigs[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT };
    for (unsigned i = 0; i < sizeof sigs / sizeof *sigs; i++) sigaction(sigs[i], &sa, NULL);
    const char *v = getenv("PUNISHER_WATCHDOG");
    if (!v || atoi(v) <= 0) return;
    g_main = pthread_self();
    signal(SIGUSR1, on_sample);
    pthread_t t;
    pthread_create(&t, NULL, watch, (void *)(uintptr_t)atoi(v));
    pthread_detach(t);
}
