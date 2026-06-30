// Generates the PWA icons from the hand-drawn DMG sketch (source-sketch.png).
// Pure Node — no PIL/sips/canvas on this box. It decodes the PNG, knocks the white
// paper out with an edge flood-fill (interior light areas survive because the drawn
// outline blocks the fill), crops to the device, and resamples into each icon size
// with premultiplied-alpha area averaging (clean edges, no white halo).
//
//   node web/icons/gen_icons.mjs
import { inflateSync, deflateSync } from 'node:zlib';
import { readFileSync, writeFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';

const OUT = dirname(fileURLToPath(import.meta.url));
const SRC = join(OUT, 'source-sketch.png');
const BG = [0x14, 0x11, 0x0f];          // app theme backdrop for the opaque icons
const WHITE_MIN = 224, SAT_MAX = 26;    // "paper" = bright + near-grey (tuned to the sketch)

// --- PNG decode (8-bit, colourtype 2/6, non-interlaced) -----------------------
function decodePNG(buf) {
  let p = 8, W = 0, H = 0, ctype = 0, idat = [];
  while (p < buf.length) {
    const len = buf.readUInt32BE(p), type = buf.toString('ascii', p + 4, p + 8), d = p + 8;
    if (type === 'IHDR') { W = buf.readUInt32BE(d); H = buf.readUInt32BE(d + 4); ctype = buf[d + 9]; }
    else if (type === 'IDAT') idat.push(buf.subarray(d, d + len));
    else if (type === 'IEND') break;
    p = d + len + 4;
  }
  const ch = ctype === 6 ? 4 : 3;       // RGBA or RGB
  const raw = inflateSync(Buffer.concat(idat));
  const stride = W * ch, out = new Uint8Array(W * H * 4);
  const prev = new Uint8Array(stride);
  let rp = 0;
  const paeth = (a, b, c) => { const p_ = a + b - c, pa = Math.abs(p_ - a), pb = Math.abs(p_ - b), pc = Math.abs(p_ - c); return pa <= pb && pa <= pc ? a : pb <= pc ? b : c; };
  for (let y = 0; y < H; y++) {
    const filt = raw[rp++]; const cur = new Uint8Array(stride);
    for (let i = 0; i < stride; i++) {
      const x = raw[rp++], a = i >= ch ? cur[i - ch] : 0, b = prev[i], c = i >= ch ? prev[i - ch] : 0;
      cur[i] = (filt === 1 ? x + a : filt === 2 ? x + b : filt === 3 ? x + ((a + b) >> 1) : filt === 4 ? x + paeth(a, b, c) : x) & 255;
    }
    for (let xx = 0; xx < W; xx++) {
      const o = (y * W + xx) * 4, s = xx * ch;
      out[o] = cur[s]; out[o + 1] = cur[s + 1]; out[o + 2] = cur[s + 2]; out[o + 3] = ch === 4 ? cur[s + 3] : 255;
    }
    prev.set(cur);
  }
  return { W, H, px: out };
}

// --- knock out the white paper, return the device bounding box -----------------
function removeWhite({ W, H, px }) {
  const isWhite = (i) => {
    const r = px[i * 4], g = px[i * 4 + 1], b = px[i * 4 + 2];
    const mn = Math.min(r, g, b), mx = Math.max(r, g, b);
    return mn >= WHITE_MIN && mx - mn <= SAT_MAX;
  };
  const bg = new Uint8Array(W * H), stack = [];
  const seed = (i) => { if (!bg[i] && isWhite(i)) { bg[i] = 1; stack.push(i); } };
  for (let x = 0; x < W; x++) { seed(x); seed((H - 1) * W + x); }
  for (let y = 0; y < H; y++) { seed(y * W); seed(y * W + W - 1); }
  while (stack.length) {
    const i = stack.pop(), x = i % W, y = (i / W) | 0;
    if (x > 0) seed(i - 1); if (x < W - 1) seed(i + 1);
    if (y > 0) seed(i - W); if (y < H - 1) seed(i + W);
  }
  let minX = W, minY = H, maxX = 0, maxY = 0;
  for (let i = 0; i < W * H; i++) {
    if (bg[i]) { px[i * 4 + 3] = 0; continue; }
    const x = i % W, y = (i / W) | 0;
    if (x < minX) minX = x; if (x > maxX) maxX = x; if (y < minY) minY = y; if (y > maxY) maxY = y;
  }
  return { minX, minY, cw: maxX - minX + 1, ch: maxY - minY + 1 };
}

// --- compose one icon: device scaled into a T×T canvas (premultiplied averaging) -
function makeIcon(src, box, T, fit, opaque) {
  const { W, px } = src, dst = new Uint8Array(T * T * 4);
  if (opaque) for (let i = 0; i < T * T; i++) { dst[i * 4] = BG[0]; dst[i * 4 + 1] = BG[1]; dst[i * 4 + 2] = BG[2]; dst[i * 4 + 3] = 255; }
  const inner = T * fit;
  const scale = Math.min(inner / box.cw, inner / box.ch);
  const dw = Math.round(box.cw * scale), dh = Math.round(box.ch * scale);
  const ox = Math.round((T - dw) / 2), oy = Math.round((T - dh) / 2);
  for (let y = 0; y < dh; y++) {
    const sy0 = box.minY + (y / dh) * box.ch, sy1 = box.minY + ((y + 1) / dh) * box.ch;
    for (let x = 0; x < dw; x++) {
      const sx0 = box.minX + (x / dw) * box.cw, sx1 = box.minX + ((x + 1) / dw) * box.cw;
      let r = 0, g = 0, b = 0, a = 0, n = 0;
      for (let yy = Math.floor(sy0); yy < Math.ceil(sy1); yy++)
        for (let xx = Math.floor(sx0); xx < Math.ceil(sx1); xx++) {
          const s = (yy * W + xx) * 4, sa = px[s + 3] / 255;
          r += px[s] * sa; g += px[s + 1] * sa; b += px[s + 2] * sa; a += sa; n++;
        }
      if (!n) continue;
      const sa = a / n;                       // average source alpha (0..1)
      if (sa <= 0) continue;
      const sr = r / a, sg = g / a, sb = b / a; // un-premultiply -> straight colour
      const di = ((oy + y) * T + (ox + x)) * 4, da = dst[di + 3] / 255;
      const outA = sa + da * (1 - sa);
      dst[di]     = (sr * sa + dst[di]     * da * (1 - sa)) / outA;
      dst[di + 1] = (sg * sa + dst[di + 1] * da * (1 - sa)) / outA;
      dst[di + 2] = (sb * sa + dst[di + 2] * da * (1 - sa)) / outA;
      dst[di + 3] = Math.round(outA * 255);
    }
  }
  return { W: T, H: T, px: dst };
}

// --- PNG encode (8-bit RGBA) ---------------------------------------------------
const CRC = (() => { const t = new Uint32Array(256); for (let n = 0; n < 256; n++) { let c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320 ^ (c >>> 1) : c >>> 1; t[n] = c >>> 0; } return t; })();
const crc32 = (b) => { let c = 0xFFFFFFFF; for (let i = 0; i < b.length; i++) c = CRC[(c ^ b[i]) & 255] ^ (c >>> 8); return (c ^ 0xFFFFFFFF) >>> 0; };
function chunk(type, data) { const t = Buffer.from(type, 'ascii'); const L = Buffer.alloc(4); L.writeUInt32BE(data.length, 0); const C = Buffer.alloc(4); C.writeUInt32BE(crc32(Buffer.concat([t, data])), 0); return Buffer.concat([L, t, data, C]); }
function encodePNG({ W, H, px }) {
  const ihdr = Buffer.alloc(13); ihdr.writeUInt32BE(W, 0); ihdr.writeUInt32BE(H, 4); ihdr[8] = 8; ihdr[9] = 6; // RGBA
  const stride = W * 4, raw = Buffer.alloc(H * (stride + 1));
  for (let y = 0; y < H; y++) { raw[y * (stride + 1)] = 0; raw.set(px.subarray(y * stride, y * stride + stride), y * (stride + 1) + 1); }
  return Buffer.concat([Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]), chunk('IHDR', ihdr), chunk('IDAT', deflateSync(raw, { level: 9 })), chunk('IEND', Buffer.alloc(0))]);
}

// --- run -----------------------------------------------------------------------
const src = decodePNG(readFileSync(SRC));
const box = removeWhite(src);
console.log('device bbox', box, 'aspect', (box.cw / box.ch).toFixed(3));
const targets = [
  ['icon-192.png', 192, 0.95, false],            // "any" — transparent
  ['icon-512.png', 512, 0.95, false],
  ['icon-maskable-512.png', 512, 0.66, false],   // device padded into the maskable safe zone, transparent
  ['apple-touch-icon-180.png', 180, 0.86, false],// transparent (iOS flattens onto black ≈ theme)
];
for (const [name, T, fit, opaque] of targets) {
  writeFileSync(join(OUT, name), encodePNG(makeIcon(src, box, T, fit, opaque)));
  console.log('wrote', name, T + 'x' + T, opaque ? 'opaque' : 'transparent');
}
