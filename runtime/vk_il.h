/* vk_il.h -- interlaced rendering (XRC_INTERLACE=1, 2026-12-11; it replaced the 12-10 checkerboard), for weak GPUs.
 *
 * The game's 3D targets (the render targets and depth surfaces of the back buffer's size that depth-tested draws went
 * into -- the depth pre-pass, the scene, its depth; il_seen) are drawn into "fields" of the whole width and half the
 * height (one sample): a frame of parity p draws the rows 2j + p (the viewport half a row over and squashed:
 * set_viewport_scissor; the pixel shaders' SM3_INTERLACE variant, vk_sm3.h: vPos and the texture level of detail the
 * whole image's). So the 3D's pixel shaders run half as often.
 *
 * Whenever the whole image is wanted -- sampled by a draw, copied (StretchRect: the post-processing takes the scene from
 * there), read back, drawn into by a rendering that is not an interlaced one -- it is woven from the fields (il_resolve:
 * shaders/il.frag, ilz.frag): this frame's rows as drawn; the others from last frame's field where they lie within what
 * the rows above and below span (a still picture comes out whole), else those interpolated. An interlaced rendering that
 * loads a target changed outside one first puts its rows of the whole image into the field (il_unresolve: ilu.frag /
 * iluz.frag; the stencil is lost then).
 *
 * The HUD, the menus' 2D, the movies, the post-processing passes into their own targets stay whole: their targets see no
 * depth-tested draws, or are not of the back buffer's size. The game's MSAA (-MSAA=N): its multisampled targets are
 * drawn whole. Not with TAA / FSR / DLSS (their jitter and history). The half-resolution effects (XRC_VK_HALF_FX) are not
 * used into an interlaced target -- the effects are drawn interlaced there.
 *
 * Each target: two fields, by the frame's parity (this frame's, and last frame's: the history); il_st 0 the image
 * current (the fields stale), 1 field il_cur newer, 2 both. Needs dynamic rendering. Tools: XRC_IL_DEBUG=1 the guessed
 * rows red, XRC_IL_HISTORY=0 no history (each frame's own rows, the others interpolated), XRC_IL_TRACE=1 what made the
 * whole images (every 300 frames).
 *
 * Why not the checkerboard (12-10, dropped 12-11): on a Vega iGPU it saved about 1.4 ms of the 3D at 720p but spent as
 * much on its passes -- a whole image from 2-sample fields 0.63-0.80 ms (multisampled reads), two or three a frame -- and
 * per-sample shading cut the 3D only 15-35%. The fields: the weave 0.32-0.34 ms, the 3D 30-35% off; 1080p frame 24 ->
 * 19 ms. */
/* Field sampling (12-11, XRC_IL_FAST=0 tools: off): a draw sampling the whole image of a distance target (R32F / R16F: the
 * depth pre-pass's -- woven without history anyway) whose field is newer reads the field itself, no whole image made:
 * its pixel shader's SM3_FIELD_SAMPLERS variant (y half a row over -- vk_sm3.h; the filter interpolates the rows between,
 * as the weave did). The load skipped: a target whose whole image is last frame's weave (il_st 2) and whose field of this
 * frame's parity was drawn two frames ago (that weave's history) keeps that field as it is -- the rows the weave took. */
static int il_fast = -1, il_fs_ok, il_fs_mode, il_fs_rth;
static double il_n_fs, il_n_skip, il_n_cp;
static int il_dev = -1;          /* the GPU can (dynamic rendering; cleared when a pass fails) */
static int il_said = -1;         /* (the log line of the setting: once a change) */
static int il_debug, il_hist = 1, il_trace;
#ifndef XRC_NO_TOOLS
static int il_ppi = -1; /* (XRC_VK_PASSES: the pass under way's entry) */
#endif
static double il_n_r, il_n_res, il_n_zres, il_n_un; /* (XRC_VK_LOG: per 600 frames) */
static unsigned long long il_st_frame;
static u32 il_slot;               /* (the rendering under way's fields: the frame's parity) */
static int il_going;               /* (il_go: its passes recorded before the rendering begins -- not ending it) */
static VkShaderModule il_fsm[4];
static struct { VkFormat f; int prog; VkPipeline p; } il_pipes[16];

static int il_enabled(void) {
	if (il_on < 0) {
		const char *e = xrc_getenv("XRC_INTERLACE");
		il_on = e && atoi(e) > 0;
		if (il_dev < 0) {
			il_dev = !rp_emu;
			il_debug = xrc_tool_env("XRC_IL_DEBUG") && atoi(xrc_tool_env("XRC_IL_DEBUG")) > 0;
			il_hist = !(xrc_tool_env("XRC_IL_HISTORY") && !atoi(xrc_tool_env("XRC_IL_HISTORY")));
			il_trace = xrc_tool_env("XRC_IL_TRACE") != 0;
		}
		if (il_said != il_on) {
			il_said = il_on;
			xrc_log("xrc: vulkan: interlaced rendering %s\n", !il_on ? "off" : il_dev ? "on" : "not possible (no dynamic rendering)");
		}
	}
	return il_on && il_dev && !taa_enabled();
}
/* the format can be a field (an attachment, sampled) */
static int il_fmt_ok(VkFormat f, int depth) {
	static struct { VkFormat f; int ok; } c[16];
	static int nc;
	VkImageFormatProperties p;
	int k, ok;
	for (k = 0; k < nc; k++) if (c[k].f == f) return c[k].ok;
	ok = vkGetPhysicalDeviceImageFormatProperties(phys, f, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
	                                              (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) | VK_IMAGE_USAGE_SAMPLED_BIT, 0, &p) == VK_SUCCESS &&
	     (p.sampleCounts & VK_SAMPLE_COUNT_1_BIT);
	if (nc < 16) { c[nc].f = f; c[nc].ok = ok; nc++; }
	if (!ok) xrc_log("xrc: vulkan: interlaced rendering: format %d cannot be a field (its targets drawn whole)\n", (int)f);
	return ok;
}
static VkPipeline il_pipe(int prog, VkFormat f);
/* (2026-12-20) the passes' pipelines of a target's format made (asked for of the builders if not): until they are, its
 * renderings are drawn whole, not interlaced -- never a frame waiting for them, never a field left unwoven */
static int il_ready(VkFormat f, int depth) { VkPipeline a = il_pipe(depth ? 1 : 0, f), b = il_pipe(depth ? 3 : 2, f); return a && b; }
/* o (r) can be drawn interlaced: a 3D target of the back buffer's size */
static int il_target(const Obj *o, const Res *r, u32 face, u32 level, int depth) {
	return r && !face && !level && r->depth == depth && r->samples == 1 && r->w == dev.pp[0] && r->h == dev.pp[1] && r->w >= 64 && r->h >= 64 &&
	       r->layers == 1 && !r->cube && !r->vol && (depth || r->can_att) &&
	       ((r->il_seen && frame_no < r->il_seen + 8) || (il_fast > 0 && r->il_post && frame_no < r->il_post + 8)) &&
	       o->guest != dev.backbuf && o->guest != hud_next && il_fmt_ok(r->fmt, depth) && il_ready(r->fmt, depth);
}
/* the device's attachments drawn interlaced (all of them are 3D targets) */
static int il_pick(void) {
	u32 k, f, l, n = 0;
	Obj *o;
	Res *r;
	if (!il_enabled()) return 0;
	for (k = 0; k < 4; k++) {
		if (!(o = dev_rt(k)) || !(r = surface_image(o, &f, &l)) || r->depth) continue;
		if (!il_target(o, r, f, l, 0)) return 0;
		n++;
	}
	if ((o = dev_ds()) && (r = surface_image(o, &f, &l)) && r->depth) {
		if (!il_target(o, r, f, l, 1)) return 0;
		n++;
	}
	return n > 0;
}
/* the next draw's rendering an interlaced one: the one under way's, else as il_pick */
static int il_now(void) {
	if (in_render && !in_fx && xrc_memeq(cur_rt, dev.rt, sizeof cur_rt) && cur_ds == dev.ds) return r_il;
	return il_pick();
}
/* a depth-tested draw: its targets are 3D ones */
static void il_mark(void) {
	u32 k, f, l;
	Obj *o;
	Res *r;
	if (il_on == 0 || (il_on < 0 && !il_enabled())) return;
	for (k = 0; k < 4; k++) if ((o = dev_rt(k)) && (r = surface_image(o, &f, &l))) r->il_seen = frame_no + 1;
	if ((o = dev_ds()) && (r = surface_image(o, &f, &l))) r->il_seen = frame_no + 1;
}
static Res *il_image(const Res *like, u32 w, u32 h) {
	VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkMemoryRequirements rq;
	Res *t = (Res *)calloc(1, sizeof *t);
	t->kind = K_SURF; t->d3dfmt = like->d3dfmt; t->fmt = like->fmt; t->sw = SW(I_, I_, I_, I_); t->w = w; t->h = h; t->d = 1;
	t->levels = 1; t->layers = 1; t->bpp_block = like->bpp_block; t->blend_ok = like->blend_ok; t->lin_ok = like->lin_ok; t->samples = 1;
	t->depth = like->depth; t->stencil = like->stencil; t->can_att = !like->depth;
	t->zread = 1; /* (its depth always stored: the next interlaced rendering loads it) */
	ci.imageType = VK_IMAGE_TYPE_2D; ci.format = t->fmt;
	ci.extent.width = w; ci.extent.height = h; ci.extent.depth = 1;
	ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
	ci.usage = (like->depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) | VK_IMAGE_USAGE_SAMPLED_BIT |
	           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; /* (transfers: il_copy_fields) */
	ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VKC(vkCreateImage(vd, &ci, 0, &t->img));
	vkGetImageMemoryRequirements(vd, t->img, &rq);
	t->mem = mem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
	if (t->mem.block < 0) die("allocating image memory", VK_ERROR_OUT_OF_DEVICE_MEMORY);
	VKC(vkBindImageMemory(vd, t->img, blocks[t->mem.block].mem, t->mem.off));
	t->view = make_view(t, VK_IMAGE_VIEW_TYPE_2D, t->sw, 0, 1, 0, 1, 0);
	t->att = (VkImageView *)calloc(1, sizeof(VkImageView));
	t->lay = VK_IMAGE_LAYOUT_UNDEFINED;
	LOG("xrc: vulkan: interlaced rendering: a %ux%u %s field (format %d)\n", w, h, like->depth ? "depth" : "color", (int)t->fmt);
	return t;
}
static Res *il_field(Res *r, u32 slot) {
	Res *t = r->il_fd[slot];
	u32 w = r->w, h = (r->h + 1) / 2; /* (a field: the whole width, half the rows) */
	if (t && t->fmt == r->fmt && t->w == w && t->h == h) return t;
	if (t) fx_retire(t);
	r->il_tf[slot] = 0;
	return r->il_fd[slot] = il_image(r, w, h);
}
static int il_fmt_stencil(VkFormat f) { return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT; }
/* the passes' pipelines: prog 0 the whole image from the fields (il.frag), 1 its depth (ilz.frag), 2 the whole image's
 * rows into a field (ilu.frag), 3 its depth (iluz.frag) */
static VkPipeline il_pipe(int prog, VkFormat f) {
	static const unsigned *spv[4] = {IL_FRAG_SPV, ILZ_FRAG_SPV, ILU_FRAG_SPV, ILUZ_FRAG_SPV};
	static const size_t nspv[4] = {sizeof IL_FRAG_SPV, sizeof ILZ_FRAG_SPV, sizeof ILU_FRAG_SPV, sizeof ILUZ_FRAG_SPV};
	VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
	VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	VkPipelineDepthStencilStateCreateInfo dss = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	VkPipelineColorBlendAttachmentState ba;
	VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	VkPipeline p = VK_NULL_HANDLE;
	int k, depth = prog & 1;
	pipe_not_ready = 0;
	for (k = 0; k < 16 && il_pipes[k].p; k++) if (il_pipes[k].f == f && il_pipes[k].prog == prog) return il_pipes[k].p;
	if (k == 16 || !taa_setup()) return VK_NULL_HANDLE;
	if (!il_fsm[prog]) {
		VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
		mi.codeSize = nspv[prog]; mi.pCode = spv[prog];
		if (vkCreateShaderModule(vd, &mi, 0, &il_fsm[prog]) != VK_SUCCESS) { il_fsm[prog] = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
	}
	st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = taa_vsm; st[0].pName = "main";
	st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = il_fsm[prog]; st[1].pName = "main";
	ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	vp.viewportCount = 1; vp.scissorCount = 1;
	rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.frontFace = VK_FRONT_FACE_CLOCKWISE; rs.lineWidth = 1.0f;
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	if (depth) { dss.depthTestEnable = VK_TRUE; dss.depthWriteEnable = VK_TRUE; dss.depthCompareOp = VK_COMPARE_OP_ALWAYS; }
	memset(&ba, 0, sizeof ba);
	ba.colorWriteMask = 0xf;
	cbs.attachmentCount = depth ? 0 : 1; cbs.pAttachments = &ba;
	ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
	if (depth) { ri.depthAttachmentFormat = f; if (il_fmt_stencil(f)) ri.stencilAttachmentFormat = f; }
	else { ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &f; }
	gi.pNext = &ri;
	gi.stageCount = 2; gi.pStages = st;
	gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp; gi.pRasterizationState = &rs;
	gi.pMultisampleState = &ms; gi.pDepthStencilState = &dss; gi.pColorBlendState = &cbs; gi.pDynamicState = &ds;
	gi.layout = playout;
	if (!pipe_own(&gi, 0x500u | (u32)prog, (u32)f, 0, &p)) return VK_NULL_HANDLE; /* (being made by a builder -- 2026-12-20; il_ready) */
	if (!p) { xrc_log("xrc: vulkan: interlaced rendering: a pipeline (%d, format %d) failed\n", prog, (int)f); return VK_NULL_HANDLE; }
	il_pipes[k].f = f; il_pipes[k].prog = prog; il_pipes[k].p = p;
	return p;
}
/* a full-screen pass of prog (il_pipe) into all of dst (outside a rendering), reading src[] (views v[], set 0 bindings 2..) */
static int il_pass(int prog, Res *dst, Res **src, const VkImageView *v, u32 nsrc, const float *pcv) {
	VkPipeline pipe = il_pipe(prog, dst->fmt);
	VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, sa;
	VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
	VkWriteDescriptorSet wr[2];
	VkDescriptorImageInfo ii[2];
	VkViewport vp;
	VkRect2D sc;
	u32 k, j;
	if (!pipe || !blit_setup()) return 0;
	if (!il_going) end_render();
	for (k = 0; k < nsrc; k++) {
		for (j = 0; j < k && src[j] != src[k]; j++) {}
		if (j < k) continue;
		bq_add(src[k], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		img_access(src[k], 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	}
	if (dst->depth) {
		bq_add(dst, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
		img_access(dst, 1, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
		           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
	} else {
		bq_add(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
		img_access(dst, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
	}
#ifndef XRC_NO_TOOLS
	{ /* (XRC_VK_PASSES: this pass in the frame's renderings, its barrier's work too -- rt0 c1c1000N, N the prog) */
		if (ppool && pp_rec[fi] && !pp_open && pp_n[fi] < PP_MAX) {
			PPass *q = &pp[fi][pp_n[fi]];
			memset(q, 0, sizeof *q);
			q->w = dst->w; q->h = dst->h; q->ncol = dst->depth ? 0 : 1; q->depth = dst->depth; q->fmt = (u32)dst->fmt; q->draws = 1; q->rt0 = 0xc1c10000u | (u32)prog;
			vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ppool, (u32)fi * 2u * PP_MAX + 2u * pp_n[fi]);
			il_ppi = (int)pp_n[fi];
		} else il_ppi = -1;
	}
#endif
	bq_go();
	ri.renderArea.extent.width = dst->w; ri.renderArea.extent.height = dst->h;
	ri.layerCount = 1;
	if (dst->depth) {
		da.imageView = attach_view(dst, 0, 0);
		da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		da.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		sa = da;
		sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; /* (the stencil: not kept -- 0) */
		memset(&sa.clearValue, 0, sizeof sa.clearValue);
		ri.pDepthAttachment = &da;
		if (dst->stencil) ri.pStencilAttachment = &sa;
	} else {
		ca.imageView = attach_view(dst, 0, 0);
		ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
	}
	vkCmdBeginRendering(cb, &ri);
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
	memset(wr, 0, sizeof wr);
	for (k = 0; k < nsrc; k++) {
		ii[k].sampler = blit_smp[0]; ii[k].imageView = v[k]; ii[k].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		wr[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[k].dstBinding = 2 + k; wr[k].descriptorCount = 1;
		wr[k].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[k].pImageInfo = &ii[k];
	}
	vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, nsrc, wr);
	vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, SM3_PUSH_SIZE, pcv);
	vp.x = 0; vp.y = 0; vp.width = (float)dst->w; vp.height = (float)dst->h; vp.minDepth = 0; vp.maxDepth = 1;
	vkCmdSetViewport(cb, 0, 1, &vp);
	sc.offset.x = sc.offset.y = 0; sc.extent.width = dst->w; sc.extent.height = dst->h;
	vkCmdSetScissor(cb, 0, 1, &sc);
	vkCmdDraw(cb, 3, 1, 0, 0);
	vkCmdEndRendering(cb);
#ifndef XRC_NO_TOOLS
	if (il_ppi >= 0) { vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ppool, (u32)fi * 2u * PP_MAX + 2u * (u32)il_ppi + 1u); pp_n[fi]++; il_ppi = -1; }
#endif
	dst->wframe = frame_no + 1;
	return 1;
}
static void il_fail(const char *what) {
	xrc_log("xrc: vulkan: interlaced rendering: %s failed -- off\n", what);
	il_dev = 0;
}
/* r's whole image woven from its fields (il_st 1 -> 2) */
static void il_resolve(Res *r) {
	u32 c = r->il_cur, k;
	unsigned long long tf = r->il_tf[c];
	Res *s[2];
	VkImageView v[2];
	float pc[8];
	int hist = 0;
	s[0] = s[1] = r->il_fd[c];
	if (!s[0]) { r->il_st = 0; return; }
	for (k = 0; k < 2; k++) { /* (the history: last frame's field -- the other rows) */
		Res *t = r->il_fd[k];
		if (k != c && t && t->fmt == s[0]->fmt && t->w == s[0]->w && t->h == s[0]->h && r->il_tf[k] && r->il_tf[k] + 1 == tf && il_hist) { s[1] = t; hist = 1; }
	}
	if (r->fmt == VK_FORMAT_R32_SFLOAT || r->fmt == VK_FORMAT_R16_SFLOAT) hist = 0; /* (the depth pre-pass's distances: from the neighbours alone -- a read less a pixel) */
	for (k = 0; k < 2; k++) v[k] = s[k]->view;
	pc[0] = (float)r->w; pc[1] = (float)r->h; pc[2] = (float)s[0]->w; pc[3] = (float)s[0]->h;
	pc[4] = (float)((tf - 1) & 1); pc[5] = (float)hist; pc[6] = 0.0f; pc[7] = il_debug ? 1.0f : 0.0f;
	if (il_trace && frame_no % 300 == 0) xrc_log("xrc: vulkan: interlace trace: frame %llu: whole image %ux%u format %d (%s)\n", frame_no, r->w, r->h, (int)r->fmt, il_why ? il_why : "?");
	if (!il_pass(r->depth ? 1 : 0, r, s, v, 2, pc) && !pipe_not_ready) il_fail("the whole image");
	r->il_st = 2;
	if (r->depth) { r->zlost = 0; il_n_zres++; } else il_n_res++;
}
static void il_fs_begin(int ok) {
	if (il_fast < 0) {
#ifndef XRC_NO_TOOLS
		il_fast = !(xrc_tool_env("XRC_IL_FAST") && !atoi(xrc_tool_env("XRC_IL_FAST")));
#else
		il_fast = 1;
#endif
	}
	il_fsmask = 0;
	il_fs_ok = ok && il_fast && il_dev > 0 && il_enabled();
	if (il_fs_ok) {
		u32 f, l;
		Obj *o = dev_rt(0);
		Res *r = o ? surface_image(o, &f, &l) : 0;
		il_fs_rth = r ? (int)r->h : 0;
		il_fs_mode = il_now();
	}
}
/* r's whole image sampled by pixel sampler k: its field bound instead (1) -- see field sampling, at the top */
static int il_fs_try(Res *r, u32 k) {
	u32 c, i, f, l;
	Res *fd;
	Obj *o;
	float ofs;
	if (!il_fs_ok || k >= 16 || !r || r->depth) return 0;
	if ((r->il_tf[0] >= frame_no || r->il_tf[1] >= frame_no) && il_fs_rth == (int)dev.pp[1] && !il_fs_mode) { /* (the field chain: the draw's targets read
		                                                                                                         * fields -- drawn as fields from the next frame on) */
		Obj *o2;
		for (i = 0; i < 4; i++) if ((o2 = dev_rt(i)) && o2->guest != dev.backbuf && o2->guest != hud_next && (fd = surface_image(o2, &f, &l)) && fd->w == r->w && fd->h == r->h) fd->il_post = frame_no + 1;
	}
	if (r->il_st != 1) return 0;
	if (r->fmt != VK_FORMAT_R32_SFLOAT && r->fmt != VK_FORMAT_R16_SFLOAT && !il_fs_mode && il_fs_rth * 2 > (int)r->h) return 0; /* (colors woven, last frame's
	                                                                     * rows too -- the whole picture when still; read as fields into fields -- the
	                                                                     * same rows -- or into a target of half the height or less) */
	c = r->il_cur; fd = r->il_fd[c];
	if (!fd || !r->il_tf[c] || fd->w != r->w || fd->h * 2 < r->h) return 0;
	for (i = 0; i < 4; i++) if ((o = dev_rt(i)) && surface_image(o, &f, &l) == r) return 0; /* (drawn into: not this way) */
	ofs = (0.5f - (float)((r->il_tf[c] - 1) & 1)) / (float)r->h;
	if (il_fsmask && ofs != il_fsofs) return 0;
	il_fsmask |= 1u << k; il_fsofs = ofs; il_fsres[k] = fd;
	il_n_fs++;
	return 1;
}
/* (the field chain) StretchRect of all of s into all of d, both of a size and format, s's field newer: its field into d's
 * of the same parity (half the copy), d's whole image stale -- 1 done */
static int il_copy_ok(Res *s, Res *d, u32 subres, int rects) {
	if (il_trace && s->il_st == 1 && frame_no % 300 == 0)
		xrc_log("xrc: vulkan: interlace trace: frame %llu: copy %ux%u fmt %d -> %ux%u fmt %d, subres %u rects %d, d depth %d samples %u up %d can_att %d layers %u levels %u\n", frame_no,
		        s->w, s->h, (int)s->fmt, d->w, d->h, (int)d->fmt, subres, rects, d->depth, d->samples, d->up || d->upof, d->can_att, d->layers, d->levels);
	if (il_fast <= 0 || !il_dev || subres || rects || s == d || s->il_st != 1 || s->depth || d->depth || s->samples != 1 || d->samples != 1 ||
	    s->fmt != d->fmt || s->w != d->w || s->h != d->h || d->up || d->upof || s->upof || !d->can_att || d->layers != 1 || d->levels != 1) return 0;
	return s->il_fd[s->il_cur] && s->il_tf[s->il_cur];
}
/* (il_copy_ok said so; the copy made now -- not held back): 1 done, 0 the whole images made ready for a plain copy */
static int il_copy_fields(Res *s, Res *d) {
	u32 c = s->il_cur;
	Res *fs = s->il_fd[c], *fd;
	VkImageCopy cp;
	if (s->il_st != 1 || !fs || !(fd = il_field(d, c)) || fd->w != fs->w || fd->h != fs->h) { /* (changed since: as any copy) */
		il_why = "copied"; il_read(s); il_why = "copied into"; il_written(d, 0);
		return 0;
	}
	memset(&cp, 0, sizeof cp);
	cp.srcSubresource.aspectMask = cp.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	cp.srcSubresource.layerCount = cp.dstSubresource.layerCount = 1;
	cp.extent.width = fs->w; cp.extent.height = fs->h; cp.extent.depth = 1;
	PP_OP(0);
	bq_add(fs, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); bq_add(fd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	IMG_R_XFER(fs); IMG_W_XFER(fd); bq_go();
	vkCmdCopyImage(cb, fs->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fd->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
	d->il_st = 1; d->il_cur = (u8)c; d->il_tf[c] = s->il_tf[c]; d->il_post = frame_no + 1;
	il_n_cp++;
	return 1;
}
/* r's whole image's rows into its field for this frame (an interlaced rendering loads it) */
static void il_unresolve(Res *r, u32 slot) {
	Res *t = il_field(r, slot), *s[1];
	VkImageView v[1];
	float pc[8];
	s[0] = r;
	v[0] = r->depth ? r->view : attach_view(r, 0, 0);
	pc[0] = (float)r->w; pc[1] = (float)r->h; pc[2] = (float)t->w; pc[3] = (float)t->h;
	pc[4] = (float)(frame_no & 1); pc[5] = pc[6] = pc[7] = 0.0f;
	if (il_trace && frame_no % 300 == 0) xrc_log("xrc: vulkan: interlace trace: frame %llu: load into the field %ux%u format %d (state %d)\n", frame_no, r->w, r->h, (int)r->fmt, r->il_st);
	if (!il_pass(r->depth ? 3 : 2, t, s, v, 1, pc) && !pipe_not_ready) il_fail("a load");
	il_n_un++;
}
/* r about to be read (sampled, copied, read back): its whole image made when a field is newer */
static void il_read(Res *r) { if (r && r->il_st == 1) il_resolve(r); }
/* r about to be changed outside an interlaced rendering (whole: all of it): the fields stale after */
static void il_written(Res *r, int whole) {
	if (!r || !r->il_st) return;
	if (r->il_st == 1 && !whole) il_resolve(r);
	r->il_st = 0;
}
/* a rendering that is not an interlaced one: its targets' whole images made, the fields stale after */
static void il_plain(void) {
	u32 k, f, l;
	Obj *o;
	Res *r;
	il_why = "drawn whole";
	if (il_trace && frame_no % 300 == 0) for (k = 0; k < 4; k++) if ((o = dev_rt(k)) && (r = surface_image(o, &f, &l)) && r->il_st == 1)
		xrc_log("xrc: vulkan: interlace trace: frame %llu: drawn whole: rt%u %08x %ux%u fmt %d (seen %lld post %lld)\n", frame_no, k, o->guest, r->w, r->h, (int)r->fmt,
		        (long long)(frame_no - r->il_seen), (long long)(frame_no - r->il_post));
	for (k = 0; k < 4; k++) if ((o = dev_rt(k)) && (r = surface_image(o, &f, &l)) && r->il_st) il_written(r, 0);
	if ((o = dev_ds()) && (r = surface_image(o, &f, &l)) && r->il_st) il_written(r, 0);
}
/* this frame's field of r loaded: made of the whole image unless drawn into this frame already */
static void il_sync(Res *r, u32 slot) {
	if (r->il_st && r->il_cur == slot && r->il_tf[slot] == frame_no + 1 && r->il_fd[slot]) return;
	if (il_fast > 0 && (r->il_st == 2 || (r->il_st == 1 && r->il_cur != slot)) && !r->depth && r->il_fd[slot] && r->il_tf[slot] && r->il_tf[slot] + 1 == frame_no) {
		il_n_skip++; /* (the field as it is: the rows a weave would take -- see field sampling, at the top) */
		return;
	}
	il_why = "loaded";
	if (r->il_st == 1) il_resolve(r);
	il_unresolve(r, slot);
}
/* an interlaced rendering begun (begin_render, il_pick said so): into this frame's fields of the device's attachments */
static int il_begin(void) {
	Res *cr[4], *dr = 0, *t;
	u32 n = 0, k, f, l, slot = (u32)(frame_no & 1);
	int clr[4] = {0, 0, 0, 0}, dclr = 0, sclr = 0, i;
	VkClearValue cv[4], dv;
	Obj *o;
	memset(cv, 0, sizeof cv); memset(&dv, 0, sizeof dv);
	for (k = 0; k < 4; k++) {
		Res *r;
		if (!(o = dev_rt(k)) || !(r = surface_image(o, &f, &l)) || r->depth) continue;
		cr[n++] = r;
	}
	if ((o = dev_ds()) && (dr = surface_image(o, &f, &l)) && !dr->depth) dr = 0;
	if (!n && !dr) return 0;
	for (k = 0; k < n; k++) fx_pend_settle(cr[k]);
	if (dr) fx_pend_settle(dr);
	/* the deferred clears of all of an image: the load ops, else made now */
	for (k = 0; k < n; k++) {
		if ((i = pcl_find(cr[k], 0, 0)) < 0) continue;
		if (pcl[i].w == cr[k]->w && pcl[i].h == cr[k]->h && (pcl[i].asp & VK_IMAGE_ASPECT_COLOR_BIT)) { clr[k] = 1; cv[k] = pcl[i].cv; pcl_drop(i); }
		else clear_emit(i);
	}
	if (dr && (i = pcl_find(dr, 0, 0)) >= 0) {
		if (pcl[i].w == dr->w && pcl[i].h == dr->h && !(pcl[i].asp & VK_IMAGE_ASPECT_COLOR_BIT)) {
			if (pcl[i].asp & VK_IMAGE_ASPECT_DEPTH_BIT) { dclr = 1; dv.depthStencil.depth = pcl[i].dv.depthStencil.depth; }
			if (pcl[i].asp & VK_IMAGE_ASPECT_STENCIL_BIT) { sclr = 1; dv.depthStencil.stencil = pcl[i].dv.depthStencil.stencil; }
			pcl_drop(i);
		} else clear_emit(i);
	}
	for (k = 0; k < n; k++) il_field(cr[k], slot);
	if (dr) il_field(dr, slot);
	memset(r_ca, 0, sizeof r_ca);
	for (k = 0; k < n; k++) {
		t = cr[k]->il_fd[slot];
		r_ca[k].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		r_ca[k].imageView = attach_view(t, 0, 0);
		r_ca[k].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		r_ca[k].loadOp = clr[k] ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		r_ca[k].clearValue = cv[k];
		r_ca[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		r_res[k] = t; r_fl[k][0] = r_fl[k][1] = 0; r_cfull[k] = cr[k];
	}
	memset(&r_da, 0, sizeof r_da);
	memset(&r_sa, 0, sizeof r_sa);
	r_dfull = dr;
	if (dr) {
		t = dr->il_fd[slot];
		r_da.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		r_da.imageView = attach_view(t, 0, 0);
		r_da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		r_da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		r_sa = r_da;
		r_da.loadOp = dclr ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		r_sa.loadOp = sclr ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		r_da.clearValue = r_sa.clearValue = dv;
		r_dres = t; r_dfl[0] = r_dfl[1] = 0;
	}
	t = n ? cr[0]->il_fd[slot] : dr->il_fd[slot];
	memset(&r_ri, 0, sizeof r_ri);
	r_ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
	r_ri.renderArea.extent.width = t->w; r_ri.renderArea.extent.height = t->h;
	r_ri.layerCount = 1;
	r_ri.colorAttachmentCount = n; r_ri.pColorAttachments = r_ca;
	if (dr) { r_ri.pDepthAttachment = &r_da; if (dr->stencil) r_ri.pStencilAttachment = &r_sa; }
	r_pending = 1; r_cleared = 0; r_folded = 0;
	for (k = 0; k < n; k++) if (clr[k]) { r_cleared = 1; r_folded++; }
	if (dclr || sclr) { r_cleared = 1; r_folded++; }
	in_render = 1;
	memcpy(cur_rt, dev.rt, sizeof cur_rt);
	cur_ds = dev.ds;
	cur_extent.width = n ? cr[0]->w : dr->w; cur_extent.height = n ? cr[0]->h : dr->h; /* (the whole image's: the viewport's, the clears' -- set_viewport_scissor halves) */
	r_il = 1; il_par = (int)(frame_no & 1); il_slot = slot;
	il_n_r++;
	if (vlog && frame_no >= il_st_frame + 600) {
		if (il_st_frame) xrc_log("xrc: vulkan: interlaced rendering: per frame %.2f renderings, %.2f whole images made (%.2f depth), %.2f loads of a whole image, %.2f loads skipped, %.2f fields sampled, %.2f copied\n",
		                         il_n_r / 600, il_n_res / 600, il_n_zres / 600, il_n_un / 600, il_n_skip / 600, il_n_fs / 600, il_n_cp / 600);
		il_n_r = il_n_res = il_n_zres = il_n_un = il_n_skip = il_n_fs = il_n_cp = 0;
		il_st_frame = frame_no;
	}
	return 1;
}
/* an interlaced rendering about to begin on the GPU (render_go; its load ops final): the fields it loads made current
 * (the passes recorded before it), its targets' fields newer from now on */
static void il_go(void) {
	u32 k;
	Res *r;
	il_going = 1;
	for (k = 0; k < r_ri.colorAttachmentCount; k++) if (r_ca[k].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) il_sync(r_cfull[k], il_slot);
	if (r_ri.pDepthAttachment && (r_da.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD || (r_ri.pStencilAttachment && r_sa.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD))) { il_sync(r_dfull, il_slot); ZREAD(r_dfull); }
	il_going = 0;
	for (k = 0; k <= r_ri.colorAttachmentCount; k++) {
		r = k < r_ri.colorAttachmentCount ? r_cfull[k] : r_ri.pDepthAttachment ? r_dfull : 0;
		if (!r) continue;
		r->il_st = 1; r->il_cur = (u8)il_slot; r->il_tf[il_slot] = frame_no + 1; r->wframe = frame_no + 1;
	}
}
