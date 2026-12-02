/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "plat.h"
#include <stdlib.h>

#ifdef _WIN32

void plat_mutex_init(plat_mutex_t *m)
{
	InitializeSRWLock(m);
}
void plat_mutex_destroy(plat_mutex_t *m)
{
	(void)m;
}
void plat_mutex_lock(plat_mutex_t *m)
{
	AcquireSRWLockExclusive(m);
}
bool plat_mutex_trylock(plat_mutex_t *m)
{
	return TryAcquireSRWLockExclusive(m) != 0;
}
void plat_mutex_unlock(plat_mutex_t *m)
{
	ReleaseSRWLockExclusive(m);
}

void plat_cond_init(plat_cond_t *c)
{
	InitializeConditionVariable(c);
}
void plat_cond_destroy(plat_cond_t *c)
{
	(void)c;
}
bool plat_cond_wait_ms(plat_cond_t *c, plat_mutex_t *m, uint32_t timeout_ms)
{
	return SleepConditionVariableSRW(c, m, timeout_ms, 0) != 0;
}
void plat_cond_broadcast(plat_cond_t *c)
{
	WakeAllConditionVariable(c);
}

struct thread_start {
	plat_thread_fn fn;
	void *arg;
};

static DWORD WINAPI thread_trampoline(LPVOID p)
{
	struct thread_start s = *(struct thread_start *)p;
	free(p);
	s.fn(s.arg);
	return 0;
}

bool plat_thread_create(plat_thread_t *t, plat_thread_fn fn, void *arg)
{
	struct thread_start *s = malloc(sizeof(*s));
	if (!s)
		return false;
	s->fn = fn;
	s->arg = arg;
	*t = CreateThread(NULL, 0, thread_trampoline, s, 0, NULL);
	if (!*t) {
		free(s);
		return false;
	}
	return true;
}
void plat_thread_join(plat_thread_t t)
{
	WaitForSingleObject(t, INFINITE);
	CloseHandle(t);
}
void plat_thread_detach(plat_thread_t t)
{
	CloseHandle(t);
}

uint64_t plat_now_ns(void)
{
	static LARGE_INTEGER freq;
	LARGE_INTEGER now;
	if (!freq.QuadPart)
		QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&now);
	return (uint64_t)((double)now.QuadPart * 1e9 / (double)freq.QuadPart);
}
void plat_sleep_ms(uint32_t ms)
{
	Sleep(ms);
}

#else /* pthreads */

#include <errno.h>
#include <time.h>

void plat_mutex_init(plat_mutex_t *m)
{
	pthread_mutex_init(m, NULL);
}
void plat_mutex_destroy(plat_mutex_t *m)
{
	pthread_mutex_destroy(m);
}
void plat_mutex_lock(plat_mutex_t *m)
{
	pthread_mutex_lock(m);
}
bool plat_mutex_trylock(plat_mutex_t *m)
{
	return pthread_mutex_trylock(m) == 0;
}
void plat_mutex_unlock(plat_mutex_t *m)
{
	pthread_mutex_unlock(m);
}

void plat_cond_init(plat_cond_t *c)
{
	pthread_condattr_t a;
	pthread_condattr_init(&a);
	pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
	pthread_cond_init(c, &a);
	pthread_condattr_destroy(&a);
}
void plat_cond_destroy(plat_cond_t *c)
{
	pthread_cond_destroy(c);
}
bool plat_cond_wait_ms(plat_cond_t *c, plat_mutex_t *m, uint32_t timeout_ms)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_sec += timeout_ms / 1000;
	ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	return pthread_cond_timedwait(c, m, &ts) != ETIMEDOUT;
}
void plat_cond_broadcast(plat_cond_t *c)
{
	pthread_cond_broadcast(c);
}

bool plat_thread_create(plat_thread_t *t, plat_thread_fn fn, void *arg)
{
	return pthread_create(t, NULL, fn, arg) == 0;
}
void plat_thread_join(plat_thread_t t)
{
	pthread_join(t, NULL);
}
void plat_thread_detach(plat_thread_t t)
{
	pthread_detach(t);
}

uint64_t plat_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
void plat_sleep_ms(uint32_t ms)
{
	struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

#endif

/* ---------------- files, randomness, secrets, browser ---------------- */
#include <string.h>
#ifdef _WIN32
#include <bcrypt.h>
#include <wincrypt.h>
#include <shellapi.h>

static wchar_t *utf8_to_wide(const char *s)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
	if (n <= 0)
		return NULL;
	wchar_t *w = malloc((size_t)n * sizeof(wchar_t));
	if (w)
		MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
	return w;
}

FILE *plat_fopen(const char *path_utf8, const char *mode)
{
	wchar_t *wp = utf8_to_wide(path_utf8), *wm = utf8_to_wide(mode);
	FILE *f = (wp && wm) ? _wfopen(wp, wm) : NULL;
	free(wp);
	free(wm);
	return f;
}

bool plat_random(void *buf, size_t n)
{
	return BCryptGenRandom(NULL, buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

static unsigned char *dpapi(bool protect, const unsigned char *in, size_t n, size_t *out_n)
{
	DATA_BLOB a = {(DWORD)n, (BYTE *)in}, b = {0, NULL};
	BOOL ok = protect ? CryptProtectData(&a, L"SONORA", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &b)
			  : CryptUnprotectData(&a, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &b);
	if (!ok)
		return NULL;
	unsigned char *r = malloc(b.cbData + 1);
	if (r) {
		memcpy(r, b.pbData, b.cbData);
		r[b.cbData] = 0;
		*out_n = b.cbData;
	}
	LocalFree(b.pbData);
	return r;
}
unsigned char *plat_protect(const unsigned char *in, size_t n, size_t *out_n)
{
	return dpapi(true, in, n, out_n);
}
unsigned char *plat_unprotect(const unsigned char *in, size_t n, size_t *out_n)
{
	return dpapi(false, in, n, out_n);
}

bool plat_open_url(const char *url_utf8)
{
	wchar_t *w = utf8_to_wide(url_utf8);
	if (!w)
		return false;
	INT_PTR r = (INT_PTR)ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL);
	free(w);
	return r > 32;
}

#else
#include <fcntl.h>
#include <unistd.h>

FILE *plat_fopen(const char *path_utf8, const char *mode)
{
	return fopen(path_utf8, mode);
}
bool plat_random(void *buf, size_t n)
{
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd < 0)
		return false;
	ssize_t r = read(fd, buf, n);
	close(fd);
	return r == (ssize_t)n;
}
static unsigned char *copy_blob(const unsigned char *in, size_t n, size_t *out_n)
{
	unsigned char *r = malloc(n + 1);
	if (!r)
		return NULL;
	memcpy(r, in, n);
	r[n] = 0;
	*out_n = n;
	return r;
}
unsigned char *plat_protect(const unsigned char *in, size_t n, size_t *out_n)
{
	return copy_blob(in, n, out_n);
}
unsigned char *plat_unprotect(const unsigned char *in, size_t n, size_t *out_n)
{
	return copy_blob(in, n, out_n);
}
bool plat_open_url(const char *url_utf8)
{
	(void)url_utf8;
	return true;
}
#endif
