/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* subpix.h - Recovery of the vertex coordinate fractions that games round away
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

#ifndef __MDFN_SS_SUBPIX_H
#define __MDFN_SS_SUBPIX_H

#include <stdint.h>
#include <boolean.h>

/*
 * See subpix.inc for how it works.  Nothing in here may alter emulated
 * state; the only consumer is the VDP1 GPU renderer (vdp1_hwr.c), when
 * drawing larger than the original.  Builds without HAVE_VDP1_HWR get the
 * stubs below.
 */

/* Fractions are passed on in units of 1/SUBPIX_ONE pixel. */
#define SUBPIX_ONE 4096

/* The furthest a vertex can be moved, in pixels. */
#define SUBPIX_MAX 7

/* In place of a fraction: not known. */
#define SUBPIX_UNKNOWN (-0x8000)

#ifdef HAVE_VDP1_HWR

/* Whether the SH-2s are being followed.  Only changes when a game is
   loaded or closed. */
extern bool SUBPIX_Active;

/*
 * Looks up the fractions of count coordinates in VDP1 VRAM, starting at
 * word address addr.  words are the coordinates as the VDP1 fetched them;
 * the fraction of one that isn't what was last seen being written there is
 * unknown.
 */
void SUBPIX_GetVRAM(uint32_t addr, const uint16_t* words, unsigned count, int16_t* out);

/* The VDP1 starts to draw; helps to tell the game's calculations for one
   frame from those for the next. */
void SUBPIX_DrawStart(void);

/*
 * The rest is for the SH-2 and SCU code; only to be called when
 * SUBPIX_Active is true.
 */

/* The slave SH-2 is about to execute an instruction (when it's run by
   SH7095_RunSlaveUntil()). */
void SUBPIX_FollowSlave(void);

/* DMA has copied size bytes (1, 2 or 4) from src to dst, both physical
   addresses. */
void SUBPIX_DMACopy(uint32_t src, uint32_t dst, unsigned size);

#else

#define SUBPIX_Active 0
#define SUBPIX_FollowSlave() ((void)0)
#define SUBPIX_DMACopy(src, dst, size) ((void)0)
#define SUBPIX_Reset() ((void)0)
#define SUBPIX_Kill() ((void)0)

#endif

#endif
