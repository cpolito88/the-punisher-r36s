/*
 * main.c - desktop (Linux) host of the recompiled The Punisher.
 * Usage: punisher <pun.exe> [game arguments]: the retail v1.00 exe (prepared in memory, retail_exe.c) or its
 * analysis copy.
 * Maps the exe into guest memory (win32hle), binds the imports to the shims (missing ones to a stub that
 * names itself when called) and starts the game through the native CRT startup.
 */
#include <stdio.h>
#include <string.h>
#include "win32hle.h"
#include "host.h"
#include "crt_native.h"
#include "d3d8_internal.h"
#include "shims.h"

void punisher_watchdog_start(void);   /* watchdog.c */
extern const char *punisher_main_exe; /* retail_exe.c */

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <pun.exe> [arguments]\n", argv[0]); return 64; }
    punisher_main_exe = argv[1];
    punisher_watchdog_start();           /* PUNISHER_WATCHDOG=N: stack after N seconds */
    recomp_host_init();
    d3d8_register();                     /* Direct3DCreate8: before the boot, which binds the imports */
    punisher_shims_register();           /* DirectInput 8, ACM, missing user32 and Bink */
    punisher_input_init();               /* keyboard and mouse from SDL; PUNISHER_INPUT for simulated keys */
    if (recomp_host_boot_permissive(argv[1]) != 0) { fprintf(stderr, "boot failed\n"); return 66; }
    char cmdline[1024] = "";
    for (int i = 2; i < argc; i++) {
        if (i > 2) strncat(cmdline, " ", sizeof cmdline - strlen(cmdline) - 1);
        strncat(cmdline, argv[i], sizeof cmdline - strlen(cmdline) - 1);
    }
    return (int)crt_start(cmdline);
}
