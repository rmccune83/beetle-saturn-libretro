/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* subpix.inc - Recovery of the vertex coordinate fractions that games round away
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
 * The VDP1 takes vertices in whole pixels, so a game has to round what it calculated.  At the original resolution that's
 * lost among the stair steps of every edge, but in an enlarged picture the edges are smooth and their ends still jump
 * from one original pixel to the next, each at a different time: edges of anything that moves slowly wobble.
 *
 * Saturn games do their projection in SH-2 code, each engine in its own way, so there's no one place to take the more
 * precise position from.  Instead, both SH-2s are followed instruction by instruction, and for each value that comes out
 * of a calculation, what it lacks compared to the exact result is kept beside it: the bits an instruction shifts out
 * or the remainder a division leaves are where a fraction comes into being, and moves, additions, multiplications,
 * memory, and DMA carry it along to the VDP1's command table.
 *
 * What's kept for a value never replaces it.  It's a correction to one particular integer, which is kept with it; if the
 * integer that turns up in the register, memory, or command isn't that one(something wrote to it that isn't followed,
 * a save state was loaded, ...), the correction is void.  So whatever goes wrong here, a vertex is off by the largest
 * correction that's accepted(SUBPIX_MAX) at worst, and the emulated system can't notice anything.
 *
 * Each 16-bit half of a value has a correction of its own, in units of that half's lowest bit("lo" and "hi" for
 * registers).  Half of a 32-bit value may be all of a number(two coordinates packed into one register), or the whole
 * part of a 16.16 fixed-point number, whose correction is then the other half; which one it is has been settled by the
 * time the halves are taken apart.
 *
 * A correction is only for what was rounded since the game began calculating the current frame.  What a game keeps from
 * frame to frame(where something is, which way it faces) is where it is, however it got rounded on the way there; if
 * what was lost in one frame were added to what was lost in the next, the correction of such a value would grow and grow,
 * or settle down on some meaningless amount.  So every correction has a stamp that says in which frame it came to be, and
 * ones of different frames are never put together: when they'd meet in a calculation, the current frame's is used, and the
 * older one is dropped; see SPPick().
 */

#include <math.h>
#include <libretro.h>
#include "subpix.h"

extern retro_log_printf_t log_cb;

bool SUBPIX_Active;

/*
 * A vertex's correction can be larger than what rounding alone takes away, since it includes what the errors made earlier
 * in the calculation add up to: when the coordinates before projection are whole numbers of coarse units, one unit can be
 * several pixels close to the camera.
 */
MDFN_STATIC_ASSERT(SUBPIX_MAX * SUBPIX_ONE < 0x7FFF, "SUBPIX_MAX is too large for what SUBPIX_GetVRAM() returns.");

/*
 * Nor does a correction that's this large mean anything while calculating, in any fixed-point format.  Something went
 * wrong(such as the correction feeding back into itself), and it's dropped, so that it can't spread or grow on.
 */
#define SUBPIX_MAX_LO 68719476736.0f	/* 2^36; the lower half of a 64-bit product can be off by a lot. */
#define SUBPIX_MAX_HI 1048576.0f	/* 2^20 */

struct SubPixEnt	/* 16 bits of memory */
{
 float f;
 uint16_t v;
 uint16_t k;	/* Stamp of the correction(which can be 0), or 0 if there isn't one. */
};

struct SubPixReg
{
 uint32_t v;
 float lo;
 float hi;
 uint32_t k;	/* As above. */
};

static struct SubPixCPU
{
 struct SubPixReg R[16];

 uint64_t mac_v;
 double mac_f;	/* In units of bit 0. */
 uint32_t mac_k;	/* As above. */

 struct SubPixReg DVSR;
 struct SubPixReg DVDNTH;
 struct SubPixReg DVDNTL;	/* ...and the quotient. */

 /* Division with DIV1, one bit of the quotient at a time; see SPSoftDivide(). */
 struct
 {
  bool active;		/* DIV0S or DIV0U was executed. */
  bool is_signed;
  bool pair;		/* Dividend is in two registers, the lower half(and the quotient) in Rq. */
  uint8_t q;		/* Rq */
  uint32_t steps;		/* Number of DIV1 so far. */
  uint32_t pc;		/* ...and where the last was. */
  struct SubPixReg hi;		/* Upper half of the dividend, or all of it. */
  struct SubPixReg lo;
  struct SubPixReg divisor;
 } div;

 struct SubPixEnt cda[4096 / 2];	/* Cache data array, when used as RAM. */
} SubPixC[2];

#define SubPixBankEnts ((size_t)1024 * 1024 / 2)
static struct SubPixEnt* SubPixMem;		/* Low work RAM, high work RAM, VDP1 VRAM(and framebuffer). */
static struct SubPixEnt* SubPixMap[128];	/* By bits 20 through 26 of the address. */
static uint8_t* SubPixOpTab;		/* By instruction. */
static struct SubPixEnt* SubPixVRAM;		/* The part of SubPixMem that's VDP1 VRAM; it's the last. */
static uint32_t SubPixNow = 1;		/* Stamp of the current frame, 1 through 65535. */
static uint64_t SubPixOps;		/* Counts instructions, as a measure of time. */

/*
 * Where one frame's calculations end and the next one's begin.  It has to be where the game has that, or else some
 * polygons would be calculated with the correction of, say, a matrix, and others without, and come apart.
 *
 * Some games write each command to VDP1 VRAM when they've calculated it, and are done when the VDP1 is to start drawing.
 * Others put everything together elsewhere, copy it to VRAM all at once, and may be well into the next frame by the time
 * the VDP1 starts.  How long the writing of vertices took the last time tells which it is.
 */
static struct
{
 bool burst;		/* All at once: a frame ends when the first vertex is written.  Otherwise, when the VDP1 starts. */
 bool any;		/* A vertex has been written since the VDP1 last started. */
 uint64_t start;		/* When the VDP1 last started(to draw something new). */
 uint64_t first, last;	/* When the first and last vertices since then were written. */
} SubPixFrame;

enum
{
 SPO_NONE = 0,

 SPO_CLR_N,	/* Rn gets something that isn't followed. */
 SPO_CLR_0,
 SPO_MOV,

 SPO_ST8_AT_N, SPO_ST16_AT_N, SPO_ST32_AT_N,
 SPO_ST8_PD_N, SPO_ST16_PD_N, SPO_ST32_PD_N,
 SPO_ST8_R0_N, SPO_ST16_R0_N, SPO_ST32_R0_N,
 SPO_ST8_DISP, SPO_ST16_DISP, SPO_ST32_DISP,
 SPO_ST8_GBR, SPO_ST16_GBR, SPO_ST32_GBR,

 SPO_LD16_AT_M, SPO_LD32_AT_M,	/* Also with post-increment. */
 SPO_LD16_R0_M, SPO_LD32_R0_M,
 SPO_LD16_DISP, SPO_LD32_DISP,
 SPO_LD16_GBR, SPO_LD32_GBR,

 SPO_SWAPW, SPO_XTRCT,
 SPO_ADD, SPO_ADDI, SPO_ADDC, SPO_SUB, SPO_SUBC, SPO_NEG, SPO_NEGC, SPO_NOT, SPO_DT,
 SPO_AND, SPO_ANDI, SPO_OR, SPO_ORI, SPO_XOR, SPO_XORI,
 SPO_EXTSB, SPO_EXTSW, SPO_EXTUB, SPO_EXTUW,

 SPO_SHLL, SPO_SHLL2, SPO_SHLL8, SPO_SHLL16,
 SPO_SHAR, SPO_SHLR, SPO_SHLR2, SPO_SHLR8, SPO_SHLR16,
 SPO_ROTCL, SPO_ROTCR,
 SPO_DIV0S, SPO_DIV0U, SPO_DIV1,

 SPO_DMULS, SPO_DMULU, SPO_MULL, SPO_MULSW, SPO_MULUW, SPO_MACL, SPO_MACW, SPO_CLRMAC,
 SPO_STS_MACH, SPO_STS_MACL, SPO_STSL_MACH, SPO_STSL_MACL,
 SPO_LDS_MACH, SPO_LDS_MACL, SPO_LDSL_MACH, SPO_LDSL_MACL
};

static MDFN_COLD uint8_t SUBPIX_Decode(const uint16_t instr)
{
 const unsigned l = instr & 0xF;
 const unsigned lb = instr & 0xFF;

 switch(instr >> 12)
 {
  case 0x0:
	switch(l)
	{
	 case 0x2: return SPO_CLR_N;	/* STC */
	 case 0x4: return SPO_ST8_R0_N;
	 case 0x5: return SPO_ST16_R0_N;
	 case 0x6: return SPO_ST32_R0_N;
	 case 0x7: return SPO_MULL;
	 case 0xC: return SPO_CLR_N;	/* MOV.B @(R0,Rm),Rn */
	 case 0xD: return SPO_LD16_R0_M;
	 case 0xE: return SPO_LD32_R0_M;
	 case 0xF: return SPO_MACL;
	}
	switch(lb)
	{
	 case 0x0A: return SPO_STS_MACH;
	 case 0x1A: return SPO_STS_MACL;
	 case 0x2A: return SPO_CLR_N;	/* STS PR,Rn */
	 case 0x29: return SPO_CLR_N;	/* MOVT */
	}
	if(instr == 0x0028)
	 return SPO_CLRMAC;
	if(instr == 0x0019)
	 return SPO_DIV0U;
	break;

  case 0x1: return SPO_ST32_DISP;

  case 0x2:
	switch(l)
	{
	 case 0x0: return SPO_ST8_AT_N;
	 case 0x1: return SPO_ST16_AT_N;
	 case 0x2: return SPO_ST32_AT_N;
	 case 0x4: return SPO_ST8_PD_N;
	 case 0x5: return SPO_ST16_PD_N;
	 case 0x6: return SPO_ST32_PD_N;
	 case 0x7: return SPO_DIV0S;
	 case 0x9: return SPO_AND;
	 case 0xA: return SPO_XOR;
	 case 0xB: return SPO_OR;
	 case 0xD: return SPO_XTRCT;
	 case 0xE: return SPO_MULUW;
	 case 0xF: return SPO_MULSW;
	}
	break;

  case 0x3:
	switch(l)
	{
	 case 0x4: return SPO_DIV1;
	 case 0x5: return SPO_DMULU;
	 case 0x8: return SPO_SUB;
	 case 0xA: return SPO_SUBC;
	 case 0xB: return SPO_SUB;	/* SUBV */
	 case 0xC: return SPO_ADD;
	 case 0xD: return SPO_DMULS;
	 case 0xE: return SPO_ADDC;
	 case 0xF: return SPO_ADD;	/* ADDV */
	}
	break;

  case 0x4:
	if(l == 0xF)
	 return SPO_MACW;

	switch(lb)
	{
	 case 0x00: case 0x20: return SPO_SHLL;
	 case 0x01: return SPO_SHLR;
	 case 0x21: return SPO_SHAR;
	 case 0x04: case 0x05: return SPO_CLR_N;	/* ROTL, ROTR */
	 case 0x24: return SPO_ROTCL;
	 case 0x25: return SPO_ROTCR;
	 case 0x08: return SPO_SHLL2;
	 case 0x18: return SPO_SHLL8;
	 case 0x28: return SPO_SHLL16;
	 case 0x09: return SPO_SHLR2;
	 case 0x19: return SPO_SHLR8;
	 case 0x29: return SPO_SHLR16;
	 case 0x10: return SPO_DT;
	 case 0x02: return SPO_STSL_MACH;
	 case 0x12: return SPO_STSL_MACL;
	 case 0x0A: return SPO_LDS_MACH;
	 case 0x1A: return SPO_LDS_MACL;
	 case 0x06: return SPO_LDSL_MACH;
	 case 0x16: return SPO_LDSL_MACL;
	}
	break;

  case 0x5: return SPO_LD32_DISP;

  case 0x6:
	switch(l)
	{
	 case 0x0: case 0x4: return SPO_CLR_N;	/* MOV.B */
	 case 0x1: case 0x5: return SPO_LD16_AT_M;
	 case 0x2: case 0x6: return SPO_LD32_AT_M;
	 case 0x3: return SPO_MOV;
	 case 0x7: return SPO_NOT;
	 case 0x8: return SPO_CLR_N;	/* SWAP.B */
	 case 0x9: return SPO_SWAPW;
	 case 0xA: return SPO_NEGC;
	 case 0xB: return SPO_NEG;
	 case 0xC: return SPO_EXTUB;
	 case 0xD: return SPO_EXTUW;
	 case 0xE: return SPO_EXTSB;
	 case 0xF: return SPO_EXTSW;
	}
	break;

  case 0x7: return SPO_ADDI;

  case 0x8:
	switch((instr >> 8) & 0xF)
	{
	 case 0x0: return SPO_ST8_DISP;
	 case 0x1: return SPO_ST16_DISP;
	 case 0x4: return SPO_CLR_0;	/* MOV.B @(disp,Rm),R0 */
	 case 0x5: return SPO_LD16_DISP;
	}
	break;

  case 0x9:	/* MOV.W @(disp,PC),Rn */
  case 0xD:	/* MOV.L @(disp,PC),Rn */
  case 0xE:	/* MOV #imm,Rn */
	return SPO_CLR_N;

  case 0xC:
	switch((instr >> 8) & 0xF)
	{
	 case 0x0: return SPO_ST8_GBR;
	 case 0x1: return SPO_ST16_GBR;
	 case 0x2: return SPO_ST32_GBR;
	 case 0x4: return SPO_CLR_0;	/* MOV.B @(disp,GBR),R0 */
	 case 0x5: return SPO_LD16_GBR;
	 case 0x6: return SPO_LD32_GBR;
	 case 0x7: return SPO_CLR_0;	/* MOVA */
	 case 0x9: return SPO_ANDI;
	 case 0xA: return SPO_XORI;
	 case 0xB: return SPO_ORI;
	}
	break;
 }

 return SPO_NONE;
}

/* The upper half's correction, for a value that's one 32-bit number: the lower half. */
static INLINE float SPHiFromLo(const uint32_t v, const float lo)
{
 return ((float)(uint16_t)v + lo) * (1.0f / 65536);
}

/* The correction for a register as one 32-bit number. */
static INLINE float SPNum(const struct SubPixReg* const a)
{
 /* A 16-bit number moved to the upper half; what came after its lowest bit is only known to the upper half. */
 if(!(a->v & 0xFFFF) && a->lo == 0)
  return a->hi * 65536;

 return a->lo;
}

/* Whether the upper half's correction is what the lower half amounts to, i.e. it's one 32-bit number. */
static INLINE bool SPIsNum(const struct SubPixReg* const a)
{
 return fabsf(a->hi - SPHiFromLo(a->v, a->lo)) < (1.0f / 64);
}

static NO_INLINE uint32_t SPPickOld(struct SubPixReg* const a, struct SubPixReg* const b)
{
 const bool ha = a->lo != 0 || !SPIsNum(a);
 const bool hb = b->lo != 0 || !SPIsNum(b);
 struct SubPixReg* d;
 uint32_t ret;

 /* If one is 0, there's nothing to choose. */
 if(!hb)
  return a->k;

 if(!ha)
  return b->k;

 /* Not even if they're both from the same earlier frame: one of them may be
    what this very addition gave in that frame. */
 if((int16_t)(uint16_t)(b->k - a->k) > 0)
 {
  d = a;
  ret = b->k;
 }
 else
 {
  d = b;
  ret = a->k;
 }

 d->hi = SPIsNum(d) ? SPHiFromLo(d->v, 0) : 0;
 d->lo = 0;

 return ret;
}

/*
 * To be used on the operands of whatever combines two values.  Drops the correction of one of them unless both are from
 * the current frame(or there aren't two), and returns the stamp for the result.
 */
static INLINE uint32_t SPPick(struct SubPixReg* const a, struct SubPixReg* const b)
{
 if(!a->k || !b->k)
  return a->k | b->k;

 if(MDFN_LIKELY(a->k == SubPixNow && b->k == SubPixNow))
  return SubPixNow;

 return SPPickOld(a, b);
}

/* A register's correction as one 32-bit number, for when bits below it are about to be added. */
static INLINE float SPFreshNum(const struct SubPixReg* const a)
{
 return (a->k == SubPixNow) ? SPNum(a) : 0;
}

/*
 * Correction and stamp of the upper half, for when it's taken by itself: if it's the whole part of a number, its fraction
 * comes to be a correction only now.
 */
static INLINE float SPTop(const struct SubPixReg* const a, uint32_t* const k)
{
 *k = a->k;

 if(!a->k)
  return 0;

 if(a->k != SubPixNow && SPIsNum(a))
 {
  *k = SubPixNow;
  return SPHiFromLo(a->v, 0);
 }

 return a->hi;
}

/* Newer of two stamps(either can be 0). */
static INLINE uint32_t SPNewer(const uint32_t a, const uint32_t b)
{
 if(!a || !b)
  return a | b;

 return ((int16_t)(uint16_t)(b - a) > 0) ? b : a;
}

static INLINE struct SubPixEnt* SPEnt(struct SubPixCPU* const c, const uint32_t A)
{
 const unsigned region = A >> 29;

 if(MDFN_LIKELY(region <= 1))
 {
  struct SubPixEnt* const b = SubPixMap[(A >> 20) & 0x7F];

  return b ? &b[(A & 0xFFFFF) >> 1] : NULL;
 }

 if((region & 0x5) == 0x4)
  return &c->cda[(A & 0xFFF) >> 1];

 return NULL;
}

/* What's in memory, without side effects. */
static INLINE uint32_t SPPeek32(SH7095* const cpu, uint32_t A)
{
 A &= ~(uint32_t)3;

 if((A >> 29) >= 2)
  return ((A >> 29) & 0x5) == 0x4 ? SH7095_Cache_ReadDataArray_u32(cpu, A) : 0;

 return SH7095_RBO_BE_T(uint32_t, SH7095_FastMap[A >> SH7095_EXT_MAP_GRAN_BITS], A);
}

static INLINE uint16_t SPPeek16(SH7095* const cpu, uint32_t A)
{
 A &= ~(uint32_t)1;

 if((A >> 29) >= 2)
  return ((A >> 29) & 0x5) == 0x4 ? SH7095_Cache_ReadDataArray_u16(cpu, A) : 0;

 return SH7095_RBO_BE_T(uint16_t, SH7095_FastMap[A >> SH7095_EXT_MAP_GRAN_BITS], A);
}

/* Division unit.  The dividend and divisor are what the CPU is about to hand to it. */
static NO_INLINE void SPDivide(struct SubPixCPU* const c, const int64_t dividend, const double dividend_f)
{
 const int32_t divisor = c->DVSR.v;
 int64_t quotient, remainder;
 double divisor_f, exact_divisor;

 c->DVDNTL.k = 0;
 c->DVDNTH.k = 0;

 if(!divisor || (dividend == INT64_MIN && divisor == -1))
  return;

 quotient = dividend / divisor;
 remainder = dividend % divisor;

 if(quotient < -(int64_t)0x7FFFFFFF || quotient > (int64_t)0x7FFFFFFF)
  return;

 divisor_f = SPFreshNum(&c->DVSR);
 exact_divisor = divisor + divisor_f;

 /* Too much of the divisor is the correction. */
 if(fabs(divisor_f) * 2 > fabs((double)divisor))
  return;

 c->DVDNTL.v = (uint32_t)quotient;
 c->DVDNTL.lo = (float)((remainder + dividend_f - quotient * divisor_f) / exact_divisor);
 c->DVDNTL.hi = SPHiFromLo(c->DVDNTL.v, c->DVDNTL.lo);
 c->DVDNTL.k = SubPixNow;
}

/*
 * A division in software shifts the dividend left through T(ROTCL, if its lower half is in a register of its own) and
 * executes DIV1 as many times as there are to be bits in the quotient, which come out of T, and are shifted into the lower
 * half of the dividend, or into the dividend itself when it's in only one register.  One more ROTCL gets the last bit, and
 * then there may be an adjustment to round the quotient towards zero(ADDC).
 *
 * r: the register after a ROTCL.  Returns true, and sets the correction, if it has a quotient in its lower bits.
 */
static NO_INLINE bool SPSoftDivide(struct SubPixCPU* const c, struct SubPixReg* const r)
{
 const double divisor = (c->div.is_signed ? (double)(int32_t)c->div.divisor.v : (double)c->div.divisor.v) + SPFreshNum(&c->div.divisor);
 double dividend = c->div.is_signed ? (double)(int32_t)c->div.hi.v : (double)c->div.hi.v;
 double range, f;

 if(c->div.steps < 8 || c->div.steps > 32 || !divisor)
  return false;

 if(c->div.pair)
  dividend = (dividend * 4294967296.0 + c->div.lo.v + SPFreshNum(&c->div.lo)) * (1.0 / 4294967296.0);
 else
  dividend += SPFreshNum(&c->div.hi);

 /* The bits above the quotient are what's left of the dividend. */
 range = (double)((uint64_t)1 << c->div.steps);
 f = dividend * range / divisor - (double)(r->v & (uint32_t)(((uint64_t)1 << c->div.steps) - 1));

 f -= floor(f * (1.0 / range) + 0.5) * range;

 if(!(fabs(f) <= 2.0))
  return false;

 r->lo = (float)f;
 r->hi = (c->div.steps == 32) ? SPHiFromLo(r->v, r->lo) : 0;
 r->k = SubPixNow;

 return true;
}

static NO_INLINE void SPOnChipWrite(SH7095* const cpu, struct SubPixCPU* const c, const uint32_t A, const struct SubPixReg* const r)
{
 if((A & 0x1E0) != 0x100)
  return;

 switch(A & 0x1C)
 {
  case 0x00:	/* DVSR */
	c->DVSR = *r;
	break;

  case 0x04:	/* DVDNT; starts 32-bit / 32-bit */
	if(c->DVSR.v != cpu->DVSR)
	{
	 c->DVSR.v = cpu->DVSR;
	 c->DVSR.k = 0;
	}
	SPDivide(c, (int32_t)r->v, SPFreshNum(r));
	break;

  case 0x10:	/* DVDNTH */
	c->DVDNTH = *r;
	break;

  case 0x14:	/* DVDNTL; starts 64-bit / 32-bit */
	{
	 double f = 0;

	 if(c->DVSR.v != cpu->DVSR)
	 {
	  c->DVSR.v = cpu->DVSR;
	  c->DVSR.k = 0;
	 }

	 if(r->k)
	  f = SPFreshNum(r);
	 else if(!r->v && c->DVDNTH.v == cpu->DVDNTH)	/* All of the number is in DVDNTH. */
	  f = SPFreshNum(&c->DVDNTH) * 4294967296.0;

	 SPDivide(c, (int64_t)(((uint64_t)cpu->DVDNTH << 32) | r->v), f);
	}
	break;
 }
}

static void SPNewFrame(void)
{
 SubPixNow = (SubPixNow == 0xFFFF) ? 1 : (SubPixNow + 1);
}

/* A coordinate(as far as can be told: something with a correction) is written to VDP1 VRAM. */
static INLINE void SPVertexWrite(void)
{
 if(!SubPixFrame.any)
 {
  SubPixFrame.any = true;
  SubPixFrame.first = SubPixOps;

  if(SubPixFrame.burst)
   SPNewFrame();
 }
 SubPixFrame.last = SubPixOps;
}

static INLINE void SPStore32(SH7095* const cpu, struct SubPixCPU* const c, const uint32_t A, const struct SubPixReg* const r)
{
 struct SubPixEnt* const e = SPEnt(c, A &~ 0x3);

 if(MDFN_LIKELY(e != NULL))
 {
  e[0].f = r->hi;
  e[0].v = r->v >> 16;
  e[0].k = r->k;
  e[1].f = r->lo;
  e[1].v = r->v;
  e[1].k = r->k;

  if(r->k && e >= SubPixVRAM && (A >> 29) <= 1)
   SPVertexWrite();
 }
 else if((A >> 29) == 0x7)
  SPOnChipWrite(cpu, c, A, r);
}

static INLINE void SPStore16(struct SubPixCPU* const c, const uint32_t A, const struct SubPixReg* const r)
{
 struct SubPixEnt* const e = SPEnt(c, A);

 if(MDFN_LIKELY(e != NULL))
 {
  e->f = r->lo;
  e->v = r->v;
  e->k = r->k;

  if(r->k && e >= SubPixVRAM && (A >> 29) <= 1)
   SPVertexWrite();
 }
}

static INLINE void SPStore8(struct SubPixCPU* const c, const uint32_t A)
{
 struct SubPixEnt* const e = SPEnt(c, A);

 if(MDFN_LIKELY(e != NULL))
  e->k = 0;
}

static INLINE void SPLoad32(SH7095* const cpu, struct SubPixCPU* const c, const uint32_t A, struct SubPixReg* const r)
{
 const struct SubPixEnt* const e = SPEnt(c, A &~ 0x3);

 if(MDFN_LIKELY(e != NULL))
 {
  if(MDFN_LIKELY(!(e[0].k | e[1].k)))
  {
   r->k = 0;
   return;
  }

  r->k = SPNewer(e[0].k, e[1].k);

  if(e[0].k && e[1].k)
  {
   r->v = ((uint32_t)e[0].v << 16) | e[1].v;
   r->hi = e[0].f;
   r->lo = e[1].f;
  }
  else
  {
   r->v = SPPeek32(cpu, A);
   r->hi = (e[0].k && (r->v >> 16) == e[0].v) ? e[0].f : 0;
   r->lo = (e[1].k && (uint16_t)r->v == e[1].v) ? e[1].f : 0;
  }
  return;
 }

 r->k = 0;

 if((A >> 29) == 0x7 && (A & 0x1E0) == 0x100)
 {
  const unsigned w = A & 0x1C;

  if(w == 0x04 || w == 0x14 || w == 0x1C)	/* Quotient */
   *r = c->DVDNTL;
 }
}

static INLINE void SPLoad16(struct SubPixCPU* const c, const uint32_t A, struct SubPixReg* const r)
{
 const struct SubPixEnt* const e = SPEnt(c, A);

 if(MDFN_UNLIKELY(e != NULL && e->k))
 {
  r->v = (int16_t)e->v;
  r->lo = e->f;
  r->k = e->k;

  /* The whole part of a number; see SPTop(). */
  if(r->k != SubPixNow && !(A & 2) && e[1].k == e->k && fabsf(e->f - SPHiFromLo(e[1].v, e[1].f)) < (1.0f / 64))
  {
   r->lo = SPHiFromLo(e[1].v, 0);
   r->k = SubPixNow;
  }

  r->hi = SPHiFromLo(r->v, r->lo);
 }
 else
  r->k = 0;
}

/* Before MAC: adds the correction of a product to that of the sum, or picks one of them, as SPPick() does. */
static INLINE void SPAccumulate(struct SubPixCPU* const c, const uint64_t mac, const uint32_t k, const double f)
{
 if(!c->mac_k || c->mac_v != mac)
 {
  c->mac_f = 0;
  c->mac_k = SubPixNow;
 }

 if(f == 0)
  return;

 if(k == SubPixNow && c->mac_k == SubPixNow)
  c->mac_f += f;
 else if(c->mac_f == 0 || k == SubPixNow)
 {
  c->mac_f = f;
  c->mac_k = k;
 }
}

static NO_INLINE MDFN_HOT void SUBPIX_FollowOp(const unsigned which, const unsigned op)
{
 SH7095* const cpu = &CPU[which];
 const uint32_t instr = (uint16_t)cpu->Pipe_ID;
 struct SubPixCPU* const c = &SubPixC[which];
 const unsigned n = (instr >> 8) & 0xF;
 const unsigned m = (instr >> 4) & 0xF;
 struct SubPixReg* const S = c->R;
 const uint32_t* const R = cpu->R;

 /* Voids what's known about a register if there's something else in it now(or it makes no sense; also if it's not a number). */
 #define SPSYNC(r_) { if(S[(r_)].v != R[(r_)] || !S[(r_)].k || !(fabsf(S[(r_)].lo) <= SUBPIX_MAX_LO) || !(fabsf(S[(r_)].hi) <= SUBPIX_MAX_HI)) { S[(r_)].v = R[(r_)]; S[(r_)].lo = S[(r_)].hi = 0; S[(r_)].k = 0; } }

 /* Corrections of the upper half in arithmetic: what isn't known is taken to be one 32-bit number. */
 #define SPHI(r_) ((r_).k ? (r_).hi : SPHiFromLo((r_).v, 0))

 switch(op)
 {
  case SPO_CLR_N:
	S[n].k = 0;
	break;

  case SPO_CLR_0:
	S[0].k = 0;
	break;

  case SPO_MOV:
	SPSYNC(m)
	S[n] = S[m];
	break;
  /* Stores */
  case SPO_ST8_AT_N: SPStore8(c, R[n]); break;
  case SPO_ST8_PD_N: SPStore8(c, R[n] - 1); break;
  case SPO_ST8_R0_N: SPStore8(c, R[n] + R[0]); break;
  case SPO_ST8_DISP: SPStore8(c, R[m] + (instr & 0xF)); break;
  case SPO_ST8_GBR:  SPStore8(c, cpu->GBR + (instr & 0xFF)); break;

  case SPO_ST16_AT_N: SPSYNC(m) SPStore16(c, R[n], &S[m]); break;
  case SPO_ST16_PD_N: SPSYNC(m) SPStore16(c, R[n] - 2, &S[m]); break;
  case SPO_ST16_R0_N: SPSYNC(m) SPStore16(c, R[n] + R[0], &S[m]); break;
  case SPO_ST16_DISP: SPSYNC(0) SPStore16(c, R[m] + ((instr & 0xF) << 1), &S[0]); break;
  case SPO_ST16_GBR:  SPSYNC(0) SPStore16(c, cpu->GBR + ((instr & 0xFF) << 1), &S[0]); break;

  case SPO_ST32_AT_N: SPSYNC(m) SPStore32(cpu, c, R[n], &S[m]); break;
  case SPO_ST32_PD_N: SPSYNC(m) SPStore32(cpu, c, R[n] - 4, &S[m]); break;
  case SPO_ST32_R0_N: SPSYNC(m) SPStore32(cpu, c, R[n] + R[0], &S[m]); break;
  case SPO_ST32_DISP: SPSYNC(m) SPStore32(cpu, c, R[n] + ((instr & 0xF) << 2), &S[m]); break;
  case SPO_ST32_GBR:  SPSYNC(0) SPStore32(cpu, c, cpu->GBR + ((instr & 0xFF) << 2), &S[0]); break;
  /* Loads */
  case SPO_LD16_AT_M: SPLoad16(c, R[m], &S[n]); break;
  case SPO_LD16_R0_M: SPLoad16(c, R[m] + R[0], &S[n]); break;
  case SPO_LD16_DISP: SPLoad16(c, R[m] + ((instr & 0xF) << 1), &S[0]); break;
  case SPO_LD16_GBR:  SPLoad16(c, cpu->GBR + ((instr & 0xFF) << 1), &S[0]); break;

  case SPO_LD32_AT_M: SPLoad32(cpu, c, R[m], &S[n]); break;
  case SPO_LD32_R0_M: SPLoad32(cpu, c, R[m] + R[0], &S[n]); break;
  case SPO_LD32_DISP: SPLoad32(cpu, c, R[m] + ((instr & 0xF) << 2), &S[n]); break;
  case SPO_LD32_GBR:  SPLoad32(cpu, c, cpu->GBR + ((instr & 0xFF) << 2), &S[0]); break;
  /* Moving halves around */
  case SPO_SWAPW:
	SPSYNC(m)
	{
	 const struct SubPixReg b = S[m];

	 S[n].v = (b.v << 16) | (b.v >> 16);
	 S[n].lo = SPTop(&b, &S[n].k);
	 S[n].hi = b.lo;
	}
	break;

  case SPO_XTRCT:
	SPSYNC(n)
	SPSYNC(m)
	{
	 const struct SubPixReg a = S[n];
	 const struct SubPixReg b = S[m];

	 S[n].v = (a.v >> 16) | (b.v << 16);
	 S[n].lo = SPTop(&a, &S[n].k);
	 S[n].hi = b.lo;
	 S[n].k = SPNewer(S[n].k, b.k);
	}
	break;

  case SPO_SHLL16:
	SPSYNC(n)
	S[n].v <<= 16;
	S[n].hi = S[n].lo;
	S[n].lo = 0;
	break;

  case SPO_SHLR16:
	SPSYNC(n)
	{
	 const struct SubPixReg a = S[n];

	 S[n].v = a.v >> 16;
	 S[n].lo = SPTop(&a, &S[n].k);
	 S[n].hi = 0;
	}
	break;

  case SPO_EXTSW:
	SPSYNC(m)
	S[n].v = (int16_t)S[m].v;
	S[n].lo = S[m].lo;
	S[n].hi = SPHiFromLo(S[n].v, S[n].lo);
	S[n].k = S[m].k;
	break;

  case SPO_EXTUW:
	SPSYNC(m)
	S[n].v = (uint16_t)S[m].v;
	S[n].lo = S[m].lo;
	S[n].hi = 0;	/* Probably about to be packed together with something. */
	S[n].k = S[m].k;
	break;

  case SPO_EXTSB:
	SPSYNC(m)
	S[n].v = (int8_t)S[m].v;
	S[n].lo = S[m].lo;
	S[n].hi = SPHiFromLo(S[n].v, S[n].lo);
	S[n].k = S[m].k;
	break;

  case SPO_EXTUB:
	SPSYNC(m)
	S[n].v = (uint8_t)S[m].v;
	S[n].lo = S[m].lo;
	S[n].hi = 0;
	S[n].k = S[m].k;
	break;
  /* Addition and subtraction */
  case SPO_ADD:
  case SPO_ADDC:
	SPSYNC(n)
	SPSYNC(m)
	{
	 struct SubPixReg a = S[n];
	 struct SubPixReg b = S[m];
	 const uint32_t t = (op == SPO_ADDC) & cpu->SR;
	 const uint32_t k = SPPick(&a, &b);

	 if(!k)
	  break;	/* SPSYNC() will notice. */

	 S[n].v = a.v + b.v + t;
	 S[n].lo = a.lo + b.lo - t;	/* The carry comes from what's below bit 0, which is in the corrections already. */
	 S[n].hi = SPHI(a) + SPHI(b) - (((a.v & 0xFFFF) + (b.v & 0xFFFF) + t) >> 16);
	 S[n].k = k;
	}
	break;

  case SPO_ADDI:
	{
	 const uint32_t imm = (int8_t)instr;

	 if(!S[n].k)
	  break;

	 SPSYNC(n)
	 if(!S[n].k)
	  break;

	 S[n].hi += SPHiFromLo(imm, 0) - (((S[n].v & 0xFFFF) + (imm & 0xFFFF)) >> 16);
	 S[n].v += imm;
	}
	break;

  case SPO_DT:
	S[n].k = 0;
	break;

  case SPO_SUB:
  case SPO_SUBC:
	if(n == m)
	{
	 S[n].k = 0;
	 break;
	}
	SPSYNC(n)
	SPSYNC(m)
	{
	 struct SubPixReg a = S[n];
	 struct SubPixReg b = S[m];
	 const uint32_t t = (op == SPO_SUBC) & cpu->SR;
	 const uint32_t k = SPPick(&a, &b);

	 if(!k)
	  break;

	 S[n].v = a.v - b.v - t;
	 S[n].lo = a.lo - b.lo + t;
	 S[n].hi = SPHI(a) - SPHI(b) + ((a.v & 0xFFFF) < ((b.v & 0xFFFF) + t));
	 S[n].k = k;
	}
	break;

  case SPO_NEG:
  case SPO_NEGC:
	SPSYNC(m)
	{
	 const struct SubPixReg b = S[m];
	 const uint32_t t = (op == SPO_NEGC) & cpu->SR;

	 S[n].v = 0 - b.v - t;
	 S[n].lo = 0 - b.lo + t;
	 S[n].hi = 0 - b.hi + (0 < ((b.v & 0xFFFF) + t));
	 S[n].k = b.k;
	}
	break;

  case SPO_NOT:
	SPSYNC(m)
	S[n].v = ~S[m].v;
	S[n].lo = -S[m].lo;
	S[n].hi = -S[m].hi;
	S[n].k = S[m].k;
	break;
  /* Logic: masks, and putting halves together. */
  case SPO_AND:
  case SPO_ANDI:
	{
	 struct SubPixReg* const d = &S[(op == SPO_ANDI) ? 0 : n];
	 const struct SubPixReg* val;
	 struct SubPixReg a, b;
	 uint32_t mask;

	 if(op == SPO_ANDI)
	 {
	  SPSYNC(0)
	  a = S[0];
	  b.v = (uint8_t)instr;
	  b.lo = b.hi = 0;
	  b.k = 0;
	 }
	 else
	 {
	  SPSYNC(n)
	  SPSYNC(m)
	  a = S[n];
	  b = S[m];
	 }

	 if(!a.k == !b.k)
	 {
	  d->k = 0;
	  break;
	 }

	 val = a.k ? &a : &b;
	 mask = a.k ? b.v : a.v;

	 /* A mask that takes the lowest bits away means to round. */
	 d->lo = (mask & 0x00001) ? val->lo : 0;
	 d->hi = (mask & 0x10000) ? val->hi : 0;
	 d->v = val->v & mask;
	 d->k = a.k | b.k;
	}
	break;

  case SPO_OR:
	SPSYNC(n)
	SPSYNC(m)
	{
	 const struct SubPixReg a = S[n];
	 const struct SubPixReg b = S[m];

	 const bool al = (a.v & 0xFFFF) != 0, bl = (b.v & 0xFFFF) != 0;
	 const bool ah = (a.v >> 16) != 0, bh = (b.v >> 16) != 0;

	 /* Each half comes from whichever has something there; a half that's 0 may still have a correction. */
	 S[n].v = a.v | b.v;
	 S[n].lo = ((al >= bl) ? a.lo : 0) + ((bl >= al) ? b.lo : 0);
	 S[n].hi = ((ah >= bh) ? a.hi : 0) + ((bh >= ah) ? b.hi : 0);
	 S[n].k = SPNewer(a.k, b.k);
	}
	break;

  case SPO_ORI:
	SPSYNC(0)
	S[0].v |= (uint8_t)instr;
	break;

  case SPO_XOR:
	SPSYNC(n)
	SPSYNC(m)
	{
	 const struct SubPixReg a = S[n];
	 const struct SubPixReg b = S[m];

	 S[n].k = 0;

	 /* Conditional negation(absolute value) */
	 if(a.k && n != m && (b.v == 0 || b.v == 0xFFFFFFFF))
	 {
	  S[n].v = a.v ^ b.v;
	  S[n].lo = b.v ? -a.lo : a.lo;
	  S[n].hi = b.v ? -a.hi : a.hi;
	  S[n].k = a.k;
	 }
	 else if(b.k && n != m && (a.v == 0 || a.v == 0xFFFFFFFF))
	 {
	  S[n].v = a.v ^ b.v;
	  S[n].lo = a.v ? -b.lo : b.lo;
	  S[n].hi = a.v ? -b.hi : b.hi;
	  S[n].k = b.k;
	 }
	}
	break;

  case SPO_XORI:
	S[0].k = 0;
	break;
  /* Shifts */
  #define SPSHL(bits_)											\
	SPSYNC(n)											\
	S[n].lo *= (1 << (bits_));									\
	S[n].hi = S[n].hi * (1 << (bits_)) - ((S[n].v & 0xFFFF) >> (16 - (bits_)));			\
	S[n].v <<= (bits_);

  case SPO_SHLL:  SPSHL(1) break;
  case SPO_SHLL2: SPSHL(2) break;
  case SPO_SHLL8: SPSHL(8) break;
  #undef SPSHL

  case SPO_DIV0S:
  case SPO_DIV0U:
	c->div.active = true;
	c->div.is_signed = (op == SPO_DIV0S);
	c->div.pair = false;
	c->div.steps = 0;
	break;

  case SPO_DIV1:
	if(c->div.active)
	{
	 if(!c->div.steps)
	 {
	  SPSYNC(n)
	  SPSYNC(m)
	  c->div.hi = S[n];
	  c->div.divisor = S[m];

	  if(!c->div.pair)
	   c->div.q = n;
	 }
	 c->div.steps++;
	 c->div.pc = cpu->PC;
	}
	S[n].k = 0;
	break;

  case SPO_ROTCL:	/* The lower part of a shift of more than 32 bits comes in from the right. */
	SPSYNC(n)

	if(c->div.active)
	{
	 if(!c->div.steps)
	 {
	  c->div.pair = true;
	  c->div.q = n;
	  c->div.lo = S[n];
	 }
	 else if(n == c->div.q && (cpu->PC - c->div.pc) <= 8)
	 {
	  S[n].v = (S[n].v << 1) | (cpu->SR & 1);
	  S[n].k = 0;
	  SPSoftDivide(c, &S[n]);
	  break;
	 }
	 else
	  c->div.active = false;
	}

	{
	 const uint32_t t = cpu->SR & 1;

	 S[n].lo = S[n].lo * 2 - t;
	 S[n].v = (S[n].v << 1) | t;
	 S[n].hi = SPHiFromLo(S[n].v, S[n].lo);
	}
	break;

  /* Bits that are shifted out are a correction that comes to be now. */
  #define SPSHR(bits_)											\
	SPSYNC(n)											\
	{												\
	 const uint32_t out = S[n].v & ((1 << (bits_)) - 1);						\
													\
	 if(out && S[n].k)										\
	 {												\
	  S[n].lo = SPFreshNum(&S[n]);									\
	  S[n].k = SubPixNow;										\
	 }												\
	 else												\
	  S[n].lo = SPNum(&S[n]);									\
													\
	 S[n].lo = (out + S[n].lo) * (1.0f / (1 << (bits_)));						\
	 S[n].v >>= (bits_);										\
	 S[n].hi = SPHiFromLo(S[n].v, S[n].lo);								\
	}

  case SPO_SHLR:  SPSHR(1) break;
  case SPO_SHLR2: SPSHR(2) break;
  case SPO_SHLR8: SPSHR(8) break;

  case SPO_ROTCR:
	{
	 const uint32_t t = cpu->SR << 31;

	 SPSHR(1)
	 S[n].v |= t;
	 S[n].hi = SPHiFromLo(S[n].v, S[n].lo);
	}
	break;

  case SPO_SHAR:	/* Only makes sense for numbers. */
	{
	 const uint32_t t = R[n] & 0x80000000;

	 SPSYNC(n)
	 if(!S[n].k)
	  S[n].k = SubPixNow;

	 SPSHR(1)
	 S[n].v |= t;
	 S[n].hi = SPHiFromLo(S[n].v, S[n].lo);
	}
	break;
  #undef SPSHR
  /* Multiplication */
  case SPO_DMULS:
  case SPO_DMULU:
	SPSYNC(n)
	SPSYNC(m)
	{
	 struct SubPixReg ra = S[n], rb = S[m];
	 double fa, fb;

	 c->mac_k = SPPick(&ra, &rb);

	 fa = SPNum(&ra);
	 fb = SPNum(&rb);

	 if(op == SPO_DMULS)
	 {
	  const int32_t a = R[n];
	  const int32_t b = R[m];

	  c->mac_v = (int64_t)a * b;
	  c->mac_f = a * fb + b * fa + fa * fb;
	 }
	 else
	 {
	  const uint32_t a = R[n];
	  const uint32_t b = R[m];

	  c->mac_v = (uint64_t)a * b;
	  c->mac_f = a * fb + b * fa + fa * fb;
	 }

	 if(!c->mac_k)
	  c->mac_k = SubPixNow;
	}
	break;

  case SPO_MULL:
	SPSYNC(n)
	SPSYNC(m)
	{
	 struct SubPixReg ra = S[n], rb = S[m];
	 double fa, fb;

	 c->mac_k = SPPick(&ra, &rb);
	 if(!c->mac_k)
	  c->mac_k = SubPixNow;

	 fa = SPNum(&ra);
	 fb = SPNum(&rb);

	 c->mac_v = ((uint64_t)cpu->MACH << 32) | (uint32_t)(R[n] * R[m]);
	 c->mac_f = (int32_t)R[n] * fb + (int32_t)R[m] * fa + fa * fb;
	}
	break;

  case SPO_MULSW:
  case SPO_MULUW:
	SPSYNC(n)
	SPSYNC(m)
	{
	 const int32_t a = (op == SPO_MULSW) ? (int16_t)R[n] : (uint16_t)R[n];
	 const int32_t b = (op == SPO_MULSW) ? (int16_t)R[m] : (uint16_t)R[m];
	 struct SubPixReg ra = S[n], rb = S[m];
	 double fa, fb;

	 /* Only the lower halves matter. */
	 ra.hi = SPHiFromLo(ra.v, ra.lo);
	 rb.hi = SPHiFromLo(rb.v, rb.lo);

	 c->mac_k = SPPick(&ra, &rb);
	 if(!c->mac_k)
	  c->mac_k = SubPixNow;

	 fa = ra.lo;
	 fb = rb.lo;

	 c->mac_v = ((uint64_t)cpu->MACH << 32) | ((uint32_t)a * (uint32_t)b);
	 c->mac_f = a * fb + b * fa + fa * fb;
	}
	break;

  case SPO_MACL:
	{
	 const uint32_t Am = R[m];
	 const uint32_t An = R[n] + ((n == m) ? 4 : 0);
	 struct SubPixReg a, b;
	 const uint64_t mac = ((uint64_t)cpu->MACH << 32) | cpu->MACL;
	 uint32_t k;
	 double fa, fb;

	 SPLoad32(cpu, c, Am, &a);
	 SPLoad32(cpu, c, An, &b);

	 if(!a.k)
	 {
	  a.v = SPPeek32(cpu, Am);
	  a.lo = a.hi = 0;
	 }

	 if(!b.k)
	 {
	  b.v = SPPeek32(cpu, An);
	  b.lo = b.hi = 0;
	 }

	 k = SPPick(&a, &b);
	 fa = SPNum(&a);
	 fb = SPNum(&b);

	 SPAccumulate(c, mac, k, (int32_t)a.v * fb + (int32_t)b.v * fa + fa * fb);
	 c->mac_v = mac + (int64_t)(int32_t)a.v * (int32_t)b.v;
	}
	break;

  case SPO_MACW:
	{
	 const uint32_t Am = R[m];
	 const uint32_t An = R[n] + ((n == m) ? 2 : 0);
	 struct SubPixReg a, b;
	 const uint64_t mac = ((uint64_t)cpu->MACH << 32) | cpu->MACL;
	 uint32_t k;
	 double fa, fb;
	 int32_t prod;

	 SPLoad16(c, Am, &a);
	 SPLoad16(c, An, &b);

	 if(!a.k)
	 {
	  a.v = (int16_t)SPPeek16(cpu, Am);
	  a.lo = a.hi = 0;
	 }

	 if(!b.k)
	 {
	  b.v = (int16_t)SPPeek16(cpu, An);
	  b.lo = b.hi = 0;
	 }

	 k = SPPick(&a, &b);
	 fa = a.lo;
	 fb = b.lo;
	 prod = (int32_t)a.v * (int32_t)b.v;

	 SPAccumulate(c, mac, k, (int32_t)a.v * fb + (int32_t)b.v * fa + fa * fb);

	 if(cpu->SR & 0x2)	/* 32-bit accumulation(saturation will make the values differ) */
	  c->mac_v = (mac &~ (uint64_t)0xFFFFFFFF) | (uint32_t)((uint32_t)mac + prod);
	 else
	  c->mac_v = mac + (int64_t)prod;
	}
	break;

  case SPO_CLRMAC:
	c->mac_v = 0;
	c->mac_f = 0;
	c->mac_k = SubPixNow;
	break;

  case SPO_STS_MACH:
  case SPO_STSL_MACH:
	{
	 struct SubPixReg d;

	 d.v = cpu->MACH;
	 d.lo = d.hi = 0;
	 d.k = (c->mac_v == (((uint64_t)cpu->MACH << 32) | cpu->MACL)) ? c->mac_k : 0;

	 if(d.k)
	 {
	  double f = c->mac_f;

	  if(cpu->MACL)	/* See SPSHR(). */
	  {
	   if(d.k != SubPixNow)
	    f = 0;
	   d.k = SubPixNow;
	  }

	  d.lo = (cpu->MACL + f) * (1.0 / 4294967296.0);
	  d.hi = SPHiFromLo(d.v, d.lo);
	 }

	 if(op == SPO_STS_MACH)
	  S[n] = d;
	 else
	  SPStore32(cpu, c, R[n] - 4, &d);
	}
	break;

  case SPO_STS_MACL:
  case SPO_STSL_MACL:
	{
	 struct SubPixReg d;

	 d.v = cpu->MACL;
	 d.lo = d.hi = 0;
	 d.k = ((uint32_t)c->mac_v == cpu->MACL) ? c->mac_k : 0;

	 if(d.k)
	 {
	  d.lo = c->mac_f;
	  d.hi = SPHiFromLo(d.v, d.lo);
	 }

	 if(op == SPO_STS_MACL)
	  S[n] = d;
	 else
	  SPStore32(cpu, c, R[n] - 4, &d);
	}
	break;

  case SPO_LDS_MACH:
  case SPO_LDSL_MACH:
	{
	 struct SubPixReg s;

	 if(op == SPO_LDS_MACH)
	 {
	  SPSYNC(n)
	  s = S[n];
	 }
	 else
	 {
	  SPLoad32(cpu, c, R[n], &s);

	  if(!s.k)
	   s.v = SPPeek32(cpu, R[n]);
	 }

	 /* Restoring MACH and MACL in either order gives back what they had. */
	 if(!c->mac_k || (uint32_t)c->mac_v != cpu->MACL)
	  c->mac_f = 0;

	 c->mac_v = ((uint64_t)s.v << 32) | cpu->MACL;
	 if(!c->mac_k)
	  c->mac_k = SubPixNow;
	}
	break;

  case SPO_LDS_MACL:
  case SPO_LDSL_MACL:
	{
	 struct SubPixReg s;

	 if(op == SPO_LDS_MACL)
	 {
	  SPSYNC(n)
	  s = S[n];
	 }
	 else
	 {
	  SPLoad32(cpu, c, R[n], &s);

	  if(!s.k)
	   s.v = SPPeek32(cpu, R[n]);
	 }

	 c->mac_v = ((uint64_t)cpu->MACH << 32) | s.v;
	 c->mac_f = s.k ? SPNum(&s) : 0;
	 c->mac_k = s.k ? s.k : SubPixNow;
	}
	break;
 }
 #undef SPSYNC
 #undef SPHI
}

/* Called before the CPU executes the instruction in Pipe_ID. */
static INLINE void SUBPIX_Follow(const unsigned which)
{
 const uint32_t pipe = CPU[which].Pipe_ID;
 const unsigned op = SubPixOpTab[(uint16_t)pipe];

 SubPixOps++;

 if(op != SPO_NONE && MDFN_LIKELY(pipe < 0xFE000000))	/* Not for exceptions and other pseudo-instructions. */
  SUBPIX_FollowOp(which, op);
}

void SUBPIX_FollowSlave(void)
{
 SUBPIX_Follow(1);
}

NO_INLINE void SUBPIX_DMACopy(const uint32_t src, const uint32_t dst, const unsigned size)
{
 struct SubPixEnt* const db = SubPixMap[(dst >> 20) & 0x7F];
 const struct SubPixEnt* const sb = SubPixMap[(src >> 20) & 0x7F];
 const struct SubPixEnt* s;
 struct SubPixEnt* d;

 if(!db)
  return;

 d = &db[(dst & 0xFFFFF) >> 1];

 if(size == 1 || !sb || ((src | dst) & 1))
 {
  d[0].k = 0;
  if(size == 4)
   d[1].k = 0;
  return;
 }

 s = &sb[(src & 0xFFFFF) >> 1];
 d[0] = s[0];
 if(size == 4)
  d[1] = s[1];

 if(db == SubPixVRAM && (d[0].k || (size == 4 && d[1].k)))
  SPVertexWrite();
}

void SUBPIX_GetVRAM(const uint32_t addr, const uint16_t* words, const unsigned count, int16_t* out)
{
 unsigned i;

 for(i = 0; i < count; i++)
 {
  const struct SubPixEnt* const a = &SubPixVRAM[(addr + i) & 0x3FFFF];

  if(a->k && a->v == words[i] && fabsf(a->f) < SUBPIX_MAX)
   out[i] = (int16_t)floorf(a->f * SUBPIX_ONE);
  else
   out[i] = SUBPIX_UNKNOWN;
 }
}

void SUBPIX_DrawStart(void)
{
 /* Many games let the VDP1 draw the same thing again until they're done with
    the next frame. */
 if(!SubPixFrame.any)
  return;

 if(!SubPixFrame.burst)
  SPNewFrame();

 SubPixFrame.burst = (SubPixFrame.last - SubPixFrame.first) < (SubPixOps - SubPixFrame.start) / 4;
 SubPixFrame.any = false;
 SubPixFrame.start = SubPixOps;
}

/* Forget everything about the CPUs' registers (memory takes care of
   itself). */
static void SUBPIX_Reset(void)
{
 unsigned i, r;

 for(i = 0; i < 2; i++)
 {
  struct SubPixCPU* const c = &SubPixC[i];

  for(r = 0; r < 16; r++)
   c->R[r].k = 0;

  c->mac_k = 0;
  c->div.active = false;
  c->DVSR.k = c->DVDNTH.k = c->DVDNTL.k = 0;
 }
}

static MDFN_COLD void SUBPIX_Kill(void)
{
 SUBPIX_Active = false;

 free(SubPixMem);
 SubPixMem = NULL;
 SubPixVRAM = NULL;

 free(SubPixOpTab);
 SubPixOpTab = NULL;

 memset(SubPixMap, 0, sizeof(SubPixMap));
}

/* If there isn't enough memory, a warning is logged and SUBPIX_Active stays
   false: vertices are then drawn where the commands have them. */
static MDFN_COLD void SUBPIX_Init(const bool enable)
{
 unsigned i;

 SUBPIX_Kill();

 if(!enable)
  return;

 SubPixMem = (struct SubPixEnt*)calloc(3 * SubPixBankEnts, sizeof(struct SubPixEnt));
 SubPixOpTab = (uint8_t*)malloc(65536);

 if(!SubPixMem || !SubPixOpTab)
 {
  log_cb(RETRO_LOG_WARN, "Not enough memory for sub-pixel polygon corners; drawing without them.\n");
  SUBPIX_Kill();
  return;
 }

 for(i = 0; i < 65536; i++)
  SubPixOpTab[i] = SUBPIX_Decode(i);

 SubPixMap[0x02] = SubPixMem;	/* Low work RAM */

 for(i = 0x60; i < 0x80; i++)	/* High work RAM */
  SubPixMap[i] = SubPixMem + SubPixBankEnts;

 SubPixVRAM = SubPixMem + 2 * SubPixBankEnts;
 SubPixMap[0x5C] = SubPixVRAM;	/* VDP1 VRAM, and framebuffer (not used) */

 SubPixNow = 1;
 SubPixOps = 0;
 memset(&SubPixFrame, 0, sizeof(SubPixFrame));
 memset(SubPixC, 0, sizeof(SubPixC));
 SUBPIX_Active = true;
}
