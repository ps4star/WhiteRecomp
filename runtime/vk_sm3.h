/* vk_sm3.h - Direct3D 9 shader model 3 bytecode (vs_3_0 / ps_3_0) translated to SPIR-V for Vulkan (vk_sm3.c).
 *
 * The interface the translated shaders have (vk_d3d9.c builds its pipelines and descriptor sets on it):
 *   set 0, binding 0 (vertex) / 1 (pixel): uniform block {vec4 c[256]; ivec4 i[16]; ivec4 b[16];} -- the D3D
 *     constant registers (b: .x nonzero = true). Constants a shader defines itself (def / defi / defb) are its own.
 *   set 0, binding 2 + s: pixel sampler s (0..15); binding 18 + s: vertex sampler s (0..3). Combined image samplers
 *     of the dimension the shader declares (Sm3Info.sampler).
 *   push constants: vec4 posfix (offset 0, vertex: gl_Position.xy += posfix.xy * gl_Position.w -- D3D9's pixel centres;
 *     posfix.zw: the SM3_INTERLACE variant's vPos offset, else unused); int alpha_func (16), float alpha_ref (20), float fieldofs (24: SM3_FIELD_SAMPLERS) (pixel: D3D9 alpha test on oC0.a; func D3DCMP_*,
 *     8 = ALWAYS: none).
 *   vertex inputs: location = the v# register (Sm3Info.in_usage / in_index: the declaration's semantic for it).
 *   vertex outputs / pixel inputs: location sm3_location(usage, index) (the same for every shader: they link by
 *     semantic, as D3D9's do). */
#ifndef VK_SM3_H
#define VK_SM3_H
#include <stdint.h>

#define SM3_UBO_SIZE (256 * 16 + 16 * 16 + 16 * 16)
#define SM3_PUSH_SIZE 32
/* a vertex shader's input v# is multiplied by the specialization constants SM3_SPEC_SCALE + 4 * # + component (floats,
 * 1 by default) and, when SM3_SPEC_ROUND + # (a bool, false by default) is true, rounded: so a GPU without the scaled
 * vertex formats (UBYTE4 / SHORT2 / SHORT4 / UDEC3 as R8G8B8A8_USCALED ...: Adreno) reads them as UNORM / SNORM and
 * gets the same integers back (vk_d3d9.c decl_sub) */
#define SM3_SPEC_SCALE 100
#define SM3_SPEC_ROUND 200
/* (sm3_finite 1) a pixel shader's input at location L reads as 0 when SM3_SPEC_NOIN + L (a bool, false by default) is
 * true: the vertex shader it is drawn with has no such output (Sm3Info.io: FF13 has pairs whose pixel shader declares a
 * TEXCOORD4 the vertex shader does not write). Undefined in Vulkan; AMD's GPUs give 0 */
#define SM3_SPEC_NOIN 240

typedef struct {
	int ps;                      /* a pixel shader */
	uint32_t *spirv;             /* malloc'd */
	uint32_t nwords;
	uint32_t in_mask;            /* the v# declared (vertex: attributes) */
	uint8_t in_usage[16], in_index[16];
	uint8_t sampler[20];         /* per s#: 0 none, 2 2D, 3 cube, 4 volume (pixel 0..15, vertex 16..19) */
	uint32_t max_const;          /* c registers read: below this (relative reads: 256) */
	int writes_depth;
	int kills;                   /* (pixel) has a texkill: may discard pixels */
	int uses_vpos;               /* (pixel) reads vPos, the pixel's position */
	uint32_t io;                 /* the interface locations (vertex: written; pixel: declared), bit L */
	uint32_t uses_ib;            /* reads the uniform block's integer constants (1: i#) / booleans (2: b#) */
} Sm3Info;

/* 0 and a message in err when the bytecode uses something not translated */
int sm3_translate(const uint32_t *code, uint32_t nwords, Sm3Info *out, char *err, int errlen);
/* flags: SM3_NO_ALPHA_TEST -- a pixel shader without the alpha test (no discard in it: the GPU can then test depth
 * before the shader runs), for draws with the alpha test off */
#define SM3_NO_ALPHA_TEST 1
/* SM3_NO_DEPTH_OUT -- a pixel shader's oDepth not written (the rasterized depth kept: the GPU can test depth before
 * it runs), for draws whose depth buffer nothing reads but their own depth tests */
#define SM3_NO_DEPTH_OUT 2
/* SM3_VELOCITY -- (vertex shaders) the motion-vector variant (vk_velo.h, 2026-12-01): the shader's code runs twice, first
 * with last frame's constants (set 1 binding 1: the same block's layout -- the pixel shader's binding, made visible to
 * the vertex stage), then with this frame's (binding 0); gl_Position as the shader's own (with posfix), and two outputs:
 * location 0 this frame's position, location 1 last frame's (both before posfix -- unjittered). No other outputs. */
#define SM3_VELOCITY 4
/* SM3_INTERLACE -- (pixel shaders) the interlaced variant (vk_il.h, XRC_INTERLACE, 2026-12-11): drawn into a field of
 * the whole width and half the height (one sample), a frame of parity p its rows 2j + p. vPos the full-size pixel's,
 * (FragCoord.x, FragCoord.y x 2) + posfix.zw; dsy halved and the implicit level-of-detail texture reads made with
 * gradients (dx, dy / 2) -- the full-size picture's mip levels, along each axis. */
#define SM3_INTERLACE 16
/* SM3_FIELD_SAMPLERS(mask) -- (pixel shaders) the samplers of mask (bit s: s#) read a field of a whole image (vk_il.h:
 * field sampling): their coordinates' y plus the push constant fieldofs (offset 24) -- the field's rows lie half a row
 * of the whole image over from where they would in it. */
#define SM3_FIELD_SAMPLERS(mask) ((int)(((unsigned)(mask) & 0xffffu) << 16))
/* D3D9's arithmetic has no infinities: rcp and rsq of 0 are FLT_MAX, nrm of a zero vector is 0, log of 0 is -FLT_MAX, and
 * a saturated NaN is 0. SPIR-V's division, InverseSqrt and Log2 give infinity there and the next multiplication by 0 a
 * NaN, whose picture depends on the GPU (its clamp may give 0 or 1). sm3_finite 1: as D3D9 (vk_d3d9.c: on Qualcomm's GPUs,
 * XRC_SM3_FINITE=0 / 1 anywhere); set before any shader is translated. 2 (tools): the plain translation, a pixel shader's
 * color with a NaN or an infinity in it drawn magenta. 1 also: an input the vertex shader does not write reads as 0
 * (SM3_SPEC_NOIN), and a vertex shader writes its point size, 1 (points without one are undefined). */
extern int sm3_finite;
/* 1: a 2D texture read never has a slope of exactly 0 (a few millionths added to its coordinate, another in each pixel of a
 * 2 x 2 block: 1/40 of a texel at most in a 4096 texture). The games' skins read their detail maps at one fixed point; the
 * level is then log2(0) and the anisotropy 0 / 0, which Vulkan defines (level 0, no anisotropy) and desktop GPUs do, but
 * phones' may not: Lightning's skin brown and a line down her face on a Mali (2026-12-28). vk_d3d9.c: on the GPUs without
 * the BC formats, XRC_SM3_FLAT_LOD=0 / 1 anywhere; set before any shader is translated. */
extern int sm3_flat_lod;
int sm3_translate_ex(const uint32_t *code, uint32_t nwords, Sm3Info *out, char *err, int errlen, int flags);
void sm3_free(Sm3Info *s);
/* the interface location of a vertex output / pixel input semantic (D3DDECLUSAGE, index) */
int sm3_location(int usage, int index);

/* Fusing two full-screen pixel shaders (vk_d3d9.c, the passes merged): a's output, which b samples at its own pixel
 * from sampler zs, computed in b instead. sm3_fuse writes the ps_3_0 bytecode of the pair: b's declarations, a's (its
 * temporaries, constants and samplers moved past b's: r# + r_off, c# + c_off, s# + s_off; its inputs read from b's of
 * the same semantic), a's code with oC0 into a temporary -- saturated and rounded to 8 bits, as the A8R8G8B8 target
 * a wrote kept it -- then b's code with each `texld r, v, s<zs>` a copy of that temporary. 0 (and err) when either
 * shader has something not moved this way (flow control, i# / b# / relative addressing, texkill, outputs other than
 * oC0 in a, other reads of s<zs> in b). */
typedef struct {
	uint32_t c_off, s_off;           /* a's c# and s# in the fused shader: + these */
	uint32_t a_samplers;             /* the s# a declares (bits) */
	uint32_t a_consts;               /* a's c#: below this */
	uint32_t n_in;                   /* a's inputs: their semantics (b's v# of the same) */
	uint8_t in_usage[10], in_index[10];
	uint8_t tc_usage, tc_index;      /* the semantic of the v# b's texld from s<zs> reads */
	uint32_t dim_c; /* (sm3_inline: the constant that is 1 / the first one's target's size, 0 none) */
} Sm3Fuse;
uint32_t sm3_fuse(const uint32_t *a, uint32_t na, const uint32_t *b, uint32_t nb, uint32_t zs, uint32_t *out, uint32_t cap, Sm3Fuse *f, char *err, int errlen);
/* (vk_sm3_inline.h) b with its reads of s<zs> replaced by a's code run at their coordinate; fmt: a's target's D3D format
 * (21 A8R8G8B8, 22 X8R8G8B8, 114 R32F). f as sm3_fuse's; tc_usage 255: the coordinate is not an input itself */
uint32_t sm3_inline(const uint32_t *a, uint32_t na, const uint32_t *b, uint32_t nb, uint32_t zs, int fmt, uint32_t *out, uint32_t cap, Sm3Fuse *f, char *err, int errlen);
/* A vs_3_0 shader's straight-line arithmetic run for one vertex (mov add sub mad mul rcp rsq dp3 dp4 min max), to
 * compare two draws' vertices: c the constants (256 x 4), in() an input of a semantic. Outputs: o#'s values and
 * semantics (omask: the o# written). 0 when the shader has anything else. */
int sm3_vs_eval(const uint32_t *code, uint32_t n, const float *c, int (*in)(void *ud, int usage, int index, float v[4]), void *ud,
                float out[12][4], uint8_t ousage[12], uint8_t oindex[12], uint32_t *omask);

#include "xrc_quiet.h" /* (-DXRC_NO_TOOLS: nothing printed) */
#endif
