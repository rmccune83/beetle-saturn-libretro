/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* vdp1_glctx.c - offscreen OpenGL context for the VDP1 GPU renderer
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

#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <compat/strl.h>

#include "vdp1_glctx.h"

#if !defined(__APPLE__) || !TARGET_OS_IOS	/* iOS: vdp1_glctx_ios.m */

static void glctx_err(char* err, size_t err_size, const char* msg)
{
   if (err && err_size)
      strlcpy(err, msg, err_size);
}

#if defined(_WIN32)
/*
 * WGL.  A core profile context needs wglCreateContextAttribsARB, which is
 * only reachable through a context; so a legacy context is made first on
 * a hidden window, used to look the function up, and thrown away.
 * opengl32.dll and gdi32.dll are loaded here rather than linked.
 */
#include <windows.h>

typedef HGLRC (WINAPI *pfn_wglCreateContext)(HDC);
typedef BOOL  (WINAPI *pfn_wglMakeCurrent)(HDC, HGLRC);
typedef BOOL  (WINAPI *pfn_wglDeleteContext)(HGLRC);
typedef PROC  (WINAPI *pfn_wglGetProcAddress)(LPCSTR);
typedef HGLRC (WINAPI *pfn_wglCreateContextAttribsARB)(HDC, HGLRC, const int*);
typedef int   (WINAPI *pfn_ChoosePixelFormat)(HDC, const PIXELFORMATDESCRIPTOR*);
typedef BOOL  (WINAPI *pfn_SetPixelFormat)(HDC, int, const PIXELFORMATDESCRIPTOR*);

/* Through void (*)(void), which converts to and from any function type. */
#define GLCTX_FN(type, fn) ((type)(void (*)(void))(fn))

#define HWGL_CONTEXT_MAJOR_VERSION_ARB    0x2091
#define HWGL_CONTEXT_MINOR_VERSION_ARB    0x2092
#define HWGL_CONTEXT_PROFILE_MASK_ARB     0x9126
#define HWGL_CONTEXT_CORE_PROFILE_BIT_ARB 0x0001

static const char glctx_class_name[] = "beetle_saturn_vdp1_glctx";

struct vdp1_glctx
{
   HMODULE gl_lib;
   HMODULE gdi_lib;
   HINSTANCE inst;
   int registered;
   HWND wnd;
   HDC dc;
   HGLRC rc;
   pfn_wglMakeCurrent MakeCurrent;
   pfn_wglDeleteContext DeleteContext;
   pfn_wglGetProcAddress GetProcAddressWGL;
};

static void glctx_release(vdp1_glctx* ctx)
{
   if (ctx->rc)
   {
      ctx->MakeCurrent(NULL, NULL);
      ctx->DeleteContext(ctx->rc);
   }
   if (ctx->dc)
      ReleaseDC(ctx->wnd, ctx->dc);
   if (ctx->wnd)
      DestroyWindow(ctx->wnd);
   if (ctx->registered)
      UnregisterClassA(glctx_class_name, ctx->inst);
   if (ctx->gdi_lib)
      FreeLibrary(ctx->gdi_lib);
   if (ctx->gl_lib)
      FreeLibrary(ctx->gl_lib);
   free(ctx);
}

vdp1_glctx* vdp1_glctx_create(unsigned major, unsigned minor, char* err, size_t err_size)
{
   vdp1_glctx* ctx;
   WNDCLASSA wc;
   PIXELFORMATDESCRIPTOR pfd;
   pfn_wglCreateContext CreateContext;
   pfn_wglCreateContextAttribsARB CreateContextAttribs;
   pfn_ChoosePixelFormat ChoosePF;
   pfn_SetPixelFormat SetPF;
   HGLRC legacy;
   int pf;
   int attribs[7];

   if (!(ctx = (vdp1_glctx*)calloc(1, sizeof(*ctx))))
   {
      glctx_err(err, err_size, "out of memory");
      return NULL;
   }

   ctx->gl_lib  = LoadLibraryA("opengl32.dll");
   ctx->gdi_lib = LoadLibraryA("gdi32.dll");
   if (!ctx->gl_lib || !ctx->gdi_lib)
   {
      glctx_err(err, err_size, "could not load opengl32.dll");
      glctx_release(ctx);
      return NULL;
   }

   CreateContext          = GLCTX_FN(pfn_wglCreateContext, GetProcAddress(ctx->gl_lib, "wglCreateContext"));
   ctx->MakeCurrent       = GLCTX_FN(pfn_wglMakeCurrent, GetProcAddress(ctx->gl_lib, "wglMakeCurrent"));
   ctx->DeleteContext     = GLCTX_FN(pfn_wglDeleteContext, GetProcAddress(ctx->gl_lib, "wglDeleteContext"));
   ctx->GetProcAddressWGL = GLCTX_FN(pfn_wglGetProcAddress, GetProcAddress(ctx->gl_lib, "wglGetProcAddress"));
   ChoosePF               = GLCTX_FN(pfn_ChoosePixelFormat, GetProcAddress(ctx->gdi_lib, "ChoosePixelFormat"));
   SetPF                  = GLCTX_FN(pfn_SetPixelFormat, GetProcAddress(ctx->gdi_lib, "SetPixelFormat"));
   if (!CreateContext || !ctx->MakeCurrent || !ctx->DeleteContext || !ctx->GetProcAddressWGL || !ChoosePF || !SetPF)
   {
      glctx_err(err, err_size, "opengl32.dll lacks WGL functions");
      glctx_release(ctx);
      return NULL;
   }

   ctx->inst = GetModuleHandleA(NULL);
   memset(&wc, 0, sizeof(wc));
   wc.style         = CS_OWNDC;
   wc.lpfnWndProc   = DefWindowProcA;
   wc.hInstance     = ctx->inst;
   wc.lpszClassName = glctx_class_name;
   if (RegisterClassA(&wc))
      ctx->registered = 1;
   else if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
   {
      glctx_err(err, err_size, "could not register a window class");
      glctx_release(ctx);
      return NULL;
   }

   /* Never shown. */
   ctx->wnd = CreateWindowExA(0, glctx_class_name, "", WS_POPUP, 0, 0, 16, 16, NULL, NULL, ctx->inst, NULL);
   if (!ctx->wnd || !(ctx->dc = GetDC(ctx->wnd)))
   {
      glctx_err(err, err_size, "could not create a hidden window");
      glctx_release(ctx);
      return NULL;
   }

   memset(&pfd, 0, sizeof(pfd));
   pfd.nSize      = sizeof(pfd);
   pfd.nVersion   = 1;
   pfd.dwFlags    = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
   pfd.iPixelType = PFD_TYPE_RGBA;
   pfd.cColorBits = 32;
   pfd.iLayerType = PFD_MAIN_PLANE;
   if (!(pf = ChoosePF(ctx->dc, &pfd)) || !SetPF(ctx->dc, pf, &pfd))
   {
      glctx_err(err, err_size, "no OpenGL pixel format");
      glctx_release(ctx);
      return NULL;
   }

   if (!(legacy = CreateContext(ctx->dc)) || !ctx->MakeCurrent(ctx->dc, legacy))
   {
      if (legacy)
         ctx->DeleteContext(legacy);
      glctx_err(err, err_size, "could not create an OpenGL context");
      glctx_release(ctx);
      return NULL;
   }

   CreateContextAttribs = GLCTX_FN(pfn_wglCreateContextAttribsARB, ctx->GetProcAddressWGL("wglCreateContextAttribsARB"));
   attribs[0] = HWGL_CONTEXT_MAJOR_VERSION_ARB;
   attribs[1] = (int)major;
   attribs[2] = HWGL_CONTEXT_MINOR_VERSION_ARB;
   attribs[3] = (int)minor;
   attribs[4] = HWGL_CONTEXT_PROFILE_MASK_ARB;
   attribs[5] = HWGL_CONTEXT_CORE_PROFILE_BIT_ARB;
   attribs[6] = 0;
   if (CreateContextAttribs)
      ctx->rc = CreateContextAttribs(ctx->dc, NULL, attribs);

   ctx->MakeCurrent(NULL, NULL);
   ctx->DeleteContext(legacy);

   if (!ctx->rc)
   {
      glctx_err(err, err_size, "the OpenGL driver does not offer a 3.3 core profile context");
      glctx_release(ctx);
      return NULL;
   }

   if (!ctx->MakeCurrent(ctx->dc, ctx->rc))
   {
      glctx_err(err, err_size, "could not make the OpenGL context current");
      glctx_release(ctx);
      return NULL;
   }

   return ctx;
}

int vdp1_glctx_is_gles(const vdp1_glctx* ctx)
{
   (void)ctx;
   return 0;
}

vdp1_glproc vdp1_glctx_get_proc(vdp1_glctx* ctx, const char* name)
{
   PROC p = ctx->GetProcAddressWGL(name);
   const INT_PTR v = (INT_PTR)p;

   /* Some drivers return small integers instead of NULL; OpenGL 1.1
      functions only come from opengl32.dll itself. */
   if (v == 0 || v == 1 || v == 2 || v == 3 || v == -1)
      p = GetProcAddress(ctx->gl_lib, name);

   return GLCTX_FN(vdp1_glproc, p);
}

void vdp1_glctx_destroy(vdp1_glctx* ctx)
{
   if (ctx)
      glctx_release(ctx);
}

#elif (defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)) && !defined(ANDROID) && !defined(__ANDROID__)
/*
 * EGL.  No window system is needed: the surfaceless platform (Mesa) or the
 * device platform (NVIDIA) gives a display straight from the GPU, which
 * works under X11, Wayland or KMS alike.  The default display is the last
 * resort.  libEGL is loaded here rather than linked.
 */
#include <dlfcn.h>

typedef void*        HEGLDisplay;
typedef void*        HEGLConfig;
typedef void*        HEGLContext;
typedef void*        HEGLSurface;
typedef void*        HEGLDevice;
typedef int          HEGLint;
typedef unsigned int HEGLBoolean;
typedef unsigned int HEGLenum;

#define HEGL_NONE                           0x3038
#define HEGL_SURFACE_TYPE                   0x3033
#define HEGL_PBUFFER_BIT                    0x0001
#define HEGL_RENDERABLE_TYPE                0x3040
#define HEGL_OPENGL_BIT                     0x0008
#define HEGL_OPENGL_ES3_BIT                 0x0040
#define HEGL_OPENGL_ES_API                  0x30A0
#define HEGL_OPENGL_API                     0x30A2
#define HEGL_EXTENSIONS                     0x3055
#define HEGL_WIDTH                          0x3057
#define HEGL_HEIGHT                         0x3056
#define HEGL_CONTEXT_MAJOR_VERSION          0x3098
#define HEGL_CONTEXT_MINOR_VERSION          0x30FB
#define HEGL_CONTEXT_OPENGL_PROFILE_MASK    0x30FD
#define HEGL_CONTEXT_OPENGL_CORE_PROFILE_BIT 0x0001
#define HEGL_PLATFORM_DEVICE_EXT            0x313F
#define HEGL_PLATFORM_SURFACELESS_MESA      0x31DD

typedef vdp1_glproc  (*pfn_eglGetProcAddress)(const char*);
typedef HEGLDisplay  (*pfn_eglGetDisplay)(void*);
typedef HEGLDisplay  (*pfn_eglGetPlatformDisplayEXT)(HEGLenum, void*, const HEGLint*);
typedef HEGLBoolean  (*pfn_eglQueryDevicesEXT)(HEGLint, HEGLDevice*, HEGLint*);
typedef HEGLBoolean  (*pfn_eglInitialize)(HEGLDisplay, HEGLint*, HEGLint*);
typedef HEGLBoolean  (*pfn_eglReleaseThread)(void);
typedef HEGLBoolean  (*pfn_eglBindAPI)(HEGLenum);
typedef HEGLBoolean  (*pfn_eglChooseConfig)(HEGLDisplay, const HEGLint*, HEGLConfig*, HEGLint, HEGLint*);
typedef HEGLContext  (*pfn_eglCreateContext)(HEGLDisplay, HEGLConfig, HEGLContext, const HEGLint*);
typedef HEGLBoolean  (*pfn_eglDestroyContext)(HEGLDisplay, HEGLContext);
typedef HEGLSurface  (*pfn_eglCreatePbufferSurface)(HEGLDisplay, HEGLConfig, const HEGLint*);
typedef HEGLBoolean  (*pfn_eglDestroySurface)(HEGLDisplay, HEGLSurface);
typedef HEGLBoolean  (*pfn_eglMakeCurrent)(HEGLDisplay, HEGLSurface, HEGLSurface, HEGLContext);
typedef const char*  (*pfn_eglQueryString)(HEGLDisplay, HEGLint);

struct vdp1_glctx
{
   int gles;
   void* egl_lib;
   void* gl_lib;
   HEGLDisplay dpy;
   HEGLContext ctx;
   HEGLSurface surf;
   pfn_eglGetProcAddress GetProcAddress;
   pfn_eglReleaseThread ReleaseThread;
   pfn_eglDestroyContext DestroyContext;
   pfn_eglDestroySurface DestroySurface;
   pfn_eglMakeCurrent MakeCurrent;
};

/* Whether a space-separated extension list names ext exactly. */
static int glctx_has_ext(const char* list, const char* ext)
{
   size_t len = strlen(ext);
   const char* p = list;

   if (!list)
      return 0;

   while ((p = strstr(p, ext)) != NULL)
   {
      if ((p == list || p[-1] == ' ') && (p[len] == ' ' || p[len] == 0))
         return 1;
      p += len;
   }

   return 0;
}

/*
 * libEGL and libGL stay loaded, and the display stays initialized, for the
 * life of the process: neither eglTerminate nor dlclose is ever called.
 *
 * - A driver may unload part of itself in eglTerminate.  Mesa's d3d12
 *   driver (WSL2) unloads libd3d12/libdxcore there, which had registered a
 *   thread-exit destructor for the calling thread; that thread then
 *   crashed on exit, in glibc's TSD cleanup, jumping into unmapped code.
 * - A display is shared by the whole process: eglGetDisplay(NULL) hands
 *   the frontend's default display to us too, and terminating it would
 *   pull it from under the frontend.
 *
 * The context and surface are destroyed, so the GPU memory is given back;
 * what remains is the driver itself, which a second load reuses.  Both
 * handles are set by the render thread; the next render thread is started
 * after the previous one was joined.
 */
static void* glctx_egl_lib;
static void* glctx_gl_lib;

static void glctx_release(vdp1_glctx* ctx)
{
   if (ctx->dpy)
   {
      ctx->MakeCurrent(ctx->dpy, NULL, NULL, NULL);
      if (ctx->surf)
         ctx->DestroySurface(ctx->dpy, ctx->surf);
      if (ctx->ctx)
         ctx->DestroyContext(ctx->dpy, ctx->ctx);
   }
   if (ctx->ReleaseThread)
      ctx->ReleaseThread();
   free(ctx);
}

#define GLCTX_SYM(type, var, name) \
   *(void**)&var = dlsym(ctx->egl_lib, name); \
   if (!var) { glctx_err(err, err_size, "libEGL lacks " name); glctx_release(ctx); return NULL; }

vdp1_glctx* vdp1_glctx_create(unsigned major, unsigned minor, char* err, size_t err_size)
{
   vdp1_glctx* ctx;
   pfn_eglGetDisplay GetDisplay;
   pfn_eglGetPlatformDisplayEXT GetPlatformDisplay;
   pfn_eglQueryDevicesEXT QueryDevices;
   pfn_eglInitialize Initialize;
   pfn_eglBindAPI BindAPI;
   pfn_eglChooseConfig ChooseConfig;
   pfn_eglCreateContext CreateContext;
   pfn_eglCreatePbufferSurface CreatePbufferSurface;
   pfn_eglQueryString QueryString;
   const char* client_exts;
   const char* dpy_exts;
   HEGLint egl_major = 0, egl_minor = 0;
   HEGLConfig config = NULL;
   HEGLint num_configs = 0;
   HEGLint cfg_attribs[7];
   HEGLint ctx_attribs[7];
   HEGLint pb_attribs[5];
   int surfaceless;
   const char* want_gles;

   if (!(ctx = (vdp1_glctx*)calloc(1, sizeof(*ctx))))
   {
      glctx_err(err, err_size, "out of memory");
      return NULL;
   }

   want_gles = getenv("MDFN_SS_VDP1_HWR_GLES");
   ctx->gles = want_gles && atoi(want_gles);

   if (!glctx_egl_lib && !(glctx_egl_lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL)))
      glctx_egl_lib = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
   if (!(ctx->egl_lib = glctx_egl_lib))
   {
      glctx_err(err, err_size, "could not load libEGL");
      glctx_release(ctx);
      return NULL;
   }

   /* EGL 1.2; only frees the calling thread's EGL state. */
   *(void**)&ctx->ReleaseThread = dlsym(ctx->egl_lib, "eglReleaseThread");
   GLCTX_SYM(pfn_eglGetProcAddress, ctx->GetProcAddress, "eglGetProcAddress");
   GLCTX_SYM(pfn_eglDestroyContext, ctx->DestroyContext, "eglDestroyContext");
   GLCTX_SYM(pfn_eglDestroySurface, ctx->DestroySurface, "eglDestroySurface");
   GLCTX_SYM(pfn_eglMakeCurrent, ctx->MakeCurrent, "eglMakeCurrent");
   GLCTX_SYM(pfn_eglGetDisplay, GetDisplay, "eglGetDisplay");
   GLCTX_SYM(pfn_eglInitialize, Initialize, "eglInitialize");
   GLCTX_SYM(pfn_eglBindAPI, BindAPI, "eglBindAPI");
   GLCTX_SYM(pfn_eglChooseConfig, ChooseConfig, "eglChooseConfig");
   GLCTX_SYM(pfn_eglCreateContext, CreateContext, "eglCreateContext");
   GLCTX_SYM(pfn_eglCreatePbufferSurface, CreatePbufferSurface, "eglCreatePbufferSurface");
   GLCTX_SYM(pfn_eglQueryString, QueryString, "eglQueryString");

   /* NULL where client extensions aren't supported (EGL 1.4 without them). */
   client_exts        = QueryString(NULL, HEGL_EXTENSIONS);
   GetPlatformDisplay = (pfn_eglGetPlatformDisplayEXT)ctx->GetProcAddress("eglGetPlatformDisplayEXT");
   QueryDevices       = (pfn_eglQueryDevicesEXT)ctx->GetProcAddress("eglQueryDevicesEXT");

   if (GetPlatformDisplay && glctx_has_ext(client_exts, "EGL_MESA_platform_surfaceless"))
   {
      ctx->dpy = GetPlatformDisplay(HEGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
      if (ctx->dpy && !Initialize(ctx->dpy, &egl_major, &egl_minor))
         ctx->dpy = NULL;
   }

   if (!ctx->dpy && GetPlatformDisplay && QueryDevices && glctx_has_ext(client_exts, "EGL_EXT_platform_device"))
   {
      HEGLDevice dev = NULL;
      HEGLint num_devs = 0;

      if (QueryDevices(1, &dev, &num_devs) && num_devs > 0)
      {
         ctx->dpy = GetPlatformDisplay(HEGL_PLATFORM_DEVICE_EXT, dev, NULL);
         if (ctx->dpy && !Initialize(ctx->dpy, &egl_major, &egl_minor))
            ctx->dpy = NULL;
      }
   }

   if (!ctx->dpy)
   {
      ctx->dpy = GetDisplay(NULL);
      if (ctx->dpy && !Initialize(ctx->dpy, &egl_major, &egl_minor))
         ctx->dpy = NULL;
   }

   if (!ctx->dpy)
   {
      glctx_err(err, err_size, "no EGL display");
      glctx_release(ctx);
      return NULL;
   }

   if (!BindAPI(ctx->gles ? HEGL_OPENGL_ES_API : HEGL_OPENGL_API))
   {
      glctx_err(err, err_size, ctx->gles ? "EGL does not offer OpenGL ES" : "EGL does not offer desktop OpenGL");
      glctx_release(ctx);
      return NULL;
   }

   dpy_exts    = QueryString(ctx->dpy, HEGL_EXTENSIONS);
   surfaceless = glctx_has_ext(dpy_exts, "EGL_KHR_surfaceless_context");

   /* A config that can make a pbuffer works either way; failing that,
      any OpenGL config, provided no surface is needed. */
   cfg_attribs[0] = HEGL_RENDERABLE_TYPE;
   cfg_attribs[1] = ctx->gles ? HEGL_OPENGL_ES3_BIT : HEGL_OPENGL_BIT;
   cfg_attribs[2] = HEGL_SURFACE_TYPE;
   cfg_attribs[3] = HEGL_PBUFFER_BIT;
   cfg_attribs[4] = HEGL_NONE;
   if (!ChooseConfig(ctx->dpy, cfg_attribs, &config, 1, &num_configs) || num_configs < 1)
   {
      num_configs = 0;
      if (surfaceless)
      {
         cfg_attribs[3] = 0;
         if (!ChooseConfig(ctx->dpy, cfg_attribs, &config, 1, &num_configs))
            num_configs = 0;
      }
   }
   if (num_configs < 1)
   {
      glctx_err(err, err_size, ctx->gles ? "no EGL config for OpenGL ES 3" : "no EGL config for desktop OpenGL");
      glctx_release(ctx);
      return NULL;
   }

   ctx_attribs[0] = HEGL_CONTEXT_MAJOR_VERSION;
   ctx_attribs[1] = ctx->gles ? 3 : (HEGLint)major;
   ctx_attribs[2] = HEGL_CONTEXT_MINOR_VERSION;
   ctx_attribs[3] = ctx->gles ? 0 : (HEGLint)minor;
   ctx_attribs[4] = ctx->gles ? HEGL_NONE : HEGL_CONTEXT_OPENGL_PROFILE_MASK;	/* ES has no profiles. */
   ctx_attribs[5] = HEGL_CONTEXT_OPENGL_CORE_PROFILE_BIT;
   ctx_attribs[6] = HEGL_NONE;
   if (!(ctx->ctx = CreateContext(ctx->dpy, config, NULL, ctx_attribs)))
   {
      glctx_err(err, err_size, ctx->gles ? "the OpenGL driver does not offer an OpenGL ES 3.0 context"
            : "the OpenGL driver does not offer a 3.3 core profile context");
      glctx_release(ctx);
      return NULL;
   }

   if (!surfaceless)
   {
      pb_attribs[0] = HEGL_WIDTH;
      pb_attribs[1] = 16;
      pb_attribs[2] = HEGL_HEIGHT;
      pb_attribs[3] = 16;
      pb_attribs[4] = HEGL_NONE;
      if (!(ctx->surf = CreatePbufferSurface(ctx->dpy, config, pb_attribs)))
      {
         glctx_err(err, err_size, "could not create an EGL pbuffer");
         glctx_release(ctx);
         return NULL;
      }
   }

   if (!ctx->MakeCurrent(ctx->dpy, ctx->surf, ctx->surf, ctx->ctx))
   {
      glctx_err(err, err_size, "could not make the OpenGL context current");
      glctx_release(ctx);
      return NULL;
   }

   if (ctx->gles)
      return ctx;

   /* Core functions, where eglGetProcAddress doesn't hand them out. */
   if (!glctx_gl_lib && !(glctx_gl_lib = dlopen("libOpenGL.so.0", RTLD_NOW | RTLD_LOCAL)))
      glctx_gl_lib = dlopen("libGL.so.1", RTLD_NOW | RTLD_LOCAL);
   ctx->gl_lib = glctx_gl_lib;

   return ctx;
}

#undef GLCTX_SYM

int vdp1_glctx_is_gles(const vdp1_glctx* ctx)
{
   return ctx->gles;
}

vdp1_glproc vdp1_glctx_get_proc(vdp1_glctx* ctx, const char* name)
{
   vdp1_glproc p = ctx->GetProcAddress(name);

   /* POSIX: what dlsym returns converts to a function pointer. */
   if (!p && ctx->gl_lib)
      *(void**)&p = dlsym(ctx->gl_lib, name);

   return p;
}

void vdp1_glctx_destroy(vdp1_glctx* ctx)
{
   if (ctx)
      glctx_release(ctx);
}

#else

vdp1_glctx* vdp1_glctx_create(unsigned major, unsigned minor, char* err, size_t err_size)
{
   (void)major;
   (void)minor;
   glctx_err(err, err_size, "no offscreen OpenGL support on this platform");
   return NULL;
}

int vdp1_glctx_is_gles(const vdp1_glctx* ctx)
{
   (void)ctx;
   return 0;
}

vdp1_glproc vdp1_glctx_get_proc(vdp1_glctx* ctx, const char* name)
{
   (void)ctx;
   (void)name;
   return NULL;
}

void vdp1_glctx_destroy(vdp1_glctx* ctx)
{
   (void)ctx;
}

#endif

int vdp1_glctx_watch_background(void (*cb)(int in_background))
{
   cb(0);
   return 1;
}

#endif	/* !TARGET_OS_IOS */
