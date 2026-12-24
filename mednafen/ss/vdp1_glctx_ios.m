/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* vdp1_glctx_ios.m - offscreen OpenGL ES context for the VDP1 GPU renderer, iOS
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
 * The context is current on the render thread only, and shares nothing with
 * the frontend's, whichever API that uses.  Manual reference counting, as
 * the context is held in a C structure.  OpenGLES is linked weakly: without
 * it, creating a context fails and the software renderer is used.
 */
#define GLES_SILENCE_DEPRECATION

#include <stdlib.h>
#include <dlfcn.h>
#include <mach-o/loader.h>

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <OpenGLES/EAGL.h>

#include <compat/strl.h>

#include "vdp1_glctx.h"

struct vdp1_glctx
{
   EAGLContext* eagl;
   void* gl_lib;
};

static void glctx_err(char* err, size_t err_size, const char* msg)
{
   if (err && err_size)
      strlcpy(err, msg, err_size);
}

vdp1_glctx* vdp1_glctx_create(unsigned major, unsigned minor, char* err, size_t err_size)
{
   vdp1_glctx* ctx;

   (void)major;
   (void)minor;

   if (!(ctx = (vdp1_glctx*)calloc(1, sizeof(*ctx))))
   {
      glctx_err(err, err_size, "out of memory");
      return NULL;
   }

   if (!(ctx->gl_lib = dlopen("/System/Library/Frameworks/OpenGLES.framework/OpenGLES", RTLD_NOW | RTLD_LOCAL)))
   {
      glctx_err(err, err_size, "could not load OpenGLES.framework");
      vdp1_glctx_destroy(ctx);
      return NULL;
   }

   @autoreleasepool
   {
      ctx->eagl = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES3];

      if (!ctx->eagl || ![EAGLContext setCurrentContext:ctx->eagl])
      {
         glctx_err(err, err_size, "could not create an OpenGL ES 3.0 context");
         vdp1_glctx_destroy(ctx);
         return NULL;
      }
   }

   return ctx;
}

int vdp1_glctx_is_gles(const vdp1_glctx* ctx)
{
   (void)ctx;
   return 1;
}

vdp1_glproc vdp1_glctx_get_proc(vdp1_glctx* ctx, const char* name)
{
   vdp1_glproc p;

   /* POSIX: what dlsym returns converts to a function pointer. */
   *(void**)&p = dlsym(ctx->gl_lib, name);

   return p;
}

void vdp1_glctx_destroy(vdp1_glctx* ctx)
{
   if (!ctx)
      return;

   @autoreleasepool
   {
      if (ctx->eagl)
      {
         void (*finish)(void);

         *(void**)&finish = dlsym(ctx->gl_lib, "glFinish");
         if (finish && [EAGLContext currentContext] == ctx->eagl)
            finish();
         [EAGLContext setCurrentContext:nil];
         [ctx->eagl release];
      }
   }
   if (ctx->gl_lib)
      dlclose(ctx->gl_lib);
   free(ctx);
}

/* Makes sure that this code is there until the process ends.  Linked into
   the app itself, it is anyway.  Otherwise the library it is in must not be
   unloaded anymore.  Without RTLD_LOCAL, that would also make its retro_*()
   visible to the whole app, and RetroArch refuses to load another core if
   they are. */
static int stay_loaded(void)
{
   Dl_info self;

   if (!dladdr((const void*)stay_loaded, &self))
      return 0;
   if (((const struct mach_header*)self.dli_fbase)->filetype == MH_EXECUTE)
      return 1;
   return dlopen(self.dli_fname, RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD | RTLD_NODELETE) != NULL;
}

int vdp1_glctx_watch_background(void (*cb)(int in_background))
{
   /* The observers are for good. */
   if (!stay_loaded())
      return 0;

   @autoreleasepool
   {
      NSNotificationCenter* const nc = [NSNotificationCenter defaultCenter];
      /* Notifications come on the main thread as well, so whichever of them
         and this is last has it right.  An inactive app (starting, coming
         back, behind an alert or the Control Centre) counts as being in the
         foreground: it may use the GPU, and is told before it no longer
         may. */
      void (^now)(void) = ^{
         cb([[UIApplication sharedApplication] applicationState] == UIApplicationStateBackground);
      };

      /* No queue: called on the posting thread (the main one), before the
         post returns. */
      [nc addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:nil
            usingBlock:^(NSNotification* n) { (void)n; cb(1); }];
      [nc addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:nil
            usingBlock:^(NSNotification* n) { (void)n; cb(0); }];

      if ([NSThread isMainThread])
         now();
      else
         dispatch_async(dispatch_get_main_queue(), now);
   }
   return 1;
}
