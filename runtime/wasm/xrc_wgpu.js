// xrc_wgpu.js - the browser build's WebGPU executor (on the page's own thread): runs the command batches the game's
// renderer (src/runtime/wg_d3d9.c, on a worker) writes into the shared memory. index.html makes the device (XrcGpu.init)
// before the game starts and hands Module.xrcGpuRun = XrcGpu.run. The command and format numbers are wg_d3d9.c's.
'use strict';
const XrcGpu = (() => {
  const RING = 40 * 1048576, SLACK = 1048576, UBO_VS = 32 + 512 + 4096, UBO_PS = 32 + 512 + 3584;
  const WF = [null, 'bgra8unorm', 'rgba8unorm', 'rgb10a2unorm', 'r16float', 'rg16float', 'rgba16float', 'r32float', 'rg32float', 'rgba32float',
    'bc1-rgba-unorm', 'bc2-rgba-unorm', 'bc3-rgba-unorm', 'bc5-rg-unorm', 'depth24plus-stencil8', 'depth24plus', 'depth16unorm', 'depth32float', 'depth32float-stencil8'];
  const VF = [null, 'float32', 'float32x2', 'float32x3', 'float32x4', 'unorm8x4', 'uint8x4', 'sint16x2', 'sint16x4', 'snorm16x2', 'snorm16x4',
    'unorm16x2', 'unorm16x4', 'float16x2', 'float16x4'];
  const ADDR = ['repeat', 'repeat', 'mirror-repeat', 'clamp-to-edge', 'clamp-to-edge', 'mirror-repeat'];
  const CMP = ['always', 'never', 'less', 'equal', 'less-equal', 'greater', 'not-equal', 'greater-equal', 'always'];
  const SOP = ['keep', 'keep', 'zero', 'replace', 'increment-clamp', 'decrement-clamp', 'invert', 'increment-wrap', 'decrement-wrap'];
  const TOPO = ['point-list', 'line-list', 'line-strip', 'triangle-list', 'triangle-strip'];
  const CULL = ['none', 'back', 'front'];
  const BOP = ['add', 'add', 'subtract', 'reverse-subtract', 'min', 'max'];
  const VDIM = [null, '2d', 'cube', '3d'];
  const bf = (b, alpha) => {
    switch (b) {
      case 1: return 'zero'; case 2: return 'one';
      case 3: return alpha ? 'src-alpha' : 'src'; case 4: return alpha ? 'one-minus-src-alpha' : 'one-minus-src';
      case 5: return 'src-alpha'; case 6: return 'one-minus-src-alpha'; case 7: return 'dst-alpha'; case 8: return 'one-minus-dst-alpha';
      case 9: return alpha ? 'dst-alpha' : 'dst'; case 10: return alpha ? 'one-minus-dst-alpha' : 'one-minus-dst';
      case 11: return alpha ? 'one' : 'src-alpha-saturated'; case 12: return 'src-alpha'; case 13: return 'one-minus-src-alpha';
      case 14: return 'constant'; case 15: return 'one-minus-constant';
    }
    return 'one';
  };
  let dev = null, ctx = null, canvas = null, canvasFmt = 'bgra8unorm', ring = null, g0layout = null, g0group = null;
  let presentPipe = null, presentSamp = null, presentBgl = null, noMenu = null, onFrame = null;
  const T = [], V = [], B = [], S = [], M = [], BGL = [], PL = [], BG = [], PLL = [];
  const log = (m) => console.log('xrc: webgpu: ' + m), seen = new Set();
  const err = (m) => { const k = m.slice(0, 160); if (seen.has(k) || seen.size > 200) return; seen.add(k); log(m); };
  const offs = new Uint32Array(2);

  async function init(canvasEl, onPresent) {
    if (!navigator.gpu) return null;
    const ad = await navigator.gpu.requestAdapter({ powerPreference: 'high-performance' });
    if (!ad) return null;
    const want = ['texture-compression-bc', 'float32-filterable', 'float32-blendable', 'depth32float-stencil8'];
    const feats = want.filter((f) => ad.features.has(f));
    if (!feats.includes('float32-filterable')) { log('no float32-filterable: the software renderer'); return null; }
    const L = ad.limits;
    dev = await ad.requestDevice({ requiredFeatures: feats, requiredLimits: {
      maxInterStageShaderVariables: Math.min(28, L.maxInterStageShaderVariables), maxColorAttachmentBytesPerSample: L.maxColorAttachmentBytesPerSample,
      maxBufferSize: Math.min(L.maxBufferSize, 512 * 1048576), maxStorageBufferBindingSize: Math.min(L.maxStorageBufferBindingSize, 128 * 1048576) } });
    dev.lost.then((i) => log('device lost: ' + i.message));
    dev.onuncapturederror = (e) => err('error: ' + e.error.message);
    canvas = canvasEl; onFrame = onPresent;
    ctx = canvas.getContext('webgpu');
    canvasFmt = navigator.gpu.getPreferredCanvasFormat();
    ctx.configure({ device: dev, format: canvasFmt, alphaMode: 'opaque' });
    ring = dev.createBuffer({ size: RING + SLACK, usage: GPUBufferUsage.VERTEX | GPUBufferUsage.INDEX | GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST | GPUBufferUsage.COPY_SRC });
    g0layout = dev.createBindGroupLayout({ entries: [
      { binding: 0, visibility: GPUShaderStage.VERTEX, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: UBO_VS } },
      { binding: 1, visibility: GPUShaderStage.FRAGMENT, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: UBO_PS } }] });
    g0group = dev.createBindGroup({ layout: g0layout, entries: [
      { binding: 0, resource: { buffer: ring, offset: 0, size: UBO_VS } }, { binding: 1, resource: { buffer: ring, offset: 0, size: UBO_PS } }] });
    const pm = dev.createShaderModule({ code: `
      @group(0) @binding(0) var bb: texture_2d<f32>; @group(0) @binding(1) var mt: texture_2d<f32>; @group(0) @binding(2) var sp: sampler;
      struct VO { @builtin(position) p: vec4f, @location(0) uv: vec2f }
      @vertex fn vs(@builtin(vertex_index) i: u32) -> VO { var o: VO; let x = f32((i << 1u) & 2u); let y = f32(i & 2u);
        o.p = vec4f(x * 2.0 - 1.0, 1.0 - y * 2.0, 0.0, 1.0); o.uv = vec2f(x, y); return o; }
      @fragment fn fs(i: VO) -> @location(0) vec4f { let c = textureSampleLevel(bb, sp, i.uv, 0.0); let m = textureSampleLevel(mt, sp, i.uv, 0.0);
        return vec4f(m.rgb + c.rgb * (1.0 - m.a), 1.0); }` });
    presentBgl = dev.createBindGroupLayout({ entries: [
      { binding: 0, visibility: GPUShaderStage.FRAGMENT, texture: {} }, { binding: 1, visibility: GPUShaderStage.FRAGMENT, texture: {} },
      { binding: 2, visibility: GPUShaderStage.FRAGMENT, sampler: {} }] });
    presentPipe = dev.createRenderPipeline({ layout: dev.createPipelineLayout({ bindGroupLayouts: [presentBgl] }),
      vertex: { module: pm, entryPoint: 'vs' }, fragment: { module: pm, entryPoint: 'fs', targets: [{ format: canvasFmt }] }, primitive: { topology: 'triangle-list' } });
    presentSamp = dev.createSampler({ magFilter: 'linear', minFilter: 'linear' });
    noMenu = dev.createTexture({ size: [1, 1], format: 'rgba8unorm', usage: GPUTextureUsage.TEXTURE_BINDING });
    log(`device ready: ${(ad.info && ad.info.vendor) || '?'} ${(ad.info && ad.info.architecture) || ''}, features ${feats.join(' ')}, canvas ${canvasFmt}`);
    return { bc: feats.includes('texture-compression-bc'), f32blend: feats.includes('float32-blendable'), d32s8: feats.includes('depth32float-stencil8') };
  }

  function makePipeline(w, o) {
    const k = (i) => w[o + i];
    const vsm = M[k(0)], psm = M[k(1)], bgl = k(2);
    let pl = PLL[bgl];
    if (!pl) pl = PLL[bgl] = dev.createPipelineLayout({ bindGroupLayouts: [g0layout, BGL[bgl]] });
    const nbind = k(5), nattr = k(22), buffers = [];
    for (let b = 0; b < nbind; b++) buffers.push({ arrayStride: k(6 + b), stepMode: k(14 + b) ? 'instance' : 'vertex', attributes: [] });
    for (let a = 0; a < nattr; a++) buffers[k(39 + a)].attributes.push({ shaderLocation: k(23 + a), format: VF[k(55 + a)], offset: k(71 + a) });
    const nrt = k(87), targets = [];
    for (let t = 0; t < nrt; t++) {
      const f = k(88 + t);
      if (!f) { targets.push(null); continue; }
      const tg = { format: WF[f], writeMask: k(92 + t) };
      const bw = k(96 + t);
      if (bw & 1) {
        let sb = (bw >> 1) & 31, db = (bw >> 6) & 31, bo = (bw >> 11) & 7, sa = (bw >> 14) & 31, da = (bw >> 19) & 31, ba = (bw >> 24) & 7;
        const c = { operation: BOP[bo] || 'add', srcFactor: bf(sb, 0), dstFactor: sb === 12 ? 'one-minus-src-alpha' : sb === 13 ? 'src-alpha' : bf(db, 0) };
        const al = { operation: BOP[ba] || 'add', srcFactor: bf(sa, 1), dstFactor: sa === 12 ? 'one-minus-src-alpha' : sa === 13 ? 'src-alpha' : bf(da, 1) };
        if (c.operation === 'min' || c.operation === 'max') c.srcFactor = c.dstFactor = 'one';
        if (al.operation === 'min' || al.operation === 'max') al.srcFactor = al.dstFactor = 'one';
        tg.blend = { color: c, alpha: al };
      }
      targets.push(tg);
    }
    const topo = k(3);
    const d = {
      layout: pl,
      vertex: { module: vsm, entryPoint: 'vs', buffers },
      fragment: { module: psm, entryPoint: 'fs', targets },
      primitive: { topology: TOPO[topo], cullMode: topo >= 3 ? CULL[k(4)] : 'none', frontFace: 'cw' },
    };
    if (k(110)) d.primitive.stripIndexFormat = k(110) === 4 ? 'uint32' : 'uint16';
    const dsf = k(100);
    if (dsf) {
      const st = k(103), sf = k(104), sbk = k(105);
      const face = (v) => ({ failOp: SOP[v & 15], depthFailOp: SOP[(v >> 4) & 15], passOp: SOP[(v >> 8) & 15], compare: CMP[(v >> 16) & 15] });
      d.depthStencil = { format: WF[dsf], depthWriteEnabled: !!k(101), depthCompare: CMP[k(102)] };
      if (st) { d.depthStencil.stencilFront = face(sf); d.depthStencil.stencilBack = face(sbk); d.depthStencil.stencilReadMask = k(106); d.depthStencil.stencilWriteMask = k(107); }
      if (topo >= 3) { d.depthStencil.depthBias = k(108) | 0; d.depthStencil.depthBiasSlopeScale = new Float32Array(new Uint32Array([k(109)]).buffer)[0]; }
    }
    return dev.createRenderPipeline(d);
  }

  // one batch: cmd words at cp (n of them), the data area at dp (dn bytes); ctl the shared words (wg_d3d9.c ctl), which: its busy word
  function run(cp, n, dp, dn, ctlp, which) {
    const mem = wasmMemory.buffer;
    const ctl = new Int32Array(mem, ctlp, 8);
    let present = false;
    const frees = [], readbacks = [];
    cnt.batch++;
    try {
      if (dn) dev.queue.writeBuffer(ring, 0, mem, dp, (dn + 3) & ~3);
      const W = new Uint32Array(mem, cp, n), Fl = new Float32Array(mem, cp, n), I = new Int32Array(mem, cp, n);
      const enc = dev.createCommandEncoder();
      let pass = null, pw = 0, ph = 0;
      let cPipe = -1, cBg = -1, cSc = '', cVp = '', cRef = -1, cBc = -1, cIb = null, cIbOff = -1;
      const cVb = [], cVbOff = [];
      for (let i = 0; i < n;) {
        const h = W[i], op = h & 255, len = h >>> 8, o = i + 1;
        if (!len) { log('bad command at ' + i); break; }
        i += len;
        switch (op) {
          case 1: { // C_TEX id dim fmt w h layers levels attach
            const f = W[o + 2], fmt = WF[f], depth = f >= 14, d3 = W[o + 1] === 3;
            let usage = GPUTextureUsage.TEXTURE_BINDING;
            if (!depth || f === 16 || f === 17) usage |= GPUTextureUsage.COPY_DST | GPUTextureUsage.COPY_SRC;
            if (W[o + 7] && !d3) usage |= GPUTextureUsage.RENDER_ATTACHMENT;
            T[W[o]] = dev.createTexture({ size: [W[o + 3], W[o + 4], W[o + 5]], dimension: d3 ? '3d' : '2d', format: fmt, mipLevelCount: W[o + 6], usage });
            T[W[o]].xf = f;
            break;
          }
          case 2: if (T[W[o]]) frees.push(T[W[o]]); T[W[o]] = null; break;
          case 3: { // C_VIEW id tex dim base count layer nlayers
            const t = T[W[o + 1]];
            if (t) V[W[o]] = t.createView({ dimension: VDIM[W[o + 2]], baseMipLevel: W[o + 3], mipLevelCount: W[o + 4], baseArrayLayer: W[o + 5], arrayLayerCount: W[o + 6] });
            break;
          }
          case 20: V[W[o]] = null; break;
          case 4: B[W[o]] = dev.createBuffer({ size: W[o + 1], usage: GPUBufferUsage.VERTEX | GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST }); break;
          case 5: if (B[W[o]]) frees.push(B[W[o]]); B[W[o]] = null; break;
          case 6: if (pass) { pass.end(); pass = null; } enc.copyBufferToBuffer(ring, W[o], B[W[o + 1]], W[o + 2], W[o + 3]); break;
          case 7: // C_COPY_B2T off bpr rows tex level x y z w h d
            if (pass) { pass.end(); pass = null; }
            if (T[W[o + 3]]) enc.copyBufferToTexture({ buffer: ring, offset: W[o], bytesPerRow: W[o + 1], rowsPerImage: W[o + 2] },
              { texture: T[W[o + 3]], mipLevel: W[o + 4], origin: { x: W[o + 5], y: W[o + 6], z: W[o + 7] } }, { width: W[o + 8], height: W[o + 9], depthOrArrayLayers: W[o + 10] });
            break;
          case 8: { // C_COPY_T2T
            if (pass) { pass.end(); pass = null; }
            const wh = W[o + 10];
            if (T[W[o]] && T[W[o + 5]]) enc.copyTextureToTexture({ texture: T[W[o]], mipLevel: W[o + 1], origin: { x: W[o + 3], y: W[o + 4], z: W[o + 2] } },
              { texture: T[W[o + 5]], mipLevel: W[o + 6], origin: { x: W[o + 8], y: W[o + 9], z: W[o + 7] } }, { width: wh & 0xffff, height: wh >>> 16, depthOrArrayLayers: 1 });
            break;
          }
          case 9: { // C_SAMPLER id u v w mag min mip minl|aniso<<8
            const mip = W[o + 6], ml = W[o + 7] & 255, an = W[o + 7] >> 8;
            const d = { addressModeU: ADDR[W[o + 1]] || 'repeat', addressModeV: ADDR[W[o + 2]] || 'repeat', addressModeW: ADDR[W[o + 3]] || 'repeat',
              magFilter: W[o + 4] ? 'linear' : 'nearest', minFilter: W[o + 5] ? 'linear' : 'nearest', mipmapFilter: mip === 2 ? 'linear' : 'nearest',
              lodMinClamp: ml, lodMaxClamp: mip === 0 ? ml : 32 };
            if (an > 1) { d.maxAnisotropy = an; d.magFilter = d.minFilter = d.mipmapFilter = 'linear'; }
            S[W[o]] = dev.createSampler(d);
            break;
          }
          case 10: { // C_MODULE id off len
            const id = W[o], code = new TextDecoder().decode(new Uint8Array(mem, dp + W[o + 1], W[o + 2]).slice());
            const m = M[id] = dev.createShaderModule({ code });
            m.getCompilationInfo().then((ci) => { const e = ci.messages.filter((x) => x.type === 'error'); if (e.length) err(`module ${id}: ${e.map((x) => x.lineNum + ': ' + x.message).join(' | ')}\n${code.split('\n').slice(0, 400).join('\n')}`); });
            break;
          }
          case 11: { // C_BGL id (slot kind)*
            const entries = [];
            for (let j = o + 1; j < o + len - 1; j += 2) {
              const s = W[j], vis = s < 16 ? GPUShaderStage.FRAGMENT : GPUShaderStage.VERTEX;
              entries.push({ binding: 2 * s, visibility: vis, texture: { sampleType: 'float', viewDimension: VDIM[W[j + 1] - 1] } });
              entries.push({ binding: 2 * s + 1, visibility: vis, sampler: { type: 'filtering' } });
            }
            BGL[W[o]] = dev.createBindGroupLayout({ entries });
            break;
          }
          case 12: PL[W[o]] = makePipeline(W, o + 1); break;
          case 13: { // C_BINDGROUP id bgl (slot view samp)*
            const entries = [];
            for (let j = o + 2; j < o + len - 1; j += 3) { entries.push({ binding: 2 * W[j], resource: V[W[j + 1]] }); entries.push({ binding: 2 * W[j] + 1, resource: S[W[j + 2]] }); }
            BG[W[o]] = dev.createBindGroup({ layout: BGL[W[o + 1]], entries });
            cBg = -1;
            break;
          }
          case 14: BG[W[o]] = null; cBg = -1; break;
          case 15: { // C_PASS
            if (pass) pass.end();
            const ncv = W[o], ca = [];
            for (let k = 0; k < ncv; k++) {
              const b = o + 1 + 6 * k, v = W[b];
              if (!v || !V[v]) { ca.push(null); continue; }
              ca.push({ view: V[v], loadOp: W[b + 1] ? 'clear' : 'load', storeOp: 'store', clearValue: { r: Fl[b + 2], g: Fl[b + 3], b: Fl[b + 4], a: Fl[b + 5] } });
            }
            const d = { colorAttachments: ca };
            const dv = W[o + 25];
            if (dv && V[dv]) {
              d.depthStencilAttachment = { view: V[dv], depthLoadOp: W[o + 26] ? 'clear' : 'load', depthClearValue: Fl[o + 27], depthStoreOp: 'store' };
              if (W[o + 30]) { d.depthStencilAttachment.stencilLoadOp = W[o + 28] ? 'clear' : 'load'; d.depthStencilAttachment.stencilClearValue = W[o + 29]; d.depthStencilAttachment.stencilStoreOp = 'store'; }
            }
            pw = W[o + 31]; ph = W[o + 32];
            pass = enc.beginRenderPass(d); cnt.pass++; if (!ca.length && !d.depthStencilAttachment) cnt.empty++;
            cPipe = -1; cBg = -1; cSc = ''; cVp = ''; cRef = -1; cBc = -1; cIb = null; cIbOff = -1; cVb.length = 0; cVbOff.length = 0;
            break;
          }
          case 16: if (pass) { pass.end(); pass = null; } break;
          case 17: { // C_DRAW
            cnt.draw++;
            if (!pass) { cnt.nopass++; break; }
            const pi = W[o];
            if (pi !== cPipe) { const p = PL[pi]; if (!p) break; pass.setPipeline(p); cPipe = pi; }
            offs[0] = W[o + 2]; offs[1] = W[o + 3];
            pass.setBindGroup(0, g0group, offs, 0, 2);
            if (W[o + 1] !== cBg) { pass.setBindGroup(1, BG[W[o + 1]]); cBg = W[o + 1]; }
            const sc = W[o + 4] + ',' + W[o + 5] + ',' + W[o + 6] + ',' + W[o + 7];
            if (sc !== cSc) { pass.setScissorRect(W[o + 4], W[o + 5], W[o + 6], W[o + 7]); cSc = sc; }
            const vp = W[o + 10] + ',' + W[o + 11];
            if (vp !== cVp) { pass.setViewport(0, 0, pw, ph, Fl[o + 10], Fl[o + 11]); cVp = vp; }
            if (W[o + 8] !== cRef) { pass.setStencilReference(W[o + 8]); cRef = W[o + 8]; }
            if (W[o + 9] !== cBc) { const c = W[o + 9]; pass.setBlendConstant({ r: ((c >> 16) & 255) / 255, g: ((c >> 8) & 255) / 255, b: (c & 255) / 255, a: (c >>> 24) / 255 }); cBc = c; }
            const nvb = W[o + 12];
            let j = o + 13;
            for (let k = 0; k < nvb; k++, j += 3) {
              const s = W[j], buf = W[j + 1] ? B[W[j + 1]] : ring, off = W[j + 2];
              if (cVb[s] !== buf || cVbOff[s] !== off) { pass.setVertexBuffer(s, buf, off); cVb[s] = buf; cVbOff[s] = off; }
            }
            const ib = W[j], count = W[j + 3], inst = W[j + 4], first = W[j + 5], base = I[j + 6];
            if (ib !== 0xffffffff) {
              const buf = ib ? B[ib] : ring, off = W[j + 1];
              if (buf !== cIb || off !== cIbOff) { pass.setIndexBuffer(buf, W[j + 2] === 4 ? 'uint32' : 'uint16', off); cIb = buf; cIbOff = off; }
              pass.drawIndexed(count, inst, first, base, 0);
            } else pass.draw(count, inst, first, 0);
            break;
          }
          case 18: { // C_PRESENT view w h menu
            if (pass) { pass.end(); pass = null; }
            const w = W[o + 1], h2 = W[o + 2];
            if (canvas.width !== w || canvas.height !== h2) { canvas.width = w; canvas.height = h2; }
            let v = V[W[o]];
            if (dbg.show && T[dbg.show]) v = T[dbg.show].createView({ dimension: '2d', baseMipLevel: 0, mipLevelCount: 1, baseArrayLayer: 0, arrayLayerCount: 1 });
            dbg.lastPresent = W[o];
            if (!v) break;
            const mt = W[o + 3] && T[W[o + 3]] ? T[W[o + 3]] : noMenu;
            const bg = dev.createBindGroup({ layout: presentBgl, entries: [{ binding: 0, resource: v }, { binding: 1, resource: mt.createView() }, { binding: 2, resource: presentSamp }] });
            const p = enc.beginRenderPass({ colorAttachments: [{ view: ctx.getCurrentTexture().createView(), loadOp: 'clear', storeOp: 'store', clearValue: { r: 0, g: 0, b: 0, a: 1 } }] });
            p.setPipeline(presentPipe); p.setBindGroup(0, bg); p.draw(3); p.end();
            present = true;
            break;
          }
          case 19: { // C_READBACK tex level layer w h bpr ptrlo ptrhi
            if (pass) { pass.end(); pass = null; }
            const w = W[o + 3], h2 = W[o + 4], bpr = W[o + 5], ptr = W[o + 6] + W[o + 7] * 4294967296;
            const buf = dev.createBuffer({ size: bpr * h2, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST });
            enc.copyTextureToBuffer({ texture: T[W[o]], mipLevel: W[o + 1], origin: { x: 0, y: 0, z: W[o + 2] } }, { buffer: buf, bytesPerRow: bpr, rowsPerImage: h2 }, { width: w, height: h2, depthOrArrayLayers: 1 });
            readbacks.push({ buf, ptr, size: bpr * h2 });
            break;
          }
          default: log('unknown command ' + op); i = n;
        }
      }
      if (pass) pass.end();
      dev.queue.submit([enc.finish()]);
    } catch (e) { err('batch failed: ' + e + '\n' + e.stack); }
    for (const f of frees) f.destroy();
    for (const r of readbacks) r.buf.mapAsync(GPUMapMode.READ).then(() => {
      new Uint8Array(wasmMemory.buffer, r.ptr, r.size).set(new Uint8Array(r.buf.getMappedRange()));
      r.buf.unmap(); r.buf.destroy();
      Atomics.store(new Int32Array(wasmMemory.buffer, ctlp, 8), 3, 1);
    }, (e) => { log('read-back failed: ' + e); Atomics.store(new Int32Array(wasmMemory.buffer, ctlp, 8), 3, 1); });
    Atomics.store(ctl, which, 0);
    if (present) {
      dev.queue.onSubmittedWorkDone().then(() => Atomics.sub(new Int32Array(wasmMemory.buffer, ctlp, 8), 2, 1));
      if (onFrame) onFrame();
    }
  }
  // (debugging, from the page's console: XrcGpu.dbg.show = texture id shows it instead of the back buffer; XrcGpu.list(); await XrcGpu.peek(id))
  const dbg = {}, cnt = { draw: 0, nopass: 0, pass: 0, empty: 0, batch: 0 };
  const list = () => T.map((t, i) => t && `${i}:${t.width}x${t.height}x${t.depthOrArrayLayers} ${t.format} m${t.mipLevelCount}`).filter(Boolean);
  async function peek(id, level = 0) {
    const t = T[id];
    if (!t || t.format.startsWith('depth') || t.format.startsWith('bc')) return 'no';
    const w = Math.max(1, t.width >> level), h = Math.max(1, t.height >> level), bpp = { 'rgba16float': 8, 'rg32float': 8, 'rgba32float': 16, 'r16float': 2 }[t.format] || 4;
    const bpr = Math.ceil(w * bpp / 256) * 256, buf = dev.createBuffer({ size: bpr * h, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST });
    const enc = dev.createCommandEncoder();
    enc.copyTextureToBuffer({ texture: t, mipLevel: level }, { buffer: buf, bytesPerRow: bpr }, [w, h, 1]);
    dev.queue.submit([enc.finish()]);
    await buf.mapAsync(GPUMapMode.READ);
    const a = new Uint8Array(buf.getMappedRange());
    let nz = 0, sum = [0, 0, 0, 0];
    for (let y = 0; y < h; y += 4) for (let x = 0; x < w * bpp; x += bpp * 4) { const o = y * bpr + x; if (a[o] || a[o + 1] || a[o + 2]) nz++; for (let c = 0; c < 4; c++) sum[c] += a[o + c]; }
    buf.unmap(); buf.destroy();
    return `${t.width}x${t.height} ${t.format}: nonzero ${nz}, sums ${sum.join(',')}`;
  }
  return { init, run, dbg, list, peek, cnt };
})();
