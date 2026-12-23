/* lily cam filter, ported line for line from src/filter.c (and the exposure LUT
 * from src/main.c) so the browser preview renders the same looks as the Vita.
 * Frames are 640x360 RGBA byte arrays. Float maths uses Math.fround to match C floats. */
(function (root) {
"use strict";
const f = Math.fround;
const FW = 640, FH = 360, BW = FW / 8, BH = FH / 8;

/* generated from the LOOKS table in src/filter.c */
const LOOKS = [
  {"name":"hikari","jp":"光","sat":1.08,"mix":[1.08,0.02,-0.04,0.0,1.02,-0.02,-0.02,0.04,0.9],"exp":1.0,"con":0.12,"sh":[0.06,0.07,0.09],"hi":[1.0,0.97,0.9],"mid":[0.02,0.0,-0.02],"thr":175,"bt":[1.0,0.88,0.72],"bs":0.85,"grain":3,"ca":1,"vt":0,"vs":0.12},
  {"name":"yuki","jp":"雪","sat":0.62,"mix":[0.92,0.04,0.04,0.02,0.96,0.02,0.0,0.04,1.04],"exp":0.94,"con":-0.1,"sh":[0.09,0.12,0.19],"hi":[0.9,0.94,0.99],"mid":[-0.03,0.0,0.04],"thr":185,"bt":[0.88,0.94,1.0],"bs":0.65,"grain":3,"ca":1,"vt":255,"vs":0.1},
  {"name":"yoru","jp":"夜","sat":0.9,"mix":[1.0,0.0,0.0,0.0,1.0,0.0,0.0,0.05,0.95],"exp":1.0,"con":0.3,"sh":[0.02,0.06,0.07],"hi":[1.0,0.93,0.8],"mid":[-0.02,0.02,0.0],"thr":160,"bt":[1.0,0.75,0.45],"bs":1.0,"grain":4,"ca":1,"vt":0,"vs":0.25},
  {"name":"hatsukoi","jp":"初恋","sat":0.85,"mix":[1.06,0.02,-0.02,0.0,1.0,0.0,0.0,0.0,0.95],"exp":1.05,"con":-0.2,"sh":[0.14,0.1,0.16],"hi":[1.0,0.95,0.95],"mid":[0.03,-0.01,0.01],"thr":160,"bt":[1.0,0.85,0.88],"bs":0.9,"grain":4,"ca":1,"vt":255,"vs":0.2},
  {"name":"kioku","jp":"記憶","sat":0.8,"mix":[1.05,0.05,0.0,0.0,1.0,0.0,0.0,0.0,0.85],"exp":1.05,"con":0.1,"sh":[0.13,0.1,0.08],"hi":[0.98,0.95,0.84],"mid":[0.02,0.01,-0.03],"thr":190,"bt":[1.0,0.9,0.75],"bs":0.6,"grain":9,"ca":1,"vt":0,"vs":0.25},
  {"name":"mizu","jp":"水","sat":1.2,"mix":[0.92,0.04,0.04,0.0,1.02,0.0,0.0,0.06,1.02],"exp":1.03,"con":0.15,"sh":[0.0,0.06,0.1],"hi":[0.95,1.0,1.0],"mid":[-0.03,0.02,0.03],"thr":185,"bt":[0.85,1.0,1.0],"bs":0.8,"grain":4,"ca":1,"vt":255,"vs":0.12},
  {"name":"umi","jp":"海","sat":1.2,"mix":[0.92,0.04,0.04,0.0,1.02,0.0,0.0,0.06,1.02],"exp":0.93,"con":0.18,"sh":[0.0,0.05,0.09],"hi":[0.88,0.95,0.97],"mid":[-0.03,0.02,0.03],"thr":200,"bt":[0.85,1.0,1.0],"bs":0.6,"grain":4,"ca":1,"vt":0,"vs":0.15},
  {"name":"ao","jp":"青","sat":1.2,"mix":[0.9,0.06,0.04,0.02,0.98,0.02,0.0,0.06,1.1],"exp":1.18,"con":0.36,"sh":[0.0,0.03,0.17],"hi":[0.94,0.98,1.0],"mid":[-0.15,-0.02,0.13],"thr":168,"bt":[0.76,0.89,1.0],"bs":0.95,"grain":5,"ca":2,"vt":255,"vs":0.15,"warm":1.0}
].map(L => { L.warm = L.warm || 0; for (const k of ["sat","exp","con","bs","vs","warm"]) L[k] = f(L[k]);
  for (const k of ["mix","sh","hi","mid","bt"]) L[k] = L[k].map(f); return L; });
const LOOK_COUNT = LOOKS.length;

const lut = [new Uint8Array(256), new Uint8Array(256), new Uint8Array(256)];
const mat = new Int32Array(9);
const base_noise = new Int8Array(256 * 256), noise = new Int8Array(256 * 256);
const vigbase = new Uint8Array(FW * FH), vig = new Uint8Array(FW * FH);
const bloom = new Uint8Array(BW * BH);
const x0t = new Uint8Array(FW), wxt = new Uint8Array(FW);
const bt256 = new Int32Array(3);
let g_ca = 0, g_vt = 0, g_thr = 0, g_warm = 0, nox = 0, noy = 0;
const tmat = [], tlut = [], twarm = [];
let rng = 2463534242;

function xs() {
  rng = (rng ^ (rng << 13)) >>> 0;
  rng = (rng ^ (rng >>> 17)) >>> 0;
  rng = (rng ^ (rng << 5)) >>> 0;
  return rng;
}
const clamp8 = v => v < 0 ? 0 : v > 255 ? 255 : v;
const lroundf = x => x < 0 ? -Math.round(-x) : Math.round(x);

/* warm lift: the warmer the pixel (r - b), the more g and b are pulled up to r.
 * Fully on from r - b = 64 (skin); blues untouched. Returns [g, b]. */
function warm_lift(wk, r, g, b) {
  const d = r - b;
  if (d <= 0) return [g, b];
  const t = d >= 64 ? wk : (d * wk) >> 6;
  return [g + (((r - g) * t) >> 8), b + (((r - b) * t) >> 8)];
}

function build_tables(i, m9, l) {
  const L = LOOKS[i], lw = [f(.299), f(.587), f(.114)], S = new Array(9);
  for (let r = 0; r < 3; r++)
    for (let c = 0; c < 3; c++) S[r * 3 + c] = f(f(f(1 - L.sat) * lw[c]) + (r === c ? L.sat : 0));
  for (let r = 0; r < 3; r++)
    for (let c = 0; c < 3; c++) {
      let m = 0;
      for (let k = 0; k < 3; k++) m = f(m + f(S[r * 3 + k] * L.mix[k * 3 + c]));
      m9[r * 3 + c] = lroundf(f(m * 256));
    }
  for (let c = 0; c < 3; c++)
    for (let v = 0; v < 256; v++) {
      let y = f(f(v / 255) * L.exp); if (y > 1) y = 1;
      y = f(y + f(L.con * f(f(f(y * y) * f(3 - f(2 * y))) - y)));
      const o = f(f(L.sh[c] + f(f(L.hi[c] - L.sh[c]) * y)) + f(f(f(f(L.mid[c] * 4) * y)) * f(1 - y)));
      l[c][v] = clamp8(lroundf(f(o * 255)));
    }
}

function filter_init() {
  for (let i = 0; i < 256 * 256; i++) base_noise[i] = (xs() & 255) - 128;
  for (let y = 0; y < FH; y++)
    for (let x = 0; x < FW; x++) {
      const dx = f((x - FW / 2) / (FW / 2)), dy = f((y - FH / 2) / (FH / 2));
      const v = f(f(f(f(dx * dx) + f(dy * dy)) / 2) * 255);
      vigbase[y * FW + x] = v > 255 ? 255 : Math.trunc(v);
    }
  for (let x = 0; x < FW; x++) {
    let fx = 2 * x - 7; if (fx < 0) fx = 0;
    let x0 = fx >> 4, w = fx & 15;
    if (x0 >= BW - 1) { x0 = BW - 2; w = 15; }
    x0t[x] = x0; wxt[x] = w;
  }
  for (let i = 0; i < LOOK_COUNT; i++) {
    tmat[i] = new Int32Array(9);
    tlut[i] = [new Uint8Array(256), new Uint8Array(256), new Uint8Array(256)];
    build_tables(i, tmat[i], tlut[i]);
    twarm[i] = lroundf(f(LOOKS[i].warm * 256));
  }
  filter_set_look(0);
}

function filter_set_look(i) {
  const L = LOOKS[i];
  mat.set(tmat[i]);
  for (let c = 0; c < 3; c++) lut[c].set(tlut[i][c]);
  for (let c = 0; c < 3; c++) bt256[c] = lroundf(f(f(L.bt[c] * L.bs) * 256));
  for (let k = 0; k < 256 * 256; k++) noise[k] = Math.trunc(base_noise[k] * L.grain / 128);
  for (let k = 0; k < FW * FH; k++) vig[k] = Math.trunc(f(vigbase[k] * L.vs));
  g_ca = L.ca; g_vt = L.vt; g_thr = L.thr; g_warm = twarm[i];
}

/* colour-only thumbnail of look i (i < 0 = no filter), nearest-neighbour */
function filter_thumb(i, src, sw, sh, dst, w, h) {
  const m = i >= 0 ? tmat[i] : null;
  for (let y = 0; y < h; y++) {
    const ry = Math.trunc((y * sh + (sh >> 1)) / h) * sw;
    for (let x = 0; x < w; x++) {
      const s = (ry + Math.trunc((x * sw + (sw >> 1)) / w)) * 4, o = (y * w + x) * 4;
      const r = src[s];
      let g = src[s + 1], b = src[s + 2];
      if (m && twarm[i]) [g, b] = warm_lift(twarm[i], r, g, b);
      if (!m) { dst[o] = r; dst[o + 1] = g; dst[o + 2] = b; dst[o + 3] = 255; continue; }
      dst[o]     = tlut[i][0][clamp8((m[0] * r + m[1] * g + m[2] * b) >> 8)];
      dst[o + 1] = tlut[i][1][clamp8((m[3] * r + m[4] * g + m[5] * b) >> 8)];
      dst[o + 2] = tlut[i][2][clamp8((m[6] * r + m[7] * g + m[8] * b) >> 8)];
      dst[o + 3] = 255;
    }
  }
}

function filter_prepare(src) {
  const a = new Int32Array(BW * BH), t = new Int32Array(BW * BH);
  for (let by = 0; by < BH; by++)
    for (let bx = 0; bx < BW; bx++) {
      let sum = 0;
      for (let yy = 0; yy < 8; yy += 2) {
        const row = ((by * 8 + yy) * FW + bx * 8) * 4;
        for (let xx = 0; xx < 8; xx += 2) {
          const p = row + xx * 4;
          sum += (77 * src[p] + 150 * src[p + 1] + 29 * src[p + 2]) >> 8;
        }
      }
      const l = sum >> 4;
      a[by * BW + bx] = l > g_thr ? Math.trunc((l - g_thr) * 255 / (255 - g_thr)) : 0;
    }
  for (let pass = 0; pass < 2; pass++) {
    for (let y = 0; y < BH; y++)
      for (let x = 0; x < BW; x++) {
        let s = 0;
        for (let k = -2; k <= 2; k++) { let xx = x + k; xx = xx < 0 ? 0 : xx >= BW ? BW - 1 : xx; s += a[y * BW + xx]; }
        t[y * BW + x] = Math.trunc(s / 5);
      }
    for (let y = 0; y < BH; y++)
      for (let x = 0; x < BW; x++) {
        let s = 0;
        for (let k = -2; k <= 2; k++) { let yy = y + k; yy = yy < 0 ? 0 : yy >= BH ? BH - 1 : yy; s += t[yy * BW + x]; }
        a[y * BW + x] = Math.trunc(s / 5);
      }
  }
  for (let k = 0; k < BW * BH; k++) bloom[k] = a[k];
  nox = xs() & 255; noy = xs() & 255;
}

function filter_rows(src, dst, y0, y1) {
  const colrow = new Int32Array(BW), ca = g_ca, vt = g_vt, wk = g_warm;
  const [m0, m1, m2, m3, m4, m5, m6, m7, m8] = mat, [b0, b1, b2] = bt256;
  const l0 = lut[0], l1 = lut[1], l2 = lut[2];
  for (let y = y0; y < y1; y++) {
    let fy = 2 * y - 7; if (fy < 0) fy = 0;
    let yb = fy >> 4, wy = fy & 15;
    if (yb >= BH - 1) { yb = BH - 2; wy = 15; }
    const r0 = yb * BW, r1 = r0 + BW;
    for (let bx = 0; bx < BW; bx++) colrow[bx] = (bloom[r0 + bx] * (16 - wy) + bloom[r1 + bx] * wy) >> 4;
    const row = y * FW * 4, nrow = ((y + noy) & 255) * 256, vrow = y * FW;
    for (let x = 0; x < FW; x++) {
      let xr = x + ca; if (xr >= FW) xr = FW - 1;
      let xb = x - ca; if (xb < 0) xb = 0;
      const r = src[row + xr * 4];
      let g = src[row + x * 4 + 1], b = src[row + xb * 4 + 2];
      if (wk) [g, b] = warm_lift(wk, r, g, b);
      let R = l0[clamp8((m0 * r + m1 * g + m2 * b) >> 8)];
      let G = l1[clamp8((m3 * r + m4 * g + m5 * b) >> 8)];
      let B = l2[clamp8((m6 * r + m7 * g + m8 * b) >> 8)];
      const x0 = x0t[x], wx = wxt[x];
      const bl = (colrow[x0] * (16 - wx) + colrow[x0 + 1] * wx) >> 4;
      let bb;
      bb = (bl * b0) >> 8; if (bb > 255) bb = 255; R += ((255 - R) * bb) >> 8;
      bb = (bl * b1) >> 8; if (bb > 255) bb = 255; G += ((255 - G) * bb) >> 8;
      bb = (bl * b2) >> 8; if (bb > 255) bb = 255; B += ((255 - B) * bb) >> 8;
      const n = noise[nrow + ((x + nox) & 255)], v = vig[vrow + x];
      R += n; R += ((vt - R) * v) >> 8;
      G += n; G += ((vt - G) * v) >> 8;
      B += n; B += ((vt - B) * v) >> 8;
      const o = row + x * 4;
      dst[o] = clamp8(R); dst[o + 1] = clamp8(G); dst[o + 2] = clamp8(B); dst[o + 3] = 255;
    }
  }
}

/* software exposure from src/main.c: gain in approximate linear light with a soft
 * shoulder when brightening. ev is in tenths of a stop. */
function ev_lut(v) {
  const out = new Uint8Array(256), gain = f(Math.pow(2, f(v / 10))), knee = f(.7);
  for (let i = 0; i < 256; i++) {
    let x = f(f(Math.pow(f(i / 255), 2.2)) * gain);
    if (gain > 1 && x > knee) x = f(knee + f(f(1 - knee) * f(1 - f(Math.exp(f(-f(x - knee) / f(1 - knee)))))));
    if (x > 1) x = 1;
    out[i] = Math.trunc(f(f(f(Math.pow(x, f(1 / 2.2))) * 255) + .5));
  }
  return out;
}

const api = { FW, FH, LOOKS, LOOK_COUNT, filter_init, filter_set_look, filter_prepare, filter_rows, filter_thumb, ev_lut };
if (typeof module !== "undefined" && module.exports) module.exports = api; else root.LilyFilter = api;
})(this);
