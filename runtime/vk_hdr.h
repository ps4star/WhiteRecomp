/* vk_hdr.h -- HDR output (included by vk_d3d9.c after vk_taa.h). 2026-11-27, issue #28.
 *
 * XRC_HDR=1 (the launcher's Display > HDR): an HDR swap chain where the display / system offers one
 * (VK_EXT_swapchain_colorspace): HDR10 -- a 10-bit format with VK_COLOR_SPACE_HDR10_ST2084_EXT, which the drivers offer
 * when the display is in HDR (Windows: Settings > Display > Use HDR); none (HDR off, an SDR display): the SDR swap chain
 * as always, logged. XRC_HDR=2: scRGB as well when there is no HDR10 -- FP16 with VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT
 * -- not by default: the Windows drivers offer it on SDR desktops too, where everything above 80 nits clips. The game itself still draws its 8-bit SDR frame; at Present, shaders/hdr.frag turns that into the HDR
 * signal in an image of the swap chain's format, which is then copied to the swap chain as the back buffer was:
 *   - the SDR picture where it was: the game's white at paper white (XRC_HDR_PAPER nits, default 200), everything
 *     below the knee (XRC_HDR_KNEE, percent of linear SDR luminance, default 50) exactly the SDR picture;
 *   - above the knee the highlights spread up to the display's peak (XRC_HDR_PEAK nits, default 1000), the colours'
 *     ratios kept -- skies, lights, sparks, magic;
 *   - only the 3D image: the game copies its finished 3D image into the surface it draws the HUD over (fxaa_copy's
 *     moment, hdr_scene_snap) -- a copy of it is kept, and a pixel of the frame that differs from it (the HUD, a menu
 *     over the game) is not expanded. A frame without a 3D image (menus, movies) is SDR at paper white.
 * The display's own tone mapping does the rest (no HDR metadata is sent). Tools: XRC_HDR_DEBUG=1 -- no HDR swap chain;
 * the back buffer replaced by a picture of what is expanded (red) and what is taken as the HUD (blue), before XRC_SHOT. */
static int hdr_want = -1;        /* XRC_HDR (or XRC_HDR_DEBUG) */
static int hdr_dbg;              /* XRC_HDR_DEBUG (tools) */
static int hdr_ext;              /* VK_EXT_swapchain_colorspace enabled on the instance */
static int hdr_mode;             /* the swap chain: 0 SDR, 1 HDR10 (PQ), 2 scRGB */
static float hdr_paper = 200.0f, hdr_peak = 1000.0f, hdr_knee = 0.5f;
static Res *hdr_out, *hdr_scene; /* (the HDR picture to present; the frame's 3D image before the HUD) */
static unsigned long long hdr_scene_frame = ~0ull;
static VkShaderModule hdr_fsm;
static struct { VkFormat f; VkPipeline p; } hdr_pipes[4];

static int hdr_wanted(void) {
	if (hdr_want < 0) {
		const char *e = xrc_getenv("XRC_HDR");
		hdr_want = e && atoi(e) > 0 ? atoi(e) : 0; /* (1: HDR10 only; 2: scRGB as well -- see hdr_pick) */
		hdr_dbg = xrc_tool_env("XRC_HDR_DEBUG") != 0;
		if (hdr_dbg) hdr_want = 1;
		if ((e = xrc_getenv("XRC_HDR_PAPER")) && atof(e) >= 80.0 && atof(e) <= 1000.0) hdr_paper = (float)atof(e);
		if ((e = xrc_getenv("XRC_HDR_PEAK")) && atof(e) >= 100.0 && atof(e) <= 10000.0) hdr_peak = (float)atof(e);
		if ((e = xrc_getenv("XRC_HDR_KNEE")) && atoi(e) >= 10 && atoi(e) <= 95) hdr_knee = (float)atoi(e) / 100.0f;
		if (hdr_peak < hdr_paper) hdr_peak = hdr_paper;
	}
	return hdr_want;
}
/* the swap chain's format and colour space from the surface's list (make_swapchain): HDR10, else scRGB, else 0 (SDR) */
/* (a format the pass can draw into and present_copy blit from: else no HDR -- an SDR picture in an HDR swap chain is wrong) */
static int hdr_fmt_ok(VkFormat f) {
	VkFormatProperties fp;
	const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
	vkGetPhysicalDeviceFormatProperties(phys, f, &fp);
	return (fp.optimalTilingFeatures & need) == need;
}
static int hdr_pick(const VkSurfaceFormatKHR *sf, u32 n, VkFormat *f, VkColorSpaceKHR *cs) {
	u32 k;
	static int said;
	if (!hdr_wanted() || hdr_dbg) return 0;
	if (hdr_ext) {
		for (k = 0; k < n; k++)
			if (sf[k].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT && (sf[k].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || sf[k].format == VK_FORMAT_A2R10G10B10_UNORM_PACK32) && hdr_fmt_ok(sf[k].format)) {
				*f = sf[k].format; *cs = sf[k].colorSpace;
				if (!said++) xrc_log("xrc: vulkan: HDR: HDR10 (PQ, BT.2020), paper white %.0f nits, peak %.0f, knee %.0f%%\n", hdr_paper, hdr_peak, hdr_knee * 100.0f);
				return 1;
			}
		if (hdr_want >= 2) for (k = 0; k < n; k++) /* (scRGB only when asked: the drivers offer it on SDR desktops too -- Windows HDR off -- where all above 80 nits clips) */
			if (sf[k].colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT && sf[k].format == VK_FORMAT_R16G16B16A16_SFLOAT && hdr_fmt_ok(sf[k].format)) {
				*f = sf[k].format; *cs = sf[k].colorSpace;
				if (!said++) xrc_log("xrc: vulkan: HDR: scRGB (FP16), paper white %.0f nits, peak %.0f, knee %.0f%%\n", hdr_paper, hdr_peak, hdr_knee * 100.0f);
				return 2;
			}
	}
	if (!said++) xrc_log("xrc: vulkan: HDR: the display offers no HDR swap chain (%s): SDR. (Windows: turn on Settings > Display > Use HDR.)\n",
	                     hdr_ext ? "no HDR10 / scRGB format" : "no VK_EXT_swapchain_colorspace");
	return 0;
}
static VkPipeline hdr_pipeline(VkFormat f) {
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
	int k;
	pipe_not_ready = 0;
	for (k = 0; k < 4 && hdr_pipes[k].p; k++) if (hdr_pipes[k].f == f) return hdr_pipes[k].p;
	if (k == 4 || !taa_setup()) return VK_NULL_HANDLE; /* (taa_vsm: the full-screen triangle) */
	if (!hdr_fsm) {
		VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
		mi.codeSize = sizeof HDR_FRAG_SPV; mi.pCode = HDR_FRAG_SPV;
		if (vkCreateShaderModule(vd, &mi, 0, &hdr_fsm) != VK_SUCCESS) { hdr_fsm = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
	}
	st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = taa_vsm; st[0].pName = "main";
	st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = hdr_fsm; st[1].pName = "main";
	ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	vp.viewportCount = 1; vp.scissorCount = 1;
	rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.frontFace = VK_FRONT_FACE_CLOCKWISE; rs.lineWidth = 1.0f;
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	memset(&ba, 0, sizeof ba);
	ba.colorWriteMask = 0xf;
	cbs.attachmentCount = 1; cbs.pAttachments = &ba;
	ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
	ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &f;
	gi.pNext = &ri;
	gi.stageCount = 2; gi.pStages = st;
	gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp; gi.pRasterizationState = &rs;
	gi.pMultisampleState = &ms; gi.pDepthStencilState = &dss; gi.pColorBlendState = &cbs; gi.pDynamicState = &ds;
	gi.layout = playout;
	if (!pipe_own(&gi, 0x400u, (u32)f, 0, &p)) return VK_NULL_HANDLE; /* (being made by a builder -- 2026-12-20) */
	if (!p) { xrc_log("xrc: vulkan: HDR: the pipeline failed\n"); return VK_NULL_HANDLE; }
	hdr_pipes[k].f = f; hdr_pipes[k].p = p;
	return p;
}
/* the frame's 3D image as it goes under the HUD (be_stretch_rect, the copy into hud_rt): kept for the HUD test */
static void hdr_scene_snap(Res *s) {
	VkImageCopy ic;
	if (!hdr_wanted() || (!hdr_mode && !hdr_dbg) || s->depth || s->samples > 1) return;
	/* (only a frame that drew a 3D scene -- 32 depth-tested draws at least: issue #34, quitting to the title screen with
	 * HDR on kept the stage's look -- the game goes on copying its 3D layer under the title's pictures, untouched or only
	 * cleared, and the title was expanded as a 3D image; at the first boot it never copies it, the title stayed SDR) */
	if (z3d_frame != frame_no + 1 || z3d_draws < 32) {
		static int said;
		if (!said++) xrc_log("xrc: vulkan: HDR: a frame copies its 3D layer without a 3D scene drawn (%u depth-tested draws): kept SDR\n", z3d_frame == frame_no + 1 ? z3d_draws : 0u);
		return;
	}
	end_render();
	hdr_scene = fx_image(hdr_scene, s, s->w, s->h);
	memset(&ic, 0, sizeof ic);
	ic.srcSubresource.aspectMask = ic.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	ic.srcSubresource.layerCount = ic.dstSubresource.layerCount = 1;
	ic.extent.width = s->w; ic.extent.height = s->h; ic.extent.depth = 1;
	bq_add(s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); bq_add(hdr_scene, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	IMG_R_XFER(s); IMG_W_XFER(hdr_scene); bq_go();
	vkCmdCopyImage(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hdr_scene->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
	hdr_scene_frame = frame_no;
}
/* the back buffer bb as the HDR picture (an image of the swap chain's format, bb's size) to present instead -- bb
 * itself when HDR is off or the pass cannot be made. dbg: the debug picture, in bb's own format */
static Res *hdr_pass(Res *bb, int dbg) {
	VkPipeline pipe;
	VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
	VkWriteDescriptorSet wr[2];
	VkDescriptorImageInfo ii[2];
	VkViewport vp;
	VkRect2D sc;
	VkDeviceSize uoff;
	Res like, *out, *scn;
	float *u;
	int k, have_scene;
	struct { float fix[4]; int afunc; float aref; float pad[2]; } pc;
	if (!bb || (!hdr_mode && !dbg) || bb->samples > 1 || !blit_setup()) return bb;
	like = *bb;
	if (!dbg) { like.fmt = swap_fmt; like.bpp_block = swap_fmt == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4; }
	pipe = hdr_pipeline(like.fmt);
	if (!pipe && pipe_not_ready) return bb; /* (its pipeline being made by a builder: this frame as it is, the next ones expanded -- 2026-12-20) */
	if (!pipe) { /* (no pass: HDR off for good -- the swap chain made again as SDR at the next Present) */
		if (!dbg && hdr_mode) { xrc_log("xrc: vulkan: HDR: the pass could not be made: SDR\n"); hdr_want = 0; hdr_mode = 0; __atomic_store_n(&swap_ok, 0, __ATOMIC_RELEASE); }
		return bb;
	}
	end_render();
	out = hdr_out = fx_image(hdr_out, &like, bb->w, bb->h);
	have_scene = hdr_scene && hdr_scene_frame == frame_no && hdr_scene->w == bb->w && hdr_scene->h == bb->h;
	if (hdr_dbg && frame_no % 120 == 0) xrc_log("xrc: vulkan: HDR: frame %llu: %u depth-tested draws, the 3D image %s\n", frame_no, z3d_frame == frame_no + 1 ? z3d_draws : 0u, have_scene ? "kept (expanded)" : "none (SDR)"); /* (XRC_HDR_DEBUG: issue #34 checks) */
	scn = have_scene ? pic_adjust(hdr_scene, 1) : bb; /* (the picture adjusted: its 3D image too, the same -- vk_d3d9.c pic_adjust) */
	uoff = ring_alloc(SM3_UBO_SIZE, props.limits.minUniformBufferOffsetAlignment > 16 ? props.limits.minUniformBufferOffsetAlignment : 16, (void **)&u);
	memset(u, 0, SM3_UBO_SIZE);
	u[0] = hdr_paper; u[1] = hdr_peak; u[2] = hdr_knee; u[3] = have_scene ? 1.0f : 0.0f;
	u[4] = dbg ? 3.0f : (float)hdr_mode; u[5] = 2.2f; u[6] = 0.06f;
	bq_add(bb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	if (scn != bb) bq_add(scn, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	bq_add(out, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	img_access(bb, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	if (scn != bb) img_access(scn, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	img_access(out, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
	bq_go();
	ca.imageView = attach_view(out, 0, 0);
	ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	ri.renderArea.extent.width = out->w; ri.renderArea.extent.height = out->h;
	ri.layerCount = 1;
	ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
	vkCmdBeginRendering(cb, &ri);
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
	bind_consts(uoff, uoff);
	memset(wr, 0, sizeof wr);
	ii[0].sampler = blit_smp[0]; ii[0].imageView = attach_view(bb, 0, 0);
	ii[1].sampler = blit_smp[0]; ii[1].imageView = scn == bb ? ii[0].imageView : scn->view;
	for (k = 0; k < 2; k++) {
		ii[k].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		wr[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[k].dstBinding = 2 + (u32)k; wr[k].descriptorCount = 1;
		wr[k].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[k].pImageInfo = &ii[k];
	}
	vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 2, wr);
	memset(&pc, 0, sizeof pc);
	pc.afunc = 8;
	vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, SM3_PUSH_SIZE, &pc);
	vp.x = 0; vp.y = 0; vp.width = (float)out->w; vp.height = (float)out->h; vp.minDepth = 0; vp.maxDepth = 1;
	vkCmdSetViewport(cb, 0, 1, &vp);
	sc.offset.x = sc.offset.y = 0; sc.extent.width = out->w; sc.extent.height = out->h;
	vkCmdSetScissor(cb, 0, 1, &sc);
	vkCmdDraw(cb, 3, 1, 0, 0);
	vkCmdEndRendering(cb);
	{
		static int said;
		if (!said && have_scene) { said = 1; xrc_log("xrc: vulkan: HDR: first frame with a 3D image (%ux%u): its highlights expanded, the HUD not\n", bb->w, bb->h); }
	}
	return out;
}
/* (tools, XRC_HDR_DEBUG) the debug picture copied over the back buffer, for XRC_SHOT and the window */
static void hdr_debug(Res *bb) {
	VkImageCopy ic;
	Res *o;
	if (!hdr_wanted() || !hdr_dbg || !bb || (o = hdr_pass(bb, 1)) == bb) return;
	memset(&ic, 0, sizeof ic);
	ic.srcSubresource.aspectMask = ic.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	ic.srcSubresource.layerCount = ic.dstSubresource.layerCount = 1;
	ic.extent.width = bb->w; ic.extent.height = bb->h; ic.extent.depth = 1;
	bq_add(o, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); bq_add(bb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	IMG_R_XFER(o); IMG_W_XFER(bb); bq_go();
	vkCmdCopyImage(cb, o->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bb->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
}
