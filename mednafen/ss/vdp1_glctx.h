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
 * An OpenGL context of the core's own (core profile, or OpenGL ES 3.0
 * where that is what there is), with nothing to draw on screen.  The VDP1
 * GPU renderer draws into textures and reads the result back; the frontend
 * presents the core's software frame as with any other core, so this
 * context has nothing to do with the frontend's.
 *
 * Windows: WGL on a hidden window.  Linux and other EGL systems: EGL on
 * the surfaceless platform, else the device platform, else the default
 * display.  The libraries are loaded when a context is first wanted, so
 * the core neither links against them nor needs them to load.  If the
 * environment variable MDFN_SS_VDP1_HWR_GLES is set to a non-zero number,
 * the context is OpenGL ES 3.0, to test what iOS gets.
 *
 * iOS: an EAGLContext, OpenGL ES 3.0 (vdp1_glctx_ios.m).
 *
 * Everything for one context happens on one thread: create, use, destroy.
 */
typedef struct vdp1_glctx vdp1_glctx;

/* Any function; cast to the right type before calling. */
typedef void (*vdp1_glproc)(void);

/* Creates a context of at least major.minor, or of OpenGL ES 3.0, and makes
   it current on the calling thread.  On failure returns NULL with a reason
   in err. */
vdp1_glctx* vdp1_glctx_create(unsigned major, unsigned minor, char* err, size_t err_size);

/* Whether the context is OpenGL ES. */
int vdp1_glctx_is_gles(const vdp1_glctx* ctx);

/* Address of an OpenGL function, core or extension, or NULL.  The
   context must be current on the calling thread. */
vdp1_glproc vdp1_glctx_get_proc(vdp1_glctx* ctx, const char* name);

/* Releases the context from the calling thread and destroys it.  On iOS, the
   GPU has finished with everything sent to it by the time this returns. */
void vdp1_glctx_destroy(vdp1_glctx* ctx);

/* iOS kills an app that uses the GPU in the background.  Has cb called on
   the main thread with whether the app is in the background: with how it is
   now, before this returns if this is the main thread, soon afterwards
   otherwise; with 1 when it enters the background, which isn't complete
   before cb returns; and with 0 whenever it has become active.  This is for
   good: cb, and what it uses, must stay valid until the process ends.
   On other systems cb is called with 0 right here, and never again.
   Returns 0, with cb neither called nor kept, if it can't be promised that
   this library stays loaded for as long as that; else 1, and it is not to be
   called again. */
int vdp1_glctx_watch_background(void (*cb)(int in_background));

#endif
