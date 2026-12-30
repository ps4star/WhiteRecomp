// xrc_wasm.js - the browser build's JavaScript side called from C (--js-library; tools/xrc_build.sh wasm): HTTP reads of
// the game's folder (synchronous: only ever from a worker -- the game's threads), the server's list of it.
addToLibrary({
  // the per-thread cache of what was read: 256 KB blocks, the latest 96 (24 MB) of each worker -- the game reads its
  // archives in small pieces too
  $XRCFS: { blocks: new Map(), BS: 262144, MAX: 96 },
  // the text at url (relative to the page) as a new C string (free it), else 0
  xrc_wasm_get_text__sig: 'pp',
  xrc_wasm_get_text: (url) => {
    var x = new XMLHttpRequest();
    x.open('GET', new URL(UTF8ToString(url), globalThis.location.href).href, false);
    x.send();
    if (x.status != 200) { err(`xrc: wasm: ${UTF8ToString(url)}: HTTP ${x.status}`); return 0; }
    return stringToNewUTF8(x.responseText);
  },
  xrc_wasm_get_text__deps: ['$stringToNewUTF8', '$UTF8ToString'],
  // len bytes at off of the file at url into buf: the count read, -1 an error
  xrc_wasm_read__sig: 'ippdd',
  xrc_wasm_read__deps: ['$XRCFS', '$UTF8ToString'],
  xrc_wasm_read: (url, buf, len, off) => {
    var u = new URL(encodeURI(UTF8ToString(url)), globalThis.location.href).href;
    var fetchRange = (a, n) => {
      for (var tries = 0; tries < 4; tries++) {
        try {
          var x = new XMLHttpRequest();
          x.open('GET', u, false);
          x.responseType = 'arraybuffer';
          x.setRequestHeader('Range', `bytes=${a}-${a + n - 1}`);
          x.send();
          if (x.status == 206) return new Uint8Array(x.response);
          if (x.status == 200) return new Uint8Array(x.response).subarray(a, a + n);
          err(`xrc: wasm: ${u} ${a}+${n}: HTTP ${x.status}`);
          if (x.status == 404 || x.status == 416) return null;
        } catch (e) { err(`xrc: wasm: ${u}: ${e}`); }
      }
      return null;
    };
    if (len >= 1048576) { // (a big read: as it is, not through the cache)
      var d = fetchRange(off, len);
      if (!d) return -1;
      HEAPU8.set(d, buf);
      return d.length;
    }
    var BS = XRCFS.BS, done = 0;
    while (done < len) {
      var p = off + done, bi = Math.floor(p / BS), key = u + '#' + bi;
      var b = XRCFS.blocks.get(key);
      if (b) { XRCFS.blocks.delete(key); XRCFS.blocks.set(key, b); } // (latest last)
      else {
        b = fetchRange(bi * BS, BS);
        if (!b) return done ? done : -1;
        XRCFS.blocks.set(key, b);
        if (XRCFS.blocks.size > XRCFS.MAX) XRCFS.blocks.delete(XRCFS.blocks.keys().next().value);
      }
      var o = p - bi * BS, n = Math.min(len - done, b.length - o);
      if (n <= 0) break; // (the file's end)
      HEAPU8.set(b.subarray(o, o + n), buf + done);
      done += n;
    }
    return done;
  },
});
