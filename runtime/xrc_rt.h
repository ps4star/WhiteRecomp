/* xrc_rt.h - the portable runtime of the ff xrc translations (any 64-bit or 32-bit host, no x86 needed).
 *
 * Guest memory is one flat 4 GB block (xrc_mem); a guest address is an offset into it. The exe image is mapped at its
 * own addresses, so the translated code's absolute addresses (globals, vtables, string literals) are valid as is.
 * Calls between translated functions go through xrc_dispatch (guest address -> xf_ function, xrc_fns table from
 * `ff xrc --all --table`). Imports are fake guest addresses (XRC_IMP_BASE + 16 * i) that dispatch to host
 * implementations by name (the HLE registry in xrc_rt.c); an import without one stops the run with its name. */
#ifndef XRC_RT_H
#define XRC_RT_H
/* -DXRC_EXPERIMENTAL (the launcher's Experimental Optimizations): less-tested optimizations that may break things are
 * on -- code tests xrc_experimental (a constant: the off side compiles away) */
#ifdef XRC_EXPERIMENTAL
#define xrc_experimental 1
#else
#define xrc_experimental 0
#endif
#include "xrc_tool_env.h"
#include <stdint.h>
#include <stdio.h>
#define XRC_RUNTIME /* (xrc.h: the runtime names the guest thread state through an XCtx explicitly) */
#include "xrc.h"
#include "xrc_posix.h" /* (POSIX threads where macOS differs: thread names, monotonic waits) */

typedef struct XrcFn { u32 addr; XFn fn; } XrcFn;
typedef struct XrcOverride { u32 addr; const char *why; } XrcOverride;
extern const XrcFn xrc_fns[];
extern const XrcDfn *xrc_dfn_tab; /* (XRC_DIC gens: each xrc_fns entry's direct entry; NULL: the gen has none) */
extern const unsigned xrc_nfns;
extern const XrcOverride xrc_overrides[];
/* from the exe, written by ff xrc --table: for loading the player's own copy (retail: .text encrypted, entry in a stub) */
typedef struct XrcRange { u32 addr, len; } XrcRange;
extern const unsigned xrc_entry;
extern const XrcRange xrc_hash_ranges[];
extern const unsigned xrc_nhash_ranges;
extern const unsigned long long xrc_data_hash;
extern const unsigned xrc_noverrides;

/* guest layout */
#define XRC_IMAGE_BASE 0x00400000u
#define XRC_STACK_SIZE 0x00400000u /* 4 MB main-thread stack */
#define XRC_TEB 0x7ffde000u
#define XRC_PEB 0x7ffdf000u
#define XRC_TLS_BLOCK 0x7ff00000u   /* static TLS block of the main thread */
/* The main stack, the guest heap (HeapAlloc / LocalAlloc / the CRT's malloc on top of them: its small blocks) and
 * VirtualAlloc with the heap's big blocks (the game's ~1 GB: mostly big blocks):
 *   4 GB (default; as a large-address-aware process): stack 0x30000000, heap [0x40000000, 0x7f000000), VirtualAlloc
 *     [0x80000000, 0xffe00000) upward;
 *   2 GB (XRC_GUEST_2GB=1, the launcher's Game Memory: what the original exe -- not large-address-aware -- gets: guest
 *     memory is only the low 2 GB): stack 0x02c00000 (below it the image), then one region [0x03000000, 0x7f000000)
 *     the heap fills upward and VirtualAlloc downward (xrc_va_down), each as far as the other leaves. */
extern u32 xrc_stack_lo, xrc_heap_lo, xrc_heap_hi, xrc_va_lo, xrc_va_hi;
extern int xrc_guest_2gb, xrc_va_down;
/* the launcher's Game Options read at start from the .cfg (2026-11-30; before, build flags): the frame limit of an
 * XRC_FRAME_LIMIT build (60; XRC_FPS=30: 30; a -DXRC_FRAME_LIMIT=30 build: 30 always). (Every cutscene skipped,
 * xrc_skip_movies: a developer's test switch -- -DXRC_SKIP_MOVIES, or XRC_SKIP_MOVIES=1 in a tools build.) (Audio Off: XRC_NO_AUDIO=1; Gamepad Scanning Once: XRC_PAD_ONCE=1) */
float xrc_mouse_sens(void); /* XRC_MOUSE_SENS: 0.2 .. 4 (xrc_rt.c) */
int xrc_mouse_scale(int d, float *acc);
/* controller vibration (hle_dinput.c): a pulse, the low and high motors 0..1 for ms (XRC_VIBRATION=0: none) */
void xrc_vibrate(float lo, float hi, unsigned ms);
void xrc_movie_mark(int on); /* (hle_d3d9.c: a movie plays (1: a frame of it asked for; 0: closed) -- its letterbox at non-16:9) */
void xrc_gui_menu_mark(void); /* (hle_d3d9.c: the main menu is open this frame -- GUI Scale leaves it alone) */
void xrc_gui_menu_screen(int n); /* (hle_d3d9.c: the main menu's screen: -1 the top one, else the sub-screen's index in the top list) */
void xrc_gui_field_mark(void); /* (hle_d3d9.c: the field's gameplay runs this frame -- GUI Scale's field part only then) */
void xrc_gui_battle_mark(void); /* (hle_d3d9.c: the battle HUD's per-frame update 00c09f80 ran this frame) */
void xrc_pj_note(u32 ret, u32 out); /* (hle_d3d9.c: a 3D point projected to the UI by 006b84e0, called from ret: its x, y at out) */
void xrc_pj_clamp(u32 pos); /* (hle_d3d9.c: the target box's position, from 00c19f30 -- at an ultrawide its 16:9 clamp widened, marked) */
int xrc_frame_limit(void);
int xrc_skip_movies(void);
#define XRC_STACK_LO xrc_stack_lo
#define XRC_HEAP_LO xrc_heap_lo
#define XRC_HEAP_HI xrc_heap_hi
#define XRC_VA_LO xrc_va_lo
#define XRC_VA_HI xrc_va_hi
#define XRC_GUEST_SIZE (xrc_guest_2gb ? 0x80000000ull : 0x100000000ull)
void xrc_heap_init(void); /* (the allocators' start: after the layout is chosen) */
/* freed guest memory back to the host (xrc_rt.c): 1 when the range then reads as zeros */
#define XRC_HOST_DECOMMIT 0
#define XRC_HOST_DISCARD 1
int xrc_host_release(u32 a, u32 n, int how);
void xrc_host_commit(u32 a, u32 n);
int xrc_mem_find_proj(float asp, u32 *out, int max); /* (tools builds only: XRC_LIVE_DUMP) */
int xrc_mem_used(u32 a, u32 n); /* (hle_kernel32.c) */
int xrc_mem_find_pairs(const u32 *pairs, int n, u32 *out, int max); /* (hle_kernel32.c: the live resolution change's scan) */
#define XRC_PROCESS_HEAP 0x00a00000u /* heap handles are just values (one allocator serves all heaps) */
#define XRC_IMP_BASE 0xfff00000u    /* fake import addresses */
#define XRC_RET_MAGIC 0xfeedf00du   /* the return address the runtime pushes when it calls guest code (translated calls push the original's) */

/* an HLE import: runs with the guest registers in c; [c->esp] is the return address, args above it. It sets eax
 * (and edx / st0) and pops: xrc_stdcall_ret(c, nargs) for WINAPI functions, xrc_cdecl_ret(c) for cdecl. */
typedef void (*XrcHle)(XCtx *c);
typedef struct XrcImport { const char *dll, *name; XrcHle fn; } XrcImport;

/* the stack arguments and returns of an HLE import, inline (several in every HLE call -- SetVertexShaderConstantF: six
 * xrc_arg -- were calls into xrc_rt.c) */
static inline u32 xrc_arg(XCtx *c, int i) { return M32(c->esp + 4u + 4u * (u32)i); } /* i-th stack argument (0-based) */
static inline void xrc_stdcall_ret(XCtx *c, int nargs) { c->eip = M32(c->esp); c->esp += 4u + 4u * (u32)nargs; }
static inline void xrc_cdecl_ret(XCtx *c) { c->eip = M32(c->esp); c->esp += 4u; }
u32 xrc_import_addr(const char *dll, const char *name); /* GetProcAddress (dll may be 0: any) */
extern const char *xrc_cur_import; /* name of the HLE import running now ("Interface::Method" for COM) */
extern XrcHle xrc_cur_body;        /* its HLE function (0: none), for a reference forwarder to run */
extern unsigned xrc_cur_slot;      /* its import slot */
unsigned xrc_nimports(void); /* the next import slot's index */
/* ends the game now (ExitProcess, the window's close): the exit handlers run (a background movie conversion is stopped,
 * the tools' dumps written), then -- Windows -- the process ends without unloading its DLLs, which can hang there */
__attribute__((noreturn)) void xrc_exit_now(int code);
void xrc_log_flush(void); /* the log file's new lines to the terminal too (xrc_rt.c log_file_start; the crash handlers call it) */
/* the capture profiler (xrc_prof.c; XRC_PROF=1, F12): its start, the renderer's per-frame data, the F12 key, the exit */
extern int xrc_prof_on;
void xrc_prof_start(void);
void xrc_prof_finish(void);
int xrc_prof_key(int scancode, int down, int repeat);
void xrc_prof_frame_info(unsigned long long frame, unsigned long long t_end, double interval, double cpu, double draw, double submit,
                         double present, double fwait, double limit, double gil, double flush, double alloc);
void xrc_prof_gpu(unsigned long long frame, double ms);
#ifndef _WIN32
/* a shared library: the path in the environment variable env if set (and only that), else the first of names that
 * loads -- on macOS each also from the game's own folder, Homebrew's (/opt/homebrew/lib) and /usr/local/lib, which are
 * not on the default search path; *found (if not 0): the name or path that loaded */
void *xrc_dlopen_any(const char *env, const char *const *names, int flags, const char **found);
/* SDL2: XRC_SDL_LIB, else the system's (Linux libSDL2-2.0.so.0, macOS libSDL2-2.0.0.dylib or SDL2.framework) */
void *xrc_dlopen_sdl2(int flags);
#else
/* SDL2 (Windows: linked in -- libSDL2.a, sdl_static.c: the window, keyboard, mouse and controllers); flags unused */
void *xrc_dlopen_sdl2(int flags);
#endif
/* a symbol of a library loaded by xrc_dlopen_sdl2 / xrc_dlopen_any: dlsym, GetProcAddress on Windows */
void *xrc_dlsym(void *lib, const char *name);
/* a message the player has to see, waited for (no game window needed): Windows a message box, macOS an alert, Linux SDL's;
 * headless runs (XRC_VK_HEADLESS, XRC_NO_GPU) and Android only the log line */
void xrc_error_box(const char *title, const char *text);
/* the window's close button: the game gets its WM_CLOSE; if it has not ended in XRC_CLOSE_WAIT_MS (3000), it is ended */
void xrc_close_requested(void);
/* the picture the game draws (its back buffer: xrc_view_w x xrc_view_h, 0 before the first Present) is shown scaled
 * to fit the window, aspect kept, centred, or stretched to fill it (XRC_STRETCH=1; vk_d3d9.c be_present); the input side maps the window's coordinates back
 * to the game's with xrc_view_map: window client (cw x ch) -> the picture's offset (*x0, *y0) and size (*w x *h);
 * 0 when there is no scaling (no picture yet, or the window is the picture's size) */
extern int xrc_view_w, xrc_view_h;
extern void *xrc_view_window; /* (Windows: the HWND of the SDL window the picture is shown in -- vblank.c) */
int xrc_view_map(int cw, int ch, int *x0, int *y0, int *w, int *h);
void xrc_view_rect(int cw, int ch, int vw, int vh, int *x0, int *y0, int *w, int *h); /* (XRC_STRETCH=1: the whole window) */
int xrc_view_stretch(void);
/* the game is ending: nothing more is heard (every host output and, Windows, the real XAudio2 engine stopped) */
void xrc_audio_silence(void);
u32 xrc_import_slot(const char *dll, const char *name); /* a slot even without an HLE function (COM vtables) */
int xrc_ieq(const char *a, const char *b);             /* ASCII case-insensitive equality */
extern int xrc_argc;                                    /* the game's command-line arguments (host side) */
extern char **xrc_argv;
/* per-DLL HLE tables (src/runtime/hle_<dll>.c) */
extern const XrcImport xrc_hle_kernel32[];
extern const unsigned xrc_hle_kernel32_n;
extern const XrcImport xrc_hle_kernel32_io[]; /* kernel objects, files (hle_kernel32_io.c) */
extern const unsigned xrc_hle_kernel32_io_n;
extern const XrcImport xrc_hle_system[]; /* WINMM ADVAPI32 SHELL32 IMM32 VERSION ole32 OLEAUT32 (hle_system.c) */
extern const unsigned xrc_hle_system_n;
extern const XrcImport xrc_hle_user32[]; /* USER32 GDI32: windows, messages, display (hle_user32.c) */
extern const unsigned xrc_hle_user32_n;
extern const XrcImport xrc_hle_d3d9[]; /* Direct3D 9, headless (hle_d3d9.c) */
extern const unsigned xrc_hle_d3d9_n;
extern const XrcImport xrc_hle_dinput[]; /* DirectInput 8, idle devices (hle_dinput.c) */
extern const unsigned xrc_hle_dinput_n;
extern const XrcImport xrc_hle_xaudio2[]; /* XAudio2 2.7, silent (hle_xaudio2.c) */
extern const unsigned xrc_hle_xaudio2_n;
extern const XrcImport xrc_hle_bink[]; /* bink2w32: movies from the MP4s tools/bink2mp4 makes (hle_bink.c) */
extern const unsigned xrc_hle_bink_n;
extern XRC_THREAD char xrc_last_open_path[1024]; /* the host path CreateFileA opened last (hle_bink.c: which movie) */
extern XRC_THREAD long long xrc_last_open_seek; /* the position the last SetFilePointer(Ex) on that file set (hle_bink.c: which stream of a movie) */
u32 xrc_xaudio2_create(const char *clsid, u32 out); /* CoCreateInstance of its classes ("{...}" strings) */
extern const XrcImport xrc_hle_com[]; /* COM objects: DxDiag ... (hle_com.c) */
extern const unsigned xrc_hle_com_n;
u32 xrc_com_create(u32 clsid, u32 iid, u32 out); /* CoCreateInstance: 0 = created into *out */
u32 xrc_com_class_object(u32 clsid, u32 out);     /* CoGetClassObject: 0 = an IClassFactory into *out */
u32 xrc_bstr_from(const char *s);                /* a new BSTR of an ASCII string */
/* calls guest code from the HLE (window procedures, enumeration callbacks): pushes args (args[0] last, so it is the
 * first argument), runs fn and returns its eax; esp is restored either way (stdcall or cdecl callee). The callee keeps
 * ebx/esi/edi/ebp; eax/ecx/edx are the HLE's to set afterwards. */
u32 xrc_call_guest(XCtx *c, u32 fn, int nargs, const u32 *args);
/* the same for a function the original calls directly (an override's guest callee): its translation f
 * (xrc_translation_of, looked up once) called as a translated direct call does -- without xrc_dispatch's search by
 * address and call-stack record; fn: its address (for the return check's report) */
u32 xrc_call_fn(XCtx *c, XFn f, u32 fn, int nargs, const u32 *args);
u32 xrc_alloc(u32 size, u32 align); /* runtime-internal bump allocation (never freed) */
/* the guest heap (hle_kernel32.c): HeapAlloc & co. and anything the HLE allocates for the guest */
u32 xrc_heap_alloc(u32 n, int zero);
void xrc_write_image32(u32 a, u32 v); /* (a dword of the image's read-only data: xrc_rt.c) */
int xrc_heap_free(u32 p);
u32 xrc_heap_realloc(u32 p, u32 n, int zero);
u32 xrc_heap_size(u32 p);
void xrc_fatal(XCtx *c, const char *fmt, ...);
void xrc_print_stack(void); /* the guest call stack, on stderr */
void xrc_print_thread_stack(u32 tid); /* another thread's */

/* guest threads (xrc_thread.c): one runs at a time under the GIL; see there */
void xrc_gil_acquire(void);
/* the same for a background thread back from a short host call made without the GIL (a ReadFile's read): it queues at
 * the front, behind the main thread only -- at the back, each read could wait a slice (4 ms) per thread ahead of it */
void xrc_gil_acquire_front(void);
void xrc_gil_prio_me(void); /* (the calling thread: always queued as xrc_gil_acquire_front is) */
void xrc_gil_audio_poll(void); /* (the main thread in long runtime work: the GIL to the waiting sound thread for its pass, then back) */
extern unsigned long long xrc_gil_audio_handoffs;
void xrc_gil_mark_main(void); /* the calling thread is the main one (GIL priority) */
void xrc_gil_release(void);
int xrc_gil_held(void);         /* this thread holds the GIL */
void xrc_thread_adopt(XCtx *c); /* the calling host thread becomes a guest thread (GIL held) */
#define xrc_import_ctx (xrc_tls()->import_ctx) /* reference targets: the context of this thread's running import */
void xrc_yield(void);
void xrc_preempt(void);                                        /* from xrc_dispatch: hand over now and then */
extern volatile int xrc_gil_waiters;
/* blocking waits: 1 ready, 0 timed out (ms 0xffffffff: forever). A wait with keys is woken by xrc_wake of one of them
 * (or xrc_state_changed); one without keys only by xrc_state_changed. */
int xrc_block_wait(int (*ready)(void *), void *arg, u32 ms);
int xrc_block_wait_keys(const uintptr_t *keys, int nkeys, int (*ready)(void *), void *arg, u32 ms);
void xrc_wake(uintptr_t key);  /* the object key changed (a lock released, an event set ...) */
void xrc_state_changed(void); /* something changed: every waiter rechecks */
void xrc_sleep(u32 ms);
int xrc_thread_create(u32 start, u32 param, u32 stack, u32 *tid);
int xrc_thread_create_s(u32 start, u32 param, u32 stack, u32 *tid, int suspended); /* (suspended: CREATE_SUSPENDED) */
int xrc_thread_resume(int i); /* ResumeThread of thread index i: the previous suspend count */
void xrc_thread_exit(u32 code);
u32 xrc_thread_id(void);
u32 xrc_thread_id_of(int i);
int xrc_thread_index(void);
void xrc_ev(char k, u32 a); /* XRC_SYNC_TRACE (xrc_thread.c) */
int xrc_thread_by_id(u32 tid);
#ifndef XRC_NO_TOOLS
void xrc_wait_note(const char *what, u32 h);            /* XRC_WATCH: the wait about to block (tools builds) */
int xrc_wait_describe(u32 tid, char *buf, size_t n);  /* that thread's current wait (0: not blocked) */
#define XRC_WAIT_NOTE(what, h) xrc_wait_note(what, h)
#else
#define XRC_WAIT_NOTE(what, h) ((void)0)
#endif
/* the main thread's wall time by what it is doing (tools builds: the frame report's "frame time" line, hle_d3d9.c).
 * Every stretch of the main thread's time is in exactly one state; xrc_ts_push enters one (returns the one it was in),
 * xrc_ts_pop goes back to it -- nested waits (the GIL taken again inside a GPU wait) count as the inner one. Other
 * threads: no-ops. */
enum { XS_WORK, XS_GIL, XS_GUEST, XS_LIMIT, XS_SLEEP, XS_GPU, XS_RENDER, XS_PRESENT, XS_N }; /* (XS_LIMIT: the frame limiter's wait, ovr_game.c) */
#ifndef XRC_NO_TOOLS
int xrc_ts_push(int s);
void xrc_ts_pop(int prev);
void xrc_ts_read(unsigned long long *us); /* XS_N totals in us (up to now) */
int xrc_ts_cur(void);
extern unsigned long long xrc_main_spin_us; /* of XS_GIL: the main thread spinning (on a CPU) for the GIL */
#else
#define xrc_ts_push(s) (-1)
#define xrc_ts_pop(p) ((void)(p))
#define xrc_ts_cur() (-1)
#endif
int xrc_thread_done(int i, u32 *code);
unsigned long long xrc_gil_off_us(void); /* the calling thread's total time without the GIL (us) */
void xrc_prof_frame(void);
/* host input for the DirectInput HLE (hle_dinput.c): SDL scancodes, mouse deltas, SDL mouse buttons (1..) */
void xrc_input_key(int scancode, int down);
void xrc_input_mouse(int dx, int dy, int dz);
void xrc_input_button(int b, int down);
void xrc_input_release_all(void);
int xrc_input_dik_down(int dik); /* a key of the window's keyboard held (DIK code) */
/* the window's mouse as the game's window messages and cursor (hle_user32.c) */
void xrc_user32_mouse_move(int dx, int dy, int cx, int cy);
void xrc_user32_mouse_button(int b, int down);
void xrc_user32_mouse_wheel(int dz);
void xrc_user32_mouse_release_all(void);
int xrc_user32_mouse_look(void); /* the game's camera reading the cursor: the window takes the pointer */
int xrc_user32_cursor_hidden(void); /* the game hid the cursor (ShowCursor): the window hides the system pointer */ /* XRC_PROFILE (Windows): a Present's time (xrc_rt.c) */
unsigned long long xrc_now_us(void); /* the monotonic clock (xrc_thread.c) */
/* the game's on-screen note (ovr_game.c Boosters): up to XRC_OSD_LINES lines shown for ms milliseconds at the top left
 * (drawn at present: vk_d3d9.c draw_osd). A line starting with '+' is drawn green, '-' gray (the mark not shown).
 * Any thread; a new note replaces the last. xrc_osd_read: the lines up now (0 when none) */
#define XRC_OSD_LINES 8
void xrc_osd_show(const char *const *lines, int n, int ms);
int xrc_osd_read(char out[XRC_OSD_LINES][32]);
/* the last note whether still up or not (0: none yet), and a number that changes with each note (the Android touch
 * Boosters menu shows the states from it -- vk_d3d9.c tov_paint) */
int xrc_osd_last(char out[XRC_OSD_LINES][32]);
unsigned xrc_osd_gen(void);
/* Boosters (XRC_BOOST=1): F1..F4 pressed, bits 0..3, F8 bit 4 -- the window's key events set them (vk_d3d9.c; the game never
 * sees those keys then), ovr_game.c takes them once a frame */
extern unsigned xrc_boost_press;
extern unsigned xrc_osd_hot; /* (xrc_menu.c: a Booster hotkey was pressed -- its change shown 3 s, xrc_osd_show) */
extern int xrc_boost_speed; /* (the Boosters' game speed, hundredths: 100..800 in steps of 25 -- the F1 menu's slider sets it, the
                             * game's booster code reads it once a frame; atomic) */
int xrc_boost_on(void);
extern volatile unsigned long long xrc_main_asleep_us; /* since when the main thread is asleep in a wait (0: not): xrc_thread.c */
#ifndef _WIN32
void xrc_crash_thread_init(void); /* this thread's own signal stack (room for the crash report after a stack overflow): xrc_rt.c */
void xrc_crash_thread_done(void); /* ... freed, at the thread's end */
#endif
void xrc_stack_unbind(void); /* this thread's guest context is going away: no stack walk of it (xrc_rt.c) */
#include <pthread.h>
int xrc_thread_big(pthread_t *t, void *(*fn)(void *), void *arg); /* a runtime thread with a 16 MB stack (macOS: 512 KB by default): xrc_thread.c */
void xrc_host_fp_mode(void); /* this host thread's SSE mode for guest code: XRC_DENORMALS=0 flushes them (xrc_thread.c) */
void xrc_import_report(FILE *f, unsigned long long nframes); /* XRC_IMPORT_TIME: per-import time since the last call */
void xrc_thread_report(FILE *f, unsigned long long nframes); /* per-thread CPU / GIL ms per frame since the last call */
extern u32 xrc_tls_lo, xrc_tls_hi, xrc_tls_zfill; /* the static TLS template (the exe's TLS directory) */
void xrc_ctx_init(XCtx *c, u32 esp); /* a fresh guest thread context (stack top, start control state) */

/* hand-written replacements of guest functions (src/runtime/ovr_*.c): run in place of the function at addr (an
 * override the translator could not do, or a library routine better done natively) */
typedef struct XrcManual { u32 addr; XFn fn; const char *name; } XrcManual;
/* bink2w32.dll translated (xrc_bink_dll.c; XRC_MOVIES=bink) */
extern u32 xrc_bink_base;                  /* its image base once loaded, else 0 */
int xrc_bink_wanted(void);
int xrc_bink_add(void);                     /* before the dispatch table: loads it, its imports and functions */
void xrc_bink_bind(void);                   /* after the exe: the exe's imports from it to its exports */
void xrc_bink_attach(XCtx *c);              /* its DllMain(PROCESS_ATTACH) */
u32 xrc_bink_export(const char *name);      /* an export's address, 0 if none */
int xrc_bink_prefer(void);                 /* the DLL loaded and Bink2 the first choice (else MP4 first) */
int xrc_movie_shader_bink(void);           /* the movie shader is set for Bink2's full-range frames (else the MP4s' limited ones) */
u32 xrc_bink_target(const char *name);    /* the DLL's side of one of the exe's Bink imports (hle_bink.c forwards), or 0 */
extern u32 xrc_heap_hole_lo, xrc_heap_hole_hi; /* guest memory the heap and VirtualAlloc skip (a DLL image) */
void xrc_add_fns(const XrcFn *f, unsigned n);  /* more translated functions for the dispatcher (before it is built) */
void xrc_add_manual(const XrcManual *t, unsigned n);
int xrc_host_path(const char *guest, char *out, size_t n); /* the host path of a guest path (hle_kernel32_io.c) */
long long xrc_host_size(const char *hp); /* a host file's size, -1 if none (hle_kernel32_io.c) */
int xrc_host_ci(const char *path, char *out, size_t n); /* a host file, its name matched case-insensitively in its folder: 1 = found */
int xrc_host_dir_each(const char *dir, const char *prefix, const char *suffix, void (*fn)(void *, const char *), void *ud); /* (case-insensitive) */
u32 xrc_import_add(const char *dll, const char *name, XrcHle fn); /* a new import slot running fn */
extern const XrcManual xrc_manual_match[]; /* ff xrcmatch (build/xrc_gen/match_table.c) */
extern const unsigned xrc_manual_match_n;
u32 xrc_import_named(const char *name); /* an import's slot by its name only */
u32 xrc_import_named_n(const char *name, int nbytes); /* ... or _name@nbytes */
extern const XrcManual xrc_manual_crt_math[];
extern const XrcManual xrc_manual_crt_sort[];
extern const XrcManual xrc_manual_game[];
extern const XrcManual xrc_manual_simd[]; /* ovr_simd.c: the fast overrides */
extern const unsigned xrc_manual_simd_n;
extern const unsigned xrc_manual_game_n;
extern const unsigned xrc_manual_crt_sort_n;
extern int xrc_write_watch; /* (Windows) guest memory is MEM_WRITE_WATCH */
u32 xrc_stack_at(XCtx *c, int k); /* the k-th dispatched function of the thread's guest call stack, innermost 0 */
unsigned long long xrc_qpc(void); /* the guest's QueryPerformanceCounter (100 ns; XRC_TIME_SCALE applies) */
XFn xrc_translation_of(u32 addr); /* the translation of a guest function (also one a manual override replaces) */
extern const unsigned xrc_manual_crt_math_n;

#include "xrc_quiet.h" /* (-DXRC_NO_TOOLS: nothing printed) */
#endif
