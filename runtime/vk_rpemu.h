/* vk_rpemu.h -- dynamic rendering on a Vulkan without it (included by vk_d3d9.c after vk_cs.h). 2026-11-27.
 *
 * The renderer draws with dynamic rendering (vkCmdBeginRendering, pipelines made with VkPipelineRenderingCreateInfo):
 * core in Vulkan 1.3, VK_KHR_dynamic_rendering on 1.1 / 1.2 (and 1.0 with what it needs). A device with neither (every
 * Vulkan 1.0 driver, many 1.1 / 1.2 Android drivers) -- or XRC_VK_RENDERPASS=1 (a test of this path on any GPU) -- gets
 * classic render passes in their place, made here from the same information (rp_emu):
 *   - vkCmdBeginRendering -> vkCmdBeginRenderPass with a render pass of those attachments (their formats, sample
 *     counts, load / store ops and layouts: one subpass, each attachment in the layout it is already in -- the renderer
 *     changes layouts with its own barriers, outside renderings) and a framebuffer of those views; vkCmdEndRendering ->
 *     vkCmdEndRenderPass;
 *   - a pipeline made with VkPipelineRenderingCreateInfo -> with a render pass compatible with those formats instead;
 *   - the views' formats (and their images' sample counts) are kept from their creation, as the begin has only views.
 * Render passes are kept for good (few: one per combination); framebuffers until one of their views is destroyed --
 * which the renderer does only once the GPU is done with it, and so with the framebuffer. Every table is under rp_m:
 * views are made on the game's thread, renderings begun on the submit thread (vk_cs.h). */
static int rp_emu;
static pthread_mutex_t rp_m = PTHREAD_MUTEX_INITIALIZER;
static PFN_vkCreateGraphicsPipelines rp_real_cgp;
static PFN_vkCreateImageView rp_real_civ;
static PFN_vkDestroyImageView rp_real_div;
static PFN_vkCreateImage rp_real_ci;
static PFN_vkDestroyImage rp_real_di;
static PFN_vkCreateRenderPass rp_CreateRenderPass;
static PFN_vkCreateFramebuffer rp_CreateFramebuffer;
static PFN_vkDestroyFramebuffer rp_DestroyFramebuffer;
static PFN_vkCmdBeginRenderPass rp_CmdBeginRenderPass;
static PFN_vkCmdEndRenderPass rp_CmdEndRenderPass;
#define RP_H(x) ((uint64_t)(uintptr_t)(x)) /* (a handle as a key: 64-bit targets only, where they are pointers) */

/* images with more than one sample (few: MSAA targets) */
static struct { uint64_t img; u32 samples; } rp_msaa[256];
static u32 rp_nmsaa;
static u32 rp_img_samples(VkImage img) {
	u32 k;
	for (k = 0; k < rp_nmsaa; k++) if (rp_msaa[k].img == RP_H(img)) return rp_msaa[k].samples;
	return 1;
}
/* views: format and sample count, an open-addressed table (grown at half full; deleted slots marked) */
typedef struct { uint64_t v; VkFormat f; u32 samples; } RpView;
#define RP_DEL 1ull /* (a deleted slot's key: no handle is 1) */
static RpView *rp_views;
static u32 rp_vcap, rp_vn, rp_vused; /* (live views; slots ever used, deleted ones included: the probes end at an unused one) */
static u32 rp_vhash(uint64_t v) { v ^= v >> 33; v *= 0xff51afd7ed558ccdull; v ^= v >> 33; return (u32)v; }
static void rp_view_put(uint64_t v, VkFormat f, u32 samples) {
	u32 i, k;
	if (rp_vused * 2 >= rp_vcap) { /* grow (and drop the deleted slots) */
		RpView *old = rp_views;
		u32 oc = rp_vcap;
		rp_vcap = oc ? oc * 2 : 4096;
		rp_views = (RpView *)calloc(rp_vcap, sizeof *rp_views);
		rp_vn = rp_vused = 0;
		for (k = 0; k < oc; k++) if (old[k].v > RP_DEL) rp_view_put(old[k].v, old[k].f, old[k].samples);
		free(old);
	}
	for (i = rp_vhash(v) & (rp_vcap - 1); rp_views[i].v > RP_DEL; i = (i + 1) & (rp_vcap - 1)) {}
	if (!rp_views[i].v) rp_vused++;
	rp_views[i].v = v; rp_views[i].f = f; rp_views[i].samples = samples;
	rp_vn++;
}
static RpView *rp_view_get(uint64_t v) {
	u32 i;
	if (!rp_vcap) return 0;
	for (i = rp_vhash(v) & (rp_vcap - 1); rp_views[i].v; i = (i + 1) & (rp_vcap - 1)) if (rp_views[i].v == v) return &rp_views[i];
	return 0;
}

/* render passes, by what makes them */
typedef struct {
	u32 n; /* color attachment slots */
	struct { VkFormat f; u32 s, lo, st; VkImageLayout l; } c[8];
	VkFormat df; u32 ds, dlo, dst, slo, sst; VkImageLayout dl;
} RpKey;
static struct { RpKey k; VkRenderPass rp; } *rp_passes;
static u32 rp_npass, rp_cpass;
static VkRenderPass rp_get(const RpKey *k) {
	VkAttachmentDescription ad[9];
	VkAttachmentReference cr[8], dr;
	VkSubpassDescription sd;
	VkRenderPassCreateInfo ci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
	VkRenderPass rp = VK_NULL_HANDLE;
	u32 i, na = 0;
	for (i = 0; i < rp_npass; i++) if (!memcmp(&rp_passes[i].k, k, sizeof *k)) return rp_passes[i].rp;
	memset(ad, 0, sizeof ad); memset(&sd, 0, sizeof sd);
	for (i = 0; i < k->n; i++) {
		if (k->c[i].f == VK_FORMAT_UNDEFINED) { cr[i].attachment = VK_ATTACHMENT_UNUSED; cr[i].layout = VK_IMAGE_LAYOUT_UNDEFINED; continue; }
		ad[na].format = k->c[i].f; ad[na].samples = (VkSampleCountFlagBits)k->c[i].s;
		ad[na].loadOp = (VkAttachmentLoadOp)k->c[i].lo; ad[na].storeOp = (VkAttachmentStoreOp)k->c[i].st;
		ad[na].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ad[na].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		ad[na].initialLayout = ad[na].finalLayout = k->c[i].l;
		cr[i].attachment = na; cr[i].layout = k->c[i].l;
		na++;
	}
	sd.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	sd.colorAttachmentCount = k->n; sd.pColorAttachments = k->n ? cr : 0;
	if (k->df != VK_FORMAT_UNDEFINED) {
		ad[na].format = k->df; ad[na].samples = (VkSampleCountFlagBits)k->ds;
		ad[na].loadOp = (VkAttachmentLoadOp)k->dlo; ad[na].storeOp = (VkAttachmentStoreOp)k->dst;
		ad[na].stencilLoadOp = (VkAttachmentLoadOp)k->slo; ad[na].stencilStoreOp = (VkAttachmentStoreOp)k->sst;
		ad[na].initialLayout = ad[na].finalLayout = k->dl;
		dr.attachment = na; dr.layout = k->dl;
		sd.pDepthStencilAttachment = &dr;
		na++;
	}
	ci.attachmentCount = na; ci.pAttachments = ad;
	ci.subpassCount = 1; ci.pSubpasses = &sd;
	if (rp_CreateRenderPass(vd, &ci, 0, &rp) != VK_SUCCESS) { xrc_log("xrc: vulkan: render pass emulation: vkCreateRenderPass failed\n"); return VK_NULL_HANDLE; }
	if (rp_npass == rp_cpass) {
		rp_cpass = rp_cpass ? rp_cpass * 2 : 64;
		rp_passes = realloc(rp_passes, rp_cpass * sizeof *rp_passes);
	}
	rp_passes[rp_npass].k = *k; rp_passes[rp_npass].rp = rp; rp_npass++;
	return rp;
}
/* framebuffers, by render pass, views and size */
typedef struct { VkRenderPass rp; uint64_t v[9]; u32 nv, w, h, layers; VkFramebuffer fb; } RpFb;
static RpFb *rp_fbs;
static u32 rp_nfb, rp_cfb;
static VkFramebuffer rp_fb_get(VkRenderPass rp, const VkImageView *v, u32 nv, u32 w, u32 h, u32 layers) {
	VkFramebufferCreateInfo ci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
	VkFramebuffer fb = VK_NULL_HANDLE;
	u32 i, k;
	for (i = 0; i < rp_nfb; i++) {
		RpFb *f = &rp_fbs[i];
		if (f->rp != rp || f->nv != nv || f->w != w || f->h != h || f->layers != layers) continue;
		for (k = 0; k < nv && f->v[k] == RP_H(v[k]); k++) {}
		if (k == nv) return f->fb;
	}
	ci.renderPass = rp; ci.attachmentCount = nv; ci.pAttachments = v;
	ci.width = w; ci.height = h; ci.layers = layers ? layers : 1;
	if (rp_CreateFramebuffer(vd, &ci, 0, &fb) != VK_SUCCESS) { xrc_log("xrc: vulkan: render pass emulation: vkCreateFramebuffer failed\n"); return VK_NULL_HANDLE; }
	if (rp_nfb == rp_cfb) {
		rp_cfb = rp_cfb ? rp_cfb * 2 : 256;
		rp_fbs = realloc(rp_fbs, rp_cfb * sizeof *rp_fbs);
	}
	{
		RpFb *f = &rp_fbs[rp_nfb++];
		f->rp = rp; f->nv = nv; f->w = w; f->h = h; f->layers = layers;
		for (k = 0; k < nv; k++) f->v[k] = RP_H(v[k]);
		f->fb = fb;
	}
	return fb;
}

/* the wrapped device functions */
static VkResult VKAPI_CALL rp_ci(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *img) {
	VkResult r = rp_real_ci(d, ci, a, img);
	if (r == VK_SUCCESS && ci->samples > 1) {
		pthread_mutex_lock(&rp_m);
		if (rp_nmsaa < 256) { rp_msaa[rp_nmsaa].img = RP_H(*img); rp_msaa[rp_nmsaa].samples = (u32)ci->samples; rp_nmsaa++; }
		pthread_mutex_unlock(&rp_m);
	}
	return r;
}
static void VKAPI_CALL rp_di(VkDevice d, VkImage img, const VkAllocationCallbacks *a) {
	u32 k;
	pthread_mutex_lock(&rp_m);
	for (k = 0; k < rp_nmsaa; k++) if (rp_msaa[k].img == RP_H(img)) { rp_msaa[k] = rp_msaa[--rp_nmsaa]; break; }
	pthread_mutex_unlock(&rp_m);
	rp_real_di(d, img, a);
}
static VkResult VKAPI_CALL rp_civ(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *v) {
	VkResult r = rp_real_civ(d, ci, a, v);
	if (r == VK_SUCCESS) {
		pthread_mutex_lock(&rp_m);
		rp_view_put(RP_H(*v), ci->format, rp_img_samples(ci->image));
		pthread_mutex_unlock(&rp_m);
	}
	return r;
}
static void VKAPI_CALL rp_div(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) {
	u32 i, k;
	RpView *e;
	pthread_mutex_lock(&rp_m);
	if ((e = rp_view_get(RP_H(v)))) { e->v = RP_DEL; rp_vn--; } /* (rp_vn: live views -- the deleted slot is reused) */
	for (i = 0; i < rp_nfb;) { /* its framebuffers: the GPU is done with them (as with the view) */
		RpFb *f = &rp_fbs[i];
		for (k = 0; k < f->nv && f->v[k] != RP_H(v); k++) {}
		if (k < f->nv) { rp_DestroyFramebuffer(d, f->fb, 0); rp_fbs[i] = rp_fbs[--rp_nfb]; }
		else i++;
	}
	pthread_mutex_unlock(&rp_m);
	rp_real_div(d, v, a);
}
static void rp_key_depth(RpKey *k, VkFormat df, u32 samples, const VkRenderingAttachmentInfo *d, const VkRenderingAttachmentInfo *s) {
	k->df = df; k->ds = samples;
	k->dlo = d && d->imageView ? (u32)d->loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	k->dst = d && d->imageView ? (u32)d->storeOp : VK_ATTACHMENT_STORE_OP_DONT_CARE;
	k->slo = s && s->imageView ? (u32)s->loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	k->sst = s && s->imageView ? (u32)s->storeOp : VK_ATTACHMENT_STORE_OP_DONT_CARE;
	k->dl = d && d->imageView ? d->imageLayout : s ? s->imageLayout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
}
static void VKAPI_CALL rp_begin(VkCommandBuffer c, const VkRenderingInfo *ri) {
	RpKey k;
	VkImageView v[9];
	VkClearValue cv[9];
	VkRenderPassBeginInfo bi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
	const VkRenderingAttachmentInfo *da = ri->pDepthAttachment && ri->pDepthAttachment->imageView ? ri->pDepthAttachment : 0;
	const VkRenderingAttachmentInfo *sa = ri->pStencilAttachment && ri->pStencilAttachment->imageView ? ri->pStencilAttachment : 0;
	u32 i, nv = 0;
	RpView *e;
	memset(&k, 0, sizeof k);
	k.n = ri->colorAttachmentCount < 8 ? ri->colorAttachmentCount : 8;
	pthread_mutex_lock(&rp_m);
	for (i = 0; i < k.n; i++) {
		const VkRenderingAttachmentInfo *a = &ri->pColorAttachments[i];
		if (!a->imageView || !(e = rp_view_get(RP_H(a->imageView)))) { k.c[i].f = VK_FORMAT_UNDEFINED; continue; }
		k.c[i].f = e->f; k.c[i].s = e->samples; k.c[i].lo = (u32)a->loadOp; k.c[i].st = (u32)a->storeOp; k.c[i].l = a->imageLayout;
		cv[nv] = a->clearValue; v[nv++] = a->imageView;
	}
	if (da || sa) {
		const VkRenderingAttachmentInfo *x = da ? da : sa;
		if ((e = rp_view_get(RP_H(x->imageView)))) {
			rp_key_depth(&k, e->f, e->samples, da, sa);
			cv[nv] = x->clearValue; v[nv++] = x->imageView;
		}
	}
	bi.renderPass = rp_get(&k);
	bi.framebuffer = bi.renderPass ? rp_fb_get(bi.renderPass, v, nv, (u32)(ri->renderArea.offset.x + (int)ri->renderArea.extent.width),
	                                           (u32)(ri->renderArea.offset.y + (int)ri->renderArea.extent.height), ri->layerCount) : VK_NULL_HANDLE;
	pthread_mutex_unlock(&rp_m);
	if (!bi.framebuffer) return; /* (logged: the draws that follow then fail validation, not the game) */
	bi.renderArea = ri->renderArea;
	bi.clearValueCount = nv; bi.pClearValues = cv;
	rp_CmdBeginRenderPass(c, &bi, VK_SUBPASS_CONTENTS_INLINE);
}
static void VKAPI_CALL rp_end(VkCommandBuffer c) { rp_CmdEndRenderPass(c); }
static VkResult VKAPI_CALL rp_cgp(VkDevice d, VkPipelineCache pc, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out) {
	uint32_t i;
	VkResult r = VK_SUCCESS;
	for (i = 0; i < n; i++) {
		VkGraphicsPipelineCreateInfo g = ci[i];
		const VkPipelineRenderingCreateInfo *pr = (const VkPipelineRenderingCreateInfo *)g.pNext;
		if (pr && pr->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
			RpKey k;
			u32 s = g.pMultisampleState ? (u32)g.pMultisampleState->rasterizationSamples : 1, j;
			memset(&k, 0, sizeof k);
			k.n = pr->colorAttachmentCount < 8 ? pr->colorAttachmentCount : 8;
			for (j = 0; j < k.n; j++) {
				k.c[j].f = pr->pColorAttachmentFormats[j];
				if (k.c[j].f == VK_FORMAT_UNDEFINED) continue;
				k.c[j].s = s; k.c[j].lo = VK_ATTACHMENT_LOAD_OP_LOAD; k.c[j].st = VK_ATTACHMENT_STORE_OP_STORE; k.c[j].l = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			}
			if (pr->depthAttachmentFormat != VK_FORMAT_UNDEFINED || pr->stencilAttachmentFormat != VK_FORMAT_UNDEFINED) {
				k.df = pr->depthAttachmentFormat != VK_FORMAT_UNDEFINED ? pr->depthAttachmentFormat : pr->stencilAttachmentFormat;
				k.ds = s; k.dlo = k.slo = VK_ATTACHMENT_LOAD_OP_LOAD; k.dst = k.sst = VK_ATTACHMENT_STORE_OP_STORE;
				k.dl = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
			}
			g.pNext = pr->pNext; /* (a compatible render pass instead: only the formats and sample counts matter) */
			pthread_mutex_lock(&rp_m);
			g.renderPass = rp_get(&k);
			pthread_mutex_unlock(&rp_m);
			g.subpass = 0;
		}
		r = rp_real_cgp(d, pc, 1, &g, a, &out[i]);
		if (r != VK_SUCCESS) { for (; i < n; i++) out[i] = VK_NULL_HANDLE; break; }
	}
	return r;
}
/* after the device's functions are loaded: the wrapped ones in their place */
static int rp_install(void) {
	rp_CreateRenderPass = (PFN_vkCreateRenderPass)vkGetDeviceProcAddr(vd, "vkCreateRenderPass");
	rp_CreateFramebuffer = (PFN_vkCreateFramebuffer)vkGetDeviceProcAddr(vd, "vkCreateFramebuffer");
	rp_DestroyFramebuffer = (PFN_vkDestroyFramebuffer)vkGetDeviceProcAddr(vd, "vkDestroyFramebuffer");
	rp_CmdBeginRenderPass = (PFN_vkCmdBeginRenderPass)vkGetDeviceProcAddr(vd, "vkCmdBeginRenderPass");
	rp_CmdEndRenderPass = (PFN_vkCmdEndRenderPass)vkGetDeviceProcAddr(vd, "vkCmdEndRenderPass");
	if (!rp_CreateRenderPass || !rp_CreateFramebuffer || !rp_DestroyFramebuffer || !rp_CmdBeginRenderPass || !rp_CmdEndRenderPass) return 0;
	rp_real_cgp = vkCreateGraphicsPipelines; vkCreateGraphicsPipelines = rp_cgp;
	rp_real_civ = vkCreateImageView; vkCreateImageView = rp_civ;
	rp_real_div = vkDestroyImageView; vkDestroyImageView = rp_div;
	rp_real_ci = vkCreateImage; vkCreateImage = rp_ci;
	rp_real_di = vkDestroyImage; vkDestroyImage = rp_di;
	vkr_vkCmdBeginRendering = rp_begin;
	vkr_vkCmdEndRendering = rp_end;
	return 1;
}
