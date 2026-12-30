// third_party/lsfg/xrc_lsfg.cpp : see src/runtime/xrc_lsfg.h. The table of the shaders' resource ids, and the renumbering of the
// bindings after the translation, are lsfg-vk's (src/extract/, MIT: framegen/LICENSE.md). No exception leaves this file.
#include "xrc_lsfg.h"
#include <volk.h>
#include <lsfg_3_1p.hpp>
#include <common/exception.hpp>
#include <thirdparty/spirv.hpp>
#include <dxbc_modinfo.h>
#include <dxbc_module.h>
#include <dxbc_reader.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "mipmaps_replacement_spv.h" // (made by tools/lsfg_build.sh of mipmaps_replacement.comp)

namespace {
using Bytes = std::vector<uint8_t>;

const std::map<std::string, uint32_t> ids{
	{"p_alpha[0]", 290}, {"p_alpha[1]", 291}, {"p_alpha[2]", 292}, {"p_alpha[3]", 293}, {"p_beta[0]", 298}, {"p_beta[1]", 299},
	{"p_beta[2]", 300}, {"p_beta[3]", 301}, {"p_beta[4]", 302}, {"p_gamma[0]", 280}, {"p_gamma[1]", 282}, {"p_gamma[2]", 283},
	{"p_gamma[3]", 284}, {"p_gamma[4]", 285}, {"p_delta[0]", 280}, {"p_delta[1]", 286}, {"p_delta[2]", 287}, {"p_delta[3]", 288},
	{"p_delta[4]", 289}, {"p_delta[5]", 281}, {"p_delta[6]", 294}, {"p_delta[7]", 295}, {"p_delta[8]", 296}, {"p_delta[9]", 297},
	{"p_generate", 256},
};
std::map<uint32_t, Bytes> spirv; // (by resource id)
bool ready;
PFN_vkGetInstanceProcAddr host_gipa;
PFN_vkGetDeviceProcAddr host_gdpa;
PFN_vkQueueSubmit host_submit;

void say(char *err, size_t n, const char *s) { if (err && n) snprintf(err, n, "%s", s); }

// ---- the PE file's resources: type RCDATA (10), by number. Every offset is checked: the file is the player's, unknown
struct Pe {
	const uint8_t *p; size_t n;
	uint32_t rva = 0, size = 0, raw = 0, avail = 0; // the resource section
	uint32_t u16(size_t o) const { if (o + 2 > n || o + 2 < o) throw std::runtime_error("the DLL is cut short"); return p[o] | p[o + 1] << 8; }
	uint32_t u32(size_t o) const { if (o + 4 > n || o + 4 < o) throw std::runtime_error("the DLL is cut short"); return p[o] | p[o + 1] << 8 | p[o + 2] << 16 | (uint32_t)p[o + 3] << 24; }
	size_t file(uint32_t r) const { // (an RVA inside the resource section)
		if (r < rva || r - rva >= avail) throw std::runtime_error("a resource outside its section");
		return (size_t)raw + (r - rva);
	}
	Pe(const uint8_t *d, size_t len) : p(d), n(len) {
		if (u16(0) != 0x5a4d) throw std::runtime_error("not a DLL");
		const size_t pe = u32(0x3c);
		if (u32(pe) != 0x4550) throw std::runtime_error("not a DLL");
		const uint32_t ns = u16(pe + 6), osz = u16(pe + 20);
		const size_t opt = pe + 24, dir = opt + (u16(opt) == 0x20b ? 112 : 96) + 8 * 2;
		if (dir + 8 > opt + osz) throw std::runtime_error("the DLL has no resources");
		const uint32_t rr = u32(dir);
		if (!rr) throw std::runtime_error("the DLL has no resources");
		for (uint32_t i = 0; i < ns && i < 96; i++) {
			const size_t s = opt + osz + 40 * (size_t)i;
			const uint32_t vs = u32(s + 8), va = u32(s + 12), rs = u32(s + 16), rp = u32(s + 20);
			if (rr >= va && rr - va < std::max(vs, rs)) {
				if ((size_t)rp + rs > n) throw std::runtime_error("the DLL is cut short");
				rva = va; raw = rp; avail = rs; root = rr;
				return;
			}
		}
		throw std::runtime_error("the DLL has no resources");
	}
	uint32_t root = 0;
	// the entry `id` of a directory (its offset from the root): the entry's data word; id < 0: the first
	bool find(uint32_t off, int id, uint32_t *out) const {
		const size_t d = file(root + off);
		const uint32_t nn = u16(d + 12), ni = u16(d + 14);
		for (uint32_t i = 0; i < nn + ni; i++) {
			const uint32_t name = u32(d + 16 + 8 * (size_t)i), v = u32(d + 20 + 8 * (size_t)i);
			if (id < 0 || (!(name >> 31) && (int)name == id)) { *out = v; return true; }
		}
		return false;
	}
	Bytes rcdata(int id) const {
		uint32_t t = 0, r = 0, l = 0;
		if (!find(0, 10, &t) || !(t >> 31) || !find(t & 0x7fffffffu, id, &r)) return {};
		if (r >> 31) { if (!find(r & 0x7fffffffu, -1, &l) || (l >> 31)) return {}; } else l = r;
		const size_t e = file(root + l);
		const uint32_t at = u32(e), sz = u32(e + 4);
		const size_t f = file(at);
		if (sz > avail || f + sz > (size_t)raw + avail) throw std::runtime_error("a resource outside its section");
		return Bytes(p + f, p + f + sz);
	}
};

// ---- a DXBC file's checksum (bytes 4..19: MD5 over the rest, its last block laid out in Microsoft's own way): the translator
// trusts what it reads, so a damaged copy of the DLL is refused here
void md5_block(uint32_t st[4], const uint8_t *p) {
	static const uint8_t r[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
	static const std::vector<uint32_t> k = [] { std::vector<uint32_t> v; for (int i = 0; i < 64; i++) v.push_back((uint32_t)(int64_t)(std::fabs(std::sin((double)(i + 1))) * 4294967296.0)); return v; }();
	uint32_t m[16], a = st[0], b = st[1], c = st[2], d = st[3];
	std::memcpy(m, p, 64);
	for (int i = 0; i < 64; i++) {
		uint32_t f; int g;
		if (i < 16) { f = (b & c) | (~b & d); g = i; } else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
		else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; } else { f = c ^ (b | ~d); g = (7 * i) & 15; }
		const uint32_t t = a + f + k[i] + m[g], n = r[(i / 16) * 4 + (i & 3)];
		a = d; d = c; c = b; b += t << n | t >> (32 - n);
	}
	st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}
bool dxbc_whole(const Bytes &f) {
	uint32_t size, st[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
	if (f.size() < 32 || std::memcmp(f.data(), "DXBC", 4)) return false;
	std::memcpy(&size, f.data() + 24, 4);
	if (size < 32 || size > f.size()) return false;
	const uint8_t *p = f.data() + 20;
	const uint32_t n = size - 20, bits = n * 8, tail = bits >> 2 | 1, rest = n % 64;
	for (uint32_t i = 0; i + 64 <= n; i += 64) md5_block(st, p + i);
	uint8_t b[64] = {};
	const uint8_t *q = p + (n - rest);
	if (rest >= 56) {
		std::memcpy(b, q, rest); b[rest] = 0x80; md5_block(st, b);
		std::memset(b, 0, 64); std::memcpy(b, &bits, 4);
	} else { std::memcpy(b, &bits, 4); std::memcpy(b + 4, q, rest); b[4 + rest] = 0x80; }
	std::memcpy(b + 60, &tail, 4);
	md5_block(st, b);
	return !std::memcmp(st, f.data() + 4, 16);
}

// ---- DXBC -> SPIR-V (DXVK's), its bindings numbered 0, 1, 2 ... in their order (lsfg-vk's trans.cpp)
Bytes translate(const Bytes &dxbc) {
	dxvk::DxbcReader reader(reinterpret_cast<const char *>(dxbc.data()), dxbc.size());
	dxvk::DxbcModule module(reader);
	const dxvk::DxbcModuleInfo info{};
	auto code = module.compile(info, "CS");
	std::vector<uint32_t> at;
	for (auto ins : code) {
		if (ins.opCode() == spv::OpDecorate && ins.arg(2) == spv::DecorationBinding) at.push_back(ins.offset() + 3);
		if (ins.opCode() == spv::OpFunction) break;
	}
	for (size_t i = 0; i < at.size(); i++) code.data()[at[i]] = (uint32_t)i;
	Bytes b(code.size());
	std::memcpy(b.data(), code.data(), code.size());
	return b;
}

Bytes loader(const std::string &name) {
	if (name == "p_mipmaps") return Bytes((const uint8_t *)mipmaps_replacement_spv, (const uint8_t *)mipmaps_replacement_spv + sizeof mipmaps_replacement_spv);
	const auto i = ids.find(name);
	if (i == ids.end() || !spirv.count(i->second)) throw std::runtime_error("no shader " + name);
	return spirv[i->second];
}

VKAPI_ATTR VkResult VKAPI_CALL queue_submit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f) { return host_submit(q, n, si, f); }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL gdpa(VkDevice d, const char *name) {
	if (!std::strcmp(name, "vkQueueSubmit")) return reinterpret_cast<PFN_vkVoidFunction>(queue_submit);
	return host_gdpa(d, name);
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL gipa(VkInstance in, const char *name) {
	if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(gdpa);
	if (!std::strcmp(name, "vkQueueSubmit")) return reinterpret_cast<PFN_vkVoidFunction>(queue_submit);
	return host_gipa(in, name);
}
} // namespace

#define API extern "C" __attribute__((visibility("default")))

API int xlsfg_abi(void) { return XLSFG_ABI; }

API int xlsfg_load(const void *dll, size_t n, char *err, size_t nerr) {
	try {
		const Pe pe(static_cast<const uint8_t *>(dll), n);
		std::map<uint32_t, Bytes> out;
		for (const auto &e : ids) {
			if (out.count(e.second)) continue;
			const Bytes b = pe.rcdata((int)e.second);
			if (b.size() < 32 || std::memcmp(b.data(), "DXBC", 4)) {
				char s[160];
				snprintf(s, sizeof s, "no shader %u in the DLL: Lossless Scaling 3.1 or newer is needed (its Lossless.dll)", e.second);
				throw std::runtime_error(s);
			}
			if (!dxbc_whole(b)) throw std::runtime_error("the DLL is damaged (a shader's checksum is wrong): copy it again");
			out[e.second] = translate(b);
		}
		spirv = std::move(out);
		return 1;
	} catch (const dxvk::DxvkError &e) { say(err, nerr, ("a shader could not be translated: " + e.message()).c_str());
	} catch (const std::exception &e) { say(err, nerr, e.what());
	} catch (...) { say(err, nerr, "unknown error"); }
	return 0;
}

API int xlsfg_init(const XlsfgHost *h, char *err, size_t nerr) {
	try {
		if (ready) return 1;
		if (spirv.empty()) { say(err, nerr, "no shaders loaded"); return 0; }
		host_gipa = h->gipa;
		host_submit = h->submit;
		host_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(h->gipa(h->instance, "vkGetDeviceProcAddr"));
		if (!host_gdpa) { say(err, nerr, "no vkGetDeviceProcAddr"); return 0; }
		LSFG_3_1P::initializeExternal(gipa, h->instance, h->phys, h->device, h->family, h->queue, false, 1.0F / h->flow_scale, 1, loader);
		ready = true;
		return 1;
	} catch (const std::exception &e) { say(err, nerr, e.what());
	} catch (...) { say(err, nerr, "unknown error"); }
	return 0;
}

API int xlsfg_context(VkImage in0, VkImage in1, VkImage out, unsigned w, unsigned h, VkFormat fmt, char *err, size_t nerr) {
	try {
		return LSFG_3_1P::createContextFromImages(in0, in1, {out}, VkExtent2D{w, h}, fmt);
	} catch (const std::exception &e) { say(err, nerr, e.what());
	} catch (...) { say(err, nerr, "unknown error"); }
	return -1;
}

API int xlsfg_generate(int id, char *err, size_t nerr) {
	try {
		LSFG_3_1P::presentContext(id, -1, {});
		return 1;
	} catch (const LSFG::vulkan_error &e) { say(err, nerr, e.what()); return e.error() == VK_TIMEOUT ? -1 : 0;
	} catch (const std::exception &e) { say(err, nerr, e.what());
	} catch (...) { say(err, nerr, "unknown error"); }
	return 0;
}

API void xlsfg_drop(int id) {
	try { LSFG_3_1P::deleteContext(id); } catch (...) { }
}
