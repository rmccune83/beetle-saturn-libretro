/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* vdp1_hwr.h - VDP1 hardware (GPU) shadow renderer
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

#ifndef __MDFN_SS_VDP1_HWR_H
#define __MDFN_SS_VDP1_HWR_H

#include <stddef.h>
#include <stdint.h>
#include <boolean.h>

/*
 * The software VDP1 renderer is always authoritative; nothing in here may
 * alter emulated state.
 *
 * When VDP1_HWR_Active is false (the default, renderer "software"), none
 * of the other functions are called except VDP1_HWR_Init() and
 * VDP1_HWR_Kill().  Builds without HAVE_VDP1_HWR get the stubs below.
 */
enum
{
 VDP1_RENDERER_SOFTWARE = 0,
 VDP1_RENDERER_OPENGL
};

#ifdef HAVE_VDP1_HWR

extern bool VDP1_HWR_Active;

/*
 * Call from the thread that loads the game, after VDP1_Init().  If the
 * hardware renderer can't be brought up, a warning is logged and
 * VDP1_HWR_Active stays false.
 *
 * scale: 1 to only compare against the software renderer.  More than 1 to
 * draw that many times larger in each direction and make the result
 * available for display (see VDP1_HWR_DisplaySeq()); no comparison is
 * made then.
 * fill_gaps: see the output pass in vdp1_hwr.c; only with scale above 1.
 * triangles: draw opaque sprites and polygons as triangles instead of line
 * by line; only with scale above 1.
 * mesh_blend: draw mesh sprites and polygons half-transparent instead of
 * as a checkerboard where possible; only with scale above 1.
 * subpixel: draw polygons, distorted sprites and lines with their corners
 * where the game calculated them (see subpix.h; SUBPIX_Init() turns the
 * tracker on); only with scale above 1.
 * sprite_filter: smooth the edges in sprites; only with scale above 1.
 */
void VDP1_HWR_Init(unsigned renderer, unsigned scale, bool fill_gaps, bool triangles, bool mesh_blend, bool subpixel, bool sprite_filter);
void VDP1_HWR_Kill(void);

/* Discards any capture in progress (reset, save state load). */
void VDP1_HWR_Invalidate(void);

/* Drawing (a pass through the command table) is starting; the draw
   framebuffer is VDP1_FBDrawWhichPtr. */
void VDP1_HWR_PassBegin(void);

/* Once for each drawing command, after the software renderer's setup for
   the command has run, and before any of its pixels are drawn.
   cmd_addr: where the command was fetched from, an index into VDP1_VRAM[]. */
void VDP1_HWR_CmdBegin(const uint16_t* cmd_data, uint32_t cmd_addr);

/* Once for each drawing command, after the software renderer has drawn
   all of its pixels. */
void VDP1_HWR_CmdEnd(const uint16_t* cmd_data);

/* Drawing has ended; aborted if it was cut short (possibly in the middle
   of a primitive). */
void VDP1_HWR_PassEnd(bool aborted);

/* The CPU has written to the draw framebuffer. */
void VDP1_HWR_FBWrite(void);

/* The CPU has written to the FBCR register. */
void VDP1_HWR_FBCRWrite(void);

/* The CPU has written to VRAM; word_addr is the index into VDP1_VRAM[]. */
void VDP1_HWR_VRAMWrite(uint32_t word_addr);

/* Vertical blanking has ended, and the framebuffers have been swapped if
   they were going to be. */
void VDP1_HWR_FrameStart(void);

/*
 * For the emulation thread, any time during the frame that
 * VDP1_HWR_FrameStart() began: non-zero if an enlarged copy of the
 * displayed framebuffer is going to be available for this frame.  Zero
 * whenever the enlarged framebuffer can't be vouched for (nothing drawn by
 * the GPU, CPU writes, rotated or 8bpp framebuffer, ...), in which case
 * the software renderer's framebuffer is what there is to show.
 */
uint32_t VDP1_HWR_DisplaySeq(void);

/*
 * For the threads that draw the display (any number at a time): waits for the copy that
 * VDP1_HWR_DisplaySeq() promised, and returns the rows that correspond to
 * line 'line' of the original framebuffer: *scale rows of 352 * *scale
 * words each, *pitch words apart.  Returns NULL if the copy couldn't be
 * made.  The pointer stays good until the frame after the next one has
 * begun.
 *
 * *mask_offs: 0, or (mesh_blend) where in each row a bitmap follows the
 * 352 * *scale words, one bit per word (lowest bit first), of the words
 * that are part of a mesh to be shown half-transparent: such a word and
 * the word *scale words to its left or right (whichever is marked too;
 * the other half of the mesh) are each mixed with the other layers, and
 * the two results averaged.
 */
const uint16_t* VDP1_HWR_DisplayRows(uint32_t seq, unsigned line, unsigned* scale, size_t* pitch, size_t* mask_offs);

/*
 * How many times larger than the original the displayed picture is, in
 * each direction: the scale given to VDP1_HWR_Init() when the renderer came
 * up and draws for display, else 1.  Fixed from VDP1_HWR_Init() to
 * VDP1_HWR_Kill().
 */
unsigned VDP1_HWR_OutScale(void);

#else

#define VDP1_HWR_Active 0
#define VDP1_HWR_Init(renderer, scale, fill_gaps, triangles, mesh_blend, subpixel, sprite_filter) ((void)0)
#define VDP1_HWR_Kill() ((void)0)
#define VDP1_HWR_Invalidate() ((void)0)
#define VDP1_HWR_PassBegin() ((void)0)
#define VDP1_HWR_CmdBegin(cmd_data, cmd_addr) ((void)0)
#define VDP1_HWR_CmdEnd(cmd_data) ((void)0)
#define VDP1_HWR_PassEnd(aborted) ((void)0)
#define VDP1_HWR_FBWrite() ((void)0)
#define VDP1_HWR_FBCRWrite() ((void)0)
#define VDP1_HWR_VRAMWrite(word_addr) ((void)0)
#define VDP1_HWR_FrameStart() ((void)0)
#define VDP1_HWR_DisplaySeq() ((uint32_t)0)
#define VDP1_HWR_OutScale() 1u

#endif

#endif
