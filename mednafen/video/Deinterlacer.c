/* Mednafen - Multi-system Emulator
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#include <stdlib.h>
#include <string.h>

#include "../mednafen-types.h"
#include <boolean.h>

#include "surface.h"
#include "Deinterlacer.h"

/*
 * Saturn-specific notes:
 *
 *   The Saturn VDP2 renderer always writes at native resolution
 *   directly into the libretro surface, so the "upscale shift"
 *   value (s) that the PSX deinterlacer carries to handle PSX's
 *   internal upscaler is hard-coded to 0 here. Every `<< s` in
 *   the port below becomes `<< 0` (no-op), every `1u << s` becomes
 *   1, every `(... << s) * pitch_pix` becomes `... * pitch_pix`.
 *   The structure is preserved unchanged so future upstream merges
 *   from beetle-psx-libretro stay mechanical: only the `s` source
 *   would need replacement to add upscaling support.
 */
#define SATURN_UPSCALE_SHIFT 0

/* Lines of a frame, the most Deinterlacer_ProcessRows() handles. */
#define MAX_PROCESS_LINES 576

/*
 * Layout the deinterlacer assumes:
 *
 *   - The surface holds an interlaced framebuffer where the GPU just
 *     wrote one field's row blocks.  At upscale shift s, each native
 *     scanline takes up `1 << s` consecutive rows in the surface.
 *   - For a frame's field f, this-field row blocks are at native
 *     line indices `f, f+2, f+4, ..., f + 2*(field_h - 1)`; the
 *     opposite field's row blocks (at f^1, f^1+2, ...) still hold
 *     the previous Process() call's data because nothing has
 *     overwritten them.
 *   - DisplayRect.h is the total interlaced height in native lines,
 *     i.e. 2 * field_h.  DisplayRect.y is the top native line.
 *     DisplayRect.x is normally 0; non-zero values come up only
 *     after an inter-field horizontal-resolution change and are
 *     handled by the XReposition path in WEAVE.
 *   - LineWidths[k] holds the active width (in native pixels) for
 *     native line k as written by the GPU.  The deinterlacer used
 *     to write this array but the libretro frontend only reads
 *     LineWidths[0]; we no longer touch it here at all.
 */

void Deinterlacer_Init(Deinterlacer *d)
{
   /* Every pointer NULL, every count 0, no history. */
   memset(d, 0, sizeof(*d));
   d->DeintType = DEINT_WEAVE;
}

static void mad_release(Deinterlacer *d)
{
   free(d->MadHist[0]);
   free(d->MadHist[1]);
   free(d->MadScratch);
   d->MadHist[0] = d->MadHist[1] = NULL;
   d->MadScratch = NULL;
   d->MadCapPix = 0;
   d->MadW = d->MadH = d->MadScratchW = 0;
   d->MadIdx = 0;
   d->MadFramesValid = 0;
}

static void ad_release(Deinterlacer *d)
{
   unsigned i;
   for (i = 0; i < 2; i++)
   {
      free(d->AdPix[i]);
      free(d->AdW[i]);
      free(d->AdChg[i]);
      d->AdPix[i] = NULL;
      d->AdW[i]   = NULL;
      d->AdChg[i] = NULL;
   }
   free(d->AdLineMask);
   d->AdLineMask  = NULL;
   d->AdCapW      = 0;
   d->AdCapLines  = 0;
   d->AdMStride   = 0;
   d->AdHistCount = 0;
}

void Deinterlacer_Cleanup(Deinterlacer *d)
{
   if (!d)
      return;
   mad_release(d);
   ad_release(d);
}

void Deinterlacer_SetType(Deinterlacer *d, unsigned dt)
{
   if (d->DeintType != dt)
   {
      d->DeintType  = dt;
      d->StateValid = false;
   }
}

unsigned Deinterlacer_GetType(const Deinterlacer *d)
{
   return d->DeintType;
}

void Deinterlacer_ClearState(Deinterlacer *d)
{
   d->StateValid  = false;
   d->PrevDRect_h = 0;
   d->PrevDRect_x = 0;
   d->AdHistCount = 0;
}

/*
 * Per-mode inner loops.  Each one runs `field_h` iterations and
 * reads/writes upscaled row blocks.  pitch_pix is the surface pitch
 * in pixels, up = 1 << s, copy_pix = surface_w << s if you want to
 * copy padding too, but we use the active native width from
 * LineWidths to avoid clobbering the opposite field's pixels past
 * the active area (matters for BOB/BOB_OFFSET when WEAVE is the
 * "fallback" recovery path users may switch to mid-frame).
 *
 * BOB writes are destructive to opposite-field data anyway (the
 * dest_block IS one of the row-block stripes the next frame's
 * GPU will use), but we still bound to the active width so the
 * far-right padding in the surface stays at whatever the GPU left
 * there.  Cheap insurance against future width-change shenanigans.
 */
/* Row of @surface for scanout line @native, or NULL when the surface
 * does not hold it: a frontend-lent window is only the shown part of
 * the rect, so a row outside it is skipped as a destination and
 * blacked as a source. */
static INLINE uint32_t *deint_row(MDFN_Surface *surface, int32_t native)
{
   const int32_t r = (native >> surface->fold) - surface->y0;
   if ((uint32_t)r >= (uint32_t)surface->h)
      return NULL;
   return surface->pixels + (size_t)r * surface->pitchinpix;
}

/* Rows @src_native to @dst_native over the row block of up << s lines,
 * @copy_pix wide from @x; a destination the surface lacks is skipped,
 * a source it lacks blacks the destination. */
static INLINE void deint_copy_rows(MDFN_Surface *surface,
      int32_t src_native, int32_t dst_native, int32_t x,
      size_t copy_pix, unsigned s)
{
   const unsigned  up   = 1u << s;
   const int32_t   pp   = surface->pitchinpix;
   uint32_t       *dst  = deint_row(surface, dst_native << s);
   const uint32_t *src  = deint_row(surface, src_native << s);
   unsigned u;

   if (!dst || src == dst)
      return;
   if ((int32_t)copy_pix > surface->w - x)
      copy_pix = (size_t)(surface->w - x);
   for (u = 0; u < up; u++)
   {
      uint32_t *d = dst + (size_t)u * pp + x;
      if (src)
         memcpy(d, src + (size_t)u * pp + x, copy_pix * sizeof(uint32_t));
      else
         memset(d, 0, copy_pix * sizeof(uint32_t));
   }
}

/* The field's lines packed into consecutive rows from half the
 * rect's origin, where the half-height frame is read from. */
static void deint_bob(MDFN_Surface *surface,
      const MDFN_Rect *DisplayRect, const int32_t *LineWidths,
      bool field, unsigned s)
{
   const int32_t  field_h = DisplayRect->h / 2;
   const int32_t  dy      = DisplayRect->y;
   int32_t        k;

   for (k = 0; k < field_h; k++)
   {
      const int32_t src_native = (k * 2) + (int32_t)field + dy;
      deint_copy_rows(surface, src_native, k + (dy >> 1), DisplayRect->x,
            (size_t)LineWidths[src_native] << s, s);
   }
}

static void deint_bob_offset(MDFN_Surface *surface,
      const MDFN_Rect *DisplayRect, const int32_t *LineWidths,
      bool field, unsigned s)
{
   const int32_t  field_h = DisplayRect->h / 2;
   const int32_t  dy      = DisplayRect->y;
   const int32_t  rect_end_native = dy + DisplayRect->h;
   int32_t        k;

   /*
    * For y=0 on the second field (field == true) only, the row block
    * two native lines above the first destination is from the
    * previous-previous frame and would show as stale.  Black it out
    * before the main loop runs; doing this once outside the loop
    * avoids the per-iteration `if (k == 0 && field)` branch.
    */
   if (field)
   {
      const int32_t  first_dly  = (int32_t)field + 1 + dy;        /* k=0 dly */
      const int32_t  blank_line = first_dly - 2;
      if (blank_line >= 0)
      {
         const size_t copy_pix = (size_t)LineWidths[(int32_t)field + dy] << s;
         uint32_t    *dst      = deint_row(surface, blank_line << s);
         if (dst)
         {
            const unsigned up = 1u << s;
            unsigned u;
            size_t   n = copy_pix;
            if ((int32_t)n > surface->w)
               n = (size_t)surface->w;
            for (u = 0; u < up; u++)
               memset(dst + (size_t)u * surface->pitchinpix, 0, n * sizeof(uint32_t));
         }
      }
   }

   for (k = 0; k < field_h; k++)
   {
      const int32_t src_native = (k * 2) + (int32_t)field + dy;
      const int32_t dly        = (k * 2) + (int32_t)field + 1 + dy;

      if (dly >= rect_end_native)
         continue;
      deint_copy_rows(surface, src_native, dly, DisplayRect->x,
            (size_t)LineWidths[src_native] << s, s);
   }
}

/*
 * WEAVE in-place handler.
 *
 * The "happy path" is to do nothing at all - the surface already has
 * both fields' row blocks (this frame's just-written field plus the
 * previous frame's opposite field).  WEAVE is genuinely a no-op in
 * that case.
 *
 * The exception is XReposition: when the previous field had a wider
 * active area than the current field and was offset by a non-zero
 * DisplayRect.x, the leftover pixels at the right edge of the
 * previous-field row blocks would extend beyond where the current
 * field's content ends, and the surface presented to libretro would
 * have a horizontally misaligned previous-field stripe.  In that
 * case we shift the current field's row blocks left so their x=0
 * lines up with the previous field's x=0; the caller (libretro.c)
 * then resets DisplayRect.x to 0 so both fields are presented from
 * the same origin.
 *
 * Returns whether WEAVE was usable (state valid + height match).
 * On the no-state-yet first call, the surface still contains
 * whatever was there before (typically zeroed by alloc_surface);
 * that's a one-frame visual transient, not a correctness problem.
 */
static bool deint_weave(Deinterlacer *d, uint32_t *pixels, int32_t pitch_pix,
      MDFN_Rect *DisplayRect, const int32_t *LineWidths,
      bool field, unsigned s)
{
   const bool weave_good = (d->StateValid && d->PrevDRect_h == DisplayRect->h);
   const int32_t XReposition = (weave_good && DisplayRect->x > d->PrevDRect_x)
      ? DisplayRect->x : 0;

   if (XReposition)
   {
      const unsigned up      = 1u << s;
      const int32_t  field_h = DisplayRect->h / 2;
      const int32_t  dy      = DisplayRect->y;
      const size_t   shift_pix = (size_t)XReposition << s;
      int32_t        k;

      for (k = 0; k < field_h; k++)
      {
         const int32_t  src_native = (k * 2) + (int32_t)field + dy;
         const size_t   copy_pix   = (size_t)LineWidths[src_native] << s;
         uint32_t      *base       = pixels + (size_t)(src_native << s) * pitch_pix;
         unsigned u;
         for (u = 0; u < up; u++)
         {
            uint32_t *row = base + (size_t)u * pitch_pix;
            memmove(row, row + shift_pix, copy_pix * sizeof(uint32_t));
         }
      }
      DisplayRect->x = 0;
   }

   return weave_good;
}

/* ====================================================================
 * FastMAD (Motion Adaptive Deinterlacing)
 *
 * Backported from beetle-psx-libretro's mednafen/video/Deinterlacer.c,
 * which in turn ported PCSX2's CPU FastMAD in
 * pcsx2/GS/Renderers/SW/GSDeviceSW.cpp -- itself a CPU port of
 * interlace.glsl's ps_main3 + ps_main4 (MAD_BUFFER / MAD_RECONSTRUCT
 * shader passes).
 *
 * Algorithm (one Deinterlacer_Process call):
 *
 *   For each row of opposite-field parity in the output:
 *     - top/bottom edge       -> weave with whatever is already
 *                                in surface[y] (= previous call's
 *                                MAD output, approximating last
 *                                field's content).
 *     - interior              -> per-native-pixel motion test
 *                                between current frame and a
 *                                snapshot from 2 calls ago.  If
 *                                any of three vertically-adjacent
 *                                pixels exceeds the sensitivity
 *                                threshold in any RGB channel ->
 *                                interpolate (hn+ln)/2.  Else
 *                                weave (keep cn).
 *
 *   After processing, snapshot the surface at native resolution
 *   into the currently-active history bank, then toggle the bank
 *   pointer.  Next call reads from the OTHER bank which by that
 *   point holds 2-call-old state.
 *
 * Memory:
 *   2 banks * w_native * h_native * 4 bytes, allocated by
 *   Deinterlacer_Reserve for the largest picture (3.2 MB for PAL
 *   480i, 704x576; N times that for each sub-row's deinterlacer at an
 *   enlarged output scale N, whose rows are N times as wide).  A
 *   picture larger than what was reserved falls through to weave
 *   behaviour.
 *
 * Warmup:
 *   The first MAD_WARMUP calls after a change of geometry skip the
 *   reconstruction pass; visible result is plain weave for ~67 ms
 *   at 60 Hz.  This avoids the brief "everything looks like
 *   motion" softening when history is still zero-filled.
 *
 * Upscaling:
 *   Saturn's VDP2 SW renderer writes at native resolution; the
 *   upscale shift `s` reaches us as 0 from Process via
 *   SATURN_UPSCALE_SHIFT, so `upscale == 1` is always taken in
 *   the branches below.  Structure preserved from upstream to
 *   keep merges mechanical.
 *
 * SSE2 codepath in the inner per-pixel motion+blend loop; scalar
 * fallback otherwise (and on non-x86 targets).
 * ==================================================================== */

#if defined(__SSE2__)
#include <emmintrin.h>
#define MAD_HAVE_SSE2 1
#else
#define MAD_HAVE_SSE2 0
#endif

#define MAD_SENSITIVITY 20
#define MAD_WARMUP      4

static int mad_pixel_motion(uint32_t newer, uint32_t older, int threshold)
{
   int nr, ng, nb, or_, og, ob;
   int dr, dg, db, m;

   nr  = (int)((newer      ) & 0xFFu);
   ng  = (int)((newer >>  8) & 0xFFu);
   nb  = (int)((newer >> 16) & 0xFFu);
   or_ = (int)((older      ) & 0xFFu);
   og  = (int)((older >>  8) & 0xFFu);
   ob  = (int)((older >> 16) & 0xFFu);

   dr = nr - or_;
   dg = ng - og;
   db = nb - ob;
   if (dr < 0) dr = -dr;
   if (dg < 0) dg = -dg;
   if (db < 0) db = -db;
   dr -= threshold;
   dg -= threshold;
   db -= threshold;

   m = dr;
   if (dg > m) m = dg;
   if (db > m) m = db;
   return m;
}

static uint32_t mad_average_pixels(uint32_t a, uint32_t b)
{
   uint32_t ar, ag, ab, br, bg, bb, r, g, bl;

   ar = (a      ) & 0xFFu;
   ag = (a >>  8) & 0xFFu;
   ab = (a >> 16) & 0xFFu;
   br = (b      ) & 0xFFu;
   bg = (b >>  8) & 0xFFu;
   bb = (b >> 16) & 0xFFu;
   r  = (ar + br + 1u) >> 1;
   g  = (ag + bg + 1u) >> 1;
   bl = (ab + bb + 1u) >> 1;
   return (a & 0xFF000000u) | (bl << 16) | (g << 8) | r;
}

#if MAD_HAVE_SSE2
/* Per-32-bit-lane motion mask for 4 pixels at a time.  Result lane
 * is all-ones where motion was detected in any of the three triples
 * in any RGB channel, all-zeros otherwise. */
static __m128i mad_motion_mask_sse2(
      __m128i hn, __m128i ho,
      __m128i cn, __m128i co,
      __m128i ln, __m128i lo,
      __m128i thresh,
      __m128i alpha_mask)
{
   __m128i dh, dc, dl, any, still;

   dh = _mm_or_si128(_mm_subs_epu8(hn, ho), _mm_subs_epu8(ho, hn));
   dc = _mm_or_si128(_mm_subs_epu8(cn, co), _mm_subs_epu8(co, cn));
   dl = _mm_or_si128(_mm_subs_epu8(ln, lo), _mm_subs_epu8(lo, ln));

   dh = _mm_subs_epu8(dh, thresh);
   dc = _mm_subs_epu8(dc, thresh);
   dl = _mm_subs_epu8(dl, thresh);

   any   = _mm_or_si128(_mm_or_si128(dh, dc), dl);
   any   = _mm_and_si128(any, alpha_mask);

   still = _mm_cmpeq_epi8(any, _mm_setzero_si128());
   still = _mm_cmpeq_epi32(still, _mm_set1_epi32(-1));
   return _mm_xor_si128(still, _mm_set1_epi32(-1));
}
#endif

/* Reconstruct one native row of MAD output into dst (w pixels). */
static void mad_reconstruct_row(
      uint32_t       *dst,
      const uint32_t *cn_row,
      const uint32_t *hn_row,
      const uint32_t *ln_row,
      const uint32_t *co_row,
      const uint32_t *ho_row,
      const uint32_t *lo_row,
      int             w)
{
   int x = 0;

#if MAD_HAVE_SSE2
   {
      const __m128i thresh     = _mm_set1_epi8((char)MAD_SENSITIVITY);
      const __m128i alpha_mask = _mm_set1_epi32(0x00FFFFFF);
      for (; x + 4 <= w; x += 4)
      {
         __m128i hn   = _mm_loadu_si128((const __m128i*)(hn_row + x));
         __m128i cn   = _mm_loadu_si128((const __m128i*)(cn_row + x));
         __m128i ln   = _mm_loadu_si128((const __m128i*)(ln_row + x));
         __m128i ho   = _mm_loadu_si128((const __m128i*)(ho_row + x));
         __m128i co   = _mm_loadu_si128((const __m128i*)(co_row + x));
         __m128i lo   = _mm_loadu_si128((const __m128i*)(lo_row + x));
         __m128i mask = mad_motion_mask_sse2(hn, ho, cn, co, ln, lo,
               thresh, alpha_mask);
         __m128i avg  = _mm_avg_epu8(hn, ln);
         __m128i out  = _mm_or_si128(
               _mm_and_si128(mask, avg),
               _mm_andnot_si128(mask, cn));
         _mm_storeu_si128((__m128i*)(dst + x), out);
      }
   }
#endif
   for (; x < w; x++)
   {
      uint32_t hn = hn_row[x];
      uint32_t cn = cn_row[x];
      uint32_t ln = ln_row[x];
      uint32_t ho = ho_row[x];
      uint32_t co = co_row[x];
      uint32_t lo = lo_row[x];
      int mh = mad_pixel_motion(hn, ho, MAD_SENSITIVITY);
      int mc = mad_pixel_motion(cn, co, MAD_SENSITIVITY);
      int ml = mad_pixel_motion(ln, lo, MAD_SENSITIVITY);
      dst[x] = (mh > 0 || mc > 0 || ml > 0)
         ? mad_average_pixels(hn, ln)
         : cn;
   }
}

/* Snapshot the current surface at native resolution into dst,
 * sampling one pixel per upscale block. */
static void mad_snapshot_native(
      uint32_t       *dst,
      int             w_native,
      const uint32_t *surf,
      int             surf_pitch_pix,
      int             dy_native,
      int             snap_h,
      int             upscale)
{
   int y, x;

   for (y = 0; y < snap_h; y++)
   {
      const uint32_t *src     = surf
         + (size_t)((y + dy_native) * upscale) * surf_pitch_pix;
      uint32_t       *out_row = dst + (size_t)y * w_native;
      if (upscale == 1)
         memcpy(out_row, src, (size_t)w_native * sizeof(uint32_t));
      else
         for (x = 0; x < w_native; x++)
            out_row[x] = src[x * upscale];
   }
}

/* Expand one native row to the upscale row/col block at dst_block_first
 * (= first surface row of the upscale block; surf_pitch_pix is in
 * pixels, upscale is the linear factor). */
static void mad_expand_row(
      uint32_t       *dst_block_first,
      int             surf_pitch_pix,
      const uint32_t *native_row,
      int             w_native,
      int             upscale)
{
   int v;

   if (upscale == 1)
   {
      memcpy(dst_block_first, native_row,
             (size_t)w_native * sizeof(uint32_t));
      return;
   }
   {
      int x, u;
      for (x = 0; x < w_native; x++)
      {
         uint32_t  pix = native_row[x];
         uint32_t *p   = dst_block_first + (size_t)x * upscale;
         for (u = 0; u < upscale; u++)
            p[u] = pix;
      }
   }
   for (v = 1; v < upscale; v++)
      memcpy(dst_block_first + (size_t)v * surf_pitch_pix,
             dst_block_first,
             (size_t)(w_native * upscale) * sizeof(uint32_t));
}

/* Allocates history banks of @bank_pix pixels and a scratch row of
 * @w pixels, unless they are that large already.  0, or -1 when the
 * allocation failed (nothing kept). */
static int mad_reserve(Deinterlacer *d, int32_t w, size_t bank_pix)
{
   if (d->MadHist[0] && d->MadCapPix >= bank_pix && d->MadScratchW >= w)
      return 0;

   mad_release(d);
   d->MadHist[0] = (uint32_t*)calloc(bank_pix, sizeof(uint32_t));
   d->MadHist[1] = (uint32_t*)calloc(bank_pix, sizeof(uint32_t));
   d->MadScratch = (uint32_t*)malloc((size_t)w * sizeof(uint32_t));
   if (!d->MadHist[0] || !d->MadHist[1] || !d->MadScratch)
   {
      mad_release(d);
      return -1;
   }
   d->MadCapPix   = bank_pix;
   d->MadScratchW = w;
   return 0;
}

/* Whether the reserved history holds the current geometry; a change
 * of geometry restarts the warmup (the banks need no clearing: the
 * warmup's two snapshots overwrite them before they are read).
 * Returns 0, or -1 when the picture is larger than what was reserved
 * (caller falls back to weave). */
static int mad_ensure_buffers(Deinterlacer *d, int w_native, int h_native)
{
   const size_t bank_pix = (size_t)w_native * (size_t)h_native;

   if (w_native <= 0 || h_native <= 0)
      return -1;
   if (!d->MadHist[0] || bank_pix > d->MadCapPix || w_native > d->MadScratchW)
      return -1;

   if (d->MadW != w_native || d->MadH != h_native)
   {
      d->MadW            = w_native;
      d->MadH            = h_native;
      d->MadIdx          = 0;
      d->MadFramesValid  = 0;
   }
   return 0;
}

/* Top-level FastMAD entry, called from Deinterlacer_Process. */
static void deint_fastmad(
      Deinterlacer    *d,
      uint32_t        *pixels,
      int32_t          pitch_pix,
      const MDFN_Rect *DisplayRect,
      bool             field,
      unsigned         s)
{
   const int       upscale  = 1 << s;
   const int       w_native = (DisplayRect->w > 0)
                              ? DisplayRect->w
                              : (pitch_pix / upscale);
   const int       h_native = DisplayRect->h;
   const int       dy       = DisplayRect->y;
   const uint32_t *hist;
   int             k, y, v;

   if (mad_ensure_buffers(d, w_native, h_native) < 0)
      return;     /* silent weave fallback */

   hist = d->MadHist[d->MadIdx];

   if (d->MadFramesValid >= MAD_WARMUP)
   {
      for (y = 0; y < h_native; y++)
      {
         int       is_current_parity, is_edge;
         uint32_t *first_dst;

         is_current_parity = ((y & 1) == (int)field);
         is_edge           = (y == 0 || y == h_native - 1);
         if (is_current_parity)
            continue;     /* GPU already filled this row */

         first_dst = pixels + (size_t)((y + dy) * upscale) * pitch_pix;
         if (is_edge)
         {
            /* Weave from surface.  Just replicate the GPU's first-
             * row-of-block across the rest of the upscale block. */
            for (v = 1; v < upscale; v++)
               memcpy(first_dst + (size_t)v * pitch_pix, first_dst,
                      (size_t)(w_native * upscale) * sizeof(uint32_t));
            continue;
         }

         {
            const int       y_above   = y - 1;
            const int       y_below   = y + 1;
            const uint32_t *cn_row    = pixels
               + (size_t)((y       + dy) * upscale) * pitch_pix;
            const uint32_t *hn_row    = pixels
               + (size_t)((y_above + dy) * upscale) * pitch_pix;
            const uint32_t *ln_row    = pixels
               + (size_t)((y_below + dy) * upscale) * pitch_pix;
            const uint32_t *co_row    = hist + (size_t)y       * w_native;
            const uint32_t *ho_row    = hist + (size_t)y_above * w_native;
            const uint32_t *lo_row    = hist + (size_t)y_below * w_native;

            if (upscale == 1)
            {
               mad_reconstruct_row(d->MadScratch,
                     cn_row, hn_row, ln_row,
                     co_row, ho_row, lo_row,
                     w_native);
            }
            else
            {
               /* Subsample current-frame rows on the fly.  Forfeits
                * SSE2 in the upscaled path; at upscale > 1 the
                * history buffer's column-stride still gives us
                * tight reads for the older-frame side. */
               int x;
               for (x = 0; x < w_native; x++)
               {
                  uint32_t hn = hn_row[x * upscale];
                  uint32_t cn = cn_row[x * upscale];
                  uint32_t ln = ln_row[x * upscale];
                  uint32_t ho = ho_row[x];
                  uint32_t co = co_row[x];
                  uint32_t lo = lo_row[x];
                  int mh = mad_pixel_motion(hn, ho, MAD_SENSITIVITY);
                  int mc = mad_pixel_motion(cn, co, MAD_SENSITIVITY);
                  int ml = mad_pixel_motion(ln, lo, MAD_SENSITIVITY);
                  d->MadScratch[x] = (mh > 0 || mc > 0 || ml > 0)
                     ? mad_average_pixels(hn, ln)
                     : cn;
               }
            }

            mad_expand_row(first_dst, pitch_pix,
                  d->MadScratch, w_native, upscale);
         }
      }

      /* Replicate current-field rows across the upscale row block.
       * The GPU's immediate-scanout path only wrote the first row
       * of each block; rows 1..upscale-1 are scratch. */
      if (upscale > 1)
      {
         for (k = 0; k < (h_native / 2); k++)
         {
            const int    native_y    = (k * 2) + (int)field;
            uint32_t    *first_dst   = pixels
               + (size_t)((native_y + dy) * upscale) * pitch_pix;
            for (v = 1; v < upscale; v++)
               memcpy(first_dst + (size_t)v * pitch_pix, first_dst,
                      (size_t)(w_native * upscale) * sizeof(uint32_t));
         }
      }
   }
   else
   {
      d->MadFramesValid++;
   }

   /* Snapshot the surface at native resolution into the bank we'll
    * READ from 2 calls from now. */
   mad_snapshot_native(d->MadHist[d->MadIdx], w_native,
         pixels, pitch_pix, dy, h_native, upscale);

   /* Toggle bank pointer. */
   d->MadIdx ^= 1;
}

/* ====================================================================
 * Adaptive (motion-adaptive weave)
 *
 * Each output frame has the current field's lines, and lines in
 * between that come from the previous field (as with weave).  For each
 * pixel of those, with P the previous field's pixel, A and B the
 * current field's pixels above and below it:
 *
 *  - If P is what that field had there the time before (two fields
 *    earlier), and A or B is what the current field's parity had the
 *    time before (with enlarged output, A and B), nothing is moving
 *    there: P as it is.  Static
 *    pictures (menus, text, status displays) come out exactly as with
 *    weave: full vertical detail, and nothing alternates between
 *    fields (which is what makes bob flicker).
 *
 *  - Otherwise, with one row per line, each byte of P is limited to the
 *    range between A's and B's.  Where P fits in with its neighbours it
 *    stays, and where something moved between the fields (combing) it
 *    is brought in line with the current field.
 *
 * The motion found is widened by one original pixel to each side.
 * Emulated video has no noise, so pixels are compared exactly.  Whether
 * a field differs from the one two before it is worked out once, when
 * it is the current field, and kept with it for when it is the previous
 * field.  Where that is not known (the first fields after a change of
 * geometry, for instance) everything counts as moving; for the very
 * first field, the lines in between are the current field's line above
 * (below, for the top line of the second field).
 *
 * Enlarged output (@rows above 1: each line is that many rows of the
 * surface, and as many pixels wide per original pixel): a line's rows
 * are deinterlaced together, so they agree on what moves (a pixel
 * column moves when any of the line's rows changed there).  Where it
 * moves, row r of the line is interpolated between the last row of the
 * current field's line above and the first row of the one below,
 * (r + 1) / (rows + 1) of the way, rather than a clamped P: lines that
 * tall make the edges a clamp keeps from the old position show as
 * steps.  (The VDP2 renderer spreads a VDP1 framebuffer line's rows
 * over the two lines of a double-density pair, so a line of the
 * current field holds only its half of them; repeating it would step
 * once per framebuffer line.)  For the same reason a change in either
 * neighbouring line counts (at a slanted moving edge often only one of
 * them changed, and keeping P there leaves a notch a line tall).
 *
 * The history is the deinterlacer's own copy of the last two fields:
 * the surface's opposite-parity rows hold this mode's previous output,
 * not the field itself.  All four bytes of a pixel are clamped, alpha
 * included, so the SSE2 and plain C paths give the same result.
 *
 * C translation of the standalone Mednafen fork's
 * Deinterlacer_Adaptive (32-bit surfaces only, which is all this core
 * has), with the enlarged-output handling added.
 * ==================================================================== */

static uint32_t ad_clamp(uint32_t p, uint32_t a, uint32_t b)
{
   uint32_t ret = 0;
   unsigned s;

   for (s = 0; s < 32; s += 8)
   {
      uint32_t pc = (p >> s) & 0xFFu;
      const uint32_t ac = (a >> s) & 0xFFu;
      const uint32_t bc = (b >> s) & 0xFFu;
      const uint32_t lo = (ac < bc) ? ac : bc;
      const uint32_t hi = (ac < bc) ? bc : ac;

      if (pc < lo)
         pc = lo;
      else if (pc > hi)
         pc = hi;
      ret |= pc << s;
   }
   return ret;
}

/* Each byte of @a times (256 - @wb), plus @b's times @wb, over 256,
 * rounded. */
static uint32_t ad_lerp(uint32_t a, uint32_t b, uint32_t wb)
{
   uint32_t ret = 0;
   unsigned s;

   for (s = 0; s < 32; s += 8)
      ret |= ((((a >> s) & 0xFFu) * (256u - wb) + ((b >> s) & 0xFFu) * wb
               + 128u) >> 8) << s;
   return ret;
}

#if MAD_HAVE_SSE2
static INLINE uint32_t ad_load4(const uint8_t *p)
{
   uint32_t ret;
   memcpy(&ret, p, 4);
   return ret;
}

/* 0xFF bytes for the set bits of the index. */
static const uint32_t ad_mask_bytes[16] =
{
   0x00000000, 0x000000FF, 0x0000FF00, 0x0000FFFF,
   0x00FF0000, 0x00FF00FF, 0x00FFFF00, 0x00FFFFFF,
   0xFF000000, 0xFF0000FF, 0xFF00FF00, 0xFF00FFFF,
   0xFFFF0000, 0xFFFF00FF, 0xFFFFFF00, 0xFFFFFFFF
};
#endif

static int ad_reserve(Deinterlacer *d, int32_t max_w, int32_t max_h, int32_t rows)
{
   const int32_t lines   = (max_h >> 1) > 0 ? (max_h >> 1) : 1;
   const int32_t mstride = (max_w + 16 + 15) & ~15;
   unsigned i;

   if (rows < 1)
      rows = 1;
   if (d->AdLineMask && d->AdCapW >= max_w && d->AdCapLines >= lines
         && d->AdCapRows >= rows)
      return 0;

   ad_release(d);
   for (i = 0; i < 2; i++)
   {
      d->AdPix[i] = (uint32_t*)malloc((size_t)lines * (size_t)rows
            * (size_t)max_w * sizeof(uint32_t));
      d->AdW[i]   = (int32_t*)malloc((size_t)lines * sizeof(int32_t));
      d->AdChg[i] = (uint8_t*)malloc((size_t)lines * (size_t)mstride);
      if (!d->AdPix[i] || !d->AdW[i] || !d->AdChg[i])
      {
         ad_release(d);
         return -1;
      }
   }
   d->AdLineMask = (uint8_t*)calloc((size_t)mstride * 2, 1);
   if (!d->AdLineMask)
   {
      ad_release(d);
      return -1;
   }
   d->AdCapW      = max_w;
   d->AdCapLines  = lines;
   d->AdCapRows   = rows;
   d->AdMStride   = mstride;
   d->AdHistCount = 0;
   return 0;
}

/* @lmw[x]: 0xFF where @lm has a marked pixel within @n of x, of @w. */
static void ad_widen(uint8_t *lmw, const uint8_t *lm, int32_t w, int32_t n)
{
   int32_t x, last;

   last = -n - 1;
   for (x = 0; x < w; x++)
   {
      if (lm[x])
         last = x;
      lmw[x] = (x - last <= n) ? 0xFF : 0x00;
   }
   last = w + n;
   for (x = w - 1; x >= 0; x--)
   {
      if (lm[x])
         last = x;
      if (last - x <= n)
         lmw[x] = 0xFF;
   }
}

/* Returns false, having done nothing, when the picture is larger than
 * what was reserved.  @rows: surface rows per line (see above);
 * DisplayRect and LineWidths are in lines and original pixels. */
static bool deint_adaptive(Deinterlacer *d, MDFN_Surface *surface,
      const MDFN_Rect *dr, const int32_t *LineWidths, bool field,
      int32_t rows)
{
   const int32_t  N       = rows;
   const int32_t  fh      = dr->h >> 1;
   const int32_t  pitch   = surface->pitchinpix;
   const int32_t  x0      = dr->x * N;
   const int32_t  maxw    = surface->w - x0;
   const int32_t  cap_w   = d->AdCapW;
   const int32_t  mstride = d->AdMStride;
   const size_t   lstride = (size_t)pitch * (size_t)N;    /* surface, a line */
   const size_t   hstride = (size_t)cap_w * (size_t)N;    /* history, a line */
   uint32_t      *base;
   const int32_t *lw;
   uint32_t      *nf_pix, *pf_pix;
   int32_t       *nf_w, *pf_w;
   uint8_t       *nf_chg, *pf_chg;
   uint8_t       *lm, *lmw;
   bool           cmp_ok;
   int32_t        k, r;

   /* A lent window never gets here (this mode is not lent), but its
    * rows would not be the scanout's. */
   if (!d->AdLineMask || surface->fold || surface->y0 || N < 1)
      return false;
   if (fh <= 0 || fh > d->AdCapLines || N > d->AdCapRows
         || maxw <= 0 || maxw > cap_w
         || dr->x < 0 || dr->y < 0 || (dr->y + dr->h) * N > surface->h)
      return false;

   /* History is usable only for fields laid out the same way,
    * alternating. */
   if (   dr->x != d->AdPrevX || dr->y != d->AdPrevY
       || dr->h != d->AdPrevH || surface->w != d->AdPrevSurfW
       || N != d->AdPrevRows
       || (d->AdHistCount && d->AdParity == field))
      d->AdHistCount = 0;
   d->AdPrevX     = dr->x;
   d->AdPrevY     = dr->y;
   d->AdPrevH     = dr->h;
   d->AdPrevSurfW = surface->w;
   d->AdPrevRows  = N;

   base   = surface->pixels + (size_t)dr->y * lstride + x0;
   lw     = LineWidths + dr->y;
   pf_pix = d->AdPix[d->AdIdx];
   pf_w   = d->AdW[d->AdIdx];
   pf_chg = d->AdChg[d->AdIdx];
   nf_pix = d->AdPix[d->AdIdx ^ 1];
   nf_w   = d->AdW[d->AdIdx ^ 1];
   nf_chg = d->AdChg[d->AdIdx ^ 1];
   lm     = d->AdLineMask;
   lmw    = d->AdLineMask + mstride;

   /* Compare the current field with the one two before it (same
    * parity), and keep it in that one's place. */
   cmp_ok = (d->AdHistCount >= 2);
   for (k = 0; k < fh; k++)
   {
      const int32_t   lwk = lw[(k << 1) + field] * N;
      const int32_t   w   = lwk < 0 ? 0 : (lwk > maxw ? maxw : lwk);
      uint8_t        *ch  = nf_chg + (size_t)k * mstride;
      const bool      cmp = cmp_ok && nf_w[k] == w;

      if (!cmp)
         memset(ch, 0xFF, (size_t)w);
      for (r = 0; r < N; r++)
      {
         const uint32_t *src = base + (size_t)((k << 1) + field) * lstride
                             + (size_t)r * pitch;
         uint32_t       *dst = nf_pix + (size_t)k * hstride + (size_t)r * cap_w;
         int32_t         x   = 0;

         if (!cmp)
         {
            memcpy(dst, src, (size_t)w * sizeof(uint32_t));
            continue;
         }
#if MAD_HAVE_SSE2
         for (; x + 4 <= w; x += 4)
         {
            const __m128i  a  = _mm_loadu_si128((const __m128i*)(src + x));
            const __m128i  b  = _mm_loadu_si128((const __m128i*)(dst + x));
            uint32_t       mb = ad_mask_bytes[_mm_movemask_ps(
                     _mm_castsi128_ps(_mm_cmpeq_epi32(a, b))) ^ 0xF];

            if (r)
               mb |= ad_load4(ch + x);
            memcpy(ch + x, &mb, 4);
            _mm_storeu_si128((__m128i*)(dst + x), a);
         }
#endif
         for (; x < w; x++)
         {
            const uint8_t c = (dst[x] != src[x]) ? 0xFF : 0x00;
            ch[x]  = r ? (uint8_t)(ch[x] | c) : c;
            dst[x] = src[x];
         }
      }
      nf_w[k] = w;
   }

   /* The lines in between, from the previous field. */
   for (k = 0; k < fh; k++)
   {
      const int32_t m   = (k << 1) + (field ? 0 : 1);
      /* The current field's lines above and below it, and the one it is
       * paired with. */
      const int32_t ka  = field ? (k > 0 ? k - 1 : 0) : k;
      const int32_t kb  = field ? k : (k + 1 < fh ? k + 1 : fh - 1);
      const int32_t wa  = nf_w[ka];
      const int32_t wb  = nf_w[kb];
      const uint32_t *A0 = base + (size_t)((ka << 1) + field) * lstride;
      const uint32_t *B0 = base + (size_t)((kb << 1) + field) * lstride;
      uint32_t      *out0 = base + (size_t)m * lstride;

      if (m >= dr->h)
         continue;

      if (d->AdHistCount >= 1 && pf_w[k] > 0)
      {
         const uint32_t *P0 = pf_pix + (size_t)k * hstride;
         const int32_t   w  = pf_w[k];

         if (w == wa && w == wb)
         {
            const uint8_t *cp = pf_chg + (size_t)k  * mstride;
            const uint8_t *ca = nf_chg + (size_t)ka * mstride;
            const uint8_t *cb = nf_chg + (size_t)kb * mstride;
            int32_t        x  = 0;

#if MAD_HAVE_SSE2
            for (; x + 16 <= w; x += 16)
            {
               const __m128i vp = _mm_loadu_si128((const __m128i*)(cp + x));
               const __m128i va = _mm_loadu_si128((const __m128i*)(ca + x));
               const __m128i vb = _mm_loadu_si128((const __m128i*)(cb + x));

               _mm_storeu_si128((__m128i*)(lm + x), _mm_or_si128(vp,
                     (N == 1) ? _mm_and_si128(va, vb) : _mm_or_si128(va, vb)));
            }
#endif
            if (N == 1)
               for (; x < w; x++)
                  lm[x] = cp[x] | (ca[x] & cb[x]);
            else
               for (; x < w; x++)
                  lm[x] = cp[x] | ca[x] | cb[x];

            ad_widen(lmw, lm, w, N);

            for (r = 0; r < N; r++)
            {
               const uint32_t *P   = P0 + (size_t)r * cap_w;
               /* 1x: the pixels above and below, to clamp P between.
                * Enlarged: the rows to interpolate between, the last of
                * the line above and the first of the one below. */
               const uint32_t *A   = A0 + (size_t)(N == 1 ? r : N - 1) * pitch;
               const uint32_t *B   = B0 + (size_t)(N == 1 ? r : 0) * pitch;
               const uint32_t  wb  = (uint32_t)((256 * (r + 1) + (N + 1) / 2) / (N + 1));
               uint32_t       *out = out0 + (size_t)r * pitch;
#if MAD_HAVE_SSE2
               const __m128i   vwa = _mm_set1_epi16((short)(256 - wb));
               const __m128i   vwb = _mm_set1_epi16((short)wb);
               const __m128i   v128 = _mm_set1_epi16(128);
               const __m128i   zero = _mm_setzero_si128();
#endif

               x = 0;
#if MAD_HAVE_SSE2
               for (; x + 4 <= w; x += 4)
               {
                  const uint32_t dm = ad_load4(lmw + x);
                  const __m128i  p  = _mm_loadu_si128((const __m128i*)(P + x));
                  __m128i        c, mm;

                  if (!dm)
                  {
                     _mm_storeu_si128((__m128i*)(out + x), p);
                     continue;
                  }

                  {
                     const __m128i a = _mm_loadu_si128((const __m128i*)(A + x));
                     const __m128i b = _mm_loadu_si128((const __m128i*)(B + x));
                     if (N == 1)
                        c = _mm_min_epu8(_mm_max_epu8(p, _mm_min_epu8(a, b)),
                              _mm_max_epu8(a, b));
                     else
                     {
                        /* a * (256 - wb) + b * wb + 128, over 256, in
                         * 16-bit lanes. */
                        const __m128i lo = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(
                              _mm_mullo_epi16(_mm_unpacklo_epi8(a, zero), vwa),
                              _mm_mullo_epi16(_mm_unpacklo_epi8(b, zero), vwb)), v128), 8);
                        const __m128i hi = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(
                              _mm_mullo_epi16(_mm_unpackhi_epi8(a, zero), vwa),
                              _mm_mullo_epi16(_mm_unpackhi_epi8(b, zero), vwb)), v128), 8);
                        c = _mm_packus_epi16(lo, hi);
                     }
                  }
                  mm = _mm_cvtsi32_si128((int)dm);
                  mm = _mm_unpacklo_epi8(mm, mm);
                  mm = _mm_unpacklo_epi16(mm, mm);
                  _mm_storeu_si128((__m128i*)(out + x),
                        _mm_or_si128(_mm_and_si128(mm, c), _mm_andnot_si128(mm, p)));
               }
#endif
               for (; x < w; x++)
               {
                  if (!lmw[x])
                     out[x] = P[x];
                  else if (N == 1)
                     out[x] = ad_clamp(P[x], A[x], B[x]);
                  else
                     out[x] = ad_lerp(A[x], B[x], wb);
               }
            }
         }
         else
            for (r = 0; r < N; r++)
               memcpy(out0 + (size_t)r * pitch, P0 + (size_t)r * cap_w,
                     (size_t)w * sizeof(uint32_t));
      }
      else
         for (r = 0; r < N; r++)
            memcpy(out0 + (size_t)r * pitch, A0 + (size_t)r * pitch,
                  (size_t)wa * sizeof(uint32_t));
   }

   d->AdParity    = field;
   d->AdIdx      ^= 1;
   d->AdHistCount = (d->AdHistCount < 2) ? d->AdHistCount + 1 : 2;
   return true;
}

bool Deinterlacer_Reserve(Deinterlacer *d, int32_t max_w, int32_t max_h,
      int32_t rows)
{
   if (max_w <= 0 || max_h <= 0)
   {
      mad_release(d);
      ad_release(d);
      return true;
   }

   switch (d->DeintType)
   {
      case DEINT_FASTMAD:
         ad_release(d);
         return mad_reserve(d, max_w, (size_t)max_w * (size_t)max_h) == 0;
      case DEINT_ADAPTIVE:
         mad_release(d);
         return ad_reserve(d, max_w, max_h, rows) == 0;
      default:
         mad_release(d);
         ad_release(d);
         return true;
   }
}

void Deinterlacer_Process(Deinterlacer *d, MDFN_Surface *surface,
      MDFN_Rect *DisplayRect, int32_t *LineWidths, const bool field)
{
   const unsigned s          = SATURN_UPSCALE_SHIFT;
   uint32_t      *pixels     = surface->pixels;
   const int32_t  pitch_pix  = surface->pitchinpix;
   const int32_t  prev_h     = DisplayRect->h;
   const int32_t  prev_x     = DisplayRect->x;

   /*
    * The libretro frontend reads only LineWidths[0]; everything
    * past index 0 is scratch from the deinterlacer's perspective.
    * We still consult LineWidths[src_native] in BOB/BOB_OFFSET as
    * the active row width, so the caller must have those entries
    * populated by the GPU (which it does - GPU writes
    * LineWidths[dest_line] = dmw for every active scanline).
    *
    * One catch: for field=1 frames the GPU's dest_line values are
    * 1, 3, 5, ... so it never writes LineWidths[0].  The frame's
    * scanline-0 init in gpu.c also fills the array with placeholder
    * value 2 (an old PSX-side overscan-padding leftover), which is
    * what LineWidths[0] then carries when field=1.  The frontend
    * picks this up as `width = 2` and presents an 8-pixel-wide
    * column (or 2 at native), which appears as a black flicker on
    * every other frame.
    *
    * Fix: synthesize LineWidths[0] from the first written entry
    * (field + DisplayRect->y).  For field=0 this is LineWidths[0]
    * itself and the assignment is a no-op; for field=1 this is
    * LineWidths[1] which the GPU did write to dmw.  Cheap, and
    * doesn't depend on a magic placeholder value to detect.
    */
   {
      const int32_t first = (int32_t)field + DisplayRect->y;
      if (first < DisplayRect->y + DisplayRect->h)
         LineWidths[0] = LineWidths[first];
   }

   switch (d->DeintType)
   {
      case DEINT_OFF:
         /* The combless presentation is achieved upstream in
          * gpu.c (LineSkipTest bypass + deferred end-of-frame
          * scanout).  Nothing to do here beyond the LineWidths[0]
          * fixup that runs ahead of the switch for all modes. */
         break;

      case DEINT_WEAVE:
         (void)deint_weave(d, pixels, pitch_pix, DisplayRect,
               LineWidths, field, s);
         break;

      case DEINT_BOB:
         /* A folded surface took the field packed already */
         if (!surface->fold)
            deint_bob(surface, DisplayRect, LineWidths, field, s);
         break;

      case DEINT_FASTMAD:
         deint_fastmad(d, pixels, pitch_pix, DisplayRect, field, s);
         break;

      case DEINT_ADAPTIVE:
         if (deint_adaptive(d, surface, DisplayRect, LineWidths, field, 1))
            break;
         /* Larger than what was reserved: the field's own lines, and
          * the history starts again after it. */
         d->AdHistCount = 0;
         deint_bob_offset(surface, DisplayRect, LineWidths, field, s);
         break;

      case DEINT_BOB_OFFSET:
      default:
         deint_bob_offset(surface, DisplayRect, LineWidths, field, s);
         break;
   }

   d->StateValid  = (d->DeintType == DEINT_WEAVE);
   d->PrevDRect_h = prev_h;
   d->PrevDRect_x = prev_x;
}

void Deinterlacer_ProcessRows(Deinterlacer *d, MDFN_Surface *surface,
      MDFN_Rect *DisplayRect, int32_t *LineWidths, const bool field,
      int32_t rows)
{
   int32_t r;

   if (rows <= 1 || d->DeintType != DEINT_ADAPTIVE)
   {
      Deinterlacer_Process(d, surface, DisplayRect, LineWidths, field);
      return;
   }

   {
      const int32_t first = (int32_t)field + DisplayRect->y;
      if (first < DisplayRect->y + DisplayRect->h)
         LineWidths[0] = LineWidths[first];
   }

   if (deint_adaptive(d, surface, DisplayRect, LineWidths, field, rows))
      return;

   /* Larger than what was reserved: the field's own lines, row by row
    * (each row of the lines through a view with @rows times the pitch,
    * and widths @rows times as large), and the history starts again. */
   d->AdHistCount = 0;
   if (DisplayRect->y + DisplayRect->h > MAX_PROCESS_LINES)
      return;
   {
      int32_t   lw[MAX_PROCESS_LINES];
      MDFN_Rect rect = *DisplayRect;
      int32_t   k;

      for (k = DisplayRect->y; k < DisplayRect->y + DisplayRect->h; k++)
         lw[k] = LineWidths[k] * rows;
      rect.x = DisplayRect->x * rows;
      for (r = 0; r < rows; r++)
      {
         MDFN_Surface view = *surface;

         view.pixels     = surface->pixels + (size_t)r * surface->pitchinpix;
         view.pitchinpix = surface->pitchinpix * rows;
         view.h          = surface->h / rows;
         deint_bob_offset(&view, &rect, lw, field, 0);
      }
   }
}
