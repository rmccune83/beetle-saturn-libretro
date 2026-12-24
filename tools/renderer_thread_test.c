/* Exercise the actual renderer queue with a deliberately tiny capacity.
 * Include the implementation to inspect its private VRAM after draining;
 * link the other core objects, excluding vdp2_render.o.
 *
 * Built with -DHAVE_VDP1_HWR as well, for several rendering threads (the
 * GPU renderer itself is stubbed, so no object of it is needed): the rounds
 * go through 1 to 8 of them, each of which has to end up with all of the
 * writes, and lines may be drawn by any, but each by one. */
#define WQ_SIZE 64u
#include "../mednafen/ss/vdp2_render.c"
#include <stdio.h>
#include <features/features_cpu.h>
#ifdef HAVE_VDP1_HWR
static const unsigned thread_counts[] = { 1, 2, 3, 4, 8, 0 };
#define SCALE 2
bool VDP1_HWR_Active;
unsigned VDP1_HWR_OutScale(void) { return SCALE; }
const uint16_t *VDP1_HWR_DisplayRows(uint32_t seq, unsigned line, unsigned *scale, size_t *pitch, size_t *mask_offs) { return NULL; }
#else
static const unsigned thread_counts[] = { 1, 1, 1, 1 };
#define SCALE 1
#endif

static void drain(void)
{
#ifdef WANT_THREADING
   /* Queued commands do not wake the renderer on their own; every wait
    * for it has to. */
   DrainQueue();
#endif
}

/* Is the word at i this, in every thread's VRAM? */
static bool vram_is(unsigned i, uint16_t want)
{
   unsigned n;
   for (n = 0; n < LineThreads; n++)
   {
      const struct LineRenderer *const lr = Cons[n].lr;
      if (VRAM[i] != want) return false;
   }
   return true;
}
int main(void)
{
   unsigned round, i;
   int64_t start = cpu_features_get_time_usec();
   uint16_t words[512];
   for (round = 0; round < sizeof(thread_counts) / sizeof(thread_counts[0]); round++)
   {
      if (!VDP2REND_Init(false, 0)) return 1;
      {
         struct MDFNGI gi;
         memset(&gi, 0, sizeof(gi));
         VDP2REND_SetGetVideoParams(&gi, true, 0, 239, true, false, true, thread_counts[round]);
         if (thread_counts[round] ? LineThreads != thread_counts[round] : (LineThreads < 1 || LineThreads > 4)) return 8;
      }
      for (i = 0; i < 200000; i++)
         VDP2REND_Write16_DB((i & 0x3fff) * 2, (uint16_t)i);
      drain();
      for (i = 0; i < 0x4000; i++)
      {
         unsigned last = i + ((199999 - i) / 0x4000) * 0x4000;
         if (!vram_is(i, (uint16_t)last)) return 2;
      }
      for (i = 0; i < 5000; i++)
      {
         unsigned j;
         for (j = 0; j < 512; j++) words[j] = (uint16_t)(i + j);
         VDP2REND_WriteBurst16_DB(0, 512, 1, words);
      }
      drain();
      for (i = 0; i < 512; i++)
         if (!vram_is(i, (uint16_t)(4999 + i))) return 3;
      VDP2REND_Write8_DB(0, 0x1200);
      VDP2REND_Write8_DB(1, 0x0034);
      drain();
      if (!vram_is(0, 0x1234)) return 4;
      /* State serialization requires the same full queue drain. */
      {
         StateMem sm;
         uint16_t rr[256], cr[2048], vr[0x40000];
         memset(&sm, 0, sizeof(sm));
         VDP2REND_Write16_DB(0, 0xbeef);
         VDP2REND_StateAction(&sm, 0, false, rr, cr, vr);
         if (!vram_is(0, 0xbeef) || LeastPopCount() != Prod.PushLocal) return 5;
         free(sm.data);
      }
      /* Actual DRAW_LINE completion and EndFrame synchronization. */
      {
         EmulateSpecStruct spec;
         MDFN_Surface *surface = MDFN_Surface_New(704 * SCALE, 576 * SCALE, 704 * SCALE);
         int32_t widths[576];
         if (!surface) return 6;
         memset(&spec, 0, sizeof(spec));
         memset(widths, 0, sizeof(widths));
         spec.surface = surface;
         spec.LineWidths = widths;
         VDP2REND_Reset(true);
         for (i = 0; i < 200; i++)
         {
            unsigned line;
            VDP2REND_StartFrame(&spec, false, -1);
            for (line = 0; line < 240; line++)
            {
               /* The back screen's colour, other on every line and frame. */
               VDP2REND_Write16_DB(0, (uint16_t)((line * 131 + i * 7) & 0x7FFF));
               VDP2REND_DrawLine(line, line, false);
            }
            VDP2REND_EndFrame();
            if (VDP2_ATOMIC_LOAD_ACQ(DrawFinishCount) != Prod.DrawPushLocal) return 7;
            for (line = 0; line < 240 * SCALE; line++)
            {
               const uint32_t rgb = rgb15_to_rgb24((uint16_t)(((line / SCALE) * 131 + i * 7) & 0x7FFF));
               const uint32_t *row = MDFN_Surface_Line(surface, line, SpillRow);
               if (row[160 * SCALE] != MAKECOLOR((uint8_t)rgb, (uint8_t)(rgb >> 8), (uint8_t)(rgb >> 16), 0)) return 9;
            }
         }
         MDFN_Surface_Delete(surface);
      }
      /* Drain while sleeping, followed by shutdown with queued work. */
      retro_sleep(2);
      for (i = 0; i < 1000; i++) VDP2REND_Write16_DB(0, i);
      VDP2REND_Kill();
      VDP2REND_Kill();
   }
   printf("Renderer PASS: tiny queue back-pressure, 200k writes and 5k bursts a round, lines, state drain and restart%s; %.3f s\n",
         SCALE > 1 ? ", with 1 to 8 threads" : "",
         (cpu_features_get_time_usec() - start) / 1000000.0);
   return 0;
}
