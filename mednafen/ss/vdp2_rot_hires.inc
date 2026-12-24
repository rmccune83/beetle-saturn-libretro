/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* vdp2_rot_hires.inc - VDP2 rotation layers at the resolution of an enlarged
**                      picture ("beetle_saturn_vdp2_rotation_hires")
**
** This program is free software; you can redistribute it and/or
** modify it under the terms of the GNU General Public License
** as published by the Free Software Foundation; either version 2
** of the License, or (at your option) any later version.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with this program; if not, write to the Free Software Foundation, Inc.,
** 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/

/*
 * Part of vdp2_render.c, for builds with the VDP1 GPU renderer.
 *
 * The rotation layers (RBG0, RBG1) with a sample of their maps for each
 * output pixel of the enlarged mix (DrawLineWide()), instead of one per
 * original pixel.  Only the picture changes: nothing here is seen by the
 * emulated machine.
 *
 * Also the comparisons that find what is the same as in the output row
 * before, which rows without rotation layers use as well (WideGather()).
 *
 * The functions that take os (OutScale) and hr (704-wide modes, where VDP2
 * shows each sprite word twice) as arguments are inlined into one copy for
 * each combination of them, so that there is no real division by them.
 */

#include <compat/intrinsics.h>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define WIDE_SSE2 1
#include <emmintrin.h>
#endif

enum { WR_XSP = 0, WR_YSP, WR_XP, WR_YP, WR_DX, WR_DY, WR_KX, WR_KY, WR_COUNT };

/* Coefficient with the MSB (transparent, or use the other parameter set)
 * set. */
#define WIDEROT_NOCOEFF (-0x7FFFFFFF - 1)

struct WideRotLine
{
 int32_t v[WR_COUNT];	/* As in RotVars. */
 uint32_t KA, DKAx;	/* Coefficient table position at the left edge, and per original pixel.  .10 */
};

struct WideRotLayer
{
 struct RotVars rotv[2];
 uint8_t ab[352];	/* Rotation parameter set used, and whether the coefficient says transparent, per original pixel. */
 uint8_t tp[352];
 bool any_tp;

 struct WideRotLine line[2][2];	/* [parameter set][this line, the next line] */
 bool used[2];
 bool uniform;		/* One parameter set and one coefficient for the whole line. */
 int32_t k[2][2][352 + 1];	/* Coefficients: [parameter set][this line, the next line][original pixel], only [0] if uniform. */

 void (*draw)(struct LineRenderer* const lr, struct WideRotLayer* const wl);
 uint32_t pix_base_or;
 uint32_t prio_max;	/* Highest priority a pixel of the layer can have, as in bits 8 ... 15 of a line buffer entry. */
 uint8_t sf_layer;	/* For MAKE_SFCODE_LUT(). */
 uint8_t win_layer;
 uint64_t* buf;		/* Line buffer. */

 /* Per original pixel (of the possibly doubled line). */
 uint64_t win[704][2];	/* What the windows do to the layer, as WideWinMask; coefficient transparency, too. */
 uint64_t ref[704];	/* The original resolution line's entries. */

 /* Per output pixel: the last row drawn, what was there before that, map
  * coordinates for this row and the last one, and the parameter set (not if
  * uniform).  The first two are read from up to a few entries past the
  * end; see WideEqual(). */
 uint64_t row[LB_W + 8];
 uint64_t before[LB_W + 8];
 uint32_t ix[2][LB_W];
 uint32_t iy[2][LB_W];
 uint8_t p[LB_W];
};

struct WideRotState
{
 struct WideRotLayer layer[2];	/* RBG0, RBG1 */
 struct WideRotLayer* act[2];	/* Those with anything to draw enlarged on the current line. */
 unsigned act_count;		/* Everything below is only valid if there are any. */

 uint32_t prio_max;	/* Highest of the layers' prio_max. */

 /* Per original pixel (of the possibly doubled line). */
 uint8_t sw[704];	/* Sprite window bit of the original resolution line. */
 bool vis[704];		/* The layers can make a difference here with the original line's sprite pixel. */
 uint8_t top_prio[704];	/* Highest priority of the other scroll layers, as in bits 8 ... 15 of an entry... */
 bool top_hides[704];	/* ...and whether that pixel hides the rotation layers when it's the topmost one. */
 bool wide_sw;		/* Use the enlarged sprite data's sprite window bit. */

 /* For one output row.  Runs of output pixels to work out coordinates or
  * draw the layers for: first, and one past the last. */
 uint16_t runs[704 * 2][2];
 unsigned run_count;
 unsigned cur;		/* Which of the layers' coordinates are this row's. */

 /* Original pixels whose output pixels in the row depend on the layers, by
  * bit which of those have different sprite data from the last row's (all
  * if there's nothing to compare with), and whether the layers had to be
  * drawn. */
 uint16_t cells[704];
 uint8_t cell_diff[704];
 bool cell_drawn[704];

 /* About the last output row done, per original pixel: is the sprite data
  * the original resolution line's, can the layers make a difference with
  * it, and is what's in WideRowPix the same for any contents of the
  * layers? */
 bool same[704];
 bool need[704];
 bool keep[704];
 bool drawn[704];	/* Whether the layers' row and coordinates are valid. */

 /* What's different in the row's sprite data, by word, 16 in each: from the
  * last row's, from the original resolution line's, and from the word to
  * the left. */
 uint16_t last_diff[352 * OUT_SCALE_MAX / 16 + 1];
 uint16_t ref_diff[352 * OUT_SCALE_MAX / 16 + 1];
 uint16_t left_diff[352 * OUT_SCALE_MAX / 16 + 1];

 int32_t krow[2][352 + 1];	/* For WideRotCoords(). */
};

/* Which of 16 words are different, by bit. */
static INLINE uint32_t WideDiff16(const uint16_t* const a, const uint16_t* const b)
{
#ifdef WIDE_SSE2
 const __m128i d0 = _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(a + 0)), _mm_loadu_si128((const __m128i*)(b + 0)));
 const __m128i d1 = _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(a + 8)), _mm_loadu_si128((const __m128i*)(b + 8)));

 return (uint32_t)_mm_movemask_epi8(_mm_packs_epi16(d0, d1)) ^ 0xFFFF;
#else
 uint32_t ret = 0;
 unsigned i, s;

 for(i = 0; i < 16; i += 4)
 {
  uint64_t a4, b4;

  memcpy(&a4, a + i, sizeof(a4));
  memcpy(&b4, b + i, sizeof(b4));

  if(MDFN_UNLIKELY(a4 != b4))
  {
   for(s = 0; s < 4; s++)
    ret |= (uint32_t)(a[i + s] != b[i + s]) << (i + s);
  }
 }

 return ret;
#endif
}

#ifdef WIDE_SSE2
/* From 64 bits compared as two halves for each of 4 64-bit values, to a bit
 * for each value whose halves are both the same. */
static MDFN_FORCE_INLINE uint32_t WideMaskBits(const __m128i c0, const __m128i c1)
{
 const __m128 f0 = _mm_castsi128_ps(c0);
 const __m128 f1 = _mm_castsi128_ps(c1);

 return (uint32_t)_mm_movemask_ps(_mm_and_ps(_mm_shuffle_ps(f0, f1, 0x88), _mm_shuffle_ps(f0, f1, 0xDD)));
}

static MDFN_FORCE_INLINE __m128i WideCmp2(const uint64_t* const a, const uint64_t* const b)
{
 return _mm_cmpeq_epi32(_mm_loadu_si128((const __m128i*)a), _mm_loadu_si128((const __m128i*)b));
}

static MDFN_FORCE_INLINE __m128i WideCmpMasked2(const uint64_t* const a, const __m128i mask, const __m128i b)
{
 return _mm_cmpeq_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)a), mask), b);
}

static MDFN_FORCE_INLINE __m128i WideSet64(const uint64_t v)
{
 return _mm_set_epi32((int)(v >> 32), (int)v, (int)(v >> 32), (int)v);
}
#endif

/* Which of the first count (up to 8) values are the same, by bit; higher
 * bits are undefined.  a[count] and b[count] must exist if count is odd. */
static MDFN_FORCE_INLINE uint32_t WideEqual(const uint64_t* const a, const uint64_t* const b, const unsigned count)
{
 uint32_t ret;
#ifdef WIDE_SSE2
 const unsigned n2 = (2 < count) ? 2 : 0;
 const unsigned n4 = (4 < count) ? 4 : 0;
 const unsigned n6 = (6 < count) ? 6 : 0;

 ret = WideMaskBits(WideCmp2(a, b), WideCmp2(a + n2, b + n2));

 if(count > 4)
  ret |= WideMaskBits(WideCmp2(a + n4, b + n4), WideCmp2(a + n6, b + n6)) << 4;
#else
 unsigned n;

 ret = 0;
 for(n = 0; n < count; n++)
  ret |= (uint32_t)(a[n] == b[n]) << n;
#endif
 return ret;
}

/* Likewise, with one value to compare with, after masking. */
static MDFN_FORCE_INLINE uint32_t WideEqualMasked(const uint64_t* const a, const uint64_t mask, const uint64_t b, const unsigned count)
{
 uint32_t ret;
#ifdef WIDE_SSE2
 const unsigned n2 = (2 < count) ? 2 : 0;
 const unsigned n4 = (4 < count) ? 4 : 0;
 const unsigned n6 = (6 < count) ? 6 : 0;
 const __m128i m = WideSet64(mask);
 const __m128i r = WideSet64(b);

 ret = WideMaskBits(WideCmpMasked2(a, m, r), WideCmpMasked2(a + n2, m, r));

 if(count > 4)
  ret |= WideMaskBits(WideCmpMasked2(a + n4, m, r), WideCmpMasked2(a + n6, m, r)) << 4;
#else
 unsigned n;

 ret = 0;
 for(n = 0; n < count; n++)
  ret |= (uint32_t)((a[n] & mask) == b) << n;
#endif
 return ret;
}

/* Stores v at those of the first count (up to 8) places whose bits are
 * set. */
static MDFN_FORCE_INLINE void WideFill(uint32_t* const p, const uint32_t bits, const uint32_t v, const unsigned count)
{
 unsigned n = 0;
#ifdef WIDE_SSE2
 const __m128i vv = _mm_set1_epi32((int)v);
 const __m128i b = _mm_set1_epi32((int)bits);

 for(; n + 4 <= count; n += 4)
 {
  const __m128i sel = n ? _mm_set_epi32(0x80, 0x40, 0x20, 0x10) : _mm_set_epi32(0x8, 0x4, 0x2, 0x1);
  const __m128i m = _mm_cmpeq_epi32(_mm_and_si128(b, sel), sel);
  const __m128i old = _mm_loadu_si128((const __m128i*)&p[n]);

  _mm_storeu_si128((__m128i*)&p[n], _mm_or_si128(_mm_and_si128(m, vv), _mm_andnot_si128(m, old)));
 }
#endif
 for(; n < count; n++)
  p[n] = ((bits >> n) & 1) ? v : p[n];
}

static INLINE int64_t WideAbs(const int64_t v)
{
 return (v < 0) ? -v : v;
}

static INLINE int64_t WideMin(const int64_t a, const int64_t b)
{
 return (a < b) ? a : b;
}

static INLINE int64_t WideMax(const int64_t a, const int64_t b)
{
 return (a > b) ? a : b;
}

/* The coefficient at a table position, as SetupRotVars() reads it. */
static INLINE int32_t WideRotReadCoeff(struct LineRenderer* const lr, const unsigned p, const uint32_t accum, const bool per_line)
{
 const uint32_t addr = GetCoeffAddr(lr, p, accum);
 uint32_t coeff = 0;

 if(per_line || lr->WideBankTab[addr >> 16])
  coeff = ReadCoeff(lr, p, addr);

 return ((int32_t)coeff < 0) ? (int32_t)WIDEROT_NOCOEFF : (int32_t)sign_x_to_s32(24, coeff);
}

/*
 * Coefficient in between two others, f = 0 ... 1.  Stays at the first one if
 * the second is unusable, or so different that something begins or ends
 * there.
 *
 * In perspective, the scale is in proportion to the distance, whose
 * reciprocal changes evenly over the screen.  For other uses neighbors are
 * close, and it makes no difference.
 */
static INLINE int32_t WideRotMixCoeff(const int32_t a, const int32_t b, const double f, const bool is_position)
{
 int64_t aa, ab;

 if(a == b || f <= 0 || a == WIDEROT_NOCOEFF || b == WIDEROT_NOCOEFF)
  return a;

 if(is_position)	/* Coefficient replaces Xp; .8 */
  return (WideAbs((int64_t)b - a) > (16 << 8)) ? a : (int32_t)(a + (b - a) * f);

 if(!a || !b || (a ^ b) < 0)
  return a;

 aa = WideAbs(a);
 ab = WideAbs(b);

 if(WideMax(aa, ab) / 4 > WideMin(aa, ab))
  return a;

 return (int32_t)((double)a * b / (b + f * ((double)a - b)));
}

static INLINE bool WideRotSmooth(const int64_t d1, const int64_t d2)
{
 return WideAbs(d1 - d2) <= (WideMax(WideAbs(d1), WideAbs(d2)) / 2 + 16);
}

static INLINE void WideRotGetLine(const struct VDP2Rend_LIB* const lib, const unsigned p, struct WideRotLine* const l)
{
 const struct VDP2Rend_RotVars* const r = &lib->rv[p];

 l->v[WR_XSP] = (int32_t)r->Xsp;
 l->v[WR_YSP] = (int32_t)r->Ysp;
 l->v[WR_XP] = (int32_t)r->Xp;
 l->v[WR_YP] = (int32_t)r->Yp;
 l->v[WR_DX] = (int32_t)r->dX;
 l->v[WR_DY] = (int32_t)r->dY;
 l->v[WR_KX] = r->kx;
 l->v[WR_KY] = r->ky;
 l->KA = r->KAstAccum;
 l->DKAx = r->DKAx;
}

/* What the parameters are on the line after lib's, if the game leaves them
 * alone. */
static INLINE void WideRotPredict(const struct VDP2Rend_LIB* const lib, const unsigned p, const struct WideRotLine* const l, struct WideRotLine* const next)
{
 *next = *l;
 next->v[WR_XSP] = (int32_t)((uint32_t)next->v[WR_XSP] + (uint32_t)lib->rv[p].dXspL);
 next->v[WR_YSP] = (int32_t)((uint32_t)next->v[WR_YSP] + (uint32_t)lib->rv[p].dYspL);
 next->KA += lib->rv[p].DKAst;
}

/* Did the game change the parameters between the line before this one and
 * this one?  No, if there were none on the line before. */
static INLINE bool WideRotChanged(const unsigned vdp2_line, const unsigned p)
{
 struct WideRotLine prev, pred, cur;
 unsigned c;

 if(!LIB[vdp2_line - 1].rv_valid)
  return false;

 WideRotGetLine(&LIB[vdp2_line - 1], p, &prev);
 WideRotPredict(&LIB[vdp2_line - 1], p, &prev, &pred);
 WideRotGetLine(&LIB[vdp2_line], p, &cur);

 /* dXspL and dYspL are rounded. */
 for(c = 0; c < WR_COUNT; c++)
 {
  if(WideAbs((int64_t)pred.v[c] - cur.v[c]) > ((c == WR_XSP || c == WR_YSP) ? 2 : 0))
   return true;
 }

 return pred.KA != cur.KA || pred.DKAx != cur.DKAx;
}

/*
 * Parameters of this line, and of the next one.  The next line's aren't
 * known yet, but unless the game intervenes they follow from this line's.  A
 * game that changes them on one line (a split screen, say) has started
 * something new, for which that's true as well.  If it does so line after
 * line, the change from the previous line to this one is taken to go on, if
 * it's an even one.
 */
static void WideRotGetLines(const unsigned vdp2_line, const unsigned p, struct WideRotLine* const l)
{
 WideRotGetLine(&LIB[vdp2_line], p, &l[0]);
 WideRotPredict(&LIB[vdp2_line], p, &l[0], &l[1]);

 if(vdp2_line >= 2 && WideRotChanged(vdp2_line, p) && WideRotChanged(vdp2_line - 1, p))
 {
  struct WideRotLine p1, p2;
  bool smooth = true;
  unsigned c;

  WideRotGetLine(&LIB[vdp2_line - 1], p, &p1);
  WideRotGetLine(&LIB[vdp2_line - 2], p, &p2);

  for(c = 0; c < WR_COUNT; c++)
   smooth &= WideRotSmooth((int64_t)l[0].v[c] - p1.v[c], (int64_t)p1.v[c] - p2.v[c]);

  smooth &= WideRotSmooth((int32_t)(l[0].KA - p1.KA), (int32_t)(p1.KA - p2.KA));

  l[1] = l[0];

  if(smooth)
  {
   for(c = 0; c < WR_COUNT; c++)
    l[1].v[c] = (int32_t)((uint32_t)l[1].v[c] + (uint32_t)l[0].v[c] - (uint32_t)p1.v[c]);

   l[1].KA += l[0].KA - p1.KA;
  }
 }
}

/*
 * Call after SetupRotVars(), and before the layer is drawn.  rn as for
 * DrawRBG(): 0 for RBG0, 1 for RBG1.  Adds the layer to WideRot->act if it
 * has anything to draw on the line.
 */
static void WideRotSetup(struct LineRenderer* const lr, const unsigned vdp2_line, const unsigned rbg_w, const bool rn,
                         void (*const draw)(struct LineRenderer* const lr, struct WideRotLayer* const wl),
                         const uint32_t pix_base_or, const uint32_t prio_max)
{
 const uint8_t EffRPMD = ((BGON & 0x20) ? 0 : RPMD);
 struct WideRotLayer* const wl = &WideRot->layer[rn];
 bool any = false;
 unsigned p, n, x;

 if((BGON & 0x20) && RPMD >= 2)
  return;

 wl->used[0] = wl->used[1] = false;
 wl->any_tp = false;

 for(x = 0; x < rbg_w; x++)
 {
  /* RBG1 always uses parameter set B, with one coefficient per line. */
  const unsigned xp = rn ? 1 : LB.rotabsel[x];
  const bool tp = LB.rotv[xp].use_coeff && (int32_t)(rn ? LB.rotv[xp].base_coeff : LB.rotcoeff[x]) < 0;

  wl->ab[x] = xp;
  wl->tp[x] = tp;
  wl->used[xp] = true;
  wl->any_tp |= tp;
  any |= !tp;
 }

 if(!any)
  return;

 wl->uniform = !(wl->used[0] && wl->used[1]);

 for(p = 0; p < 2; p++)
 {
  /* With the coefficient's MSB selecting the parameter set, set B's
   * coefficient is read once per line. */
  const bool per_line = rn || !lr->WidePerDot || (EffRPMD == 2 && p == 1);
  const bool is_position = ((KTCTL[p] >> 2) & 0x3) == 3;

  if(!wl->used[p])
   continue;

  wl->rotv[p] = LB.rotv[p];
  WideRotGetLines(vdp2_line, p, wl->line[p]);

  if(!LB.rotv[p].use_coeff)
   continue;

  if(!per_line && wl->line[p][0].DKAx)
   wl->uniform = false;

  for(n = 0; n < 2; n++)
  {
   const struct WideRotLine* const l = &wl->line[p][n];
   const uint32_t step = per_line ? 0 : l->DKAx;
   const bool frac = ((step | LIB[vdp2_line].rv[p].DKAst) & 0x3FF) != 0;	/* Table position moves by fractions of an entry. */
   uint32_t accum = l->KA;

   for(x = 0; x <= rbg_w; x++, accum += step)
   {
    int32_t k;

    if(x && !step)
     k = wl->k[p][n][0];
    else
    {
     k = WideRotReadCoeff(lr, p, accum, per_line);

     if(frac && (accum & 0x3FF))
      k = WideRotMixCoeff(k, WideRotReadCoeff(lr, p, accum + 0x400, per_line), (accum & 0x3FF) / 1024.0, is_position);
    }

    wl->k[p][n][x] = k;
   }
  }
 }

 wl->draw = draw;
 wl->pix_base_or = pix_base_or;
 wl->prio_max = prio_max << (PIX_PRIO_SHIFT - PIX_PRIO_TEST_SHIFT);
 wl->sf_layer = rn ? 0 : 4;
 wl->win_layer = rn ? WINLAYER_NBG0 : WINLAYER_RBG0;
 wl->buf = rn ? (LB.nbg[0] + 8) : LB.rbg0;

 WideRot->act[WideRot->act_count++] = wl;
}

/* Has a coefficient take the place of what KTCTL says it does. */
static MDFN_FORCE_INLINE void WideRotApplyCoeff(const unsigned mode, const int64_t k, int64_t* const Xp, int64_t* const kx, int64_t* const ky)
{
 switch(mode)
 {
  case 0: *kx = *ky = k; break;
  case 1: *kx = k; break;
  case 2: *ky = k; break;
  case 3: *Xp = k * 4; break;
 }
}

/*
 * Map coordinates for the runs of output pixels, at q / den of the way from
 * this line to the next.  nh is the number of output pixels per original
 * pixel (before doubling for the high resolution modes).
 *
 * The first output row and column of an original pixel are where the VDP2
 * takes its one sample, so a layer that's not zoomed or turned comes out as
 * the original pixels, enlarged.  Without a coefficient table the same is
 * arranged for layers that are mirrored or turned by right angles, whose
 * samples go through the map backwards; with one, that would make the layer
 * jump as it turns.
 */
static MDFN_FORCE_INLINE void WideRotCoords(struct LineRenderer* const lr, struct WideRotLayer* const wl, const unsigned q, const unsigned den, const unsigned rbg_w, const unsigned nh)
{
 int64_t v[2][WR_COUNT];
 uint32_t* const ix = wl->ix[WideRot->cur];
 uint32_t* const iy = wl->iy[WideRot->cur];
 const double f = (double)q / den;
 unsigned p, c, x, n;

 for(p = 0; p < 2; p++)
 {
  const struct WideRotLine* const l = wl->line[p];

  if(!wl->used[p])
   continue;

  for(c = 0; c < WR_COUNT; c++)
   v[p][c] = l[0].v[c] + ((int64_t)l[1].v[c] - l[0].v[c]) * (int32_t)q / (int32_t)den;

  if(wl->rotv[p].use_coeff)
  {
   const bool is_position = ((KTCTL[p] >> 2) & 0x3) == 3;

   for(x = 0; x <= (wl->uniform ? 0 : rbg_w); x++)
    WideRot->krow[p][x] = WideRotMixCoeff(wl->k[p][0][x], wl->k[p][1][x], f, is_position);
  }
 }

 if(wl->uniform)
 {
  const unsigned up = wl->used[1];
  const int64_t* const vp = v[up];
  int64_t Xp = vp[WR_XP], kx = vp[WR_KX], ky = vp[WR_KY];
  int64_t u, w, du, dw;	/* .30 */

  if(wl->rotv[up].use_coeff)
   WideRotApplyCoeff((KTCTL[up] >> 2) & 0x3, WideRot->krow[up][0], &Xp, &kx, &ky);

  u = (Xp * 65536 + kx * vp[WR_XSP]) * 16;
  w = (vp[WR_YP] * 65536 + ky * vp[WR_YSP]) * 16;
  du = kx * vp[WR_DX] * 16 / (int32_t)nh;
  dw = ky * vp[WR_DY] * 16 / (int32_t)nh;

  if(!wl->rotv[up].use_coeff)
  {
   const struct WideRotLine* const l = wl->line[up];
   const int64_t dul = (((int64_t)l[1].v[WR_XP] - l[0].v[WR_XP]) * 65536 + kx * ((int64_t)l[1].v[WR_XSP] - l[0].v[WR_XSP])) * 16;
   const int64_t dwl = (((int64_t)l[1].v[WR_YP] - l[0].v[WR_YP]) * 65536 + ky * ((int64_t)l[1].v[WR_YSP] - l[0].v[WR_YSP])) * 16;

   u -= WideMin(0, du) * (int32_t)(nh - 1) + WideMin(0, dul) / (int32_t)den * (int32_t)(den - 1);
   w -= WideMin(0, dw) * (int32_t)(nh - 1) + WideMin(0, dwl) / (int32_t)den * (int32_t)(den - 1);
  }

  for(n = 0; n < WideRot->run_count; n++)
  {
   const unsigned bound = WideRot->runs[n][1];
   unsigned j = WideRot->runs[n][0];
   int64_t uj = u + du * j;
   int64_t wj = w + dw * j;

   for(; MDFN_LIKELY(j < bound); j++, uj += du, wj += dw)
   {
    ix[j] = (uint32_t)(uj >> 20) >> 10;
    iy[j] = (uint32_t)(wj >> 20) >> 10;
   }
  }
 }
 else
 {
  for(n = 0; n < WideRot->run_count; n++)
  {
   const unsigned bound = WideRot->runs[n][1];
   unsigned j = WideRot->runs[n][0];

   while(MDFN_LIKELY(j < bound))
   {
    const unsigned jx = j / nh;
    const unsigned jp = wl->ab[jx];
    const unsigned mode = (KTCTL[jp] >> 2) & 0x3;
    const bool use_coeff = wl->rotv[jp].use_coeff;
    const int64_t* const vp = v[jp];
    const int64_t xsp = vp[WR_XSP] + vp[WR_DX] * jx;
    const int64_t ysp = vp[WR_YSP] + vp[WR_DY] * jx;
    const int32_t s_bound = (int32_t)((nh < bound - jx * nh) ? nh : (bound - jx * nh));
    int32_t s = (int32_t)(j - jx * nh);
    int64_t Xp = vp[WR_XP], kx = vp[WR_KX], ky = vp[WR_KY];
    int64_t k = 0, dk = 0;

    if(use_coeff)
    {
     const int32_t k0 = WideRot->krow[jp][jx];
     const int32_t k1 = WideRot->krow[jp][jx + 1];

     k = k0;
     /* Same tests as in between lines. */
     dk = (WideRotMixCoeff(k0, k1, 1.0, mode == 3) == k0) ? 0 : ((int64_t)k1 - k0);
    }

    if(!dk)
    {
     int64_t u, w, du, dw;

     if(use_coeff)
      WideRotApplyCoeff(mode, k, &Xp, &kx, &ky);

     u = Xp * 65536 + kx * xsp;
     w = vp[WR_YP] * 65536 + ky * ysp;
     du = kx * vp[WR_DX];
     dw = ky * vp[WR_DY];

     for(; s < s_bound; s++, j++)
     {
      ix[j] = (uint32_t)((u + du * s / (int32_t)nh) >> 16) >> 10;
      iy[j] = (uint32_t)((w + dw * s / (int32_t)nh) >> 16) >> 10;
     }
    }
    else
    {
     for(; s < s_bound; s++, j++)
     {
      WideRotApplyCoeff(mode, k + dk * s / (int32_t)nh, &Xp, &kx, &ky);

      ix[j] = (uint32_t)((Xp * 65536 + kx * xsp + kx * vp[WR_DX] * s / (int32_t)nh) >> 16) >> 10;
      iy[j] = (uint32_t)((vp[WR_YP] * 65536 + ky * ysp + ky * vp[WR_DY] * s / (int32_t)nh) >> 16) >> 10;
     }
    }
   }
  }
 }
}

/* Entries that can't be seen are all the same. */
static INLINE uint64_t WideRotNormalize(const uint64_t pix)
{
 return ((uint32_t)pix & (0x7U << PIX_PRIO_SHIFT)) ? pix : 0;
}

/*
 * T_DrawRBG() for the runs of output pixels: map coordinates in, line buffer
 * entries out.  One function for each combination of color format etc., as
 * for DrawRBG[] and in the same order.
 */
#define T_DrawWideRBG_BODY(BMEN, BPP, ISRGB, IGNTP, PMODE, CCMODE)                                       \
{                                                                                                        \
 const uint32_t pix_base_or = wl->pix_base_or;                                                           \
 const uint32_t* const ixs = wl->ix[WideRot->cur];                                                       \
 const uint32_t* const iys = wl->iy[WideRot->cur];                                                       \
 const unsigned run_count = WideRot->run_count;                                                          \
 const bool uniform = wl->uniform;                                                                       \
 uint64_t* const row = wl->row;                                                                          \
 int16_t sfcode_lut[8];                                                                                  \
 unsigned p, n, j;                                                                                       \
                                                                                                         \
 MAKE_SFCODE_LUT(PMODE, CCMODE, wl->sf_layer, sfcode_lut);                                               \
                                                                                                         \
 for(p = 0; p < 2; p++)                                                                                  \
 {                                                                                                       \
  struct TileFetcher_Rot tf;	/* A local copy is quite a bit faster. */                                \
  uint32_t last_ix = ~0U, last_iy = ~0U;                                                                 \
  bool rot_tp = false;                                                                                   \
  uint64_t pix = 0;                                                                                      \
                                                                                                         \
  if(!wl->used[p])                                                                                       \
   continue;                                                                                             \
                                                                                                         \
  tf = wl->rotv[p].tf;                                                                                   \
                                                                                                         \
  for(n = 0; n < run_count; n++)                                                                         \
  {                                                                                                      \
   const unsigned bound = WideRot->runs[n][1];                                                           \
                                                                                                         \
   for(j = WideRot->runs[n][0]; MDFN_LIKELY(j < bound); j++)                                             \
   {                                                                                                     \
    const uint32_t ix = ixs[j];                                                                          \
    const uint32_t iy = iys[j];                                                                          \
                                                                                                         \
    if(!uniform && wl->p[j] != p)                                                                        \
     continue;                                                                                           \
                                                                                                         \
    if(ix != last_ix || iy != last_iy)                                                                   \
    {                                                                                                    \
     if(((ix ^ last_ix) >> 3) || iy != last_iy)                                                          \
      rot_tp = TF_ROT_FETCH(&tf, BPP, BMEN, ix, iy);                                                     \
                                                                                                         \
     MAKE_NBGRBG_PIX(pix, BMEN, BPP, ISRGB, IGNTP, PMODE, CCMODE, &tf, pix_base_or, sfcode_lut, ix, iy); \
     pix = rot_tp ? 0 : WideRotNormalize(pix);                                                           \
                                                                                                         \
     last_ix = ix;                                                                                       \
     last_iy = iy;                                                                                       \
    }                                                                                                    \
                                                                                                         \
    row[j] = pix;                                                                                        \
   }                                                                                                     \
  }                                                                                                      \
 }                                                                                                       \
}

#define T_DrawWideRBG_NAME(BMEN, CM, IGNTP, PMODE, CCMODE) \
 T_DrawWideRBG_##BMEN##_##CM##_##IGNTP##_##PMODE##_##CCMODE

#define DEFINE_T_DrawWideRBG(BMEN, CM, BPP, ISRGB, IGNTP, PMODE, CCMODE) \
 static void T_DrawWideRBG_NAME(BMEN, CM, IGNTP, PMODE, CCMODE)(struct LineRenderer* const lr, struct WideRotLayer* const wl) \
 T_DrawWideRBG_BODY(BMEN, BPP, ISRGB, IGNTP, PMODE, CCMODE)

#define DWRBG_ENUM_CC(M, BMEN, CM, BPP, ISRGB, IGNTP, PMODE) \
 M(BMEN, CM, BPP, ISRGB, IGNTP, PMODE, 0)                    \
 M(BMEN, CM, BPP, ISRGB, IGNTP, PMODE, 1)                    \
 M(BMEN, CM, BPP, ISRGB, IGNTP, PMODE, 2)                    \
 M(BMEN, CM, BPP, ISRGB, IGNTP, PMODE, 3)

#define DWRBG_ENUM_PM(M, BMEN, CM, BPP, ISRGB, IGNTP) \
 M(BMEN, CM, BPP, ISRGB, IGNTP, 0)                    \
 M(BMEN, CM, BPP, ISRGB, IGNTP, 1)                    \
 M(BMEN, CM, BPP, ISRGB, IGNTP, 2)

#define DWRBG_ENUM_IG(M, BMEN, CM, BPP, ISRGB) \
 M(BMEN, CM, BPP, ISRGB, 0)                    \
 M(BMEN, CM, BPP, ISRGB, 1)

#define DWRBG_ENUM_CM(M, BMEN) \
 M(BMEN, 0, 4,  0)             \
 M(BMEN, 1, 8,  0)             \
 M(BMEN, 2, 16, 0)             \
 M(BMEN, 3, 16, 1)             \
 M(BMEN, 4, 32, 1)

#define DWRBG_FN_AT_PM(BMEN, CM, BPP, ISRGB, IGNTP, PMODE) DWRBG_ENUM_CC(DEFINE_T_DrawWideRBG, BMEN, CM, BPP, ISRGB, IGNTP, PMODE)
#define DWRBG_FN_AT_IG(BMEN, CM, BPP, ISRGB, IGNTP)        DWRBG_ENUM_PM(DWRBG_FN_AT_PM, BMEN, CM, BPP, ISRGB, IGNTP)
#define DWRBG_FN_AT_CM(BMEN, CM, BPP, ISRGB)               DWRBG_ENUM_IG(DWRBG_FN_AT_IG, BMEN, CM, BPP, ISRGB)

DWRBG_ENUM_CM(DWRBG_FN_AT_CM, 0)
DWRBG_ENUM_CM(DWRBG_FN_AT_CM, 1)

#define DWRBG_TBL_AT_CC(BMEN, CM, BPP, ISRGB, IGNTP, PMODE, CCMODE) T_DrawWideRBG_NAME(BMEN, CM, IGNTP, PMODE, CCMODE),
#define DWRBG_TBL_AT_PM(BMEN, CM, BPP, ISRGB, IGNTP, PMODE) { DWRBG_ENUM_CC(DWRBG_TBL_AT_CC, BMEN, CM, BPP, ISRGB, IGNTP, PMODE) },
#define DWRBG_TBL_AT_IG(BMEN, CM, BPP, ISRGB, IGNTP)        { DWRBG_ENUM_PM(DWRBG_TBL_AT_PM, BMEN, CM, BPP, ISRGB, IGNTP) },
#define DWRBG_TBL_AT_CM(BMEN, CM, BPP, ISRGB)               { DWRBG_ENUM_IG(DWRBG_TBL_AT_IG, BMEN, CM, BPP, ISRGB) },

static void (*const DrawWideRBG[2 /*bitmap enable*/][5 /*col mode*/][2 /*igntp*/][3 /*priomode*/][4 /*ccmode*/])(struct LineRenderer* const lr, struct WideRotLayer* const wl) =
{
 { DWRBG_ENUM_CM(DWRBG_TBL_AT_CM, 0) },
 { DWRBG_ENUM_CM(DWRBG_TBL_AT_CM, 1) }
};

#undef DWRBG_TBL_AT_CM
#undef DWRBG_TBL_AT_IG
#undef DWRBG_TBL_AT_PM
#undef DWRBG_TBL_AT_CC
#undef DWRBG_FN_AT_CM
#undef DWRBG_FN_AT_IG
#undef DWRBG_FN_AT_PM
#undef DWRBG_ENUM_CM
#undef DWRBG_ENUM_IG
#undef DWRBG_ENUM_PM
#undef DWRBG_ENUM_CC
#undef DEFINE_T_DrawWideRBG
#undef T_DrawWideRBG_NAME
#undef T_DrawWideRBG_BODY

/*
 * Can the rotation layers make a difference to the picture at original pixel
 * i, with this sprite pixel?  Not where something opaque that's not blended
 * is above them, or where they're not displayed.
 */
static INLINE bool WideRotVisible(struct LineRenderer* const lr, const unsigned i, const uint64_t spr)
{
 const uint8_t spr_prio = (uint8_t)(spr >> PIX_PRIO_TEST_SHIFT);
 const unsigned sw = WideRot->wide_sw ? (unsigned)((spr >> PIX_SWBIT_SHIFT) & 1) : WideRot->sw[i];
 uint32_t shown = 0;
 unsigned a;

 for(a = 0; a < WideRot->act_count; a++)
  shown |= (uint32_t)WideRot->act[a]->win[i][sw];

 if(!shown)
  return false;

 if(spr_prio >= WideRot->top_prio[i])
  return spr_prio < WideRot->prio_max || (spr & ((1U << PIX_CCE_SHIFT) | (1U << PIX_DOSHAD_SHIFT)));

 return !WideRot->top_hides[i];
}

/*
 * Before the rows of a line are mixed, while the line buffers still have the
 * original resolution line: find the original pixels where the rotation
 * layers can make a difference.
 */
static void WideRotPrepareMix(struct LineRenderer* const lr, const unsigned w, const bool rbgdualen)
{
 const unsigned hr = (HRes & 0x2) >> 1;
 bool nbg_shown[4];	/* Other scroll layers in the mix. */
 unsigned a, i, n, x;

 for(n = 0; n < 4; n++)
  nbg_shown[n] = !rbgdualen && ((BGON >> n) & 1);

 /* The external screen takes NBG1's place without N1ON, too. */
 if(!rbgdualen && ExBGEnable)
  nbg_shown[1] = true;

 if(BGON & 0x20)
  nbg_shown[0] = true;	/* RBG1, unless: */

 WideRot->prio_max = 0;

 for(a = 0; a < WideRot->act_count; a++)
 {
  struct WideRotLayer* const wl = WideRot->act[a];

  if(wl->win_layer == WINLAYER_NBG0)
   nbg_shown[0] = false;

  if(wl->prio_max > WideRot->prio_max)
   WideRot->prio_max = wl->prio_max;

  MakeWinMasks(lr, wl->win_layer, w, wl->win);

  for(i = 0; i < w; i++)
   wl->ref[i] = WideRotNormalize(wl->buf[i]);

  if(!wl->uniform)
  {
   const unsigned nh = OutScale << hr;

   for(x = 0; x < (w >> hr); x++)
    memset(&wl->p[x * nh], wl->ab[x], nh);
  }

  if(wl->any_tp)
  {
   for(i = 0; i < w; i++)
   {
    if(wl->tp[i >> hr])
    {
     wl->win[i][0] &= ~(uint64_t)0xFFFFFFFF;
     wl->win[i][1] &= ~(uint64_t)0xFFFFFFFF;
    }
   }
  }
 }

 /* The sprite window's effect on the other layers is worked out at the
  * original resolution.  If one of them depends on it too, it's likely to be
  * shown where the rotation layer isn't, and the edges have to match. */
 WideRot->wide_sw = true;
 for(n = 0; n < 4; n++)
 {
  if(nbg_shown[n] && (WinControl[WINLAYER_NBG0 + n] & 0x20))
   WideRot->wide_sw = false;
 }

 for(i = 0; i < w; i++)
 {
  const uint64_t spr = LB.spr[i];
  uint64_t top = 0;
  uint8_t top_prio = 0;

  WideRot->sw[i] = (uint8_t)((spr >> PIX_SWBIT_SHIFT) & 1);

  for(n = 4; n--; )
  {
   uint64_t pix;
   uint8_t prio;

   if(!nbg_shown[n])
    continue;

   pix = (LB.nbg[n] + 8)[i];
   prio = (uint8_t)(pix >> PIX_PRIO_TEST_SHIFT);

   if(prio >= top_prio)
   {
    top = pix;
    top_prio = prio;
   }
  }

  WideRot->top_prio[i] = top_prio;
  WideRot->top_hides[i] = (top_prio > WideRot->prio_max) && !(top & (1U << PIX_CCE_SHIFT));
  WideRot->vis[i] = WideRotVisible(lr, i, spr);

  /* As for a row with the original resolution line's sprite data. */
  WideRot->same[i] = true;
  WideRot->need[i] = WideRot->vis[i];
  WideRot->keep[i] = true;
  WideRot->drawn[i] = false;
 }
}

/* Adds output pixels [j0, j0 + os) to the runs. */
static MDFN_FORCE_INLINE void WideRotAddRun(struct WideRotState* const wr, const unsigned j0, const unsigned os)
{
 const unsigned rc = wr->run_count;

 if(rc && wr->runs[rc - 1][1] == j0)
  wr->runs[rc - 1][1] = (uint16_t)(j0 + os);
 else
 {
  wr->runs[rc][0] = (uint16_t)j0;
  wr->runs[rc][1] = (uint16_t)(j0 + os);
  wr->run_count = rc + 1;
 }
}

/* From bits by word of the row, to bits by output pixel of original pixel
 * i. */
static MDFN_FORCE_INLINE uint32_t WidePixBits(const uint16_t* const word_bits, const unsigned i, const unsigned os, const unsigned hr)
{
 const unsigned x0 = (i * os) >> hr;
 const uint32_t wb = (word_bits[x0 >> 4] | ((uint32_t)word_bits[(x0 >> 4) + 1] << 16)) >> (x0 & 0xF);
 uint32_t ret = 0;
 unsigned s;

 if(!hr)
  return wb & ((1U << os) - 1);

 for(s = 0; s < os; s++)
  ret |= ((wb >> (((i * os + s) >> 1) - x0)) & 1) << s;

 return ret;
}

/* Which of original pixel i's output pixels, past the first, have the sprite
 * word of the one to the left. */
static MDFN_FORCE_INLINE uint32_t WideLeftSame(const struct WideRotState* const wr, const unsigned i, const unsigned os, const unsigned hr)
{
 uint32_t ret = ~WidePixBits(wr->left_diff, i, os, hr);

 if(hr)	/* Two output pixels for each word. */
  ret |= ((i * os) & 1) ? 0x55 : 0xAA;

 return ret & ~(uint32_t)1;
}

/*
 * Of original pixel i's output pixels, those in changed are different from
 * the last row's; lists those of them that are in listed, and gives the
 * others the 1x line's mixed pixel.  again: same as the pixel to the left.
 * k, dc: entries and repeats listed so far.
 */
static MDFN_FORCE_INLINE void WideRotPut(struct LineRenderer* const lr, const uint16_t* const src, const uint32_t m1, const unsigned i,
                                         const uint32_t changed, uint32_t listed, uint32_t again,
                                         unsigned* const k, unsigned* const dc, const unsigned os, const unsigned hr)
{
 const unsigned j0 = i * os;

 listed &= changed;
 again &= listed << 1;

 WideFill(&WideRowPix[j0], changed & ~listed, m1, os);

 for(; listed; listed &= listed - 1)
 {
  const unsigned s = (unsigned)compat_ctz(listed);
  const unsigned rep = (again >> s) & 1;

  WideComp.word[*k] = src ? src[(j0 + s) >> hr] : 0;
  WideComp.i[*k] = (uint16_t)i;
  WideComp.j[*k] = (uint16_t)(j0 + s);
  *k += rep ^ 1;

  WideComp.dup_j[*dc] = (uint16_t)(j0 + s);
  WideComp.dup_m[*dc] = (uint16_t)(*k - 1);
  *dc += rep;
 }
}

/*
 * WideGather() for lines with enlarged rotation layers: draws them for the
 * output pixels of the row that need it, and lists the pixels to mix.  acts:
 * number of active layers.  src may be NULL, for the original resolution
 * line's sprite data.  mrow: see the mesh mixing in DrawLineWide().
 *
 * A mixed pixel depends only on its place in the line, its sprite word and
 * the layers' entries, and those only on their map coordinates.  So what's
 * the same as in the last row is left alone.
 *
 * What becomes of a pixel changes from one to the next in much of the
 * picture, too irregularly for branches to be predicted, hence the counters.
 */
static MDFN_FORCE_INLINE unsigned WideRotGatherBody(struct LineRenderer* const lr, const uint16_t* const src, const uint16_t* const mrow,
                                                    const uint32_t* const mixed1x, const unsigned w, const unsigned q, const unsigned den,
                                                    const unsigned os, const unsigned hr, const unsigned acts)
{
 struct WideRotState* const wr = WideRot;
 const uint32_t all = (1U << os) - 1;
 unsigned cell_count = 0;
 unsigned k = 0;
 unsigned dc = 0;
 uint32_t any_diff = 0;
 unsigned i, a, c, s, x;

 if(src)
 {
  const unsigned sw = (w * os) >> hr;	/* Always a multiple of 16. */

  for(x = 0; x < sw; x += 16)
   any_diff |= wr->last_diff[x >> 4] = (uint16_t)WideDiff16(&src[x], &WideRowWord[x]);

  if(any_diff)
  {
   memcpy(WideRowWord, src, sw * sizeof(uint16_t));

   for(x = 0; x < sw; x += 16)
   {
    wr->ref_diff[x >> 4] = (uint16_t)WideDiff16(&WideRowWord[x], &WideRefWord[x]);
    wr->left_diff[x >> 4] = (uint16_t)(x ? WideDiff16(&WideRowWord[x], &WideRowWord[x - 1]) : (WideDiff16(&WideRowWord[1], &WideRowWord[0]) << 1));
   }
  }
 }

 /* Where the sprite data isn't the last row's, find out if the layers can
  * make a difference with it.  Most of what's not the original resolution
  * line's is detail in textures, which hides the layers as well as that
  * does. */
 if(any_diff)
 {
  unsigned ac = 0;

  for(i = 0; i < w; i++)
  {
   uint32_t ref_diff, look;

   if(!WidePixBits(wr->last_diff, i, os, hr))
    continue;

   ref_diff = WidePixBits(wr->ref_diff, i, os, hr);

   wr->same[i] = !ref_diff;
   wr->need[i] = (ref_diff != all) & wr->vis[i];

   for(look = ref_diff & ~WideLeftSame(wr, i, os, hr); look; look &= look - 1)
   {
    WideComp.word[ac] = src[(i * os + (unsigned)compat_ctz(look)) >> hr];
    WideComp.i[ac] = (uint16_t)i;
    ac++;
   }
  }

  if(ac)
  {
   DrawSpriteData[0][(SDCTL >> 8) & 0x1][SPCTL_Low](lr, WideComp.word, false, ac);

   for(a = 0; a < ac; a++)
   {
    i = WideComp.i[a];
    wr->need[i] |= WideRotVisible(lr, i, LB.spr[a] & WideWinMask[i][(LB.spr[a] >> PIX_SWBIT_SHIFT) & 1]);
   }
  }
 }

 /* List what to mix where the layers don't matter, and where they do, find
  * out what to draw. */
 wr->run_count = 0;

 for(i = 0; i < w; i++)
 {
  const unsigned j0 = i * os;
  /* The layers are needed for all pixels of meshes, whatever this one's
   * sprite data is. */
  const bool need = wr->need[i] || (mrow && (mrow[(j0 >> hr) >> 4] | mrow[((j0 + os - 1) >> hr) >> 4]));
  const uint32_t diff = any_diff ? WidePixBits(wr->last_diff, i, os, hr) : 0;

  if(need)
  {
   WideRotAddRun(wr, j0, os);
   wr->cells[cell_count] = (uint16_t)i;
   wr->cell_diff[cell_count] = (uint8_t)(wr->drawn[i] ? diff : all);
   cell_count++;
  }
  else if(diff || !wr->keep[i])
  {
   for(a = 0; a < acts; a++)
    memset(&wr->act[a]->row[j0], 0, os * sizeof(uint64_t));

   if(wr->same[i])
    WideRotPut(lr, src, mixed1x[i], i, wr->keep[i] ? diff : all, 0, 0, &k, &dc, os, hr);
   else
    WideRotPut(lr, src, mixed1x[i], i, wr->keep[i] ? diff : all, WidePixBits(wr->ref_diff, i, os, hr), WideLeftSame(wr, i, os, hr), &k, &dc, os, hr);
  }
  wr->keep[i] = !need;
  wr->drawn[i] = need;
 }

 if(cell_count)
 {
  unsigned nc = 0;

  wr->cur ^= 1;

  for(a = 0; a < acts; a++)
   WideRotCoords(lr, wr->act[a], q, den, w >> hr, os << hr);

  wr->run_count = 0;

  for(c = 0; c < cell_count; c++)
  {
   const uint32_t diff = wr->cell_diff[c];
   const unsigned j0 = wr->cells[c] * os;
   uint32_t moved = 0;
   bool draw;

   for(a = 0; a < acts; a++)
   {
    const struct WideRotLayer* const wl = wr->act[a];

    for(s = 0; s < os; s++)
     moved |= (wl->ix[0][j0 + s] ^ wl->ix[1][j0 + s]) | (wl->iy[0][j0 + s] ^ wl->iy[1][j0 + s]);
   }

   draw = moved || diff == all;

   if(!draw && !diff)
    continue;

   if(draw)
   {
    for(a = 0; a < acts; a++)
     memcpy(&wr->act[a]->before[j0], &wr->act[a]->row[j0], os * sizeof(uint64_t));

    WideRotAddRun(wr, j0, os);
   }

   wr->cells[nc] = wr->cells[c];
   wr->cell_diff[nc] = (uint8_t)diff;
   wr->cell_drawn[nc] = draw;
   nc++;
  }
  cell_count = nc;

  for(a = 0; a < acts; a++)
   wr->act[a]->draw(lr, wr->act[a]);
 }

 for(c = 0; c < cell_count; c++)
 {
  const unsigned ci = wr->cells[c];
  const unsigned j0 = ci * os;
  uint32_t changed = wr->cell_diff[c];
  uint32_t again = ~(uint32_t)1;
  uint32_t listed = 0;

  for(a = 0; a < acts; a++)
  {
   const struct WideRotLayer* const wl = wr->act[a];
   const uint64_t* const row = &wl->row[j0];
   const uint64_t win = wl->win[ci][wr->sw[ci]];

   /* The row's entries are normalized, and the windows take away either all
    * of the lower half, or nothing of the priority. */
   listed |= ~WideEqualMasked(row, (uint32_t)win ? win : 0, wl->ref[ci], os);
   again &= WideEqual(row + 1, row, os) << 1;

   if(wr->cell_drawn[c])
    changed |= ~WideEqual(row, &wl->before[j0], os);
  }

  if(!wr->vis[ci])
   listed = 0;

  if(!wr->same[ci])
  {
   listed |= WidePixBits(wr->ref_diff, ci, os, hr);
   again &= WideLeftSame(wr, ci, os, hr);
  }

  WideRotPut(lr, src, mixed1x[ci], ci, changed & all, listed, again, &k, &dc, os, hr);
 }

 WideComp.dup_count = dc;

 return k;
}

#define WIDE_ROT_GATHER_NAME(OS, HR, ACTS) WideRotGather_##OS##_##HR##_##ACTS
#define DEFINE_WIDE_ROT_GATHER(OS, HR, ACTS)                                                                                                      \
 static unsigned WIDE_ROT_GATHER_NAME(OS, HR, ACTS)(struct LineRenderer* const lr, const uint16_t* const src, const uint16_t* const mrow,         \
                                                    const uint32_t* const mixed1x, const unsigned w, const unsigned q, const unsigned den)        \
 {                                                                                                                                                \
  return WideRotGatherBody(lr, src, mrow, mixed1x, w, q, den, OS, HR, ACTS);                                                                      \
 }
#define DEFINE_WIDE_ROT_GATHERS(OS) \
 DEFINE_WIDE_ROT_GATHER(OS, 0, 1) DEFINE_WIDE_ROT_GATHER(OS, 0, 2) \
 DEFINE_WIDE_ROT_GATHER(OS, 1, 1) DEFINE_WIDE_ROT_GATHER(OS, 1, 2)
#define WIDE_ROT_GATHERS(OS) \
 { { WIDE_ROT_GATHER_NAME(OS, 0, 1), WIDE_ROT_GATHER_NAME(OS, 0, 2) }, { WIDE_ROT_GATHER_NAME(OS, 1, 1), WIDE_ROT_GATHER_NAME(OS, 1, 2) } }

DEFINE_WIDE_ROT_GATHERS(2)
DEFINE_WIDE_ROT_GATHERS(3)
DEFINE_WIDE_ROT_GATHERS(4)
DEFINE_WIDE_ROT_GATHERS(5)
DEFINE_WIDE_ROT_GATHERS(6)
DEFINE_WIDE_ROT_GATHERS(7)
DEFINE_WIDE_ROT_GATHERS(8)

/* [OutScale - 2][704-wide mode][active layers - 1] */
static unsigned (*const WideRotGatherTab[OUT_SCALE_MAX - 1][2][2])(struct LineRenderer* const lr, const uint16_t* const src, const uint16_t* const mrow,
                                                                   const uint32_t* const mixed1x, const unsigned w, const unsigned q, const unsigned den) =
{
 WIDE_ROT_GATHERS(2),
 WIDE_ROT_GATHERS(3),
 WIDE_ROT_GATHERS(4),
 WIDE_ROT_GATHERS(5),
 WIDE_ROT_GATHERS(6),
 WIDE_ROT_GATHERS(7),
 WIDE_ROT_GATHERS(8)
};

#undef WIDE_ROT_GATHERS
#undef DEFINE_WIDE_ROT_GATHERS
#undef DEFINE_WIDE_ROT_GATHER
#undef WIDE_ROT_GATHER_NAME

/* WideBrute: the layers drawn for the whole row; WideGatherAll() lists all
 * of it. */
static void WideRotDrawAll(struct LineRenderer* const lr, const unsigned w, const unsigned q, const unsigned den, const unsigned os, const unsigned hr)
{
 unsigned a;

 WideRot->run_count = 0;
 WideRotAddRun(WideRot, 0, w * os);
 WideRot->cur ^= 1;

 for(a = 0; a < WideRot->act_count; a++)
 {
  WideRotCoords(lr, WideRot->act[a], q, den, w >> hr, os << hr);
  WideRot->act[a]->draw(lr, WideRot->act[a]);
 }
}

/* Puts the rotation layers' entries for the first count pixels in WideComp
 * into the line buffers, with the windows applied.  Call with the sprite
 * entries in place. */
static void WideRotPutPix(struct LineRenderer* const lr, const unsigned count)
{
 unsigned a, m;

 for(a = 0; a < WideRot->act_count; a++)
 {
  const struct WideRotLayer* const wl = WideRot->act[a];

  for(m = 0; m < count; m++)
  {
   const unsigned i = WideComp.i[m];

   wl->buf[m] = wl->row[WideComp.j[m]] & wl->win[i][WideRot->wide_sw ? (unsigned)((LB.spr[m] >> PIX_SWBIT_SHIFT) & 1) : WideRot->sw[i]];
  }
 }
}

static INLINE bool WideRotSamePix(struct LineRenderer* const lr, const unsigned j0, const unsigned j1)
{
 bool same = true;
 unsigned a;

 for(a = 0; a < WideRot->act_count; a++)
  same &= (WideRot->act[a]->row[j0] == WideRot->act[a]->row[j1]);

 return same;
}
