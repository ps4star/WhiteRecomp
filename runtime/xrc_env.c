/* xrc_env.c - the environment snapshot and its table (xrc_env.h says how it is used). The only file that calls the C
 * library's getenv / setenv / putenv. */
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include "xrc_env.h"

#ifndef _WIN32
extern char **environ;
#endif

/* the table: entries in fixed blocks (an entry never moves: slots point at it), searched by name under the lock */
#define EBLK 256
typedef struct EBlock { XrcEnvVar v[EBLK]; struct EBlock *next; } EBlock;
static EBlock first;
static EBlock *last = &first;
static unsigned n_last; /* (entries used in `last`) */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int inited;

static char *dup_n(const char *s, size_t n) {
	char *d = (char *)malloc(n + 1);
	if (d) { memcpy(d, s, n); d[n] = 0; }
	return d;
}
/* (under the lock) */
static XrcEnvVar *find(const char *name, size_t n) {
	EBlock *b;
	unsigned k, m;
	for (b = &first; b; b = b->next) {
		m = b == last ? n_last : EBLK;
		for (k = 0; k < m; k++) {
			const char *e = b->v[k].name;
#ifdef _WIN32
			if (!_strnicmp(e, name, n) && !e[n]) return &b->v[k]; /* (Windows: names are case-insensitive) */
#else
			if (!strncmp(e, name, n) && !e[n]) return &b->v[k];
#endif
		}
	}
	return 0;
}
static XrcEnvVar *add(const char *name, size_t n, const char *value) {
	XrcEnvVar *v;
	if (n_last == EBLK) {
		EBlock *b = (EBlock *)calloc(1, sizeof *b);
		if (!b) return 0;
		last->next = b;
		last = b;
		n_last = 0;
	}
	v = &last->v[n_last];
	v->name = dup_n(name, n);
	if (!v->name) return 0;
	__atomic_store_n(&v->value, value, __ATOMIC_RELEASE);
	n_last++;
	return v;
}
static void snapshot(void) {
#ifdef _WIN32
	char **ep = _environ;
#else
	char **ep = environ;
#endif
	for (; ep && *ep; ep++) {
		const char *eq = strchr(*ep, '=');
		if (!eq || eq == *ep) continue; /* (Windows' "=C:=C:\..." drive entries) */
		if (!find(*ep, (size_t)(eq - *ep))) add(*ep, (size_t)(eq - *ep), dup_n(eq + 1, strlen(eq + 1)));
	}
}
static void init_locked(void) {
	if (inited) return;
	snapshot();
	inited = 1;
}
void xrc_env_init(void) {
	pthread_mutex_lock(&lock);
	init_locked();
	pthread_mutex_unlock(&lock);
}

XrcEnvVar *xrc_env_var(const char *name) {
	XrcEnvVar *v;
	size_t n;
	if (!name) return 0;
	n = strlen(name);
	pthread_mutex_lock(&lock);
	init_locked();
	v = find(name, n);
	if (!v) v = add(name, n, 0); /* (not set: an entry all the same, for a later set) */
	pthread_mutex_unlock(&lock);
	return v;
}
const char *xrc_getenv_str(const char *name) {
	XrcEnvVar *v;
	const char *r = 0;
	if (!name) return 0;
	pthread_mutex_lock(&lock);
	init_locked();
	v = find(name, strlen(name));
	if (v) r = __atomic_load_n(&v->value, __ATOMIC_ACQUIRE);
	pthread_mutex_unlock(&lock);
	return r;
}

/* the process environment (what the libraries and child processes see). Once the game runs (xrc_env_running) its own settings, XRC_*,
 * go into the table alone: nothing else reads them, and setenv moves the C library's list while a driver's thread may be in
 * getenv (Mesa's are; glibc before 2.41 then reads freed memory) -- the in-game menu sets them. 2026-12-24 */
static int running;
void xrc_env_running(void) { __atomic_store_n(&running, 1, __ATOMIC_RELEASE); }
static int os_set(const char *name, const char *value) {
	if (__atomic_load_n(&running, __ATOMIC_ACQUIRE) && !strncmp(name, "XRC_", 4)) return 0;
#ifdef _WIN32
	int r = _putenv_s(name, value ? value : ""); /* (the C runtime's copy: "" removes it) */
	SetEnvironmentVariableA(name, value); /* (the process's own: the loader and child processes read that) */
	return r;
#else
	return value ? setenv(name, value, 1) : unsetenv(name);
#endif
}
unsigned xrc_env_gen; /* (xrc_env.h) */
int xrc_setenv(const char *name, const char *value, int overwrite) {
	XrcEnvVar *v;
	int r;
	if (!name || !*name || strchr(name, '=')) return -1;
	pthread_mutex_lock(&lock);
	init_locked();
	v = find(name, strlen(name));
	if (v && !overwrite && __atomic_load_n(&v->value, __ATOMIC_ACQUIRE)) { pthread_mutex_unlock(&lock); return 0; }
	r = os_set(name, value);
	if (!v) v = add(name, strlen(name), 0);
	{
		const char *old = v ? __atomic_load_n(&v->value, __ATOMIC_ACQUIRE) : 0;
		int same = (!old && !value) || (old && value && !strcmp(old, value));
		if (v) __atomic_store_n(&v->value, value ? (const char *)dup_n(value, strlen(value)) : 0, __ATOMIC_RELEASE); /* (the old value is kept: a caller may hold it) */
		if (!same) __atomic_add_fetch(&xrc_env_gen, 1u, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&lock);
	return r;
}
int xrc_unsetenv(const char *name) { return xrc_setenv(name, 0, 1); }

/* a call site's first call (xrc_env.h): its slot is set once; another name reaching the same slot is looked up */
const char *xrc_env_bind_(XrcEnvSlot **slot, const char *name) {
	XrcEnvSlot *b = __atomic_load_n(slot, __ATOMIC_ACQUIRE), *nb, *exp = 0;
	XrcEnvVar *v;
	if (b) return b->key == name ? __atomic_load_n(&b->v->value, __ATOMIC_ACQUIRE) : xrc_getenv_str(name);
	if (!(v = xrc_env_var(name))) return 0;
	if ((nb = (XrcEnvSlot *)malloc(sizeof *nb))) {
		nb->key = name; nb->v = v;
		if (!__atomic_compare_exchange_n(slot, &exp, nb, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) free(nb); /* (another thread bound it) */
	}
	return __atomic_load_n(&v->value, __ATOMIC_ACQUIRE);
}
