/* vk_velo.h - per-object motion vectors for FSR and DLSS (2026-12-01; included by vk_taa.h after vk_fsr.h).
 *
 * Why: mv.frag's motion vectors are the camera's alone -- every pixel's depth reprojected through last frame's and this
 * frame's view-projection. Right for the still world; wrong for anything that moves by itself: characters (their skinning,
 * their walk), monsters, cloth, a door. FSR got a reactive mask there and DLSS a bias-current-colour mask (11-30), i.e.
 * "take this frame's colour, not the history": on DLSS, players saw the characters shake on their own, the picture
 * around them steady (issue #39, v23). The fix is the true motion of each surface.
 *
 * How: each opaque scene draw (depth tested and written, not blended, into the scene targets TAA jitters) is recorded
 * as it is drawn -- its pipeline key, buffers, draw numbers, push constants, viewport and a copy of its vertex shader's
 * constants. A draw is known again next frame by a key (its vertex shader, buffers, first index, counts, and how many
 * draws with the same before it this frame), so last frame's constants for it are at hand. At the resolve (fsr_copy /
 * dlss_copy, after mv.frag), the draws that have both are drawn again into the motion vectors (fsr_mv) with the scene's
 * depth (tested LESS_OR_EQUAL with a small bias toward the camera, not written): their vertex shader's SM3_VELOCITY
 * variant (vk_sm3.h: its code run with last frame's constants, then this frame's) and velo.frag (where the point was
 * minus where it is, UV units). What no draw of them covers keeps the camera's vector; a draw seen for the first time,
 * likewise. XRC_VELO=0: off (the camera's vectors only, as before). Tools: XRC_VELO_LOG=1 a line every 300 frames. */

#define VELO_MAXREC 4096
#define VELO_PIPES 2048
typedef struct {
	unsigned long long key;
	PKey pk;
	Shader *vs;
	const Obj *vso;
	VkBuffer vb[16];
	VkDeviceSize vo[16];
	u32 used;
	int indexed;
	VkBuffer ib;
	VkDeviceSize io;
	VkIndexType it;
	u32 nidx, nv, ninst;
	int32_t vofs;
	float pc[8];
	VkViewport vp;
	VkRect2D sc;
	float dbc, dbs;
	u32 coff, ncon; /* (its constants: this frame's arena, float4s from coff; ncon of them) */
	u32 dsf;
	Res *z;         /* (its depth buffer: drawn again only against that) */
	short vpr, wvp, wr; /* (its camera registers, taa_vp_reg: viewProj, worldViewProj, world; -1 none) */
	u32 cm[8], wm[8];   /* (taa_vp_cm / taa_vp_wm: the registers following the camera, and the world-view ones) */
	u32 dm[8];          /* (taa_vp_dm: the registers it reads -- less the bones, taa_vp_jm, while its skinning bool is off) */
	int vi[64], vbo[16]; /* (its integer and boolean constants: a skinned mesh's loop counts -- the device's at the resolve made
	                      * arms stretch across the screen, 2026-12-01) */
} VeloRec;
static VeloRec *velo_rec;
static u32 velo_n;
static unsigned long long velo_frame = ~0ull;
static unsigned velo_epoch;
/* (constant arenas: this frame's, last frame's, the frame's before -- XIII-2 draws many meshes from two copies of their
 * buffers in turn, a frame each: such a draw is found two frames back, its motion halved) */
static float *velo_c[3]; static u32 velo_cn[3], velo_ccap[3];
static int velo_ci; /* (which arena is this frame's) */
static unsigned long long velo_af[3] = {~0ull, ~0ull, ~0ull}; /* (the frame each arena's records are of) */
/* last frame's draws: key -> (offset, count) in its arena */
#define VELO_HT 8192
static struct { unsigned long long key; u32 off, n; } velo_ht[3][VELO_HT]; /* (per arena: its records' keys) */
/* the occurrences of a draw's base key this frame (the same mesh drawn several times: told apart by order) */
static struct { unsigned long long base; u32 n; } velo_occ[VELO_HT];
static unsigned long long velo_occ_frame = ~0ull;
static struct { PKey k; VkPipeline p; u32 hash; } *velo_pipes; static u32 velo_npipes;
static VkShaderModule velo_fsm;
static int velo_on = -1, velo_log;
static unsigned velo_st_still, velo_st_rec, velo_st_drawn, velo_st_nopipe, velo_st_noprev, velo_st_made, velo_st_frames;

static int velo_enabled(void) {
	if (velo_on < 0) {
		const char *e = xrc_getenv("XRC_VELO");
		velo_on = !(e && *e == '0');
#ifndef XRC_NO_TOOLS
		velo_log = xrc_tool_env("XRC_VELO_LOG") != 0;
#endif
		if (velo_on) xrc_log("xrc: vulkan: motion vectors: per object (the scene's draws again, with last frame's constants)\n");
	}
	return velo_on && taa_on;
}
static u32 velo_hslot(unsigned long long k) { return (u32)((k * 0x9e3779b97f4a7c15ull) >> 51) & (VELO_HT - 1); }

/* the frame changed: this frame's records become last frame's (their keys and constants) */
static void velo_new_frame(void) {
	u32 i, h, p;
	if (velo_frame == frame_no) return;
	/* (the arena just filled: its keys -- looked up a frame and two frames on, velo_draw checks which frame it was) */
	memset(velo_ht[velo_ci], 0, sizeof velo_ht[0]);
	for (i = 0; i < velo_n; i++) {
		h = velo_hslot(velo_rec[i].key);
		for (p = 0; p < 32; p++, h = (h + 1) & (VELO_HT - 1)) if (!velo_ht[velo_ci][h].key) {
			velo_ht[velo_ci][h].key = velo_rec[i].key; velo_ht[velo_ci][h].off = velo_rec[i].coff; velo_ht[velo_ci][h].n = velo_rec[i].ncon;
			break;
		}
	}
	velo_af[velo_ci] = velo_frame;
	velo_ci = (velo_ci + 1) % 3;
	velo_af[velo_ci] = ~0ull;
	velo_n = 0;
	velo_cn[velo_ci] = 0;
	velo_frame = frame_no;
	velo_epoch = ring_epoch;
}
/* (be_draw2) a scene draw, just recorded: kept for the motion vectors. base: its identity (vertex shader, buffers, first
 * index, counts); the arguments as be_draw2 drew it */
static unsigned velo_rej[8]; /* (tools log: draws not recorded -- off / in an effect, not opaque depth-writing, a sampling VS, the ring started over) */
static void velo_record(unsigned long long base, const PKey *k, Shader *vs, const Obj *vso, const VkBuffer *vb, const VkDeviceSize *vo, u32 used,
                        int indexed, VkBuffer ib, VkDeviceSize io, VkIndexType it, u32 nidx, u32 nv, u32 ninst, int32_t vofs, const float *pc,
                        float dbc, float dbs) {
	VeloRec *r;
	u32 h, p, nc, j;
	unsigned long long key;
	velo_rej[7]++;
	if (!velo_enabled() || in_fx || !r_dres) { velo_rej[0]++; return; }
	/* (opaque depth-tested draws: the surface the depth holds -- depth-writing (XIII), or drawn over a depth pass of their
	 * own without writing it (XIII-2: zw 0, LESSEQUAL); drawn again with the depth test, a surface not the nearest is hidden) */
	if (!k->zt || (k->be & 1) || k->ms > 1 || k->nrt < 1) { velo_rej[1]++; return; }
	for (j = 16; j < 20; j++) if (vs->info.sampler[j]) { velo_rej[2]++; return; } /* (a vertex shader sampling a texture: not drawn again -- no samplers bound) */
	if (velo_frame != frame_no) velo_new_frame();
	if (velo_epoch != ring_epoch) { velo_rej[3]++; return; } /* (the ring started over this frame: the records' streamed buffers are gone) */
	if (!velo_rec && !(velo_rec = (VeloRec *)malloc(sizeof *velo_rec * VELO_MAXREC))) return;
	if (velo_n >= VELO_MAXREC) { velo_rej[4]++; return; }
	/* this draw's occurrence of its base key */
	if (velo_occ_frame != frame_no) { memset(velo_occ, 0, sizeof velo_occ); velo_occ_frame = frame_no; }
	h = velo_hslot(base);
	for (p = 0; p < 32; p++, h = (h + 1) & (VELO_HT - 1)) if (!velo_occ[h].base || velo_occ[h].base == base) break;
	if (p == 32) { velo_rej[5]++; return; }
	velo_occ[h].base = base;
	/* (w_occ: the draw's number in the game's own order, where vk_sort.h / vk_cull.h make the draws in another or not all) */
	key = (base ^ ((unsigned long long)(w_occ != ~0u ? w_occ : velo_occ[h].n++) * 0xc2b2ae3d27d4eb4full)) | 1;
	/* its constants */
	nc = vs->info.max_const < 256 ? vs->info.max_const : 256;
	if (!nc) nc = 1;
	if (velo_cn[velo_ci] + nc > velo_ccap[velo_ci]) {
		u32 cap = velo_ccap[velo_ci] ? velo_ccap[velo_ci] * 2 : 65536;
		float *n;
		while (cap < velo_cn[velo_ci] + nc) cap *= 2;
		if (!(n = (float *)realloc(velo_c[velo_ci], (size_t)cap * 16))) return;
		velo_c[velo_ci] = n; velo_ccap[velo_ci] = cap;
	}
	r = &velo_rec[velo_n++];
	r->key = key; r->pk = *k; r->vs = vs; r->vso = vso;
	memcpy(r->vb, vb, sizeof r->vb); memcpy(r->vo, vo, sizeof r->vo);
	r->used = used; r->indexed = indexed; r->ib = ib; r->io = io; r->it = it;
	r->nidx = nidx; r->nv = nv; r->ninst = ninst; r->vofs = vofs;
	memcpy(r->pc, pc, sizeof r->pc);
	{ /* (the viewport and scissor as set_viewport_scissor made them -- not half resolution: in_fx is never recorded) */
		float x = (float)(int)dev.vp[0], y = (float)(int)dev.vp[1], w = (float)dev.vp[2], hh = (float)dev.vp[3];
		r->vp.x = x; r->vp.y = y + hh; r->vp.width = w; r->vp.height = -hh;
		r->vp.minDepth = f32(dev.vp[4]); r->vp.maxDepth = f32(dev.vp[5]);
		r->sc.offset.x = 0; r->sc.offset.y = 0; r->sc.extent = cur_extent;
		if (dev.rs[174]) {
			int l = (int)dev.scissor[0], t = (int)dev.scissor[1], rr = (int)dev.scissor[2], b = (int)dev.scissor[3];
			if (l < 0) l = 0;
			if (t < 0) t = 0;
			if (rr > (int)cur_extent.width) rr = (int)cur_extent.width;
			if (b > (int)cur_extent.height) b = (int)cur_extent.height;
			r->sc.offset.x = l; r->sc.offset.y = t;
			r->sc.extent.width = rr > l ? (u32)(rr - l) : 0; r->sc.extent.height = b > t ? (u32)(b - t) : 0;
		}
	}
	r->dbc = dbc; r->dbs = dbs; r->dsf = k->dsf; r->z = r_dres;
	{ int a, b, d3; r->vpr = (short)taa_vp_reg(vso, &a, &b, &d3); r->wvp = (short)a; r->wr = (short)b; memcpy(r->cm, taa_vp_cm, sizeof r->cm); memcpy(r->wm, taa_vp_wm, sizeof r->wm);
	  memcpy(r->dm, taa_vp_dm, sizeof r->dm);
	  if (taa_vp_skb >= 0 && !dev.vsb[taa_vp_skb]) { int q; for (q = 0; q < 8; q++) r->dm[q] &= ~taa_vp_jm[q]; } }
	memcpy(r->vi, dev.vsi, sizeof r->vi); memcpy(r->vbo, dev.vsb, sizeof r->vbo);
	r->coff = velo_cn[velo_ci]; r->ncon = nc;
	memcpy(velo_c[velo_ci] + (size_t)r->coff * 4, dev.vsf, (size_t)nc * 16);
	velo_cn[velo_ci] += nc;
	velo_st_rec++;
}
/* (the still test) whether a change of register q is the object's own motion -- not a register it does not read, nor the
 * camera's (its view-projection; its viewITMatrix, an eye position; a world-view one while its world is the same) */
static int velo_counts(const VeloRec *r, u32 q, int wsame) {
	if (q < 256 && !(r->dm[q >> 5] >> (q & 31) & 1)) return 0;
	if (r->vpr >= 0 && q >= (u32)r->vpr && q < (u32)r->vpr + 4) return 0;
	if (wsame && r->wvp >= 0 && q >= (u32)r->wvp && q < (u32)r->wvp + 4) return 0;
	if (q < 256 && (r->cm[q >> 5] >> (q & 31) & 1)) return 0;
	if (wsame && q < 256 && (r->wm[q >> 5] >> (q & 31) & 1)) return 0;
	return 1;
}
/* a record's velocity pipeline: its key with the motion vectors' targets (f0: the vectors; RGBA8: the reactive mask,
 * cleared where an object's own vector is written) and state (made here: a few a frame) */
static VkPipeline velo_pipe(const VeloRec *r, VkFormat f0, int rx, int *budget) {
	PKey k = r->pk;
	u32 h, i;
	VkPipeline p;
	VkShaderModule vm;
	k.ps = 0xffffffffu; /* (velo.frag) */
	k.nrt = rx ? 2 : 1; memset(k.rtf, 0, sizeof k.rtf); k.rtf[0] = (u32)f0; if (rx) k.rtf[1] = VK_FORMAT_R8G8B8A8_UNORM;
	memset(k.wm, 0, sizeof k.wm); k.wm[0] = f0 == VK_FORMAT_R16G16_SFLOAT ? 3 : 15; k.wm[1] = rx ? 15 : 0;
	k.be = k.sb = k.db = k.bo = k.sba = k.dba = k.boa = 0;
	k.at = k.a2c = k.atoc = k.nz = 0; k.ms = 0;
	k.zt = 1; k.zw = 0; k.zf = k.zf == 5 || k.zf == 7 ? 7 : 4; /* (LESS(EQUAL) -> LESSEQUAL; GREATER(EQUAL), a reversed depth -> GREATEREQUAL) */
	k.st = 0; k.s2 = 0; memset(k.sf, 0, sizeof k.sf);
	k.dbias = 1;
	h = hash_key(&k);
	for (i = 0; i < velo_npipes; i++) if (velo_pipes[i].hash == h && !memcmp(&velo_pipes[i].k, &k, sizeof k)) return velo_pipes[i].p;
	if (*budget <= 0 || velo_npipes >= VELO_PIPES) return VK_NULL_HANDLE;
	if (!velo_pipes && !(velo_pipes = calloc(VELO_PIPES, sizeof *velo_pipes))) return VK_NULL_HANDLE;
	(*budget)--;
	if (!velo_fsm) {
		VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
		mi.codeSize = sizeof VELO_FRAG_SPV; mi.pCode = VELO_FRAG_SPV;
		if (vkCreateShaderModule(vd, &mi, 0, &velo_fsm) != VK_SUCCESS) { velo_fsm = VK_NULL_HANDLE; velo_on = 0; return VK_NULL_HANDLE; }
	}
	if (!r->vs->mod_velo && !r->vs->velo_bad) {
		if (r->vso && r->vso->mem && r->vso->size >= 8) r->vs->mod_velo = module_ex((const u32 *)(xrc_mem + r->vso->mem), r->vso->size / 4, SM3_VELOCITY, 0);
		if (!r->vs->mod_velo) { r->vs->velo_bad = 1; if (velo_log) xrc_log("xrc: vulkan: motion vectors: vertex shader %u has no velocity variant\n", r->vs->serial); }
	}
	vm = r->vs->mod_velo;
	p = vm ? make_pipeline(&k, vm, velo_fsm) : VK_NULL_HANDLE;
	velo_pipes[velo_npipes].k = k; velo_pipes[velo_npipes].p = p; velo_pipes[velo_npipes].hash = h; velo_npipes++; /* (a failure kept too: not tried again) */
	velo_st_made++;
	return p;
}
/* this frame's recorded draws again, into mvt (its vectors: rg; a = 1) and rxt (the reactive mask: 0), against the
 * scene depth z. FSR / DLSS: after mv.frag wrote the camera's vectors into fsr_mv and the mask into fsr_rx (loaded);
 * TAA: into an image of their own, cleared, rxt 0 (clear 1; taa.frag takes any other than 0, 0 for an object's own vector). The draws made */
static u32 velo_draw(Res *mvt, Res *rxt, Res *z, u32 w, u32 h, int clear) {
	VkRenderingAttachmentInfo ca[2] = {{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}}, da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
	u32 i, ndraw = 0, k;
	int budget = 4, begun = 0, stencil;
	if (!velo_enabled() || velo_frame != frame_no || !velo_n || velo_epoch != ring_epoch || !mvt || !z || !z->depth) goto done;
	stencil = z->fmt == VK_FORMAT_D24_UNORM_S8_UINT || z->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT || z->fmt == VK_FORMAT_D16_UNORM_S8_UINT;
	/* (the constants: 2 blocks a draw from the ring -- not if that would start the ring over: the recorded buffers are in it) */
	if (!ring_fits((VkDeviceSize)velo_n * 2 * (SM3_UBO_SIZE + 256), 256)) goto done;
	for (i = 0; i < velo_n; i++) {
		VeloRec *r = &velo_rec[i];
		u32 hs, p, poff = 0, pn = 0, found = 0, pa_i = 0, t;
		VkPipeline pipe;
		VkDeviceSize uo[2];
		float *u0, *u1;
		VkDeviceSize al = props.limits.minUniformBufferOffsetAlignment > 16 ? props.limits.minUniformBufferOffsetAlignment : 16;
		if (r->z != z || r->dsf != (u32)z->fmt) continue;
		for (t = 1; t <= 2 && !found; t++) { /* (last frame's draw; else the one two frames back: XIII-2's buffers in turn) */
			u32 a = (u32)(velo_ci + 3 - (int)t) % 3;
			if (velo_af[a] + t != frame_no) continue;
			for (p = 0, hs = velo_hslot(r->key); p < 32; p++, hs = (hs + 1) & (VELO_HT - 1)) {
				if (!velo_ht[a][hs].key) break;
				if (velo_ht[a][hs].key == r->key) { poff = velo_ht[a][hs].off; pn = velo_ht[a][hs].n; found = t; pa_i = a; break; }
			}
		}
		if (!found || pn != r->ncon) { velo_st_noprev++; continue; }
		{ /* (nothing changed but the camera -- its view-projection, and a worldViewProj with the world the same: a still
		   * object, the camera's vector is its own; most of the scene's draws while the camera moves) */
			const float *pa = velo_c[pa_i] + (size_t)poff * 4, *ca_ = velo_c[velo_ci] + (size_t)r->coff * 4;
			int wsame = r->wr >= 0 && r->wr + 4 <= (int)r->ncon && !memcmp(pa + r->wr * 4, ca_ + r->wr * 4, 64);
			u32 q, moved = 0;
			for (q = 0; q < r->ncon && !moved; q++) {
				if (!velo_counts(r, q, wsame)) continue;
				moved = memcmp(pa + q * 4, ca_ + q * 4, 16) != 0;
			}
			if (!moved) { velo_st_still++; continue; }
			if (velo_log) { /* (tools: what changed, for a few draws) */
				static int said; static unsigned long long sf;
				if (frame_no % 600 == 0 && sf != frame_no) { sf = frame_no; said = 0; } /* (a few draws every 600 frames) */
				if (said < 6) {
					char b[512]; size_t bl = 0;
					for (q = 0; q < r->ncon && bl + 16 < sizeof b; q++) if (memcmp(pa + q * 4, ca_ + q * 4, 16) && velo_counts(r, q, wsame)) bl += (size_t)snprintf(b + bl, sizeof b - bl, " c%u", q);
					said++;
					xrc_log("xrc: vulkan: motion vectors: vs %p (vp c%d wvp c%d w c%d, world %s) changed:%s\n", (const void *)r->vso, r->vpr, r->wvp, r->wr, wsame ? "same" : "moved", b);
				}
			}
		}
		if (!(pipe = velo_pipe(r, mvt->fmt, rxt != 0, &budget))) { velo_st_nopipe++; continue; }
		if (!begun) {
			int q;
			bq_add(mvt, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); if (rxt) bq_add(rxt, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
			bq_add(z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
			img_access(mvt, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
			if (rxt) img_access(rxt, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
			img_access(z, 0, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
			bq_go();
			ca[0].imageView = attach_view(mvt, 0, 0); if (rxt) ca[1].imageView = attach_view(rxt, 0, 0);
			for (q = 0; q < 2; q++) {
				ca[q].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
				ca[q].loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD; ca[q].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
				memset(&ca[q].clearValue, 0, sizeof ca[q].clearValue);
			}
			da.imageView = attach_view(z, 0, 0); da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
			da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			ri.renderArea.extent.width = w; ri.renderArea.extent.height = h;
			ri.layerCount = 1;
			ri.colorAttachmentCount = rxt ? 2 : 1; ri.pColorAttachments = ca;
			ri.pDepthAttachment = &da;
			if (stencil) ri.pStencilAttachment = &da;
			PP_MARK(0x7aa00001u, w, h, rxt ? 2 : 1, 1);
			vkCmdBeginRendering(cb, &ri);
			vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
			vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
			vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
			{ float bc[4] = {0, 0, 0, 0}; vkCmdSetBlendConstants(cb, bc); }
			begun = 1;
		}
		/* the constants: this frame's (binding 0) and last frame's (binding 1, the velocity variant's) */
		uo[0] = ring_alloc(SM3_UBO_SIZE, al, (void **)&u0);
		uo[1] = ring_alloc(SM3_UBO_SIZE, al, (void **)&u1);
		memcpy(u0, velo_c[velo_ci] + (size_t)r->coff * 4, (size_t)r->ncon * 16);
		memcpy(u1, velo_c[pa_i] + (size_t)poff * 4, (size_t)r->ncon * 16);
		{ /* (i#, b#: the draw's) */
			int j;
			memcpy((char *)u0 + 4096, r->vi, 256); memcpy((char *)u1 + 4096, r->vi, 256);
			for (j = 0; j < 16; j++) {
				int bb[4] = {r->vbo[j], 0, 0, 0};
				memcpy((char *)u0 + 4352 + 16 * j, bb, 16); memcpy((char *)u1 + 4352 + 16 * j, bb, 16);
			}
		}
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
		bind_consts(uo[0], uo[1]);
		{ /* (pad[0]: velo.frag's scale -- a half for a draw found two frames back) */
			float pcs[8];
			memcpy(pcs, r->pc, sizeof pcs);
			pcs[6] = found == 2 ? 0.5f : 1.0f;
			vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, SM3_PUSH_SIZE, pcs);
		}
		vkCmdSetViewport(cb, 0, 1, &r->vp);
		vkCmdSetScissor(cb, 0, 1, &r->sc);
		{ /* (a little toward the camera: the same surface passes, whatever the two shaders' rounding) */
			float sg = r->pk.zf == 5 || r->pk.zf == 7 ? 1.0f : -1.0f;
			vkCmdSetDepthBias(cb, r->dbc + sg * 16.0f / 16777216.0f * dbias_scale(0, r->dsf), 0.0f, r->dbs + sg * 1.0f);
		}
		for (k = 0; k < 16; k++) if (r->used & (1u << k)) vkCmdBindVertexBuffers(cb, k, 1, &r->vb[k], &r->vo[k]);
		if (r->indexed) {
			vkCmdBindIndexBuffer(cb, r->ib, r->io, r->it);
			vkCmdDrawIndexed(cb, r->nidx, r->ninst, 0, r->vofs, 0);
		} else vkCmdDraw(cb, r->nv, 1, 0, 0);
		ndraw++;
	}
	if (begun) { vkCmdEndRendering(cb); PP_MARK_END(); }
	velo_st_drawn += ndraw;
done:
	velo_st_frames++;
	if (velo_log && velo_st_frames >= 300) {
		xrc_log("xrc: vulkan: motion vectors: %u frames: %u draws recorded, %u drawn again, %u still, %u without last frame's, %u without a pipeline yet, %u pipelines made (%u); not recorded %u %u %u %u, max %u, occ %u, calls %u\n",
		        velo_st_frames, velo_st_rec, velo_st_drawn, velo_st_still, velo_st_noprev, velo_st_nopipe, velo_st_made, velo_npipes, velo_rej[0], velo_rej[1], velo_rej[2], velo_rej[3], velo_rej[4], velo_rej[5], velo_rej[7]);
		memset(velo_rej, 0, sizeof velo_rej);
		velo_st_still = velo_st_frames = velo_st_rec = velo_st_drawn = velo_st_noprev = velo_st_nopipe = velo_st_made = 0;
	}
	return ndraw;
}

/* ---- overlays and transparencies (2026-12-01, XIII-2 with DLSS: "the blue hazy fog in the Bresha Ruins leaves a ghost /
 * trail near the screen's edges"). Draws whose pixels the motion vectors do not describe, recorded as they are drawn and
 * drawn again at the resolve with their own shaders and textures into a mask:
 *   kind 0, an overlay: a 2D draw alpha-blended (SRCALPHA, INVSRCALPHA) over the scene before the resolve -- a vignette,
 *     a haze -- fixed to the screen while the history under it moves with the camera. Drawn over black (velo_ov: the
 *     premultiplied colour, the coverage in a); where the overlays here differ from the overlays at the point the
 *     history comes from (mv.frag, taa.frag: puv), the history holds another overlay than this frame -- a uniform tint,
 *     or a still camera, masks nothing.
 *   kind 1, a transparency: a jittered 3D draw blended without writing the depth -- fog sheets, haze, particles, glows --
 *     its pixels given the vector of the surface behind it. Drawn against the scene's depth (velo_tr: an alpha-blended
 *     one's coverage in a, an additive one's colour in rgb) -- FSR's reactive mask and DLSS's bias-current-colour mask
 *     take as much of it (mv.frag): more of this frame's colour where a transparency is (AMD's own advice for the
 *     reactive mask). TAA keeps its own neighbourhood clamp there.
 * FSR's reactive mask and DLSS's bias mask take both, TAA's blend the overlays'. XRC_VELO_OVERLAY=0: neither. */
#define VELO_MAXOV 512
typedef struct {
	PKey pk;
	VkShaderModule vm, pm;
	VkBuffer vb[16];
	VkDeviceSize vo[16];
	u32 used;
	int indexed;
	VkBuffer ib;
	VkDeviceSize io;
	VkIndexType it;
	u32 nidx, nv, ninst;
	int32_t vofs;
	float pc[8];
	VkViewport vp;
	VkRect2D sc;
	VkDeviceSize uo[2];
	VkDescriptorImageInfo ii[20];
	Res *rs[20];
	u32 dst[20], nw;
	int kind;  /* 0 an overlay, 1 a transparency */
	int vpos;  /* (its shader reads the pixel's position) */
	Res *z;    /* (a transparency) the depth it was tested against */
} VeloOv;
static VeloOv *velo_ov_rec;
static u32 velo_ov_n;
static unsigned long long velo_ov_frame = ~0ull;
static unsigned velo_ov_epoch;
static Res *velo_ov, *velo_tr;
static int velo_ov_on = -1;
static struct { PKey k; VkPipeline p; u32 hash; } velo_ovp[512]; static u32 velo_novp;
static void velo_overlay(int kind, const PKey *k, Shader *vs, Shader *ps, const VkBuffer *vb, const VkDeviceSize *vo, u32 used, int indexed, VkBuffer ib,
                         VkDeviceSize io, VkIndexType it, u32 nidx, u32 nv, u32 ninst, int32_t vofs, const float *pc) {
	VeloOv *r;
	if (velo_ov_on < 0) { const char *e = xrc_getenv("XRC_VELO_OVERLAY"); velo_ov_on = !(e && *e == '0'); }
	if (!velo_ov_on || !taa_on || in_fx || k->ms > 1 || k->nrt < 1) return;
	if (kind == 1 && (!r_dres || !velo_enabled())) return;
	if (velo_ov_frame != frame_no) { velo_ov_frame = frame_no; velo_ov_n = 0; velo_ov_epoch = ring_epoch; }
	if (velo_ov_epoch != ring_epoch || velo_ov_n >= VELO_MAXOV) return;
	if (!velo_ov_rec && !(velo_ov_rec = (VeloOv *)malloc(sizeof *velo_ov_rec * VELO_MAXOV))) return;
	r = &velo_ov_rec[velo_ov_n++];
	r->kind = kind; r->z = kind == 1 ? r_dres : 0; r->vpos = ps->info.uses_vpos;
	r->pk = *k; r->vm = vs->mod; r->pm = ps_module(ps, k);
	memcpy(r->vb, vb, sizeof r->vb); memcpy(r->vo, vo, sizeof r->vo);
	r->used = used; r->indexed = indexed; r->ib = ib; r->io = io; r->it = it;
	r->nidx = nidx; r->nv = nv; r->ninst = ninst; r->vofs = vofs;
	memcpy(r->pc, pc, sizeof r->pc);
	{
		float x = (float)(int)dev.vp[0], y = (float)(int)dev.vp[1], w = (float)dev.vp[2], hh = (float)dev.vp[3];
		r->vp.x = x; r->vp.y = y + hh; r->vp.width = w; r->vp.height = -hh;
		r->vp.minDepth = f32(dev.vp[4]); r->vp.maxDepth = f32(dev.vp[5]);
		r->sc.offset.x = 0; r->sc.offset.y = 0; r->sc.extent = cur_extent;
		if (dev.rs[174]) {
			int l = (int)dev.scissor[0], t = (int)dev.scissor[1], rr = (int)dev.scissor[2], b = (int)dev.scissor[3];
			if (l < 0) l = 0;
			if (t < 0) t = 0;
			if (rr > (int)cur_extent.width) rr = (int)cur_extent.width;
			if (b > (int)cur_extent.height) b = (int)cur_extent.height;
			r->sc.offset.x = l; r->sc.offset.y = t;
			r->sc.extent.width = rr > l ? (u32)(rr - l) : 0; r->sc.extent.height = b > t ? (u32)(b - t) : 0;
		}
	}
	r->uo[0] = velo_uo[0]; r->uo[1] = velo_uo[1];
	r->nw = velo_nw; memcpy(r->ii, velo_ii, sizeof r->ii); memcpy(r->dst, velo_dst, sizeof r->dst); memcpy(r->rs, velo_rs, sizeof r->rs);
	if (kind == 1) { u32 q; for (q = 0; q < r->nw; q++) if (r->rs[q] == r_dres) { velo_ov_n--; return; } } /* (one reading the depth it is tested against: not drawn again) */
}
/* the recorded draws of a kind drawn again into *img (w x h, cleared; kind 1 against the depth z): their count */
static u32 velo_ov_pass(int kind, Res **img, u32 w, u32 h, Res *z, int half) {
	VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
	VkWriteDescriptorSet wr[20];
	u32 i, q, n = 0;
	int begun = 0, stencil = 0;
	if (kind == 1) {
		if (!z || !z->depth) return 0;
		stencil = z->fmt == VK_FORMAT_D24_UNORM_S8_UINT || z->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT || z->fmt == VK_FORMAT_D16_UNORM_S8_UINT;
	}
	for (i = 0; i < velo_ov_n; i++) { /* (their textures readable again: one may have been drawn into since) */
		VeloOv *r = &velo_ov_rec[i];
		if (r->kind != kind || (kind == 1 && r->z != z)) continue;
		for (q = 0; q < r->nw; q++) if (r->rs[q]) { bq_add(r->rs[q], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); r->ii[q].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; }
	}
	for (i = 0; i < velo_ov_n; i++) {
		VeloOv *r = &velo_ov_rec[i];
		if (r->kind != kind || (kind == 1 && r->z != z)) continue;
		for (q = 0; q < r->nw; q++) if (r->rs[q]) img_access(r->rs[q], 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	}
	for (i = 0; i < velo_ov_n; i++) {
		VeloOv *r = &velo_ov_rec[i];
		PKey k = r->pk;
		VkPipeline p = VK_NULL_HANDLE;
		u32 hh;
		if (r->kind != kind || (kind == 1 && r->z != z)) continue;
		k.nrt = 1; memset(k.rtf, 0, sizeof k.rtf); k.rtf[0] = VK_FORMAT_R8G8B8A8_UNORM;
		memset(k.wm, 0, sizeof k.wm);
		k.st = k.s2 = 0; memset(k.sf, 0, sizeof k.sf); k.dbias = 0; k.ms = 0; k.a2c = k.atoc = 0;
		if (kind == 0) {
			k.wm[0] = 15;
			k.be = 1; k.sb = 5; k.db = 6; k.bo = 1; k.sba = 2; k.dba = 6; k.boa = 1; /* (over black: premultiplied colour, coverage) */
			k.zt = k.zw = 0; k.dsf = 0;
		} else if (r->pk.db == 6) {
			k.wm[0] = 8; /* (an alpha-blended one: its coverage, in a) */
			k.be = 1; k.sb = 5; k.db = 6; k.bo = 1; k.sba = 2; k.dba = 6; k.boa = 1;
			k.zw = 0;
		} else {
			k.wm[0] = 7; /* (an additive one: what it adds, in rgb) */
			k.be = 1; k.db = 2; k.bo = 1; k.sba = 2; k.dba = 2; k.boa = 1;
			k.zw = 0;
		}
		hh = hash_key(&k);
		for (q = 0; q < velo_novp; q++) if (velo_ovp[q].hash == hh && !memcmp(&velo_ovp[q].k, &k, sizeof k)) { p = velo_ovp[q].p; break; }
		if (q == velo_novp) {
			if (velo_novp >= 512 || !r->vm || !r->pm) continue;
			p = make_pipeline(&k, r->vm, r->pm);
			velo_ovp[velo_novp].k = k; velo_ovp[velo_novp].hash = hh; velo_ovp[velo_novp].p = p; velo_novp++;
			if (velo_log) xrc_log("xrc: vulkan: motion vectors: %s pipeline (%u)\n", kind ? "a transparency's" : "an overlay's", velo_novp);
		}
		if (!p) continue;
		if (!begun) {
			*img = fsr_image(*img, VK_FORMAT_R8G8B8A8_UNORM, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
			if (!*img) return 0;
			bq_add(*img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
			if (kind == 1) bq_add(z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
			img_access(*img, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
			if (kind == 1) img_access(z, 0, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
			bq_go();
			ca.imageView = attach_view(*img, 0, 0); ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			memset(&ca.clearValue, 0, sizeof ca.clearValue);
			ri.renderArea.extent.width = w; ri.renderArea.extent.height = h;
			ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
			if (kind == 1) {
				da.imageView = attach_view(z, 0, 0); da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
				da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
				ri.pDepthAttachment = &da;
				if (stencil) ri.pStencilAttachment = &da;
			}
			vkCmdBeginRendering(cb, &ri);
			vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
			vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
			vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
			{ float bc[4] = {0, 0, 0, 0}; vkCmdSetBlendConstants(cb, bc); }
			vkCmdSetDepthBias(cb, 0, 0, 0);
			begun = 1;
		}
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
		bind_consts(r->uo[0], r->uo[1]);
		memset(wr, 0, sizeof wr);
		for (q = 0; q < r->nw; q++) {
			wr[q].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[q].dstBinding = r->dst[q]; wr[q].descriptorCount = 1;
			wr[q].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[q].pImageInfo = &r->ii[q];
		}
		if (r->nw) vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, r->nw, wr);
		vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, SM3_PUSH_SIZE, r->pc);
		if (half) { /* (img half the size of what they were drawn into) */
			VkViewport v = r->vp;
			VkRect2D c;
			v.x *= 0.5f; v.y *= 0.5f; v.width *= 0.5f; v.height *= 0.5f;
			c.offset.x = r->sc.offset.x / 2; c.offset.y = r->sc.offset.y / 2;
			c.extent.width = (r->sc.offset.x + r->sc.extent.width + 1) / 2 - c.offset.x; c.extent.height = (r->sc.offset.y + r->sc.extent.height + 1) / 2 - c.offset.y;
			if (c.offset.x + c.extent.width > w) c.extent.width = w > (u32)c.offset.x ? w - c.offset.x : 0;
			if (c.offset.y + c.extent.height > h) c.extent.height = h > (u32)c.offset.y ? h - c.offset.y : 0;
			vkCmdSetViewport(cb, 0, 1, &v);
			vkCmdSetScissor(cb, 0, 1, &c);
		} else {
			vkCmdSetViewport(cb, 0, 1, &r->vp);
			vkCmdSetScissor(cb, 0, 1, &r->sc);
		}
		for (q = 0; q < 16; q++) if (r->used & (1u << q)) vkCmdBindVertexBuffers(cb, q, 1, &r->vb[q], &r->vo[q]);
		if (r->indexed) { vkCmdBindIndexBuffer(cb, r->ib, r->io, r->it); vkCmdDrawIndexed(cb, r->nidx, r->ninst, 0, r->vofs, 0); }
		else vkCmdDraw(cb, r->nv, 1, 0, 0);
		n++;
	}
	if (begun) vkCmdEndRendering(cb);
	return n;
}
static int velo_ov_ok, velo_tr_ok; /* (this frame's resolve has the overlays' / the transparencies' mask) */
/* the overlays drawn again into velo_ov (w x h): 1 when there is one */
static int velo_overlay_draw(u32 w, u32 h) {
	u32 n;
	velo_ov_ok = 0;
	if (!velo_ov_on || velo_ov_frame != frame_no || !velo_ov_n || velo_ov_epoch != ring_epoch) return 0;
	{ /* (at half the size, 2026-12-26: a vignette, a haze, a fade; the resolve compares two places of it. XRC_VELO_OV_HALF=0: whole) */
		static int hf = -1;
		u32 i; int half;
		if (hf < 0) hf = !(xrc_getenv("XRC_VELO_OV_HALF") && !atoi(xrc_getenv("XRC_VELO_OV_HALF")));
		for (half = hf, i = 0; i < velo_ov_n && half; i++) if (velo_ov_rec[i].kind == 0 && velo_ov_rec[i].vpos) half = 0;
		n = half ? velo_ov_pass(0, &velo_ov, (w + 1) / 2, (h + 1) / 2, 0, 1) : velo_ov_pass(0, &velo_ov, w, h, 0, 0);
	}
	if (velo_log) { static unsigned f, nn; nn += n; if (++f >= 300) { xrc_log("xrc: vulkan: motion vectors: overlays: %u in 300 frames\n", nn); f = nn = 0; } }
	velo_ov_ok = n > 0;
	return n > 0;
}
/* the transparencies drawn again into velo_tr (w x h) against the depth z: 1 when there is one */
static int velo_trans_draw(u32 w, u32 h, Res *z) {
	u32 n;
	velo_tr_ok = 0;
	if (!velo_ov_on || velo_ov_frame != frame_no || !velo_ov_n || velo_ov_epoch != ring_epoch) return 0;
	n = velo_ov_pass(1, &velo_tr, w, h, z, 0);
	if (velo_log) { static unsigned f, nn; nn += n; if (++f >= 300) { xrc_log("xrc: vulkan: motion vectors: transparencies: %u in 300 frames\n", nn); f = nn = 0; } }
	velo_tr_ok = n > 0;
	return n > 0;
}
