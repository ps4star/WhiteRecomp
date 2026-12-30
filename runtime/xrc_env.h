/* xrc_env.h - the environment, cached: every read of an environment variable in the runtime and the overrides is
 * xrc_getenv (never getenv), every write xrc_setenv / xrc_unsetenv (never setenv / putenv / SetEnvironmentVariable).
 *
 * xrc_env.c takes a snapshot of the process environment at start-up (xrc_env_init, first thing in main): a table of
 * variables, each with its value. A call site that names its variable with a string literal -- nearly all of them --
 * gets a static slot of its own: its first call binds the slot to the variable's entry in the table (found by name,
 * once), and every later call is two loads, the slot and the entry's value: no hashing, no string compare, no lock.
 * A name that is not a literal (a buffer, a parameter: __builtin_constant_p tells) is looked up by name each time
 * (xrc_getenv_str), so a buffer reused for other names can never return a stale value.
 * xrc_setenv / xrc_unsetenv write the process environment too (SDL, the Vulkan loader and child processes read it)
 * and update the table's entry, so the bound slots see the new value at once. A variable not set has an entry too
 * (value 0), made at its first lookup, so it can be set later. Values are never freed (a pointer a caller got stays
 * valid). */
#ifndef XRC_ENV_H
#define XRC_ENV_H

typedef struct XrcEnvVar {
	const char *name;
	const char *value; /* (atomic: 0 when not set) */
} XrcEnvVar;

void xrc_env_running(void); /* (the game starts: XRC_* set from here on stay in the table) */
void xrc_env_init(void);                         /* the snapshot (again safe to call: once) */
XrcEnvVar *xrc_env_var(const char *name);        /* the table's entry for name (made, value 0, if new) */
const char *xrc_getenv_str(const char *name);    /* by name, each time (a name that is not a literal) */
int xrc_setenv(const char *name, const char *value, int overwrite);
int xrc_unsetenv(const char *name);
/* bumped whenever xrc_setenv / xrc_unsetenv changes a value (2026-11-30: the in-game menu, xrc_menu.c, changes options
 * while the game runs). A reader that keeps what it made of a variable (a flag, a number) checks it again when this
 * moved: `static unsigned g; if (v < 0 || XRC_ENV_CHANGED(g)) v = ...` (the first call reads anyway). The renderer
 * takes its changes between frames instead (vk_d3d9.c vk_env_poll: one frame never half one way, half the other) */
extern unsigned xrc_env_gen;
#define XRC_ENV_CHANGED(g) __extension__({ unsigned xrc_eg_ = __atomic_load_n(&xrc_env_gen, __ATOMIC_ACQUIRE); int xrc_ec_ = (g) != xrc_eg_; (g) = xrc_eg_; xrc_ec_; })

/* a call site's slot: bound once to (the literal it names, the table's entry). The literal's address is checked on every
 * call (one compare): should the compiler fold a name through an inlined helper into a "literal", one slot could be
 * reached with different names -- any but the bound one then looks up by name */
typedef struct XrcEnvSlot { const char *key; XrcEnvVar *v; } XrcEnvSlot;
const char *xrc_env_bind_(XrcEnvSlot **slot, const char *name); /* (the first call: binds, returns the value) */
#define xrc_getenv(n) __extension__({                                                                        \
	static XrcEnvSlot *xrc_env_slot_;                                                                         \
	const char *xrc_env_n_ = (n);                                                                             \
	char *xrc_env_r_; /* (char *, as getenv's) */                                                           \
	if (__builtin_constant_p(n)) {                                                                            \
		XrcEnvSlot *xrc_env_b_ = __atomic_load_n(&xrc_env_slot_, __ATOMIC_ACQUIRE);                           \
		xrc_env_r_ = (char *)(xrc_env_b_ && xrc_env_b_->key == xrc_env_n_ ? __atomic_load_n(&xrc_env_b_->v->value, __ATOMIC_ACQUIRE) \
		                                                                  : xrc_env_bind_(&xrc_env_slot_, xrc_env_n_)); \
	} else                                                                                                    \
		xrc_env_r_ = (char *)xrc_getenv_str(xrc_env_n_);                                                      \
	xrc_env_r_;                                                                                               \
})
/* a flag variable: set, not empty and not "0" (XRC_NO_AUDIO=0 is sound on -- the in-game menu writes 0 / 1) */
#define xrc_env_on(n) __extension__({ const char *xrc_eo_ = xrc_getenv(n); xrc_eo_ && *xrc_eo_ && *xrc_eo_ != '0'; })

#endif
