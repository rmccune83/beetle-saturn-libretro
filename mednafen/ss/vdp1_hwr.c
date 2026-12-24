/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* vdp1_hwr.c - VDP1 hardware (GPU) shadow renderer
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
 * The software renderer in vdp1*.c keeps running unmodified and remains the
 * only thing the emulated system, save states and VDP2 ever see.  This file
 * taps the command stream at command boundaries, and replays it on a thread
 * of its own into an OpenGL framebuffer of 16-bit integers: the raw VDP1
 * framebuffer words, not colours.
 *
 * The VDP1 doesn't draw triangles: a quad is a series of lines swept
 * between two edges, each line a Bresenham walk with an extra "anti-alias"
 * pixel at every step along the minor axis, and each line of a sprite
 * reads one row of the texture.  The GPU path does the same:
 *
 *  - The emulation thread records each drawing command along with the
 *    state it depends on (clipping, local coordinates, Gouraud table, the
 *    software renderer's own setup), and keeps the render thread's copy of
 *    VRAM up to date.
 *
 *  - The render thread runs the edge steppers (the same code the software
 *    renderer uses) to get the end points of every line of the primitive,
 *    and sends each line to the GPU as one instance.
 *
 *  - The GPU draws a thin quad around each line, and the fragment shader
 *    decides with integer arithmetic whether a pixel is one the VDP1 would
 *    plot for that line, which texel and Gouraud value it gets, and how it
 *    is written.  Texels are read from a texture holding all of VRAM.
 *
 * Commands the GPU path doesn't handle (8bpp and double-interlace
 * framebuffers, coordinates that wrap, system clipping larger than the
 * framebuffer) are "drawn" by copying their bounding box out of the
 * software framebuffer once the software renderer has finished with them.
 *
 * At scale 1, each pass is read back at its end and compared against the
 * software framebuffer, with statistics logged periodically; nothing is
 * displayed.  At scale 2 and above, primitives are drawn by the VDP1's own
 * rules on coordinates multiplied by the scale (or, for opaque sprites and
 * polygons, as triangles), and the enlarged framebuffer is handed to the
 * VDP2 renderer for display.
 *
 * Hand-over between the threads: passes are written into a ring of fixed
 * slots, allocated at load, with an acquire/release cursor each way and an
 * eventcount to park on.  At scale 1 a pass the render thread has no room
 * for is dropped; above it, the emulation thread waits for room, since
 * what is drawn is displayed.
 *
 * In the background (iOS), nothing may be sent to the GPU.  The render
 * thread therefore only has a GL context while it holds the GPU gate:
 *
 *            foreground, gate entered, context made
 *   no context ------------------------------------> context
 *              <------------------------------------
 *         background or unload: context destroyed, gate left
 *
 * On the way to the background, the main thread closes the gate and waits
 * until the render thread has left it.  That covers making and destroying
 * the context as much as drawing, and a game loaded in the background gets
 * its context once the app is in the foreground.  Nothing on the GPU
 * outlives a stay in the background, so there is nothing to clean up later.
 *
 * Each context has a number, and each slot that of the context it was
 * recorded for.  The render thread goes on emptying the ring without a
 * context, but only draws the slots meant for the one it has; for the rest
 * it reports output copies as done without making them.  So no thread ever
 * waits for the app to come back, whatever was published when; sprites are
 * displayed at the original size until the game has drawn them again.
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include <libretro.h>
#include <rthreads/rthreads.h>
#include <features/features_cpu.h>
#include <compat/strl.h>

#include "../thread_eventcount.h"
#include "ss.h"
#include "vdp1.h"
#include "vdp1_common.h"
#include "vdp1_hwr.h"
#include "vdp1_glctx.h"
#include "vdp1_hwr_shaders.h"

extern retro_log_printf_t log_cb;

#define HWR_MIN(a, b) (((a) < (b)) ? (a) : (b))
#define HWR_MAX(a, b) (((a) > (b)) ? (a) : (b))

bool VDP1_HWR_Active = false;

#define FBW 512
#define FBH 256
#define FBWords ((size_t)FBW * FBH)
#define VRAMWords ((size_t)0x40000)

/* Limits on what the GPU path takes; anything else is copied from the
   software framebuffer. */
#define CoordMin (-1024)
#define CoordMax 1023
#define ExtentMax 1365	/* Longer lines overflow the VDP1's 13-bit error accumulators. */

/*
 * Ring of pass buffers.  A slot holds a whole pass or a piece of one;
 * the render thread carries a pass over from one piece to the next.  The
 * largest record (the whole of VRAM) is a quarter of a slot.
 */
#define HWR_QSLOTS 32
#define HWR_SLOT_WORDS ((size_t)0x80000)

enum
{
 /* x, y, w, h, followed by w * h framebuffer words. */
 OP_UPLOAD = 1,

 /* address(low 16 bits, high bits), count(low 16 bits, high bits),
    followed by count VRAM words. */
 OP_VRAM,

 /* PR__COUNT words; see the PR_* enum below. */
 OP_PRIM,

 /* Like OP_VRAM, but preceded by one more word: the line of the preceding
    sprite (counting down, as PrimData.iter does) that was next to be drawn
    when VRAM was written.  Only directly follows OP_PRIM or another
    OP_VRAM_AT or OP_EOS_AT. */
 OP_VRAM_AT,

 /* Line of the preceding sprite that was next to be drawn (as with
    OP_VRAM_AT), new state of FBCR's even/odd coordinate select bit. */
 OP_EOS_AT,

 /* Start of a pass: framebuffer number, whether the GPU's copy of it is
    still current (no upload follows), whether a new epoch begins. */
 OP_TARGET,

 /* Make the output copy of a framebuffer: framebuffer number, sequence
    number (low 16 bits, high bits). */
 OP_PRESENT,

 /* End of a pass: GPU primitive count, fallback count, the emulation
    thread's counters (END_COUNTERS 32-bit values, low half first), and at
    scale 1 FBWords framebuffer words to compare against. */
 OP_END
};

/* The emulation thread's counters, carried in OP_END so the render
   thread can report them without anything shared. */
enum
{
 EC_SKIPPED = 0,	/* Passes not handed over: aborted, CPU writes. */
 EC_DROPPED,		/* Passes dropped because the render thread was behind. */
 EC_FB_MODE,		/* Software copies: framebuffer mode, */
 EC_SYSCLIP,		/* ...system clip, */
 EC_COORDS,		/* ...coordinates out of range, */
 EC_EXTENT,		/* ...too large. */
 END_COUNTERS
};

/*
 * What the software renderer worked out when it set the command up,
 * copied as is.  The vertices and the Gouraud table could be read again,
 * but the game may have changed the table in the meantime; and there's no
 * point in redoing the calculations anyway.
 */
typedef struct
{
 EdgeStepper e0, e1;
 VileTex big_t;
 int32_t iter;
 uint32_t tex_base;
} PrimSetup;

#define PrimSetupWords ((sizeof(PrimSetup) + 1) / 2)

enum
{
 PR_CMD = 0,		/* The 16 words of the command. */
 PR_G0 = 16,		/* Gouraud table, 4 words. */
 PR_LX = 20, PR_LY,	/* Local coordinates. */
 PR_SCX, PR_SCY,	/* System clip, as stored (13 bits). */
 PR_UX0, PR_UY0, PR_UX1, PR_UY1,	/* User clip, as stored (13 bits). */
 PR_FLAGS,
 PR_CLUT,		/* Colour lookup table as latched by the VDP1, 16 words (sprites in colour mode 1 only). */
 PR_SETUP = PR_CLUT + 16	/* PrimSetup (sprites and polygons only). */
};

#define PR__COUNT (PR_SETUP + PrimSetupWords)

#define PRF_EOS 0x1	/* FBCR even/odd coordinate select, for high-speed shrink. */

/*
 * Every pixel the GPU draws is tagged with the category of the primitive
 * that drew it, so mismatches can be attributed.  0 means the pixel was
 * last written by a copy from the software framebuffer.
 */
enum
{
 CAT_TYPE_MASK = 0x07,	/* Command type, 0...7 */
 CAT_GOURAUD   = 0x08,
 CAT_RMW       = 0x10,	/* Reads the framebuffer: half-transparency, shadow, MSB on */
 CAT_MESH      = 0x20,
 CAT_UCLIP     = 0x40,
 CAT_GPU       = 0x80,	/* Always set for GPU-drawn pixels. */
 CAT_SWCOPY    = 0x01,	/* Without CAT_GPU: copied from the software framebuffer in the middle of a pass. */
 CAT_FILLED    = 0x02,	/* Without CAT_GPU: filled in by the output pass. */

 /* Not a category: set on the GPU's pixels (above the 8 bits of category)
    where a mesh, or its hole, is to be mixed by the VDP2 renderer
    (mesh_blend); passed on to it in the output copies. */
 CAT_MESHAREA  = 0x100
};

/*
 * Settings, fixed from VDP1_HWR_Init() to VDP1_HWR_Kill().
 */
static unsigned Scale = 1;
static bool FillGaps = false;
static bool Triangles = false;	/* Opaque sprites and polygons as triangles; see the tri shaders. */
static bool MeshBlend = false;	/* Mesh primitives half-transparent; see the line fragment shader and VDP1_HWR_DisplayRows(). */

/* Words per row of the output copies: 352 * Scale pixels, and with
   MeshBlend the bitmap of pixels the VDP2 renderer is to mix as a mesh
   (one bit each). */
static unsigned PresentRowWords = 352;

/*
 * Shared between the threads.  Each cursor is written by one thread only
 * (release) and read by the other (acquire); the eventcounts are only for
 * parking.
 */
static uint16_t* SlotMem;			/* HWR_QSLOTS * HWR_SLOT_WORDS */
static size_t SlotLen[HWR_QSLOTS];		/* These three are written before the slot is published. */
static int SlotContext[HWR_QSLOTS];		/* Number of the context it was recorded for. */
static uint32_t SlotPresent[HWR_QSLOTS];	/* Sequence number of the output copy it asks for; 0 if none. */
static retro_atomic_int_t QPush;		/* Emulation thread: slots published. */
static retro_atomic_int_t QPop;			/* Render thread: slots finished with (free again). */
static retro_atomic_int_t RTExitReq;		/* Emulation thread: 1 when the render thread is to exit. */
static retro_atomic_int_t RTInitStatus;		/* Render thread: RTI_*. */
static retro_atomic_int_t PresentProgress;	/* Render thread: sequence number * 16 + bands of it copied. */
static retro_eventcount_t QSpaceEC;		/* A slot came free. */
static retro_eventcount_t PresentEC;		/* Output copy progress, and the render thread's init status. */
static unsigned ECInitMask;	/* Which of the two eventcounts are initialized. */
static sthread_t* RThread;
static char RTInfo[256];			/* Render thread: GL renderer string, or why init failed. */
static retro_atomic_int_t ContextNum;		/* Render thread: number of the context there is; 0 if none. */

enum { RTI_UP = 1, RTI_WAITING /* for the foreground */, RTI_FAILED };

/*
 * The GPU gate, and what else SetBackground() uses.  Set up by the first
 * VDP1_HWR_Init() and there until the process ends, whatever becomes of
 * renderers and render threads: the main thread may be in SetBackground()
 * at any time.
 */
#define GATE_CLOSED 1	/* Main thread: in the background, or not known yet. */
#define GATE_HELD   2	/* Render thread: may use the GPU, or is backing out. */
static retro_atomic_int_t Gate;			/* Sum of the two. */
static retro_eventcount_t GateEC;		/* The gate was left; for the main thread. */
static retro_eventcount_t QWakeEC;		/* Work, the exit request, or the gate having opened or closed, for the render thread. */
static bool GateReady;				/* Emulation thread */

#define PresentBands 8
#define PresentBandLines (FBH / PresentBands)

static uint16_t* PresentBuf[2];	/* PresentRowWords by FBH * Scale words; sequence number & 1 selects. */
static uint32_t PresentBufSeq[2];	/* Render thread writes, before publishing PresentProgress. */

/*
 * Emulation thread state.
 */
static uint32_t ProdPush;	/* Slots published. */
static int CurContext;		/* Number of the context being recorded for. */
static uint32_t CurPresent;	/* For SlotPresent of the slot being filled. */
static bool CurOpen;		/* Slot ProdPush % HWR_QSLOTS is ours, and being filled. */
static uint16_t* CurBuf;
static size_t CurLen;
static size_t OpenPrimOffs;	/* Offset in CurBuf of the OP_PRIM of the GPU primitive being drawn; NO_OPEN_PRIM if none. */
#define NO_OPEN_PRIM ((size_t)-1)

static bool PassValid;
static bool PassDirty;
static uint32_t PassPrims, PassFallbacks;
static unsigned PassChunkPrims;	/* Primitives in the current piece of the pass. */
static uint32_t VRAMDirtyMin, VRAMDirtyMax;	/* Word addresses; min > max when nothing is dirty. */
static int32_t VRAMDirtyIter;			/* Drawing progress of the sprite being drawn when the dirty range was started. */
static uint32_t EmuCounters[END_COUNTERS];

static struct
{
 bool valid;
 bool gpu;
 bool textured;	/* A sprite the GPU path took; VRAM writes while it's being drawn need to be placed. */
 bool eos;	/* State of FBCR's even/odd coordinate select bit as the render thread knows it for this sprite. */
} Pending;

/*
 * What each software framebuffer held when the last pass that drew into it
 * ended, provided that the pass got to the render thread.  If the
 * framebuffer still holds exactly that, then the GPU's copy of it is
 * current: the next pass can draw on top of it, and it can be displayed.
 * Comparing is cheap, and catches everything that could have changed the
 * framebuffer in the meantime (erase, CPU writes, save state loads)
 * without a hook for each.
 */
static uint16_t LastEnd[2][FBW * FBH];
static bool LastEndValid[2];
static uint32_t LastEndGen[2];
static unsigned PassWhich;

/*
 * The output pass needs to know which pixels were drawn since a
 * framebuffer last became the one being drawn into, as opposed to left
 * over from before (games don't have to erase).  The first pass after the
 * swap starts a new "epoch".
 */
static bool NewEpoch[2];
static const uint16_t* LastDrawPtr;

static uint32_t DispSeq;	/* Of the frame being displayed; 0 if there's no enlarged copy to show. */
static uint32_t PresentSeqCounter;
static struct
{
 bool valid;
 unsigned which;
 uint32_t gen;
 uint32_t seq;
} LastPresent;

/*
 * Testing aid, and the one exception to this file never altering emulated
 * state: if the environment variable MDFN_SS_VDP1_HWR_FORCEMODES is set to
 * a non-zero number, the colour calculation bits (and MSB on) of the
 * drawing commands in VRAM are overwritten at the start of each pass, so
 * that all the ways of writing a pixel get exercised with whatever a game
 * happens to draw.  The game will look wrong, and its save states are not
 * to be trusted.
 */
static unsigned ForceModes;
static uint32_t ForceModesCounter;

static void ApplyForceModes(void)
{
 static const uint16_t modes[8] = { 0x0001, 0x0003, 0x8000, 0x0002, 0x0005, 0x0007, 0x0000, 0x0004 };
 uint32_t addr = 0;
 int32_t ret_addr = -1;
 unsigned n;

 ForceModesCounter++;

 for(n = 0; n < 4096; n++)
 {
  uint16_t* const c = &VDP1_VRAM[addr];

  if(c[0] & 0x8000)
   break;

  if(!(c[0] & 0x4000))
  {
   if((c[0] & 0xF) >= 0xC)
    break;

   if(!(c[0] & 0x8))
   {
    /* ForceModes == 1: a different mode for each command, changing every
       pass.  Otherwise: mode number ForceModes - 2. */
    const uint16_t m = modes[(ForceModes == 1) ? ((n + ForceModesCounter) & 0x7) : ((ForceModes - 2) & 0x7)];

    c[2] = (c[2] & ~0x8007) | m;
   }
  }

  addr = (addr + 0x10) & 0x3FFFF;
  switch((c[0] >> 12) & 0x3)
  {
   case 0:
	break;

   case 1:
	addr = (c[1] << 2) &~ 0xF;
	break;

   case 2:
	if(ret_addr < 0)
	 ret_addr = addr;

	addr = (c[1] << 2) &~ 0xF;
	break;

   case 3:
	if(ret_addr >= 0)
	{
	 addr = ret_addr;
	 ret_addr = -1;
	}
	break;
  }
 }
}

/*
 * Vertices of a drawing command, with local coordinates applied; shared by
 * both threads.  Returns the number of vertices that are used.
 */
static unsigned ComputeVerts(const uint16_t* cmd, const int32_t lx, const int32_t ly, int32_t (*v)[2])
{
 unsigned n = 4;
 unsigned i;

 switch(cmd[0] & 0x7)
 {
  case 0x0:	/* Normal sprite */
	{
	 const uint32_t w = ((cmd[0x5] >> 8) & 0x3F) << 3;
	 const uint32_t h = cmd[0x5] & 0xFF;

	 v[0][0] = sign_x_to_s32(13, cmd[0x6]) + lx;
	 v[0][1] = sign_x_to_s32(13, cmd[0x7]) + ly;

	 v[1][0] = v[0][0] + (HWR_MAX(w, 1) - 1);
	 v[1][1] = v[0][1];

	 v[2][0] = v[1][0];
	 v[2][1] = v[0][1] + (HWR_MAX(h, 1) - 1);

	 v[3][0] = v[0][0];
	 v[3][1] = v[2][1];
	}
	break;

  case 0x1:	/* Scaled sprite */
	{
	 const unsigned zp = (cmd[0] >> 8) & 0xF;
	 const int32_t zp_x = sign_x_to_s32(13, cmd[0x6]);
	 const int32_t zp_y = sign_x_to_s32(13, cmd[0x7]);
	 const int32_t disp_w = sign_x_to_s32(13, cmd[0x8]);
	 const int32_t disp_h = sign_x_to_s32(13, cmd[0x9]);
	 const int32_t alt_x = sign_x_to_s32(13, cmd[0xA]);
	 const int32_t alt_y = sign_x_to_s32(13, cmd[0xB]);

	 for(i = 0; i < 4; i++)
	 {
	  v[i][0] = zp_x;
	  v[i][1] = zp_y;
	 }

	 switch(zp >> 2)
	 {
	  case 0x0:
		v[2][1] = alt_y;
		v[3][1] = alt_y;
		break;

	  case 0x1:
		v[2][1] += disp_h;
		v[3][1] += disp_h;
		break;

	  case 0x2:
		v[0][1] -= disp_h >> 1;
		v[1][1] -= disp_h >> 1;
		v[2][1] += (disp_h + 1) >> 1;
		v[3][1] += (disp_h + 1) >> 1;
		break;

	  case 0x3:
		v[0][1] -= disp_h;
		v[1][1] -= disp_h;
		break;
	 }

	 switch(zp & 0x3)
	 {
	  case 0x0:
		v[1][0] = alt_x;
		v[2][0] = alt_x;
		break;

	  case 0x1:
		v[1][0] += disp_w;
		v[2][0] += disp_w;
		break;

	  case 0x2:
		v[0][0] -= disp_w >> 1;
		v[1][0] += (disp_w + 1) >> 1;
		v[2][0] += (disp_w + 1) >> 1;
		v[3][0] -= disp_w >> 1;
		break;

	  case 0x3:
		v[0][0] -= disp_w;
		v[3][0] -= disp_w;
		break;
	 }

	 for(i = 0; i < 4; i++)
	 {
	  v[i][0] += lx;
	  v[i][1] += ly;
	 }
	}
	break;

  case 0x6:	/* Line */
	n = 2;
	/* Fall through */
  default:	/* Distorted sprite, polygon, polyline */
	for(i = 0; i < 4; i++)
	{
	 v[i][0] = sign_x_to_s32(13, cmd[0x6 + (i << 1)]) + lx;
	 v[i][1] = sign_x_to_s32(13, cmd[0x7 + (i << 1)]) + ly;
	}
	break;
 }

 return n;
}

/*
 *
 * Emulation thread side
 *
 */

/* Not in the middle of a pass: records for the context there is from here
   on.  Returns false if there is none.  A new one has nothing in it yet. */
static bool SyncContext(void)
{
 const int num = retro_atomic_load_acquire_int(&ContextNum);

 if(num && num != CurContext)
 {
  VDP1_HWR_Invalidate();
  CurContext = num;
 }

 return num != 0;
}

/* Takes the next slot for filling.  At scale 1 a full ring means the pass
   is dropped; above it, waits for the render thread to free a slot. */
static bool AcquireSlot(void)
{
 const unsigned slot = ProdPush % HWR_QSLOTS;

 while((uint32_t)(ProdPush - (uint32_t)retro_atomic_load_acquire_int(&QPop)) >= HWR_QSLOTS)
 {
  int key;

  if(Scale <= 1)
  {
   EmuCounters[EC_DROPPED]++;
   return false;
  }

  key = retro_eventcount_prepare_wait(&QSpaceEC);
  if((uint32_t)(ProdPush - (uint32_t)retro_atomic_load_acquire_int(&QPop)) >= HWR_QSLOTS)
   retro_eventcount_commit_wait(&QSpaceEC, key);
  else
   retro_eventcount_cancel_wait(&QSpaceEC);
 }

 CurBuf = SlotMem + (size_t)slot * HWR_SLOT_WORDS;
 CurLen = 0;
 CurOpen = true;
 OpenPrimOffs = NO_OPEN_PRIM;

 return true;
}

/* Hands the first len words of the current slot to the render thread. */
static void PublishSlot(size_t len)
{
 SlotLen[ProdPush % HWR_QSLOTS] = len;
 SlotContext[ProdPush % HWR_QSLOTS] = CurContext;
 SlotPresent[ProdPush % HWR_QSLOTS] = CurPresent;
 CurPresent = 0;
 ProdPush++;
 retro_atomic_store_release_int(&QPush, (int)ProdPush);
 retro_eventcount_notify(&QWakeEC);
 CurOpen = false;
}

/*
 * Publishes what there is of the pass and continues it in a new slot.  A
 * GPU primitive that's still being drawn moves along to the new slot with
 * the VRAM writes recorded during it, which must follow it.  Returns false
 * if the pass can't go on.
 */
static bool HandOver(void)
{
 const size_t keep_from = (OpenPrimOffs != NO_OPEN_PRIM) ? OpenPrimOffs : CurLen;
 const size_t carry = CurLen - keep_from;
 const uint16_t* const carry_src = CurBuf + keep_from;

 PublishSlot(keep_from);

 if(!AcquireSlot())
 {
  PassValid = false;
  return false;
 }

 if(carry)
 {
  /* Slots are distinct memory; the old one isn't reused until the render
     thread is done with it, which it can't be before this is published. */
  memcpy(CurBuf, carry_src, carry * sizeof(uint16_t));
  CurLen = carry;
  OpenPrimOffs = 0;
 }

 return true;
}

/* Grows the current pass by n words, returning where they go, or NULL if
   the pass can't take them. */
static uint16_t* AppendWords(const size_t n)
{
 uint16_t* ret;

 if(!PassValid)
  return NULL;

 if((CurLen + n) > HWR_SLOT_WORDS)
 {
  if(!HandOver())
   return NULL;

  if((CurLen + n) > HWR_SLOT_WORDS)
  {
   PassValid = false;
   return NULL;
  }
 }

 ret = CurBuf + CurLen;
 CurLen += n;

 return ret;
}

static void AppendUpload(const int32_t x, const int32_t y, const int32_t w, const int32_t h)
{
 uint16_t* const b = AppendWords(5 + (size_t)w * h);
 int32_t yy;

 if(!b)
  return;

 b[0] = OP_UPLOAD;
 b[1] = x;
 b[2] = y;
 b[3] = w;
 b[4] = h;

 for(yy = 0; yy < h; yy++)
  memcpy(&b[5 + (size_t)yy * w], &VDP1_FBDrawWhichPtr[((y + yy) << 9) + x], w * sizeof(uint16_t));
}

static void AppendVRAM(const uint32_t addr, const uint32_t count, const bool at, const int32_t iter)
{
 uint16_t* b = AppendWords(5 + (at ? 1 : 0) + (size_t)count);

 if(!b)
  return;

 if(at)
 {
  b[0] = OP_VRAM_AT;
  b[1] = (uint16_t)(int16_t)iter;
  b++;
 }
 else
  b[0] = OP_VRAM;
 b[1] = addr & 0xFFFF;
 b[2] = addr >> 16;
 b[3] = count & 0xFFFF;
 b[4] = count >> 16;
 memcpy(&b[5], &VDP1_VRAM[addr], count * sizeof(uint16_t));
}

static INLINE void FlushVRAMDirty(const bool at)
{
 if(MDFN_UNLIKELY(VRAMDirtyMin <= VRAMDirtyMax))
 {
  AppendVRAM(VRAMDirtyMin, VRAMDirtyMax + 1 - VRAMDirtyMin, at, VRAMDirtyIter);
  VRAMDirtyMin = ~0U;
  VRAMDirtyMax = 0;
 }
}

static INLINE bool FBModeSupported(void)
{
 return !(VDP1_TVMR & VDP1_TVMR_8BPP) && !(VDP1_FBCR & VDP1_FBCR_DIE);
}

/*
 * A conservative bounding box, in framebuffer coordinates, of the pixels a
 * drawing command may touch (before clipping).  Returns false if no
 * trustworthy box could be calculated.
 */
static bool GetCmdBBox(const uint16_t* cmd, int32_t* const bx0, int32_t* const by0, int32_t* const bx1, int32_t* const by1)
{
 int32_t v[4][2];
 const unsigned n = ComputeVerts(cmd, VDP1_LocalX, VDP1_LocalY, v);
 int32_t x0 = 0x7FFFFFFF, y0 = 0x7FFFFFFF, x1 = -0x7FFFFFFF, y1 = -0x7FFFFFFF;
 unsigned i;

 for(i = 0; i < n; i++)
 {
  /* The software renderer's coordinates wrap; don't try to reason about
     it, just let the caller use something bigger. */
  if(v[i][0] < CoordMin || v[i][0] > CoordMax || v[i][1] < CoordMin || v[i][1] > CoordMax)
   return false;

  x0 = HWR_MIN(x0, v[i][0]);
  y0 = HWR_MIN(y0, v[i][1]);
  x1 = HWR_MAX(x1, v[i][0]);
  y1 = HWR_MAX(y1, v[i][1]);
 }

 /* + 1 for anti-aliasing pixels. */
 *bx0 = x0 - 1;
 *by0 = y0 - 1;
 *bx1 = x1 + 1;
 *by1 = y1 + 1;

 return true;
}

static void AppendFallback(const uint16_t* cmd)
{
 const int32_t cx1 = VDP1_SysClipX & 0x3FF;
 const int32_t cy1 = VDP1_SysClipY & 0x3FF;
 int32_t x0, y0, x1, y1;

 /* Drawing can wrap around in the framebuffer when the system clip is
    larger than it, or the layout is something other than 512x256 16bpp;
    copy everything. */
 if(cx1 >= FBW || cy1 >= FBH || !FBModeSupported())
 {
  AppendUpload(0, 0, FBW, FBH);
  return;
 }

 if(GetCmdBBox(cmd, &x0, &y0, &x1, &y1))
 {
  x0 = HWR_MAX(x0, 0);
  y0 = HWR_MAX(y0, 0);
  x1 = HWR_MIN(x1, cx1);
  y1 = HWR_MIN(y1, cy1);
 }
 else
 {
  x0 = 0;
  y0 = 0;
  x1 = cx1;
  y1 = cy1;
 }

 if(x0 <= x1 && y0 <= y1)
  AppendUpload(x0, y0, x1 + 1 - x0, y1 + 1 - y0);
}

/*
 * Decides whether a drawing command is something the GPU path handles, and
 * if so, records it.  Returns true if the command is taken care of (which
 * includes it not drawing anything at all).
 */
static bool SetupPrim(const uint16_t* cmd)
{
 const uint16_t mode = cmd[0x2];
 uint16_t* r;

 if(!FBModeSupported())
 {
  EmuCounters[EC_FB_MODE]++;
  return false;
 }

 if((VDP1_SysClipX & 0x3FF) >= FBW || (VDP1_SysClipY & 0x3FF) >= FBH)
 {
  EmuCounters[EC_SYSCLIP]++;
  return false;
 }

 {
  int32_t v[4][2];
  const unsigned n = ComputeVerts(cmd, VDP1_LocalX, VDP1_LocalY, v);
  int32_t x0 = 0x7FFFFFFF, y0 = 0x7FFFFFFF, x1 = -0x7FFFFFFF, y1 = -0x7FFFFFFF;
  unsigned i;

  for(i = 0; i < n; i++)
  {
   if(v[i][0] < CoordMin || v[i][0] > CoordMax || v[i][1] < CoordMin || v[i][1] > CoordMax)
   {
    EmuCounters[EC_COORDS]++;
    return false;
   }

   x0 = HWR_MIN(x0, v[i][0]);
   y0 = HWR_MIN(y0, v[i][1]);
   x1 = HWR_MAX(x1, v[i][0]);
   y1 = HWR_MAX(y1, v[i][1]);
  }

  if((x1 - x0) > ExtentMax || (y1 - y0) > ExtentMax)
  {
   EmuCounters[EC_EXTENT]++;
   return false;
  }
 }

 /*
  * Whether a non-textured primitive is drawn at all depends on a dummy
  * texel fetch; replicate what RESUME_Polygon() and RESUME_Line() do,
  * taking care to not disturb the end code counter (which is save-stated).
  */
 if((cmd[0] & 0x4) && ((mode >> 3) & 0x7) < 0x6)
 {
  const int32_t ec_save = VDP1_LineData.ec_count;
  const bool opaque = ((int32_t)VDP1_TexFetchTab[(mode >> 3) & 0x1F](0xFFFFFFFF) >= 0);

  VDP1_LineData.ec_count = ec_save;

  if(!opaque)
   return true;
 }

 FlushVRAMDirty(false);

 if(!(r = AppendWords(1 + PR__COUNT)))
  return true;

 OpenPrimOffs = (size_t)(r - CurBuf);
 r[0] = OP_PRIM;
 r++;
 memcpy(&r[PR_CMD], cmd, 16 * sizeof(uint16_t));
 {
  const uint16_t* gtb = &VDP1_VRAM[cmd[0xE] << 2];
  unsigned i;

  for(i = 0; i < 4; i++)
   r[PR_G0 + i] = gtb[i];
 }
 r[PR_LX] = (uint16_t)(int16_t)VDP1_LocalX;
 r[PR_LY] = (uint16_t)(int16_t)VDP1_LocalY;
 r[PR_SCX] = VDP1_SysClipX;
 r[PR_SCY] = VDP1_SysClipY;
 r[PR_UX0] = VDP1_UserClipX0;
 r[PR_UY0] = VDP1_UserClipY0;
 r[PR_UX1] = VDP1_UserClipX1;
 r[PR_UY1] = VDP1_UserClipY1;
 r[PR_FLAGS] = (VDP1_FBCR & VDP1_FBCR_EOS) ? PRF_EOS : 0;

 if(!(cmd[0] & 0x4) && ((mode >> 3) & 0x7) == 1)
  memcpy(&r[PR_CLUT], VDP1_LineData.CLUT, 16 * sizeof(uint16_t));
 else
  memset(&r[PR_CLUT], 0, 16 * sizeof(uint16_t));

 if((cmd[0] & 0x7) <= 0x4)
 {
  PrimSetup ps;

  memset(&ps, 0, sizeof(ps));
  ps.e0 = VDP1_PrimData.e[0];
  ps.e1 = VDP1_PrimData.e[1];
  ps.big_t = VDP1_PrimData.big_t;
  ps.iter = VDP1_PrimData.iter;
  ps.tex_base = VDP1_PrimData.tex_base;

  r[PR_SETUP + PrimSetupWords - 1] = 0;
  memcpy(&r[PR_SETUP], &ps, sizeof(ps));
 }
 else
  memset(&r[PR_SETUP], 0, PrimSetupWords * sizeof(uint16_t));

 return true;
}

void VDP1_HWR_Invalidate(void)
{
 PassValid = false;
 Pending.valid = false;
 OpenPrimOffs = NO_OPEN_PRIM;
 LastEndValid[0] = LastEndValid[1] = false;
 LastPresent.valid = false;
 DispSeq = 0;
}

void VDP1_HWR_PassBegin(void)
{
 PassChunkPrims = 0;
 PassValid = false;
 PassDirty = false;
 PassPrims = 0;
 PassFallbacks = 0;
 Pending.valid = false;

 if(!SyncContext())
  return;

 /* An earlier pass that was given up keeps its slot, unpublished. */
 if(!CurOpen && !AcquireSlot())
  return;

 CurLen = 0;
 OpenPrimOffs = NO_OPEN_PRIM;
 PassValid = true;

 if(MDFN_UNLIKELY(ForceModes))
  ApplyForceModes();

 /*
  * Start out with the GPU framebuffer identical to the software one,
  * unless it still is; and the same with VRAM.
  */
 PassWhich = (VDP1_FBDrawWhichPtr == VDP1_FB[1]);
 {
  const bool keep = LastEndValid[PassWhich] && !memcmp(VDP1_FBDrawWhichPtr, LastEnd[PassWhich], sizeof(LastEnd[0]));
  uint16_t* const b = AppendWords(4);

  LastEndValid[PassWhich] = false;	/* Until this pass has ended well. */

  if(b)
  {
   b[0] = OP_TARGET;
   b[1] = PassWhich;
   b[2] = keep;
   b[3] = NewEpoch[PassWhich];
   NewEpoch[PassWhich] = false;
  }

  if(PassValid && !keep)
   AppendUpload(0, 0, FBW, FBH);
 }

 if(PassValid)
  AppendVRAM(0, VRAMWords, false, 0);

 VRAMDirtyMin = ~0U;
 VRAMDirtyMax = 0;
}

void VDP1_HWR_CmdBegin(const uint16_t* cmd_data)
{
 if(!PassValid)
  return;

 Pending.valid = true;
 Pending.textured = false;
 Pending.gpu = SetupPrim(cmd_data);
 Pending.textured = Pending.gpu && !(cmd_data[0] & 0x4);
 Pending.eos = (bool)(VDP1_FBCR & VDP1_FBCR_EOS);
}

void VDP1_HWR_CmdEnd(const uint16_t* cmd_data)
{
 if(!PassValid)
  return;

 if(Pending.valid && Pending.gpu)
 {
  /* VRAM writes made while a sprite was being drawn belong to it. */
  if(Pending.textured)
   FlushVRAMDirty(true);

  PassPrims++;
 }
 else
 {
  AppendFallback(cmd_data);
  PassFallbacks++;
 }

 Pending.valid = false;
 OpenPrimOffs = NO_OPEN_PRIM;

 /*
  * When the result is going to be displayed, hand what there is of the
  * pass to the render thread every so often, so the GPU can get going
  * while the rest is emulated (rather than starting when the pass ends,
  * which leaves the VDP2 renderer waiting for it).  A pass that later
  * turns out to be unusable (aborted, CPU writes) isn't vouched for at its
  * end, so its framebuffer gets uploaded again before it's next drawn into
  * or displayed, whatever the earlier pieces did.
  */
 if(Scale > 1 && PassValid && ++PassChunkPrims >= 32)
 {
  PassChunkPrims = 0;
  HandOver();
 }
}

void VDP1_HWR_FBWrite(void)
{
 PassDirty = true;
}

void VDP1_HWR_FBCRWrite(void)
{
 /* High-speed shrink looks at the even/odd select bit when each line is
    set up. */
 if(PassValid && Pending.valid && Pending.textured && Pending.eos != (bool)(VDP1_FBCR & VDP1_FBCR_EOS))
 {
  uint16_t* b;

  Pending.eos = (bool)(VDP1_FBCR & VDP1_FBCR_EOS);

  FlushVRAMDirty(true);	/* Keep things in order. */

  if((b = AppendWords(3)))
  {
   b[0] = OP_EOS_AT;
   b[1] = (uint16_t)(int16_t)VDP1_PrimData.iter;
   b[2] = Pending.eos;
  }
 }
}

void VDP1_HWR_VRAMWrite(const uint32_t word_addr)
{
 if(PassValid)
 {
  /*
   * The VDP1 reads texels as it draws, so a write made while a sprite is
   * being drawn affects only the lines that come after.  The CPU only runs
   * between calls to the drawing code, and PrimData.iter tells how far
   * that has got.
   */
  if(Pending.valid && Pending.textured)
  {
   const int32_t iter = VDP1_PrimData.iter;

   if(VRAMDirtyMin <= VRAMDirtyMax && iter != VRAMDirtyIter)
    FlushVRAMDirty(true);

   VRAMDirtyIter = iter;
  }

  VRAMDirtyMin = HWR_MIN(VRAMDirtyMin, word_addr);
  VRAMDirtyMax = HWR_MAX(VRAMDirtyMax, word_addr);
 }
}

void VDP1_HWR_FrameStart(void)
{
 unsigned disp;
 uint16_t rec[4];

 DispSeq = 0;

 if(VDP1_FBDrawWhichPtr != LastDrawPtr)
 {
  LastDrawPtr = VDP1_FBDrawWhichPtr;
  NewEpoch[(VDP1_FBDrawWhichPtr == VDP1_FB[1])] = true;
 }

 if(Scale <= 1)
  return;

 if(PassValid ? (retro_atomic_load_acquire_int(&ContextNum) != CurContext) : !SyncContext())
  return;

 disp = (VDP1_FBDrawWhichPtr == VDP1_FB[1]) ? 0 : 1;

 if(VDP1_TVMR & (VDP1_TVMR_ROTATE | VDP1_TVMR_8BPP))
  return;

 if(!LastEndValid[disp] || memcmp(VDP1_FB[disp], LastEnd[disp], sizeof(LastEnd[0])))
  return;

 /* Same contents as last time? */
 if(LastPresent.valid && LastPresent.which == disp && LastPresent.gen == LastEndGen[disp])
 {
  DispSeq = LastPresent.seq;
  return;
 }

 if(!++PresentSeqCounter)
  PresentSeqCounter++;

 rec[0] = OP_PRESENT;
 rec[1] = disp;
 rec[2] = PresentSeqCounter & 0xFFFF;
 rec[3] = PresentSeqCounter >> 16;

 /*
  * Out to the render thread now: the VDP2 renderer will wait for it.  In
  * the middle of a pass, it goes in ahead of a GPU primitive still being
  * drawn (which stays with the pass, see HandOver()); the output copy is
  * of the other framebuffer, so where it falls among the pass' primitives
  * makes no difference.
  */
 if(CurOpen && PassValid)
 {
  uint16_t* const b = AppendWords(4);

  if(b && OpenPrimOffs != NO_OPEN_PRIM)
  {
   memmove(CurBuf + OpenPrimOffs + 4, CurBuf + OpenPrimOffs, (size_t)(b - (CurBuf + OpenPrimOffs)) * sizeof(uint16_t));
   memcpy(CurBuf + OpenPrimOffs, rec, sizeof(rec));
   OpenPrimOffs += 4;
  }
  else if(b)
   memcpy(b, rec, sizeof(rec));

  CurPresent = b ? PresentSeqCounter : 0;
  if(!b || !HandOver())
  {
   LastPresent.valid = false;
   return;
  }
 }
 else
 {
  if(!CurOpen && !AcquireSlot())
  {
   LastPresent.valid = false;
   return;
  }

  /* A slot left over from a pass that was given up holds nothing wanted. */
  memcpy(CurBuf, rec, sizeof(rec));
  CurPresent = PresentSeqCounter;
  PublishSlot(4);
 }

 LastPresent.valid = true;
 LastPresent.which = disp;
 LastPresent.gen = LastEndGen[disp];
 LastPresent.seq = PresentSeqCounter;
 DispSeq = PresentSeqCounter;
}

uint32_t VDP1_HWR_DisplaySeq(void)
{
 return DispSeq;
}

unsigned VDP1_HWR_OutScale(void)
{
 return VDP1_HWR_Active ? Scale : 1;
}

const uint16_t* VDP1_HWR_DisplayRows(const uint32_t seq, const unsigned line, unsigned* scale, size_t* pitch, size_t* mask_offs)
{
 const unsigned slot = seq & 1;
 const uint32_t need = seq * 16 + (line / PresentBandLines) + 1;

 *mask_offs = 0;

 if(!seq || line >= (unsigned)FBH)
  return NULL;

 /* Wrap-safe: the render thread is never two billion bands ahead. */
 while((int32_t)((uint32_t)retro_atomic_load_acquire_int(&PresentProgress) - need) < 0)
 {
  const int key = retro_eventcount_prepare_wait(&PresentEC);

  if((int32_t)((uint32_t)retro_atomic_load_acquire_int(&PresentProgress) - need) < 0)
   retro_eventcount_commit_wait(&PresentEC, key);
  else
   retro_eventcount_cancel_wait(&PresentEC);
 }

 if(PresentBufSeq[slot] != seq)
  return NULL;

 *scale = Scale;
 *pitch = PresentRowWords;
 *mask_offs = MeshBlend ? (size_t)352 * Scale : 0;

 return &PresentBuf[slot][(size_t)line * Scale * PresentRowWords];
}

void VDP1_HWR_PassEnd(const bool aborted)
{
 uint16_t* b;
 size_t words;
 unsigned i;

 if(!PassValid)
  return;

 PassValid = false;
 Pending.valid = false;
 OpenPrimOffs = NO_OPEN_PRIM;

 if(aborted || PassDirty)
 {
  /* Keep the slot for the next pass; pieces already handed over are
     harmless, as nothing vouches for them. */
  EmuCounters[EC_SKIPPED]++;
  return;
 }

 words = 3 + 2 * END_COUNTERS + ((Scale <= 1) ? FBWords : 0);
 PassValid = true;	/* For AppendWords(). */
 b = AppendWords(words);
 PassValid = false;

 if(!b)
  return;

 b[0] = OP_END;
 b[1] = HWR_MIN(0xFFFF, PassPrims);
 b[2] = HWR_MIN(0xFFFF, PassFallbacks);
 for(i = 0; i < END_COUNTERS; i++)
 {
  b[3 + 2 * i + 0] = EmuCounters[i] & 0xFFFF;
  b[3 + 2 * i + 1] = EmuCounters[i] >> 16;
 }
 if(Scale <= 1)
  memcpy(&b[3 + 2 * END_COUNTERS], VDP1_FBDrawWhichPtr, FBWords * sizeof(uint16_t));

 PublishSlot(CurLen);

 memcpy(LastEnd[PassWhich], VDP1_FBDrawWhichPtr, sizeof(LastEnd[0]));
 LastEndValid[PassWhich] = true;
 LastEndGen[PassWhich]++;
}

/*
 *
 * Render thread side
 *
 */
#ifdef _WIN32
 #define HWR_GLAPI __stdcall
#else
 #define HWR_GLAPI
#endif

#define HWR_GLFUNCS(X)	\
 X(uint32_t, GetError, (void))	\
 X(void, Finish, (void))	\
 X(void, Flush, (void))	\
 X(const uint8_t*, GetString, (uint32_t))	\
 X(void, Viewport, (int32_t, int32_t, int32_t, int32_t))	\
 X(void, Enable, (uint32_t))	\
 X(void, Disable, (uint32_t))	\
 X(void, PixelStorei, (uint32_t, int32_t))	\
 X(void, ReadPixels, (int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, void*))	\
 X(void, ReadBuffer, (uint32_t))	\
 X(void, DrawBuffers, (int32_t, const uint32_t*))	\
 X(void, ActiveTexture, (uint32_t))	\
 X(void, GenTextures, (int32_t, uint32_t*))	\
 X(void, BindTexture, (uint32_t, uint32_t))	\
 X(void, DeleteTextures, (int32_t, const uint32_t*))	\
 X(void, TexImage2D, (uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, const void*))	\
 X(void, TexSubImage2D, (uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, const void*))	\
 X(void, CopyTexSubImage2D, (uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t))	\
 X(void, TexParameteri, (uint32_t, uint32_t, int32_t))	\
 X(void, GenFramebuffers, (int32_t, uint32_t*))	\
 X(void, BindFramebuffer, (uint32_t, uint32_t))	\
 X(void, DeleteFramebuffers, (int32_t, const uint32_t*))	\
 X(void, FramebufferTexture2D, (uint32_t, uint32_t, uint32_t, uint32_t, int32_t))	\
 X(uint32_t, CheckFramebufferStatus, (uint32_t))	\
 X(uint32_t, CreateShader, (uint32_t))	\
 X(void, ShaderSource, (uint32_t, int32_t, const char* const*, const int32_t*))	\
 X(void, CompileShader, (uint32_t))	\
 X(void, GetShaderiv, (uint32_t, uint32_t, int32_t*))	\
 X(void, GetShaderInfoLog, (uint32_t, int32_t, int32_t*, char*))	\
 X(void, DeleteShader, (uint32_t))	\
 X(uint32_t, CreateProgram, (void))	\
 X(void, AttachShader, (uint32_t, uint32_t))	\
 X(void, LinkProgram, (uint32_t))	\
 X(void, GetProgramiv, (uint32_t, uint32_t, int32_t*))	\
 X(void, GetProgramInfoLog, (uint32_t, int32_t, int32_t*, char*))	\
 X(void, UseProgram, (uint32_t))	\
 X(void, DeleteProgram, (uint32_t))	\
 X(int32_t, GetUniformLocation, (uint32_t, const char*))	\
 X(void, Uniform1i, (int32_t, int32_t))	\
 X(void, GenVertexArrays, (int32_t, uint32_t*))	\
 X(void, BindVertexArray, (uint32_t))	\
 X(void, DeleteVertexArrays, (int32_t, const uint32_t*))	\
 X(void, GenBuffers, (int32_t, uint32_t*))	\
 X(void, BindBuffer, (uint32_t, uint32_t))	\
 X(void, DeleteBuffers, (int32_t, const uint32_t*))	\
 X(void, BufferData, (uint32_t, ptrdiff_t, const void*, uint32_t))	\
 X(void*, MapBufferRange, (uint32_t, ptrdiff_t, ptrdiff_t, uint32_t))	\
 X(uint8_t, UnmapBuffer, (uint32_t))	\
 X(void, EnableVertexAttribArray, (uint32_t))	\
 X(void, VertexAttribIPointer, (uint32_t, int32_t, uint32_t, int32_t, const void*))	\
 X(void, VertexAttribDivisor, (uint32_t, uint32_t))	\
 X(void, DrawArraysInstanced, (uint32_t, int32_t, int32_t, int32_t))

#define HWR_GLDECL(ret, name, args) static ret (HWR_GLAPI *gl##name) args = NULL;
HWR_GLFUNCS(HWR_GLDECL)
#undef HWR_GLDECL

enum
{
 HGL_TRIANGLES = 0x0004,
 HGL_TRIANGLE_STRIP = 0x0005,
 HGL_DITHER = 0x0BD0,
 HGL_BLEND = 0x0BE2,
 HGL_UNPACK_ALIGNMENT = 0x0CF5,
 HGL_PACK_ALIGNMENT = 0x0D05,
 HGL_TEXTURE_2D = 0x0DE1,
 HGL_SHORT = 0x1402,
 HGL_UNSIGNED_SHORT = 0x1403,
 HGL_RENDERER = 0x1F01,
 HGL_VERSION = 0x1F02,
 HGL_NEAREST = 0x2600,
 HGL_TEXTURE_MAG_FILTER = 0x2800,
 HGL_TEXTURE_MIN_FILTER = 0x2801,
 HGL_TEXTURE_WRAP_S = 0x2802,
 HGL_TEXTURE_WRAP_T = 0x2803,
 HGL_CLAMP_TO_EDGE = 0x812F,
 HGL_TEXTURE_MAX_LEVEL = 0x813D,
 HGL_R16UI = 0x8234,
 HGL_TEXTURE0 = 0x84C0,
 HGL_ARRAY_BUFFER = 0x8892,
 HGL_STREAM_DRAW = 0x88E0,
 HGL_STREAM_READ = 0x88E1,
 HGL_RGBA = 0x1908,
 HGL_RGBA8 = 0x8058,
 HGL_BGRA = 0x80E1,
 HGL_UNSIGNED_BYTE = 0x1401,
 HGL_UNSIGNED_INT = 0x1405,
 HGL_PIXEL_PACK_BUFFER = 0x88EB,
 HGL_MAP_READ_BIT = 0x0001,
 HGL_FRAGMENT_SHADER = 0x8B30,
 HGL_VERTEX_SHADER = 0x8B31,
 HGL_COMPILE_STATUS = 0x8B81,
 HGL_LINK_STATUS = 0x8B82,
 HGL_FRAMEBUFFER_COMPLETE = 0x8CD5,
 HGL_COLOR_ATTACHMENT0 = 0x8CE0,
 HGL_FRAMEBUFFER = 0x8D40,
 HGL_RGBA16UI = 0x8D76,
 HGL_RED_INTEGER = 0x8D94,
 HGL_RGBA_INTEGER = 0x8D99
};

/* Texture units. */
enum
{
 TU_VRAM = 0,	/* All of VRAM, 512 words per row. */
 TU_BG,		/* Copy of the framebuffer for primitives that read it. */
 TU_CLUT,	/* Colour lookup tables of the sprites being drawn, one per row. */
 TU_SCRATCH,	/* Whatever is being uploaded to (normally the framebuffer). */
 TU_OUTPUT	/* Output copy of the framebuffer. */
};

/*
 * One instance per line; 7 attributes of 4 signed 16-bit integers each.
 */
enum
{
 IN_X0 = 0, IN_Y0, IN_X1, IN_Y1,	/* End points, after the VDP1's pre-clipping. */
 IN_G0, IN_G1, IN_MODE, IN_COLOR,	/* Gouraud values at the end points, command mode and colour words (colour mode 1: row in the lookup table texture). */
 IN_TSTART, IN_TINC, IN_TE0, IN_TEINC,	/* Texture coordinate stepper. */
 IN_TEADJ, IN_NSTOP, IN_FLAGS, IN_CAT,	/* ...; number of texture steps at which the second end code is hit. */
 IN_SCX, IN_SCY, IN_TEXLO, IN_TEXHI,	/* System clip; address of the texture row in VRAM, split into 9-bit halves. */
 IN_UX0, IN_UY0, IN_UX1, IN_UY1,	/* User clip */
 IN_PRIM, IN_PAD0, IN_PAD1, IN_PAD2,	/* Number of the primitive since the framebuffer's epoch began (low 16 bits); unused. */
 IN__COUNT
};

#define INF_AA       0x1	/* Anti-aliasing pixels (sprites and polygons, not lines). */
#define INF_TEXTURED 0x2

/*
 * At scale above 1 (and Triangles), opaque sprites and polygons are drawn as
 * one instance each, of two triangles that cover the primitive with room to
 * spare; the fragment shader decides exactly which pixels are part of it,
 * and what the VDP1 would put there, working at the original size from the
 * original vertices for the centre of each enlarged pixel.  Everything else
 * (primitives that read the framebuffer, quadrilaterals that aren't convex
 * or have no area, texture rows with more than one end code, VRAM written
 * while the primitive is being drawn, colour modes 6 and 7) is drawn line by
 * line, in order.
 */
enum
{
 TI_X0 = 0, TI_Y0, TI_X1, TI_Y1,	/* Vertices A and B (original size, local coordinates applied). */
 TI_X2, TI_Y2, TI_X3, TI_Y3,		/* ...C and D. */
 TI_G0, TI_G1, TI_G2, TI_G3,		/* Gouraud values at A, B, C and D. */
 TI_MODE, TI_COLOR, TI_CAT, TI_PRIM,	/* Command mode and colour words, category, primitive number. */
 TI_TEXLO, TI_TEXHI, TI_TW, TI_TH,	/* Texture address in VRAM split into 9-bit halves; width and height in texels. */
 TI_UX0, TI_UY0, TI_UX1, TI_UY1,	/* User clip (framebuffer pixels) */
 TI_SCX, TI_SCY, TI_FLAGS, TI_DMAX,	/* System clip (framebuffer pixels); flags (TIF_*); steps along the edges. */
 TI__COUNT
};

#define TIF_TEXTURED 0x2
#define TIF_HINV     0x4
#define TIF_VINV     0x8
#define TIF_HSS      0x10	/* High-speed shrink */
#define TIF_EOS      0x20	/* Even/odd coordinate select (FBCR) as it was for the primitive */

/* Instances not yet drawn; only one of the two buffers has anything in it
   at a time.  Full buffers are drawn and emptied. */
#define INST_MAX 16384
#define TRI_MAX 4096
static int16_t InstBuf[INST_MAX * IN__COUNT];
static size_t InstCount;
static int16_t TriBuf[TRI_MAX * TI__COUNT];
static size_t TriCount;

static vdp1_glctx* GLCtx;
static bool GLES;			/* The context is OpenGL ES 3.0. */
static uint32_t GLPackFormat;		/* Pixel format the output copies are read back in; see the output shader. */
static uint32_t GLTriProg, GLTriVAO, GLTriVBO;
static int32_t GLTriEpochLoc;
static uint32_t PassTriPrims;
static uint32_t PassTriRejects[6];	/* See Stats.tri_rejects. */

static uint32_t GLTex, GLBgTex, GLVRAMTex, GLCLUTTex, GLFBO, GLProg, GLVAO, GLVBO;
static uint32_t GLOutTex, GLOutFBO, GLFillProg, GLFillVAO;
static uint32_t GLPackTex, GLPackFBO, GLPackProg;	/* Output copies for display: 352 * scale / 2 by 256 * scale, two words per RGBA8 texel. */
static int32_t GLPackEpochLoc;
static uint32_t GLPackPBO[PresentBands];	/* Output copies are read back through these, a band of lines each. */
static size_t GLPackPBOSize;
static uint32_t GLUpTex, GLUpProg;	/* What is copied from the software framebuffer above scale 1, and what enlarges it. */
static uint16_t FBEpoch[2];
static uint32_t FBPrims[2];	/* Primitives drawn into each framebuffer since its epoch began. */
static uint32_t CurPrimSerial;	/* Number of the primitive being drawn, stored with each pixel; at most 0xFFFE. */
static unsigned CurWhich;
static int32_t GLEpochLoc, GLFillEpochLoc;
static uint32_t GLTexFB[2], GLFBOFB[2];	/* One per VDP1 framebuffer; GLTex and GLFBO are the ones being drawn into. */

#define CLUTRowsMax 1024
static uint16_t CLUTBuf[CLUTRowsMax * 16];	/* Lookup tables used by the instances in InstBuf. */
static unsigned CLUTRows;
static uint16_t CurCLUT[16];			/* Lookup table of the sprite being added. */
static int CurCLUTRow;				/* Its row in CLUTBuf, or -1 if it's not in there (yet, or anymore). */
static int32_t GLSerialBaseLoc;
static uint16_t ReadbackBuf[FBW * FBH];
static uint8_t CatBuf[FBW * FBH];
static uint16_t TexelBuf[FBW * FBH * 4];	/* Framebuffer texels on their way to the GPU: word, category, primitive, epoch. */
static uint32_t ReadTexelBuf[FBW * FBH * 4];	/* ...and back; as 32-bit values, the only type OpenGL ES 3.0 promises. */
static uint16_t RVRAM[0x40000];		/* The render thread's copy of VRAM. */
static uint16_t InitBuf[FBW * FBH];	/* Scale 1: the framebuffer at the start of the pass, to classify mismatches. */
static bool InitValid;
static uint64_t PassLines;
static int64_t PassTUpload, PassTDraw, PassTFinish;
static int64_t PassTBusy;	/* Render thread time spent on the earlier pieces of the pass. */
static bool RT_InPass;		/* In the middle of a pass handed over in pieces. */
static uint32_t PassCatPrims[0x100];

static struct
{
 uint64_t passes;		/* Passes completed (compared, at scale 1). */
 uint64_t prims;		/* Primitives drawn by the GPU. */
 uint64_t lines;		/* Lines (instances) sent to the GPU. */
 uint64_t tri_prims;		/* Primitives drawn as triangles (scale above 1). */
 uint64_t tri_rejects[6];	/* Sprites and polygons drawn line by line instead: reads the framebuffer, VRAM written during, texture mode, end codes, no area, not convex. */
 uint64_t fallbacks;		/* Commands copied from the software framebuffer. */
 uint64_t pix_mismatch;		/* Pixels that differ at all. */
 uint64_t pix_near;		/* ...of which each colour component is within +-1. */
 uint64_t pix_missing;		/* ...of which the GPU pixel still has the value from the start of the pass (GPU drew nothing there). */
 uint64_t pix_extra;		/* ...of which the software pixel still has the value from the start of the pass (GPU drew too much). */
 uint64_t pix_interior;		/* ...of which all four neighbours are mismatched too. */
 uint32_t worst_pass;		/* Largest number of mismatched pixels in a single pass. */
 uint64_t cat_prims[0x100];	/* Primitives, by category. */
 uint64_t cat_mismatch[0x100];	/* Mismatched pixels, by category of the primitive that last drew the pixel on the GPU. */
 uint64_t t_upload, t_draw, t_finish;	/* Microseconds: uploads from the software framebuffer, everything else up to the end of the pass, waiting for the GPU to finish. */
 uint64_t present_count;	/* Output copies made for display. */
 uint64_t present_us;		/* ...microseconds spent making them. */
 uint32_t emu[END_COUNTERS];	/* The emulation thread's counters, as of the last pass. */
} Stats;

static unsigned PassesSinceReport;

static int64_t HWR_TimeUS(void)
{
 return (int64_t)cpu_features_get_time_usec();
}

static const char* const CatTypeNames[8] =
{
 "normal sprite", "scaled sprite", "distorted sprite", "distorted sprite", "polygon", "polyline", "line", "polyline"
};

/* Called by the render thread every so often, and by VDP1_HWR_Kill()
   once the render thread has gone. */
static void PrintStats(void)
{
 const double total_pix = (double)Stats.passes * FBWords;
 unsigned i;

 if(Scale <= 1)
  log_cb(RETRO_LOG_INFO, "[VDP1-HWR] passes compared=%llu skipped=%u dropped=%u, GPU primitives=%llu (%llu lines), software copies=%llu, mismatched pixels=%llu (%.5f%%; %llu within +-1; %llu GPU missing, %llu GPU extra, %llu interior; worst pass=%u)\n",
	(unsigned long long)Stats.passes, (unsigned)Stats.emu[EC_SKIPPED], (unsigned)Stats.emu[EC_DROPPED],
	(unsigned long long)Stats.prims, (unsigned long long)Stats.lines, (unsigned long long)Stats.fallbacks,
	(unsigned long long)Stats.pix_mismatch, (total_pix > 0) ? (100.0 * Stats.pix_mismatch / total_pix) : 0.0,
	(unsigned long long)Stats.pix_near, (unsigned long long)Stats.pix_missing, (unsigned long long)Stats.pix_extra,
	(unsigned long long)Stats.pix_interior, (unsigned)Stats.worst_pass);
 else
 {
  log_cb(RETRO_LOG_INFO, "[VDP1-HWR] passes=%llu skipped=%u, GPU primitives=%llu (%llu lines, %llu as triangles), software copies=%llu, output copies=%llu (average %.2f ms)\n",
	(unsigned long long)Stats.passes, (unsigned)Stats.emu[EC_SKIPPED],
	(unsigned long long)Stats.prims, (unsigned long long)Stats.lines, (unsigned long long)Stats.tri_prims, (unsigned long long)Stats.fallbacks,
	(unsigned long long)Stats.present_count, Stats.present_count ? (Stats.present_us / 1000.0 / Stats.present_count) : 0.0);
  log_cb(RETRO_LOG_INFO, "[VDP1-HWR]  drawn line by line because they read the framebuffer=%llu, VRAM was written while drawing=%llu, texture mode=%llu, end codes=%llu, no area=%llu, not convex=%llu\n",
	(unsigned long long)Stats.tri_rejects[0], (unsigned long long)Stats.tri_rejects[1], (unsigned long long)Stats.tri_rejects[2],
	(unsigned long long)Stats.tri_rejects[3], (unsigned long long)Stats.tri_rejects[4], (unsigned long long)Stats.tri_rejects[5]);
 }

 if(Stats.passes)
  log_cb(RETRO_LOG_INFO, "[VDP1-HWR]  render thread, average per pass: uploads %.2f ms, drawing %.2f ms, waiting for the GPU %.2f ms\n",
	Stats.t_upload / 1000.0 / Stats.passes, Stats.t_draw / 1000.0 / Stats.passes, Stats.t_finish / 1000.0 / Stats.passes);

 if(Stats.emu[EC_FB_MODE] | Stats.emu[EC_SYSCLIP] | Stats.emu[EC_COORDS] | Stats.emu[EC_EXTENT])
  log_cb(RETRO_LOG_INFO, "[VDP1-HWR]  software copies by reason: framebuffer mode=%u, system clip=%u, coordinates out of range=%u, too large=%u\n",
	(unsigned)Stats.emu[EC_FB_MODE], (unsigned)Stats.emu[EC_SYSCLIP], (unsigned)Stats.emu[EC_COORDS], (unsigned)Stats.emu[EC_EXTENT]);

 if(Scale > 1)
  return;

 for(i = 0; i < 0x100; i++)
 {
  if(!Stats.cat_prims[i] && !Stats.cat_mismatch[i])
   continue;

  if(!(i & CAT_GPU))
   log_cb(RETRO_LOG_INFO, "[VDP1-HWR]  not drawn by the GPU: mismatched pixels=%llu\n", (unsigned long long)Stats.cat_mismatch[i]);
  else
   log_cb(RETRO_LOG_INFO, "[VDP1-HWR]  %s%s%s%s%s: primitives=%llu, mismatched pixels=%llu\n", CatTypeNames[i & CAT_TYPE_MASK],
	(i & CAT_GOURAUD) ? ", Gouraud" : "", (i & CAT_RMW) ? ", reads framebuffer" : "", (i & CAT_MESH) ? ", mesh" : "", (i & CAT_UCLIP) ? ", user clip" : "",
	(unsigned long long)Stats.cat_prims[i], (unsigned long long)Stats.cat_mismatch[i]);
 }
}

static unsigned CountLines(const char* const* src)
{
 unsigned n = 0;

 while(src[n])
  n++;

 return n;
}

#define SHADER_SRC_MAX 512

/* The first line of the source is its #version, for OpenGL 3.3; everything
   after it is the same for OpenGL ES 3.0, given the default precisions. */
static uint32_t CompileShader(const uint32_t type, const char* const* src)
{
 static const char* const gles_version =
	"#version 300 es\n"
	"precision highp float;\n"
	"precision highp int;\n"
	"precision highp usampler2D;\n";
 const char* lines[SHADER_SRC_MAX];
 const unsigned count = HWR_MIN(CountLines(src), SHADER_SRC_MAX);
 const uint32_t sh = glCreateShader(type);
 int32_t status = 0;

 if(!sh)
  return 0;

 memcpy(lines, src, count * sizeof(lines[0]));
 if(GLES)
  lines[0] = gles_version;

 glShaderSource(sh, (int32_t)count, lines, NULL);
 glCompileShader(sh);
 glGetShaderiv(sh, HGL_COMPILE_STATUS, &status);

 if(!status)
 {
  int32_t len = 0;

  glGetShaderInfoLog(sh, sizeof(RTInfo) - 1, &len, RTInfo);
  RTInfo[HWR_MIN(sizeof(RTInfo) - 1, (size_t)HWR_MAX(0, len))] = 0;
  glDeleteShader(sh);
  return 0;
 }

 return sh;
}

static uint32_t RT_MakeProgram(const char* const* vs_src, const char* const* fs_src)
{
 const uint32_t vs = CompileShader(HGL_VERTEX_SHADER, vs_src);
 uint32_t fs, prog;
 int32_t status = 0;

 if(!vs)
  return 0;

 if(!(fs = CompileShader(HGL_FRAGMENT_SHADER, fs_src)))
 {
  glDeleteShader(vs);
  return 0;
 }

 prog = glCreateProgram();
 glAttachShader(prog, vs);
 glAttachShader(prog, fs);
 glLinkProgram(prog);
 glGetProgramiv(prog, HGL_LINK_STATUS, &status);
 glDeleteShader(vs);
 glDeleteShader(fs);

 if(!status)
 {
  int32_t len = 0;

  glGetProgramInfoLog(prog, sizeof(RTInfo) - 1, &len, RTInfo);
  RTInfo[HWR_MIN(sizeof(RTInfo) - 1, (size_t)HWR_MAX(0, len))] = 0;
  glDeleteProgram(prog);
  return 0;
 }

 return prog;
}

/*
 * The output pass's fragment shader with the scale and whether to fill
 * built in as constants, which lets the compiler unroll its loops to the
 * exact bounds (and leaves a plain copy when not filling); much faster on
 * some GPUs.  packed: the variant that makes the output copy for display.
 */
static const char* FillSrc[SHADER_SRC_MAX];
static char FillLineScale[64], FillLineFill[64], FillLineMask[64], FillLineMax[64];

static const char* const* BuildFillSource(const bool packed)
{
 const char* const* src = vdp1_hwr_output_fs;
 unsigned n = 0;
 unsigned i;

 sprintf(FillLineScale, "const int uScale = %u;\n", Scale);
 sprintf(FillLineFill, "const int uFill = %d;\n", (FillGaps && Scale > 1) ? 1 : 0);
 sprintf(FillLineMask, "const int uMask = %d;\n", MeshBlend ? 1 : 0);
 sprintf(FillLineMax, "const int MAX_SCALE = %u;\n", HWR_MAX(2, Scale));

 for(i = 0; src[i] && n < (SHADER_SRC_MAX - 2); i++)
 {
  const char* line = src[i];

  if(!strncmp(line, "uniform int uScale;", 19))
   line = FillLineScale;
  else if(!strncmp(line, "uniform int uFill;", 18))
   line = FillLineFill;
  else if(!strncmp(line, "uniform int uMask;", 18))
   line = FillLineMask;
  else if(!strncmp(line, "const int MAX_SCALE = 8;", 24))
   line = FillLineMax;

  FillSrc[n++] = line;

  /* After #version */
  if(!i && packed)
   FillSrc[n++] = "#define PACKED 1\n";
 }
 FillSrc[n] = NULL;

 return FillSrc;
}

static uint32_t MakeTexture(const unsigned unit, const uint32_t iformat, const int32_t w, const int32_t h, const uint32_t format, const uint32_t type)
{
 uint32_t tex = 0;

 glActiveTexture(HGL_TEXTURE0 + unit);
 glGenTextures(1, &tex);
 glBindTexture(HGL_TEXTURE_2D, tex);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAX_LEVEL, 0);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_NEAREST);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_NEAREST);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_S, HGL_CLAMP_TO_EDGE);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_T, HGL_CLAMP_TO_EDGE);
 glTexImage2D(HGL_TEXTURE_2D, 0, iformat, w, h, 0, format, type, NULL);

 return tex;
}

static bool RT_InitGL(void)
{
 int i;
 unsigned u;

 strlcpy(RTInfo, "unknown error", sizeof(RTInfo));

 if(!(GLCtx = vdp1_glctx_create(3, 3, RTInfo, sizeof(RTInfo))))
  return false;

 GLES = vdp1_glctx_is_gles(GLCtx);
 GLPackFormat = GLES ? HGL_RGBA : HGL_BGRA;

#define HWR_GLLOAD(ret, name, args)									\
 if(!(gl##name = (ret (HWR_GLAPI *) args)vdp1_glctx_get_proc(GLCtx, "gl" #name)))	\
 {												\
  strlcpy(RTInfo, "missing OpenGL function gl" #name, sizeof(RTInfo));				\
  return false;											\
 }
 HWR_GLFUNCS(HWR_GLLOAD)
#undef HWR_GLLOAD

 glDisable(HGL_DITHER);
 glDisable(HGL_BLEND);
 glPixelStorei(HGL_UNPACK_ALIGNMENT, 1);
 glPixelStorei(HGL_PACK_ALIGNMENT, 1);

 /* Framebuffer: raw VDP1 framebuffer words, not colours, plus the category
    of the primitive that drew each pixel. */
 GLVRAMTex = MakeTexture(TU_VRAM, HGL_R16UI, 512, VRAMWords / 512, HGL_RED_INTEGER, HGL_UNSIGNED_SHORT);
 GLBgTex = MakeTexture(TU_BG, HGL_RGBA16UI, FBW * Scale, FBH * Scale, HGL_RGBA_INTEGER, HGL_UNSIGNED_SHORT);
 GLCLUTTex = MakeTexture(TU_CLUT, HGL_R16UI, 16, CLUTRowsMax, HGL_RED_INTEGER, HGL_UNSIGNED_SHORT);

 GLUpTex = MakeTexture(TU_SCRATCH, HGL_RGBA16UI, FBW, FBH, HGL_RGBA_INTEGER, HGL_UNSIGNED_SHORT);
 CLUTRows = 0;
 CurCLUTRow = -1;
 GLOutTex = MakeTexture(TU_OUTPUT, HGL_R16UI, FBW * Scale, FBH * Scale, HGL_RED_INTEGER, HGL_UNSIGNED_SHORT);
 glGenFramebuffers(1, &GLOutFBO);
 glBindFramebuffer(HGL_FRAMEBUFFER, GLOutFBO);
 glFramebufferTexture2D(HGL_FRAMEBUFFER, HGL_COLOR_ATTACHMENT0, HGL_TEXTURE_2D, GLOutTex, 0);

 GLPackTex = MakeTexture(TU_OUTPUT, HGL_RGBA8, PresentRowWords / 2, FBH * Scale, GLPackFormat, HGL_UNSIGNED_BYTE);
 glGenFramebuffers(1, &GLPackFBO);
 glBindFramebuffer(HGL_FRAMEBUFFER, GLPackFBO);
 glFramebufferTexture2D(HGL_FRAMEBUFFER, HGL_COLOR_ATTACHMENT0, HGL_TEXTURE_2D, GLPackTex, 0);

 if(glCheckFramebufferStatus(HGL_FRAMEBUFFER) != HGL_FRAMEBUFFER_COMPLETE)
 {
  strlcpy(RTInfo, "output framebuffer object is incomplete", sizeof(RTInfo));
  return false;
 }

 for(i = 1; i >= 0; i--)
 {
  static const uint32_t bufs[1] = { HGL_COLOR_ATTACHMENT0 };

  GLTexFB[i] = MakeTexture(TU_SCRATCH, HGL_RGBA16UI, FBW * Scale, FBH * Scale, HGL_RGBA_INTEGER, HGL_UNSIGNED_SHORT);

  glGenFramebuffers(1, &GLFBOFB[i]);
  glBindFramebuffer(HGL_FRAMEBUFFER, GLFBOFB[i]);
  glFramebufferTexture2D(HGL_FRAMEBUFFER, HGL_COLOR_ATTACHMENT0, HGL_TEXTURE_2D, GLTexFB[i], 0);

  if(glCheckFramebufferStatus(HGL_FRAMEBUFFER) != HGL_FRAMEBUFFER_COMPLETE)
  {
   strlcpy(RTInfo, "framebuffer object is incomplete", sizeof(RTInfo));
   return false;
  }

  glDrawBuffers(1, bufs);
  glReadBuffer(HGL_COLOR_ATTACHMENT0);
 }
 GLTex = GLTexFB[0];
 GLFBO = GLFBOFB[0];

 /* Row 0 of the texture is line 0 of the VDP1 framebuffer; there's no
    vertical flip anywhere. */
 glViewport(0, 0, FBW * Scale, FBH * Scale);

 /* Shaders */
 if(!(GLPackProg = RT_MakeProgram(vdp1_hwr_output_vs, BuildFillSource(true))))
  return false;

 glUseProgram(GLPackProg);
 glUniform1i(glGetUniformLocation(GLPackProg, "uFB"), TU_SCRATCH);
 GLPackEpochLoc = glGetUniformLocation(GLPackProg, "uEpoch");

 if(!(GLFillProg = RT_MakeProgram(vdp1_hwr_output_vs, BuildFillSource(false))))
  return false;

 glUseProgram(GLFillProg);
 glUniform1i(glGetUniformLocation(GLFillProg, "uFB"), TU_SCRATCH);
 GLFillEpochLoc = glGetUniformLocation(GLFillProg, "uEpoch");

 if(!(GLUpProg = RT_MakeProgram(vdp1_hwr_output_vs, vdp1_hwr_upload_fs)))
  return false;

 glUseProgram(GLUpProg);
 glUniform1i(glGetUniformLocation(GLUpProg, "uUp"), TU_SCRATCH);
 glUniform1i(glGetUniformLocation(GLUpProg, "uScale"), Scale);

 if(!(GLProg = RT_MakeProgram(vdp1_hwr_line_vs, vdp1_hwr_line_fs)))
  return false;

 glUseProgram(GLProg);
 glUniform1i(glGetUniformLocation(GLProg, "uVRAM"), TU_VRAM);
 glUniform1i(glGetUniformLocation(GLProg, "uBg"), TU_BG);
 glUniform1i(glGetUniformLocation(GLProg, "uCLUT"), TU_CLUT);
 glUniform1i(glGetUniformLocation(GLProg, "uScale"), Scale);
 glUniform1i(glGetUniformLocation(GLProg, "uMeshBlend"), MeshBlend);
 GLSerialBaseLoc = glGetUniformLocation(GLProg, "uSerialBase");
 GLEpochLoc = glGetUniformLocation(GLProg, "uEpoch");
 FBEpoch[0] = FBEpoch[1] = 1;
 CurWhich = 0;
 glUniform1i(GLEpochLoc, 1);

 /* Vertex state */
 glGenVertexArrays(1, &GLFillVAO);
 glGenVertexArrays(1, &GLVAO);
 glBindVertexArray(GLVAO);
 glGenBuffers(1, &GLVBO);
 glBindBuffer(HGL_ARRAY_BUFFER, GLVBO);

 for(u = 0; u < (IN__COUNT / 4); u++)
 {
  glEnableVertexAttribArray(u);
  glVertexAttribIPointer(u, 4, HGL_SHORT, IN__COUNT * sizeof(int16_t), (const void*)(size_t)(u * 4 * sizeof(int16_t)));
  glVertexAttribDivisor(u, 1);
 }

 /* Opaque sprites and polygons as triangles. */
 if(Triangles)
 {
  if(!(GLTriProg = RT_MakeProgram(vdp1_hwr_tri_vs, vdp1_hwr_tri_fs)))
   return false;

  glUseProgram(GLTriProg);
  glUniform1i(glGetUniformLocation(GLTriProg, "uVRAM"), TU_VRAM);
  glUniform1i(glGetUniformLocation(GLTriProg, "uScale"), Scale);
  GLTriEpochLoc = glGetUniformLocation(GLTriProg, "uEpoch");
  glUseProgram(GLProg);

  glGenVertexArrays(1, &GLTriVAO);
  glBindVertexArray(GLTriVAO);
  glGenBuffers(1, &GLTriVBO);
  glBindBuffer(HGL_ARRAY_BUFFER, GLTriVBO);

  for(u = 0; u < (TI__COUNT / 4); u++)
  {
   glEnableVertexAttribArray(u);
   glVertexAttribIPointer(u, 4, HGL_SHORT, TI__COUNT * sizeof(int16_t), (const void*)(size_t)(u * 4 * sizeof(int16_t)));
   glVertexAttribDivisor(u, 1);
  }

  glBindVertexArray(GLVAO);
  glBindBuffer(HGL_ARRAY_BUFFER, GLVBO);
 }

 /* Read-back buffers for the output copies, at their final size. */
 if(Scale > 1)
 {
  const size_t band_bytes = (size_t)PresentBandLines * Scale * PresentRowWords * sizeof(uint16_t);

  glGenBuffers(PresentBands, GLPackPBO);
  for(u = 0; u < PresentBands; u++)
  {
   glBindBuffer(HGL_PIXEL_PACK_BUFFER, GLPackPBO[u]);
   glBufferData(HGL_PIXEL_PACK_BUFFER, band_bytes, NULL, HGL_STREAM_READ);
  }
  glBindBuffer(HGL_PIXEL_PACK_BUFFER, 0);
  GLPackPBOSize = band_bytes;
 }

 if(glGetError())
 {
  strlcpy(RTInfo, "OpenGL error during initialization", sizeof(RTInfo));
  return false;
 }

 {
  const char* r = (const char*)glGetString(HGL_RENDERER);
  const char* v = (const char*)glGetString(HGL_VERSION);

  strlcpy(RTInfo, r ? r : "?", sizeof(RTInfo));
  strlcat(RTInfo, GLES ? ", " : ", OpenGL ", sizeof(RTInfo));	/* (An ES version string says "OpenGL ES" itself.) */
  strlcat(RTInfo, v ? v : "?", sizeof(RTInfo));
 }

 return true;
}

static void RT_KillGL(void)
{
 unsigned i;

 if(!GLCtx)
  return;

 /* Functions are only loaded if all of them were found; a partial load
    leaves some NULL, and nothing below is called through one. */
 if(glDeleteProgram && glDeleteBuffers && glDeleteVertexArrays && glDeleteFramebuffers && glDeleteTextures)
 {
  if(GLTriProg) glDeleteProgram(GLTriProg);
  if(GLTriVBO) glDeleteBuffers(1, &GLTriVBO);
  if(GLTriVAO) glDeleteVertexArrays(1, &GLTriVAO);
  if(GLProg) glDeleteProgram(GLProg);
  if(GLFillProg) glDeleteProgram(GLFillProg);
  if(GLPackProg) glDeleteProgram(GLPackProg);
  if(GLPackFBO) glDeleteFramebuffers(1, &GLPackFBO);
  if(GLPackTex) glDeleteTextures(1, &GLPackTex);
  if(GLFillVAO) glDeleteVertexArrays(1, &GLFillVAO);
  if(GLOutFBO) glDeleteFramebuffers(1, &GLOutFBO);
  if(GLOutTex) glDeleteTextures(1, &GLOutTex);
  if(GLVBO) glDeleteBuffers(1, &GLVBO);
  for(i = 0; i < PresentBands; i++)
  {
   if(GLPackPBO[i])
    glDeleteBuffers(1, &GLPackPBO[i]);
  }
  if(GLVAO) glDeleteVertexArrays(1, &GLVAO);
  for(i = 0; i < 2; i++)
  {
   if(GLFBOFB[i]) glDeleteFramebuffers(1, &GLFBOFB[i]);
   if(GLTexFB[i]) glDeleteTextures(1, &GLTexFB[i]);
  }
  if(GLUpProg) glDeleteProgram(GLUpProg);
  if(GLUpTex) glDeleteTextures(1, &GLUpTex);
  if(GLBgTex) glDeleteTextures(1, &GLBgTex);
  if(GLCLUTTex) glDeleteTextures(1, &GLCLUTTex);
  if(GLVRAMTex) glDeleteTextures(1, &GLVRAMTex);
 }

 GLTriProg = GLTriVBO = GLTriVAO = 0;
 GLPackProg = GLPackFBO = GLPackTex = 0;
 GLFillProg = GLFillVAO = GLOutFBO = GLOutTex = 0;
 memset(GLPackPBO, 0, sizeof(GLPackPBO));
 GLPackPBOSize = 0;
 GLFBOFB[0] = GLFBOFB[1] = GLTexFB[0] = GLTexFB[1] = 0;
 GLUpProg = GLUpTex = 0;
 GLProg = GLVBO = GLVAO = GLFBO = GLTex = GLBgTex = GLVRAMTex = GLCLUTTex = 0;

 vdp1_glctx_destroy(GLCtx);
 GLCtx = NULL;
}

static void RT_Flush(void)
{
 if(TriCount)
 {
  glUseProgram(GLTriProg);
  glUniform1i(GLTriEpochLoc, FBEpoch[CurWhich]);
  glBindVertexArray(GLTriVAO);
  glBindBuffer(HGL_ARRAY_BUFFER, GLTriVBO);
  glBufferData(HGL_ARRAY_BUFFER, TriCount * TI__COUNT * sizeof(int16_t), TriBuf, HGL_STREAM_DRAW);
  glDrawArraysInstanced(HGL_TRIANGLES, 0, 6, (int32_t)TriCount);
  glBindBuffer(HGL_ARRAY_BUFFER, GLVBO);
  glBindVertexArray(GLVAO);
  glUseProgram(GLProg);
  TriCount = 0;
 }

 if(!InstCount)
  return;

 if(CLUTRows)
 {
  glActiveTexture(HGL_TEXTURE0 + TU_CLUT);
  glTexSubImage2D(HGL_TEXTURE_2D, 0, 0, 0, 16, CLUTRows, HGL_RED_INTEGER, HGL_UNSIGNED_SHORT, CLUTBuf);
  CLUTRows = 0;
 }
 CurCLUTRow = -1;

 glBufferData(HGL_ARRAY_BUFFER, InstCount * IN__COUNT * sizeof(int16_t), InstBuf, HGL_STREAM_DRAW);
 glUniform1i(GLSerialBaseLoc, (int32_t)PassLines);
 glDrawArraysInstanced(HGL_TRIANGLE_STRIP, 0, 4, (int32_t)InstCount);

 PassLines += InstCount;
 InstCount = 0;
}

/*
 * What the lines of a primitive have in common.
 */
typedef struct
{
 uint16_t mode;
 uint16_t color;
 int32_t scx, scy;			/* As stored, 13 bits. */
 int32_t ux0, uy0, ux1, uy1;		/* As stored, 13 bits. */
 bool eos;
 bool mblend;	/* Mesh drawn half-transparent (mesh_blend): reads one copy of the framebuffer, made before the primitive. */
 uint8_t cat;
} RPrim;

static INLINE bool RT_TexelIsEndCode(const unsigned cm, const uint32_t base, const uint32_t t)
{
 switch(cm)
 {
  case 0:
  case 1:
	return ((RVRAM[(base + (t >> 2)) & 0x3FFFF] >> (((t & 0x3) ^ 0x3) << 2)) & 0xF) == 0xF;

  case 2:
  case 3:
  case 4:
	return ((RVRAM[(base + (t >> 1)) & 0x3FFFF] >> (((t & 0x1) ^ 0x1) << 3)) & 0xFF) == 0xFF;

  case 5:
	return (RVRAM[(base + t) & 0x3FFFF] & 0xC000) == 0x4000;

  default:
	return (RVRAM[0] & 0xC000) == 0x4000;
 }
}

/*
 * Primitives that read the framebuffer (half-transparency, shadow, MSB on)
 * are given a copy of it to read from.  The VDP1 draws some pixels more
 * than once within a primitive, and each time it reads what it wrote
 * before, so the copy has to be current whenever a line may touch a pixel
 * that an earlier line of the same primitive touched.  A line never
 * touches the same pixel twice, and horizontal lines on different rows
 * can't touch the same pixel, so:
 *
 *  - Horizontal lines are drawn together, with one copy of the area of the
 *    whole primitive, for as long as each is on a row of its own.
 *
 *  - Any other line is drawn by itself, with a copy of just the area
 *    around it.
 */
static struct
{
 bool full_valid;		/* The copy covers the primitive, and reflects everything but the lines in InstBuf. */
 int32_t x0, y0, x1, y1;	/* Area of the primitive, clamped to the framebuffer. */
 uint32_t rows[16384 / 32];	/* Rows used by the lines in InstBuf. */
} RMW;

static void RT_CopyBg(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
 x0 = HWR_MAX(x0, 0);
 y0 = HWR_MAX(y0, 0);
 x1 = HWR_MIN(x1, (int32_t)(FBW * Scale) - 1);
 y1 = HWR_MIN(y1, (int32_t)(FBH * Scale) - 1);

 if(x0 <= x1 && y0 <= y1)
 {
  glActiveTexture(HGL_TEXTURE0 + TU_BG);
  glCopyTexSubImage2D(HGL_TEXTURE_2D, 0, x0, y0, x0, y0, x1 + 1 - x0, y1 + 1 - y0);
 }
}

/* Call before adding each line of a primitive that reads the framebuffer. */
static void RT_RMWLine(const line_vertex* p0, const line_vertex* p1)
{
 const bool wide = (Scale > 1);
 const int32_t ax = wide ? p0->x : sign_x_to_s32(11, p0->x);
 const int32_t ay = wide ? p0->y : sign_x_to_s32(11, p0->y);
 const int32_t bx = wide ? p1->x : sign_x_to_s32(11, p1->x);
 const int32_t by = wide ? p1->y : sign_x_to_s32(11, p1->y);

 if(ay == by)
 {
  const unsigned row = ay & 0x3FFF;

  if(!RMW.full_valid || (RMW.rows[row >> 5] & (1U << (row & 0x1F))))
  {
   RT_Flush();
   RT_CopyBg(RMW.x0, RMW.y0, RMW.x1, RMW.y1);
   RMW.full_valid = true;
   memset(RMW.rows, 0, sizeof(RMW.rows));
  }

  RMW.rows[row >> 5] |= 1U << (row & 0x1F);
 }
 else
 {
  RT_Flush();
  RT_CopyBg(HWR_MIN(ax, bx) - 1, HWR_MIN(ay, by) - 1, HWR_MAX(ax, bx) + 1, HWR_MAX(ay, by) + 1);
  RMW.full_valid = false;	/* Whatever comes next has to flush this line, and make a new copy. */
 }
}

/*
 * Adds one line; the equivalent of SetupDrawLine().  Returns true if the
 * VDP1's pre-clipping reduced the line to a point, in which case nothing
 * was added unless 'force' is true.
 */
static bool RT_AddLine(const RPrim* pr, line_vertex p0, line_vertex p1, const bool aa, const bool textured, const uint32_t tex_base, const bool force)
{
 const uint16_t mode = pr->mode;
 const bool wide = (Scale > 1);
 const int32_t S = Scale;
 /* Clipping bounds in framebuffer pixels. */
 const int32_t c_scx = (pr->scx & 0x3FF) * S + (S - 1);
 const int32_t c_scy = (pr->scy & 0x3FF) * S + (S - 1);
 const int32_t c_ux0 = (pr->ux0 & 0x3FF) * S;
 const int32_t c_uy0 = (pr->uy0 & 0x3FF) * S;
 const int32_t c_ux1 = (pr->ux1 & 0x3FF) * S + (S - 1);
 const int32_t c_uy1 = (pr->uy1 & 0x3FF) * S + (S - 1);
 bool clipped = false;
 int32_t dx, dy, max_adx_ady, x0, y0;
 int16_t* rec;

 /* In drawing order with primitives drawn as triangles; and room for one
    more line, before a lookup table row is taken for it. */
 if(MDFN_UNLIKELY(TriCount) || MDFN_UNLIKELY(InstCount == INST_MAX))
  RT_Flush();

 if(wide)
 {
  /* Same tests as below, without the 13-bit arithmetic. */
  if(!(mode & 0x800))
  {
   bool swapped;

   if((mode & 0x600) == 0x400)
   {
    clipped |= (p0.x > c_ux1 && p1.x > c_ux1) || (p0.x < c_ux0 && p1.x < c_ux0);
    clipped |= (p0.y > c_uy1 && p1.y > c_uy1) || (p0.y < c_uy0 && p1.y < c_uy0);
    swapped = (p0.y == p1.y) && (p0.x < c_ux0 || p0.x > c_ux1);
   }
   else
   {
    clipped |= (p0.x > c_scx && p1.x > c_scx) || (p0.x < 0 && p1.x < 0);
    clipped |= (p0.y > c_scy && p1.y > c_scy) || (p0.y < 0 && p1.y < 0);
    swapped = (p0.y == p1.y) && (p0.x < 0 || p0.x > c_scx);
   }

   if(clipped)
    p1 = p0;
   else if(swapped)
   {
    const line_vertex tmp = p0;

    p0 = p1;
    p1 = tmp;
   }
  }
 }
 else
 {
  p0.x &= 0x1FFF;
  p0.y &= 0x1FFF;
  p1.x &= 0x1FFF;
  p1.y &= 0x1FFF;
 }

 if(!wide && !(mode & 0x800))	/* Pre-clipping not disabled */
 {
  bool swapped = false;

  if((mode & 0x600) == 0x400)
  {
   clipped |= (bool)((((pr->ux1 - p0.x) & (pr->ux1 - p1.x)) | ((p0.x - pr->ux0) & (p1.x - pr->ux0))) & 0x1000);
   clipped |= (bool)((((pr->uy1 - p0.y) & (pr->uy1 - p1.y)) | ((p0.y - pr->uy0) & (p1.y - pr->uy0))) & 0x1000);

   swapped = (p0.y == p1.y) & ((p0.x < pr->ux0) | (p0.x > pr->ux1));
  }
  else
  {
   clipped |= (bool)((((pr->scx - p0.x) & (pr->scx - p1.x)) | (p0.x & p1.x)) & 0x1000);
   clipped |= (bool)((((pr->scy - p0.y) & (pr->scy - p1.y)) | (p0.y & p1.y)) & 0x1000);

   swapped = (p0.y == p1.y) & (p0.x > pr->scx);
  }

  if(clipped)
   p1 = p0;
  else if(swapped)
  {
   const line_vertex tmp = p0;

   p0 = p1;
   p1 = tmp;
  }
 }

 if(clipped && !force)
  return true;

 dx = wide ? (p1.x - p0.x) : sign_x_to_s32(13, p1.x - p0.x);
 dy = wide ? (p1.y - p0.y) : sign_x_to_s32(13, p1.y - p0.y);
 max_adx_ady = HWR_MAX(abs(dx), abs(dy));
 x0 = wide ? p0.x : sign_x_to_s32(11, p0.x);
 y0 = wide ? p0.y : sign_x_to_s32(11, p0.y);
 rec = &InstBuf[InstCount * IN__COUNT];

 rec[IN_X0] = x0;
 rec[IN_Y0] = y0;
 rec[IN_X1] = x0 + dx;
 rec[IN_Y1] = y0 + dy;
 rec[IN_G0] = (int16_t)p0.g;
 rec[IN_G1] = (int16_t)p1.g;
 rec[IN_MODE] = (int16_t)mode;
 rec[IN_COLOR] = (int16_t)pr->color;
 rec[IN_TSTART] = 0;
 rec[IN_TINC] = 0;
 rec[IN_TE0] = -1;
 rec[IN_TEINC] = 0;
 rec[IN_TEADJ] = 0;
 rec[IN_NSTOP] = 0x7FFF;
 rec[IN_FLAGS] = (aa ? INF_AA : 0) | (textured ? INF_TEXTURED : 0);
 rec[IN_CAT] = pr->cat;
 rec[IN_SCX] = c_scx;
 rec[IN_SCY] = c_scy;
 rec[IN_TEXLO] = tex_base & 0x1FF;
 rec[IN_TEXHI] = (tex_base >> 9) & 0x1FF;
 rec[IN_UX0] = c_ux0;
 rec[IN_UY0] = c_uy0;
 rec[IN_UX1] = c_ux1;
 rec[IN_UY1] = c_uy1;
 rec[IN_PRIM] = (int16_t)CurPrimSerial;
 rec[IN_PAD0] = rec[IN_PAD1] = rec[IN_PAD2] = 0;

 if(textured)
 {
  const unsigned cm = (mode >> 3) & 0x7;
  const bool hss = (max_adx_ady < abs(p1.t - p0.t)) && (mode & 0x1000);
  VileTex t;

  if(hss)
   VileTex_Setup(&t, max_adx_ady + 1, p0.t >> 1, p1.t >> 1, 2, pr->eos);
  else
   VileTex_Setup(&t, max_adx_ady + 1, p0.t, p1.t, 1, 0);

  if(cm == 1)
  {
   if(CurCLUTRow < 0)
   {
    if(CLUTRows == CLUTRowsMax)
    {
     /* The record being built is just past the instances drawn here;
        it becomes the first of the next batch. */
     int16_t* const old_rec = rec;

     RT_Flush();
     rec = &InstBuf[0];
     memmove(rec, old_rec, IN__COUNT * sizeof(int16_t));
    }

    memcpy(&CLUTBuf[CLUTRows * 16], CurCLUT, sizeof(CurCLUT));
    CurCLUTRow = CLUTRows++;
   }
   rec[IN_COLOR] = CurCLUTRow;
  }

  rec[IN_TSTART] = t.t;
  rec[IN_TINC] = t.tinc;
  rec[IN_TE0] = t.error;
  rec[IN_TEINC] = t.error_inc;
  rec[IN_TEADJ] = t.error_adj;

  /* The line ends when the second end code is fetched, counting the
     texels that are skipped over when shrinking. */
  if(!(mode & 0x80) && !hss)
  {
   int ec_count = 2;

   if(RT_TexelIsEndCode(cm, tex_base, t.t))
    ec_count--;

   if(t.error_adj > 0)
   {
    const int32_t e_last = t.error + max_adx_ady * t.error_inc;
    const int32_t n_total = (e_last >= 0) ? (e_last / t.error_adj + 1) : 0;
    int32_t n;

    for(n = 1; n <= n_total; n++)
    {
     if(RT_TexelIsEndCode(cm, tex_base, t.t + n * t.tinc))
     {
      if(--ec_count <= 0)
      {
       rec[IN_NSTOP] = HWR_MIN(n, 0x7FFF);
       break;
      }
     }
    }
   }
  }
 }

 InstCount++;

 return clipped;
}

/*
 * Vertices in framebuffer pixels at scale above 1.  A pixel of the
 * original becomes a block of Scale x Scale pixels, so something that
 * covered columns x0 through x1 has to cover Scale * x0 through
 * Scale * x1 + (Scale - 1).  That's done for primitives that are
 * rectangles with horizontal and vertical sides (or else 2D games would
 * have gaps between their tiles); the vertices of anything else are just
 * moved to the middle of their blocks, so that primitives that share
 * vertices keep sharing them.
 */
static void ScaleVerts(const unsigned type, const unsigned n, int32_t (*v)[2])
{
 const int32_t S = Scale;
 unsigned i;

 if(type <= 0x4 && n == 4)
 {
  const bool ra = (v[0][1] == v[1][1] && v[2][1] == v[3][1] && v[0][0] == v[3][0] && v[1][0] == v[2][0]);
  const bool rb = (v[0][0] == v[1][0] && v[2][0] == v[3][0] && v[0][1] == v[3][1] && v[1][1] == v[2][1]);

  if(ra || rb)
  {
   /* Which vertices are on the far side, per axis; a bit per vertex. */
   unsigned side_x = ra ? 0x6 : 0xC;
   unsigned side_y = ra ? 0xC : 0x6;

   if(ra ? (v[0][0] > v[1][0]) : (v[0][0] > v[2][0]))
    side_x ^= 0xF;

   if(ra ? (v[0][1] > v[2][1]) : (v[0][1] > v[1][1]))
    side_y ^= 0xF;

   for(i = 0; i < 4; i++)
   {
    v[i][0] = v[i][0] * S + (((side_x >> i) & 1) ? (S - 1) : 0);
    v[i][1] = v[i][1] * S + (((side_y >> i) & 1) ? (S - 1) : 0);
   }
   return;
  }
 }

 for(i = 0; i < n; i++)
 {
  v[i][0] = v[i][0] * S + (S >> 1);
  v[i][1] = v[i][1] * S + (S >> 1);
 }
}

/* EdgeStepper_Setup() without the 13-bit arithmetic (which stepping
   doesn't depend on, as long as nothing overflows). */
static void WideEdgeSetup(EdgeStepper* e, const bool gourauden, const line_vertex* p0, const line_vertex* p1, const int32_t dmax)
{
 const int32_t dx = p1->x - p0->x;
 const int32_t dy = p1->y - p0->y;
 const int32_t abs_dx = abs(dx);
 const int32_t abs_dy = abs(dy);
 const int32_t max_adxdy = HWR_MAX(abs_dx, abs_dy);

 e->x = p0->x;
 e->x_inc = (dx >= 0) ? 1 : -1;
 e->x_error_inc =  (2 * abs_dx);
 e->x_error_adj = -(2 * max_adxdy);
 e->x_error = (max_adxdy - (2 * max_adxdy)) - 1;
 e->x_error_cmp = (dy < 0) ? -1 : 0;

 e->y = p0->y;
 e->y_inc = (dy >= 0) ? 1 : -1;
 e->y_error_inc =  (2 * abs_dy);
 e->y_error_adj = -(2 * max_adxdy);
 e->y_error = (max_adxdy - (2 * max_adxdy)) - 1;
 e->y_error_cmp = (dx < 0) ? -1 : 0;

 e->d_error = dmax - (2 * dmax) - 1;
 e->d_error_inc =  (2 * max_adxdy);
 e->d_error_adj = -(2 * dmax);
 e->d_error_cmp = (((abs_dy > abs_dx) ? dy : dx) < 0) ? -1 : 0;

 if(gourauden)
  Gourauder_Setup(&e->g, max_adxdy + 1, p0->g, p1->g);
}

static void RT_ApplyVRAM(const uint16_t* p);

/* 0 if convex (including triangles with two vertices in one place) and not
   folded back on itself; 1 if it has no area; 2 otherwise. */
static unsigned QuadShape(const int32_t (*v)[2])
{
 int64_t area2 = 0;
 unsigned i;

 for(i = 0; i < 4; i++)
  area2 += (int64_t)v[i][0] * v[(i + 1) & 3][1] - (int64_t)v[(i + 1) & 3][0] * v[i][1];

 if(!area2)
  return 1;

 for(i = 0; i < 4; i++)
 {
  const int64_t ax = v[i][0] - v[(i + 3) & 3][0];
  const int64_t ay = v[i][1] - v[(i + 3) & 3][1];
  const int64_t bx = v[(i + 1) & 3][0] - v[i][0];
  const int64_t by = v[(i + 1) & 3][1] - v[i][1];
  const int64_t z = ax * by - ay * bx;

  /* With an edge of length 0, the other three vertices are a triangle
     (there's area), which is convex. */
  if((!ax && !ay) || (!bx && !by))
   continue;

  if(!z)
  {
   if((ax * bx + ay * by) < 0)
    return 2;
  }
  else if((z > 0) != (area2 > 0))
   return 2;
 }

 return 0;
}

/* Whether any row of the texture has two or more end codes (at the
   second, the VDP1 stops drawing the line). */
static bool RT_TexHasEndCodePairs(const unsigned cm, const uint32_t tex_base, const uint32_t w, const uint32_t h)
{
 const uint32_t row_words = w >> VDP1_spr_w_shift_tab[cm];
 uint32_t x, y;

 for(y = 0; y < h; y++)
 {
  const uint32_t base = tex_base + y * row_words;
  unsigned n = 0;

  for(x = 0; x < w; x++)
  {
   if(RT_TexelIsEndCode(cm, base, x) && ++n >= 2)
    return true;
  }
 }

 return false;
}

/*
 * Adds a sprite or polygon as triangles, if it can be.  p: Gouraud values
 * at the vertices (in .g); ov: original vertices.
 */
static bool RT_AddTriQuad(const RPrim* pr, const uint16_t* cmd, const line_vertex* p, const int32_t (*ov)[2], const uint32_t tex_base, const int32_t dmax1, const bool textured, const uint16_t* vp, const uint16_t* const ve)
{
 const uint16_t mode = pr->mode;
 const unsigned cm = (mode >> 3) & 0x7;
 const uint32_t w = ((cmd[0x5] >> 8) & 0x3F) << 3;
 const uint32_t h = cmd[0x5] & 0xFF;
 const int32_t S = Scale;
 unsigned shape, i;
 int16_t* rec;

 if((pr->cat & CAT_RMW) || pr->mblend)
 {
  PassTriRejects[0]++;
  return false;
 }

 /* VRAM written while the primitive was being drawn has to be applied
    between its lines; and with high-speed shrink, a change to the
    even/odd coordinate select bit. */
 while(vp < ve && (vp[0] == OP_VRAM_AT || vp[0] == OP_EOS_AT))
 {
  if(vp[0] == OP_VRAM_AT || (mode & 0x1000))
  {
   PassTriRejects[1]++;
   return false;
  }

  vp += 3;
 }

 if(textured)
 {
  if(cm >= 6 || !w || !h)
  {
   PassTriRejects[2]++;
   return false;
  }

  if(!(mode & 0x80) && RT_TexHasEndCodePairs(cm, tex_base, w, h))
  {
   PassTriRejects[3]++;
   return false;
  }
 }

 if((shape = QuadShape(ov)))
 {
  PassTriRejects[3 + shape]++;
  return false;
 }

 /* In drawing order with primitives drawn line by line. */
 if(InstCount || TriCount == TRI_MAX)
  RT_Flush();

 rec = &TriBuf[TriCount * TI__COUNT];

 for(i = 0; i < 4; i++)
 {
  rec[TI_X0 + (i << 1)] = ov[i][0];
  rec[TI_Y0 + (i << 1)] = ov[i][1];
  rec[TI_G0 + i] = (int16_t)p[i].g;
 }

 rec[TI_MODE] = (int16_t)mode;
 rec[TI_COLOR] = (int16_t)pr->color;
 rec[TI_CAT] = pr->cat;
 rec[TI_PRIM] = (int16_t)CurPrimSerial;
 rec[TI_TEXLO] = tex_base & 0x1FF;
 rec[TI_TEXHI] = (tex_base >> 9) & 0x1FF;
 rec[TI_TW] = w;
 rec[TI_TH] = h;
 rec[TI_UX0] = (pr->ux0 & 0x3FF) * S;
 rec[TI_UY0] = (pr->uy0 & 0x3FF) * S;
 rec[TI_UX1] = (pr->ux1 & 0x3FF) * S + (S - 1);
 rec[TI_UY1] = (pr->uy1 & 0x3FF) * S + (S - 1);
 rec[TI_SCX] = (pr->scx & 0x3FF) * S + (S - 1);
 rec[TI_SCY] = (pr->scy & 0x3FF) * S + (S - 1);
 rec[TI_FLAGS] = (textured ? TIF_TEXTURED : 0) | (((cmd[0] >> 4) & 0x1) ? TIF_HINV : 0) | (((cmd[0] >> 5) & 0x1) ? TIF_VINV : 0) | ((mode & 0x1000) ? TIF_HSS : 0) | (pr->eos ? TIF_EOS : 0);
 rec[TI_DMAX] = dmax1;

 TriCount++;
 PassTriPrims++;

 return true;
}

/*
 * Sprites and polygons; the equivalent of SpriteBase() + SpriteResumeBase(),
 * and CMD_PolygonG_T() + PolygonResumeBase().  *vpp: records that follow
 * the primitive in the pass (VRAM and register writes made during it);
 * advanced past those that are used.
 */
static void RT_AddQuad(RPrim* pr, const uint16_t* r, const uint16_t** vpp, const uint16_t* const ve)
{
 const uint16_t* const cmd = &r[PR_CMD];
 const bool textured = !(cmd[0] & 0x4);
 const bool gourauden = (bool)(pr->mode & 0x4);
 const uint32_t w = ((cmd[0x5] >> 8) & 0x3F) << 3;
 const bool wide = (Scale > 1);
 const uint16_t* vp = *vpp;
 line_vertex lp[2];
 PrimSetup ps;
 /* Don't merge e0 and e1 into a single array; see the comment about gcc
    bug #113255 in vdp1_sprite.c. */
 EdgeStepper e0, e1;
 VileTex big_t;
 uint32_t tex_base;
 int32_t dmax1, dmax, iter;

 memcpy(&ps, &r[PR_SETUP], sizeof(ps));
 e0 = ps.e0;
 e1 = ps.e1;
 big_t = ps.big_t;
 tex_base = ps.tex_base;
 dmax1 = ps.iter;
 dmax = ps.iter;

 if(wide)
 {
  int32_t v[4][2];
  int32_t ov[4][2];
  line_vertex p[4];
  unsigned i;

  ComputeVerts(cmd, (int16_t)r[PR_LX], (int16_t)r[PR_LY], v);
  memcpy(ov, v, sizeof(v));
  ScaleVerts(cmd[0] & 0x7, 4, v);

  for(i = 0; i < 4; i++)
  {
   p[i].x = v[i][0];
   p[i].y = v[i][1];
   p[i].g = 0;
   p[i].t = 0;
  }

  if(gourauden)
  {
   /* The Gouraud table as the VDP1 latched it isn't recorded, but what
      the edges start and end with is close enough. */
   EdgeStepper t0 = ps.e0;
   EdgeStepper t1 = ps.e1;
   int32_t k;

   p[0].g = Gourauder_Current(&t0.g);
   p[1].g = Gourauder_Current(&t1.g);

   for(k = 0; k < dmax1; k++)
   {
    EdgeStepper_Step_gouraud(&t0);
    EdgeStepper_Step_gouraud(&t1);
   }

   p[3].g = Gourauder_Current(&t0.g);
   p[2].g = Gourauder_Current(&t1.g);
  }

  if(Triangles && RT_AddTriQuad(pr, cmd, p, (const int32_t (*)[2])ov, tex_base, dmax1, textured, vp, ve))
   return;

  dmax =               abs(p[3].x - p[0].x);
  dmax = HWR_MAX(dmax, abs(p[3].y - p[0].y));
  dmax = HWR_MAX(dmax, abs(p[2].x - p[1].x));
  dmax = HWR_MAX(dmax, abs(p[2].y - p[1].y));

  WideEdgeSetup(&e0, gourauden, &p[0], &p[3], dmax);
  WideEdgeSetup(&e1, gourauden, &p[1], &p[2], dmax);

  if(textured)
  {
   const unsigned cm = (pr->mode >> 3) & 0x7;
   const uint32_t h = cmd[0x5] & 0xFF;
   const bool v_inv = (cmd[0] >> 5) & 0x1;
   int32_t tv[2];

   tv[0 ^ v_inv] = 0;
   tv[1 ^ v_inv] = h ? (h - 1) : 0;

   VileTex_Setup(&big_t, dmax + 1, tv[0], tv[1], w >> VDP1_spr_w_shift_tab[cm], 0);
  }
 }

 lp[0].t = lp[1].t = 0;
 lp[0].g = lp[1].g = 0;

 if(textured)
 {
  const bool h_inv = (cmd[0] >> 4) & 0x1;

  lp[0 ^ h_inv].t = 0;
  lp[1 ^ h_inv].t = w ? (w - 1) : 0;
 }

 for(iter = dmax; iter >= 0; iter--)
 {
  uint32_t line_tex_base = 0;
  /* VRAM and register writes made when this line was the next to be
     drawn.  (The line numbers are those of the software renderer.) */
  const int32_t iter1 = (wide && dmax) ? (int32_t)((int64_t)iter * dmax1 / dmax) : iter;

  while(MDFN_UNLIKELY(vp < ve && (vp[0] == OP_VRAM_AT || vp[0] == OP_EOS_AT) && (int16_t)vp[1] >= iter1))
  {
   if(vp[0] == OP_EOS_AT)
   {
    pr->eos = (bool)vp[2];
    vp += 3;
   }
   else
   {
    RT_Flush();
    RT_ApplyVRAM(vp + 2);
    vp += 6 + (size_t)(vp[4] | ((uint32_t)vp[5] << 16));
   }
  }

  lp[0].x = e0.x;
  lp[0].y = e0.y;
  lp[1].x = e1.x;
  lp[1].y = e1.y;

  if(gourauden)
  {
   lp[0].g = Gourauder_Current(&e0.g);
   lp[1].g = Gourauder_Current(&e1.g);
  }

  if(textured)
   line_tex_base = tex_base + VileTex_PreStep(&big_t);

  if((pr->cat & CAT_RMW) && !pr->mblend)
   RT_RMWLine(&lp[0], &lp[1]);

  RT_AddLine(pr, lp[0], lp[1], true, textured, line_tex_base, !iter);

  if(gourauden)
  {
   EdgeStepper_Step_gouraud(&e0);
   EdgeStepper_Step_gouraud(&e1);
  }
  else
  {
   EdgeStepper_Step_nogouraud(&e0);
   EdgeStepper_Step_nogouraud(&e1);
  }
 }

 *vpp = vp;
}

/*
 * Lines and polylines; the equivalent of RESUME_Line().
 */
static void RT_AddLines(const RPrim* pr, const uint16_t* r)
{
 const uint16_t* const cmd = &r[PR_CMD];
 const uint32_t num_lines = (cmd[0] & 0x1) ? 4 : 1;
 const int32_t lx = (int16_t)r[PR_LX];
 const int32_t ly = (int16_t)r[PR_LY];
 uint32_t iter;

 for(iter = 0; iter < num_lines; iter++)
 {
  line_vertex lp[2];

  lp[0].x = sign_x_to_s32(13, cmd[0x6 + (((iter << 1) + 0) & 0x7)] & 0x1FFF) + lx;
  lp[0].y = sign_x_to_s32(13, cmd[0x7 + (((iter << 1) + 0) & 0x7)] & 0x1FFF) + ly;
  lp[1].x = sign_x_to_s32(13, cmd[0x6 + (((iter << 1) + 2) & 0x7)] & 0x1FFF) + lx;
  lp[1].y = sign_x_to_s32(13, cmd[0x7 + (((iter << 1) + 2) & 0x7)] & 0x1FFF) + ly;
  lp[0].t = lp[1].t = 0;
  lp[0].g = lp[1].g = 0;

  if(pr->mode & 0x4)
  {
   lp[0].g = r[PR_G0 + ((iter + 0) & 0x3)];
   lp[1].g = r[PR_G0 + ((iter + 1) & 0x3)];
  }

  if(Scale > 1)
  {
   /*
    * As many lines side by side as it takes to cover the blocks of pixels
    * that the pixels of the original line have become.
    */
   line_vertex base[2];
   const int32_t S = Scale;
   int32_t dx, dy, dmaj, j;
   bool ymaj;

   base[0] = lp[0];
   base[1] = lp[1];
   dx = base[1].x - base[0].x;
   dy = base[1].y - base[0].y;
   ymaj = (abs(dy) > abs(dx));
   dmaj = ymaj ? dy : dx;

   for(j = 0; j < S; j++)
   {
    unsigned i;

    for(i = 0; i < 2; i++)
    {
     const bool low_end = (dmaj >= 0) ? (i == 0) : (i == 1);
     const int32_t maj = (ymaj ? base[i].y : base[i].x) * S + (low_end ? 0 : (S - 1));
     const int32_t mnr = (ymaj ? base[i].x : base[i].y) * S + j;

     lp[i].x = ymaj ? mnr : maj;
     lp[i].y = ymaj ? maj : mnr;
    }

    if((pr->cat & CAT_RMW) && !pr->mblend)
     RT_RMWLine(&lp[0], &lp[1]);

    RT_AddLine(pr, lp[0], lp[1], false, false, 0, true);
   }
   continue;
  }

  if((pr->cat & CAT_RMW) && !pr->mblend)
   RT_RMWLine(&lp[0], &lp[1]);

  RT_AddLine(pr, lp[0], lp[1], false, false, 0, true);
 }
}

static void RT_AddPrim(const uint16_t* r, const uint16_t** vpp, const uint16_t* const ve)
{
 const uint16_t* const cmd = &r[PR_CMD];
 const unsigned type = cmd[0] & 0x7;
 RPrim pr;
 bool msb_on, rmw;

 CurPrimSerial = HWR_MIN(FBPrims[CurWhich], 0xFFFE);
 FBPrims[CurWhich]++;

 pr.mode = cmd[0x2];
 pr.color = cmd[0x3];
 pr.scx = r[PR_SCX];
 pr.scy = r[PR_SCY];
 pr.ux0 = r[PR_UX0];
 pr.uy0 = r[PR_UY0];
 pr.ux1 = r[PR_UX1];
 pr.uy1 = r[PR_UY1];
 pr.eos = (bool)(r[PR_FLAGS] & PRF_EOS);

 msb_on = (bool)(pr.mode & 0x8000);
 rmw = msb_on || (pr.mode & 0x1);

 pr.mblend = MeshBlend && (pr.mode & 0x8100) == 0x100;
 pr.cat = CAT_GPU | type;

 if((pr.mode & 0x8004) == 0x4)
  pr.cat |= CAT_GOURAUD;

 if(rmw)
  pr.cat |= CAT_RMW;

 if(pr.mode & 0x100)
  pr.cat |= CAT_MESH;

 if(pr.mode & 0x400)
  pr.cat |= CAT_UCLIP;

 PassCatPrims[pr.cat]++;

 if(type < 0x4 && ((pr.mode >> 3) & 0x7) == 1 && memcmp(CurCLUT, &r[PR_CLUT], sizeof(CurCLUT)))
 {
  memcpy(CurCLUT, &r[PR_CLUT], sizeof(CurCLUT));
  CurCLUTRow = -1;
 }

 if(rmw || pr.mblend)
 {
  int32_t v[4][2];
  const unsigned n = ComputeVerts(cmd, (int16_t)r[PR_LX], (int16_t)r[PR_LY], v);
  int32_t x0 = 0x7FFFFFFF, y0 = 0x7FFFFFFF, x1 = -0x7FFFFFFF, y1 = -0x7FFFFFFF;
  unsigned i;

  for(i = 0; i < n; i++)
  {
   x0 = HWR_MIN(x0, v[i][0]);
   y0 = HWR_MIN(y0, v[i][1]);
   x1 = HWR_MAX(x1, v[i][0]);
   y1 = HWR_MAX(y1, v[i][1]);
  }

  /* See RT_RMWLine(). */
  RT_Flush();
  RMW.full_valid = false;
  RMW.x0 = (x0 - 1) * (int32_t)Scale;
  RMW.y0 = (y0 - 1) * (int32_t)Scale;
  RMW.x1 = (x1 + 2) * (int32_t)Scale - 1;
  RMW.y1 = (y1 + 2) * (int32_t)Scale - 1;

  /* A mesh drawn half-transparent reads the framebuffer as it was before
     the primitive, for all of its lines. */
  if(pr.mblend)
   RT_CopyBg(RMW.x0, RMW.y0, RMW.x1, RMW.y1);
 }

 if(type >= 0x5)
  RT_AddLines(&pr, r);
 else
  RT_AddQuad(&pr, r, vpp, ve);

 if(rmw)
  RT_Flush();
}

static INLINE bool RT_IsNear(const uint16_t a, const uint16_t b)
{
 bool n = !((a ^ b) & 0x8000);
 unsigned shift;

 for(shift = 0; shift < 15; shift += 5)
 {
  const int d = (int)((a >> shift) & 0x1F) - (int)((b >> shift) & 0x1F);

  n &= (d >= -1 && d <= 1);
 }

 return n;
}

static void RT_PassStats(const unsigned prims, const unsigned fallbacks, const uint16_t* counters)
{
 unsigned i;

 Stats.passes++;
 Stats.prims += prims;
 Stats.lines += PassLines;
 Stats.tri_prims += PassTriPrims;
 for(i = 0; i < 6; i++)
  Stats.tri_rejects[i] += PassTriRejects[i];
 Stats.t_upload += PassTUpload;
 Stats.t_draw += PassTDraw;
 Stats.t_finish += PassTFinish;
 Stats.fallbacks += fallbacks;

 for(i = 0; i < 0x100; i++)
  Stats.cat_prims[i] += PassCatPrims[i];

 for(i = 0; i < END_COUNTERS; i++)
  Stats.emu[i] = counters[2 * i] | ((uint32_t)counters[2 * i + 1] << 16);

 if(++PassesSinceReport >= 600)
 {
  PassesSinceReport = 0;
  PrintStats();
 }
}

/* Scale 1: reads the framebuffer back and compares it with the software
   renderer's. */
static void RT_Compare(const uint16_t* ref)
{
 const uint16_t* const init = InitValid ? InitBuf : NULL;
 uint32_t mismatch = 0;
 uint32_t close_count = 0;
 uint32_t missing = 0;
 uint32_t extra = 0;
 uint32_t interior = 0;
 size_t i;

 glReadPixels(0, 0, FBW, FBH, HGL_RGBA_INTEGER, HGL_UNSIGNED_INT, ReadTexelBuf);

 for(i = 0; i < FBWords; i++)
 {
  ReadbackBuf[i] = (uint16_t)ReadTexelBuf[(i << 2) + 0];
  CatBuf[i] = (uint8_t)ReadTexelBuf[(i << 2) + 1];
 }

 for(i = 0; i < FBWords; i++)
 {
  const uint16_t a = ReadbackBuf[i];
  const uint16_t b = ref[i];

  if(MDFN_UNLIKELY(a != b))
  {
   const size_t x = i & (FBW - 1);
   const size_t y = i >> 9;

   mismatch++;
   close_count += RT_IsNear(a, b);
   Stats.cat_mismatch[CatBuf[i]]++;

   if(init)
   {
    missing += (a == init[i]);
    extra += (b == init[i]);
   }

   interior += (x > 0 && x < (FBW - 1) && y > 0 && y < (FBH - 1) &&
		ReadbackBuf[i - 1] != ref[i - 1] && ReadbackBuf[i + 1] != ref[i + 1] &&
		ReadbackBuf[i - FBW] != ref[i - FBW] && ReadbackBuf[i + FBW] != ref[i + FBW]);
  }
 }

 Stats.pix_mismatch += mismatch;
 Stats.pix_near += close_count;
 Stats.pix_missing += missing;
 Stats.pix_extra += extra;
 Stats.pix_interior += interior;
 Stats.worst_pass = HWR_MAX(Stats.worst_pass, mismatch);
}

static void RT_OutputEnd(void)
{
 glBindVertexArray(GLVAO);
 glUseProgram(GLProg);
 glBindFramebuffer(HGL_FRAMEBUFFER, GLFBO);
}

static void RT_SetTarget(const unsigned which, const bool new_epoch)
{
 CurWhich = which & 1;
 GLTex = GLTexFB[CurWhich];
 GLFBO = GLFBOFB[CurWhich];

 if(new_epoch)
 {
  if(!++FBEpoch[CurWhich])
   FBEpoch[CurWhich]++;

  FBPrims[CurWhich] = 0;
 }
 glUniform1i(GLEpochLoc, FBEpoch[CurWhich]);

 glBindFramebuffer(HGL_FRAMEBUFFER, GLFBO);
 glActiveTexture(HGL_TEXTURE0 + TU_SCRATCH);
 glBindTexture(HGL_TEXTURE_2D, GLTex);
}

static void RT_PublishPresent(const uint32_t seq, const unsigned bands_done)
{
 retro_atomic_store_release_int(&PresentProgress, (int)(seq * 16 + bands_done));
 retro_eventcount_notify(&PresentEC);
}

/*
 * Makes the output copy of a framebuffer, and brings the part of it that
 * can be displayed over to this side.  In bands of lines, each read back
 * through its own buffer and published as soon as it's here, so the VDP2
 * renderer can get going on the first lines while the rest are still
 * being worked on.
 */
static void RT_Present(const unsigned which, const uint32_t seq)
{
 const unsigned slot = seq & 1;
 const unsigned w = PresentRowWords / 2;	/* Texels per row of the packed output. */
 const size_t band_words = (size_t)PresentBandLines * Scale * PresentRowWords;
 const bool use_pbo = (GLPackPBO[0] != 0);
 const int64_t t0 = HWR_TimeUS();
 unsigned i;

 if(!PresentBuf[slot])
 {
  RT_PublishPresent(seq, PresentBands);
  return;
 }

 PresentBufSeq[slot] = seq;

 glActiveTexture(HGL_TEXTURE0 + TU_SCRATCH);
 glBindTexture(HGL_TEXTURE_2D, GLTexFB[which & 1]);
 glBindFramebuffer(HGL_FRAMEBUFFER, GLPackFBO);
 glUseProgram(GLPackProg);
 glUniform1i(GLPackEpochLoc, FBEpoch[which & 1]);
 glBindVertexArray(GLFillVAO);

 for(i = 0; i < PresentBands; i++)
 {
  const int32_t y0 = i * PresentBandLines * Scale;
  const int32_t h = PresentBandLines * Scale;

  glViewport(0, y0, w, h);
  glDrawArraysInstanced(HGL_TRIANGLE_STRIP, 0, 4, 1);

  if(use_pbo)
  {
   glBindBuffer(HGL_PIXEL_PACK_BUFFER, GLPackPBO[i]);
   glReadPixels(0, y0, w, h, GLPackFormat, HGL_UNSIGNED_BYTE, NULL);
  }
 }

 if(use_pbo)
  glFlush();

 for(i = 0; i < PresentBands; i++)
 {
  uint8_t* const dest = (uint8_t*)&PresentBuf[slot][(size_t)i * band_words];
  bool done = false;

  if(use_pbo)
  {
   const void* m;

   glBindBuffer(HGL_PIXEL_PACK_BUFFER, GLPackPBO[i]);
   if((m = glMapBufferRange(HGL_PIXEL_PACK_BUFFER, 0, (ptrdiff_t)GLPackPBOSize, HGL_MAP_READ_BIT)))
   {
    memcpy(dest, m, GLPackPBOSize);
    done = true;
   }
   glUnmapBuffer(HGL_PIXEL_PACK_BUFFER);
  }

  if(!done)
  {
   glBindBuffer(HGL_PIXEL_PACK_BUFFER, 0);
   glReadPixels(0, i * PresentBandLines * Scale, w, PresentBandLines * Scale, GLPackFormat, HGL_UNSIGNED_BYTE, dest);
  }

  RT_PublishPresent(seq, i + 1);
 }
 glBindBuffer(HGL_PIXEL_PACK_BUFFER, 0);
 glViewport(0, 0, FBW * Scale, FBH * Scale);
 RT_OutputEnd();
 glActiveTexture(HGL_TEXTURE0 + TU_SCRATCH);
 glBindTexture(HGL_TEXTURE_2D, GLTex);

 Stats.present_count++;
 Stats.present_us += HWR_TimeUS() - t0;
}

/*
 * p: address (low 16 bits, high bits), count (low 16 bits, high bits),
 * data.  Anything drawn so far must have been flushed.
 */
static void RT_ApplyVRAM(const uint16_t* p)
{
 const uint32_t addr = p[0] | ((uint32_t)p[1] << 16);
 const uint32_t count = p[2] | ((uint32_t)p[3] << 16);

 if(count && addr < VRAMWords && count <= (VRAMWords - addr))
 {
  const uint32_t row0 = addr >> 9;
  const uint32_t row1 = (addr + count - 1) >> 9;

  memcpy(&RVRAM[addr], p + 4, count * sizeof(uint16_t));
  glActiveTexture(HGL_TEXTURE0 + TU_VRAM);
  glTexSubImage2D(HGL_TEXTURE_2D, 0, 0, row0, 512, row1 + 1 - row0, HGL_RED_INTEGER, HGL_UNSIGNED_SHORT, &RVRAM[row0 << 9]);
 }
}

/* One slot: a whole pass, a piece of one, or an output copy request. */
static void RT_RenderPass(const uint16_t* p, const size_t len)
{
 const uint16_t* const e = p + len;
 /* A later piece of a pass, or an output copy request that came in the
    middle of one. */
 const bool cont = RT_InPass && (p == e || p[0] != OP_TARGET);
 const int64_t t_start = HWR_TimeUS();
 bool first_upload = !cont;

 if(!cont)
 {
  RT_InPass = false;
  InitValid = false;
  PassTBusy = 0;
  PassTUpload = 0;
  PassLines = 0;
  memset(PassCatPrims, 0, sizeof(PassCatPrims));
  InstCount = 0;
  TriCount = 0;
  PassTriPrims = 0;
  memset(PassTriRejects, 0, sizeof(PassTriRejects));
 }

 while(p < e)
 {
  switch(*p++)
  {
   default:
	/* Corrupt buffer; shouldn't happen. */
	p = e;
	break;

   case OP_UPLOAD:
	RT_Flush();
	{
	 const int64_t t_up = HWR_TimeUS();
	 const uint16_t up_cat = first_upload ? 0 : CAT_SWCOPY;
	 const bool first_up = first_upload;
	 const size_t count = (size_t)p[2] * p[3];
	 size_t i;

	 first_upload = false;

	 /* The framebuffer at the start of the pass, to classify mismatches. */
	 if(first_up && Scale <= 1 && p[0] == 0 && p[1] == 0 && p[2] == FBW && p[3] == FBH)
	 {
	  memcpy(InitBuf, p + 4, sizeof(InitBuf));
	  InitValid = true;
	 }

	 glActiveTexture(HGL_TEXTURE0 + TU_SCRATCH);
	 glBindTexture(HGL_TEXTURE_2D, GLTex);

	 for(i = 0; i < count; i++)
	 {
	  TexelBuf[(i << 2) + 0] = p[4 + i];
	  TexelBuf[(i << 2) + 1] = up_cat;	/* Not drawn by the GPU. */
	  TexelBuf[(i << 2) + 2] = 0xFFFF;
	  TexelBuf[(i << 2) + 3] = first_up ? 0 : FBEpoch[CurWhich];
	 }

	 if(Scale > 1)
	 {
	  /* Into a texture of the original size, and enlarged from there by
	     the GPU. */
	  const int32_t S = Scale;
	  const int32_t ux = p[0], uy = p[1], uw = p[2], uh = p[3];

	  glBindTexture(HGL_TEXTURE_2D, GLUpTex);
	  glTexSubImage2D(HGL_TEXTURE_2D, 0, ux, uy, uw, uh, HGL_RGBA_INTEGER, HGL_UNSIGNED_SHORT, TexelBuf);
	  glUseProgram(GLUpProg);
	  glBindVertexArray(GLFillVAO);
	  glViewport(ux * S, uy * S, uw * S, uh * S);
	  glDrawArraysInstanced(HGL_TRIANGLE_STRIP, 0, 4, 1);
	  glViewport(0, 0, FBW * S, FBH * S);
	  glBindVertexArray(GLVAO);
	  glUseProgram(GLProg);
	  glBindTexture(HGL_TEXTURE_2D, GLTex);
	 }
	 else
	  glTexSubImage2D(HGL_TEXTURE_2D, 0, p[0], p[1], p[2], p[3], HGL_RGBA_INTEGER, HGL_UNSIGNED_SHORT, TexelBuf);

	 PassTUpload += HWR_TimeUS() - t_up;
	 p += 4 + count;
	}
	break;

   case OP_TARGET:
	RT_SetTarget(p[0], p[2] || !p[1]);
	RT_InPass = true;
	p += 3;
	break;

   case OP_PRESENT:
	RT_Present(p[0], p[1] | ((uint32_t)p[2] << 16));
	p += 3;
	break;

   case OP_VRAM:
	RT_Flush();
	RT_ApplyVRAM(p);
	p += 4 + (size_t)(p[2] | ((uint32_t)p[3] << 16));
	break;

   case OP_PRIM:
	{
	 const uint16_t* vp = p + PR__COUNT;

	 RT_AddPrim(p, &vp, e);
	 p = vp;
	}
	break;

   case OP_EOS_AT:	/* Too late to matter to the primitive. */
	p += 2;
	break;

   case OP_VRAM_AT:	/* Whatever the primitive didn't get to (written after its last line, or it was clipped away). */
	RT_Flush();
	RT_ApplyVRAM(p + 1);
	p += 5 + (size_t)(p[3] | ((uint32_t)p[4] << 16));
	break;

   case OP_END:
	RT_Flush();
	{
	 const int64_t t_a = HWR_TimeUS();

	 glFinish();
	 PassTFinish = HWR_TimeUS() - t_a;
	 PassTDraw = PassTBusy + (t_a - t_start) - PassTUpload;
	}
	RT_InPass = false;
	if(Scale <= 1)
	 RT_Compare(p + 2 + 2 * END_COUNTERS);
	RT_PassStats(p[0], p[1], p + 2);
	p += 2 + 2 * END_COUNTERS + ((Scale <= 1) ? FBWords : 0);
	break;
  }
 }

 if(RT_InPass)
 {
  /* More of the pass to come; get the GPU going on what there is (drivers
     may otherwise hold on to the commands). */
  RT_Flush();
  glFlush();
  PassTBusy += HWR_TimeUS() - t_start;
 }
 else
 {
  InstCount = 0;
  TriCount = 0;
 }
}

/* Render thread: done with the GPU. */
static void GateLeave(void)
{
 retro_atomic_fetch_add_seq_cst_int(&Gate, -GATE_HELD);
 retro_eventcount_notify(&GateEC);
}

/* Render thread: enters the GPU gate, unless it's closed. */
static bool GateEnter(void)
{
 if(!(retro_atomic_fetch_add_seq_cst_int(&Gate, GATE_HELD) & GATE_CLOSED))
  return true;

 GateLeave();
 return false;
}

/*
 * Main thread: the app is in the background, or in the foreground; may well
 * be what it was already.  In the background, returns once the render
 * thread, if there is one, is done with the GPU.  The render thread never
 * waits for another thread while it holds the gate.
 */
static void SetBackground(int in_background)
{
 if((retro_atomic_load_acquire_int(&Gate) & GATE_CLOSED) != (in_background ? GATE_CLOSED : 0))
 {
  retro_atomic_fetch_add_seq_cst_int(&Gate, in_background ? GATE_CLOSED : -GATE_CLOSED);
  retro_eventcount_notify(&QWakeEC);
 }

 while(in_background && (retro_atomic_load_acquire_int(&Gate) & GATE_HELD))
 {
  const int key = retro_eventcount_prepare_wait(&GateEC);

  if(retro_atomic_load_acquire_int(&Gate) & GATE_HELD)
   retro_eventcount_commit_wait(&GateEC, key);
  else
   retro_eventcount_cancel_wait(&GateEC);
 }
}

/* The gate is closed until the app is known to be in the foreground.
   Returns false, with nothing left behind, if there can't be one. */
static bool GateSetup(void)
{
 if(!GateReady)
 {
  retro_atomic_int_init(&Gate, GATE_CLOSED);

  if(retro_eventcount_init(&GateEC))
  {
   if(retro_eventcount_init(&QWakeEC))
   {
    if(!(GateReady = vdp1_glctx_watch_background(SetBackground)))
     retro_eventcount_free(&QWakeEC);
   }

   if(!GateReady)
    retro_eventcount_free(&GateEC);
  }
 }

 return GateReady;
}

static void RT_ReportInit(const int status)
{
 if(!retro_atomic_load_acquire_int(&RTInitStatus))
 {
  retro_atomic_store_release_int(&RTInitStatus, status);
  retro_eventcount_notify(&PresentEC);
 }
}

/* Makes a context, with the gate entered.  Returns false, and leaves the
   gate, if that fails. */
static bool RT_StartGL(void)
{
 RT_InPass = false;
 InstCount = 0;
 TriCount = 0;
 memset(FBPrims, 0, sizeof(FBPrims));
 memset(CurCLUT, 0, sizeof(CurCLUT));
 memset(&RMW, 0, sizeof(RMW));

 if(RT_InitGL())
 {
  log_cb(RETRO_LOG_INFO, "VDP1 hardware renderer: OpenGL (%s)\n", RTInfo);
  return true;
 }

 RT_KillGL();
 GateLeave();
 log_cb(RETRO_LOG_WARN, "VDP1 hardware renderer unavailable, using the software renderer: %s\n", RTInfo);
 return false;
}

static void RT_StopGL(void)
{
 retro_atomic_store_release_int(&ContextNum, 0);
 RT_KillGL();
 GateLeave();
}

static void RThreadEntry(void* data)
{
 uint32_t cons = 0;
 int contexts = 0;	/* Contexts made so far; the last one's number. */
 bool up = false;	/* There is a context, and the gate is held. */
 bool failed = false;

 (void)data;

 for(;;)
 {
  const bool closed = retro_atomic_load_acquire_int(&Gate) & GATE_CLOSED;

  if(up && closed)
  {
   RT_StopGL();
   up = false;
   log_cb(RETRO_LOG_INFO, "VDP1 hardware renderer: stopped while the app is in the background.\n");
  }
  else if(!up && !failed && !closed && GateEnter())
  {
   if((up = RT_StartGL()))
    retro_atomic_store_release_int(&ContextNum, ++contexts);
   failed = !up;
   RT_ReportInit(up ? RTI_UP : RTI_FAILED);
  }
  else if(!up && !failed)
   RT_ReportInit(RTI_WAITING);

  if((uint32_t)retro_atomic_load_acquire_int(&QPush) != cons)
  {
   const unsigned slot = cons % HWR_QSLOTS;

   if(up && SlotContext[slot] == contexts)
    RT_RenderPass(SlotMem + (size_t)slot * HWR_SLOT_WORDS, SlotLen[slot]);
   else if(SlotPresent[slot])	/* PresentBufSeq tells that nothing was copied. */
    RT_PublishPresent(SlotPresent[slot], PresentBands);

   cons++;
   retro_atomic_store_release_int(&QPop, (int)cons);
   retro_eventcount_notify(&QSpaceEC);
   continue;
  }

  /* Only once everything handed over has been done. */
  if(retro_atomic_load_acquire_int(&RTExitReq))
   break;

  {
   const int key = retro_eventcount_prepare_wait(&QWakeEC);
   const bool closed_now = retro_atomic_load_acquire_int(&Gate) & GATE_CLOSED;

   if((uint32_t)retro_atomic_load_acquire_int(&QPush) == cons && !retro_atomic_load_acquire_int(&RTExitReq) && (failed || up != closed_now))
    retro_eventcount_commit_wait(&QWakeEC, key);
   else
    retro_eventcount_cancel_wait(&QWakeEC);
  }
 }

 if(up)
  RT_StopGL();
}

/*
 *
 *
 *
 */
void VDP1_HWR_Init(const unsigned renderer, const unsigned scale, const bool fill_gaps, const bool triangles, const bool mesh_blend)
{
 unsigned i;

 VDP1_HWR_Active = false;

 if(renderer != VDP1_RENDERER_OPENGL)
  return;

 {
  const char* fm = getenv("MDFN_SS_VDP1_HWR_FORCEMODES");

  ForceModes = fm ? (unsigned)atoi(fm) : 0;
  ForceModesCounter = 0;
 }

 Scale = HWR_MIN(8, HWR_MAX(1, scale));
 FillGaps = fill_gaps;
 Triangles = (Scale > 1) && triangles;
 MeshBlend = (Scale > 1) && mesh_blend;
 PresentRowWords = 352 * Scale + (MeshBlend ? 352 * Scale / 16 : 0);

 ProdPush = 0;
 CurOpen = false;
 CurBuf = NULL;
 CurLen = 0;
 OpenPrimOffs = NO_OPEN_PRIM;
 PassValid = false;
 Pending.valid = false;
 memset(EmuCounters, 0, sizeof(EmuCounters));
 memset(&Stats, 0, sizeof(Stats));
 PassesSinceReport = 0;
 CurContext = 0;
 CurPresent = 0;

 LastEndValid[0] = LastEndValid[1] = false;
 LastEndGen[0] = LastEndGen[1] = 0;
 NewEpoch[0] = NewEpoch[1] = true;
 LastDrawPtr = NULL;
 LastPresent.valid = false;
 DispSeq = 0;
 PresentSeqCounter = 0;
 PresentBufSeq[0] = PresentBufSeq[1] = 0;

 retro_atomic_int_init(&QPush, 0);
 retro_atomic_int_init(&QPop, 0);
 retro_atomic_int_init(&RTExitReq, 0);
 retro_atomic_int_init(&RTInitStatus, 0);
 retro_atomic_int_init(&PresentProgress, 0);
 retro_atomic_int_init(&ContextNum, 0);

 /* Everything the renderer needs during play, allocated now. */
 SlotMem = (uint16_t*)malloc((size_t)HWR_QSLOTS * HWR_SLOT_WORDS * sizeof(uint16_t));
 for(i = 0; i < 2; i++)
  PresentBuf[i] = (Scale > 1) ? (uint16_t*)malloc((size_t)PresentRowWords * FBH * Scale * sizeof(uint16_t)) : NULL;

 if(!SlotMem || (Scale > 1 && (!PresentBuf[0] || !PresentBuf[1])))
 {
  log_cb(RETRO_LOG_WARN, "VDP1 hardware renderer unavailable, using the software renderer: out of memory\n");
  VDP1_HWR_Kill();
  return;
 }

 ECInitMask = 0;
 if(retro_eventcount_init(&QSpaceEC))
  ECInitMask |= 1;
 if(retro_eventcount_init(&PresentEC))
  ECInitMask |= 2;
 if(ECInitMask != 3 || !GateSetup())
 {
  log_cb(RETRO_LOG_WARN, "VDP1 hardware renderer unavailable, using the software renderer: no eventcount, or no way to know when the app is in the background\n");
  VDP1_HWR_Kill();
  return;
 }

 if(!(RThread = sthread_create(RThreadEntry, NULL)))
 {
  log_cb(RETRO_LOG_WARN, "VDP1 hardware renderer unavailable, using the software renderer: could not start a thread\n");
  VDP1_HWR_Kill();
  return;
 }

 /* The context is made on the render thread, which reports back. */
 while(!retro_atomic_load_acquire_int(&RTInitStatus))
 {
  const int key = retro_eventcount_prepare_wait(&PresentEC);

  if(!retro_atomic_load_acquire_int(&RTInitStatus))
   retro_eventcount_commit_wait(&PresentEC, key);
  else
   retro_eventcount_cancel_wait(&PresentEC);
 }

 /* (The render thread has logged how it went.) */
 if(retro_atomic_load_acquire_int(&RTInitStatus) == RTI_FAILED)
 {
  VDP1_HWR_Kill();
  return;
 }

 if(retro_atomic_load_acquire_int(&RTInitStatus) == RTI_WAITING)
  log_cb(RETRO_LOG_INFO, "VDP1 hardware renderer: starts when the app is in the foreground.\n");
 if(Scale > 1)
  log_cb(RETRO_LOG_INFO, " Drawing at %ux for display%s%s%s.\n", Scale, FillGaps ? ", filling gaps" : "", Triangles ? ", triangles" : "", MeshBlend ? ", mesh blended" : "");
 else
  log_cb(RETRO_LOG_INFO, " Comparison against the software renderer only; displayed output is unaffected.\n");
 if(ForceModes)
  log_cb(RETRO_LOG_WARN, " MDFN_SS_VDP1_HWR_FORCEMODES is set: drawing commands are being altered for testing; the game will not look right.\n");

 VDP1_HWR_Active = true;
}

void VDP1_HWR_Kill(void)
{
 const bool was_active = VDP1_HWR_Active;
 unsigned i;

 VDP1_HWR_Active = false;

 if(RThread)
 {
  retro_atomic_store_release_int(&RTExitReq, 1);
  retro_eventcount_notify(&QWakeEC);
  sthread_join(RThread);
  RThread = NULL;
 }

 /* The render thread is gone; its statistics are safe to read. */
 if(was_active)
  PrintStats();

 if(ECInitMask & 1)
  retro_eventcount_free(&QSpaceEC);
 if(ECInitMask & 2)
  retro_eventcount_free(&PresentEC);
 ECInitMask = 0;

 free(SlotMem);
 SlotMem = NULL;
 for(i = 0; i < 2; i++)
 {
  free(PresentBuf[i]);
  PresentBuf[i] = NULL;
 }

 CurOpen = false;
 CurBuf = NULL;
 LastEndValid[0] = LastEndValid[1] = false;
 LastPresent.valid = false;
 DispSeq = 0;
 PassValid = false;
 Pending.valid = false;
}
