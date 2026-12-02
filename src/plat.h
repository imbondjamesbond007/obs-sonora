/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Minimal threading/time shim: Win32 on Windows, pthreads elsewhere (tests). */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef SRWLOCK plat_mutex_t;
typedef CONDITION_VARIABLE plat_cond_t;
typedef HANDLE plat_thread_t;
#define PLAT_MUTEX_STATIC_INIT SRWLOCK_INIT
#else
#include <pthread.h>
typedef pthread_mutex_t plat_mutex_t;
typedef pthread_cond_t plat_cond_t;
typedef pthread_t plat_thread_t;
#define PLAT_MUTEX_STATIC_INIT PTHREAD_MUTEX_INITIALIZER
#endif

typedef void *(*plat_thread_fn)(void *arg);

void plat_mutex_init(plat_mutex_t *m);
void plat_mutex_destroy(plat_mutex_t *m);
void plat_mutex_lock(plat_mutex_t *m);
bool plat_mutex_trylock(plat_mutex_t *m);
void plat_mutex_unlock(plat_mutex_t *m);

void plat_cond_init(plat_cond_t *c);
void plat_cond_destroy(plat_cond_t *c);
/* Waits up to timeout_ms; caller holds m. Returns false on timeout (spurious wakeups possible). */
bool plat_cond_wait_ms(plat_cond_t *c, plat_mutex_t *m, uint32_t timeout_ms);
void plat_cond_broadcast(plat_cond_t *c);

bool plat_thread_create(plat_thread_t *t, plat_thread_fn fn, void *arg);
void plat_thread_join(plat_thread_t t);
void plat_thread_detach(plat_thread_t t);

uint64_t plat_now_ns(void);
void plat_sleep_ms(uint32_t ms);

#include <stddef.h>
#include <stdio.h>
/* fopen with a UTF-8 path (Windows paths may contain non-ASCII user names). */
FILE *plat_fopen(const char *path_utf8, const char *mode);
/* Cryptographically random bytes. */
bool plat_random(void *buf, size_t n);
/* Encrypt/decrypt a secret for the current Windows user (DPAPI). Elsewhere: plain copy (tests only).
   Returns a malloc'd buffer the caller frees, or NULL. */
unsigned char *plat_protect(const unsigned char *in, size_t n, size_t *out_n);
unsigned char *plat_unprotect(const unsigned char *in, size_t n, size_t *out_n);
/* Open a URL in the user's default browser. */
bool plat_open_url(const char *url_utf8);
