#version 330 core
uniform usampler2D uFB;
uniform int uScale;
uniform int uFill;
uniform int uMask;
uniform int uEpoch;
#ifdef PACKED
// Output copy for display: two words per texel, read back as bytes(GL_BGRA order), which drivers handle fastest.
layout(location = 0) out vec4 oPacked;
#else
layout(location = 0) out uvec4 oOut;
#endif
const int MAX_SCALE = 8;	// Largest "ss.vdp1.scale".

//
// 0 for a pixel not drawn by the GPU since the framebuffer's epoch began, else 1 + the number of the primitive that
// drew it last(primitives are numbered in drawing order).
//
uint key(ivec2 p, ivec2 sz, out bool mesh, out bool marea)
{
 mesh = false;
 marea = false;

 if(p.x < 0 || p.y < 0 || p.x >= sz.x || p.y >= sz.y)
  return 0u;

 uvec4 t = texelFetch(uFB, p, 0);

 if((t.g & 0x80u) == 0u || t.a != uint(uEpoch))
  return 0u;

 mesh = (t.g & 0x20u) != 0u;
 marea = (t.g & 0x100u) != 0u;

 return t.b + 1u;
}

//
// uFill == 2("ss.vdp1.subpixel"): with the vertices where the game calculated them, primitives that share vertices meet
// exactly, and what's narrower than an original pixel but was drawn is really that narrow, so nothing is filled there(it
// would eat into the edges).  What's left are holes where a game left a polygon out because it had no height or width in
// whole pixels; most games don't draw anything else there.  Those are filled, by the same rules as below.
//
uvec4 FillUndrawn(ivec2 f, uvec4 c)
{
 ivec2 sz = textureSize(uFB, 0);
 bool m, ma;

 if(key(f, sz, m, ma) != 0u)
  return c;

 bool hole = (((f.x / uScale) ^ (f.y / uScale)) & 1) != 0;
 ivec2 src = f;
 int best_len = uScale;

 for(int axis = 0; axis < 2; axis++)
 {
  ivec2 d = (axis == 0) ? ivec2(1, 0) : ivec2(0, 1);
  uint a = 0u, b = 0u;
  bool ha = false, hb = false;
  int l = 0, r = 0;

  for(int i = 1; i < MAX_SCALE; i++)
  {
   if(a == 0u)
   {
    a = key(f - d * i, sz, m, ma);
    ha = (hole && m) || ma;
    l = i;
   }

   if(b == 0u)
   {
    b = key(f + d * i, sz, m, ma);
    hb = hole && m;
    r = i;
   }
  }

  int len = l + r - 1;

  if(a != 0u && b != 0u && a != b && !ha && !hb && len < best_len)
  {
   best_len = len;
   src = f - d * l;
  }
 }

 if(src != f)
 {
  c = texelFetch(uFB, src, 0);
  c.g = 2u;
 }

 return c;
}

//
// A run of pixels narrower than one original pixel(horizontally or vertically) is a gap if the pixels on both sides of
// it were drawn by two different primitives, both drawn later than anything in the run(or the run was never drawn).
// That's where edges that only meet after rounding to whole original pixels(T-junctions) fall apart at the higher
// resolution, letting whatever was drawn earlier, or nothing, show through.  Runs bounded by the same primitive on
// both sides are left alone: a single primitive leaves no gaps of its own, so those are transparent texels or mesh.
// Of the runs a pixel belongs to, the one bounded by the latest-drawn pair is used, and the pixel takes the value of
// the pixel to the left of(or above) it.
//
// Mesh holes are whole original pixels, and the enlarged edges of other primitives cut through them; what's left of a
// hole beside a mesh primitive's pixel looks like a gap between two primitives, but the mesh primitive never draws
// there.  So in a hole(odd original pixel), runs bounded by a pixel of a mesh primitive aren't filled.
//
// Nor is anything filled from a pixel marked for the VDP2 renderer to mix as a mesh(CAT_MESHAREA): the copy wouldn't
// be marked(see MeshArea()), and would show the mesh's color as is.
//
uvec4 OutPix(ivec2 f)
{
 uvec4 c = texelFetch(uFB, f, 0);

 if(uFill == 2)
  return FillUndrawn(f, c);

 if(uFill != 0)
 {
  ivec2 sz = textureSize(uFB, 0);
  bool mf, af;
  uint kf = key(f, sz, mf, af);
  bool hole = (((f.x / uScale) ^ (f.y / uScale)) & 1) != 0;
  ivec2 src = f;
  uint best_min = 0u;
  int best_len = uScale;

  // Loop bounds are constants(MAX_SCALE) so the compiler can unroll the loops and keep the arrays in registers.
  for(int axis = 0; axis < 2; axis++)
  {
   ivec2 d = (axis == 0) ? ivec2(1, 0) : ivec2(0, 1);
   uint kl[MAX_SCALE], kr[MAX_SCALE], ml[MAX_SCALE], mr[MAX_SCALE];	// Keys at distance i, and the largest key strictly between there and f(f included).
   bool hl[MAX_SCALE], hr[MAX_SCALE];	// Key at distance i is a mesh primitive's, and f is in a hole(or on the left, to be mixed by VDP2).
   uint mL = kf;
   uint mR = kf;

   for(int i = 1; i < MAX_SCALE; i++)
   {
    kl[i] = 0u;
    kr[i] = 0u;
    hl[i] = false;
    hr[i] = false;
    ml[i] = mL;
    mr[i] = mR;

    if(i < uScale)
    {
     bool m, ma;

     kl[i] = key(f - d * i, sz, m, ma);
     hl[i] = (hole && m) || ma;
     kr[i] = key(f + d * i, sz, m, ma);
     hr[i] = hole && m;
     mL = max(mL, kl[i]);
     mR = max(mR, kr[i]);
    }
   }

   // Nothing later than f within reach on one side: no run to fill along this axis.
   if(mL == kf || mR == kf)
    continue;

   for(int l = 1; l < MAX_SCALE; l++)
   {
    for(int r = 1; (l + r) <= MAX_SCALE; r++)
    {
     uint a = kl[l];
     uint b = kr[r];
     uint lo = min(a, b);
     int len = l + r - 1;

     if(len < uScale && a != b && !hl[l] && !hr[r] && max(ml[l], mr[r]) < lo && (lo > best_min || (lo == best_min && len < best_len)))
     {
      best_min = lo;
      best_len = len;
      src = f - d * l;
     }
    }
   }
  }

  if(best_min != 0u)
  {
   c = texelFetch(uFB, src, 0);
   c.g = 2u;
  }
 }

 return c;
}

#ifdef SPRITE_FILTER
ivec2 fpix;	// Current original pixel.
uint fcat;	// Its category.

// An original pixel is a block of uScale x uScale pixels.  The one in the middle stands for it; at the edges of polygons
// and such, where the block isn't of one piece, that's most likely what the original pixel would have been.
uvec4 FTexel(ivec2 o)
{
 return texelFetch(uFB, clamp(fpix + o, ivec2(0), textureSize(uFB, 0) / uScale - 1) * uScale + uScale / 2, 0);
}

uint FWord(ivec2 o)
{
 return FTexel(o).r;
}

// Only the edges of(and in) sprites made of blocks, and none that a mesh is involved in.
bool FAllowed(ivec2 o)
{
 uint c = FTexel(o).g;

 return (c & 0x120u) == 0u && ((c | fcat) & 0x200u) != 0u;
}

// c: what OutPix() returned for f.
uvec4 FilterPix(ivec2 f, uvec4 c)
{
 fpix = f / uScale;

 uvec4 t = FTexel(ivec2(0));

 // Leave it alone if it was filled in, is part of a mesh, or wasn't drawn by what the middle of the block was drawn by.
 if(c.g == 2u || ((c.g | t.g) & 0x120u) != 0u || c.b != t.b || c.a != t.a)
  return c;

 fcat = t.g;

 ivec2 o = EdgeFilter((vec2(f - fpix * uScale) + 0.5) / float(uScale));

 return (o != ivec2(0)) ? FTexel(o) : c;
}
#endif

#ifdef PACKED
//
// "ss.vdp1.mesh_blend": each row of the output copy is followed by a bitmap of the pixels to be mixed as a mesh by the
// VDP2 renderer(CAT_MESHAREA), 16 pixels per word, starting with the lowest bit.  The bits are those of the pixels as
// drawn, not as filled in by OutPix(): working that out costs as much as the rest of the output pass, and gaps are
// next to never filled inside a mesh(a mesh primitive's own pixels have no gaps, and runs in its holes that border
// its pixels aren't filled).
//
const int MASK_X = 176 * uScale;	// First texel of the bitmap.

bool MeshArea(ivec2 f)
{
 return (texelFetch(uFB, f, 0).g & 0x100u) != 0u;
}

uint MaskWord(int y, int n)
{
 uint r = 0u;

 for(int b = 0; b < 16; b++)
 {
  if(MeshArea(ivec2(n * 16 + b, y)))
   r |= 1u << b;
 }

 return r;
}
#endif

void main()
{
 ivec2 p = ivec2(gl_FragCoord.xy);
#ifdef PACKED
 uint w0, w1;

 if(uMask != 0 && p.x >= MASK_X)
 {
  w0 = MaskWord(p.y, (p.x - MASK_X) * 2 + 0);
  w1 = MaskWord(p.y, (p.x - MASK_X) * 2 + 1);
 }
 else
 {
#ifdef SPRITE_FILTER
  ivec2 f0 = ivec2(p.x * 2 + 0, p.y);
  ivec2 f1 = ivec2(p.x * 2 + 1, p.y);

  w0 = FilterPix(f0, OutPix(f0)).r;
  w1 = FilterPix(f1, OutPix(f1)).r;
#else
  w0 = OutPix(ivec2(p.x * 2 + 0, p.y)).r;
  w1 = OutPix(ivec2(p.x * 2 + 1, p.y)).r;
#endif
 }

 // Memory order of GL_BGRA: B, G, R, A = low and high byte of w0, low and high byte of w1.
 oPacked = vec4(float(w1 & 0xFFu), float(w0 >> 8), float(w0 & 0xFFu), float(w1 >> 8)) * (1.0 / 255.0);
#else
#ifdef SPRITE_FILTER
 oOut = FilterPix(p, OutPix(p));
#else
 oOut = OutPix(p);
#endif
#endif
}
