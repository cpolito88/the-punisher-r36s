/* crt_native.h - native CRT of pun.exe: override registry and startup (see docs/CRT.md). */
#pragma once
#include <stddef.h>
#include <stdint.h>

const char *crt_name(uint32_t va);      /* name of the CRT function at that address, or NULL */
size_t      crt_implemented(void);      /* how many entries of config/crt_native.txt have an implementation */
size_t      crt_total(void);

/* Internal services of the native CRT. */
void        crt_set_errno(int e);
void        crt_stdio_init(void);
void        crt_stdio_flush_all(void);
void        crt_run_atexit(void);

/* Native startup in place of WinMainCRTStartup: the game's C++ initializers, WinMain, exit. */
uint32_t    crt_start(const char *cmdline);
