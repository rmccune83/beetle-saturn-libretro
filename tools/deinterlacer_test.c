/* The software deinterlacer (mednafen/video/Deinterlacer.c), Adaptive and
 * FastMAD modes, on synthetic fields drawn the way the VDP2 renderer draws
 * them (the current field's rows only):
 *
 *  - Adaptive, still picture: from the fourth field on, every line is the
 *    picture's own (weave: full detail, nothing alternates); the first field
 *    fills its other lines from the line above (below, for the top line).
 *  - Adaptive, moving bar over a still background: no line of the previous
 *    field's bar shows outside the current bar, no background shows inside
 *    it, and the background away from the bar keeps full detail.
 *  - Nothing is allocated by Deinterlacer_Process, through changes of size,
 *    position, a repeated field and a cleared state, for both modes; a
 *    picture larger than the reserved one is shown as Bob (Offset)
 *    (Adaptive) and left as it is (FastMAD).
 *  - Adaptive widens the motion it finds by one pixel to each side.
 *  - Both modes work on the rows of one sub-row's deinterlacer at output
 *    scale 3 and 8 (704 x 3 and 704 x 8 wide): FastMAD reconstructs moving
 *    lines there (it used to give up above one million pixels, which a
 *    576-line picture passes at scale 3).
 *  - Prints a hash of every frame, which the script compares between the
 *    SSE2 build and the plain C one.
 *
 * C89.
 *
 *    deinterlacer_test
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Allocations made by the deinterlacer. */
static unsigned long allocs;

static void *count_malloc(size_t n)
{
   allocs++;
   return malloc(n);
}

static void *count_calloc(size_t n, size_t size)
{
   allocs++;
   return calloc(n, size);
}

#define malloc  count_malloc
#define calloc  count_calloc
#define realloc no_realloc_in_the_deinterlacer
#include "../mednafen/video/Deinterlacer.c"
#undef malloc
#undef calloc
#undef realloc

static int fails;

#define CHECK(cond, msg) \
   do { \
      if (cond) \
         printf("  ok: %s\n", msg); \
      else \
      { \
         printf("  FAIL: %s\n", msg); \
         fails++; \
      } \
   } while (0)

#define MAX_H 576

static uint32_t hash = 2166136261u;

static void hash_frame(const MDFN_Surface *s, const MDFN_Rect *r)
{
   int32_t y, x;
   for (y = r->y; y < r->y + r->h; y++)
   {
      const uint32_t *row = s->pixels + (size_t)y * s->pitchinpix + r->x;
      for (x = 0; x < r->w; x++)
      {
         uint32_t v = row[x];
         unsigned i;
         for (i = 0; i < 4; i++)
         {
            hash = (hash ^ (v & 0xFFu)) * 16777619u;
            v >>= 8;
         }
      }
   }
}

static MDFN_Surface *new_surface(int32_t w, int32_t h)
{
   MDFN_Surface *s = (MDFN_Surface *)malloc(sizeof(*s));
   memset(s, 0, sizeof(*s));
   s->pixels     = (uint32_t *)malloc((size_t)w * (size_t)h * sizeof(uint32_t));
   memset(s->pixels, 0, (size_t)w * (size_t)h * sizeof(uint32_t));
   s->w          = w;
   s->h          = h;
   s->pitchinpix = w;
   return s;
}

static void free_surface(MDFN_Surface *s)
{
   free(s->pixels);
   free(s);
}

static uint32_t *row_of(MDFN_Surface *s, const MDFN_Rect *r, int32_t y)
{
   return s->pixels + (size_t)(r->y + y) * s->pitchinpix + r->x;
}

/* Still picture with detail in every line and all four bytes: neighbouring
 * lines differ. */
static uint32_t texture(int32_t x, int32_t y)
{
   uint32_t v = (uint32_t)x * 2654435761u ^ (uint32_t)y * 40503u;
   return v ^ (v >> 13);
}

/* Background no brighter than 0xC0 in any byte, and a white bar 16 pixels
 * wide at bar_x. */
#define BAR_W 16
#define WHITE 0xFFFFFFFFu

static uint32_t bar_scene(int32_t x, int32_t y, int32_t bar_x, uint32_t alpha_mask)
{
   if (x >= bar_x && x < bar_x + BAR_W)
      return WHITE & alpha_mask;
   return (texture(x, y) & 0xC0C0C0C0u) & alpha_mask;
}

/* Draws field @field of a picture into its rows of @r, as VDP2 does, with
 * every line @lw pixels wide. bar_x < 0: the still texture. */
static void draw_field(MDFN_Surface *s, const MDFN_Rect *r, int32_t *lw,
      bool field, int32_t bar_x, uint32_t alpha_mask)
{
   int32_t k, x;
   for (k = 0; k < r->h / 2; k++)
   {
      const int32_t y   = 2 * k + (int32_t)field;
      uint32_t     *row = row_of(s, r, y);
      for (x = 0; x < lw[r->y + y]; x++)
         row[x] = (bar_x < 0) ? (texture(x, y) & alpha_mask)
                              : bar_scene(x, y, bar_x, alpha_mask);
   }
}

static void fill_lw(int32_t *lw, int32_t w)
{
   int32_t i;
   for (i = 0; i < MAX_H; i++)
      lw[i] = w;
}

static void test_still(int32_t w, int32_t h)
{
   Deinterlacer  d;
   MDFN_Surface *s = new_surface(w, h);
   MDFN_Rect     r;
   int32_t       lw[MAX_H];
   int32_t       y, x, n;
   bool          bob0 = true, bob1 = true, weave = true;
   char          msg[160];

   r.x = 0; r.y = 0; r.w = w; r.h = h;
   fill_lw(lw, w);
   Deinterlacer_Init(&d);
   Deinterlacer_SetType(&d, DEINT_ADAPTIVE);
   Deinterlacer_Reserve(&d, w, MAX_H, 1);

   /* First field: the lines in between are the line above. */
   draw_field(s, &r, lw, false, -1, WHITE);
   Deinterlacer_Process(&d, s, &r, lw, false);
   for (y = 1; y < h; y += 2)
      if (memcmp(row_of(s, &r, y), row_of(s, &r, y - 1), (size_t)w * 4))
         bob0 = false;
   sprintf(msg, "adaptive %dx%d: first field fills from the line above", (int)w, (int)h);
   CHECK(bob0, msg);

   /* After a cleared state, the second field: line 0 from line 1, the
    * others from the line above. */
   Deinterlacer_ClearState(&d);
   draw_field(s, &r, lw, true, -1, WHITE);
   Deinterlacer_Process(&d, s, &r, lw, true);
   for (y = 0; y < h; y += 2)
      if (memcmp(row_of(s, &r, y), row_of(s, &r, y ? y - 1 : 1), (size_t)w * 4))
         bob1 = false;
   sprintf(msg, "adaptive %dx%d: first second field fills from the line above (top line: below)",
         (int)w, (int)h);
   CHECK(bob1, msg);

   /* A still picture: from the fourth field on (counting the one above),
    * every line is its own. */
   for (n = 0; n < 10; n++)
   {
      const bool field = (n & 1) != 0;   /* after field 1: 0, 1, ... */
      draw_field(s, &r, lw, field, -1, WHITE);
      Deinterlacer_Process(&d, s, &r, lw, field);
      hash_frame(s, &r);
      if (n >= 2)
         for (y = 0; y < h; y++)
            for (x = 0; x < w; x++)
               if (row_of(s, &r, y)[x] != texture(x, y))
                  weave = false;
   }
   sprintf(msg, "adaptive %dx%d: a still picture comes out whole from the fourth field (weave)",
         (int)w, (int)h);
   CHECK(weave, msg);

   Deinterlacer_Cleanup(&d);
   free_surface(s);
}

static void test_moving(int32_t w, int32_t h)
{
   Deinterlacer  d;
   MDFN_Surface *s = new_surface(w, h);
   MDFN_Rect     r;
   int32_t       lw[MAX_H];
   int32_t       y, x, n;
   bool          ghost = false, hole = false, detail = true;
   char          msg[160];

   r.x = 0; r.y = 0; r.w = w; r.h = h;
   fill_lw(lw, w);
   Deinterlacer_Init(&d);
   Deinterlacer_SetType(&d, DEINT_ADAPTIVE);
   Deinterlacer_Reserve(&d, w, MAX_H, 1);

   for (n = 0; n < 16; n++)
   {
      const bool    field = (n & 1) != 0;
      const int32_t bar_x = 64 + 12 * n;

      draw_field(s, &r, lw, field, bar_x, WHITE);
      Deinterlacer_Process(&d, s, &r, lw, field);
      hash_frame(s, &r);
      if (n < 3)
         continue;
      for (y = !field; y < h; y += 2)
      {
         const uint32_t *row = row_of(s, &r, y);
         for (x = 0; x < w; x++)
         {
            const bool in_bar = (x >= bar_x && x < bar_x + BAR_W);
            if (!in_bar && row[x] == WHITE)
               ghost = true;
            if (in_bar && row[x] != WHITE)
               hole = true;
            /* Ahead of the bar, and well behind it: unchanged for three
             * fields. */
            if ((x >= bar_x + BAR_W + 2 || x < bar_x - 3 * 12 - 2)
                  && row[x] != bar_scene(x, y, bar_x, WHITE))
               detail = false;
         }
      }
   }
   sprintf(msg, "adaptive %dx%d: the previous field's bar doesn't show (no combing)", (int)w, (int)h);
   CHECK(!ghost, msg);
   sprintf(msg, "adaptive %dx%d: no background shows through the moving bar", (int)w, (int)h);
   CHECK(!hole, msg);
   sprintf(msg, "adaptive %dx%d: the still background keeps every line", (int)w, (int)h);
   CHECK(detail, msg);

   Deinterlacer_Cleanup(&d);
   free_surface(s);
}

/* Varying lines and geometry, through every path of the mode: no
 * allocation in Process, and frames for the hash. */
static void test_no_alloc(unsigned type, const char *name)
{
   Deinterlacer  d;
   MDFN_Surface *s = new_surface(704, MAX_H);
   MDFN_Rect     r;
   int32_t       lw[MAX_H];
   unsigned long before;
   int32_t       n, y;
   bool          ok;
   char          msg[160];
   /* Picture sizes and positions in turn. */
   static const int32_t geo[][4] =
   {
      { 0, 0, 320, 480 }, { 0, 0, 320, 480 }, { 0, 0, 352, 480 },
      { 8, 0, 336, 480 }, { 0, 16, 704, 448 }, { 0, 0, 704, 576 }
   };
   const uint32_t alpha_mask = (type == DEINT_FASTMAD) ? 0x00FFFFFFu : WHITE;

   Deinterlacer_Init(&d);
   Deinterlacer_SetType(&d, type);
   ok = Deinterlacer_Reserve(&d, 704, MAX_H, 1);
   sprintf(msg, "%s: history reserved for 704 x 576", name);
   CHECK(ok, msg);

   before = allocs;
   for (n = 0; n < 72; n++)
   {
      const int32_t *g     = geo[(n / 12) % 6];
      /* Fields alternate, except one repeated field per geometry. */
      const bool     field = ((n % 12) == 7) ? ((n - 1) & 1) != 0 : (n & 1) != 0;

      r.x = g[0]; r.y = g[1]; r.w = g[2]; r.h = g[3];
      fill_lw(lw, g[2]);
      /* A line of another width now and then. */
      if (n % 5 == 0)
         for (y = r.y + 40; y < r.y + 60; y++)
            lw[y] = g[2] - 8;
      draw_field(s, &r, lw, field, (n % 3) ? 32 + 6 * n : -1, alpha_mask);
      if (n == 40)
         Deinterlacer_ClearState(&d);
      Deinterlacer_Process(&d, s, &r, lw, field);
      hash_frame(s, &r);
   }
   sprintf(msg, "%s: Process allocates nothing (72 fields, 6 geometries, a repeated field, a cleared state)",
         name);
   CHECK(allocs == before, msg);

   /* Larger than reserved (Reserve only grows: a new deinterlacer). */
   Deinterlacer_Cleanup(&d);
   Deinterlacer_Init(&d);
   Deinterlacer_SetType(&d, type);
   Deinterlacer_Reserve(&d, 352, 480, 1);
   before = allocs;
   r.x = 0; r.y = 0; r.w = 704; r.h = 480;
   fill_lw(lw, 704);
   memset(s->pixels, 0x5A, (size_t)704 * MAX_H * 4);
   draw_field(s, &r, lw, false, 100, alpha_mask);
   Deinterlacer_Process(&d, s, &r, lw, false);
   ok = (allocs == before);
   for (y = 1; y < 480; y += 2)
   {
      if (type == DEINT_ADAPTIVE)
         ok = ok && !memcmp(row_of(s, &r, y), row_of(s, &r, y - 1), 704 * 4);
      else
         ok = ok && row_of(s, &r, y)[0] == 0x5A5A5A5Au && row_of(s, &r, y)[703] == 0x5A5A5A5Au;
   }
   sprintf(msg, "%s: a picture larger than reserved is shown as %s, allocating nothing", name,
         (type == DEINT_ADAPTIVE) ? "Bob (Offset)" : "it is (weave)");
   CHECK(ok, msg);

   Deinterlacer_Cleanup(&d);
   free_surface(s);
}

/* A dot appears on a still picture: the motion is widened by one pixel to
 * each side, and no further. */
static void test_widen(void)
{
   const int32_t w = 64, h = 32, dot = 20;
   Deinterlacer  d;
   MDFN_Surface *s = new_surface(w, h);
   MDFN_Rect     r;
   int32_t       lw[MAX_H];
   int32_t       n, k;
   unsigned      clamped = 0;
   bool          beside = true, beyond = true;

   r.x = 0; r.y = 0; r.w = w; r.h = h;
   fill_lw(lw, w);
   Deinterlacer_Init(&d);
   Deinterlacer_SetType(&d, DEINT_ADAPTIVE);
   Deinterlacer_Reserve(&d, w, MAX_H, 1);
   for (n = 0; n < 6; n++)
   {
      draw_field(s, &r, lw, (n & 1) != 0, -1, WHITE);
      Deinterlacer_Process(&d, s, &r, lw, (n & 1) != 0);
   }
   /* Field 0 with a black dot in every line. */
   draw_field(s, &r, lw, false, -1, WHITE);
   for (k = 0; k < h; k += 2)
      row_of(s, &r, k)[dot] = 0;
   Deinterlacer_Process(&d, s, &r, lw, false);
   for (k = 1; k < h; k += 2)
   {
      const int32_t ka = k - 1, kb = (k + 1 < h) ? k + 1 : k - 1;
      int32_t       x;
      for (x = dot - 1; x <= dot + 1; x += 2)
      {
         const uint32_t want = ad_clamp(texture(x, k), texture(x, ka), texture(x, kb));
         if (row_of(s, &r, k)[x] != want)
            beside = false;
         if (want != texture(x, k))
            clamped++;
      }
      if (row_of(s, &r, k)[dot - 2] != texture(dot - 2, k)
            || row_of(s, &r, k)[dot + 2] != texture(dot + 2, k))
         beyond = false;
   }
   CHECK(beside && clamped > 0, "adaptive: the pixels beside a change count as moving");
   CHECK(beyond, "adaptive: the pixels two away from a change don't");

   Deinterlacer_Cleanup(&d);
   free_surface(s);
}

/* Enlarged output through Deinterlacer_ProcessRows: lines of @N rows, @N
 * pixels per original pixel; widths and the rectangle in original units.
 * Each row of the picture differs from the others. */
#define RW0 176   /* original pixels */
#define RH  64    /* lines */

/* Bar only in the first row of each line (detail finer than a line) */
static bool thin_bar;

static uint32_t rows_scene(int32_t x, int32_t line, int32_t r, int32_t N, int32_t bar_x, int32_t dot)
{
   const int32_t ox = x / N;   /* original pixel */
   if (bar_x >= 0 && ox >= bar_x && ox < bar_x + 4 && (!thin_bar || r == 0))
      return WHITE;
   if (dot >= 0 && ox == dot)
      return 0;
   return texture(x, line * N + r) & 0xC0C0C0C0u;
}

static void rows_draw(MDFN_Surface *s, int32_t N, bool field, int32_t bar_x, int32_t dot)
{
   int32_t k, r, x;
   for (k = 0; k < RH / 2; k++)
   {
      const int32_t line = 2 * k + (int32_t)field;
      for (r = 0; r < N; r++)
      {
         uint32_t *row = s->pixels + (size_t)(line * N + r) * s->pitchinpix;
         for (x = 0; x < RW0 * N; x++)
            row[x] = rows_scene(x, line, r, N, bar_x, dot);
      }
   }
}

static uint32_t rows_px(const MDFN_Surface *s, int32_t N, int32_t line, int32_t r, int32_t x)
{
   return s->pixels[(size_t)(line * N + r) * s->pitchinpix + x];
}

/* What a moving pixel of in-between line @line, row @r, is: interpolated
 * between the last row of the current field's line above and the first
 * of the one below (the line itself where there is none). */
static uint32_t rows_moving(const MDFN_Surface *s, int32_t N, int32_t line, int32_t r, int32_t x)
{
   const int32_t a = line > 0 ? line - 1 : line + 1;
   const int32_t b = line + 1 < RH ? line + 1 : line - 1;
   const uint32_t wb = (uint32_t)((256 * (r + 1) + (N + 1) / 2) / (N + 1));
   return ad_lerp(rows_px(s, N, a, N - 1, x), rows_px(s, N, b, 0, x), wb);
}

static void test_rows(int32_t N)
{
   Deinterlacer  d;
   MDFN_Surface *s = new_surface(RW0 * N, RH * N);
   MDFN_Rect     rc;
   int32_t       lw[MAX_H];
   int32_t       n, line, r, x;
   bool          weave = true, ghost = false, hole = false, agree = true, detail = true;
   bool          beside = true, beyond = true;
   unsigned long before;
   char          msg[160];

   rc.x = 0; rc.y = 0; rc.w = RW0; rc.h = RH;
   fill_lw(lw, RW0);
   Deinterlacer_Init(&d);
   Deinterlacer_SetType(&d, DEINT_ADAPTIVE);
   Deinterlacer_Reserve(&d, RW0 * N, MAX_H, N);

   before = allocs;
   /* A still picture. */
   for (n = 0; n < 8; n++)
   {
      rows_draw(s, N, (n & 1) != 0, -1, -1);
      Deinterlacer_ProcessRows(&d, s, &rc, lw, (n & 1) != 0, N);
      hash_frame(s, &rc);
      if (n >= 3)
         for (line = 0; line < RH; line++)
            for (r = 0; r < N; r++)
               for (x = 0; x < RW0 * N; x++)
                  if (rows_px(s, N, line, r, x) != rows_scene(x, line, r, N, -1, -1))
                     weave = false;
   }
   sprintf(msg, "adaptive, lines of %d rows: a still picture comes out whole (weave)", (int)N);
   CHECK(weave, msg);

   /* A bar 4 original pixels wide, moving 3 a field. */
   for (n = 8; n < 24; n++)
   {
      const bool    field = (n & 1) != 0;
      const int32_t bar_x = 20 + 3 * n;

      rows_draw(s, N, field, bar_x, -1);
      Deinterlacer_ProcessRows(&d, s, &rc, lw, field, N);
      hash_frame(s, &rc);
      if (n < 11)
         continue;
      for (line = !field; line < RH; line += 2)
      {
         for (x = 0; x < RW0 * N; x++)
         {
            const int32_t ox = x / N;
            const bool in_bar = ox >= bar_x && ox < bar_x + 4;
            int from_p = 0, from_q = 0;
            for (r = 0; r < N; r++)
            {
               const uint32_t v = rows_px(s, N, line, r, x);
               const uint32_t p = rows_scene(x, line, r, N, bar_x - 3, -1);
               const uint32_t qv = rows_moving(s, N, line, r, x);
               if (!in_bar && v == WHITE)
                  ghost = true;
               if (in_bar && v != WHITE)
                  hole = true;
               if (p != qv)
               {
                  from_p += (v == p);
                  from_q += (v == qv);
               }
            }
            /* Every row from the same line. */
            if (from_p && from_q)
               agree = false;
            if ((ox >= bar_x + 4 + 2 || ox < bar_x - 3 * 3 - 2))
               for (r = 0; r < N; r++)
                  if (rows_px(s, N, line, r, x) != rows_scene(x, line, r, N, bar_x, -1))
                     detail = false;
         }
      }
   }
   sprintf(msg, "adaptive, lines of %d rows: the previous field's bar doesn't show (no combing)", (int)N);
   CHECK(!ghost, msg);
   sprintf(msg, "adaptive, lines of %d rows: no background shows through the moving bar", (int)N);
   CHECK(!hole, msg);
   sprintf(msg, "adaptive, lines of %d rows: a line's rows agree on what moves", (int)N);
   CHECK(agree, msg);
   sprintf(msg, "adaptive, lines of %d rows: the still background keeps every row", (int)N);
   CHECK(detail, msg);

   /* A dot appearing on a still picture: one original pixel to each side
    * moves (is interpolated), and no more. */
   for (n = 24; n < 30; n++)
   {
      rows_draw(s, N, (n & 1) != 0, -1, -1);
      Deinterlacer_ProcessRows(&d, s, &rc, lw, (n & 1) != 0, N);
   }
   rows_draw(s, N, false, -1, 50);
   Deinterlacer_ProcessRows(&d, s, &rc, lw, false, N);
   hash_frame(s, &rc);
   for (line = 1; line < RH; line += 2)
      for (r = 0; r < N; r++)
      {
         for (x = 49 * N; x < 52 * N; x++)
            if (rows_px(s, N, line, r, x) != rows_moving(s, N, line, r, x))
               beside = false;
         if (rows_px(s, N, line, r, 49 * N - 1) != rows_scene(49 * N - 1, line, r, N, -1, -1)
               || rows_px(s, N, line, r, 52 * N) != rows_scene(52 * N, line, r, N, -1, -1))
            beyond = false;
      }
   sprintf(msg, "adaptive, lines of %d rows: one original pixel beside a change moves", (int)N);
   CHECK(beside, msg);
   sprintf(msg, "adaptive, lines of %d rows: the pixel after that doesn't", (int)N);
   CHECK(beyond, msg);

   /* A bar in the first row of each line only, moving: a change in one
    * row of a line moves the whole line. */
   thin_bar = true;
   ghost = false;
   for (n = 30; n < 40; n++)
   {
      const bool    field = (n & 1) != 0;
      const int32_t bar_x = 20 + 3 * n;

      rows_draw(s, N, field, bar_x, -1);
      Deinterlacer_ProcessRows(&d, s, &rc, lw, field, N);
      hash_frame(s, &rc);
      if (n < 33)
         continue;
      for (line = !field; line < RH; line += 2)
         for (x = 0; x < RW0 * N; x++)
            if ((x / N < bar_x || x / N >= bar_x + 4) && rows_px(s, N, line, 0, x) == WHITE)
               ghost = true;
   }
   thin_bar = false;
   sprintf(msg, "adaptive, lines of %d rows: a change in one row of a line moves the line (no combing)", (int)N);
   CHECK(!ghost, msg);

   /* A dot appearing in one line of the current field only: both lines
    * next to it move (at 1x only a line between two changed ones does). */
   for (n = 40; n < 46; n++)
   {
      rows_draw(s, N, (n & 1) != 0, -1, -1);
      Deinterlacer_ProcessRows(&d, s, &rc, lw, (n & 1) != 0, N);
   }
   rows_draw(s, N, false, -1, -1);
   for (r = 0; r < N; r++)
      for (x = 60 * N; x < 61 * N; x++)
         s->pixels[(size_t)(20 * N + r) * s->pitchinpix + x] = 0;
   Deinterlacer_ProcessRows(&d, s, &rc, lw, false, N);
   hash_frame(s, &rc);
   beside = true;
   for (r = 0; r < N; r++)
      if (rows_px(s, N, 19, r, 60 * N) != rows_moving(s, N, 19, r, 60 * N)
            || rows_px(s, N, 21, r, 60 * N) != rows_moving(s, N, 21, r, 60 * N)
            || rows_px(s, N, 19, r, 60 * N) == rows_scene(60 * N, 19, r, N, -1, -1))
         beside = false;
   sprintf(msg, "adaptive, lines of %d rows: a change in one neighbouring line moves the line between", (int)N);
   CHECK(beside, msg);

   sprintf(msg, "adaptive, lines of %d rows: ProcessRows allocates nothing", (int)N);
   CHECK(allocs == before, msg);

   Deinterlacer_Cleanup(&d);
   free_surface(s);
}

/* One sub-row's deinterlacer at output scale @scale: rows 704 x scale wide,
 * 576 lines (the libretro core gives it a view of every scale-th row). */
static void test_fastmad_wide(int32_t scale)
{
   const int32_t w = 704 * scale, h = 576;
   Deinterlacer  d;
   MDFN_Surface *s = new_surface(w, h);
   MDFN_Rect     r;
   int32_t       lw[MAX_H];
   int32_t       n, y, x;
   unsigned long changed = 0;
   uint32_t     *frame = (uint32_t *)malloc((size_t)w * h * 4);
   char          msg[160];

   r.x = 0; r.y = 0; r.w = w; r.h = h;
   fill_lw(lw, w);
   Deinterlacer_Init(&d);
   Deinterlacer_SetType(&d, DEINT_FASTMAD);
   Deinterlacer_Reserve(&d, w, MAX_H, 1);

   for (n = 0; n < 12; n++)
   {
      const bool field = (n & 1) != 0;
      draw_field(s, &r, lw, field, 64 + 24 * n, 0x00FFFFFFu);
      if (n < 8)
      {
         Deinterlacer_Process(&d, s, &r, lw, field);
         continue;
      }
      /* Weave would leave the lines in between as they are. */
      memcpy(frame, s->pixels, (size_t)w * h * 4);
      Deinterlacer_Process(&d, s, &r, lw, field);
      for (y = !field; y < h; y += 2)
         for (x = 0; x < w; x++)
            if (frame[(size_t)y * w + x] != row_of(s, &r, y)[x])
               changed++;
      hash_frame(s, &r);
   }
   sprintf(msg, "fastmad %dx%d (scale %d): moving lines are reconstructed", (int)w, (int)h, (int)scale);
   CHECK(changed > 0, msg);

   free(frame);
   Deinterlacer_Cleanup(&d);
   free_surface(s);
}

int main(void)
{
#if MAD_HAVE_SSE2
   printf("deinterlacer_test (SSE2)\n");
#else
   printf("deinterlacer_test (plain C)\n");
#endif
   test_still(352, 480);
   test_still(704 * 8, 480);
   test_moving(352, 480);
   test_moving(704 * 3, 480);
   test_widen();
   test_rows(2);
   test_rows(4);
   test_rows(3);
   test_no_alloc(DEINT_ADAPTIVE, "adaptive");
   test_no_alloc(DEINT_FASTMAD, "fastmad");
   test_fastmad_wide(3);
   test_fastmad_wide(8);

   printf("hash %08lx\n", (unsigned long)hash);
   if (fails)
   {
      printf("%d check(s) failed\n", fails);
      return 1;
   }
   printf("all passed\n");
   return 0;
}
