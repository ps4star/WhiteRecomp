/* vk_replay.h -- (tools builds) real frames captured and replayed by themselves, for measuring the renderer: included by
 * vk_d3d9.c before its backend table.
 *
 * Capture: XRC_FRAMECAP=75:field,90:battle (seconds after the first Present: names), or "framecap NAME" in
 * xrc_dbg_cmd.txt (XRC_VK_DEBUG_KEYS=1). The next XRC_FRAMECAP_N (2) frames' backend calls -- draws, clears, copies,
 * locks -- go to NAME.xfr with everything they use: the changes of Dev before each, the D3D objects, the guest memory
 * they read (4 KB pages, saved again when changed), and the render targets' contents at their first use.
 *
 * Replay: XRC_REPLAY=NAME.xfr and any argument on the command line (no game, no save: only this program). The frames
 * are drawn in a loop through the same backend functions as in the game: XRC_REPLAY_WARM frames (default 400: pipelines
 * made, the shortcuts that learn settled), then XRC_REPLAY_FRAMES (600) measured. No frame limiter; with XRC_VK_HEADLESS=1
 * no window or present either. Reported (xrc: replay: lines, and appended to XRC_REPLAY_CSV): the wall time per frame, the
 * GPU's busy time (the union of the command buffers' timestamps), the CPU's time to record a frame. XRC_REPLAY_PASSES=1: the time of every
 * rendering, the median over the frames measured, with its statistics (vertex / pixel shader runs). XRC_REPLAY_SHOT=
 * FILE.png: the last frame's picture, after a fixed number of frames -- the same input gives the same picture: two
 * builds or settings compared pixel by pixel. */
#include <sys/stat.h>
enum { RP_OBJ = 1, RP_MEM, RP_DEV, RP_DRAW, RP_CLEAR, RP_STRETCH, RP_FILL, RP_LOCKED, RP_PRESENT, RP_IMG, RP_OVER };
#define RP_MAGIC 0x32524658u /* XFR2 */
typedef struct { u32 magic, obj_size, dev_size, dev_xf, nframes, nobjs, the_dev, w, h, pad[7]; } RpHead;
typedef struct { u32 op, len; } RpOp; /* (then len bytes; the next at the next multiple of 8) */
typedef struct { u32 idx, face, level, w, h, fmt, narrow, bytes; } RpImg;

/* ---------------------------------------------------------------------------------------------- capture */
static int rp_state;     /* 0 none, 1 wanted (counting down), 2 recording */
static int rp_wait, rp_left, rp_nframes, rp_in;
static char rp_name[128];
static u8 *rp_b; static size_t rp_n, rp_cap;
static u8 **rp_page;     /* (what the file has of each guest page) */
static u32 *rp_seen; static u32 rp_seen_n; /* (per object index: the serial saved + 1) */
static u8 *rp_clean;     /* (per object index: 1 its memory is saved as it is) */
static Dev rp_dev; static int rp_dev_ok;
static unsigned rp_dbg_was;
static u32 rp_nimg; static unsigned long long rp_mem_b;
static u8 *rp_put(u32 op, u32 len) {
	size_t need = 8 + ((size_t)len + 7) / 8 * 8;
	u8 *p;
	if (rp_n + need > rp_cap) { rp_cap = (rp_n + need) * 3 / 2 + (64u << 20); rp_b = (u8 *)realloc(rp_b, rp_cap); if (!rp_b) die("a frame capture", VK_ERROR_OUT_OF_HOST_MEMORY); }
	p = rp_b + rp_n;
	((RpOp *)p)->op = op; ((RpOp *)p)->len = len;
	rp_n += need;
	return p + 8;
}
static void rp_mem(u32 a, u32 n) {
	u32 p, p1;
	if (!n || !a) return;
	for (p = a >> 12, p1 = (u32)(((unsigned long long)a + n - 1) >> 12); p <= p1 && p < (1u << 20); p++) {
		u8 *q;
		if (rp_page[p] && !memcmp(rp_page[p], xrc_mem + ((size_t)p << 12), 4096)) continue;
		if (!rp_page[p]) rp_page[p] = (u8 *)malloc(4096);
		memcpy(rp_page[p], xrc_mem + ((size_t)p << 12), 4096);
		q = rp_put(RP_MEM, 4100);
		*(u32 *)(void *)q = p << 12;
		memcpy(q + 4, rp_page[p], 4096);
		rp_mem_b += 4096;
	}
}
static u32 rp_texel(VkFormat f) {
	switch (f) {
	case VK_FORMAT_R8_UNORM: return 1;
	case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_D16_UNORM: case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16: return 2;
	case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R32G32_SFLOAT: return 8;
	case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
	default: return 4;
	}
}
/* an image's subresource out of or into the GPU, as it is stored (depth: its depth aspect) */
static void rp_img_copy(Res *r, u32 face, u32 level, void *mem, u32 size, int up) {
	VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryRequirements rq;
	VkBuffer b;
	Alloc m;
	VkBufferImageCopy bc;
	clears_flush(r);
	bi.size = size; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	VKC(vkCreateBuffer(vd, &bi, 0, &b));
	vkGetBufferMemoryRequirements(vd, b, &rq);
	m = mem_alloc(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
	if (m.block < 0) die("a frame capture's buffer", VK_ERROR_OUT_OF_DEVICE_MEMORY);
	VKC(vkBindBufferMemory(vd, b, blocks[m.block].mem, m.off));
	if (up) memcpy((u8 *)blocks[m.block].map + m.off, mem, size);
	end_render();
	memset(&bc, 0, sizeof bc);
	bc.imageSubresource.aspectMask = r->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
	bc.imageSubresource.mipLevel = level; bc.imageSubresource.baseArrayLayer = face; bc.imageSubresource.layerCount = 1;
	bc.imageExtent.width = dim(r->w, level); bc.imageExtent.height = dim(r->h, level); bc.imageExtent.depth = 1;
	if (up) {
		bq_add(r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); IMG_W_XFER(r); bq_go();
		vkCmdCopyBufferToImage(cb, b, r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
		r->wframe = frame_no + 1; r->zlost = 0;
	} else {
		bq_add(r, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); IMG_R_XFER(r); bq_go();
		vkCmdCopyImageToBuffer(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &bc);
	}
	barrier();
	flush_wait();
	if (!up) memcpy(mem, (u8 *)blocks[m.block].map + m.off, size);
	vkDestroyBuffer(vd, b, 0);
	mem_free(m);
}
static void rp_obj(Obj *o);
static void rp_obj_g(u32 g) { rp_obj(obj_of(g)); }
static void rp_obj(Obj *o) {
	u32 i, f, l, *q;
	Res *r;
	if (!o) return;
	i = M32(o->guest + 4);
	if (i >= rp_seen_n) return;
	if (rp_seen[i] != o->serial + 1) {
		if (rp_seen[i]) fprintf(stderr, "xrc: framecap: object %u made anew during the capture: the replay will not be right there\n", i);
		rp_seen[i] = o->serial + 1;
		rp_clean[i] = 0;
		if (o->parent) rp_obj_g(o->parent);
		q = (u32 *)(void *)rp_put(RP_OBJ, 8 + (u32)sizeof(Obj));
		q[0] = i; q[1] = M32(o->guest);
		memcpy(q + 2, o, sizeof(Obj));
		if (o->hd) rp_obj_g(o->hd);
		r = o->kind == K_TEX || o->kind == K_CUBE || (o->kind == K_SURF && !o->parent) ? (Res *)o->host : 0;
		if (r && (r->can_att || r->depth) && r->samples == 1 && ((o->usage & 3) || r->wframe)) /* (what it holds now) */
			for (f = 0; f < r->layers; f++) for (l = 0; l < r->levels; l++) {
				u32 w = dim(r->w, l), h = dim(r->h, l), n = w * h * rp_texel(r->fmt);
				u8 *tmp = (u8 *)malloc(n);
				RpImg *im;
				rp_in++;
				rp_img_copy(r, f, l, tmp, n, 0);
				rp_in--;
				im = (RpImg *)(void *)rp_put(RP_IMG, (u32)sizeof *im + n);
				im->idx = i; im->face = f; im->level = l; im->w = w; im->h = h; im->fmt = (u32)r->fmt; im->narrow = r->narrow; im->bytes = n;
				memcpy(im + 1, tmp, n);
				free(tmp);
				rp_nimg++;
			}
	}
	if (rp_clean[i]) return;
	rp_clean[i] = 1;
	switch (o->kind) {
	case K_TEX: case K_CUBE: case K_VTEX:
		for (f = 0; f < (o->kind == K_CUBE ? 6u : 1u); f++) for (l = 0; l < o->levels && l < MAXLEVELS; l++) if (o->lvl[f][l]) rp_mem(o->lvl[f][l], level_size(o, l));
		break;
	case K_SURF: if (o->mem) { u32 pitch; surf_bits(o, &pitch); rp_mem(o->mem, pitch * rows_of(o->fmt, o->h)); } break;
	case K_VB: case K_IB: case K_VS: case K_PS: rp_mem(o->mem, o->size); break;
	case K_DECL: rp_mem(o->mem, o->size * 8); break;
	default: break;
	}
}
/* Dev as it is now: what changed since the last record, in 32-byte pieces */
static void rp_devdelta(void) {
	u32 n = (u32)offsetof(Dev, xf), o, e, i;
	const u8 *a = (const u8 *)&dev; u8 *b = (u8 *)&rp_dev;
	static u8 tmp[2 * sizeof(Dev)];
	u32 t = 0;
	for (o = 0; o < n; o = e) {
		e = o + 32 < n ? o + 32 : n;
		if (rp_dev_ok && !memcmp(a + o, b + o, e - o)) continue;
		while (e < n) { u32 e2 = e + 32 < n ? e + 32 : n; if (rp_dev_ok && !memcmp(a + e, b + e, e2 - e)) break; e = e2; }
		((u32 *)(void *)(tmp + t))[0] = o; ((u32 *)(void *)(tmp + t))[1] = e - o;
		memcpy(tmp + t + 8, a + o, e - o);
		t += 8 + (e - o + 7) / 8 * 8;
	}
	if (t) memcpy(rp_put(RP_DEV, t), tmp, t);
	memcpy(b, a, n);
	rp_dev_ok = 1;
	for (i = 0; i < 4; i++) rp_obj_g(dev.rt[i]);
	rp_obj_g(dev.ds);
}
static void rp_draw(int method, const u32 *a) {
	u32 k, *q;
	rp_devdelta();
	rp_obj_g(dev.vs); rp_obj_g(dev.ps); rp_obj_g(dev.decl);
	for (k = 0; k < 20; k++) rp_obj_g(dev.tex[k]);
	if (method <= 1) for (k = 0; k < 16; k++) rp_obj_g(dev.stream[k][0]);
	if (method == 1) rp_obj_g(dev.ib);
	if (method <= 1) { /* (a buffer written without a lock seen here: streamed ones, the draw's own range) */
		u32 first = method == 1 ? a[1] + a[2] : a[1], nv = method == 1 ? a[3] : vcount(a[0], a[2]);
		for (k = 0; k < 16; k++) {
			Obj *vb = obj_of(dev.stream[k][0]);
			u32 lo, n;
			if (!vb || !vb->mem) continue;
			lo = dev.stream[k][1] + first * dev.stream[k][2]; n = nv * dev.stream[k][2];
			if (lo < vb->size) rp_mem(vb->mem + lo, n < vb->size - lo ? n : vb->size - lo);
		}
	} else {
		if (method == 2) rp_mem(a[2], a[3] * vcount(a[0], a[1]));
		else { rp_mem(a[4], vcount(a[0], a[3]) * (a[5] == 102 ? 4 : 2)); rp_mem(a[6], a[7] * (a[1] + a[2])); }
	}
	rp_mem(0x026e4f3cu, 4); /* (the shadow maps' size, be_draw2) */
	q = (u32 *)(void *)rp_put(RP_DRAW, 40);
	q[0] = (u32)method; q[1] = 0;
	for (k = 0; k < 8; k++) q[2 + k] = k < (method == 0 ? 3u : method == 1 ? 6u : method == 2 ? 4u : 8u) ? a[k] : 0;
}
static void rp_call(u32 op, const u32 *a, u32 n) { u32 *q = (u32 *)(void *)rp_put(op, 4 * n); memcpy(q, a, 4 * n); }
static void rpc_begin(void) {
	u32 k;
	if (!rp_page) rp_page = (u8 **)calloc(1u << 20, sizeof(u8 *));
	for (k = 0; k < (1u << 20); k++) if (rp_page[k]) { free(rp_page[k]); rp_page[k] = 0; }
	rp_seen_n = d3_nobjs + 65536;
	free(rp_seen); free(rp_clean);
	rp_seen = (u32 *)calloc(rp_seen_n, 4); rp_clean = (u8 *)calloc(rp_seen_n, 1);
	rp_n = 0; rp_dev_ok = 0; rp_nimg = 0; rp_mem_b = 0; rp_nframes = 0;
	pend_flush(); clears_flush(0); end_render();
	{ RpHead *h; if (sizeof *h > rp_cap) { rp_cap = 256u << 20; rp_b = (u8 *)malloc(rp_cap); if (!rp_b) die("a frame capture", VK_ERROR_OUT_OF_HOST_MEMORY); }
	  memset(rp_b, 0, sizeof *h); rp_n = (sizeof *h + 7) / 8 * 8; }
	rp_obj_g(dev.backbuf); rp_obj_g(dev.depth);
	rp_state = 2;
	fprintf(stderr, "xrc: framecap %s: frame %llu ...\n", rp_name, frame_no);
}
static void rp_finish(void) {
	RpHead *h = (RpHead *)(void *)rp_b;
	char path[160];
	FILE *f;
	h->magic = RP_MAGIC; h->obj_size = (u32)sizeof(Obj); h->dev_size = (u32)sizeof(Dev); h->dev_xf = (u32)offsetof(Dev, xf);
	h->nframes = (u32)rp_nframes; h->nobjs = d3_nobjs; h->the_dev = the_dev; h->w = dev.pp[0]; h->h = dev.pp[1];
	snprintf(path, sizeof path, "%s.xfr", rp_name);
	f = fopen(path, "wb");
	if (f) { size_t w = fwrite(rp_b, 1, rp_n, f); if (fclose(f) || w != rp_n) f = 0; }
	fprintf(stderr, "xrc: framecap %s: %d frames, %.1f MB (guest memory %.1f MB, %u target images)%s\n", path, rp_nframes, (double)rp_n / 1e6, (double)rp_mem_b / 1e6, rp_nimg, f ? "" : " -- NOT WRITTEN");
	free(rp_b); rp_b = 0; rp_cap = rp_n = 0;
	dbg_off = dbg_next = rp_dbg_was;
	rp_state = 0;
}
static void rp_want(const char *name) {
	if (rp_state) return;
	snprintf(rp_name, sizeof rp_name, "%s", name);
	rp_state = 1; rp_wait = 5; /* (every depth buffer stored meanwhile: their contents are read back) */
	rp_left = xrc_tool_env("XRC_FRAMECAP_N") ? atoi(xrc_tool_env("XRC_FRAMECAP_N")) : 2;
	if (rp_left < 1) rp_left = 1;
	rp_dbg_was = dbg_off;
	dbg_off |= 1u << DBG_ZSTORE | 1u << DBG_ZOUT; dbg_next = dbg_off;
}
static void rp_poll(void) { /* (after each Present) */
	static const char *s; static int read; static double t0;
	if (!read) { read = 1; s = xrc_tool_env("XRC_FRAMECAP"); t0 = now_ms(); }
	if (rp_state == 2) { rp_nframes++; if (!--rp_left) rp_finish(); }
	else if (rp_state == 1 && !--rp_wait) rpc_begin();
	else if (!rp_state && s && *s && now_ms() - t0 >= atof(s) * 1e3) {
		const char *c = strchr(s, ':');
		char nm[128];
		size_t n = 0;
		if (c) { c++; while (c[n] && c[n] != ',' && n < sizeof nm - 1) { nm[n] = c[n]; n++; } }
		nm[n] = 0;
		s = c && c[n] == ',' ? c + n + 1 : 0;
		if (n) rp_want(nm);
	}
}
#define RP_ON (rp_state == 2 && !rp_in)
static void rp_w_draw(int method, const u32 *a) { if (RP_ON) { rec_gate(); fz_replay(); rp_draw(method, a); } w_draw(method, a); }
static void rp_w_clear(const u32 *a) { if (RP_ON) { rec_gate(); rp_devdelta(); if (a[0]) rp_mem(a[1], 16 * a[0]); rp_call(RP_CLEAR, a, 6); } w_clear(a); }
static void rp_w_stretch(const u32 *a) { if (RP_ON) { rec_gate(); rp_devdelta(); rp_obj_g(a[0]); rp_obj_g(a[2]); if (a[1]) rp_mem(a[1], 16); if (a[3]) rp_mem(a[3], 16); rp_call(RP_STRETCH, a, 5); } w_stretch(a); }
static void rp_w_color_fill(const u32 *a) { if (RP_ON) { rec_gate(); rp_devdelta(); rp_obj_g(a[0]); if (a[1]) rp_mem(a[1], 16); rp_call(RP_FILL, a, 3); } w_color_fill(a); }
static void rp_w_locked(Obj *o, u32 face, u32 level, u32 off, u32 size) {
	if (RP_ON && o) {
		u32 i = M32(o->guest + 4), a[5] = {o->guest, face, level, off, size};
		if (i < rp_seen_n && rp_seen[i] == o->serial + 1) { rp_clean[i] = 0; rp_call(RP_LOCKED, a, 5); } /* (else not used yet: whole at its first use) */
	}
	w_locked(o, face, level, off, size);
}
#ifdef XRC_RP_OVER /* (LR: the save icon drawn supersampled) */
static void rp_w_over(const u32 *a) { if (RP_ON) { rec_gate(); rp_devdelta(); rp_obj_g(a[0]); rp_obj_g(a[1]); rp_obj_g(a[2]); rp_call(RP_OVER, a, 7); } w_over(a); }
#endif
static void rp_w_present(void) {
	if (rp_state == 2) { u32 a[2] = {0, 0}; rp_devdelta(); rp_call(RP_PRESENT, a, 2); }
	w_present();
	rp_poll();
}

/* ---------------------------------------------------------------------------------------------- replay */
static int rp_replaying;
static int rp_narrow; /* (dist16's answer for the image being made: 1 no, 2 yes; 0: not replaying) */
typedef struct { u32 op, len; u8 *p; int binds; } RpItem;
static void rp_caches(void) {
	int k;
	for (k = 0; k < 4; k++) dev.rto[k] = obj_of(dev.rt[k]);
	dev.dso = obj_of(dev.ds);
	for (k = 0; k < 32; k++) dev.texo[k] = obj_of(dev.tex[k]);
	for (k = 0; k < 16; k++) dev.vbo[k] = obj_of(dev.stream[k][0]);
	dev.ibo = obj_of(dev.ib); dev.declo = obj_of(dev.decl); dev.vso = obj_of(dev.vs); dev.pso = obj_of(dev.ps);
}
/* the renderings' times, summed by their place in the frame (every frame of the loop makes the same ones) */
#define RPP_MAX PP_MAX
static float *rpp_ms[RPP_MAX]; static u32 rpp_n[RPP_MAX]; static PPass rpp_q[RPP_MAX]; static double rpp_gap[RPP_MAX];
static u32 rpp_cap, rpp_np, rpp_frames; static int rpp_on, rpp_f0; /* (rpp_f0: the loop's frame a recorded frame is; only one of them summed) */
static VkQueryPool rpp_stat; static double rpp_st[RPP_MAX][3];
static int rpp_period = 1;
static void rpp_take(const uint64_t *ts, u32 n, int slot) {
	u32 j;
	double per = props.limits.timestampPeriod / 1e6;
	if (rpp_frames >= rpp_cap) return;
	for (j = 0; j < n && j < RPP_MAX; j++) {
		if (!rpp_ms[j]) rpp_ms[j] = (float *)calloc(rpp_cap, sizeof(float));
		rpp_ms[j][rpp_n[j]++] = (float)(ts[2 * j + 1] >= ts[2 * j] ? (double)(ts[2 * j + 1] - ts[2 * j]) * per : 0);
		rpp_gap[j] += j && ts[2 * j] >= ts[2 * j - 1] ? (double)(ts[2 * j] - ts[2 * j - 1]) * per : 0;
		rpp_q[j] = pp[slot][j];
	}
	if (rpp_stat) {
		static uint64_t st[RPP_MAX * 3];
		if (vkGetQueryPoolResults(vd, rpp_stat, (u32)slot * RPP_MAX, n, sizeof st, st, sizeof st[0] * 3, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
			for (j = 0; j < n; j++) { rpp_st[j][0] += (double)st[3 * j]; rpp_st[j][1] += (double)st[3 * j + 1]; rpp_st[j][2] += (double)st[3 * j + 2]; }
	}
	if (n > rpp_np) rpp_np = n;
	rpp_frames++;
}
static int rp_cmpf(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
static void rpp_report(void) {
	u32 j;
	double sum = 0, tv = 0, tf = 0;
	fprintf(stderr, "xrc: replay: renderings over %u frames: number, median ms, mean gap before, size, color attachments + depth, format, draws, clears, rt0, blits, texture uploads, buffer uploads, blended draws, vertex shader runs k, primitives k, pixel shader runs M\n", rpp_frames);
	for (j = 0; j < rpp_np; j++) {
		PPass *q = &rpp_q[j];
		double m, f = rpp_frames ? rpp_frames : 1;
		if (!rpp_n[j]) continue;
		qsort(rpp_ms[j], rpp_n[j], sizeof(float), rp_cmpf);
		m = rpp_ms[j][rpp_n[j] / 2];
		sum += m; tv += rpp_st[j][0] / f; tf += rpp_st[j][2] / f;
		fprintf(stderr, "xrc: rpass %3u %7.3f %7.3f %4ux%-4u %u%s fmt %3u draws %4u clr %u rt %08x %u %u %u blend %4u vs %7.1f prim %7.1f ps %6.3f od %5.2f\n", j, m, rpp_gap[j] / f, q->w, q->h, q->ncol, q->depth ? "+d" : "  ", q->fmt, q->draws, q->clears, q->rt0,
		        q->blits, q->ups, q->upb, q->n_blend, rpp_st[j][0] / f / 1e3, rpp_st[j][1] / f / 1e3, rpp_st[j][2] / f / 1e6, q->w && q->h ? rpp_st[j][2] / f / ((double)q->w * q->h) : 0);
	}
	fprintf(stderr, "xrc: rpass sum %.3f ms, %.1f k vertices, %.2f Mpx\n", sum, tv / 1e3, tf / 1e6);
}
static int rp_load(const char *path, u8 **buf, size_t *size) {
	FILE *f = fopen(path, "rb");
	long long n;
	if (!f) return 0;
#ifdef _WIN32
	_fseeki64(f, 0, SEEK_END); n = _ftelli64(f); _fseeki64(f, 0, SEEK_SET);
#else
	fseeko(f, 0, SEEK_END); n = (long long)ftello(f); fseeko(f, 0, SEEK_SET);
#endif
	*buf = (u8 *)malloc((size_t)n);
	*size = (size_t)n;
	n = (long long)fread(*buf, 1, (size_t)n, f) - n;
	fclose(f);
	return n == 0;
}
static const u32 *rp_list_a; /* (the draw's arguments) */
/* XRC_REPLAY_LIST=1: the last frame's draws, a line each, and its renderings (and its shaders' bytecode in rp_sh/<serial>.bin) */
static int rp_list_v;
static void rp_list_draw(int method, u32 type, u32 np, u32 nidx, u32 nv, u32 ninst, const Shader *vs, const Shader *ps, const Obj *pso, const Obj *vso, const PKey *key, Res *const *tx) {
	static u32 n, pass0 = ~0u;
	static u8 done[2][8192];
	char t[900];
	int o = 0, k;
	(void)method;
	if (pass0 != (u32)n_renders) {
		pass0 = (u32)n_renders;
		fprintf(stderr, "xrc: rlist == rendering %u: ", pass0);
		for (k = 0; k < (int)r_ri.colorAttachmentCount; k++) fprintf(stderr, "color %p %ux%u fmt %d load %d store %d; ", (void *)r_res[k]->img, r_res[k]->w, r_res[k]->h, (int)r_res[k]->fmt, (int)r_ca[k].loadOp, (int)r_ca[k].storeOp);
		if (r_ri.pDepthAttachment) fprintf(stderr, "depth %p %ux%u fmt %d load %d store %d", (void *)r_dres->img, r_dres->w, r_dres->h, (int)r_dres->fmt, (int)r_da.loadOp, (int)r_da.storeOp);
		fprintf(stderr, "\n");
	}
	t[0] = 0;
	for (k = 0; k < 20 && o < 800; k++) if (tx[k]) o += snprintf(t + o, sizeof t - (size_t)o, " s%d=%ux%u/%d%s%s", k, tx[k]->w, tx[k]->h, (int)tx[k]->fmt, tx[k]->can_att || tx[k]->depth ? "@" : "", "");
	for (k = 0; k < 20 && o < 800; k++) if (tx[k] && (tx[k]->can_att || tx[k]->depth)) o += snprintf(t + o, sizeof t - (size_t)o, " s%d:%p", k, (void *)tx[k]->img);
	fprintf(stderr, "xrc: rlist %4u vs %u ps %u%s prim %u n %u idx %u v %u inst %u z %u%u%u b %u:%u/%u/%u a%u/%u/%u at %u kill %d zout %d nz %u vpos %d wm %x cull %u db %u vp %u,%u %ux%u%s | ib %x+%u vb %x+%u base %d ref %u zr %d\n", n++, vs->serial, ps->serial, ps->info.writes_depth ? "Z" : "", type, np, nidx, nv, ninst,
	        key->zt, key->zw, key->zf, key->be & 1, key->sb, key->db, key->bo, key->sba, key->dba, key->boa, key->at, ps->info.kills, ps->info.writes_depth, key->nz, ps->info.uses_vpos, key->wm[0], key->cull, key->dbias, dev.vp[0], dev.vp[1], dev.vp[2], dev.vp[3], t, method == 1 ? dev.ib : 0, rp_list_a ? rp_list_a[method == 1 ? 4 : 1] : 0, dev.stream[0][0], dev.stream[0][1], method == 1 && rp_list_a ? (int)rp_list_a[1] : 0, dev.rs[24], r_dres && r_dres->zread ? (int)(frame_no - r_dres->zread) : -9);
	if (rp_list_v > 0 && nv > 60 && method == 1 && rp_list_a) { /* (XRC_REPLAY_LIST=2: the draw's vertex layout, and its vertices and indices in rp_sh/v<draw>_<stream>.bin, i<draw>.bin) */
		char fn[64], q[500]; FILE *f; int b = 0;
		for (k = 0; k < key->nattr; k++) b += snprintf(q + b, sizeof q - (size_t)b, " l%u:s%u+%u/f%u", key->attr[k].loc, key->attr[k].bind, key->attr[k].off, key->attr[k].fmt);
		fprintf(stderr, "xrc: rlist layout %u:%s\n", n - 1, q);
		cap_mkdir("rp_sh");
		for (k = 0; k < 4; k++) {
			Obj *v = dev.stream[k][0] ? obj_of(dev.stream[k][0]) : 0;
			u32 st = dev.stream[k][2], off = dev.stream[k][1] + (rp_list_a[1] + rp_list_a[2]) * st;
			if (!v || !st || !v->mem || off > v->size) continue;
			snprintf(fn, sizeof fn, "rp_sh/v%u_%d_%u.bin", n - 1, k, st);
			if ((f = fopen(fn, "wb"))) { fwrite(xrc_mem + v->mem + off, 1, nv * st < v->size - off ? nv * st : v->size - off, f); fclose(f); }
		}
	}
	if (np <= 2 && dev.vp[2] >= 640) { /* (a full-screen pass: its constants) */
		int c, m = ps->info.max_const < 24 ? (int)ps->info.max_const : 24;
		fprintf(stderr, "xrc: rlist consts ps %u:", ps->serial);
		for (c = 0; c < m; c++) fprintf(stderr, " c%d %.6g %.6g %.6g %.6g;", c, dev.psf[4 * c], dev.psf[4 * c + 1], dev.psf[4 * c + 2], dev.psf[4 * c + 3]);
		fprintf(stderr, "\n");
	}
	for (k = 0; k < 2; k++) {
		const Shader *s = k ? ps : vs; const Obj *so = k ? pso : vso;
		char fn[64]; FILE *f;
		if (s->serial >= 65536 || (done[k][s->serial / 8] & (1 << (s->serial % 8)))) continue;
		done[k][s->serial / 8] |= (u8)(1 << (s->serial % 8));
		cap_mkdir("rp_sh");
		snprintf(fn, sizeof fn, "rp_sh/%s_%u.bin", k ? "ps" : "vs", s->serial);
		if ((f = fopen(fn, "wb"))) { fwrite(xrc_mem + so->mem, 1, so->size, f); fclose(f); }
	}
}
/* XRC_REPLAY_POISON=1: before each frame of the last loop every render target and depth buffer is filled with garbage. A replayed
 * frame is the same each time, so a pass wrongly left out would show last frame's picture -- the right one: with this it shows */
static void rp_poison(void) {
	u32 k;
	end_render();
	pend_flush();
	for (k = 1; k < d3_nobjs; k++) {
		Obj *o = d3_ochunks[k / 1024] ? &d3_ochunks[k / 1024][k % 1024] : 0;
		Res *r;
		VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
		if (!o || (o->kind != K_TEX && o->kind != K_SURF) || o->parent || !o->host || !(o->usage & 3)) continue;
		r = res_of(o);
		if (!r || r->is_buf || (!r->can_att && !r->depth)) continue;
		clears_flush(r);
		bq_add(r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); IMG_W_XFER(r); bq_go();
		if (r->depth) { VkClearDepthStencilValue z = {0.3f, 0x55}; sr.aspectMask = img_aspect(r); vkCmdClearDepthStencilImage(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &sr); }
		else { VkClearColorValue c = {{0.9f, 0.1f, 0.6f, 0.4f}}; vkCmdClearColorImage(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &sr); }
	}
}
static double rp_env(const char *n, double d) { const char *e = xrc_tool_env(n); return e && *e ? atof(e) : d; }
extern double xrc_gpu_busy_ms_total;
int xrc_replay_main(const char *path) {
	u8 *b, *seq;
	size_t size, at;
	RpHead *h;
	RpItem *it = 0;
	u32 n = 0, cap = 0, k, nd = 0, *pc, warm = (u32)rp_env("XRC_REPLAY_WARM", 400), meas = (u32)rp_env("XRC_REPLAY_FRAMES", 600), fr;
	double t0 = 0, g0 = 0, rec = 0, *wall, *busy, tl;
	unsigned long long sk0 = 0;
	if (!rp_load(path, &b, &size) || size < sizeof *h) { xrc_log("xrc: replay: %s not read\n", path); return 2; }
	h = (RpHead *)(void *)b;
	if (h->magic != RP_MAGIC || h->obj_size != sizeof(Obj) || h->dev_size != sizeof(Dev)) { xrc_log("xrc: replay: %s is not a capture of this program (object %u bytes, here %u; device %u, here %u)\n", path, h->obj_size, (u32)sizeof(Obj), h->dev_size, (u32)sizeof(Dev)); return 2; }
	rp_replaying = 1;
	rpp_on = (int)rp_env("XRC_REPLAY_PASSES", 0);
	rpp_cap = meas + 8;
	d3_nobjs = h->nobjs; the_dev = h->the_dev;
	for (k = 0; k <= h->nobjs / 1024; k++) if (!d3_ochunks[k]) d3_ochunks[k] = (Obj *)calloc(1024, sizeof(Obj));
	pc = (u32 *)calloc(1u << 20, 4);
	for (at = (sizeof *h + 7) / 8 * 8; at + 8 <= size;) {
		RpOp *o = (RpOp *)(void *)(b + at);
		if (n == cap) { cap = cap ? cap * 2 : 65536; it = (RpItem *)realloc(it, cap * sizeof *it); }
		it[n].op = o->op; it[n].len = o->len; it[n].p = b + at + 8; it[n].binds = 0;
		at += 8 + ((size_t)o->len + 7) / 8 * 8;
		if (o->op == RP_MEM) pc[*(u32 *)(void *)it[n].p >> 12]++;
		if (o->op == RP_DEV) {
			u32 t;
			for (t = 0; t < o->len;) { u32 *q = (u32 *)(void *)(it[n].p + t); if (q[0] < offsetof(Dev, rs) && q[0] + q[1] > offsetof(Dev, rt)) it[n].binds = 1; t += 8 + (q[1] + 7) / 8 * 8; }
		}
		n++;
	}
	/* the objects, and the memory that does not change */
	for (k = 0; k < n; k++) {
		if (it[k].op == RP_OBJ) {
			u32 *q = (u32 *)(void *)it[k].p;
			Obj *o = &d3_ochunks[q[0] / 1024][q[0] % 1024];
			memcpy(o, q + 2, sizeof *o);
			o->host = 0; o->shadow = 0; o->pre = 0; o->host_owned = 0;
		} else if (it[k].op == RP_MEM) { u32 a = *(u32 *)(void *)it[k].p; if (pc[a >> 12] == 1) { memcpy(xrc_mem + a, it[k].p + 4, 4096); it[k].op = 0; } }
	}
	for (k = 0; k < n; k++) if (it[k].op == RP_OBJ) {
		u32 *q = (u32 *)(void *)it[k].p, g = ((Obj *)(void *)(q + 2))->guest;
		M32(g) = q[1]; M32(g + 4) = q[0]; M32(g + 8) = 0xd3d90b1eu;
		it[k].op = 0;
	}
	for (k = 0; k < n; k++) { /* (Dev as at the start: its first record) */
		u32 t;
		if (it[k].op != RP_DEV) continue;
		for (t = 0; t < it[k].len;) { u32 *q = (u32 *)(void *)(it[k].p + t); memcpy((u8 *)&dev + q[0], q + 2, q[1]); t += 8 + (q[1] + 7) / 8 * 8; }
		break;
	}
	rp_caches();
	dev.pp[0] = h->w; dev.pp[1] = h->h; if (!dev.pp[6] || dev.pp[6] > 5) dev.pp[6] = 1; /* (the swap effect as captured: XIII and XIII-2 DISCARD, LR COPY -- see be_present) */
	xrc_log("xrc: replay: swap effect %u\n", dev.pp[6]);
	d3_be = d3_be_init();
	if (!d3_be) { xrc_log("xrc: replay: no Vulkan\n"); return 2; }
	/* the targets' contents */
	for (k = 0; k < n; k++) if (it[k].op == RP_IMG) {
		RpImg *im = (RpImg *)(void *)it[k].p;
		Obj *o = &d3_ochunks[im->idx / 1024][im->idx % 1024];
		Res *r;
		rp_narrow = im->narrow ? 2 : 1;
		r = image_of(o);
		rp_narrow = 0;
		if (r && (u32)r->fmt == im->fmt && dim(r->w, im->level) == im->w && dim(r->h, im->level) == im->h) rp_img_copy(r, im->face, im->level, im + 1, im->bytes, 1);
		else fprintf(stderr, "xrc: replay: a target's contents not taken: format %u, here %d\n", im->fmt, r ? (int)r->fmt : -1);
		it[k].op = 0;
	}
	if (ppool && rpp_on > 1 && have_pstats) {
		VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		qi.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS; qi.queryCount = 3 * RPP_MAX;
		qi.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
		if (vkCreateQueryPool(vd, &qi, 0, &rpp_stat) != VK_SUCCESS) rpp_stat = VK_NULL_HANDLE;
	}
	{ u32 m = 0; for (k = 0; k < n; k++) if (it[k].op) it[m++] = it[k]; n = m; }
	for (k = 0; k < n; k++) nd += it[k].op == RP_DRAW;
	seq = 0; (void)seq;
	wall = (double *)calloc(meas + 1, sizeof(double)); busy = (double *)calloc(meas + 1, sizeof(double));
	fprintf(stderr, "xrc: replay: %s: %u frames of %ux%u, %u draws, %u records; %u frames of warm-up, %u measured\n", path, h->nframes, h->w, h->h, nd, n, warm, meas);
	tl = now_ms();
	rpp_period = (int)h->nframes;
	for (fr = 0, k = 0; fr < warm + meas;) {
		RpItem *i = &it[k];
		u32 *q = (u32 *)(void *)i->p, t;
		switch (i->op) {
		case RP_MEM: memcpy(xrc_mem + q[0], q + 1, 4096); break;
		case RP_DEV:
			for (t = 0; t < i->len;) { u32 *d = (u32 *)(void *)(i->p + t); memcpy((u8 *)&dev + d[0], d + 2, d[1]); t += 8 + (d[1] + 7) / 8 * 8; }
			if (i->binds) rp_caches();
			break;
		case RP_DRAW: rp_list_a = q + 2; w_draw((int)q[0], q + 2); break;
		case RP_CLEAR: w_clear(q); break;
		case RP_STRETCH: w_stretch(q); break;
		case RP_FILL: w_color_fill(q); break;
#ifdef XRC_RP_OVER
		case RP_OVER: w_over(q); break;
#endif
		case RP_LOCKED: { Obj *o = obj_of(q[0]); if (o) w_locked(o, q[1], q[2], q[3], q[4]); } break;
		case RP_PRESENT: {
			double w0, w1 = blk_ms;
			if (fr + 1 == warm + meas) maybe_shot_now = 1;
			rp_list_v = rp_env("XRC_REPLAY_LIST", 0) > 1;
			if (rp_env("XRC_REPLAY_LIST", 0) > 0) rp_list = fr + 1 + h->nframes == warm + meas ? 1 : 0; /* (the frame before last, whole) */
			w_present();
			w0 = now_ms();
			rec += fr >= warm ? w0 - tl - (blk_ms - w1) : 0;
			fr++;
			if (rp_env("XRC_REPLAY_POISON", 0) > 0 && fr + h->nframes >= warm + meas) rp_poison();
			if (fr == warm) { t0 = w0; g0 = xrc_gpu_busy_ms_total; sk0 = nskipped; rpp_frames = 0; memset(rpp_n, 0, sizeof rpp_n); memset(rpp_gap, 0, sizeof rpp_gap); memset(rpp_st, 0, sizeof rpp_st); }
			else if (fr > warm) { wall[fr - warm - 1] = w0 - tl; busy[fr - warm - 1] = xrc_gpu_busy_ms_total; }
			tl = w0;
			break; }
		default: break;
		}
		if (++k == n) k = 0;
	}
	{
		double tt = now_ms() - t0, g = xrc_gpu_busy_ms_total - g0, prev = g0, p10, med, p90;
		const char *csv = xrc_tool_env("XRC_REPLAY_CSV"), *tag = xrc_tool_env("XRC_REPLAY_TAG");
		float *v = (float *)malloc(meas * sizeof(float));
		u32 m = meas / h->nframes, j;
		for (j = 0; j < m; j++) { double e = busy[(j + 1) * h->nframes - 1]; v[j] = (float)((e - prev) / h->nframes); prev = e; } /* (a loop's frames together) */
		qsort(v, m, sizeof(float), rp_cmpf);
		p10 = v[m / 10]; med = v[m / 2]; p90 = v[m * 9 / 10];
		fprintf(stderr, "xrc: replay: %s: GPU %.3f ms a frame (median %.3f, 10%% %.3f, 90%% %.3f); wall %.3f ms = %.1f fps; CPU recording %.3f ms; %.1f draws a frame, %llu skipped\n", path, g / meas, med, p10, p90, tt / meas, 1000.0 * meas / tt, rec / meas, (double)nd / h->nframes, nskipped - sk0);
		if (csv) {
			FILE *f = fopen(csv, "a");
			if (f) { fprintf(f, "%s,%s,%u,%u,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%llu\n", path, tag ? tag : "", h->w, h->h, g / meas, med, p10, p90, tt / meas, rec / meas, nskipped - sk0); fclose(f); }
		}
		if (rpp_on) rpp_report();
	}
	fflush(stderr);
	vkDeviceWaitIdle(vd);
	return 0;
}
