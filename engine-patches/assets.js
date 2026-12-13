/*
 * Demand-based asset access for the browser port.
 *
 * The APK's assets/ tree is published by the dev server at /assets/... (work/serve.py). The guest's file APIs
 * land here only when a path is *missing* from the in-memory filesystem, so nothing is preloaded: a file is
 * fetched the first time the engine touches it and never again in that worker.
 *
 * Requests are synchronous because the guest file API is synchronous. Synchronous XHR is allowed in a Web
 * Worker (the engine runs on a pthread worker) and is NOT allowed on the page thread - there we return an
 * error code and log loudly instead of pretending the file was empty, which would be indistinguishable from a
 * zero-length asset and would hide the failure inside the engine.
 */
/*
 * Static hosting (GitHub Pages and similar): URLs are resolved relative to the build folder instead of the site
 * root, so the build also works under a sub-path such as /<repo>/. When there is no /__ls endpoint, directory
 * listings come from assets/__index.json ({"<dir>": ["file", ...]}), written by the deploy script.
 */
var ARAssetsLib = {
  /* Startup bundle (assets/__bundle.json, written by work/make_bundle.py): the ~370 small files of the trip to the
   * main menu packed into ~2 MB parts. In a worker thread a file listed there is served from its part (one request
   * per part instead of one per file); each file is served once, a part is dropped when all its files have been,
   * and at most 4 parts are kept. Any failure turns it off and the files are read one by one as before. */
  $arBundle__deps: ['$arSyncGet1'],
  $arBundle: function (url, type) {
    var B = arBundle.st;
    if (B === null || type !== 'arraybuffer') return null;
    if (!B) {
      if (typeof ENVIRONMENT_IS_PTHREAD !== 'undefined' && !ENVIRONMENT_IS_PTHREAD) return null;
      var here = (typeof scriptDirectory === 'string' && /^https?:/.test(scriptDirectory)) ? scriptDirectory :
                 ((typeof location !== 'undefined' && location.href) || '');
      var base = here.replace(/[?#].*$/, '').replace(/[^\/]*$/, '') + 'assets/';
      arBundle.st = null;
      try {
        var j = arSyncGet1(base + '__bundle.json');
        if (j.status !== 200) return null;
        j = JSON.parse(j.responseText);
        B = {base: base, dir: j.dir, files: j.files, parts: {}, left: {}, order: [], hits: 0, loads: 0};
        for (var f in j.files) { var q = j.files[f][0]; B.left[q] = (B.left[q] || 0) + 1; }
        arBundle.st = B;
      } catch (e) { return null; }
    }
    if (url.indexOf(B.base) !== 0) return null;
    var rel = url.slice(B.base.length).split('?')[0];
    if (rel.indexOf('__') === 0) return null;
    try { rel = decodeURIComponent(rel).toLowerCase(); } catch (e) { return null; }
    var ent = B.files[rel];
    if (!ent) return null;
    var p = ent[0], buf = B.parts[p];
    if (!buf) {
      var x = arSyncGet1(B.base + B.dir + '/' + p + '.bin', 'arraybuffer');
      if (x.status !== 200 || !x.response) {
        console.warn('[bundle] part ' + p + ': HTTP ' + x.status + ', reading the files one by one instead');
        arBundle.st = null; return null;
      }
      buf = B.parts[p] = x.response; B.loads++; B.order.push(p);
      if (B.order.length > 4) delete B.parts[B.order.shift()];
    }
    if (ent[1] + ent[2] > buf.byteLength) return null;
    var out = buf.slice(ent[1], ent[1] + ent[2]);
    delete B.files[rel];
    if (--B.left[p] === 0) { delete B.parts[p]; var i = B.order.indexOf(p); if (i >= 0) B.order.splice(i, 1); }
    B.hits++;
    return {status: 200, response: out};
  },
  $arSyncGet__deps: ['$arSyncGet1', '$arBundle'],
  $arSyncGet: function (url, type) {   /* times every file read; ?timing=1 on the page shows the totals */
    var t0 = performance.now(), x = arBundle(url, type) || arSyncGet1(url, type), ms = performance.now() - t0;
    var s = arSyncGet.stats || (arSyncGet.stats = {n: 0, ms: 0, max: 0, bytes: 0});
    s.n++; s.ms += ms; if (ms > s.max) s.max = ms;
    try { s.bytes += x.response ? (x.response.byteLength || 0) : 0; } catch (e) {}
    if (s.n % 100 === 0) err('[timing] file reads on this thread: ' + s.n + ', waited ' + (s.ms / 1000).toFixed(1) +
      ' s (' + (s.ms / s.n).toFixed(1) + ' ms each, slowest ' + Math.round(s.max) + ' ms), ' + (s.bytes / 1048576).toFixed(0) + ' MB' +
      (arBundle.st ? ', ' + arBundle.st.hits + ' from the startup bundle (' + arBundle.st.loads + ' parts)' : ''));
    return x;
  },
  $arSyncGet1: function (url, type) {
  var x, wait = 1000, sab = null;
  for (var i = 0; i < 6; i++) {
    x = new XMLHttpRequest();
    x.open('GET', url, false);
    if (type) x.responseType = type;
    try { x.send(null); } catch (e) { x = {status: 0, error: e}; }
    if (x.status === 200 || x.status === 404 || (x.status && x.status !== 429 && x.status < 500)) return x;
    if (i === 5) break;
    console.warn('[asset] busy (' + (x.status || 'network') + '), retrying in ' + (wait / 1000) + ' s: ' + url);
    try { if (!sab) sab = new Int32Array(new SharedArrayBuffer(4)); Atomics.wait(sab, 0, 0, wait); }
    catch (e) { var t = Date.now() + wait; while (Date.now() < t) {} }
    wait = Math.min(wait * 2, 8000);
  }
  if (x.error) throw x.error;
  return x;
},
  $AR_ASSETS__deps: ['$arSyncGet'],
  $AR_ASSETS: {
    base: null, index: undefined,
    url: function (rel) {
      if (AR_ASSETS.base === null) {
        /* scriptDirectory = folder of index.js (also inside pthread workers); location as a fallback */
        var here = (typeof scriptDirectory === 'string' && /^https?:/.test(scriptDirectory)) ? scriptDirectory :
                   ((typeof location !== 'undefined' && location.href) || '');
        AR_ASSETS.base = here.replace(/[?#].*$/, '').replace(/[^\/]*$/, '');
      }
      return AR_ASSETS.base + rel;
    },
    staticIndex: function () {
      if (AR_ASSETS.index !== undefined) return AR_ASSETS.index;
      AR_ASSETS.index = null;
      try {
        var x = arSyncGet(AR_ASSETS.url('assets/__index.json'));
        if (x.status === 200) AR_ASSETS.index = JSON.parse(x.responseText);
        else if (x.status !== 404) AR_ASSETS.index = undefined;   /* busy host / network: ask again next time */
      } catch (e) { AR_ASSETS.index = undefined; }
      return AR_ASSETS.index;
    },
    lower: null,
    /* asset path -> real path from the static index (exact first, then case-insensitive), or null */
    resolve: function (asset) {
      var idx = AR_ASSETS.staticIndex();
      if (!idx) return asset;
      var clean = asset.replace(/\/\.\//g, '/').replace(/^(\.\/)+/, '').replace(/\/{2,}/g, '/').replace(/^\/+/, '');
      var cut = clean.lastIndexOf('/'), dir = cut < 0 ? '' : clean.slice(0, cut), name = clean.slice(cut + 1);
      if (!name) return null;
      var files = idx[dir];
      if (files && files.indexOf(name) >= 0) return clean;
      if (!AR_ASSETS.lower) {
        var m = {};
        for (var d in idx) {
          var e = {real: d, files: {}};
          for (var i = 0; i < idx[d].length; i++) e.files[idx[d][i].toLowerCase()] = idx[d][i];
          m[d.toLowerCase()] = e;
        }
        AR_ASSETS.lower = m;
      }
      var hit = AR_ASSETS.lower[dir.toLowerCase()], f = hit && hit.files[name.toLowerCase()];
      if (!f) return null;
      return (hit.real ? hit.real + '/' : '') + f;
    }
  }
};
mergeInto(LibraryManager.library, ARAssetsLib);
mergeInto(LibraryManager.library, {
  ar_asset_getall__deps: ['$AR_ASSETS', '$arSyncGet'],
  ar_asset_chunk__deps: ['$AR_ASSETS', '$arSyncGet'],
  ar_asset_list__deps: ['$AR_ASSETS'],
  /* Whole asset in one GET: allocates the buffer here and reports its length through lenPtr, so C never has to
   * know the size in advance and no response header has to be read (HEAD's Content-Length is not available to a
   * synchronous worker XHR in this browser). Returns a guest pointer (free with free), or 0 for missing/error. */
  ar_asset_getall: function (assetPtr, lenPtr) {
    var asset = UTF8ToString(assetPtr);
    if (!ENVIRONMENT_IS_PTHREAD) { console.error('[asset] sync fetch on the page thread: ' + asset); return 0; }
    try {
      /* static host: only fetch names the index lists as files (a directory URL can come back as an HTML
       * listing with status 200 and would be stored as a file; unknown names would cost a 404 round trip) */
      var idx = AR_ASSETS.staticIndex();
      if (idx) {
        /* the engine asks mixed case (sprite_COMMON_*.tga), the APK stores lower case; Android's asset
         * manager and Windows file systems forgive that, case-sensitive static hosts do not */
        var real = AR_ASSETS.resolve(asset);
        if (!real) return 0;
        asset = real;
      }
      var x = arSyncGet(AR_ASSETS.url('assets/' + asset.split('/').map(encodeURIComponent).join('/')), 'arraybuffer');
      /* Three outcomes, kept distinct all the way into C: 0 = not in the APK, *len = -1 transport failure,
       * *len = -2 out of memory (both with a non-null sentinel). A failed download must never be reported as a
       * fact about the APK. */
      if (x.status === 404) return 0;
      if (x.status !== 200) {
        console.error('[asset] ' + asset + ': HTTP ' + x.status);
        setValue(lenPtr, -1, 'i32');
        return 1;
      }
      var src = new Uint8Array(x.response || new ArrayBuffer(0)), n = src.length;
      var ptr = _malloc(n || 1);
      if (!ptr) {
        console.error('[asset] out of memory for ' + asset + ' (' + n + ' bytes)');
        setValue(lenPtr, -2, 'i32');
        return 1;
      }
      if (n) HEAPU8.set(src, ptr);
      setValue(lenPtr, n, 'i32');
      return ptr;
    } catch (e) {
      console.error('[asset] GET ' + asset + ': ' + ((e && e.stack) || e));
      setValue(lenPtr, -1, 'i32');
      return 1;
    }
  },

  /* Piece `index` (256 KB) of an asset into `dst`: assets/__chunks/<asset>/<index>, a plain file on static hosts
   * (make_site.py) and sliced by the dev server. Returns the byte count, -1 on failure. */
  /* Startup blocks (assets/__blocks.json, written by work/make_bundle.py): the 16 KB blocks of the area-pack pieces
   * the game reads on the way to the menu, packed into ~2 MB parts. Fills the recorded blocks of one piece at dst
   * (each at its place in the piece), writes the piece length to lenPtr and returns the mask of the blocks filled
   * (bit k = bytes k*16K..), or 0 when the piece has none (or anything fails: the caller then fetches the piece). */
  ar_asset_blocks__deps: ['$AR_ASSETS', '$arSyncGet1'],
  ar_asset_blocks: function (assetPtr, index, dstPtr, cap, lenPtr) {
    if (!ENVIRONMENT_IS_PTHREAD) return 0;
    var S = _ar_asset_blocks.st;
    if (S === null) return 0;
    try {
      if (!S) {
        _ar_asset_blocks.st = null;
        var j = arSyncGet1(AR_ASSETS.url('assets/__blocks.json'));
        if (j.status !== 200) return 0;
        j = JSON.parse(j.responseText);
        S = _ar_asset_blocks.st = {dir: j.dir, b: j.b, files: j.files, parts: {}, order: [], hits: 0};
      }
      var f = S.files[UTF8ToString(assetPtr)], e = f && f[index];
      if (!e) return 0;
      var mask = e[0], plen = e[1], part = e[2], off = e[3], buf = S.parts[part];
      if (!buf) {
        var x = arSyncGet1(AR_ASSETS.url('assets/' + S.dir + '/' + part + '.bin'), 'arraybuffer');
        if (x.status !== 200 || !x.response) { console.warn('[blocks] part ' + part + ': HTTP ' + x.status); _ar_asset_blocks.st = null; return 0; }
        buf = S.parts[part] = new Uint8Array(x.response); S.order.push(part);
        if (S.order.length > 8) delete S.parts[S.order.shift()];
      }
      if (plen > cap) return 0;
      for (var k = 0; k < 16; k++) {
        if (!(mask & (1 << k))) continue;
        var n = Math.min(S.b, plen - k * S.b);
        if (n <= 0 || off + n > buf.length) return 0;
        HEAPU8.set(buf.subarray(off, off + n), dstPtr + k * S.b);
        off += n;
      }
      setValue(lenPtr, plen, 'i32');
      if (++S.hits % 500 === 0) err('[blocks] ' + S.hits + ' pieces served from the startup blocks');
      return mask;
    } catch (ex) { console.warn('[blocks] ' + ex); _ar_asset_blocks.st = null; return 0; }
  },
  ar_asset_chunk: function (assetPtr, index, dstPtr, cap) {
    var asset = UTF8ToString(assetPtr);
    if (!ENVIRONMENT_IS_PTHREAD) return -1;
    try {
      var x = arSyncGet(AR_ASSETS.url('assets/__chunks/' + asset.split('/').map(encodeURIComponent).join('/') + '/' + index), 'arraybuffer');
      if (x.status !== 200) { console.error('[asset] piece ' + asset + '/' + index + ': HTTP ' + x.status); return -1; }
      var src = new Uint8Array(x.response), n = Math.min(src.length, cap);
      HEAPU8.set(src.subarray(0, n), dstPtr);
      return n;
    } catch (e) {
      console.error('[asset] piece ' + asset + '/' + index + ': ' + e);
      return -1;
    }
  },

  /* File sizes of one assets directory, in the same order as ar_asset_list (f64s into `out`); returns the count.
   * Only offline-data/ has sizes on static hosts (assets/__sizes.json); the dev server answers any folder. */
  ar_asset_sizes: function (dirPtr, outPtr, maxn) {
    var dir = UTF8ToString(dirPtr);
    if (!ENVIRONMENT_IS_PTHREAD) return -3;
    try {
      var sizes, key = dir.replace(/^(\.\/)+/, '').replace(/\/{2,}/g, '/').replace(/^\/+|\/+$/g, '');
      if (AR_ASSETS.staticIndex()) {
        if (AR_ASSETS.sizes === undefined) {
          AR_ASSETS.sizes = null;
          var y = arSyncGet(AR_ASSETS.url('assets/__sizes.json'));
          if (y.status === 200) AR_ASSETS.sizes = JSON.parse(y.responseText);
          else if (y.status !== 404) AR_ASSETS.sizes = undefined;   /* busy host / network: ask again next time */
        }
        sizes = AR_ASSETS.sizes && AR_ASSETS.sizes[key];
      } else {
        var x = new XMLHttpRequest();
        x.open('GET', '/__ls?dir=' + encodeURIComponent(dir), false);
        x.send(null);
        if (x.status !== 200) return 0;
        sizes = JSON.parse(x.responseText).sizes;
      }
      if (!sizes) return 0;
      var n = Math.min(sizes.length, maxn);
      for (var i = 0; i < n; i++) HEAPF64[(outPtr >> 3) + i] = sizes[i];
      return n;
    } catch (e) {
      console.error('[asset] sizes ' + dir + ' failed: ' + e);
      return -1;
    }
  },

  /* NUL-separated names of one assets directory, written into `out`; returns the count. */
  ar_asset_list: function (dirPtr, outPtr, cap) {
    var dir = UTF8ToString(dirPtr);
    if (!ENVIRONMENT_IS_PTHREAD) return -3;
    try {
      var names, idx = AR_ASSETS.staticIndex();
      if (idx) {
        var key = dir.replace(/^(\.\/)+/, '').replace(/\/{2,}/g, '/').replace(/^\/+|\/+$/g, '');
        if (!Object.prototype.hasOwnProperty.call(idx, key)) {
          AR_ASSETS.resolve('x/__probe__');                 /* builds the lower-case map */
          var hit = AR_ASSETS.lower && AR_ASSETS.lower[key.toLowerCase()];
          if (!hit) return 0;
          key = hit.real;
        }
        names = idx[key];
      } else {
        var x = new XMLHttpRequest();
        x.open('GET', '/__ls?dir=' + encodeURIComponent(dir), false);
        x.send(null);
        if (x.status !== 200) return x.status === 404 ? 0 : -1;
        names = JSON.parse(x.responseText).files;
      }
      var o = 0, count = 0;
      for (var i = 0; i < names.length; i++) {
        var b = names[i] + '\0';
        if (o + b.length > cap) break;
        stringToUTF8(b, outPtr + o, b.length);
        o += b.length; count++;
      }
      return count;
    } catch (e) {
      console.error('[asset] list ' + dir + ' failed: ' + e);
      return -1;
    }
  }
});
