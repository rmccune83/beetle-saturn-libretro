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

#ifndef __MDFN_DEINTERLACER_H
#define __MDFN_DEINTERLACER_H

#include "../mednafen-types.h"
#include <boolean.h>

#include "surface.h"

#ifdef __cplusplus
extern "C" {
#endif

enum
{
   DEINT_BOB_OFFSET = 0, /* fallback default when state is reset */
   DEINT_BOB,
   DEINT_WEAVE,
   DEINT_OFF,            /* SW renderer matches HW: bypass dfe and
                          * use deferred end-of-frame scanout */
   DEINT_FASTMAD,        /* CPU motion-adaptive deinterlace, port
                          * of PCSX2's FastMAD shader */
   DEINT_ADAPTIVE        /* weave where nothing moved, previous field
                          * clamped to the current one where it did */
};

/*
 * Software-renderer deinterlacer state.
 *
 * The deinterlacer sees an MDFN_Surface that the GPU has just
 * written one interlaced field of pixels into.  Output rows for
 * that field are at upscaled-row blocks
 *   [(2k + field) << s .. (2k + field) << s + up - 1]
 * for k in [0, native_field_h); the opposite-parity row blocks
 * still hold whatever was there from the previous Process() call.
 *
 * Six modes:
 *   - WEAVE:      no-op; trusts the surface to already hold both
 *                 fields' row blocks since the previous frame's
 *                 opposite field was never overwritten.  Surface
 *                 height presented to libretro is full interlaced
 *                 height.
 *   - BOB:        copies this field's row blocks into compact
 *                 sequential rows, halving vertical resolution.
 *                 Surface height presented to libretro is half.
 *   - BOB_OFFSET: copies this field's row blocks down by one
 *                 native row, leaving the originals in place so
 *                 the surface ends up double-rowed at full height.
 *   - FASTMAD:    keeps this field's GPU-written row blocks in place
 *                 and reconstructs opposite-parity rows via motion-
 *                 adaptive blending against a two-frame history.
 *                 Surface height presented to libretro is full
 *                 interlaced height.
 *   - ADAPTIVE:   keeps this field's rows and fills the opposite-
 *                 parity rows from its own copy of the previous field:
 *                 as they were where neither field changed since the
 *                 time before (weave: full detail, no flicker), and
 *                 each byte clamped between the current field's rows
 *                 above and below where something moved (no comb).
 *                 Full interlaced height.
 *   - OFF:       no-op in the deinterlacer itself; used by renderer-side
 *                 modes that already fill the full interlaced-height
 *                 surface, such as the mirror/off path and the progressive
 *                 renderer path.  Surface height presented to libretro is
 *                 full interlaced height.
 *
 * WEAVE, BOB_OFFSET, FASTMAD, ADAPTIVE and OFF all produce a
 * full-height surface; the libretro bridge must set PrevInterlaced=true
 * for all five so the reported geometry and the framebuffer base-offset are
 * doubled relative to the single-field case.  BOB is the only
 * half-height mode.
 *
 * The previous implementation kept a separate FieldBuffer surface
 * and an LWBuffer line-widths array to support an out-of-place
 * WEAVE scheme that copied this field out, then copied the previous
 * field back in from the buffer.  The buffer round-trip was pure
 * waste; both fields are already in the surface, just at different
 * row-block stripes.  Dropped both members.
 */
typedef struct
{
   bool      StateValid;
   int32_t   PrevDRect_h;
   int32_t   PrevDRect_x;
   unsigned  DeintType;

   /* FastMAD state (buffers from Deinterlacer_Reserve; released by
    * Deinterlacer_Cleanup).  See deint_fastmad() in Deinterlacer.c
    * for the algorithm and the bank-rotation semantics. */
   uint32_t *MadHist[2];
   uint32_t *MadScratch;
   size_t    MadCapPix;     /* pixels each bank holds */
   int32_t   MadW;
   int32_t   MadH;
   int32_t   MadScratchW;
   int32_t   MadIdx;
   int32_t   MadFramesValid;

   /* Adaptive state (buffers from Deinterlacer_Reserve; released by
    * Deinterlacer_Cleanup).  Two banks, each one field: AdIdx is the
    * previous field, AdIdx ^ 1 the one before it, which the current
    * field replaces.  See deint_adaptive() in Deinterlacer.c. */
   uint32_t *AdPix[2];      /* AdCapLines lines of AdCapRows rows of
                             * AdCapW pixels */
   int32_t  *AdW[2];        /* width of each line */
   uint8_t  *AdChg[2];      /* AdCapLines lines of AdMStride bytes:
                             * 0xFF where the pixel differs from the
                             * field two before in any of the line's
                             * rows, or that is unknown */
   uint8_t  *AdLineMask;    /* 2 x AdMStride bytes: the motion found in
                             * a line, and that widened */
   int32_t   AdCapW;
   int32_t   AdCapLines;
   int32_t   AdCapRows;     /* surface rows per line */
   int32_t   AdMStride;
   int32_t   AdIdx;
   unsigned  AdHistCount;   /* fields of usable history, up to 2 */
   bool      AdParity;      /* the previous field's */
   int32_t   AdPrevX;
   int32_t   AdPrevY;
   int32_t   AdPrevH;
   int32_t   AdPrevSurfW;
   int32_t   AdPrevRows;
} Deinterlacer;

void     Deinterlacer_Init(Deinterlacer *d);
void     Deinterlacer_Cleanup(Deinterlacer *d);

void     Deinterlacer_SetType(Deinterlacer *d, unsigned t);
unsigned Deinterlacer_GetType(const Deinterlacer *d);

/* Sizes the current type's history for surfaces up to @max_w pixels
 * wide and interlaced pictures up to @max_h lines tall, each line
 * @rows surface rows (ADAPTIVE through Deinterlacer_ProcessRows; 1
 * otherwise), and frees what another type kept; @max_w 0 frees
 * everything.  Call it at load and after a type change, never per
 * frame: Process allocates nothing, and a picture larger than what was
 * reserved (or a failed allocation, reported by a false return) is
 * deinterlaced as by WEAVE (FASTMAD) or BOB_OFFSET (ADAPTIVE). */
bool     Deinterlacer_Reserve(Deinterlacer *d, int32_t max_w, int32_t max_h,
            int32_t rows);

void     Deinterlacer_Process(Deinterlacer *d, MDFN_Surface *surface,
            MDFN_Rect *DisplayRect, int32_t *LineWidths, const bool field);

/* Enlarged output: each scanout line is @rows rows of @surface, @rows
 * times as wide; DisplayRect and LineWidths stay in lines and original
 * pixels (LineWidths[0] is set as by Process).  ADAPTIVE deinterlaces a
 * line's rows together (see Deinterlacer.c); any other type, and
 * @rows 1, is passed to Deinterlacer_Process unchanged, which only
 * suits @rows 1. */
void     Deinterlacer_ProcessRows(Deinterlacer *d, MDFN_Surface *surface,
            MDFN_Rect *DisplayRect, int32_t *LineWidths, const bool field,
            int32_t rows);

void     Deinterlacer_ClearState(Deinterlacer *d);

#ifdef __cplusplus
}
#endif

#endif
