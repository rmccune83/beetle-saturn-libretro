/*******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                       */
/*******************************************************************************/

#ifndef __MDFN_SS_VDP2_DEINTERLACE_H
#define __MDFN_SS_VDP2_DEINTERLACE_H

enum
{
 VDP2_DEINT_NORMAL = 0,
 VDP2_DEINT_OFF,
 VDP2_DEINT_PROGRESSIVE,
 /* As NORMAL, but the frontend shows each line of a field at twice its
  * height (bob, bob offset).  Matters only to the enlarged output of the
  * VDP1 GPU renderer: there each VDP1 framebuffer line's rows are spread
  * over the two lines of a double-density pair, or, for this mode, all
  * kept in the field's own line. */
 VDP2_DEINT_BOB
};

#endif
