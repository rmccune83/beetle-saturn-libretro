/* The VDP1 GPU renderer (mednafen/ss/vdp1_hwr.c) and the app going to the
 * background and coming back, at the worst moments.  Run by
 * tools/vdp1_hwr_lifecycle_test.sh.
 *
 * vdp1_hwr.c is built as it is, with stand-ins for what is around it: an
 * OpenGL that draws nothing but notes any call made in the background, an
 * app whose moves to the background the test makes, and, through macros on
 * the compiler's command line, its memcmp() and some of its
 * saturn_eventcount_*(), which give the test a foot in the door at places
 * where another thread could get in between.
 *
 * With a directory as argument, it writes the OpenGL ES shaders there
 * instead, as the renderer gives them to OpenGL at every scale.
 */
#include <pthread.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <libretro.h>

#include "../mednafen/thread_eventcount.h"
#include "../mednafen/ss/ss.h"
#include "../mednafen/ss/vdp1.h"
#include "../mednafen/ss/vdp1_common.h"
#include "../mednafen/ss/vdp1_hwr.h"
#include "../mednafen/ss/vdp1_glctx.h"

#define GET(v)     __atomic_load_n(&(v), __ATOMIC_SEQ_CST)
#define SET(v, to) __atomic_store_n(&(v), (to), __ATOMIC_SEQ_CST)
#define ADD(v, n)  __atomic_add_fetch(&(v), (n), __ATOMIC_SEQ_CST)

/* What vdp1_hwr.c needs of the emulator. */
uint16_t VDP1_VRAM[0x40000];
uint16_t VDP1_FB[2][0x20000];
uint16_t* VDP1_FBDrawWhichPtr = VDP1_FB[0];
int32_t VDP1_SysClipX, VDP1_SysClipY, VDP1_LocalX, VDP1_LocalY;
int32_t VDP1_UserClipX0, VDP1_UserClipY0, VDP1_UserClipX1, VDP1_UserClipY1;
uint32_t (MDFN_FASTCALL *const VDP1_TexFetchTab[0x20])(uint32_t x) = { 0 };
uint8_t VDP1_TVMR, VDP1_FBCR, VDP1_spr_w_shift_tab[8];
line_data VDP1_LineData;
prim_data VDP1_PrimData;

static void test_log(enum retro_log_level level, const char* fmt, ...)
{
   (void)level;
   if (getenv("VERBOSE"))
   {
      va_list ap;
      va_start(ap, fmt);
      vprintf(fmt, ap);
      va_end(ap);
   }
}
retro_log_printf_t log_cb = test_log;

static int failures;
static void check(int ok, const char* what)
{
   if (!ok)
   {
      printf("   %s\n", what);
      failures++;
   }
}

/*
 * The app.  Its main thread is a thread made for each move.
 */
static void (*callback)(int in_background);
static int app_background;	/* From when the move there is complete. */
static __thread int is_main;
static pthread_t main_thread;
static sem_t moved;

static void app_move(int in_background)
{
   void (*cb)(int) = GET(callback);

   if (!in_background)
      SET(app_background, 0);
   if (cb)
      cb(in_background);
   if (in_background)
      SET(app_background, 1);
}

static void* move_to_background(void* unused)
{
   is_main = 1;
   app_move(1);
   sem_post(&moved);
   return unused;
}

static void start_move(void)
{
   sem_init(&moved, 0, 0);
   pthread_create(&main_thread, NULL, move_to_background, NULL);
}

/* Returns whether the app got there within the time. */
static int wait_move(int ms)
{
   struct timespec ts;

   clock_gettime(CLOCK_REALTIME, &ts);
   ts.tv_nsec += (ms % 1000) * 1000000L;
   ts.tv_sec += ms / 1000 + ts.tv_nsec / 1000000000L;
   ts.tv_nsec %= 1000000000L;
   return !sem_timedwait(&moved, &ts);
}

static void finish_move(void)
{
   pthread_join(main_thread, NULL);
}

static int watching_fails;

int vdp1_glctx_watch_background(void (*cb)(int in_background))
{
   if (watching_fails)
      return 0;
   SET(callback, cb);
   if (cb)
      cb(GET(app_background));
   return 1;
}

/*
 * Something for another thread to do at a certain place.
 */
enum { AT_NOTHING, AT_CREATE, AT_DELETE, AT_MEMCMP };
static int move_at;

/* The app starts its move to the background here.  Either it gets there, or
   it is held up until the renderer is through; both take less than this. */
static void place(int which)
{
   if (GET(move_at) == which)
   {
      SET(move_at, AT_NOTHING);
      start_move();
      wait_move(200);
   }
}

int test_memcmp(const void* a, const void* b, size_t n)
{
   place(AT_MEMCMP);
   return memcmp(a, b, n);
}

static int pause_main;
static sem_t main_paused, main_resume;
static retro_eventcount_t* freed[4];	/* vdp1_hwr.c has no more than that. */
static int used_after_free;

static int find_freed(retro_eventcount_t* ec)
{
   int i;

   for (i = 0; i < 4; i++)
      if (GET(freed[i]) == ec)
         return i;
   return -1;
}

bool test_eventcount_init(retro_eventcount_t* ec)
{
   const int i = find_freed(ec);

   if (i >= 0)
      SET(freed[i], NULL);
   return retro_eventcount_init(ec);
}

void test_eventcount_free(retro_eventcount_t* ec)
{
   SET(freed[find_freed(NULL)], ec);
   retro_eventcount_free(ec);
}

void test_eventcount_notify(retro_eventcount_t* ec)
{
   if (is_main && GET(pause_main))
   {
      SET(pause_main, 0);
      sem_post(&main_paused);
      sem_wait(&main_resume);
   }
   if (find_freed(ec) >= 0)
      SET(used_after_free, 1);
   retro_eventcount_notify(ec);
}

/*
 * OpenGL.
 */
static int contexts, contexts_made, contexts_max, background_calls, creation_fails;

struct vdp1_glctx { int unused; };

static void gl_used(void)
{
   if (GET(app_background))
      ADD(background_calls, 1);
}

static uint32_t gl_name(void) { static uint32_t n; gl_used(); return ++n; }
static const char* shader_dir;
static unsigned shader_scale, shader_count;
static uint32_t shader_type;

static uint32_t gl_shader(uint32_t type) { shader_type = type; return gl_name(); }
static void gl_source(uint32_t obj, int32_t n, const char* const* lines, const int32_t* len)
{
   (void)obj; (void)len;
   gl_used();
   if (shader_dir)
   {
      char path[1024];
      FILE* f;

      snprintf(path, sizeof(path), "%s/%ux_%u.%s", shader_dir, shader_scale, shader_count++, shader_type == 0x8B31 ? "vert" : "frag");
      if (!(f = fopen(path, "w")))
         exit(1);
      while (n--)
         fputs(*lines++, f);
      fclose(f);
   }
}
static uint32_t gl_zero(void) { gl_used(); return 0; }
static uint32_t gl_complete(void) { gl_used(); return 0x8CD5; }
static const char* gl_string(void) { gl_used(); return "test"; }
static void gl_gen(int32_t n, uint32_t* names) { while (n--) names[n] = gl_name(); }
static void gl_status(uint32_t obj, uint32_t what, int32_t* v) { (void)obj; (void)what; gl_used(); *v = 1; }
static void gl_delete(void) { place(AT_DELETE); gl_used(); }
static void* gl_map(void) { static uint32_t buf[0x10000]; gl_used(); return buf; }

vdp1_glctx* vdp1_glctx_create(unsigned major, unsigned minor, char* err, size_t err_size)
{
   (void)major; (void)minor;
   gl_used();
   if (GET(creation_fails))
   {
      snprintf(err, err_size, "told to fail");
      return NULL;
   }
   ADD(contexts_made, 1);
   if (ADD(contexts, 1) > GET(contexts_max))
      SET(contexts_max, GET(contexts));
   place(AT_CREATE);
   return (vdp1_glctx*)malloc(sizeof(vdp1_glctx));
}

void vdp1_glctx_destroy(vdp1_glctx* ctx)
{
   gl_used();
   ADD(contexts, -1);
   free(ctx);
}

int vdp1_glctx_is_gles(const vdp1_glctx* ctx) { (void)ctx; return 1; }

vdp1_glproc vdp1_glctx_get_proc(vdp1_glctx* ctx, const char* name)
{
   (void)ctx;
   if (!strncmp(name, "glGen", 5))
      return (vdp1_glproc)gl_gen;
   if (!strcmp(name, "glCreateShader"))
      return (vdp1_glproc)gl_shader;
   if (!strcmp(name, "glShaderSource"))
      return (vdp1_glproc)gl_source;
   if (!strcmp(name, "glCreateProgram"))
      return (vdp1_glproc)gl_name;
   if (!strcmp(name, "glGetShaderiv") || !strcmp(name, "glGetProgramiv"))
      return (vdp1_glproc)gl_status;
   if (!strcmp(name, "glCheckFramebufferStatus"))
      return (vdp1_glproc)gl_complete;
   if (!strcmp(name, "glGetString"))
      return (vdp1_glproc)gl_string;
   if (!strcmp(name, "glMapBufferRange"))
      return (vdp1_glproc)gl_map;
   if (!strcmp(name, "glDeleteProgram"))
      return (vdp1_glproc)gl_delete;
   return (vdp1_glproc)gl_zero;
}

/*
 * The emulator.
 */
static unsigned frames;

static void load(void)
{
   VDP1_HWR_Init(VDP1_RENDERER_OPENGL, 2, true, false, false);
}

/* Draws nothing into one framebuffer while the other is displayed.  Returns
   whether an enlarged copy was there to display. */
static int frame(void)
{
   uint32_t seq;
   unsigned line, scale;
   size_t pitch, mask;
   int shown = 1;

   VDP1_FBDrawWhichPtr = VDP1_FB[++frames & 1];
   VDP1_HWR_FrameStart();
   seq = VDP1_HWR_DisplaySeq();
   VDP1_HWR_PassBegin();
   VDP1_HWR_PassEnd(false);
   for (line = 0; line < 256; line += 32)
      shown &= VDP1_HWR_DisplayRows(seq, line, &scale, &pitch, &mask) != NULL;
   return shown;
}

/* The first ones have nothing to display yet. */
static int displays(void)
{
   frame();
   frame();
   return frame();
}

/* Back in the foreground, the render thread makes a context some time soon. */
static int displays_again(void)
{
   int i;

   for (i = 0; i < 2000; i++)
   {
      if (displays())
         return 1;
      usleep(1000);
   }
   return 0;
}

static void unload(void)
{
   VDP1_HWR_Kill();
   check(!GET(contexts), "a context is left after unloading");
}

/*
 * The tests.
 */
static void test_foreground(void)
{
   load();
   check(VDP1_HWR_Active, "not active");
   check(displays(), "nothing displayed");
   unload();
   check(contexts_made == 1, "more than one context");
}

static void test_while_drawing(void)
{
   int i;

   load();
   for (i = 0; i < 20; i++)
   {
      check(displays_again(), "nothing displayed in the foreground");
      start_move();
      finish_move();
      frame();
      check(!frame(), "displays an enlarged copy in the background");
      app_move(0);
   }
   unload();
}

/* The emulation thread has seen that there is a context, and asks for an
   output copy of it when it's gone. */
static void test_late_publication(void)
{
   load();
   displays();
   SET(move_at, AT_MEMCMP);
   frame();		/* Hangs if nobody answers. */
   finish_move();
   app_move(0);
   check(displays_again(), "nothing displayed in the foreground");
   unload();
}

static void test_during_load(void)
{
   SET(move_at, AT_CREATE);
   load();
   finish_move();
   frame();
   app_move(0);
   check(displays_again(), "nothing displayed in the foreground");
   unload();
}

static void test_load_in_background(void)
{
   SET(app_background, 1);
   load();
   check(!frame() && !frame() && !frame(), "displays an enlarged copy in the background");
   check(!GET(contexts_made), "a context made in the background");
   app_move(0);
   check(displays_again(), "nothing displayed in the foreground");
   unload();
}

static void test_during_unload(void)
{
   load();
   displays();
   SET(move_at, AT_DELETE);
   unload();
   finish_move();
   app_move(0);
   load();
   check(displays(), "nothing displayed after loading again");
   unload();
}

/* The main thread is on its way to the background when the renderer goes. */
static void test_unload_overtakes(void)
{
   load();
   displays();
   sem_init(&main_paused, 0, 0);
   sem_init(&main_resume, 0, 0);
   SET(pause_main, 1);
   start_move();
   sem_wait(&main_paused);
   unload();
   sem_post(&main_resume);
   finish_move();
   app_move(0);
   load();
   check(displays(), "nothing displayed after loading again");
   unload();
}

static void test_unload_in_background(void)
{
   int i;

   for (i = 0; i < 20; i++)
   {
      load();
      check(displays(), "nothing displayed");
      start_move();
      finish_move();
      frame();
      unload();
      app_move(0);
   }
   check(contexts_max == 1, "contexts pile up");
}

static void test_failure(void)
{
   SET(creation_fails, 1);
   load();
   check(!VDP1_HWR_Active, "active without a context");
   SET(creation_fails, 0);
   load();
   check(displays(), "nothing displayed");
   start_move();
   finish_move();
   SET(creation_fails, 1);
   app_move(0);
   displays();
   check(!displays(), "displays an enlarged copy without a context");
   unload();
}

/* Nobody would tell the renderer to stop, so it must not start. */
static void test_not_watching(void)
{
   watching_fails = 1;
   load();
   check(!VDP1_HWR_Active, "active without knowing about the background");
   check(VDP1_HWR_OutScale() == 1, "enlarged picture without the renderer");
   check(!contexts_made, "a context made");
   unload();
   watching_fails = 0;
   load();
   check(displays(), "nothing displayed once it can be known");
   start_move();
   finish_move();
   check(!GET(contexts), "a context is left in the background");
   app_move(0);
   check(displays_again(), "nothing displayed in the foreground");
   unload();
}

/* No particular moment, but many of them; for ThreadSanitizer. */
static int stop;
static void* move_about(void* unused)
{
   unsigned i;

   is_main = 1;
   for (i = 1; !GET(stop); i++)
   {
      struct timespec ts;

      app_move(i & 1);
      ts.tv_sec = 0;
      ts.tv_nsec = (i * 7919 % 1000) * 1000;
      nanosleep(&ts, NULL);
   }
   app_move(0);
   return unused;
}

static void test_any_time(void)
{
   int i, j;

   load();
   pthread_create(&main_thread, NULL, move_about, NULL);
   for (i = 0; i < 40; i++)
   {
      for (j = 0; j < 15; j++)
         frame();
      unload();
      load();
   }
   SET(stop, 1);
   pthread_join(main_thread, NULL);
   check(displays_again(), "nothing displayed in the foreground");
   unload();
   check(contexts_max == 1, "contexts pile up");
}

static const struct { const char* name; void (*run)(void); } tests[] =
{
   { "in the foreground",                          test_foreground },
   { "to the background and back while drawing",   test_while_drawing },
   { "output copy asked for too late",             test_late_publication },
   { "to the background while loading",            test_during_load },
   { "loading in the background",                  test_load_in_background },
   { "to the background while unloading",          test_during_unload },
   { "unloading overtakes the main thread",        test_unload_overtakes },
   { "unloading in the background, repeatedly",    test_unload_in_background },
   { "no context to be had",                       test_failure },
   { "no way to know about the background",        test_not_watching },
   { "to the background and back at any time",     test_any_time }
};

int main(int argc, char** argv)
{
   unsigned i;
   int failed = 0;

   if (argc > 1)
   {
      shader_dir = argv[1];
      for (i = 0; i < 16; i++)
      {
         shader_scale = 1 + i / 2;
         VDP1_HWR_Init(VDP1_RENDERER_OPENGL, shader_scale, true, true, i & 1);
         VDP1_HWR_Kill();
      }
      return 0;
   }

   for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
   {
      int status;
      pid_t pid;

      fflush(stdout);
      if (!(pid = fork()))
      {
         alarm(60);
         tests[i].run();
         alarm(0);
         check(!background_calls, "OpenGL used in the background");
         check(!used_after_free, "an eventcount used after it was freed");
         fflush(stdout);
         exit(failures ? 1 : 0);
      }
      waitpid(pid, &status, 0);
      if (WIFSIGNALED(status))
         printf("   %s\n", WTERMSIG(status) == SIGALRM ? "hangs" : "crashes");
      printf("%s: %s\n", status ? "FAIL" : "  ok", tests[i].name);
      failed |= status != 0;
   }
   return failed;
}
