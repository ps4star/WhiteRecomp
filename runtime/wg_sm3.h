/* wg_sm3.h - D3D9 shader model 3 bytecode to WGSL (wg_sm3.c) for the browser's WebGPU backend (wg_d3d9.c). */
#ifndef WG_SM3_H
#define WG_SM3_H
#include <stdint.h>

#define WG_MAX_LOC 28  /* interstage locations (wg_sm3_location) */
#define WG_MAX_DEFS 64
/* the vertex shader's inputs, as the draw's declaration gives them (WgVariant.vin) */
enum { WG_VIN_FLOAT = 0, WG_VIN_SINT = 1, WG_VIN_UINT = 2, WG_VIN_BGRA = 3, WG_VIN_NONE = 255 };
typedef struct {
	uint8_t vin[16];       /* (vertex) per v#: WG_VIN_* */
	uint32_t extra_loc;    /* (vertex) locations the pixel shader reads that this one does not write: zeros */
	int alpha_test;        /* (pixel) the alpha test in the shader (header af / aref) */
	int no_depth_out;      /* (pixel) oDepth not written */
} WgVariant;
typedef struct {
	int ps;
	uint32_t in_mask;
	uint8_t in_usage[16], in_index[16], in_loc[16];
	uint8_t sampler[20];   /* per s#: 0 none, 2 2D, 3 cube, 4 volume (pixel 0..15, vertex 16..19) */
	uint32_t samp_used;    /* the samplers the code reads (their bindings) */
	uint32_t max_const;    /* c registers read: below this (relative: all) */
	int rel;               /* relative constant reads: the defs go in the uploaded constants (def_reg / def_val) */
	int ndef;
	uint16_t def_reg[WG_MAX_DEFS];
	float def_val[WG_MAX_DEFS][4];
	uint32_t uses_ib;      /* 1: i#, 2: b# */
	uint32_t loc_mask;     /* vertex: locations written; pixel: locations read */
	uint32_t oc_mask;      /* pixel: oC# written */
	int writes_depth, kills, uses_vpos;
	int pos_out;           /* (vertex) o# + 1 of the position */
} WgInfo;

/* info always; the WGSL (malloc'd) into *out when out. 0 (and err) when not translated. */
int wg_sm3_translate(const uint32_t *code, uint32_t nwords, const WgVariant *var, WgInfo *info, char **out, char *err, int errlen);
int wg_sm3_location(int usage, int index);
#endif
