/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* vdp1_glctx.h - offscreen OpenGL context for the VDP1 GPU renderer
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

#ifndef __MDFN_SS_VDP1_GLCTX_H
#define __MDFN_SS_VDP1_GLCTX_H

#include <stddef.h>

/*
 * An OpenGL core profile context of the core's own, with nothing to draw
 * on screen.  The VDP1 GPU renderer draws into textures and reads the
 * result back; the frontend presents the core's software frame as with
 * any other core, so this context has nothing to do with the frontend's.
 *
 * Windows: WGL on a hidden window.  Linux and other EGL systems: EGL on
 * the surfaceless platform, else the device platform, else the default
 * display.  The libraries are loaded when a context is first wanted, so
 * the core neither links against them nor needs them to load.
 *
 * Everything for one context happens on one thread: create, use, destroy.
 */
typedef struct vdp1_glctx vdp1_glctx;

/* Any function; cast to the right type before calling. */
typedef void (*vdp1_glproc)(void);

/* Creates a context of at least major.minor and makes it current on the
   calling thread.  On failure returns NULL with a reason in err. */
vdp1_glctx* vdp1_glctx_create(unsigned major, unsigned minor, char* err, size_t err_size);

/* Address of an OpenGL function, core or extension, or NULL.  The
   context must be current on the calling thread. */
vdp1_glproc vdp1_glctx_get_proc(vdp1_glctx* ctx, const char* name);

/* Releases the context from the calling thread and destroys it. */
void vdp1_glctx_destroy(vdp1_glctx* ctx);

#endif
