/* SPDX-License-Identifier: Apache-2.0 */
/* Portable C port of koyori-tts-pico-for-arduino (ksasao, Apache-2.0):
 * 16 ms (128-sample) frames, int16 fixed-point network inference, log-domain
 * cosine-transform pulse responses overlap-added at 8 kHz, output with the
 * reference's 16 kHz midpoint-interpolated PWM quantization.
 *
 * The reference drives playback from a 16 kHz timer ISR while the main loop
 * renders ahead; here the same ordering is expressed as a pull API
 * (kyr4_tiny_read), which yields a bit-identical sample sequence.  The
 * parser, network, tables and vocoder are verbatim ports. */
#include <string.h>

#include "kyr4/kyr4_tiny.h"
#include "kyr4_tiny_tables.h"

enum { pN = 0, pPAU = 1, pA = 2, pE = 7, pI = 13, pO = 21, pQ = 24, pU = 31, NONE = 255 };
enum { PWM_TOP = 250, SILENCE = 125 };

static uint8_t ph[KYR4_TINY_MAX_PHONES];
static uint8_t fl[KYR4_TINY_MAX_PHONES];
static uint8_t nph;
static int16_t ring[256];
static int16_t acc[24];
static int16_t sacc[16], spac[6];
static uint8_t specV[32], specU[32];
static int16_t respV[57];
static int16_t respU[29];
static int16_t f0s;
static uint16_t pitchPhase, rng;
static uint8_t maxLevel;

/* playback state (the reference ISR's variables) */
static uint16_t playPos;
static uint8_t curOut, nextOut, halfStep;
static uint32_t emitted; /* ring positions read so far (monotonic) */

/* render/pull state */
static uint16_t start;
static uint8_t idx, hop, dur;
static bool playing, finished;
static uint32_t bound; /* ring positions below this are final (the next frame's
                        * overlap-add cannot touch them) */

static inline int16_t mac(int16_t a, int8_t w, int16_t x) {
  return (int16_t)(a + w * x); /* 16-bit wraparound, as on AVR */
}

static void macCol(int16_t *a, const int8_t *w, int16_t x, uint8_t n) {
  for (uint8_t i = 0; i < n; i++) a[i] = mac(a[i], w[i], x);
}

static int8_t tanhLookup(const int8_t *table, int16_t v) {
  uint8_t i;
  if (v < -4096) i = 0x80;
  else if (v >= 4096) i = 0x7F;
  else i = (uint8_t)(v >> 5);
  return table[i];
}

static const int8_t *embed(uint8_t p) { return EMB + (uint16_t)p * 16; }

static uint8_t phoneAt(uint8_t i) { return i < nph ? ph[i] : (uint8_t)pPAU; }

static void net(uint8_t i, uint8_t pos) {
  const uint8_t rev = 63 - pos;
  const int8_t *el = embed(phoneAt(i - 1)), *em = embed(ph[i]), *er = embed(phoneAt(i + 1));
  int16_t u[16];
  memcpy(acc, sacc, sizeof sacc);
  int16_t kl = TKL[pos], kr = TKL[rev];
  const int8_t *w = WW;
  for (uint8_t j = 0; j < 6; j++, w += 16) macCol(acc, w, (int16_t)(kl * (int8_t)el[j]) >> 4, 16);
  for (uint8_t j = 0; j < 6; j++, w += 16) macCol(acc, w, (int16_t)(kr * (int8_t)er[j]) >> 4, 16);
  macCol(acc, el, TAL[pos], 16);
  macCol(acc, er, TAL[rev], 16);
  macCol(acc, em, TA0[pos], 16);
  const int16_t phase = 2 * (int16_t)pos - 63;
  macCol(acc, w, phase * 2, 16);
  macCol(acc, w + 16, TL[pos], 16);
  macCol(acc, w + 32, TL[rev], 16);
  for (uint8_t j = 0; j < 16; j++) u[j] = tanhLookup(TANH1, acc[j]);
  for (uint8_t pass = 0; pass < 4; pass++) {
    memcpy(acc, CC, sizeof CC);
    w = WR;
    for (uint8_t j = 0; j < 16; j++, w += 16) macCol(acc, w, u[j], 16);
    for (uint8_t j = 0; j < 16; j++) u[j] += tanhLookup(TANH2, acc[j]);
  }
  memcpy(acc, CZ, sizeof CZ);
  w = WO;
  for (uint8_t j = 0; j < 16; j++, w += 24) macCol(acc, w, u[j], 24);
  int16_t pac[6];
  memcpy(pac, spac, sizeof spac);
  macCol(pac, WP + 23 * 6, phase * 4, 6);
  for (uint8_t j = 0; j < 6; j++) macCol(acc, WT + j * 2, tanhLookup(TANHP, pac[j]) * K_TMUL, 2);
}

static bool isVowel(uint8_t p) { return p == pA || p == pI || p == pU || p == pE || p == pO; }
static bool isVoiceless(uint8_t p) {
  static const uint8_t t[] = {1, 5, 8, 11, 12, 15, 16, 22, 23, 24, 27, 28, 29, 30};
  for (uint8_t i = 0; i < sizeof t; i++)
    if (t[i] == p) return true;
  return false;
}
static int16_t ratio(uint8_t a, uint8_t b) { return (int16_t)(((uint16_t)a << 8) / b * 2) - 256; }
static int16_t edge(uint8_t d) {
  static const uint8_t t[] = {0, 205, 154, 102, 51};
  return d == 1 ? 256 : d > 5 ? 0 : t[d - 1];
}

static void setPhone(uint8_t i) {
  const uint8_t l = phoneAt(i - 1), c = ph[i], r = phoneAt(i + 1), flags = fl[i];
  int16_t f[23], *q = f;
  const uint8_t near[3] = {l, c, r};
  for (uint8_t j = 0; j < 3; j++) {
    const int8_t *e = embed(near[j]);
    for (uint8_t k = 0; k < 3; k++) *q++ = EF[(int8_t)e[k] + 8];
  }
  uint8_t b = 1, e = 1;
  for (uint8_t k = i; k && ph[k - 1] != pPAU; k--) b++;
  for (uint8_t k = i + 1; k < nph && ph[k] != pPAU; k++) e++;
  *q++ = ratio(b, b + e);
  *q++ = ratio(i, nph);
  *q++ = edge(b);
  *q++ = edge(e);
  for (uint8_t k = 0; k < 6; k++) *q++ = (flags >> k) & 1 ? 256 : 0;
  const bool vowel = isVowel(c), mute = (c == pI || c == pU) && isVoiceless(l) && isVoiceless(r);
  *q++ = vowel ? 256 : 0;
  *q++ = mute ? 256 : 0;
  *q++ = vowel && l == c ? 256 : 0;
  *q++ = vowel && r == c ? 256 : 0;
  memcpy(spac, CQ, sizeof spac);
  for (uint8_t j = 0; j < 23; j++) macCol(spac, WP + j * 6, f[j], 6);
  memcpy(sacc, CB, sizeof sacc);
  if (vowel) macCol(sacc, WW + 15 * 16, 128, 16);
  if (mute) macCol(sacc, WW + 16 * 16, 128, 16);
  if (flags & 1) macCol(sacc, WW + 17 * 16, 128, 16);
}

static uint8_t subSat(uint8_t a, uint8_t b) { return a > b ? a - b : 0; }
static uint8_t lerp16(uint8_t a, uint8_t b, uint8_t t) { return (uint8_t)((a * 16 + ((int16_t)b - a) * t) >> 4); }

static int16_t cosSum(const uint8_t *s, uint8_t angle, uint8_t step, uint8_t n) {
  int16_t sum = 0;
  do {
    uint8_t a = angle & 127, v = *s++, t = v + LCOS[a];
    if (t < v) {
      uint8_t e = EXPT[t];
      if ((uint8_t)(a - 33) < 63) sum -= e; else sum += e;
    }
    angle += step;
  } while (--n);
  return sum;
}

static void storeResponse(int16_t *out, uint8_t k, int16_t v, int8_t up, uint8_t step) {
  for (; up > 0; up--) v <<= 1;
  for (; up < 0; up++) v >>= 1;
  if (k >= 48) v >>= 1;
  out[step == 2 ? k >> 1 : k] = v;
}

static bool response(uint8_t *s, int16_t *out, uint8_t step) {
  uint8_t mx = 0;
  for (uint8_t i = 0; i < 32; i++)
    if (s[i] > mx) mx = s[i];
  if (maxLevel >= 64 && maxLevel - 64 >= mx) return false;
  maxLevel = mx;
  const uint8_t shift = 15 - (mx >> 4);
  if (shift >= 14) return false;
  for (uint8_t i = 0; i < 32; i++) s[i] += shift * 16;
  int16_t eb[33];
  for (uint8_t n = 0; n < 9; n += step) {
    int16_t p = cosSum(s + 24, 4 * n, 8 * n, 4), q = cosSum(s + 28, 8 * n, 8 * n, 4);
    eb[n] = q + p;
    eb[16 - n] = q - p;
  }
  for (uint8_t n = 0; n < 17; n += step) {
    int16_t d = cosSum(s + 16, 2 * n, 4 * n, 8), e = eb[n];
    eb[n] = e + d;
    eb[32 - n] = e - d;
  }
  const int8_t up = 4 - shift;
  for (uint8_t n = 0; n < 33; n += step) {
    int16_t d = cosSum(s, n, 2 * n, 16), e = eb[n];
    storeResponse(out, n, e + d, up, step);
    if (n >= 8) storeResponse(out, 64 - n, e - d, up, step);
  }
  return true;
}

static void spectrum() {
  f0s = (acc[1] >> 1) + (f0s >> 1);
  uint8_t g[3], lev[19];
  for (uint8_t i = 0; i < 3; i++) {
    int16_t v = acc[2 + i] + (acc[2 + i] >> 4) + 2048;
    g[i] = v < 0 ? 0 : v >= 4096 ? 64 : (uint8_t)(v >> 6);
  }
  for (uint8_t j = 0; j < 19; j++) {
    int16_t c = acc[5 + j], l = j ? acc[4 + j] : c, r = j < 18 ? acc[6 + j] : c;
    int16_t v = ((c >> 2) * 11 + l + r) >> 1, d = v >> 2;
    v += d;
    v += d >> 2;
    int16_t a = (v >> 7) + 85;
    lev[j] = a < 0 ? 0 : a > 255 ? 250 : a;
  }
  if (g[0] >= 32) { lev[0] += 2; lev[1] += 5; lev[2] += 4; lev[3] += 1; }
  const uint8_t *t = BINT;
  for (uint8_t k = 0; k < 32; k++, t += 5) {
    uint8_t j = t[0], b = t[2], slot = t[4];
    uint8_t v = lerp16(lev[j], lev[j + 1], t[1]);
    uint8_t gv = lerp16(g[b], g[b + 1], t[3]);
    specV[slot] = subSat(v, LGT[gv]);
    specU[slot] = subSat(subSat(v, LGT[64 - gv]), 14);
  }
  specV[0] = subSat(specV[0], 11);
  specU[0] = subSat(specU[0], 11);
  specV[31] = subSat(specV[31], 16);
  specU[31] = subSat(specU[31], 16);
}

static inline void addPulse(uint8_t at, const int16_t *r, bool half) {
  if (!half) {
    const int16_t *p = r + 56;
    for (uint8_t i = 28; i; i--, p -= 2) ring[at++] += *p;
    for (uint8_t i = 29; i; i--, p += 2) ring[at++] += *p;
  } else {
    at++;
    const int16_t *p = r + 55;
    for (uint8_t i = 28; i; i--, p -= 2) ring[at++] += *p;
    p = r + 1;
    for (uint8_t i = 28; i; i--, p += 2) ring[at++] += *p;
  }
}
static void addNoise(uint8_t at, bool neg) {
  const int16_t *p = respU + 28;
  int8_t d = -1;
  for (uint8_t i = 57; i; i--) {
    if (neg) ring[at] -= *p; else ring[at] += *p;
    at++;
    if (p == respU) d = 1;
    p += d;
  }
}

static void overlapAdd(uint8_t base, bool voiced, bool unvoiced) {
  int16_t i = (f0s >> 7) - K_PMIN;
  if (i < 0) i = 0;
  if (i > K_PMAX - K_PMIN) i = K_PMAX - K_PMIN;
  const uint16_t period = PERT[i];
  for (; !(pitchPhase & 0x8000); pitchPhase += period) {
    if (!voiced) continue;
    uint16_t q = pitchPhase + 64;
    addPulse(base + (uint8_t)(q >> 8), respV, q & 0x80);
  }
  pitchPhase &= 0x7FFF;
  if (!unvoiced) return;
  for (uint8_t n = 0; n < 128; n += 8) {
    rng ^= rng << 7;
    rng ^= rng >> 9;
    rng ^= rng << 8;
    uint8_t h = rng >> 8;
    addNoise(base + n + (h & 7), h & 0x20);
  }
}

/* ---------------- parser (verbatim port) ---------------- */
static const char *src;
static uint8_t mora, topMora, phrase0, lastVowel;
static bool groupOpen;
enum { KANA0 = 0x80, BAD = 1 };

static uint8_t srcByte(uint8_t i) { return (uint8_t)src[i]; }
static uint8_t peekChar(uint8_t *len) {
  uint8_t c = srcByte(0);
  *len = 1;
  if (c < 0x80) return c >= 'A' && c <= 'Z' ? c | 0x20 : c;
  uint8_t c1 = srcByte(1);
  if ((c & 0xF0) != 0xE0 || !c1) return BAD;
  uint8_t c2 = srcByte(2);
  if (!c2) return BAD;
  *len = 3;
  uint16_t u = ((uint16_t)(c & 15) << 12) | ((uint16_t)(c1 & 63) << 6) | (c2 & 63);
  if (u >= 0x30A1 && u <= 0x30F6) u -= 0x60;
  if (u >= 0x3041 && u <= 0x3096) return KANA0 + (uint8_t)(u - 0x3041);
  switch (u) {
    case 0x3000: case 0x30FB: case 0xFF0F: return ' ';
    case 0x3001: case 0xFF0C: return ',';
    case 0x3002: case 0xFF01: case 0xFF0E: return '.';
    case 0xFF1F: return '?';
    case 0x30FC: return '-';
    case 0x2193: return '^';
  }
  return BAD;
}
static uint8_t nextIs() { uint8_t n; return peekChar(&n); }
static void skipChar() { uint8_t n; peekChar(&n); src += n; }

static bool addPhone(uint8_t p, uint8_t f) {
  if (nph >= KYR4_TINY_MAX_PHONES) return false;
  ph[nph] = p;
  fl[nph++] = f;
  return true;
}
static bool addMora(uint8_t c, uint8_t v) {
  if (!groupOpen) {
    groupOpen = true;
    if (!addPhone(pPAU, 2)) return false;
  }
  if (!mora) phrase0 = nph;
  mora++;
  lastVowel = v;
  return (c == NONE || addPhone(c, mora)) && addPhone(v, mora);
}
static void endPhrase() {
  if (!mora) return;
  const uint8_t top = topMora ? topMora : mora;
  for (uint8_t i = phrase0; i < nph; i++) {
    uint8_t d = fl[i], e = 0;
    if (d == mora) e |= 16;
    if (d == 1) e |= 8;
    if (d == top) e |= 3;
    else if (d > top) { if (d == top + 1) e |= 4; }
    else if (d != 1) e |= 1;
    fl[i] = e;
  }
  mora = topMora = 0;
  lastVowel = NONE;
}
static void endGroup(bool question) {
  endPhrase();
  if (question && groupOpen)
    for (uint8_t i = phrase0; i < nph; i++) fl[i] |= 32;
  groupOpen = false;
}

static uint8_t romajiVowel(uint8_t c) {
  switch (c) { case 'a': return pA; case 'i': return pI; case 'u': return pU; case 'e': return pE; case 'o': return pO; }
  return NONE;
}
static bool romaji(uint8_t a) {
  uint8_t v = romajiVowel(a);
  if (v != NONE) return addMora(NONE, v);
  uint8_t b = nextIs();
  if (a == 'n' && b != 'y' && romajiVowel(b) == NONE) {
    if (b == '\'') skipChar();
    return addMora(NONE, pN);
  }
  if (a != 'n' && (a == b || (a == 't' && b == 'c'))) return addMora(NONE, pQ);
  static const uint8_t two[] = {'s','h',28,'c','h',5,'t','s',30,'k','y',16,'g','y',10,'n','y',20,
    'h','y',12,'b','y',4,'p','y',23,'m','y',18,'r','y',26,'j','y',14,'s','y',28,'t','y',5,'z','y',14};
  static const uint8_t one[] = {'k',15,'s',27,'t',29,'n',19,'h',11,'m',17,'y',33,'r',25,'l',25,'w',32,
    'g',9,'z',34,'d',6,'b',3,'v',3,'p',22,'f',8,'j',14};
  static const uint8_t fix[] = {27,pI,28, 29,pI,5, 29,pU,30, 11,pU,8, 34,pI,14, 32,pO,NONE};
  uint8_t c = NONE;
  for (uint8_t i = 0; i < sizeof two; i += 3)
    if (two[i] == a && two[i + 1] == b) { c = two[i + 2]; skipChar(); break; }
  if (c == NONE)
    for (uint8_t i = 0; i < sizeof one; i += 2)
      if (one[i] == a) { c = one[i + 1]; break; }
  if (c == NONE) return false;
  v = romajiVowel(nextIs());
  if (v == NONE) return false;
  skipChar();
  for (uint8_t i = 0; i < sizeof fix; i += 3)
    if (fix[i] == c && fix[i + 1] == v) { c = fix[i + 2]; break; }
  return addMora(c, v);
}

#define ROW(c) c,pA,c,pI,c,pU,c,pE,c,pO
static const uint8_t KANA[] = {
    NONE,pA,NONE,pA,NONE,pI,NONE,pI,NONE,pU,NONE,pU,NONE,pE,NONE,pE,NONE,pO,NONE,pO,
    15,pA,9,pA,15,pI,9,pI,15,pU,9,pU,15,pE,9,pE,15,pO,9,pO,
    27,pA,34,pA,28,pI,14,pI,27,pU,34,pU,27,pE,34,pE,27,pO,34,pO,
    29,pA,6,pA,5,pI,14,pI,NONE,pQ,30,pU,34,pU,29,pE,6,pE,29,pO,6,pO,
    ROW(19),
    11,pA,3,pA,22,pA,11,pI,3,pI,22,pI,8,pU,3,pU,22,pU,11,pE,3,pE,22,pE,11,pO,3,pO,22,pO,
    ROW(17),
    33,pA,33,pA,33,pU,33,pU,33,pO,33,pO,
    ROW(25),
    32,pA,32,pA,NONE,pI,NONE,pE,NONE,pO,NONE,pN,3,pU,15,pA,15,pE};
static bool kana(uint8_t k) {
  uint8_t c = KANA[k * 2], v = KANA[k * 2 + 1];
  uint8_t s = nextIs();
  if (s >= KANA0) {
    s -= KANA0;
    if (s < 10 && !(s & 1)) {
      if ((c == 8 && v == pU) || (c == NONE && v == pU) || ((c == 29 || c == 6) && v == pE) ||
          ((c == 28 || c == 5 || c == 14) && v == pI)) {
        if (c == NONE) c = 32;
        v = KANA[s * 2 + 1];
        skipChar();
      }
    } else if ((s == 0x42 || s == 0x44 || s == 0x46) && v == pI) {
      static const uint8_t yo[] = {15,16,9,10,28,28,14,14,5,5,19,20,11,12,17,18,25,26,3,4,22,23};
      for (uint8_t i = 0; i < sizeof yo; i += 2)
        if (yo[i] == c) { c = yo[i + 1]; v = KANA[s * 2 + 1]; skipChar(); break; }
    }
  }
  return addMora(c, v);
}

static bool parse() {
  nph = mora = topMora = phrase0 = 0;
  groupOpen = false;
  lastVowel = NONE;
  for (;;) {
    uint8_t c = nextIs();
    if (!c) break;
    skipChar();
    bool ok = true;
    if (c >= KANA0) ok = kana(c - KANA0);
    else switch (c) {
      case ' ': case '|': case '/': case '\t': endPhrase(); break;
      case ',': case '.': case '!': case '\r': case '\n': endGroup(false); break;
      case '?': endGroup(true); break;
      case '^': ok = mora && !topMora; topMora = mora; break;
      case '-': ok = isVowel(lastVowel) && addMora(NONE, lastVowel); break;
      default: ok = romaji(c);
    }
    if (!ok) return false;
  }
  endGroup(false);
  return !nph || addPhone(pPAU, 2);
}

/* ---------------- pull playback (replaces the 16 kHz ISR) ---------------- */

void kyr4_tiny_init(void) {
  memset(ring, 0, sizeof ring);
  playPos = 0;
  curOut = nextOut = SILENCE;
  halfStep = 0;
}

static void start_play(void) {
  playPos = 0;
  halfStep = 0;
  curOut = nextOut = SILENCE;
  playing = true;
}

/* one 16 kHz output tick, exactly the reference ISR's arithmetic */
static int16_t tick(void) {
  uint8_t out = nextOut;
  if (halfStep) {
    halfStep = 0;
    nextOut = curOut;
  } else {
    halfStep = 1;
    int16_t *p = &ring[(uint8_t)playPos];
    int16_t v = *p + (SILENCE * 16 + 8);
    *p = 0;
    playPos = playPos + 1;
    emitted++;
    uint8_t s = v < 0 ? 0 : v >= PWM_TOP * 16 ? (uint8_t)PWM_TOP : (uint8_t)((uint16_t)(v << 4) >> 8);
    nextOut = (uint8_t)(((uint16_t)curOut + s) >> 1);
    curOut = s;
  }
  return (int16_t)((int)out - SILENCE) * KYR4_TINY_OUT_SCALE;
}

/* render the next frame; returns false when the utterance is exhausted */
static bool render_frame(void) {
  while (hop >= dur) {
    if (dur) {
      hop -= dur;
      if (++idx >= nph) return false;
    }
    setPhone(idx);
    net(idx, 32);
    dur = DURT[(acc[0] >> 7) + 256];
  }
  net(idx, (uint8_t)(((uint16_t)hop * 64 + 32) / dur));
  spectrum();
  maxLevel = 0;
  bool v = response(specV, respV, 1), u = response(specU, respU, 2);
  overlapAdd((uint8_t)start, v, u);
  bound = start + 57; /* the response tail below this is complete now */
  start += 128;
  hop += 3;
  return true;
}

bool kyr4_tiny_prepare(const char *text) {
  src = text;
  if (!parse() || !nph) return false;
  memset(ring, 0, sizeof ring);
  f0s = 0;
  pitchPhase = 0;
  rng = 0xACE1;
  start = 0;
  idx = 0;
  hop = 1;
  dur = 0;
  playing = false;
  finished = false;
  bound = 0;
  emitted = 0;
  start_play();
  return nph != 0;
}

int kyr4_tiny_read(int16_t *dst, int max) {
  int produced = 0;
  while (produced < max) {
    /* emit ring positions below the bound (the reference reads them here too:
     * before the next frame's overlap-add) */
    while (emitted < bound && produced < max) {
      dst[produced++] = tick();
    }
    if (produced >= max) break;
    if (finished) break;
    if (!render_frame()) {
      finished = true;
      bound = start + 57; /* start is one past the last frame: play its tail */
      continue;
    }
  }
  return produced;
}
