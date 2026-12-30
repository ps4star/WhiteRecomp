/* xrc.h - runtime of the x86 static recompiler (ff xrc, tools/ff). Generated C includes only this.
 *
 * A translated function `void xf_<addr>(XCtx *c)` keeps the x86 registers in locals (r_eax..r_edi, r_esp), the
 * flags as separate values computed only where read, the x87 stack as doubles at statically known depths, and
 * reaches guest memory through M8/M16/M32/... (guest address -> host pointer: XM + address).
 *
 * Two builds of the same C:
 *   XRC_INGAME  (VC++ 2008, 32-bit, linked into the retail exe by ff link --effect): guest addresses are host
 *               addresses (XM = 0). `sub_<addr>` is a naked entry thunk that saves the real registers into an XCtx
 *               and calls xf_<addr>; calls out of a translated function run the original (native) code with the
 *               real registers and esp loaded (XCALL). The guest stack of a translated function is a copy of its
 *               incoming frame placed below its own C frame (XRC_PROLOGUE), so native callees never overwrite
 *               the C frames. This build exists to verify the translation in the running game (live-check).
 *   portable    (any C compiler, 32/64-bit, any CPU): XM is the base of a 4 GB guest memory block; calls dispatch
 *               to other translated functions or to the high-level platform layer by guest address (xrc_dispatch).
 */
#ifndef XRC_H
#define XRC_H

typedef unsigned char u8;
typedef signed char s8;
typedef unsigned short u16;
typedef short s16;
typedef unsigned int u32;
typedef int s32;
#ifdef _MSC_VER
typedef unsigned __int64 u64;
typedef __int64 s64;
#define XRC_INLINE static __inline
#else
typedef unsigned long long u64;
typedef long long s64;
#define XRC_INLINE static inline
#endif

/* XRC_VEC: an x86 host with SSE2 (the portable GCC builds): the packed SSE ops are the host's own instructions (xv_*
 * below), bit-identical to the lane-wise C they replace; other hosts (or -DXRC_NO_VEC, to compare) get that lane-wise C */
#if defined(__GNUC__) && defined(__SSE2__) && !defined(XRC_INGAME) && !defined(XRC_CHECK) && !defined(XRC_NO_VEC)
#include <emmintrin.h>
#define XRC_VEC 1
#endif
/* XRC_GVEC: Clang on ARM64 (Android, Apple, Linux): the same packed ops as Clang's generic vectors (NEON), each again
 * bit-identical to the lane-wise C below (2026-12-08; before, ARM ran four scalar ops through memory for each -- -O1
 * does no SLP vectorizing). cvttps2dq, sqrtps and rsqrtps stay lane-wise. -DXRC_NO_VEC: the lane-wise C. */
/* (2026-12-20: also WebAssembly with its 128-bit SIMD, -msimd128 -- the browser build ran every packed float op lane by
 * lane; the generic vectors are wasm's f32x4 / i32x4 ops. XRC_GVEC_NEON: the integer ops' NEON forms, ARM64's alone --
 * wasm keeps those lane-wise) */
#if !defined(XRC_VEC) && defined(__clang__) && (defined(__aarch64__) || defined(__wasm_simd128__)) && !defined(XRC_INGAME) && !defined(XRC_CHECK) && !defined(XRC_NO_VEC)
#define XRC_GVEC 1
#if defined(__aarch64__)
#define XRC_GVEC_NEON 1
#endif
typedef float xg_f4 __attribute__((vector_size(16)));
typedef unsigned int xg_u4 __attribute__((vector_size(16)));
typedef int xg_s4 __attribute__((vector_size(16)));
#endif
/* an SSE register; generated code reads/writes lanes (X[n].f[0], X[n].u[2], ...) */
typedef union X128 {
#ifdef XRC_VEC
	__m128 v;
	__m128i vi;
#endif
	float f[4];
	u32 u[4];
	s32 s[4];
	double d[2];
	u64 q[2];
	u16 w[8];
	s16 sw[8];
	u8 b[16];
#ifdef XRC_GVEC
	xg_f4 gf; /* (last: an initializer's braces still fill f) */
	xg_u4 gu;
	xg_s4 gs;
#endif
} X128;

typedef struct XCtx {
	u32 eax, ecx, edx, ebx, esp, ebp, esi, edi; /* 0..28 */
	u32 eip;                                    /* 32: where the function returns (popped by its ret) */
	u32 pad;
	double st0;                                 /* 40: x87 st(0) of a float result (out) */
	double fa[2];                               /* 48: x87 st(0), st(1) passed to a callee (portable XCALLX) */
	X128 x[8];                                  /* 64: xmm0..xmm7 */
	/* 192: the guest thread's control state (portable): the x87 control word, MXCSR, EFLAGS' non-arithmetic bits.
	 * Kept here, not in thread-local storage, as the translated code reads them often (x87 function entry, rep
	 * movs / stos) and some toolchains emulate TLS with a call per access (mingw). One XCtx per guest thread. */
	u32 fcw, mxcsr, eflags_sys;
	u32 pre_n;                                  /* 204: calls since the last xrc_preempt_n (XRC_PREEMPT) */
} XCtx;

/* XRC_CC: the calling convention of the translated functions and the runtime's overrides (the normal one) */
#define XRC_CC
typedef void (XRC_CC *XFn)(XCtx *);
/* XRC_DCC: the calling convention of the direct-call entries xd_F the translator marks with it (xrc_translator XRC_PN,
 * 2026-12-21): preserve_none where clang has it (x86-64, AArch64 -- not 32-bit ARM, i386, WebAssembly: there the
 * normal one) -- the callee saves no host register, its callers keep their own values across the call. Only translated
 * code calls an xd_ function (the wrapper xf_F, normal convention, for everything else). -DXRC_NO_PN: the normal one. */
#ifndef XRC_DCC
#if !defined(XRC_NO_PN) && defined(__clang__) && (defined(__x86_64__) || defined(__aarch64__)) && defined(__has_attribute)
#if __has_attribute(preserve_none)
#define XRC_DCC __attribute__((preserve_none))
#endif
#endif
#endif
#ifndef XRC_DCC
#define XRC_DCC XRC_CC
#endif

/* ---- guest memory ---- */
/* x86-64 (not macOS: its programs reserve the low 4 GB): guest memory at a fixed host address by default, so its base
 * is a constant -- below 2 GB it folds into every access's displacement, a register freed (about 4% of the main
 * thread). -DXRC_NO_FIXED_BASE: the base found at run time instead (xrc_mem). 0x7fff0000: the only such base on Windows (just above its shared data page at 0x7ffe0000, in every process); its
 * 4 GB end at 0x17fff0000, clear of a Linux program's C heap (brk, after its image) -- the Windows exe is linked above
 * (--image-base 0x200000000). ARM64 has no such displacement: a register either way, so the base is found there. */
#if defined(__x86_64__) && !defined(__APPLE__) && !defined(XRC_NO_FIXED_BASE) && !defined(XRC_FIXED_BASE) && !defined(XRC_INGAME) && !defined(XRC_CHECK)
#define XRC_FIXED_BASE 0x7fff0000
#endif
#if defined(XRC_INGAME) || defined(XRC_CHECK)
#define XM ((u8 *)0)
#elif defined(XRC_FIXED_BASE)
/* XRC_FIXED_BASE (another one: -DXRC_FIXED_BASE=0x...): guest memory at that host address (reserve_guest: there or
 * not at all). 0x10000 (Linux x86-64, tools/xrc_build.sh XRC_LOWBASE=1, a position-independent exe above the
 * guest's 4 GB: 2026-12-18): base + any displacement fits an instruction's 32 bits, so no register holds the base and
 * a constant address is one access. (Not 0: Linux maps nothing below 64 KB -- mmap_min_addr --, and the game itself
 * stores to guest address 0, its fatal-error routine 00e8b2e0 at start-up, a store the C compiler then also deletes.) */
extern u8 *xrc_mem;
#define XM ((u8 *)(unsigned long long)(XRC_FIXED_BASE))
#else
extern u8 *xrc_mem;
#ifdef XRC_PAGE
/* in the translated functions: a copy of the base made by XRC_PROLOGUE. With the global, every store to guest memory
 * (any type: -fno-strict-aliasing) could have changed it, so the compiler reloaded it after each one; the local is
 * never stored to, so it stays in a register. (xrc_mem is set once, before any guest code runs.) */
#define XM xm_
#else
#define XM xrc_mem
#endif
#endif
#define M8(a) (*(u8 *)(XM + (u32)(a)))
#define M16(a) (*(u16 *)(XM + (u32)(a)))
#define M32(a) (*(u32 *)(XM + (u32)(a)))
#define M64(a) (*(u64 *)(XM + (u32)(a)))
/* copy runs (xrc_translator x_copy_run, XRC_XCOPY): n bytes at once (loads, then stores) / n elements of z bytes one by one */
#define XRC_COPYN(d_, s_, n_) __builtin_memmove(XM + (u32)(d_), XM + (u32)(s_), (n_))
#define xrc_copy_el(d_, s_, n_, z_) do { u32 i_; for (i_ = 0; i_ < (u32)(n_); i_++) __builtin_memmove(XM + (u32)((d_) + i_ * (z_)), XM + (u32)((s_) + i_ * (z_)), (z_)); } while (0)
#define xrc_copy_dw(d_, s_, n_) xrc_copy_el((d_), (s_), (n_), 4u)
#define MF32(a) (*(float *)(XM + (u32)(a)))
#define MF64(a) (*(double *)(XM + (u32)(a)))
/* MA*: an access at a constant guest address (xrc_translator XRC_ABS_RIP, 2026-12-18). XRC_ABS_SYM (the build links
 * -Wl,--defsym=xrc_g<k>=base + k * 16 MB, k 0..255: tools/xrc_build.sh): the base as link-time symbols, so the access
 * is one rip-relative instruction (base + address past 2 GB took two: mov r, imm32; mov [r + base]) -- the address's
 * 16 MB block's symbol plus its offset in it (clang's small code model folds offsets under 16 MB only). The code must
 * be within 2 GB of the guest image (Linux: -Ttext-segment=0x10000000); a reference out of reach fails the link. A
 * non-constant address, or no XRC_ABS_SYM: M*. */
#if defined(XRC_ABS_SYM) && defined(XRC_FIXED_BASE) && !defined(XRC_INGAME) && !defined(XRC_CHECK)
#define XRC_GS_(k) extern u8 xrc_g##k[] __attribute__((visibility("hidden")));
XRC_GS_(0) XRC_GS_(1) XRC_GS_(2) XRC_GS_(3) XRC_GS_(4) XRC_GS_(5) XRC_GS_(6) XRC_GS_(7) XRC_GS_(8) XRC_GS_(9) XRC_GS_(10) XRC_GS_(11) XRC_GS_(12) XRC_GS_(13) XRC_GS_(14) XRC_GS_(15) XRC_GS_(16) XRC_GS_(17) XRC_GS_(18) XRC_GS_(19) XRC_GS_(20) XRC_GS_(21) XRC_GS_(22) XRC_GS_(23) XRC_GS_(24) XRC_GS_(25) XRC_GS_(26) XRC_GS_(27) XRC_GS_(28) XRC_GS_(29) XRC_GS_(30) XRC_GS_(31) XRC_GS_(32) XRC_GS_(33) XRC_GS_(34) XRC_GS_(35) XRC_GS_(36) XRC_GS_(37) XRC_GS_(38) XRC_GS_(39) XRC_GS_(40) XRC_GS_(41) XRC_GS_(42) XRC_GS_(43) XRC_GS_(44) XRC_GS_(45) XRC_GS_(46) XRC_GS_(47) XRC_GS_(48) XRC_GS_(49) XRC_GS_(50) XRC_GS_(51) XRC_GS_(52) XRC_GS_(53) XRC_GS_(54) XRC_GS_(55) XRC_GS_(56) XRC_GS_(57) XRC_GS_(58) XRC_GS_(59) XRC_GS_(60) XRC_GS_(61) XRC_GS_(62) XRC_GS_(63) XRC_GS_(64) XRC_GS_(65) XRC_GS_(66) XRC_GS_(67) XRC_GS_(68) XRC_GS_(69) XRC_GS_(70) XRC_GS_(71) XRC_GS_(72) XRC_GS_(73) XRC_GS_(74) XRC_GS_(75) XRC_GS_(76) XRC_GS_(77) XRC_GS_(78) XRC_GS_(79) XRC_GS_(80) XRC_GS_(81) XRC_GS_(82) XRC_GS_(83) XRC_GS_(84) XRC_GS_(85) XRC_GS_(86) XRC_GS_(87) XRC_GS_(88) XRC_GS_(89) XRC_GS_(90) XRC_GS_(91) XRC_GS_(92) XRC_GS_(93) XRC_GS_(94) XRC_GS_(95) XRC_GS_(96) XRC_GS_(97) XRC_GS_(98) XRC_GS_(99) XRC_GS_(100) XRC_GS_(101) XRC_GS_(102) XRC_GS_(103) XRC_GS_(104) XRC_GS_(105) XRC_GS_(106) XRC_GS_(107) XRC_GS_(108) XRC_GS_(109) XRC_GS_(110) XRC_GS_(111) XRC_GS_(112) XRC_GS_(113) XRC_GS_(114) XRC_GS_(115) XRC_GS_(116) XRC_GS_(117) XRC_GS_(118) XRC_GS_(119) XRC_GS_(120) XRC_GS_(121) XRC_GS_(122) XRC_GS_(123) XRC_GS_(124) XRC_GS_(125) XRC_GS_(126) XRC_GS_(127) XRC_GS_(128) XRC_GS_(129) XRC_GS_(130) XRC_GS_(131) XRC_GS_(132) XRC_GS_(133) XRC_GS_(134) XRC_GS_(135) XRC_GS_(136) XRC_GS_(137) XRC_GS_(138) XRC_GS_(139) XRC_GS_(140) XRC_GS_(141) XRC_GS_(142) XRC_GS_(143) XRC_GS_(144) XRC_GS_(145) XRC_GS_(146) XRC_GS_(147) XRC_GS_(148) XRC_GS_(149) XRC_GS_(150) XRC_GS_(151) XRC_GS_(152) XRC_GS_(153) XRC_GS_(154) XRC_GS_(155) XRC_GS_(156) XRC_GS_(157) XRC_GS_(158) XRC_GS_(159) XRC_GS_(160) XRC_GS_(161) XRC_GS_(162) XRC_GS_(163) XRC_GS_(164) XRC_GS_(165) XRC_GS_(166) XRC_GS_(167) XRC_GS_(168) XRC_GS_(169) XRC_GS_(170) XRC_GS_(171) XRC_GS_(172) XRC_GS_(173) XRC_GS_(174) XRC_GS_(175) XRC_GS_(176) XRC_GS_(177) XRC_GS_(178) XRC_GS_(179) XRC_GS_(180) XRC_GS_(181) XRC_GS_(182) XRC_GS_(183) XRC_GS_(184) XRC_GS_(185) XRC_GS_(186) XRC_GS_(187) XRC_GS_(188) XRC_GS_(189) XRC_GS_(190) XRC_GS_(191) XRC_GS_(192) XRC_GS_(193) XRC_GS_(194) XRC_GS_(195) XRC_GS_(196) XRC_GS_(197) XRC_GS_(198) XRC_GS_(199) XRC_GS_(200) XRC_GS_(201) XRC_GS_(202) XRC_GS_(203) XRC_GS_(204) XRC_GS_(205) XRC_GS_(206) XRC_GS_(207) XRC_GS_(208) XRC_GS_(209) XRC_GS_(210) XRC_GS_(211) XRC_GS_(212) XRC_GS_(213) XRC_GS_(214) XRC_GS_(215) XRC_GS_(216) XRC_GS_(217) XRC_GS_(218) XRC_GS_(219) XRC_GS_(220) XRC_GS_(221) XRC_GS_(222) XRC_GS_(223) XRC_GS_(224) XRC_GS_(225) XRC_GS_(226) XRC_GS_(227) XRC_GS_(228) XRC_GS_(229) XRC_GS_(230) XRC_GS_(231) XRC_GS_(232) XRC_GS_(233) XRC_GS_(234) XRC_GS_(235) XRC_GS_(236) XRC_GS_(237) XRC_GS_(238) XRC_GS_(239) XRC_GS_(240) XRC_GS_(241) XRC_GS_(242) XRC_GS_(243) XRC_GS_(244) XRC_GS_(245) XRC_GS_(246) XRC_GS_(247) XRC_GS_(248) XRC_GS_(249) XRC_GS_(250) XRC_GS_(251) XRC_GS_(252) XRC_GS_(253) XRC_GS_(254) XRC_GS_(255)
#undef XRC_GS_
static inline __attribute__((always_inline)) u8 *xrc_gs(u32 k) { switch (k) { case 0: return xrc_g0; case 1: return xrc_g1; case 2: return xrc_g2; case 3: return xrc_g3; case 4: return xrc_g4; case 5: return xrc_g5; case 6: return xrc_g6; case 7: return xrc_g7; case 8: return xrc_g8; case 9: return xrc_g9; case 10: return xrc_g10; case 11: return xrc_g11; case 12: return xrc_g12; case 13: return xrc_g13; case 14: return xrc_g14; case 15: return xrc_g15; case 16: return xrc_g16; case 17: return xrc_g17; case 18: return xrc_g18; case 19: return xrc_g19; case 20: return xrc_g20; case 21: return xrc_g21; case 22: return xrc_g22; case 23: return xrc_g23; case 24: return xrc_g24; case 25: return xrc_g25; case 26: return xrc_g26; case 27: return xrc_g27; case 28: return xrc_g28; case 29: return xrc_g29; case 30: return xrc_g30; case 31: return xrc_g31; case 32: return xrc_g32; case 33: return xrc_g33; case 34: return xrc_g34; case 35: return xrc_g35; case 36: return xrc_g36; case 37: return xrc_g37; case 38: return xrc_g38; case 39: return xrc_g39; case 40: return xrc_g40; case 41: return xrc_g41; case 42: return xrc_g42; case 43: return xrc_g43; case 44: return xrc_g44; case 45: return xrc_g45; case 46: return xrc_g46; case 47: return xrc_g47; case 48: return xrc_g48; case 49: return xrc_g49; case 50: return xrc_g50; case 51: return xrc_g51; case 52: return xrc_g52; case 53: return xrc_g53; case 54: return xrc_g54; case 55: return xrc_g55; case 56: return xrc_g56; case 57: return xrc_g57; case 58: return xrc_g58; case 59: return xrc_g59; case 60: return xrc_g60; case 61: return xrc_g61; case 62: return xrc_g62; case 63: return xrc_g63; case 64: return xrc_g64; case 65: return xrc_g65; case 66: return xrc_g66; case 67: return xrc_g67; case 68: return xrc_g68; case 69: return xrc_g69; case 70: return xrc_g70; case 71: return xrc_g71; case 72: return xrc_g72; case 73: return xrc_g73; case 74: return xrc_g74; case 75: return xrc_g75; case 76: return xrc_g76; case 77: return xrc_g77; case 78: return xrc_g78; case 79: return xrc_g79; case 80: return xrc_g80; case 81: return xrc_g81; case 82: return xrc_g82; case 83: return xrc_g83; case 84: return xrc_g84; case 85: return xrc_g85; case 86: return xrc_g86; case 87: return xrc_g87; case 88: return xrc_g88; case 89: return xrc_g89; case 90: return xrc_g90; case 91: return xrc_g91; case 92: return xrc_g92; case 93: return xrc_g93; case 94: return xrc_g94; case 95: return xrc_g95; case 96: return xrc_g96; case 97: return xrc_g97; case 98: return xrc_g98; case 99: return xrc_g99; case 100: return xrc_g100; case 101: return xrc_g101; case 102: return xrc_g102; case 103: return xrc_g103; case 104: return xrc_g104; case 105: return xrc_g105; case 106: return xrc_g106; case 107: return xrc_g107; case 108: return xrc_g108; case 109: return xrc_g109; case 110: return xrc_g110; case 111: return xrc_g111; case 112: return xrc_g112; case 113: return xrc_g113; case 114: return xrc_g114; case 115: return xrc_g115; case 116: return xrc_g116; case 117: return xrc_g117; case 118: return xrc_g118; case 119: return xrc_g119; case 120: return xrc_g120; case 121: return xrc_g121; case 122: return xrc_g122; case 123: return xrc_g123; case 124: return xrc_g124; case 125: return xrc_g125; case 126: return xrc_g126; case 127: return xrc_g127; case 128: return xrc_g128; case 129: return xrc_g129; case 130: return xrc_g130; case 131: return xrc_g131; case 132: return xrc_g132; case 133: return xrc_g133; case 134: return xrc_g134; case 135: return xrc_g135; case 136: return xrc_g136; case 137: return xrc_g137; case 138: return xrc_g138; case 139: return xrc_g139; case 140: return xrc_g140; case 141: return xrc_g141; case 142: return xrc_g142; case 143: return xrc_g143; case 144: return xrc_g144; case 145: return xrc_g145; case 146: return xrc_g146; case 147: return xrc_g147; case 148: return xrc_g148; case 149: return xrc_g149; case 150: return xrc_g150; case 151: return xrc_g151; case 152: return xrc_g152; case 153: return xrc_g153; case 154: return xrc_g154; case 155: return xrc_g155; case 156: return xrc_g156; case 157: return xrc_g157; case 158: return xrc_g158; case 159: return xrc_g159; case 160: return xrc_g160; case 161: return xrc_g161; case 162: return xrc_g162; case 163: return xrc_g163; case 164: return xrc_g164; case 165: return xrc_g165; case 166: return xrc_g166; case 167: return xrc_g167; case 168: return xrc_g168; case 169: return xrc_g169; case 170: return xrc_g170; case 171: return xrc_g171; case 172: return xrc_g172; case 173: return xrc_g173; case 174: return xrc_g174; case 175: return xrc_g175; case 176: return xrc_g176; case 177: return xrc_g177; case 178: return xrc_g178; case 179: return xrc_g179; case 180: return xrc_g180; case 181: return xrc_g181; case 182: return xrc_g182; case 183: return xrc_g183; case 184: return xrc_g184; case 185: return xrc_g185; case 186: return xrc_g186; case 187: return xrc_g187; case 188: return xrc_g188; case 189: return xrc_g189; case 190: return xrc_g190; case 191: return xrc_g191; case 192: return xrc_g192; case 193: return xrc_g193; case 194: return xrc_g194; case 195: return xrc_g195; case 196: return xrc_g196; case 197: return xrc_g197; case 198: return xrc_g198; case 199: return xrc_g199; case 200: return xrc_g200; case 201: return xrc_g201; case 202: return xrc_g202; case 203: return xrc_g203; case 204: return xrc_g204; case 205: return xrc_g205; case 206: return xrc_g206; case 207: return xrc_g207; case 208: return xrc_g208; case 209: return xrc_g209; case 210: return xrc_g210; case 211: return xrc_g211; case 212: return xrc_g212; case 213: return xrc_g213; case 214: return xrc_g214; case 215: return xrc_g215; case 216: return xrc_g216; case 217: return xrc_g217; case 218: return xrc_g218; case 219: return xrc_g219; case 220: return xrc_g220; case 221: return xrc_g221; case 222: return xrc_g222; case 223: return xrc_g223; case 224: return xrc_g224; case 225: return xrc_g225; case 226: return xrc_g226; case 227: return xrc_g227; case 228: return xrc_g228; case 229: return xrc_g229; case 230: return xrc_g230; case 231: return xrc_g231; case 232: return xrc_g232; case 233: return xrc_g233; case 234: return xrc_g234; case 235: return xrc_g235; case 236: return xrc_g236; case 237: return xrc_g237; case 238: return xrc_g238; case 239: return xrc_g239; case 240: return xrc_g240; case 241: return xrc_g241; case 242: return xrc_g242; case 243: return xrc_g243; case 244: return xrc_g244; case 245: return xrc_g245; case 246: return xrc_g246; case 247: return xrc_g247; case 248: return xrc_g248; case 249: return xrc_g249; case 250: return xrc_g250; case 251: return xrc_g251; case 252: return xrc_g252; case 253: return xrc_g253; case 254: return xrc_g254; case 255: return xrc_g255; default: return 0; } }
#define XRC_MA(t, a) (*(t *)(__builtin_constant_p((u32)(a)) ? xrc_gs((u32)(a) >> 24) + ((u32)(a) & 0xffffffu) : XM + (u32)(a)))
#define MA8(a) XRC_MA(u8, a)
#define MA16(a) XRC_MA(u16, a)
#define MA32(a) XRC_MA(u32, a)
#define MA64(a) XRC_MA(u64, a)
#define MAF32(a) XRC_MA(float, a)
#define MAF64(a) XRC_MA(double, a)
#else
#define MA8(a) M8(a)
#define MA16(a) M16(a)
#define MA32(a) M32(a)
#define MA64(a) M64(a)
#define MAF32(a) MF32(a)
#define MAF64(a) MF64(a)
#endif
/* MX*: an access whose address is a u64 the translator built as (u32)(registers) + a small signed displacement (it
 * does that for [reg + disp]: the displacement then folds into the host instruction's, not a separate 32-bit add that
 * wraps). Only an address that would have wrapped past 0 or 4 GB differs, and none of those is a valid one. With
 * XM 0 (in-game / check builds) the same as M*. */
/* (32-bit WebAssembly, 2026-12-20: u32 as well -- a host pointer is 32 bits there, so the u64 sum only cost 64-bit
 * arithmetic and a truncation at each access; x86's wrap at 4 GB is then the same as the guest's) */
#if defined(XRC_INGAME) || defined(XRC_CHECK) || defined(__wasm32__)
#define XEA_T u32
#define MX8(a) M8(a)
#define MX16(a) M16(a)
#define MX32(a) M32(a)
#define MX64(a) M64(a)
#define MXF32(a) MF32(a)
#define MXF64(a) MF64(a)
#else
#define XEA_T unsigned long long
#define MX8(a) (*(u8 *)(XM + (a)))
#define MX16(a) (*(u16 *)(XM + (a)))
#define MX32(a) (*(u32 *)(XM + (a)))
#define MX64(a) (*(u64 *)(XM + (a)))
#define MXF32(a) (*(float *)(XM + (a)))
#define MXF64(a) (*(double *)(XM + (a)))
#endif

/* per guest thread (portable: each guest thread is a host thread) */
#ifdef _MSC_VER
#define XRC_THREAD __declspec(thread)
#else
#define XRC_THREAD _Thread_local
#endif

/* fs: (the TEB) */
#ifdef XRC_INGAME
unsigned long __readfsdword(unsigned long);
void __writefsdword(unsigned long, unsigned long);
#pragma intrinsic(__readfsdword, __writefsdword)
#define FS32(off) ((u32)__readfsdword((unsigned long)(off)))
#define FS32_SET(off, v) __writefsdword((unsigned long)(off), (unsigned long)(v))
#elif defined(XRC_CHECK)
#define FS32(off) (0u)
#define FS32_SET(off, v) ((void)0)
#else
/* the runtime's per-thread state, one block per (host = guest) thread. On Windows reached by hand through a TLS slot
 * of the TEB (gs:[0x1480 + 8 * slot]): MinGW GCC has only emulated TLS (a call to __emutls_get_address per access,
 * ~3% of the main thread). A block is made at a thread's first use (xrc_tls_new) */
typedef struct XrcTls {
	u32 teb;              /* the guest TEB (fs:) */
	int imp_depth;        /* xrc_rt.c: XRC_IMPORT_TIME nesting */
	XCtx *import_ctx;
	void *ts;             /* xrc_rt.c: this thread's guest call stack (TStack *) */
	unsigned char thr[512] __attribute__((aligned(16))); /* xrc_thread.c's (ThrTls) */
} XrcTls;
#if defined(_WIN32)
extern unsigned xrc_tls_slot;
XrcTls *xrc_tls_new(void);
static inline XrcTls *xrc_tls(void) {
	XrcTls *p;
#if defined(__aarch64__) /* (Windows on ARM: the TEB in x18; its TlsSlots at the same 0x1480) */
	{ char *teb; __asm__("mov %0, x18" : "=r"(teb)); p = ((XrcTls **)(teb + 0x1480))[xrc_tls_slot]; }
#else
	__asm__("movq %%gs:(%1), %0" : "=r"(p) : "r"((unsigned long long)(0x1480u + 8u * xrc_tls_slot)));
#endif
	return p ? p : xrc_tls_new();
}
#else
extern XRC_THREAD XrcTls xrc_tls_v;
#define xrc_tls() (&xrc_tls_v)
#endif
#define xrc_teb (xrc_tls()->teb)
#define FS32(off) M32(xrc_teb + (u32)(off))
#define FS32_SET(off, v) (M32(xrc_teb + (u32)(off)) = (u32)(v))
/* fs:[ea] in the translations (xrc: XRC_SEG_FS + ea): the guest thread's TEB, the SEH chain at fs:[0] included */
#define XRC_SEG_FS xrc_teb
#define XRC_SEG_GS 0u
#endif

/* ---- helpers ---- */
#define PAR8(v) ((u8)(~((0x6996u >> (((v) ^ ((v) >> 4)) & 0xf)) & 1)) & 1) /* x86 PF: even number of set bits */
#if defined(__GNUC__) || defined(__clang__)
/* (bsf / bsr: the host's own bit scans, one instruction (tzcnt / lzcnt, rbit + clz); was a shift loop, up to 31 rounds.
 * 2026-12-11: the same over 100M values) */
XRC_INLINE u32 xbsf(u32 v) { return (u32)__builtin_ctz(v); } /* v != 0 */
XRC_INLINE u32 xbsr(u32 v) { return 31u - (u32)__builtin_clz(v); }
#else
XRC_INLINE u32 xbsf(u32 v) { u32 i = 0; while (!(v & 1u)) { v >>= 1; i++; } return i; } /* v != 0 */
XRC_INLINE u32 xbsr(u32 v) { u32 i = 31; while (!(v >> 31)) { v <<= 1; i--; } return i; }
#endif
XRC_INLINE u32 rol32(u32 v, u32 n) { n &= 31; return n ? (v << n) | (v >> (32 - n)) : v; }
XRC_INLINE u32 ror32(u32 v, u32 n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }
XRC_INLINE u32 bswap32(u32 v) { return (v >> 24) | ((v >> 8) & 0xff00) | ((v << 8) & 0xff0000) | (v << 24); }
XRC_INLINE float f32_of(u32 u) { union { u32 u; float f; } x; x.u = u; return x.f; }
XRC_INLINE u32 u32_of(float f) { union { u32 u; float f; } x; x.f = f; return x.u; }
XRC_INLINE double f64_of(u64 u) { union { u64 u; double d; } x; x.u = u; return x.d; }
XRC_INLINE u64 u64_of(double d) { union { u64 u; double d; } x; x.d = d; return x.u; }
/* NaN tests on the bits: they hold under -ffast-math too (the launcher's Fast Math), which assumes no NaN and may
 * drop an `x != x` or an unordered outcome of a compare -- the x86 semantics these helpers give must not change */
/* -DXRC_NAN_PROBE (pages and runtime): counts of the NaNs these tests find [0] and of the infinities x87 / SSE
 * compares see [1] (the fps line prints them) -- whether the game meets non-finite values, which -ffast-math assumes
 * it never does */
#ifdef XRC_NAN_PROBE
extern unsigned long long xrc_nonfinite_n[2];
void xrc_nan_hit(int k); /* (xrc_rt.c: counts, and the host address of the test -- its caller -- in a table: XRC_NAN_SITES) */
#define XRC_PROBE(k_, c_) ((c_) ? xrc_nan_hit(k_) : (void)0)
#else
#define XRC_PROBE(k_, c_) ((void)0)
#endif
/* (NaN tests: the compiler's own (ucomisd / fcmp: one instruction, no trip through the integer registers) when it
 * keeps NaNs -- every build's -fno-finite-math-only; under plain -ffast-math (__FINITE_MATH_ONLY__ 1) it would fold
 * them to 0, so there the bits, as before 2026-12-08) */
#if defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__ == 0 && defined(__GNUC__)
XRC_INLINE int xrc_isnan(double d) { int n = __builtin_isnan(d); XRC_PROBE(0, n); return n; }
XRC_INLINE int xrc_isnanf(float f) { int n = __builtin_isnan(f); XRC_PROBE(0, n); return n; }
#else
XRC_INLINE int xrc_isnan(double d) { int n = (u64_of(d) & 0x7fffffffffffffffull) > 0x7ff0000000000000ull; XRC_PROBE(0, n); return n; }
XRC_INLINE int xrc_isnanf(float f) { union { u32 u; float f; } x; int n; x.f = f; n = (x.u & 0x7fffffffu) > 0x7f800000u; XRC_PROBE(0, n); return n; }
#endif
/* x87 FSW condition bits of a compare (C0 0x100, C2 0x400, C3 0x4000) */
XRC_INLINE u32 fsw_cmp(double a, double b) { XRC_PROBE(1, (u64_of(a) << 1) == 0xffe0000000000000ull || (u64_of(b) << 1) == 0xffe0000000000000ull); return xrc_isnan(a) || xrc_isnan(b) ? 0x4500 : a > b ? 0 : a < b ? 0x100 : 0x4000; }
/* rounding without libm or compiler helper calls (VC9 /arch:SSE2 inlines s32<->double; s64 conversions would call
 * CRT helpers the emulator cannot resolve). 2^52 trick: adding and subtracting 2^52 rounds to nearest-even. */
#define XRC_2P52 4503599627370496.0
XRC_INLINE double xrc_rne(double d) {
#if defined(__GNUC__) && (defined(__SSE4_1__) || defined(__FAST_MATH__) || defined(__aarch64__)) && !defined(XRC_INGAME) && !defined(XRC_CHECK)
	/* (the host's rint: roundsd with SSE4.1 (-march=native), frintx on ARM64 (2026-12-08: was the branchy trick below);
	 * the host's rounding mode stays nearest-even. Also under -ffast-math, which may fold the 2^52 trick to nothing) */
	return __builtin_rint(d);
#else
	if (!(d < XRC_2P52 && d > -XRC_2P52)) return d; /* huge, inf, nan: already integral */
	return d >= 0 ? (d + XRC_2P52) - XRC_2P52 : -((-d + XRC_2P52) - XRC_2P52);
#endif
}
/* x87/SSE rounding modes: 0 nearest-even, 1 down, 2 up, 3 toward zero */
#if defined(__GNUC__) && (defined(__SSE4_1__) || defined(__aarch64__)) && !defined(XRC_INGAME) && !defined(XRC_CHECK)
/* (the host's own roundings, one instruction each: roundsd / frint[xmpz]. 2026-12-08: bit-identical to x86's roundsd
 * over 60M values; the fix-up version below gave +0 where x86 gives -0 (ceil / trunc of -1 < d < 0)) */
XRC_INLINE double xrc_rint(double d, u32 mode) {
	switch (mode & 3) {
	case 1: return __builtin_floor(d);
	case 2: return __builtin_ceil(d);
	case 3: return __builtin_trunc(d);
	}
	return __builtin_rint(d);
}
#else
XRC_INLINE double xrc_rint(double d, u32 mode) {
	double r = xrc_rne(d);
	if (xrc_isnan(r) || r == d) return r;
	switch (mode & 3) {
	case 1: return r > d ? r - 1 : r;
	case 2: return r < d ? r + 1 : r;
	case 3: return d >= 0 ? (r > d ? r - 1 : r) : (r < d ? r + 1 : r);
	}
	return r;
}
#endif
/* the SSE control / status register (ldmxcsr / stmxcsr). The 32-bit MSVC builds use the real one: the translated
 * code's own SSE arithmetic then runs under the guest's rounding / flush-to-zero settings, as the original did.
 * Portable keeps the guest's value in xrc_mxcsr (the runtime's; reset 0x1f80) and honours only its rounding control
 * (in conversions; FTZ / DAZ and the exception flags are not modelled). */
#if defined(XRC_INGAME) || defined(XRC_CHECK)
#include <xmmintrin.h>
#define XRC_STMXCSR() ((u32)_mm_getcsr())
#define XRC_LDMXCSR(v_) _mm_setcsr((unsigned int)(v_))
#else
#define XRC_STMXCSR() (c->mxcsr)
#define XRC_LDMXCSR(v_) (c->mxcsr = (u32)(v_))
#endif
#define XRC_SSE_RC() ((XRC_STMXCSR() >> 13) & 3) /* 0 nearest, 1 down, 2 up, 3 toward zero (as xrc_rint) */

/* to integer the way x86 does it: out of range / nan -> the "integer indefinite" (0x80000000...) */
XRC_INLINE u32 xrc_i32(double r) { return r >= -2147483648.0 && r < 2147483648.0 ? (u32)(s32)r : 0x80000000u; } /* (a NaN fails both) */
/* (truncation is C's own conversion: one host instruction; in range when it truncates to an s32 -- -2^31 - 1 < d < 2^31;
 * a NaN fails both compares. Was xrc_i32(xrc_rint(d, 3)): a rounding, then compares to step back; the same results) */
XRC_INLINE u32 cvt_trunc(double d) { return d > -2147483649.0 && d < 2147483648.0 ? (u32)(s32)d : 0x80000000u; }
/* cvt(ss|sd|ps|pd)2(si|dq): rounding per MXCSR.RC */
XRC_INLINE u32 cvt_round_(double d, int rc) { return xrc_i32(xrc_rint(d, rc)); }
#define cvt_round(d_) cvt_round_((d_), (int)XRC_SSE_RC()) /* (the rounding mode of the XCtx c in scope) */
/* XRC_HOSTCVT (xrc_translator 2026-12-18; opt-in: -DXRC_HOSTCVT_HOST for the pages, x86-64 hosts with XRC_VEC; else the portable C above): the
 * host's own conversion instructions -- cvttsd2si / cvttss2si / cvtsd2si / cvtss2si are the guest's, out of range and
 * NaN included (0x80000000, the integer indefinite): one instruction where the C was a conversion to double and two
 * range compares. The rounding ones round per the host MXCSR, nearest-even (the runtime never changes its RC), so
 * they serve guest RC 0 only; other modes the portable way. cvt_truncf / cvt_roundf: a float operand (cvttss2si /
 * cvtss2si), the same result as through (double). xrc_fist32: fist(p) m32 under the x87 RC. */
#if defined(XRC_VEC) && defined(__x86_64__) && defined(XRC_HOSTCVT_HOST) && !defined(XRC_NO_HOSTCVT)
#define XRC_HOSTCVT 1
#undef cvt_round
XRC_INLINE u32 xrc_i32h_(double r) { return (u32)_mm_cvttsd_si32(_mm_set_sd(r)); } /* (= xrc_i32 for every r: a non-integral one truncates as (s32) does) */
#define xrc_i32(r_) xrc_i32h_(r_)
#define cvt_trunc(d_) xrc_i32h_(d_)
XRC_INLINE u32 cvt_truncf(float f) { return (u32)_mm_cvttss_si32(_mm_set_ss(f)); }
XRC_INLINE u32 cvt_roundh_(double d, int rc) { return rc == 0 ? (u32)_mm_cvtsd_si32(_mm_set_sd(d)) : xrc_i32h_(xrc_rint(d, (u32)rc)); }
XRC_INLINE u32 cvt_roundfh_(float f, int rc) { return rc == 0 ? (u32)_mm_cvtss_si32(_mm_set_ss(f)) : xrc_i32h_(xrc_rint((double)f, (u32)rc)); }
#define cvt_round(d_) cvt_roundh_((d_), (int)XRC_SSE_RC())
#define cvt_roundf(f_) cvt_roundfh_((f_), (int)XRC_SSE_RC())
XRC_INLINE u32 xrc_fist32(double d, u32 mode) { mode &= 3; return mode == 0 ? (u32)_mm_cvtsd_si32(_mm_set_sd(d)) : mode == 3 ? (u32)_mm_cvttsd_si32(_mm_set_sd(d)) : xrc_i32h_(xrc_rint(d, mode)); }
#else
XRC_INLINE u32 cvt_truncf(float f) { return cvt_trunc((double)f); }
#define cvt_roundf(f_) cvt_round_((double)(f_), (int)XRC_SSE_RC())
XRC_INLINE u32 xrc_fist32(double d, u32 mode) { return xrc_i32(xrc_rint(d, mode)); }
#endif
XRC_INLINE u16 xrc_i16(double r) { return (xrc_isnan(r) || r >= 32768.0 || r < -32768.0) ? 0x8000u : (u16)(s16)(s32)r; }
#if (defined(__x86_64__) || defined(__aarch64__)) && !defined(XRC_INGAME) && !defined(XRC_CHECK)
/* (64-bit hosts: the host's own conversions, one instruction each -- r here is a rounded value (xrc_rint) or
 * inf / NaN, so (s64)r is exact; a 64-bit integer to double rounds once, as the split sum below does. 2026-12-08,
 * 0 differences over 40M values on x86-64 and arm64) */
XRC_INLINE u64 xrc_i64(double r) { return r >= -9223372036854775808.0 && r < 9223372036854775808.0 ? (u64)(s64)r : (u64)1 << 63; }
XRC_INLINE double xrc_u32d(u32 u) { return (double)u; }
XRC_INLINE double xrc_i64d(u64 v) { return (double)(s64)v; }
#else
XRC_INLINE u64 xrc_i64(double r) {
	double hi, lo; u32 l;
	if (xrc_isnan(r) || r >= 9223372036854775808.0 || r < -9223372036854775808.0) return (u64)1 << 63;
	hi = xrc_rint(r / 4294967296.0, 1); lo = r - hi * 4294967296.0; /* both exact; 0 <= lo < 2^32 */
	l = lo >= 2147483648.0 ? (u32)(s32)(lo - 4294967296.0) : (u32)(s32)lo;
	return ((u64)(u32)(s32)hi << 32) | l;
}
XRC_INLINE double xrc_u32d(u32 u) { return (double)(s32)(u ^ 0x80000000u) + 2147483648.0; }
XRC_INLINE double xrc_i64d(u64 v) { return (double)(s32)(u32)(v >> 32) * 4294967296.0 + xrc_u32d((u32)v); }
#endif
XRC_INLINE double xrc_fabs(double d) { return f64_of(u64_of(d) & 0x7fffffffffffffffull); }
/* x87 precision control (FCW bits 8-9): 0 = 24-bit (what D3D9 sets), 2 = 53-bit, 3 = 64-bit (we compute 53) */
XRC_INLINE double xrc_pc(double v, u32 fcw) { return ((fcw >> 8) & 3) == 0 ? (double)(float)v : v; }
#define XR87(v) xrc_pc((v), x_fcw)
/* lane shifts without the CRT's __allshl/__aullshr */
#if (defined(__x86_64__) || defined(__aarch64__)) && !defined(XRC_INGAME)
XRC_INLINE u64 xsh64l(u64 v, u32 n) { return n > 63 ? 0 : v << n; }
XRC_INLINE u64 xsh64r(u64 v, u32 n) { return n > 63 ? 0 : v >> n; }
#else
XRC_INLINE u64 xsh64l(u64 v, u32 n) { u32 lo = (u32)v, hi = (u32)(v >> 32); if (n > 63) return 0; if (n >= 32) { hi = lo << (n - 32); lo = 0; } else if (n) { hi = (hi << n) | (lo >> (32 - n)); lo <<= n; } return ((u64)hi << 32) | lo; }
XRC_INLINE u64 xsh64r(u64 v, u32 n) { u32 lo = (u32)v, hi = (u32)(v >> 32); if (n > 63) return 0; if (n >= 32) { lo = hi >> (n - 32); hi = 0; } else if (n) { lo = (lo >> n) | (hi << (32 - n)); hi >>= n; } return ((u64)hi << 32) | lo; }
#endif
/* 16 bytes from/to guest memory (any alignment) */
#ifdef XRC_VEC
#define XLD(x_, a_) ((x_).vi = _mm_loadu_si128((const __m128i *)(XM + (u32)(a_))))
#define XLDC(x_, a_, b_, c_, d_) ((x_).vi = _mm_set_epi32((int)(d_), (int)(c_), (int)(b_), (int)(a_))) /* (read-only data folded: xrc_rdfold.odin) */
#define XST(a_, x_) _mm_storeu_si128((__m128i *)(XM + (u32)(a_)), (x_).vi)
#define XLDX(x_, a_) ((x_).vi = _mm_loadu_si128((const __m128i *)(XM + (a_))))
#define XSTX(a_, x_) _mm_storeu_si128((__m128i *)(XM + (a_)), (x_).vi)
#elif defined(XRC_GVEC)
#define XLD(x_, a_) __builtin_memcpy(&(x_), XM + (u32)(a_), 16)
#define XLDC(x_, a_, b_, c_, d_) ((x_).gu = (xg_u4){(unsigned int)(a_), (unsigned int)(b_), (unsigned int)(c_), (unsigned int)(d_)})
#define XST(a_, x_) __builtin_memcpy(XM + (u32)(a_), &(x_), 16)
#define XLDX(x_, a_) __builtin_memcpy(&(x_), XM + (a_), 16)
#define XSTX(a_, x_) __builtin_memcpy(XM + (a_), &(x_), 16)
#else
#define XLD(x_, a_) ((x_).u[0] = M32(a_), (x_).u[1] = M32((a_) + 4), (x_).u[2] = M32((a_) + 8), (x_).u[3] = M32((a_) + 12))
#define XLDC(x_, a_, b_, c_, d_) ((x_).u[0] = (a_), (x_).u[1] = (b_), (x_).u[2] = (c_), (x_).u[3] = (d_))
#define XST(a_, x_) (M32(a_) = (x_).u[0], M32((a_) + 4) = (x_).u[1], M32((a_) + 8) = (x_).u[2], M32((a_) + 12) = (x_).u[3])
#define XLDX(x_, a_) XLD(x_, (u32)(a_))
#define XSTX(a_, x_) XST((u32)(a_), x_)
#endif


/* sqrt / reciprocal estimates / transcendental x87 ops. In the 32-bit MSVC builds these are the real instructions
 * (intrinsics / inline x87) so results are bit-identical to the original; portable uses libm (rcp/rsqrt are exact
 * there, the hardware estimates differ in the low bits - functionally equivalent). */
#if defined(XRC_INGAME) || defined(XRC_CHECK)
#include <emmintrin.h>
XRC_INLINE float xsqrtf(float x) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x))); }
XRC_INLINE double xsqrt(double x) { return _mm_cvtsd_f64(_mm_sqrt_sd(_mm_set_sd(0), _mm_set_sd(x))); }
XRC_INLINE float xrcpf(float x) { return _mm_cvtss_f32(_mm_rcp_ss(_mm_set_ss(x))); }
XRC_INLINE float xrsqrtf(float x) { return _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x))); }
#define XRC_X87_1(name_, insn_) static double name_(double x) { double r; __asm { fld qword ptr x } __asm { insn_ } __asm { fstp qword ptr r } return r; }
#define XRC_X87_2(name_, insn_) static double name_(double y, double x) { double r; __asm { fld qword ptr y } __asm { fld qword ptr x } __asm { insn_ } __asm { fstp qword ptr r } return r; }
XRC_X87_1(xf_fsin, fsin)
XRC_X87_1(xf_fcos, fcos)
XRC_X87_1(xf_f2xm1, f2xm1)
XRC_X87_2(xf_fpatan, fpatan)  /* atan2(y, x): st1 = y, st0 = x */
XRC_X87_2(xf_fyl2x, fyl2x)    /* y * log2(x) */
static double xf_fptan(double x) { double r; __asm { fld qword ptr x } __asm { fptan } __asm { fstp st(0) } __asm { fstp qword ptr r } return r; }
static double xf_fscale(double x, double s) { double r; __asm { fld qword ptr s } __asm { fld qword ptr x } __asm { fscale } __asm { fstp st(1) } __asm { fstp qword ptr r } return r; }
static double xf_fprem(double x, double y) { double r; __asm { fld qword ptr y } __asm { fld qword ptr x } l_: __asm { fprem } __asm { fnstsw ax } __asm { test ah, 4 } __asm { jnz l_ } __asm { fstp st(1) } __asm { fstp qword ptr r } return r; }
static double xf_fprem1(double x, double y) { double r; __asm { fld qword ptr y } __asm { fld qword ptr x } l_: __asm { fprem1 } __asm { fnstsw ax } __asm { test ah, 4 } __asm { jnz l_ } __asm { fstp st(1) } __asm { fstp qword ptr r } return r; }
#else
#include <math.h>
XRC_INLINE float xsqrtf(float x) { return sqrtf(x); }
XRC_INLINE double xsqrt(double x) { return sqrt(x); }
XRC_INLINE float xrcpf(float x) { return 1.0f / x; }
XRC_INLINE float xrsqrtf(float x) { return 1.0f / sqrtf(x); }
XRC_INLINE double xf_fsin(double x) { return sin(x); }
XRC_INLINE double xf_fcos(double x) { return cos(x); }
XRC_INLINE double xf_f2xm1(double x) { return exp2(x) - 1.0; }
XRC_INLINE double xf_fpatan(double y, double x) { return atan2(y, x); }
XRC_INLINE double xf_fyl2x(double y, double x) { return y * log2(x); }
XRC_INLINE double xf_fptan(double x) { return tan(x); }
XRC_INLINE double xf_fscale(double x, double s) { return ldexp(x, (int)xrc_rint(s, 3)); }
XRC_INLINE double xf_fprem(double x, double y) { return fmod(x, y); }
XRC_INLINE double xf_fprem1(double x, double y) { return remainder(x, y); }
#endif

/* packed SSE ops on whole registers: xv_<op>(dest, src) -> the new dest (the translator's sse_vec). Each is exactly
 * the lane-wise C: min/max give the second operand when equal or unordered (as minps / maxps), the compares are the
 * cmpps predicates, rcp / rsqrt are exact divides (as xrcpf / xrsqrtf here), cvttps2dq gives 0x80000000 out of range */
#ifdef XRC_VEC
#define XV_FN static inline __attribute__((always_inline)) X128
#define XV_F(name_, e_) XV_FN name_(X128 a, X128 b) { X128 r; (void)a; (void)b; r.v = (e_); return r; }
#define XV_I(name_, e_) XV_FN name_(X128 a, X128 b) { X128 r; (void)a; (void)b; r.vi = (e_); return r; }
/* lanes where a or b is a NaN: all ones */
static inline __attribute__((always_inline)) __m128i xv_nan_(__m128i a, __m128i b) {
	const __m128i abs_ = _mm_set1_epi32(0x7fffffff), inf_ = _mm_set1_epi32(0x7f800000);
	return _mm_or_si128(_mm_cmpgt_epi32(_mm_and_si128(a, abs_), inf_), _mm_cmpgt_epi32(_mm_and_si128(b, abs_), inf_));
}
XV_F(xv_addps, _mm_add_ps(a.v, b.v))
XV_F(xv_subps, _mm_sub_ps(a.v, b.v))
XV_F(xv_mulps, _mm_mul_ps(a.v, b.v))
XV_F(xv_divps, _mm_div_ps(a.v, b.v))
XV_F(xv_minps, _mm_min_ps(a.v, b.v))
XV_F(xv_maxps, _mm_max_ps(a.v, b.v))
XV_F(xv_sqrtps, _mm_sqrt_ps(b.v))
XV_F(xv_rcpps, _mm_div_ps(_mm_set1_ps(1.0f), b.v))
XV_F(xv_rsqrtps, _mm_div_ps(_mm_set1_ps(1.0f), _mm_sqrt_ps(b.v)))
XV_F(xv_andps, _mm_and_ps(a.v, b.v))
XV_F(xv_andnps, _mm_andnot_ps(a.v, b.v))
XV_F(xv_orps, _mm_or_ps(a.v, b.v))
XV_F(xv_xorps, _mm_xor_ps(a.v, b.v))
XV_F(xv_cmpps0, _mm_cmpeq_ps(a.v, b.v))
XV_F(xv_cmpps1, _mm_cmplt_ps(a.v, b.v))
XV_F(xv_cmpps2, _mm_cmple_ps(a.v, b.v))
XV_I(xv_cmpps3, xv_nan_(a.vi, b.vi)) /* (unordered / ordered on the bits: see xrc_isnan) */
XV_F(xv_cmpps4, _mm_cmpneq_ps(a.v, b.v))
XV_F(xv_cmpps5, _mm_cmpnlt_ps(a.v, b.v))
XV_F(xv_cmpps6, _mm_cmpnle_ps(a.v, b.v))
XV_I(xv_cmpps7, _mm_xor_si128(xv_nan_(a.vi, b.vi), _mm_set1_epi32(-1)))
XV_F(xv_unpcklps, _mm_unpacklo_ps(a.v, b.v))
XV_F(xv_unpckhps, _mm_unpackhi_ps(a.v, b.v))
XV_F(xv_cvtdq2ps, _mm_cvtepi32_ps(b.vi))
XV_I(xv_cvttps2dq, _mm_cvttps_epi32(b.v))
/* (cvtps2dq: the host's under guest RC 0 -- its MXCSR rounds nearest-even --, else lane by lane; xrc_translator XRC_HOSTCVT) */
XV_FN xv_cvtps2dq_(X128 a, X128 b, int rc) { X128 r; int i; (void)a; if (rc == 0) { r.vi = _mm_cvtps_epi32(b.v); return r; } for (i = 0; i < 4; i++) r.u[i] = cvt_round_((double)b.f[i], rc); return r; }
#define XV_SHUFPS(a_, b_, k_) __extension__({ X128 r_; r_.v = _mm_shuffle_ps((a_).v, (b_).v, (k_)); r_; })
#elif defined(XRC_GVEC)
#define XV_FN static inline __attribute__((always_inline)) X128
#define XV_G(name_, e_) XV_FN name_(X128 a, X128 b) { X128 r; (void)a; (void)b; e_; return r; }
#define XV_L(name_, ty_, e_) XV_FN name_(X128 a, X128 b) { X128 r; int i; (void)a; (void)b; for (i = 0; i < 4; i++) r.ty_[i] = (e_); return r; }
/* lanes where a or b is a NaN (on the bits, as xrc_isnanf): all ones */
static inline __attribute__((always_inline)) xg_u4 xg_nan_(X128 a, X128 b) {
	const xg_u4 abs_ = {0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu}, inf_ = {0x7f800000u, 0x7f800000u, 0x7f800000u, 0x7f800000u};
	return (xg_u4)((a.gu & abs_) > inf_) | (xg_u4)((b.gu & abs_) > inf_);
}
XV_G(xv_addps, r.gf = a.gf + b.gf)
XV_G(xv_subps, r.gf = a.gf - b.gf)
XV_G(xv_mulps, r.gf = a.gf * b.gf)
XV_G(xv_divps, r.gf = a.gf / b.gf)
XV_G(xv_minps, xg_u4 m_ = (xg_u4)(a.gf < b.gf); r.gu = (a.gu & m_) | (b.gu & ~m_)) /* (b when equal or unordered) */
XV_G(xv_maxps, xg_u4 m_ = (xg_u4)(a.gf > b.gf); r.gu = (a.gu & m_) | (b.gu & ~m_))
#if __has_builtin(__builtin_elementwise_sqrt)
XV_G(xv_sqrtps, r.gf = __builtin_elementwise_sqrt(b.gf)) /* (IEEE sqrt: as sqrtf) */
#else
XV_L(xv_sqrtps, f, xsqrtf(b.f[i]))
#endif
XV_G(xv_rcpps, r.gf = 1.0f / b.gf) /* (the scalar splat) */
#if __has_builtin(__builtin_elementwise_sqrt)
XV_G(xv_rsqrtps, r.gf = 1.0f / __builtin_elementwise_sqrt(b.gf))
#else
XV_L(xv_rsqrtps, f, xrsqrtf(b.f[i]))
#endif
XV_G(xv_andps, r.gu = a.gu & b.gu)
XV_G(xv_andnps, r.gu = ~a.gu & b.gu)
XV_G(xv_orps, r.gu = a.gu | b.gu)
XV_G(xv_xorps, r.gu = a.gu ^ b.gu)
XV_G(xv_cmpps0, r.gu = (xg_u4)(a.gf == b.gf) & ~xg_nan_(a, b))
XV_G(xv_cmpps1, r.gu = (xg_u4)(a.gf < b.gf) & ~xg_nan_(a, b))
XV_G(xv_cmpps2, r.gu = (xg_u4)(a.gf <= b.gf) & ~xg_nan_(a, b))
XV_G(xv_cmpps3, r.gu = xg_nan_(a, b))
XV_G(xv_cmpps4, r.gu = xg_nan_(a, b) | ~(xg_u4)(a.gf == b.gf))
XV_G(xv_cmpps5, r.gu = xg_nan_(a, b) | ~(xg_u4)(a.gf < b.gf))
XV_G(xv_cmpps6, r.gu = xg_nan_(a, b) | ~(xg_u4)(a.gf <= b.gf))
XV_G(xv_cmpps7, r.gu = ~xg_nan_(a, b))
XV_G(xv_unpcklps, r.gu = __builtin_shufflevector(a.gu, b.gu, 0, 4, 1, 5))
XV_G(xv_unpckhps, r.gu = __builtin_shufflevector(a.gu, b.gu, 2, 6, 3, 7))
XV_G(xv_cvtdq2ps, r.gf = __builtin_convertvector(b.gs, xg_f4))
/* (in range: -2^31 <= f < 2^31 -- for a float the same lanes as cvt_trunc's; a NaN fails both: 0x80000000) */
XV_G(xv_cvttps2dq, xg_u4 in_ = (xg_u4)(b.gf >= -2147483648.0f) & (xg_u4)(b.gf < 2147483648.0f);
	r.gu = ((xg_u4)__builtin_convertvector(b.gf, xg_s4) & in_) | (~in_ & 0x80000000u))
#define XV_SHUFPS(a_, b_, k_) __extension__({ X128 r_; r_.gu = __builtin_shufflevector((a_).gu, (b_).gu, (k_) & 3, ((k_) >> 2) & 3, 4 + (((k_) >> 4) & 3), 4 + (((k_) >> 6) & 3)); r_; })
#else
#ifdef __GNUC__
#define XV_FN static inline __attribute__((always_inline)) X128
#else
#define XV_FN XRC_INLINE X128
#endif
#define XV_L(name_, ty_, e_) XV_FN name_(X128 a, X128 b) { X128 r; int i; (void)a; (void)b; for (i = 0; i < 4; i++) r.ty_[i] = (e_); return r; }
XV_L(xv_addps, f, a.f[i] + b.f[i])
XV_L(xv_subps, f, a.f[i] - b.f[i])
XV_L(xv_mulps, f, a.f[i] * b.f[i])
XV_L(xv_divps, f, a.f[i] / b.f[i])
XV_L(xv_minps, f, a.f[i] < b.f[i] ? a.f[i] : b.f[i])
XV_L(xv_maxps, f, a.f[i] > b.f[i] ? a.f[i] : b.f[i])
XV_L(xv_sqrtps, f, xsqrtf(b.f[i]))
XV_L(xv_rcpps, f, xrcpf(b.f[i]))
XV_L(xv_rsqrtps, f, xrsqrtf(b.f[i]))
XV_L(xv_andps, u, a.u[i] & b.u[i])
XV_L(xv_andnps, u, ~a.u[i] & b.u[i])
XV_L(xv_orps, u, a.u[i] | b.u[i])
XV_L(xv_xorps, u, a.u[i] ^ b.u[i])
XV_L(xv_cmpps0, u, a.f[i] == b.f[i] ? 0xffffffffu : 0u)
XV_L(xv_cmpps1, u, a.f[i] < b.f[i] ? 0xffffffffu : 0u)
XV_L(xv_cmpps2, u, a.f[i] <= b.f[i] ? 0xffffffffu : 0u)
XV_L(xv_cmpps3, u, (xrc_isnanf(a.f[i]) || xrc_isnanf(b.f[i])) ? 0xffffffffu : 0u)
XV_L(xv_cmpps4, u, (xrc_isnanf(a.f[i]) || xrc_isnanf(b.f[i]) || !(a.f[i] == b.f[i])) ? 0xffffffffu : 0u)
XV_L(xv_cmpps5, u, (xrc_isnanf(a.f[i]) || xrc_isnanf(b.f[i]) || !(a.f[i] < b.f[i])) ? 0xffffffffu : 0u)
XV_L(xv_cmpps6, u, (xrc_isnanf(a.f[i]) || xrc_isnanf(b.f[i]) || !(a.f[i] <= b.f[i])) ? 0xffffffffu : 0u)
XV_L(xv_cmpps7, u, (!xrc_isnanf(a.f[i]) && !xrc_isnanf(b.f[i])) ? 0xffffffffu : 0u)
XV_FN xv_unpcklps(X128 a, X128 b) { X128 r; r.u[0] = a.u[0]; r.u[1] = b.u[0]; r.u[2] = a.u[1]; r.u[3] = b.u[1]; return r; }
XV_FN xv_unpckhps(X128 a, X128 b) { X128 r; r.u[0] = a.u[2]; r.u[1] = b.u[2]; r.u[2] = a.u[3]; r.u[3] = b.u[3]; return r; }
XV_L(xv_cvtdq2ps, f, (float)b.s[i])
XV_L(xv_cvttps2dq, u, cvt_trunc((double)b.f[i]))
XV_FN xv_shufps_(X128 a, X128 b, u32 k) { X128 r; r.u[0] = a.u[k & 3]; r.u[1] = a.u[(k >> 2) & 3]; r.u[2] = b.u[(k >> 4) & 3]; r.u[3] = b.u[(k >> 6) & 3]; return r; }
#define XV_SHUFPS(a_, b_, k_) xv_shufps_((a_), (b_), (k_))
#endif
#ifndef XRC_VEC /* (cvtps2dq lane by lane: XRC_VEC has the host's above) */
XV_FN xv_cvtps2dq_(X128 a, X128 b, int rc) { X128 r; int i; (void)a; for (i = 0; i < 4; i++) r.u[i] = cvt_round_((double)b.f[i], rc); return r; }
#endif
#define xv_cvtps2dq(a_, b_) xv_cvtps2dq_((a_), (b_), (int)XRC_SSE_RC()) /* (the guest RC of the XCtx c in scope) */

/* 32x32->64 multiplies (MSVC: the intrinsics, so no __allmul call) */
#ifdef _MSC_VER
__int64 __emul(int, int);
unsigned __int64 __emulu(unsigned int, unsigned int);
#pragma intrinsic(__emul, __emulu)
#define XMULU(a, b) ((u64)__emulu((unsigned int)(a), (unsigned int)(b)))
#define XMULS(a, b) ((s64)__emul((int)(a), (int)(b)))
#else
#define XMULU(a, b) ((u64)(u32)(a) * (u64)(u32)(b))
#define XMULS(a, b) ((s64)(s32)(a) * (s64)(s32)(b))
#endif

/* div / idiv edx:eax by a 32-bit value without the CRT's 64-bit division helpers (__aulldvrm/__alldvrm): plain
 * 32-bit division when edx only extends eax (xor edx,edx / cdq, the usual case), else a shift-subtract long division.
 * (A quotient overflow or a zero divisor raises #DE on x86; here the result is unspecified.) */
XRC_INLINE void xdiv64_32(u32 hi, u32 lo, u32 v, u32 *q, u32 *r) {
	u32 qq = 0; int i;
#if (defined(__x86_64__) || defined(__aarch64__) || defined(_M_X64) || defined(_M_ARM64)) && !defined(XRC_INGAME) && !defined(XRC_CHECK)
	/* (64-bit hosts: their own 64 / 32 division when the quotient fits -- one instruction against 32 rounds of the loop,
	 * ~180 cycles; 2026-12-11: the same results over 100M cases. A quotient that does not fit (#DE on x86) keeps the
	 * loop's unspecified result) */
	if (hi < v) { u64 n = ((u64)hi << 32) | lo; *q = (u32)(n / v); *r = (u32)(n % v); return; }
#endif
	for (i = 0; i < 32; i++) {
		u32 top = hi >> 31;
		hi = (hi << 1) | (lo >> 31); lo <<= 1; qq <<= 1;
		if (top || hi >= v) { hi -= v; qq |= 1; }
	}
	*q = qq; *r = hi;
}
XRC_INLINE void xdiv32(u32 *a, u32 *d, u32 v) {
	if (v == 0) return;
	if (*d == 0) { u32 q = *a / v, r = *a % v; *a = q; *d = r; return; }
	xdiv64_32(*d, *a, v, a, d);
}
XRC_INLINE void xidiv32(u32 *a, u32 *d, u32 v_) {
	s32 v = (s32)v_;
	u32 hi = *d, lo = *a, mv, q, r; int neg;
	if (v == 0) return;
	if (hi == (u32)((s32)lo >> 31)) {
		s32 x = (s32)lo;
		if (x == (s32)0x80000000 && v == -1) return;
		*a = (u32)(x / v); *d = (u32)(x % v); return;
	}
	neg = (hi >> 31) != 0;
	if (neg) { lo = ~lo + 1; hi = ~hi + (lo == 0); }
	mv = v < 0 ? (u32)0 - (u32)v : (u32)v;
	xdiv64_32(hi, lo, mv, &q, &r);
	*a = (neg != (v < 0)) ? (u32)0 - q : q;
	*d = neg ? (u32)0 - r : r;
}

/* div/idiv edx:eax as generated code uses them. The 32-bit MSVC builds run the real instruction, so a zero divisor
 * or a quotient overflow raises #DE (EXCEPTION_INT_DIVIDE_BY_ZERO / _OVERFLOW) exactly where the original would;
 * portable uses the helpers above (TODO: raise the guest exception through the platform layer). */
#if defined(_MSC_VER) && (defined(XRC_INGAME) || defined(XRC_CHECK))
#define XRC_DIV(v_) { u32 dv_ = (v_); __asm { mov eax, r_eax } __asm { mov edx, r_edx } __asm { div dv_ } __asm { mov r_eax, eax } __asm { mov r_edx, edx } }
#define XRC_IDIV(v_) { u32 dv_ = (v_); __asm { mov eax, r_eax } __asm { mov edx, r_edx } __asm { idiv dv_ } __asm { mov r_eax, eax } __asm { mov r_edx, edx } }
#else
#define XRC_DIV(v_) xdiv32(&r_eax, &r_edx, (v_))
#define XRC_IDIV(v_) xidiv32(&r_eax, &r_edx, (v_))
#endif

/* ---- sub-register write (the 32-bit home register is read/written whole; 8/16-bit ops touch a slice) ---- */
#define SET8L(reg, v) ((reg) = ((reg) & 0xffffff00u) | ((u32)(v) & 0xffu))
#define SET8H(reg, v) ((reg) = ((reg) & 0xffff00ffu) | (((u32)(v) & 0xffu) << 8))
#define SET16(reg, v) ((reg) = ((reg) & 0xffff0000u) | ((u32)(v) & 0xffffu))
/* GET8H(reg) is (reg>>8)&0xff; low/16-bit reads are plain casts the generator emits inline */

/* ---- lazy condition flags ----
 * Each flag-setting integer op stores its kind, operand size, and up to three values (a, b=operand, r=result) in
 * cc_op/cc_sz/cc_a/cc_b/cc_r; the carry flag lives separately in `cf` so CF-preserving ops (inc/dec, logic that we
 * still want ZF/SF from) leave it alone. xcc(op,sz,a,b,r) returns ZF|SF|OF|PF packed; CF is read from `cf`. A branch
 * or setcc calls xcond(). cmp/test immediately followed by a jcc are emitted as a direct comparison instead.
 */
#define CC_ADD 1
#define CC_SUB 2
#define CC_LOGIC 3 /* and/or/xor/test: CF=OF=0 */
#define CC_INC 4   /* add 1, CF preserved */
#define CC_DEC 5   /* sub 1, CF preserved */
#define CC_SHL 6
#define CC_SHR 7   /* logical right */
#define CC_SAR 8   /* arithmetic right */
#define CC_NEG 9   /* r = -a ; CF = a!=0 (set in cf separately) */
#define CC_IMUL 10 /* CF=OF set when the high half is significant (set in cf) */
#define CC_RAW 11  /* cc_r already holds ZF|SF|OF|PF (fcomi, comiss, sahf) */
#define CC_MUL 12  /* mul/imul: OF = CF = cc_a (the high half is significant); ZF/SF/PF from the low result (as
                    * qemu and current Intel parts compute them; architecturally undefined) */
/* packed result bits of xcc() */
#define XF_ZF 1u
#define XF_SF 2u
#define XF_OF 4u
#define XF_PF 8u
XRC_INLINE u32 xcc_mask(u8 sz) { return sz >= 4 ? 0xffffffffu : (1u << (sz * 8)) - 1u; }
XRC_INLINE u32 xcc_sign(u8 sz) { return 1u << (sz * 8 - 1); }
/* ZF|SF|OF|PF for the stored op (CF handled via `cf`) */
XRC_INLINE u32 xcc(u8 op, u8 sz, u32 a, u32 b, u32 r) {
	u32 m = xcc_mask(sz), s = xcc_sign(sz), rr = r & m, f = 0;
	if (op == CC_RAW) return r;
	if (rr == 0) f |= XF_ZF;
	if (rr & s) f |= XF_SF;
	if (PAR8((u8)rr)) f |= XF_PF;
	switch (op) {
	case CC_ADD: case CC_INC: if ((~(a ^ b) & (a ^ r)) & s) f |= XF_OF; break;
	case CC_SUB: case CC_DEC: if (((a ^ b) & (a ^ r)) & s) f |= XF_OF; break;
	case CC_NEG: if ((a & m) == s) f |= XF_OF; break;
	case CC_MUL: if (a) f |= XF_OF; break;
	/* CC_LOGIC, CC_SHL/SHR/SAR, CC_IMUL: OF either 0 or already folded into cf for our purposes */
	default: break;
	}
	return f;
}
/* pushfd / popfd. The arithmetic flags come from / go to the lazy flags; the rest of EFLAGS (IF, DF, AC, ID, ...)
 * is the guest's in xrc_eflags_sys, so a popfd that flips ID (the CPUID-support test) reads back flipped, and DF
 * (cld / std / popfd) gives the string instructions their direction. */
#define XRC_EFL_ARITH 0x8d5u /* CF PF AF ZF SF OF */
#define XRC_EFL_DF 0x400u    /* the string instructions' direction (cld / std) */
#if defined(XRC_INGAME) || defined(XRC_CHECK)
static u32 xrc_eflags_sys = 0x202u; /* per translation unit: the ID-flag test reads it back, and std / rep movs /
                                    * cld come in the same function (memmove's backward copy) */
#define XRC_EFLSYS xrc_eflags_sys
#else
#define XRC_EFLSYS (c->eflags_sys)
#ifndef XRC_RUNTIME
#define xrc_eflags_sys (c->eflags_sys) /* (the name the translations use: cld / std / rep) */
#endif
#endif
#define xrc_eflags_pack(f_, cf_) xrc_eflags_pack_(XRC_EFLSYS, (f_), (cf_))
#define xrc_eflags_unpack(v_) xrc_eflags_unpack_(&XRC_EFLSYS, (v_))
XRC_INLINE u32 xrc_eflags_pack_(u32 sys, u32 f, u32 cf) {
	return (sys & ~XRC_EFL_ARITH) | 2u | (cf ? 1u : 0u) | ((f & XF_PF) ? 4u : 0u) | ((f & XF_ZF) ? 0x40u : 0u) |
	       ((f & XF_SF) ? 0x80u : 0u) | ((f & XF_OF) ? 0x800u : 0u);
}
/* the ZF|SF|OF|PF of an EFLAGS value (for CC_RAW; CF goes to cf), keeping its system bits */
XRC_INLINE u32 xrc_eflags_unpack_(u32 *sys, u32 v) {
	*sys = (v & ~XRC_EFL_ARITH) | 2u;
	return ((v & 0x40u) ? XF_ZF : 0u) | ((v & 0x80u) ? XF_SF : 0u) | ((v & 0x800u) ? XF_OF : 0u) | ((v & 4u) ? XF_PF : 0u);
}

/* an invalid instruction (ud2, FE /7 ...): #UD. MSVC builds execute a real ud2 (the guest's SEH sees it); portable
 * stops with a report. */
#if defined(XRC_INGAME) || defined(XRC_CHECK)
#define XRC_UD(a_) __asm { ud2 }
#else
void xrc_ud(XCtx *c, u32 addr);
#define XRC_UD(a_) do { xrc_ud(c, (a_)); return; } while (0)
#endif

/* cpuid: one fixed virtual CPU in every build, so the game's feature checks pick the same code paths everywhere --
 * and only paths the translator handles: x87, TSC, CX8, CMOV, FXSR, SSE, SSE2. No MMX, no SSE3 or later (the
 * translator does not translate them; real CPUs all have MMX, but the game's checks gate on SSE / SSE2). One core,
 * one logical processor. Leaf 0 says "GenuineIntel" with max leaf 1; extended leaves are absent. */
XRC_INLINE void xrc_cpuid(u32 *a, u32 *b, u32 *c, u32 *d) {
	u32 leaf = *a;
	if (leaf == 0) {
		*a = 1; *b = 0x756e6547u; *d = 0x49656e69u; *c = 0x6c65746eu; /* "Genu" "ineI" "ntel" */
	} else if (leaf == 1) {
		*a = 0x000006fbu;  /* family 6, model 15, stepping 11 (a Core 2) */
		*b = 0x00010800u;  /* CLFLUSH line 8 qwords, 1 logical processor */
		*c = 0;            /* no SSE3 .. */
		*d = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 8) | (1u << 15) | (1u << 19) | (1u << 24) | (1u << 25) | (1u << 26);
		                   /* FPU TSC MSR CX8 CMOV CLFSH FXSR SSE SSE2 */
#ifdef XRC_CPUID_MMX /* (tools/bink2mp4: Bink looks for MMX before SSE and SSE2, and without it leaves its video decoder off) */
		*d |= 1u << 23;
#endif
	} else if (leaf == 0x80000000u) {
		*a = 0x80000000u; *b = *c = *d = 0;
	} else {
		*a = *b = *c = *d = 0;
	}
}

/* the saturating SIMD integer ops (packs, padds / psubs, pmaddubsw): v clamped to [lo, hi] */
XRC_INLINE s32 xsat(s32 v, s32 lo, s32 hi) { return v < lo ? lo : v > hi ? hi : v; }

/* packed integer SSE2 ops on whole xmm registers (the 66 0F integer instructions): xvi_<mnemonic>(dest, src) -> the
 * new dest, and xvi_<shift>i(dest, n) for the immediate shifts (n a constant). The translator emits these for the
 * 16-byte forms (xrc_fp.odin simd_int_vec_fn; the MMX forms stay lane-wise). On an x86 host with SSE2 (XRC_VEC) each
 * is the instruction itself; elsewhere the lane-wise C the translator wrote inline before 2026-12-11, the same
 * expressions (counts past a lane's width: 0, or the sign for the arithmetic shifts; saturation by xsat). Was ~8-16
 * scalar operations through memory per instruction -- clang does not vectorize them back at -O1 */
#if defined(__GNUC__) || defined(__clang__)
#define XVI_FN static inline __attribute__((always_inline)) X128
#else
#define XVI_FN XRC_INLINE X128
#endif
#ifdef XRC_VEC
#define XVI_V(name_, e_) XVI_FN name_(X128 a, X128 b) { X128 r; (void)a; (void)b; r.vi = (e_); return r; }
XVI_V(xvi_paddb, _mm_add_epi8(a.vi, b.vi))
XVI_V(xvi_paddw, _mm_add_epi16(a.vi, b.vi))
XVI_V(xvi_paddd, _mm_add_epi32(a.vi, b.vi))
XVI_V(xvi_paddq, _mm_add_epi64(a.vi, b.vi))
XVI_V(xvi_psubb, _mm_sub_epi8(a.vi, b.vi))
XVI_V(xvi_psubw, _mm_sub_epi16(a.vi, b.vi))
XVI_V(xvi_psubd, _mm_sub_epi32(a.vi, b.vi))
XVI_V(xvi_psubq, _mm_sub_epi64(a.vi, b.vi))
XVI_V(xvi_paddusb, _mm_adds_epu8(a.vi, b.vi))
XVI_V(xvi_paddusw, _mm_adds_epu16(a.vi, b.vi))
XVI_V(xvi_psubusb, _mm_subs_epu8(a.vi, b.vi))
XVI_V(xvi_psubusw, _mm_subs_epu16(a.vi, b.vi))
XVI_V(xvi_paddsb, _mm_adds_epi8(a.vi, b.vi))
XVI_V(xvi_paddsw, _mm_adds_epi16(a.vi, b.vi))
XVI_V(xvi_psubsb, _mm_subs_epi8(a.vi, b.vi))
XVI_V(xvi_psubsw, _mm_subs_epi16(a.vi, b.vi))
XVI_V(xvi_pminub, _mm_min_epu8(a.vi, b.vi))
XVI_V(xvi_pmaxub, _mm_max_epu8(a.vi, b.vi))
XVI_V(xvi_pminsw, _mm_min_epi16(a.vi, b.vi))
XVI_V(xvi_pmaxsw, _mm_max_epi16(a.vi, b.vi))
XVI_V(xvi_pmullw, _mm_mullo_epi16(a.vi, b.vi))
XVI_V(xvi_pmulhuw, _mm_mulhi_epu16(a.vi, b.vi))
XVI_V(xvi_pmulhw, _mm_mulhi_epi16(a.vi, b.vi))
XVI_V(xvi_pmuludq, _mm_mul_epu32(a.vi, b.vi))
XVI_V(xvi_pmaddwd, _mm_madd_epi16(a.vi, b.vi))
XVI_V(xvi_psadbw, _mm_sad_epu8(a.vi, b.vi))
XVI_V(xvi_pavgb, _mm_avg_epu8(a.vi, b.vi))
XVI_V(xvi_pavgw, _mm_avg_epu16(a.vi, b.vi))
XVI_V(xvi_pcmpeqb, _mm_cmpeq_epi8(a.vi, b.vi))
XVI_V(xvi_pcmpeqw, _mm_cmpeq_epi16(a.vi, b.vi))
XVI_V(xvi_pcmpeqd, _mm_cmpeq_epi32(a.vi, b.vi))
XVI_V(xvi_pcmpgtb, _mm_cmpgt_epi8(a.vi, b.vi))
XVI_V(xvi_pcmpgtw, _mm_cmpgt_epi16(a.vi, b.vi))
XVI_V(xvi_pcmpgtd, _mm_cmpgt_epi32(a.vi, b.vi))
XVI_V(xvi_packsswb, _mm_packs_epi16(a.vi, b.vi))
XVI_V(xvi_packuswb, _mm_packus_epi16(a.vi, b.vi))
XVI_V(xvi_packssdw, _mm_packs_epi32(a.vi, b.vi))
XVI_V(xvi_punpcklbw, _mm_unpacklo_epi8(a.vi, b.vi))
XVI_V(xvi_punpckhbw, _mm_unpackhi_epi8(a.vi, b.vi))
XVI_V(xvi_punpcklwd, _mm_unpacklo_epi16(a.vi, b.vi))
XVI_V(xvi_punpckhwd, _mm_unpackhi_epi16(a.vi, b.vi))
XVI_V(xvi_punpckldq, _mm_unpacklo_epi32(a.vi, b.vi))
XVI_V(xvi_punpckhdq, _mm_unpackhi_epi32(a.vi, b.vi))
XVI_V(xvi_punpcklqdq, _mm_unpacklo_epi64(a.vi, b.vi))
XVI_V(xvi_punpckhqdq, _mm_unpackhi_epi64(a.vi, b.vi))
XVI_V(xvi_pand, _mm_and_si128(a.vi, b.vi))
XVI_V(xvi_pandn, _mm_andnot_si128(a.vi, b.vi))
XVI_V(xvi_por, _mm_or_si128(a.vi, b.vi))
XVI_V(xvi_pxor, _mm_xor_si128(a.vi, b.vi))
/* (by a register: the count is the source's low quadword, as the instruction reads it) */
XVI_V(xvi_psrlw, _mm_srl_epi16(a.vi, b.vi))
XVI_V(xvi_psrld, _mm_srl_epi32(a.vi, b.vi))
XVI_V(xvi_psrlq, _mm_srl_epi64(a.vi, b.vi))
XVI_V(xvi_psraw, _mm_sra_epi16(a.vi, b.vi))
XVI_V(xvi_psrad, _mm_sra_epi32(a.vi, b.vi))
XVI_V(xvi_psllw, _mm_sll_epi16(a.vi, b.vi))
XVI_V(xvi_pslld, _mm_sll_epi32(a.vi, b.vi))
XVI_V(xvi_psllq, _mm_sll_epi64(a.vi, b.vi))
/* (by an immediate n, 0..255: the count register form with n in it -- the same results as the immediate form) */
#define XVI_VI(name_, f_) XVI_FN name_(X128 a, u32 n) { X128 r; r.vi = f_(a.vi, _mm_cvtsi32_si128((int)n)); return r; }
XVI_VI(xvi_psrlwi, _mm_srl_epi16)
XVI_VI(xvi_psrldi, _mm_srl_epi32)
XVI_VI(xvi_psrlqi, _mm_srl_epi64)
XVI_VI(xvi_psrawi, _mm_sra_epi16)
XVI_VI(xvi_psradi, _mm_sra_epi32)
XVI_VI(xvi_psllwi, _mm_sll_epi16)
XVI_VI(xvi_pslldi, _mm_sll_epi32)
XVI_VI(xvi_psllqi, _mm_sll_epi64)
/* (whole-register byte shifts: n must be a constant expression -- the translator writes a literal) */
#define XVI_PSRLDQ(a_, n_) __extension__({ X128 r_; r_.vi = (n_) > 15 ? _mm_setzero_si128() : _mm_srli_si128((a_).vi, (n_) & 15); r_; })
#define XVI_PSLLDQ(a_, n_) __extension__({ X128 r_; r_.vi = (n_) > 15 ? _mm_setzero_si128() : _mm_slli_si128((a_).vi, (n_) & 15); r_; })
#elif defined(XRC_GVEC_NEON)
/* ARM64: NEON (each again the instruction's exact result; checked against the lane-wise C, 2026-12-11) */
#include <arm_neon.h>
#define XN_U8(x_) vreinterpretq_u8_u32((uint32x4_t)(x_).gu)
#define XN_S8(x_) vreinterpretq_s8_u32((uint32x4_t)(x_).gu)
#define XN_U16(x_) vreinterpretq_u16_u32((uint32x4_t)(x_).gu)
#define XN_S16(x_) vreinterpretq_s16_u32((uint32x4_t)(x_).gu)
#define XN_U32(x_) ((uint32x4_t)(x_).gu)
#define XN_S32(x_) vreinterpretq_s32_u32((uint32x4_t)(x_).gu)
#define XN_U64(x_) vreinterpretq_u64_u32((uint32x4_t)(x_).gu)
#define XN_S64(x_) vreinterpretq_s64_u32((uint32x4_t)(x_).gu)
#define XN_RU32_u32(v_) (v_)
#define XN_RU32_u8 vreinterpretq_u32_u8
#define XN_RU32_s8 vreinterpretq_u32_s8
#define XN_RU32_u16 vreinterpretq_u32_u16
#define XN_RU32_s16 vreinterpretq_u32_s16
#define XN_RU32_s32 vreinterpretq_u32_s32
#define XN_RU32_u64 vreinterpretq_u32_u64
#define XVI_N(name_, ty_, e_) XVI_FN name_(X128 a, X128 b) { X128 r; (void)a; (void)b; r.gu = (xg_u4)XN_RU32_##ty_(e_); return r; }
XVI_N(xvi_paddb, u8, vaddq_u8(XN_U8(a), XN_U8(b)))
XVI_N(xvi_paddw, u16, vaddq_u16(XN_U16(a), XN_U16(b)))
XVI_N(xvi_paddd, u32, vaddq_u32(XN_U32(a), XN_U32(b)))
XVI_N(xvi_paddq, u64, vaddq_u64(XN_U64(a), XN_U64(b)))
XVI_N(xvi_psubb, u8, vsubq_u8(XN_U8(a), XN_U8(b)))
XVI_N(xvi_psubw, u16, vsubq_u16(XN_U16(a), XN_U16(b)))
XVI_N(xvi_psubd, u32, vsubq_u32(XN_U32(a), XN_U32(b)))
XVI_N(xvi_psubq, u64, vsubq_u64(XN_U64(a), XN_U64(b)))
XVI_N(xvi_paddusb, u8, vqaddq_u8(XN_U8(a), XN_U8(b)))
XVI_N(xvi_paddusw, u16, vqaddq_u16(XN_U16(a), XN_U16(b)))
XVI_N(xvi_psubusb, u8, vqsubq_u8(XN_U8(a), XN_U8(b)))
XVI_N(xvi_psubusw, u16, vqsubq_u16(XN_U16(a), XN_U16(b)))
XVI_N(xvi_paddsb, s8, vqaddq_s8(XN_S8(a), XN_S8(b)))
XVI_N(xvi_paddsw, s16, vqaddq_s16(XN_S16(a), XN_S16(b)))
XVI_N(xvi_psubsb, s8, vqsubq_s8(XN_S8(a), XN_S8(b)))
XVI_N(xvi_psubsw, s16, vqsubq_s16(XN_S16(a), XN_S16(b)))
XVI_N(xvi_pminub, u8, vminq_u8(XN_U8(a), XN_U8(b)))
XVI_N(xvi_pmaxub, u8, vmaxq_u8(XN_U8(a), XN_U8(b)))
XVI_N(xvi_pminsw, s16, vminq_s16(XN_S16(a), XN_S16(b)))
XVI_N(xvi_pmaxsw, s16, vmaxq_s16(XN_S16(a), XN_S16(b)))
XVI_N(xvi_pmullw, u16, vmulq_u16(XN_U16(a), XN_U16(b)))
/* (the high halves of the 32-bit products: their odd 16-bit elements) */
XVI_N(xvi_pmulhuw, u16, vuzp2q_u16(vreinterpretq_u16_u32(vmull_u16(vget_low_u16(XN_U16(a)), vget_low_u16(XN_U16(b)))),
	vreinterpretq_u16_u32(vmull_high_u16(XN_U16(a), XN_U16(b)))))
XVI_N(xvi_pmulhw, s16, vuzp2q_s16(vreinterpretq_s16_s32(vmull_s16(vget_low_s16(XN_S16(a)), vget_low_s16(XN_S16(b)))),
	vreinterpretq_s16_s32(vmull_high_s16(XN_S16(a), XN_S16(b)))))
XVI_N(xvi_pmuludq, u64, vmull_u32(vmovn_u64(XN_U64(a)), vmovn_u64(XN_U64(b))))
XVI_N(xvi_pmaddwd, s32, vpaddq_s32(vmull_s16(vget_low_s16(XN_S16(a)), vget_low_s16(XN_S16(b))), vmull_high_s16(XN_S16(a), XN_S16(b))))
XVI_N(xvi_psadbw, u64, vpaddlq_u32(vpaddlq_u16(vpaddlq_u8(vabdq_u8(XN_U8(a), XN_U8(b))))))
XVI_N(xvi_pavgb, u8, vrhaddq_u8(XN_U8(a), XN_U8(b)))
XVI_N(xvi_pavgw, u16, vrhaddq_u16(XN_U16(a), XN_U16(b)))
XVI_N(xvi_pcmpeqb, u8, vceqq_u8(XN_U8(a), XN_U8(b)))
XVI_N(xvi_pcmpeqw, u16, vceqq_u16(XN_U16(a), XN_U16(b)))
XVI_N(xvi_pcmpeqd, u32, vceqq_u32(XN_U32(a), XN_U32(b)))
XVI_N(xvi_pcmpgtb, u8, vcgtq_s8(XN_S8(a), XN_S8(b)))
XVI_N(xvi_pcmpgtw, u16, vcgtq_s16(XN_S16(a), XN_S16(b)))
XVI_N(xvi_pcmpgtd, u32, vcgtq_s32(XN_S32(a), XN_S32(b)))
XVI_N(xvi_packsswb, s8, vcombine_s8(vqmovn_s16(XN_S16(a)), vqmovn_s16(XN_S16(b))))
XVI_N(xvi_packuswb, u8, vcombine_u8(vqmovun_s16(XN_S16(a)), vqmovun_s16(XN_S16(b))))
XVI_N(xvi_packssdw, s16, vcombine_s16(vqmovn_s32(XN_S32(a)), vqmovn_s32(XN_S32(b))))
XVI_N(xvi_punpcklbw, u8, vzip1q_u8(XN_U8(a), XN_U8(b)))
XVI_N(xvi_punpckhbw, u8, vzip2q_u8(XN_U8(a), XN_U8(b)))
XVI_N(xvi_punpcklwd, u16, vzip1q_u16(XN_U16(a), XN_U16(b)))
XVI_N(xvi_punpckhwd, u16, vzip2q_u16(XN_U16(a), XN_U16(b)))
XVI_N(xvi_punpckldq, u32, vzip1q_u32(XN_U32(a), XN_U32(b)))
XVI_N(xvi_punpckhdq, u32, vzip2q_u32(XN_U32(a), XN_U32(b)))
XVI_N(xvi_punpcklqdq, u64, vzip1q_u64(XN_U64(a), XN_U64(b)))
XVI_N(xvi_punpckhqdq, u64, vzip2q_u64(XN_U64(a), XN_U64(b)))
XVI_N(xvi_pand, u32, vandq_u32(XN_U32(a), XN_U32(b)))
XVI_N(xvi_pandn, u32, vbicq_u32(XN_U32(b), XN_U32(a)))
XVI_N(xvi_por, u32, vorrq_u32(XN_U32(a), XN_U32(b)))
XVI_N(xvi_pxor, u32, veorq_u32(XN_U32(a), XN_U32(b)))
XVI_N(xvi_pshufb, u8, vqtbl1q_u8(XN_U8(a), vandq_u8(XN_U8(b), vdupq_n_u8(0x8f)))) /* (bit 7: an index >= 16, 0) */
/* pmaddubsw: unsigned bytes of a times signed bytes of b (each product fits s16), adjacent pairs added saturating */
XVI_FN xvi_pmaddubsw(X128 a, X128 b) {
	int16x8_t lo = vmulq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(XN_U8(a)))), vmovl_s8(vget_low_s8(XN_S8(b))));
	int16x8_t hi = vmulq_s16(vreinterpretq_s16_u16(vmovl_high_u8(XN_U8(a))), vmovl_high_s8(XN_S8(b)));
	X128 r; r.gu = (xg_u4)vreinterpretq_u32_s16(vqaddq_s16(vuzp1q_s16(lo, hi), vuzp2q_s16(lo, hi))); return r;
}
/* shifts: by a count n (u64; the instruction's whole source quadword) -- past the width 0, or the sign */
XVI_FN xvi_psrlwi(X128 a, u32 n) { X128 r; r.gu = n > 15 ? (xg_u4){0, 0, 0, 0} : (xg_u4)vreinterpretq_u32_u16(vshlq_u16(XN_U16(a), vdupq_n_s16(-(s16)n))); return r; }
XVI_FN xvi_psrldi(X128 a, u32 n) { X128 r; r.gu = n > 31 ? (xg_u4){0, 0, 0, 0} : (xg_u4)vshlq_u32(XN_U32(a), vdupq_n_s32(-(s32)n)); return r; }
XVI_FN xvi_psrlqi(X128 a, u32 n) { X128 r; r.gu = n > 63 ? (xg_u4){0, 0, 0, 0} : (xg_u4)vreinterpretq_u32_u64(vshlq_u64(XN_U64(a), vdupq_n_s64(-(s64)n))); return r; }
XVI_FN xvi_psrawi(X128 a, u32 n) { X128 r; r.gu = (xg_u4)vreinterpretq_u32_s16(vshlq_s16(XN_S16(a), vdupq_n_s16(-(s16)(n > 15 ? 15 : n)))); return r; }
XVI_FN xvi_psradi(X128 a, u32 n) { X128 r; r.gu = (xg_u4)vreinterpretq_u32_s32(vshlq_s32(XN_S32(a), vdupq_n_s32(-(s32)(n > 31 ? 31 : n)))); return r; }
XVI_FN xvi_psllwi(X128 a, u32 n) { X128 r; r.gu = n > 15 ? (xg_u4){0, 0, 0, 0} : (xg_u4)vreinterpretq_u32_u16(vshlq_u16(XN_U16(a), vdupq_n_s16((s16)n))); return r; }
XVI_FN xvi_pslldi(X128 a, u32 n) { X128 r; r.gu = n > 31 ? (xg_u4){0, 0, 0, 0} : (xg_u4)vshlq_u32(XN_U32(a), vdupq_n_s32((s32)n)); return r; }
XVI_FN xvi_psllqi(X128 a, u32 n) { X128 r; r.gu = n > 63 ? (xg_u4){0, 0, 0, 0} : (xg_u4)vreinterpretq_u32_u64(vshlq_u64(XN_U64(a), vdupq_n_s64((s64)n))); return r; }
#define XVI_NC(name_, f_, w_) XVI_FN name_(X128 a, X128 b) { return f_(a, b.q[0] > (w_) ? (w_) + 1u : (u32)b.q[0]); }
XVI_NC(xvi_psrlw, xvi_psrlwi, 15)
XVI_NC(xvi_psrld, xvi_psrldi, 31)
XVI_NC(xvi_psrlq, xvi_psrlqi, 63)
XVI_NC(xvi_psraw, xvi_psrawi, 15)
XVI_NC(xvi_psrad, xvi_psradi, 31)
XVI_NC(xvi_psllw, xvi_psllwi, 15)
XVI_NC(xvi_pslld, xvi_pslldi, 31)
XVI_NC(xvi_psllq, xvi_psllqi, 63)
/* (literal n: vext's immediate) */
#define XVI_PSRLDQ(a_, n_) __extension__({ X128 r_; r_.gu = (n_) > 15 ? (xg_u4){0, 0, 0, 0} : (xg_u4)vreinterpretq_u32_u8(vextq_u8(XN_U8(a_), vdupq_n_u8(0), (n_) & 15)); r_; })
#define XVI_PSLLDQ(a_, n_) __extension__({ X128 r_; r_.gu = (n_) == 0 ? (a_).gu : (n_) > 15 ? (xg_u4){0, 0, 0, 0} : (xg_u4)vreinterpretq_u32_u8(vextq_u8(vdupq_n_u8(0), XN_U8(a_), (16 - (n_)) & 15)); r_; })
typedef unsigned short xg_w8_ __attribute__((vector_size(16)));
#define XVI_PSHUFD(a_, k_) __extension__({ X128 r_; r_.gu = __builtin_shufflevector((a_).gu, (a_).gu, (k_) & 3, ((k_) >> 2) & 3, ((k_) >> 4) & 3, ((k_) >> 6) & 3); r_; })
#define XVI_PSHUFLW(a_, k_) __extension__({ X128 r_; r_.gu = (xg_u4)__builtin_shufflevector((xg_w8_)(a_).gu, (xg_w8_)(a_).gu, (k_) & 3, ((k_) >> 2) & 3, ((k_) >> 4) & 3, ((k_) >> 6) & 3, 4, 5, 6, 7); r_; })
#define XVI_PSHUFHW(a_, k_) __extension__({ X128 r_; r_.gu = (xg_u4)__builtin_shufflevector((xg_w8_)(a_).gu, (xg_w8_)(a_).gu, 0, 1, 2, 3, 4 + ((k_) & 3), 4 + (((k_) >> 2) & 3), 4 + (((k_) >> 4) & 3), 4 + (((k_) >> 6) & 3)); r_; })
#else
/* lane-wise: r starts as a (the lanes an op writes are all of them); A(i) / B(i) a lane of view v */
#define XVI_L(name_, n_, e_) XVI_FN name_(X128 a, X128 b) { X128 r = a; int i; (void)b; for (i = 0; i < (n_); i++) { e_; } return r; }
XVI_L(xvi_paddb, 16, r.b[i] = (u8)(a.b[i] + b.b[i]))
XVI_L(xvi_paddw, 8, r.w[i] = (u16)(a.w[i] + b.w[i]))
XVI_L(xvi_paddd, 4, r.u[i] = a.u[i] + b.u[i])
XVI_L(xvi_paddq, 2, r.q[i] = a.q[i] + b.q[i])
XVI_L(xvi_psubb, 16, r.b[i] = (u8)(a.b[i] - b.b[i]))
XVI_L(xvi_psubw, 8, r.w[i] = (u16)(a.w[i] - b.w[i]))
XVI_L(xvi_psubd, 4, r.u[i] = a.u[i] - b.u[i])
XVI_L(xvi_psubq, 2, r.q[i] = a.q[i] - b.q[i])
XVI_L(xvi_paddusb, 16, r.b[i] = (u8)xsat((s32)a.b[i] + b.b[i], 0, 255))
XVI_L(xvi_paddusw, 8, r.w[i] = (u16)xsat((s32)a.w[i] + b.w[i], 0, 65535))
XVI_L(xvi_psubusb, 16, r.b[i] = (u8)(a.b[i] > b.b[i] ? a.b[i] - b.b[i] : 0))
XVI_L(xvi_psubusw, 8, r.w[i] = (u16)(a.w[i] > b.w[i] ? a.w[i] - b.w[i] : 0))
XVI_L(xvi_paddsb, 16, r.b[i] = (u8)xsat((s32)(s8)a.b[i] + (s8)b.b[i], -128, 127))
XVI_L(xvi_paddsw, 8, r.w[i] = (u16)xsat((s32)a.sw[i] + b.sw[i], -32768, 32767))
XVI_L(xvi_psubsb, 16, r.b[i] = (u8)xsat((s32)(s8)a.b[i] - (s8)b.b[i], -128, 127))
XVI_L(xvi_psubsw, 8, r.w[i] = (u16)xsat((s32)a.sw[i] - b.sw[i], -32768, 32767))
XVI_L(xvi_pminub, 16, r.b[i] = a.b[i] < b.b[i] ? a.b[i] : b.b[i])
XVI_L(xvi_pmaxub, 16, r.b[i] = a.b[i] > b.b[i] ? a.b[i] : b.b[i])
XVI_L(xvi_pminsw, 8, r.sw[i] = a.sw[i] < b.sw[i] ? a.sw[i] : b.sw[i])
XVI_L(xvi_pmaxsw, 8, r.sw[i] = a.sw[i] > b.sw[i] ? a.sw[i] : b.sw[i])
XVI_L(xvi_pmullw, 8, r.w[i] = (u16)((u32)a.w[i] * b.w[i]))
XVI_L(xvi_pmulhuw, 8, r.w[i] = (u16)(((u32)a.w[i] * b.w[i]) >> 16))
XVI_L(xvi_pmulhw, 8, r.w[i] = (u16)((u32)((s32)a.sw[i] * b.sw[i]) >> 16))
XVI_L(xvi_pmuludq, 2, r.q[i] = (u64)a.u[2 * i] * b.u[2 * i])
XVI_L(xvi_pmaddwd, 4, r.u[i] = (u32)((s32)a.sw[2 * i] * b.sw[2 * i]) + (u32)((s32)a.sw[2 * i + 1] * b.sw[2 * i + 1]))
XVI_L(xvi_psadbw, 2, { u32 s_ = 0; int j; for (j = 8 * i; j < 8 * i + 8; j++) s_ += a.b[j] > b.b[j] ? a.b[j] - b.b[j] : b.b[j] - a.b[j]; r.q[i] = s_; })
XVI_L(xvi_pavgb, 16, r.b[i] = (u8)(((u32)a.b[i] + b.b[i] + 1) >> 1))
XVI_L(xvi_pavgw, 8, r.w[i] = (u16)(((u32)a.w[i] + b.w[i] + 1) >> 1))
XVI_L(xvi_pcmpeqb, 16, r.b[i] = a.b[i] == b.b[i] ? 0xffu : 0u)
XVI_L(xvi_pcmpeqw, 8, r.w[i] = a.w[i] == b.w[i] ? 0xffffu : 0u)
XVI_L(xvi_pcmpeqd, 4, r.u[i] = a.u[i] == b.u[i] ? 0xffffffffu : 0u)
XVI_L(xvi_pcmpgtb, 16, r.b[i] = (s8)a.b[i] > (s8)b.b[i] ? 0xffu : 0u)
XVI_L(xvi_pcmpgtw, 8, r.w[i] = a.sw[i] > b.sw[i] ? 0xffffu : 0u)
XVI_L(xvi_pcmpgtd, 4, r.u[i] = a.s[i] > b.s[i] ? 0xffffffffu : 0u)
XVI_L(xvi_packsswb, 8, { r.b[i] = (u8)xsat(a.sw[i], -128, 127); r.b[8 + i] = (u8)xsat(b.sw[i], -128, 127); })
XVI_L(xvi_packuswb, 8, { r.b[i] = (u8)xsat(a.sw[i], 0, 255); r.b[8 + i] = (u8)xsat(b.sw[i], 0, 255); })
XVI_L(xvi_packssdw, 4, { r.w[i] = (u16)xsat(a.s[i], -32768, 32767); r.w[4 + i] = (u16)xsat(b.s[i], -32768, 32767); })
XVI_L(xvi_punpcklbw, 8, { r.b[2 * i] = a.b[i]; r.b[2 * i + 1] = b.b[i]; })
XVI_L(xvi_punpckhbw, 8, { r.b[2 * i] = a.b[8 + i]; r.b[2 * i + 1] = b.b[8 + i]; })
XVI_L(xvi_punpcklwd, 4, { r.w[2 * i] = a.w[i]; r.w[2 * i + 1] = b.w[i]; })
XVI_L(xvi_punpckhwd, 4, { r.w[2 * i] = a.w[4 + i]; r.w[2 * i + 1] = b.w[4 + i]; })
XVI_L(xvi_punpckldq, 2, { r.u[2 * i] = a.u[i]; r.u[2 * i + 1] = b.u[i]; })
XVI_L(xvi_punpckhdq, 2, { r.u[2 * i] = a.u[2 + i]; r.u[2 * i + 1] = b.u[2 + i]; })
XVI_L(xvi_punpcklqdq, 1, { r.q[0] = a.q[0]; r.q[1] = b.q[0]; })
XVI_L(xvi_punpckhqdq, 1, { r.q[0] = a.q[1]; r.q[1] = b.q[1]; })
XVI_L(xvi_pand, 2, r.q[i] = a.q[i] & b.q[i])
XVI_L(xvi_pandn, 2, r.q[i] = ~a.q[i] & b.q[i])
XVI_L(xvi_por, 2, r.q[i] = a.q[i] | b.q[i])
XVI_L(xvi_pxor, 2, r.q[i] = a.q[i] ^ b.q[i])
XVI_L(xvi_psrlw, 8, r.w[i] = (u16)(b.q[0] > 15 ? 0 : (u32)a.w[i] >> b.q[0]))
XVI_L(xvi_psrld, 4, r.u[i] = b.q[0] > 31 ? 0 : a.u[i] >> b.q[0])
XVI_L(xvi_psrlq, 2, r.q[i] = xsh64r(a.q[i], b.q[0] > 63 ? 64u : (u32)b.q[0]))
XVI_L(xvi_psraw, 8, r.sw[i] = (s16)((s32)a.sw[i] >> (b.q[0] > 15 ? 15 : (u32)b.q[0])))
XVI_L(xvi_psrad, 4, r.s[i] = a.s[i] >> (b.q[0] > 31 ? 31 : (u32)b.q[0]))
XVI_L(xvi_psllw, 8, r.w[i] = (u16)(b.q[0] > 15 ? 0 : (u32)a.w[i] << b.q[0]))
XVI_L(xvi_pslld, 4, r.u[i] = b.q[0] > 31 ? 0 : a.u[i] << b.q[0])
XVI_L(xvi_psllq, 2, r.q[i] = xsh64l(a.q[i], b.q[0] > 63 ? 64u : (u32)b.q[0]))
#define XVI_LI(name_, n_, e_) XVI_FN name_(X128 a, u32 n) { X128 r = a; int i; for (i = 0; i < (n_); i++) { e_; } return r; }
XVI_LI(xvi_psrlwi, 8, r.w[i] = n > 15 ? 0 : (u16)((u32)a.w[i] >> n))
XVI_LI(xvi_psrldi, 4, r.u[i] = n > 31 ? 0 : a.u[i] >> n)
XVI_LI(xvi_psrlqi, 2, r.q[i] = xsh64r(a.q[i], n > 64 ? 64u : n))
XVI_LI(xvi_psrawi, 8, r.sw[i] = (s16)((s32)a.sw[i] >> (n > 15 ? 15 : n)))
XVI_LI(xvi_psradi, 4, r.s[i] = a.s[i] >> (n > 31 ? 31 : n))
XVI_LI(xvi_psllwi, 8, r.w[i] = n > 15 ? 0 : (u16)((u32)a.w[i] << n))
XVI_LI(xvi_pslldi, 4, r.u[i] = n > 31 ? 0 : a.u[i] << n)
XVI_LI(xvi_psllqi, 2, r.q[i] = xsh64l(a.q[i], n > 64 ? 64u : n))
XVI_FN xvi_psrldq_(X128 a, u32 n) { X128 r; int i; for (i = 0; i < 16; i++) r.b[i] = n + (u32)i < 16u ? a.b[n + (u32)i] : 0; return r; }
XVI_FN xvi_pslldq_(X128 a, u32 n) { X128 r; int i; for (i = 0; i < 16; i++) r.b[i] = (u32)i >= n ? a.b[(u32)i - n] : 0; return r; }
#define XVI_PSRLDQ(a_, n_) xvi_psrldq_((a_), (u32)(n_))
#define XVI_PSLLDQ(a_, n_) xvi_pslldq_((a_), (u32)(n_))
#endif
/* pshufd / pshuflw / pshufhw by a literal imm8 k_ (the translator writes the number) */
#ifdef XRC_VEC
#define XVI_PSHUFD(a_, k_) __extension__({ X128 r_; r_.vi = _mm_shuffle_epi32((a_).vi, (k_) & 255); r_; })
#define XVI_PSHUFLW(a_, k_) __extension__({ X128 r_; r_.vi = _mm_shufflelo_epi16((a_).vi, (k_) & 255); r_; })
#define XVI_PSHUFHW(a_, k_) __extension__({ X128 r_; r_.vi = _mm_shufflehi_epi16((a_).vi, (k_) & 255); r_; })
#elif !defined(XRC_GVEC_NEON)
XVI_FN xvi_pshufd_(X128 a, u32 k) { X128 r; int i; for (i = 0; i < 4; i++) r.u[i] = a.u[(k >> (2 * i)) & 3]; return r; }
XVI_FN xvi_pshuflw_(X128 a, u32 k) { X128 r = a; int i; for (i = 0; i < 4; i++) r.w[i] = a.w[(k >> (2 * i)) & 3]; return r; }
XVI_FN xvi_pshufhw_(X128 a, u32 k) { X128 r = a; int i; for (i = 0; i < 4; i++) r.w[4 + i] = a.w[4 + ((k >> (2 * i)) & 3)]; return r; }
#define XVI_PSHUFD(a_, k_) xvi_pshufd_((a_), (u32)(k_))
#define XVI_PSHUFLW(a_, k_) xvi_pshuflw_((a_), (u32)(k_))
#define XVI_PSHUFHW(a_, k_) xvi_pshufhw_((a_), (u32)(k_))
#endif
/* SSSE3 pshufb / pmaddubsw (xmm): the instruction where the host has SSSE3, else lane-wise */
#if defined(XRC_VEC) && defined(__SSSE3__)
#include <tmmintrin.h>
XVI_V(xvi_pshufb, _mm_shuffle_epi8(a.vi, b.vi))
XVI_V(xvi_pmaddubsw, _mm_maddubs_epi16(a.vi, b.vi))
#elif !defined(XRC_GVEC_NEON)
XVI_FN xvi_pshufb(X128 a, X128 b) { X128 r; int i; for (i = 0; i < 16; i++) r.b[i] = (b.b[i] & 0x80u) ? 0 : a.b[b.b[i] & 15u]; return r; }
XVI_FN xvi_pmaddubsw(X128 a, X128 b) { X128 r; int i; for (i = 0; i < 8; i++) r.w[i] = (u16)xsat((s32)a.b[2 * i] * (s8)b.b[2 * i] + (s32)a.b[2 * i + 1] * (s8)b.b[2 * i + 1], -32768, 32767); return r; }
#endif
/* pmovmskb / movmskps / movmskpd: the lanes' sign bits as a number (pcmpeqb + pmovmskb: the CRT's SSE2 strlen,
 * memchr, strchr loops) */
#ifdef XRC_VEC
XRC_INLINE u32 xvi_pmovmskb(X128 a) { return (u32)_mm_movemask_epi8(a.vi); }
XRC_INLINE u32 xvi_movmskps(X128 a) { return (u32)_mm_movemask_ps(a.v); }
XRC_INLINE u32 xvi_movmskpd(X128 a) { return (u32)_mm_movemask_pd(_mm_castsi128_pd(a.vi)); }
#elif defined(XRC_GVEC_NEON)
XRC_INLINE u32 xvi_pmovmskb(X128 a) {
	static const int8_t sh_[16] = {0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7};
	uint8x16_t b_ = vshlq_u8(vshrq_n_u8(XN_U8(a), 7), vld1q_s8(sh_));
	return (u32)vaddv_u8(vget_low_u8(b_)) | (u32)vaddv_u8(vget_high_u8(b_)) << 8;
}
XRC_INLINE u32 xvi_movmskps(X128 a) {
	static const int32_t sh_[4] = {0, 1, 2, 3};
	return vaddvq_u32(vshlq_u32(vshrq_n_u32(XN_U32(a), 31), vld1q_s32(sh_)));
}
XRC_INLINE u32 xvi_movmskpd(X128 a) { return (u32)(a.q[0] >> 63) | (u32)(a.q[1] >> 63) << 1; }
#else
XRC_INLINE u32 xvi_pmovmskb(X128 a) { u32 r = 0; int i; for (i = 0; i < 16; i++) r |= ((u32)a.b[i] >> 7) << i; return r; }
XRC_INLINE u32 xvi_movmskps(X128 a) { return (a.u[0] >> 31) | (a.u[1] >> 31) << 1 | (a.u[2] >> 31) << 2 | (a.u[3] >> 31) << 3; }
XRC_INLINE u32 xvi_movmskpd(X128 a) { return (a.u[1] >> 31) | (a.u[3] >> 31) << 1; }
#endif
/* rdtsc: the host's time-stamp counter on an x86 host, elsewhere a counter that only goes up (code reads it for
 * timings and as a seed) */
XRC_INLINE u64 xrc_rdtsc(void) {
#if defined(__x86_64__) || defined(__i386__)
	return __builtin_ia32_rdtsc();
#elif defined(__aarch64__)
	/* (ARM64: the generic timer -- every core's, Apple's, Linux's, user-readable -- at a 3 GHz rate like an x86 TSC.
	 * Was a counter per source file going up 1000 a call, not with time: code timing a wait with it saw no time pass
	 * or jumps -- a livelock on macOS / iOS, 2026-12-01) */
	u64 v, f;
	__asm__ __volatile__("isb\n\tmrs %0, cntvct_el0" : "=r"(v) :: "memory");
	__asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(f));
	return f ? (u64)((unsigned __int128)v * 3000000000ull / f) : v;
#else
	static u64 t;
	return t += 1000;
#endif
}

/* carry produced by add/sub/neg (shifts set cf inline) */
XRC_INLINE u32 xcf_add(u8 sz, u32 a, u32 r) { return (r & xcc_mask(sz)) < (a & xcc_mask(sz)); }
XRC_INLINE u32 xcf_sub(u8 sz, u32 a, u32 b) { return (a & xcc_mask(sz)) < (b & xcc_mask(sz)); }
/* carry out of adc / borrow out of sbb, with carry-in c */
XRC_INLINE u32 xcf_adc(u8 sz, u32 a, u32 b, u32 c) { u32 m = xcc_mask(sz); a &= m; b &= m; return c ? ((a + b + 1) & m) <= a : ((a + b) & m) < a; }
XRC_INLINE u32 xcf_sbb(u8 sz, u32 a, u32 b, u32 c) { u32 m = xcc_mask(sz); a &= m; b &= m; return c ? a <= b : a < b; }
/* x86 condition codes 0..15 (tttn): O NO B AE E NE BE A S NS P NP L GE LE G */
XRC_INLINE int xcond(int cc, u32 cf, u32 f) {
	int zf = (f & XF_ZF) != 0, sf = (f & XF_SF) != 0, of = (f & XF_OF) != 0, pf = (f & XF_PF) != 0, c = cf != 0;
	switch (cc) {
	case 0: return of;              case 1: return !of;
	case 2: return c;               case 3: return !c;
	case 4: return zf;              case 5: return !zf;
	case 6: return c || zf;         case 7: return !(c || zf);
	case 8: return sf;              case 9: return !sf;
	case 10: return pf;             case 11: return !pf;
	case 12: return sf != of;       case 13: return sf == of;
	case 14: return zf || (sf != of); case 15: return !(zf || (sf != of));
	}
	return 0;
}

/* a translation made with XRC_FL_VERIFY=1 (tools/ff/xrc_flags.odin): each condition evaluated the flag plan's way
 * (n) and the old way (o); a difference is reported (xrc_rt.c), the old one is used */
void xrc_flbad(u32 addr);
XRC_INLINE int xrc_flchk(u32 addr, int n, int o) {
	if ((n != 0) != (o != 0)) xrc_flbad(addr);
	return o;
}

/* fcomi/fucomi/comiss/ucomiss/comisd/ucomisd: ZF PF CF = 000 a>b, 001 a<b, 100 a==b, 111 unordered; OF=SF=0 */
#define XFCOMI(a_, b_) { double xa_ = (a_), xb_ = (b_); cc_op = CC_RAW; \
	XRC_PROBE(1, (u64_of(xa_) << 1) == 0xffe0000000000000ull || (u64_of(xb_) << 1) == 0xffe0000000000000ull); \
	if (xrc_isnan(xa_) || xrc_isnan(xb_)) { cc_r = XF_ZF | XF_PF; cf = 1; } \
	else { cc_r = xa_ > xb_ ? 0u : xa_ < xb_ ? 0u : XF_ZF; cf = xa_ < xb_; } }
/* the same compare fused into its readers (tools/ff/xrc_flags.odin: cc_fa / cc_fb): unordered, by bits (the pages
 * are built with finite math), and XFCOMI's probe */
#if defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__ == 0 && defined(__GNUC__)
XRC_INLINE int xfc_un(double a, double b) { return __builtin_isunordered(a, b); }
#else
XRC_INLINE int xfc_un(double a, double b) { return xrc_isnan(a) || xrc_isnan(b); }
#endif
#define XFC_PROBE(a_, b_) XRC_PROBE(1, (u64_of(a_) << 1) == 0xffe0000000000000ull || (u64_of(b_) << 1) == 0xffe0000000000000ull)

/* ---- trimmed register syncs (xrc_translator x_sync_plan) ----
 * Which guest registers a call or a return stores to XCtx (x_sm_: the ones the function changed since XCtx last had
 * them -- the others are there already) and which a call reloads after (x_fm_: the ones read before the next write or
 * call -- the others' locals are stale until then, never stored). Bits: 1 eax, 2 ecx, 4 edx, 8 ebx, 0x10 ebp,
 * 0x20 esi, 0x40 edi; esp always both. The translator puts a block's own enum around each call / return it trims;
 * everything else gets this file-scope one (all). -DXRC_NO_SYNC_TRIM: all everywhere (to compare). */
#if defined(XRC_PAGE) && !defined(XRC_ABI_CHECK) && !defined(XRC_NO_SYNC_TRIM) && !defined(XRC_INGAME) && !defined(XRC_CHECK)
enum { x_sm_ = 0x7f, x_fm_ = 0x7f };
#define XRC_SM_ x_sm_
#define XRC_FM_ x_fm_
/* (xrc_translator XRC_XLIVE: the same for the xmm registers X[k] -- x_xs_ the ones a call / return stores to c->x,
 * x_xf_ the ones a call loads back; all of them outside a block that trims them) */
enum { x_xs_ = 0xff, x_xf_ = 0xff };
#define XRC_XS_ x_xs_
#define XRC_XF_ x_xf_
#else
#define XRC_SM_ 0x7f
#define XRC_FM_ 0x7f
#define XRC_XS_ 0xff
#define XRC_XF_ 0xff
#endif
#define XRC_SPILL_REGS { if (XRC_SM_ & 1) c->eax = r_eax; if (XRC_SM_ & 2) c->ecx = r_ecx; if (XRC_SM_ & 4) c->edx = r_edx; \
	if (XRC_SM_ & 8) c->ebx = r_ebx; if (XRC_SM_ & 0x10) c->ebp = r_ebp; if (XRC_SM_ & 0x20) c->esi = r_esi; if (XRC_SM_ & 0x40) c->edi = r_edi; }

/* ---- return (ret / ret N): pop the guest return address, publish registers, map esp back ---- */
#define XRC_RETURN(nbytes)                                                                                          \
	do {                                                                                                            \
		u32 _ip_ = MX32(r_esp);                                                                                      \
		r_esp += 4u + (u32)(nbytes);                                                                                \
		XRC_SPILL_REGS                                                                                              \
		c->esp = XRC_ESP_OUT; c->eip = _ip_;                                                                        \
		return;                                                                                                     \
	} while (0)

/* ---- an inlined leaf's ret (ff xrc x_inline_site): the return address its call pushed popped (checked: a callee
 * that changed its return address is fatal, as it is for a call -- xrc_bad_return), the arguments too (ret N), then on
 * past the body (lbl_, the site's) */
void xrc_bad_return(XCtx *c, u32 target);
/* (XRC_STACK_VERIFY=1 translations: a direct call to a function the translator found stack-balanced left esp elsewhere) */
void xrc_stack_bad(XCtx *c, u32 target, u32 esp, u32 expected);
/* the call macros inside an inlined SSE body (xrc_translator x_inline_plan): the same ones, under names the
 * translator's renaming of an SSE caller's calls (to XCALLM*: its own xmm registers around them) does not touch --
 * the body moves its own (XI) around the call itself */
#define XCDK_ XCALLDK
#define XCD_ XCALLD
#define XC_ XCALL
#define XRC_INL_RET(nbytes, ra_, tgt_, lbl_)                                                                         \
	{                                                                                                               \
		u32 _ip_ = MX32(r_esp);                                                                                      \
		r_esp += 4u + (u32)(nbytes);                                                                                \
		if ((ra_) != 0 && XRC_UNL(_ip_ != (ra_))) {                                                                                      \
			c->eax = r_eax; c->ecx = r_ecx; c->edx = r_edx; c->ebx = r_ebx;                                         \
			c->ebp = r_ebp; c->esi = r_esi; c->edi = r_edi; c->esp = r_esp; c->eip = _ip_;                           \
			xrc_bad_return(c, (tgt_));                                                                              \
		}                                                                                                           \
		goto lbl_;                                                                                                  \
	}

/* ---- entry / calls ---- */
#if defined(XRC_INGAME) || defined(XRC_CHECK)

/* Stacks. The guest code runs on the real thread stack, exactly where the original would (so stack addresses, the
 * security cookie's esp mix, arguments of any size, varargs and SEH frames are all the original's), and nothing of the
 * translation is ever written to it beyond what the original's own call/ret write -- uninitialized guest locals see
 * the same bytes as in the original. The C code of the translations runs on a separate host stack: the entry thunk
 * swaps esp with a per-thread slot (`xchg esp, [slot]`, no register needed) that holds the current top of the host
 * stack; a call out (XCALLX) sets the slot below its own frame so a translation entered from the native callee
 * stacks its host frame below.
 *   XRC_CHECK : the slot is a fixed word in the emulator's stack region (single thread); host stack below
 *               0x6000fff0, the guest stack starts at 0x6001f000. Nothing outside the stack region is written.
 *   XRC_INGAME: the slot is fs:[0x14] (NT_TIB.ArbitraryUserPointer, left to the application; the loader restores it
 *               around image mapping); a thread's host stack is allocated at its first entry. */
#ifdef XRC_CHECK
#define XRC_SLOT_ASM dword ptr ds:[0x6000fffc]
#define XRC_SLOT_GET() (*(u32 *)0x6000fffcu)
#define XRC_SLOT_SET(v) (*(u32 *)0x6000fffcu = (u32)(v))
/* first entry of a run (the emulator zero-fills its stack): start the host stack */
#define XRC_SLOT_INIT_ASM __asm { mov dword ptr ds:[0x6000fffc], 0x6000fff0 }
#else
#define XRC_SLOT_ASM dword ptr fs:[0x14]
#define XRC_SLOT_GET() ((u32)__readfsdword(0x14))
#define XRC_SLOT_SET(v) __writefsdword(0x14, (unsigned long)(v))
#define XRC_HOST_SIZE 0x100000u
__declspec(dllimport) void *__stdcall VirtualAlloc(void *, unsigned long, unsigned long, unsigned long);
/* a thread's first entry: its host stack (runs once per thread, on the guest stack: the only guest-stack writes) */
static void __cdecl xrc_host_alloc(void) {
	u8 *p = (u8 *)VirtualAlloc(0, XRC_HOST_SIZE, 0x3000 /* MEM_COMMIT|MEM_RESERVE */, 4 /* PAGE_READWRITE */);
	XRC_SLOT_SET(p + XRC_HOST_SIZE - 16);
}
#define XRC_SLOT_INIT_ASM __asm { pushad } __asm { call xrc_host_alloc } __asm { popad }
#endif

/* blk (on the host stack; &blk[42] is the host top S the slot held), in words:
 *   [0..1] st0 out   [2..33] xmm0..xmm7   [34] ebp [35] edi [36] esi [37] ebx [38] edx [39] ecx [40] eax
 *   [41] the guest esp at entry (pointing at the xf_ function the thunk pushed; the return address is above it) */
static void __cdecl xrc_enter_c(u32 *blk) {
	XCtx c;
	int k;
	u32 g = blk[41];
	c.ebp = blk[34]; c.edi = blk[35]; c.esi = blk[36]; c.ebx = blk[37];
	c.edx = blk[38]; c.ecx = blk[39]; c.eax = blk[40];
	c.esp = g + 4;
	c.eip = 0; c.st0 = 0;
	for (k = 0; k < 32; k++) ((u32 *)c.x)[k] = blk[2 + k];
	((XFn) * (u32 *)g)(&c);
	for (k = 0; k < 32; k++) blk[2 + k] = ((u32 *)c.x)[k];
	*(double *)&blk[0] = c.st0;
	blk[34] = c.ebp; blk[35] = c.edi; blk[36] = c.esi; blk[37] = c.ebx;
	blk[38] = c.edx; blk[39] = c.ecx; blk[40] = c.eax;
	/* the thunk's final `xchg esp, [slot]; ret` returns to c.eip at exactly the final guest esp. (For a plain ret
	 * the word below the final esp is the return address slot itself; after ret N it is the last argument's.) */
	*(u32 *)(c.esp - 4) = c.eip;
	XRC_SLOT_SET(c.esp - 4);
}
/* a float-returning translated function sets st(0) for the xrc_enterf thunk */
#define XRC_FRET(v) (c->st0 = (double)(v))
#define XRC_ENTER_BODY(fld_)                                                                                      \
	__asm { xrc_retry_: }                                                                                         \
	__asm { xchg esp, XRC_SLOT_ASM }                                                                              \
	__asm { test esp, esp }                                                                                       \
	__asm { jnz xrc_have_host_ }                                                                                  \
	__asm { xchg esp, XRC_SLOT_ASM }                                                                              \
	XRC_SLOT_INIT_ASM                                                                                             \
	__asm { jmp xrc_retry_ }                                                                                      \
	__asm { xrc_have_host_: }                                                                                     \
	__asm { push XRC_SLOT_ASM }                                                                                   \
	__asm { push eax }  __asm { push ecx }  __asm { push edx }  __asm { push ebx }                                \
	__asm { push esi }  __asm { push edi }  __asm { push ebp }                                                    \
	__asm { sub esp, 136 }                                                                                        \
	__asm { movups [esp + 8], xmm0 }   __asm { movups [esp + 24], xmm1 }                                         \
	__asm { movups [esp + 40], xmm2 }  __asm { movups [esp + 56], xmm3 }                                         \
	__asm { movups [esp + 72], xmm4 }  __asm { movups [esp + 88], xmm5 }                                         \
	__asm { movups [esp + 104], xmm6 } __asm { movups [esp + 120], xmm7 }                                        \
	__asm { push esp }                                                                                            \
	__asm { call xrc_enter_c }                                                                                    \
	__asm { add esp, 4 }                                                                                          \
	__asm { movups xmm0, [esp + 8] }   __asm { movups xmm1, [esp + 24] }                                         \
	__asm { movups xmm2, [esp + 40] }  __asm { movups xmm3, [esp + 56] }                                         \
	__asm { movups xmm4, [esp + 72] }  __asm { movups xmm5, [esp + 88] }                                         \
	__asm { movups xmm6, [esp + 104] } __asm { movups xmm7, [esp + 120] }                                        \
	fld_                                                                                                          \
	__asm { add esp, 136 }                                                                                        \
	__asm { pop ebp }  __asm { pop edi }  __asm { pop esi }  __asm { pop ebx }                                    \
	__asm { pop edx }  __asm { pop ecx }  __asm { pop eax }                                                       \
	__asm { add esp, 4 }                                                                                          \
	__asm { xchg esp, XRC_SLOT_ASM }                                                                              \
	__asm { ret }
/* the shared body of the entry thunks: [esp] = xf_ function, [esp+4] = return address */
static __declspec(naked) void xrc_enter(void) { XRC_ENTER_BODY(;) }
/* the same for a function that returns a float in st(0) */
static __declspec(naked) void xrc_enterf(void) { XRC_ENTER_BODY(__asm { fld qword ptr [esp] }) }
#define XRC_THUNK(addr) __declspec(naked) void sub_##addr(void) { __asm { push offset xf_##addr } __asm { jmp xrc_enter } }
#define XRC_THUNKF(addr) __declspec(naked) void sub_##addr(void) { __asm { push offset xf_##addr } __asm { jmp xrc_enterf } }

#define XRC_PROLOGUE { r_esp = c->esp; }
#define XRC_ESP_OUT (r_esp)

/* xmm0-7 around a native call: a function that uses SSE keeps the guest xmm registers in c->x (X) and calls out
 * with XCALLXM / XCALLM, which load them into the real registers for the call and read them back after it */
#define XRC_XLOAD1                                                                                                \
	__asm { mov eax, X }                                                                                          \
	__asm { movups xmm0, [eax] }      __asm { movups xmm1, [eax + 16] }                                         \
	__asm { movups xmm2, [eax + 32] } __asm { movups xmm3, [eax + 48] }                                         \
	__asm { movups xmm4, [eax + 64] } __asm { movups xmm5, [eax + 80] }                                         \
	__asm { movups xmm6, [eax + 96] } __asm { movups xmm7, [eax + 112] }
#define XRC_XSAVE1                                                                                                \
	__asm { mov eax, X }                                                                                          \
	__asm { movups [eax], xmm0 }      __asm { movups [eax + 16], xmm1 }                                         \
	__asm { movups [eax + 32], xmm2 } __asm { movups [eax + 48], xmm3 }                                         \
	__asm { movups [eax + 64], xmm4 } __asm { movups [eax + 80], xmm5 }                                         \
	__asm { movups [eax + 96], xmm6 } __asm { movups [eax + 112], xmm7 }
#define XRC_XLOAD0
#define XRC_XSAVE0

/* a call to native code: all eight registers are the guest's for the call, ebp included -- CRT helpers such as
 * __EH_prolog3 / __SEH_prolog4 build the caller's frame and return a new ebp, EH funclets run on the parent's ebp,
 * and ff check locates stack objects from it. The C frame's state is parked in the host-stack area just below this
 * frame (x_hs: [0] host ebp, [4] host esp, [8] host ebx -- VC9 addresses parameters via ebx in realigned frames),
 * which is also what the per-thread slot points at during the call, so after the callee returns `xchg esp, slot`
 * reaches it with no free register. The target goes in the guest stack word the call's push then overwrites.
 * kin_ x87 values (x_fa[0] = st0, x_fa[1] = st1) are pushed on the real FPU first; kout_ = 1 pops a float result
 * into x_fret. kin_/kout_ are constants, so the ifs fold away. */
#define XRC_CALL_(tgt_, kin_, kout_, XLOAD_, XSAVE_)                                                              \
	{                                                                                                             \
		u32 t_ = (tgt_);                                                                                          \
		__asm { mov x_hesp, esp }                                                                                 \
		x_hs = x_hesp - 64;                                                                                       \
		x_hold = XRC_SLOT_GET();                                                                                  \
		XRC_SLOT_SET(x_hs); /* a translation entered from the callee stacks its host frame below x_hs */          \
		M32(r_esp - 4) = t_;                                                                                      \
		XLOAD_                                                                                                    \
		if ((kin_) >= 2) { __asm { fld qword ptr x_fa[8] } }                                                     \
		if ((kin_) >= 1) { __asm { fld qword ptr x_fa[0] } }                                                     \
		__asm { mov eax, x_hs }                                                                                   \
		__asm { mov [eax], ebp }                                                                                  \
		__asm { mov [eax + 4], esp }                                                                              \
		__asm { mov [eax + 8], ebx }                                                                              \
		__asm { mov ecx, r_ecx }                                                                                  \
		__asm { mov edx, r_edx }                                                                                  \
		__asm { mov ebx, r_ebx }                                                                                  \
		__asm { mov esi, r_esi }                                                                                  \
		__asm { mov edi, r_edi }                                                                                  \
		__asm { mov eax, r_eax }                                                                                  \
		__asm { mov esp, r_esp }                                                                                  \
		__asm { mov ebp, r_ebp }                                                                                  \
		__asm { call dword ptr [esp - 4] }                                                                        \
		__asm { xchg esp, XRC_SLOT_ASM }                                                                          \
		__asm { push ebp }                                                                                        \
		__asm { mov ebp, [esp + 4] }                                                                              \
		__asm { pop r_ebp }                                                                                       \
		__asm { mov r_eax, eax }                                                                                  \
		__asm { mov r_ecx, ecx }                                                                                  \
		__asm { mov r_edx, edx }                                                                                  \
		__asm { mov r_ebx, ebx }                                                                                  \
		__asm { mov r_esi, esi }                                                                                  \
		__asm { mov r_edi, edi }                                                                                  \
		__asm { mov eax, XRC_SLOT_ASM }                                                                           \
		__asm { mov r_esp, eax }                                                                                  \
		__asm { mov ebx, [esp + 8] }                                                                              \
		__asm { mov esp, [esp + 4] }                                                                              \
		XRC_SLOT_SET(x_hold);                                                                                     \
		XSAVE_                                                                                                    \
		if ((kout_) >= 1) { __asm { fstp qword ptr x_fret } }                                                    \
	}
#define XCALLX(tgt_, kin_, kout_) XRC_CALL_(tgt_, kin_, kout_, XRC_XLOAD0, XRC_XSAVE0)
#define XCALLXM(tgt_, kin_, kout_) XRC_CALL_(tgt_, kin_, kout_, XRC_XLOAD1, XRC_XSAVE1)
#define XCALL(tgt) XCALLX(tgt, 0, 0)
#define XCALLM(tgt) XCALLXM(tgt, 0, 0)
/* a call whose target is known (fn: its translation): native here, as every call */
#define XCALLD(tgt, fn) XCALL(tgt)
#define XCALLMD(tgt, fn) XCALLM(tgt)
#define XRC_SPIN_YIELD()
#define XRC_INL_PREEMPT()
#define XCALLXD(tgt, kin_, kout_, fn) XCALLX(tgt, kin_, kout_)
#define XCALLXMD(tgt, kin_, kout_, fn) XCALLXM(tgt, kin_, kout_)
/* (m_ & 0x100: no return-address check -- a stack-balanced callee, xrc_translator x_ret_nocheck; 0x200: no
 * preemption check -- x_call_nopre: the loops around it have them) */
#define XCALLDK(tgt, fn, m_) XCALLD(tgt, fn)
#define XCALLMDK(tgt, fn, m_) XCALLMD(tgt, fn)
#define XCALLXDK(tgt, kin_, kout_, fn, m_) XCALLXD(tgt, kin_, kout_, fn)
#define XCALLXMDK(tgt, kin_, kout_, fn, m_) XCALLXMD(tgt, kin_, kout_, fn)
#define XRC_LOCALS u32 x_hesp, x_hs, x_hold, x_ra_; double x_fret, x_fa[2];
/* With double/SSE locals VC9 realigns the stack and addresses the parameters (c) through ebx (warning C4731):
 * XCALLX saves and restores the host ebx around the guest's, so that is safe. */
#pragma warning(disable : 4731)
/* the x87 control word is the real one (precision / rounding of the running game) */
#define XRC_FCW_INIT { u16 w_; __asm { fnstcw w_ } x_fcw = w_; }
#define XRC_FLDCW(v_) { u16 w_ = (u16)(v_); x_fcw = w_; __asm { fldcw w_ } }

/* (the xmm registers stay in c->x, which XCALLXM loads into the real ones) */
#define XRC_FN_ENTER(a_)
#define XRC_XDECL X128 *X = c->x;
#define XRC_XENTRY
#define XRC_RETURNX(n) XRC_RETURN(n)
#else /* portable */

void xrc_dispatch(XCtx *c, u32 target); /* runs the function at guest address target with c (pushes nothing) */
#define XRC_THUNK(addr)
/* every translated function's entry: nothing, or with -DXRC_COUNT_CALLS a count of its calls (an analysis build; the
 * runtime lists the most called ones: XRC_COUNT_FILE) */
#ifdef XRC_COUNT_CALLS
typedef struct XrcCount { u32 addr, reg; unsigned long long n, base; struct XrcCount *next; } XrcCount;
void xrc_count_reg(XrcCount *k);
#define XRC_FN_ENTER(a_) { static XrcCount k_ = {(a_), 0, 0, 0, 0}; if (!k_.reg) xrc_count_reg(&k_); k_.n++; }
#else
#define XRC_FN_ENTER(a_)
#endif
#define XRC_THUNKF(addr)
#define XRC_PROLOGUE u8 *const xm_ = xrc_mem; r_esp = c->esp;
#define XRC_ESP_OUT (r_esp)
#define XRC_SPILL XRC_SPILL_REGS c->esp = r_esp;
#define XRC_FILL { if (XRC_FM_ & 1) r_eax = c->eax; if (XRC_FM_ & 2) r_ecx = c->ecx; if (XRC_FM_ & 4) r_edx = c->edx; \
	if (XRC_FM_ & 8) r_ebx = c->ebx; if (XRC_FM_ & 0x10) r_ebp = c->ebp; if (XRC_FM_ & 0x20) r_esi = c->esi; if (XRC_FM_ & 0x40) r_edi = c->edi; \
	r_esp = c->esp; }
/* a guest call: push the original's return address (x_ra_), which the callee's ret pops (checked against c->eip) */
extern volatile int xrc_gil_waiters;
void xrc_preempt(void);
void xrc_preempt_n(XCtx *c);
/* a call is a point where a thread waiting for the GIL may get it: counted in the guest thread's XCtx (a register
 * away), xrc_preempt (thread-local counter, the clock) only every XRC_PREEMPT_N calls */
/* the rare paths of a call site (a wrong return, a preemption) marked unlikely, their functions cold -- the compiler
 * moves them out of line, so call sites are shorter in the hot code (2026-11-23: battle -2.2%; -DXRC_NO_COLD: off) */
#if !defined(XRC_NO_COLD) && (defined(__GNUC__) || defined(__clang__))
#define XRC_UNL(x) __builtin_expect(!!(x), 0)
#define XRC_COLDFN __attribute__((cold))
#else
#define XRC_UNL(x) (x)
#define XRC_COLDFN
#endif
XRC_COLDFN void xrc_preempt_n(XCtx *c);
XRC_COLDFN void xrc_bad_return(XCtx *c, u32 target);
/* an import call the stack balance took to pop N (xrc_translator x_imp_n) left esp elsewhere: fatal */
XRC_COLDFN void xrc_imp_bad(XCtx *c, u32 slot, u32 site);
#define XRC_PREEMPT_N 64u
#define XRC_PREEMPT() { if (XRC_UNL(xrc_gil_waiters && ++c->pre_n >= XRC_PREEMPT_N)) xrc_preempt_n(c); }
#ifdef XRC_NO_IC
#define XCALL(tgt) { u32 t_ = (tgt); r_esp -= 4; MX32(r_esp) = x_ra_; XRC_SPILL xrc_dispatch(c, t_); XRC_FILL }
#else
/* an inline cache per call site (an indirect call: a vtable, a function pointer, a callback): the last target and
 * its function; a hit calls it as XCALLD does (no search by address, no call-stack record), a miss goes through
 * xrc_dispatch_ic: the site's previous target (addr2: a polymorphic site's other class) is called the same way from
 * there, anything else goes through xrc_dispatch, then the cache is refilled (the old entry moving to addr2). imp: an
 * import's slot + 1 (xrc_imp_enter sets the current-import globals its handler reads). Guest code runs under the GIL,
 * so the updates are not torn. XRC_PREEMPT comes before the cache is read: the GIL may go to another thread there, whose
 * miss at the same site refills it -- a hit's fn and imp read after it were then another target's. (Here, not between
 * the compare and the call: the same code size. A miss counts twice towards the clock check: here and in
 * xrc_dispatch_ic.) */
typedef struct { u32 addr, imp; XFn fn; u32 addr2, imp2; XFn fn2; } XIc;
/* XRC_DIC, a #define of the pages whose gen has it (below): the direct entry xd_F of the site's target, n = 4 + its ret N */
typedef u32 (XRC_CC *XDFn)(XCtx *, XEA_T, u32, u32);
typedef struct { u32 daddr, n; XDFn dfn; XIc ic; } XIcD;
typedef struct { XDFn fn; u32 n; } XrcDfn; /* xrc_table.c: each xrc_fns entry's direct entry (fn 0: none) */
void xrc_call_ic(XCtx *c, u32 target, XIcD *ic);
void xrc_dispatch_ic(XCtx *c, u32 target, XIc *ic);
void xrc_imp_enter(u32 slot);
extern volatile int xrc_gil_waiters;
void xrc_preempt(void);
void xrc_bad_return(XCtx *c, u32 target);
#ifndef XRC_DIC
#define XCALL(tgt) { static XIc ic_ = {0xffffffffu, 0, 0}; u32 t_ = (tgt); r_esp -= 4; MX32(r_esp) = x_ra_; XRC_SPILL XRC_PREEMPT() \
	if (t_ == ic_.addr) { if (ic_.imp) xrc_imp_enter(ic_.imp - 1u); XRC_DS_PUSH(t_) ic_.fn(c); XRC_DS_POP() \
		if (XRC_UNL(c->eip != x_ra_)) xrc_bad_return(c, t_); } \
	else xrc_dispatch_ic(c, t_, &ic_); XRC_FILL }
#else
/* XRC_DIC (2026-12-23, xrc_translator XRC_DIC=1): the cached target's direct entry xd_F called from the site itself, as
 * XCALLRDK does -- esp, ecx and edx as arguments, eax as the result, esp after it from the callee's N (ic_.n: ret N) --
 * without the wrapper xf_F and its trip through XCtx (esp, eax and eip out and in, the return address checked). Only for
 * a target that has one (stack-balanced, no override): daddr is the site's target then, else a value no target has.
 * Everything else -- an import, an override, a miss -- goes through xrc_call_ic (xrc_rt.c), the registers stored first.
 * n is read before the call: the callee may refill this site's cache (recursion, another thread). */
#define XCALL(tgt) { static XIcD ic_ = {0xffffffffu, 0, 0, {0xffffffffu, 0, 0}}; u32 t_ = (tgt); r_esp -= 4; MX32(r_esp) = x_ra_; XRC_SPILL_REGS_R XRC_PREEMPT_D() \
	if (__builtin_expect(t_ == ic_.daddr, 1)) { u32 n_ = ic_.n; XRC_DS_PUSH(t_) r_eax = ic_.dfn(c, r_esp, r_ecx, r_edx); XRC_DS_POP() r_esp += n_; XRC_FILL_I } \
	else { if (XRC_SM_ & 2) c->ecx = r_ecx; if (XRC_SM_ & 4) c->edx = r_edx; c->esp = (u32)r_esp; { XEA_T s_ = r_esp; xrc_call_ic(c, t_, &ic_); XRC_FILL if (r_esp > s_) MX32(s_) = x_ra_; } } }
/* (ebx esi edi ebp: a function in the table of direct entries keeps them -- the locals stay right; XRC_CSV: XCtx may not have them) */
#define XRC_FILL_I { if (XRC_FM_ & 2) r_ecx = c->ecx; if (XRC_FM_ & 4) r_edx = c->edx; }
#endif
#endif
#define XCALLX(tgt, kin_, kout_) { if ((kin_) >= 1) c->fa[0] = x_fa[0]; if ((kin_) >= 2) c->fa[1] = x_fa[1]; XCALL(tgt) if ((kout_) >= 1) x_fret = c->st0; }
/* the guest xmm registers a function uses are its locals X[k] (registers to the C compiler: nothing aliases them),
 * from c->x at its entry, back to c->x around calls and at its returns (XRC_XIN_ / XRC_XOUT_, defined per function) */
#define XRC_XDECL X128 X[8];
#define XRC_XENTRY XRC_XIN_
#define XRC_RETURNX(n) do { XRC_XOUT_ XRC_RETURN(n); } while (0)
#define XCALLM(tgt) { XRC_XOUT_ XCALL(tgt) XRC_XIN_ }
#define XCALLXM(tgt, kin_, kout_) { XRC_XOUT_ XCALLX(tgt, kin_, kout_) XRC_XIN_ }
/* a call whose target is known and translated (fn): called directly, without xrc_dispatch's search by address and
 * its call-stack record (crash reports and the profiler's guest column then show the nearest dispatched caller).
 * Still a point where a waiting guest thread gets the GIL, and the callee's return is checked. */
extern volatile int xrc_gil_waiters;
void xrc_preempt(void);
void xrc_bad_return(XCtx *c, u32 target);
/* XRC_DEEP_STACKS (the launcher's Debug & Profile Tools): direct calls are recorded in the thread's guest call stack
 * too (xrc_tstacks, xrc_rt.c), so stack dumps (XRC_WATCH, crashes, "blocked for 20 s") and the profiler's callers
 * show every frame, not only the dispatched ones -- two stores a call */
extern volatile u32 xrc_dwatch_on; /* XRC_DATA_WATCH (xrc_rt.c): a guest dword whose changes are reported */
void xrc_dwatch_check(XCtx *c);
#ifdef XRC_DEEP_STACKS
#define XRC_DEEP_MAX 4096
typedef struct XrcTStack { u32 calls[XRC_DEEP_MAX]; volatile int depth; u32 tid; unsigned long long n; XCtx *ctx; } XrcTStack;
extern XrcTStack xrc_tstacks[];
#define XRC_DS_PUSH(t_) { XrcTStack *ds_ = c->pad ? &xrc_tstacks[c->pad - 1u] : 0; if (xrc_dwatch_on) xrc_dwatch_check(c); \
	if (ds_) { if (ds_->depth < XRC_DEEP_MAX) ds_->calls[ds_->depth] = (t_); ds_->depth++; }
#define XRC_DS_POP() if (ds_) ds_->depth--; }
#else
#define XRC_DS_PUSH(t_) {
#define XRC_DS_POP() }
#endif
/* XRC_ABI_CHECK (an experiment's build: XRC_PAGE_DEFS): after each direct call, whether the callee kept the
 * registers the x86 ABI has it preserve (ebx esi edi ebp) -- each one that did not is reported once (xrc_rt.c) */
#ifdef XRC_ABI_CHECK
void xrc_abi_violation(u32 target, u32 ra, unsigned mask);
#define XRC_ABI_NOTE(tgt) { unsigned m_ = (c->ebx != r_ebx) | (c->esi != r_esi) << 1 | (c->edi != r_edi) << 2 | (c->ebp != r_ebp) << 3; \
	if (m_) xrc_abi_violation((tgt), x_ra_, m_); }
#else
#define XRC_ABI_NOTE(tgt)
#endif
#define XCALLD(tgt, fn) { r_esp -= 4; MX32(r_esp) = x_ra_; XRC_SPILL XRC_PREEMPT() XRC_DS_PUSH(tgt) fn(c); XRC_DS_POP() \
	if (XRC_UNL(c->eip != x_ra_)) xrc_bad_return(c, (tgt)); XRC_ABI_NOTE(tgt) XRC_FILL }
/* the backward jump of a call-free loop with an atomic in it (xchg / lock / pause: a spin lock): the GIL to a waiting
 * thread, which may be the one holding the lock (without this the spinner keeps the GIL forever: a deadlock) */
void xrc_spin_yield(void);
#define XRC_SPIN_YIELD() { if (xrc_gil_waiters) xrc_spin_yield(); }
/* an inlined call (xrc_translator x_inline_site) is still a point where a waiting thread may get the GIL, as the call
 * was (a loop polling a flag through a getter that is now inlined would hold it for good otherwise); the registers
 * go to XCtx first, as at a call, only when it does */
#ifdef XRC_PZCHK_ON
/* (xrc_translator XRC_SYNC_DEEP_POISON's check, a test: a call / return storing a poisoned local -- one a trimmed call
 * did not load back -- into XCtx is a register the plan thought dead that is not; an inlined back edge's preemption
 * storing one is the known stale-store path) */
void xrc_fatal(XCtx *c, const char *fmt, ...);
#define XRC_PZ_ 0x5ee5a1edu
#define XRC_PZCHK(a_, m_) { if ((((m_) & 1) && r_eax == XRC_PZ_) || (((m_) & 2) && r_ecx == XRC_PZ_) || (((m_) & 4) && r_edx == XRC_PZ_) || \
	0) \
	xrc_fatal(c, "poison: %08x stores a poisoned register (mask %02x: eax %08x ecx %08x edx %08x ebx %08x ebp %08x esi %08x edi %08x)", (a_), (m_), \
	r_eax, r_ecx, r_edx, r_ebx, (u32)r_ebp, r_esi, r_edi); \
	{ u32 pk_ = ((((m_) & 8) && r_ebx == XRC_PZ_) ? 8u : 0) | ((((m_) & 0x10) && (u32)r_ebp == XRC_PZ_) ? 0x10u : 0) | ((((m_) & 0x20) && r_esi == XRC_PZ_) ? 0x20u : 0) | ((((m_) & 0x40) && r_edi == XRC_PZ_) ? 0x40u : 0); \
	if (pk_) xrc_pz_note((a_), pk_, x_ra_); } }
/* (a callee-saved register nobody set, passed to a function taken to read it: noted once a site and gone on -- the
 * analysis may ask for more than the callee uses; a real use shows as a wrong value further on) */
void xrc_pz_note(u32 fn, u32 mask, u32 site);
enum { x_pza_ = 0 };
/* (XRC_IND_ABI: the registers a call to a computed target is taken to keep, live after it: XCtx has what it left) */
#define XRC_KCHK(a_, m_) if ((((m_) & 8) && c->ebx != r_ebx) || (((m_) & 0x10) && c->ebp != (u32)r_ebp) || (((m_) & 0x20) && c->esi != r_esi) || (((m_) & 0x40) && c->edi != r_edi)) \
	xrc_fatal(c, "abi: an indirect call in %08x (back to %08x) changed a register it should keep (mask %02x): ebx %08x/%08x ebp %08x/%08x esi %08x/%08x edi %08x/%08x", (a_), x_ra_, (m_), \
	c->ebx, r_ebx, c->ebp, (u32)r_ebp, c->esi, r_esi, c->edi, r_edi);
#define XRC_XPZ(k_) if (X[k_].q[0] == 0x7fc5ee5a7fc5ee5aull && X[k_].q[1] == 0x7fc5ee5a7fc5ee5aull) xrc_fatal(c, "poison: xmm%d stored poisoned", (k_));
#define XRC_INL_PREEMPT() { if (XRC_UNL(xrc_gil_waiters && ++c->pre_n >= XRC_PREEMPT_N)) { XRC_PZCHK(0x80000000u | x_pza_, XRC_SM_) XRC_SPILL xrc_preempt_n(c); } }
#else
#define XRC_PZCHK(a_, m_)
#define XRC_XPZ(k_)
#define XRC_INL_PREEMPT() { if (XRC_UNL(xrc_gil_waiters && ++c->pre_n >= XRC_PREEMPT_N)) { XRC_SPILL xrc_preempt_n(c); } }
#endif
#define XCALLXD(tgt, kin_, kout_, fn) { if ((kin_) >= 1) c->fa[0] = x_fa[0]; if ((kin_) >= 2) c->fa[1] = x_fa[1]; XCALLD(tgt, fn) if ((kout_) >= 1) x_fret = c->st0; }
#define XCALLMD(tgt, fn) { XRC_XOUT_ XCALLD(tgt, fn) XRC_XIN_ }
#define XCALLXMD(tgt, kin_, kout_, fn) { XRC_XOUT_ XCALLXD(tgt, kin_, kout_, fn) XRC_XIN_ }
/* XCALLDK: a direct call whose callee keeps the callee-saved registers outside m_ (ff xrc x_abi_plan; bits 0 ebx,
 * 1 esi, 2 edi, 3 ebp: the ones it may change) -- only eax ecx edx esp and those are read back from XCtx, the caller's
 * locals hold the rest across the call (registers to the C compiler). m_ is a constant: the ifs fold away.
 * -DXRC_NO_ABI_KEEP: every register read back (as XCALLD); XRC_ABI_CHECK: reported when a callee broke it. */
#if defined(XRC_NO_ABI_KEEP) || defined(XRC_ABI_CHECK)
#define XRC_FILL_K(m_) XRC_FILL
#else
#define XRC_FILL_K(m_) { if (XRC_FM_ & 1) r_eax = c->eax; if (XRC_FM_ & 2) r_ecx = c->ecx; if (XRC_FM_ & 4) r_edx = c->edx; r_esp = c->esp; \
	if (((m_) & 1) && (XRC_FM_ & 8)) r_ebx = c->ebx; if (((m_) & 2) && (XRC_FM_ & 0x20)) r_esi = c->esi; \
	if (((m_) & 4) && (XRC_FM_ & 0x40)) r_edi = c->edi; if (((m_) & 8) && (XRC_FM_ & 0x10)) r_ebp = c->ebp; }
#endif
#ifdef XRC_ABI_CHECK
#define XRC_ABI_NOTE_K(tgt, m_) { unsigned m2_ = ((c->ebx != r_ebx) | (c->esi != r_esi) << 1 | (c->edi != r_edi) << 2 | (c->ebp != r_ebp) << 3) & ~(unsigned)(m_); \
	if (m2_) xrc_abi_violation((tgt), x_ra_, m2_); }
#else
#define XRC_ABI_NOTE_K(tgt, m_)
#endif
#define XCALLDK(tgt, fn, m_) { r_esp -= 4; MX32(r_esp) = x_ra_; XRC_SPILL if (!((m_) & 0x200)) XRC_PREEMPT() XRC_DS_PUSH(tgt) fn(c); XRC_DS_POP() \
	if (!((m_) & 0x100) && XRC_UNL(c->eip != x_ra_)) xrc_bad_return(c, (tgt)); XRC_ABI_NOTE_K(tgt, m_) XRC_FILL_K(m_) }
#define XCALLXDK(tgt, kin_, kout_, fn, m_) { if ((kin_) >= 1) c->fa[0] = x_fa[0]; if ((kin_) >= 2) c->fa[1] = x_fa[1]; XCALLDK(tgt, fn, m_) if ((kout_) >= 1) x_fret = c->st0; }
/* the direct-call entry (xrc_translator x_dabi_on): a stack-balanced function F is xd_F(c, esp) -> eax as well as xf_F(c),
 * its wrapper. XCALLRDK calls xd_F: esp goes in the argument, eax comes back as the result, and nothing stores esp,
 * eax or eip in XCtx (the caller knows esp after it: F is balanced; nobody checks eip). F's returns (XRC_RETURN_D)
 * store the dirty registers but eax, and no esp / eip. The wrapper does those for the dispatcher and indirect calls. */
#if defined(XRC_NO_ABI_KEEP) || defined(XRC_ABI_CHECK)
#define XRC_FILL_KD(m_) { if (XRC_FM_ & 2) r_ecx = c->ecx; if (XRC_FM_ & 4) r_edx = c->edx; \
	if (XRC_FM_ & 8) r_ebx = c->ebx; if (XRC_FM_ & 0x10) r_ebp = c->ebp; if (XRC_FM_ & 0x20) r_esi = c->esi; if (XRC_FM_ & 0x40) r_edi = c->edi; }
#else
#define XRC_FILL_KD(m_) { if (XRC_FM_ & 2) r_ecx = c->ecx; if (XRC_FM_ & 4) r_edx = c->edx; \
	if (((m_) & 1) && (XRC_FM_ & 8)) r_ebx = c->ebx; if (((m_) & 2) && (XRC_FM_ & 0x20)) r_esi = c->esi; \
	if (((m_) & 4) && (XRC_FM_ & 0x40)) r_edi = c->edi; if (((m_) & 8) && (XRC_FM_ & 0x10)) r_ebp = c->ebp; }
#endif
#define XRC_PREEMPT_D() { if (XRC_UNL(xrc_gil_waiters && ++c->pre_n >= XRC_PREEMPT_N)) { c->esp = (u32)r_esp; c->ecx = r_ecx; c->edx = r_edx; xrc_preempt_n(c); } }
/* (ecx and edx go in arguments too, and are not stored: the callee, which has them dirty at its entry, stores them at
 * its first sync point -- XCtx has them right after the call, whatever the callee did) */
#define XRC_SPILL_REGS_R { if (XRC_SM_ & 1) c->eax = r_eax; \
	if (XRC_SM_ & 8) c->ebx = r_ebx; if (XRC_SM_ & 0x10) c->ebp = r_ebp; if (XRC_SM_ & 0x20) c->esi = r_esi; if (XRC_SM_ & 0x40) c->edi = r_edi; }
#define XCALLRDK(tgt, fn, m_) { r_esp -= 4; MX32(r_esp) = x_ra_; XRC_SPILL_REGS_R if (!((m_) & 0x200)) XRC_PREEMPT_D() XRC_DS_PUSH(tgt) \
	r_eax = fn(c, r_esp, r_ecx, r_edx); XRC_DS_POP() XRC_ABI_NOTE_K(tgt, m_) XRC_FILL_KD(m_) }
#define XCALLMRDK(tgt, fn, m_) { XRC_XOUT_ XCALLRDK(tgt, fn, m_) XRC_XIN_ }
/* xrc_translator XRC_TAILCALL (2026-12-21): a guest tail call (jmp) from an xd_ function to an xd_ function as a C tail
 * call: the registers stored as XCALLRDK stores them, then `return fn(...)` under musttail -- no frame of this function
 * left on the host stack, the callee returns to this one's caller (which knows esp after it: both stack-balanced, the
 * same N). Without musttail (WebAssembly without its tail-call feature, -DXRC_NO_MUSTTAIL, XRC_DEEP_STACKS): the call,
 * then this function's return of the callee's eax. XTAILMRDK: from a function with xmm registers in locals. */
#if defined(__has_attribute)
#if __has_attribute(musttail) && !defined(XRC_NO_MUSTTAIL) && !defined(XRC_DEEP_STACKS) && !defined(XRC_ABI_CHECK) && !(defined(__wasm__) && !defined(__wasm_tail_call__))
#define XRC_MUSTTAIL 1
#endif
#endif
#ifdef XRC_MUSTTAIL
#define XTAILRDK(tgt, fn, m_) { r_esp -= 4; MX32(r_esp) = x_ra_; XRC_SPILL_REGS_R if (!((m_) & 0x200)) XRC_PREEMPT_D() \
	__attribute__((musttail)) return fn(c, r_esp, r_ecx, r_edx); }
#else
#define XTAILRDK(tgt, fn, m_) { XCALLRDK(tgt, fn, m_) return r_eax; }
#endif
#define XTAILMRDK(tgt, fn, m_) { XRC_XOUT_ XTAILRDK(tgt, fn, m_) }
/* xrc_translator XRC_ARGP (2026-12-18): a direct call to an xd_ function that takes stack arguments as parameters too --
 * pa_ is a parenthesized list of their values, read from the guest stack by the caller just before (the pushes it
 * made: forwarded by the C compiler); the guest stack is written as before. XRC_DWRAPP: the wrapper, reading them at c->esp. */
#define XRC_UNPAREN(...) __VA_ARGS__
#define XCALLRDKP(tgt, fn, pa_, m_) { r_esp -= 4; MX32(r_esp) = x_ra_; XRC_SPILL_REGS_R if (!((m_) & 0x200)) XRC_PREEMPT_D() XRC_DS_PUSH(tgt) \
	r_eax = fn(c, r_esp, r_ecx, r_edx, XRC_UNPAREN pa_); XRC_DS_POP() XRC_ABI_NOTE_K(tgt, m_) XRC_FILL_KD(m_) }
#define XCALLMRDKP(tgt, fn, pa_, m_) { XRC_XOUT_ XCALLRDKP(tgt, fn, pa_, m_) XRC_XIN_ }
#define XCRDKP_ XCALLRDKP
#define XCRDK_ XCALLRDK
#define XRC_PROLOGUE_D u8 *const xm_ = xrc_mem;
#define XRC_SPILL_REGS_NE { if (XRC_SM_ & 2) c->ecx = r_ecx; if (XRC_SM_ & 4) c->edx = r_edx; \
	if (XRC_SM_ & 8) c->ebx = r_ebx; if (XRC_SM_ & 0x10) c->ebp = r_ebp; if (XRC_SM_ & 0x20) c->esi = r_esi; if (XRC_SM_ & 0x40) c->edi = r_edi; }
#ifdef XRC_PZCHK_ON
#define XRC_RETCHK(nb_) if ((u32)(r_esp + (nb_)) != (u32)(e + x_fn_n_)) xrc_fatal(c, "stack: a function (return address %08x) returns with esp %08x + %u, entered with %08x, its N %u", MX32(e), (u32)r_esp, (u32)(nb_), (u32)e, (u32)x_fn_n_);
#else
#define XRC_RETCHK(nb_)
#endif
#define XRC_RETURN_D(nbytes) do { XRC_RETCHK(nbytes) r_esp += 4u + (u32)(nbytes); XRC_SPILL_REGS_NE return r_eax; } while (0)
#define XRC_RETURNXD(n) do { XRC_XOUT_ XRC_RETURN_D(n); } while (0)
#define XRC_DWRAP(a, n) { u8 *const xm_ = xrc_mem; XEA_T e_ = c->esp; u32 ra_ = MX32(e_); c->eax = xd_##a(c, e_, c->ecx, c->edx); \
	c->esp = (u32)(e_ + 4u + (n)); c->eip = ra_; }
/* (xrc_translator XRC_CSV: xd_F leaves ebx esi edi ebp in XCtx stale -- the ones it keeps, k's sync bits, put back here) */
#define XRC_DWRAPK(a, n, k) { u8 *const xm_ = xrc_mem; XEA_T e_ = c->esp; u32 ra_ = MX32(e_), kb_ = c->ebx, kp_ = c->ebp, ks_ = c->esi, kd_ = c->edi; \
	c->eax = xd_##a(c, e_, c->ecx, c->edx); c->esp = (u32)(e_ + 4u + (n)); c->eip = ra_; \
	if ((k) & 8) c->ebx = kb_; if ((k) & 0x10) c->ebp = kp_; if ((k) & 0x20) c->esi = ks_; if ((k) & 0x40) c->edi = kd_; }
/* (test gens, XRC_SYNC_DEEP_POISON: a save left out leaves a mark in its slot, the restore looks for it) */
#define XRC_CSVM_ebx 0x5ee5c001u
#define XRC_CSVM_esi 0x5ee5c002u
#define XRC_CSVM_edi 0x5ee5c003u
#define XRC_CSVM_ebp 0x5ee5c004u
#define XRC_CSVP(r) MX32(r_esp) = XRC_CSVM_##r;
#define XRC_CSVQ(r, a) if (MX32(r_esp) != XRC_CSVM_##r) xrc_fatal(c, "csv: %08x restores " #r " from a slot that holds %08x (esp %08x)", (a), MX32(r_esp), (u32)r_esp); r_##r = 0x5ee5a1edu;
#define XRC_DWRAPP(a, n, pa_) { u8 *const xm_ = xrc_mem; XEA_T e_ = c->esp; u32 ra_ = MX32(e_); (void)xm_; \
	c->eax = xd_##a(c, e_, c->ecx, c->edx, XRC_UNPAREN pa_); c->esp = (u32)(e_ + 4u + (n)); c->eip = ra_; }
#define XCALLMDK(tgt, fn, m_) { XRC_XOUT_ XCALLDK(tgt, fn, m_) XRC_XIN_ }
#define XCALLXMDK(tgt, kin_, kout_, fn, m_) { XRC_XOUT_ XCALLXDK(tgt, kin_, kout_, fn, m_) XRC_XIN_ }
#define XRC_FRET(v) (c->st0 = (double)(v))
/* x_ra_: the return address the next call pushes (set by the translation just before it: a constant, the original's) */
#define XRC_LOCALS u32 x_ra_; double x_fret, x_fa[2];
/* the guest x87 control word: c->fcw (per thread) */
#define XRC_FCW_INIT { x_fcw = c->fcw; }
#define XRC_FLDCW(v_) { x_fcw = c->fcw = (u16)(v_); }

#endif
/* per-call-site xmm sync (xrc_translator XRC_XMASK, default on): a direct call from a function that keeps guest xmm
 * registers in locals (X, the ones it names: XRC_XN_) moves to c->x before it, and back after, only the registers
 * xm_ says the callee's whole call tree can touch (its translations' X / XI / c->x, transitively; 0xff: unknown --
 * the dispatcher, an override not known xmm-free). A register the callee cannot touch keeps its value in the local
 * (c->x may then be stale; the function's returns, other calls and the dispatcher still sync every register it has).
 * The masks are constants: the ifs fold away. */
#define XRC_XOUTM_(xm_) { if ((xm_) & XRC_XN_ & XRC_XS_ & 1) { XRC_XPZ(0) c->x[0] = X[0]; } if ((xm_) & XRC_XN_ & XRC_XS_ & 2) { XRC_XPZ(1) c->x[1] = X[1]; } \
	if ((xm_) & XRC_XN_ & XRC_XS_ & 4) { XRC_XPZ(2) c->x[2] = X[2]; } if ((xm_) & XRC_XN_ & XRC_XS_ & 8) { XRC_XPZ(3) c->x[3] = X[3]; } if ((xm_) & XRC_XN_ & XRC_XS_ & 16) { XRC_XPZ(4) c->x[4] = X[4]; } \
	if ((xm_) & XRC_XN_ & XRC_XS_ & 32) { XRC_XPZ(5) c->x[5] = X[5]; } if ((xm_) & XRC_XN_ & XRC_XS_ & 64) { XRC_XPZ(6) c->x[6] = X[6]; } if ((xm_) & XRC_XN_ & XRC_XS_ & 128) { XRC_XPZ(7) c->x[7] = X[7]; } }
#define XRC_XINM_(xm_) { if ((xm_) & XRC_XN_ & XRC_XF_ & 1) X[0] = c->x[0]; if ((xm_) & XRC_XN_ & XRC_XF_ & 2) X[1] = c->x[1]; \
	if ((xm_) & XRC_XN_ & XRC_XF_ & 4) X[2] = c->x[2]; if ((xm_) & XRC_XN_ & XRC_XF_ & 8) X[3] = c->x[3]; if ((xm_) & XRC_XN_ & XRC_XF_ & 16) X[4] = c->x[4]; \
	if ((xm_) & XRC_XN_ & XRC_XF_ & 32) X[5] = c->x[5]; if ((xm_) & XRC_XN_ & XRC_XF_ & 64) X[6] = c->x[6]; if ((xm_) & XRC_XN_ & XRC_XF_ & 128) X[7] = c->x[7]; }
#define XCALLMDS(tgt, fn, xm_) { XRC_XOUTM_(xm_) XCALLD(tgt, fn) XRC_XINM_(xm_) }
#define XCALLXMDS(tgt, kin_, kout_, fn, xm_) { XRC_XOUTM_(xm_) XCALLXD(tgt, kin_, kout_, fn) XRC_XINM_(xm_) }
#define XCALLMDKS(tgt, fn, m_, xm_) { XRC_XOUTM_(xm_) XCALLDK(tgt, fn, m_) XRC_XINM_(xm_) }
#define XCALLXMDKS(tgt, kin_, kout_, fn, m_, xm_) { XRC_XOUTM_(xm_) XCALLXDK(tgt, kin_, kout_, fn, m_) XRC_XINM_(xm_) }
#define XCALLMRDKS(tgt, fn, m_, xm_) { XRC_XOUTM_(xm_) XCALLRDK(tgt, fn, m_) XRC_XINM_(xm_) }
#define XCALLMRDKPS(tgt, fn, pa_, m_, xm_) { XRC_XOUTM_(xm_) XCALLRDKP(tgt, fn, pa_, m_) XRC_XINM_(xm_) }
/* (xrc_translator XRC_XMASK_ABI=1, opt-in: a call to a computed target -- a vtable, a function pointer -- with no xmm
 * sync: the 32-bit MSVC ABI passes and returns nothing in xmm there, and all of them are volatile across it) */
#define XCALLMA(tgt) XCALL(tgt)
#define XCALLXMA(tgt, kin_, kout_) XCALLX(tgt, kin_, kout_)
/* -DXRC_XMASK_CHECK (in XRC_PAGE_DEFS; a test build): every register synced as before, and after the call the ones
 * the mask left out are compared with what the caller had -- a difference means the callee's mask was wrong
 * (xrc_xmask_bad logs the page line, the mask and the register: xrc_rt.c) */
#ifdef XRC_XMASK_CHECK
void xrc_xmask_bad(const char *file, int line, unsigned xm, int k);
#define XRC_XMCHK1_(xm_, k_) if (!((xm_) & (1u << (k_))) && (XRC_XN_ & (1u << (k_))) && \
	(c->x[k_].u[0] != X[k_].u[0] || c->x[k_].u[1] != X[k_].u[1] || c->x[k_].u[2] != X[k_].u[2] || c->x[k_].u[3] != X[k_].u[3])) \
	xrc_xmask_bad(__FILE__, __LINE__, (xm_), (k_));
#define XRC_XMCHK_(xm_) { XRC_XMCHK1_(xm_, 0) XRC_XMCHK1_(xm_, 1) XRC_XMCHK1_(xm_, 2) XRC_XMCHK1_(xm_, 3) \
	XRC_XMCHK1_(xm_, 4) XRC_XMCHK1_(xm_, 5) XRC_XMCHK1_(xm_, 6) XRC_XMCHK1_(xm_, 7) }
#undef XRC_XOUTM_
#undef XRC_XINM_
#define XRC_XOUTM_(xm_) XRC_XOUT_
#define XRC_XINM_(xm_) { XRC_XMCHK_(xm_) XRC_XIN_ }
#endif
#endif
