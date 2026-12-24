#version 330 core
uniform usampler2D uVRAM;
uniform usampler2D uBg;
uniform usampler2D uCLUT;
uniform int uScale;
uniform int uEpoch;
uniform int uMeshBlend;
flat in ivec4 vP;
flat in ivec4 vL;
flat in ivec4 vL2;
flat in ivec4 vT;
flat in ivec4 vM;
flat in ivec4 vC;
flat in ivec4 vU;
flat in ivec3 vGs;
flat in ivec3 vGi;
flat in ivec3 vGinc;
flat in ivec3 vGadj;
flat in ivec3 vGe0;
flat in int vSerial;
#ifdef SPRITE_FILTER
flat in ivec4 vF;
#endif
// Framebuffer word, category of the primitive, number of the line within the pass(for debugging), and epoch.  These go into
// one render target on purpose: with separate targets, an Intel driver was seen to end up with the value of one line
// in one target and of another line in the other target, where two consecutive lines drew the same pixel.
layout(location = 0) out uvec4 oOut;

int vram(int a)
{
 a &= 0x3FFFF;
 return int(texelFetch(uVRAM, ivec2(a & 511, a >> 9), 0).r);
}

// Number of steps along the minor axis taken by the time pixel k(1-based) of the line is plotted; see DrawLine().
int msteps(int k)
{
 if(vL.y == 0)
  return 0;

 int e = vL.w + (k - 1) * 2 * vL.z;

 return (e < 0) ? 0 : (e / max(2 * vL.y, 1) + 1);
}

int gapply(int pix, int g)
{
 int r = clamp((pix & 31) + (g & 31) - 16, 0, 31);
 int gr = clamp(((pix >> 5) & 31) + ((g >> 5) & 31) - 16, 0, 31);
 int b = clamp(((pix >> 10) & 31) + ((g >> 10) & 31) - 16, 0, 31);

 return (pix & 0x8000) | r | (gr << 5) | (b << 10);
}

#ifdef SPRITE_FILTER
int fcol;	// Column of the current texel(its row is vF.z).

bool FAllowed(ivec2 o)
{
 return true;
}

// Same as in main(), except that end codes don't end anything(sprites where they would aren't filtered).
uint FWord(ivec2 o)
{
 int cm = (vM.x >> 3) & 7;
 bool ecd = (vM.x & 0x80) != 0;
 bool spd = (vM.x & 0x40) != 0;
 int t = clamp(fcol + o.x, 0, vF.x - 1);
 int base = vL2.w + (clamp(vF.z + o.y, 0, vF.y - 1) - vF.z) * (vF.x >> ((cm <= 1) ? 2 : ((cm <= 4) ? 1 : 0)));
 int c;

 if(cm <= 1)
 {
  c = (vram(base + (t >> 2)) >> (((t & 3) ^ 3) << 2)) & 0xF;

  if((!ecd && c == 0xF) || (!spd && c == 0))
   return FNOTHING;

  return (cm == 0) ? uint(c | (vM.y & 0xFFF0)) : texelFetch(uCLUT, ivec2(c, vM.y), 0).r;
 }
 else if(cm <= 4)
 {
  int m = (cm == 2) ? 0x3F : ((cm == 3) ? 0x7F : 0xFF);

  c = (vram(base + (t >> 1)) >> (((t & 1) ^ 1) << 3)) & 0xFF;

  if((!ecd && c == 0xFF) || (!spd && c == 0))
   return FNOTHING;

  return uint((c & m) | (vM.y & 0xFFFF & ~m));
 }

 c = vram(base + t);

 return ((!ecd && (c & 0xC000) == 0x4000) || (!spd && c < 0x4000)) ? FNOTHING : uint(c);
}
#endif

void main()
{
 ivec2 f = ivec2(gl_FragCoord.xy);
 bool xmaj = (vL.x != 0);
 int a = xmaj ? f.x : f.y;
 int b = xmaj ? f.y : f.x;
 int a0 = xmaj ? vP.x : vP.y;
 int b0 = xmaj ? vP.y : vP.x;
 int km = (a - a0) * vL2.x + 1;
 int k = 0;
 //
 // Which pixel of the line is this, if any?
 //
 if(km >= 1 && km <= (vL.y + 1) && b == (b0 + vL2.y * msteps(km)))
  k = km;
 else if(vL2.z == 1)
 {
  if(km >= 2 && km <= (vL.y + 1))
  {
   int s1 = msteps(km - 1);

   if(msteps(km) > s1 && b == (b0 + vL2.y * s1))
    k = km;
  }
 }
 else if(vL2.z == 2)
 {
  int kk = km + 1;

  if(kk >= 2 && kk <= (vL.y + 1))
  {
   int s2 = msteps(kk);

   if(s2 > msteps(kk - 1) && b == (b0 + vL2.y * s2))
    k = kk;
  }
 }

 if(k == 0)
  discard;
 //
 // Clipping and mesh
 //
 int mode = vM.x;
 {
  bool in_s = (f.x <= vC.x && f.y <= vC.y);
  bool in_u = (f.x >= vU.x && f.x <= vU.z && f.y >= vU.y && f.y <= vU.w);

  if((mode & 0x400) != 0)
  {
   if((mode & 0x200) == 0)
   {
    if(!(in_s && in_u))
     discard;
   }
   else if(!in_s || in_u)
    discard;
  }
  else if(!in_s)
   discard;
 }

 bool hole = (mode & 0x100) != 0 && (((f.x / uScale) ^ (f.y / uScale)) & 1) != 0;
 bool mblend = uMeshBlend != 0 && (mode & 0x8100) == 0x100;	// See the end.

 if(hole && !mblend)
  discard;
 //
 // Texel; see TexFetch().
 //
 int pix = vM.y;

 if((vP.z & 2) != 0)
 {
  int n = 0;
  {
   int e = vT.z + (k - 1) * vT.w;

   if(vM.z > 0 && e >= 0)
    n = e / max(vM.z, 1) + 1;
  }

  if(n >= vM.w)	// Line ended at the second end code.
   discard;

  int t = vT.x + vT.y * n;
  int base = vL2.w;
  int color = vM.y;
  int cm = (mode >> 3) & 7;
  bool ecd = (mode & 0x80) != 0;
  bool spd = (mode & 0x40) != 0;
  int rtd;

#ifdef SPRITE_FILTER
  if(vF.x != 0)
  {
   // How far it is from the step to this texel to the step to the next one.
   float u = (vM.z > 0) ? clamp(float(vT.z + (k - 1) * vT.w + vM.z) / float(vM.z) - float(n), 0.0, 1.0) : 0.5;

   fcol = t;

   ivec2 o = EdgeFilter(vec2((vT.y >= 0) ? u : (1.0 - u), float(vF.w) / 256.0));

   t += o.x;
   base += o.y * (vF.x >> ((cm <= 1) ? 2 : ((cm <= 4) ? 1 : 0)));
  }
#endif

  if(cm <= 1)
  {
   rtd = (vram(base + (t >> 2)) >> (((t & 3) ^ 3) << 2)) & 0xF;

   if(!ecd && rtd == 0xF)
    discard;

   if(!spd && rtd == 0)
    discard;

   if(cm == 0)
    pix = rtd | (color & 0xFFF0);
   else
    pix = int(texelFetch(uCLUT, ivec2(rtd, color), 0).r);
  }
  else if(cm <= 4)
  {
   rtd = (vram(base + (t >> 1)) >> (((t & 1) ^ 1) << 3)) & 0xFF;

   if(!ecd && rtd == 0xFF)
    discard;

   if(!spd && rtd == 0)
    discard;

   if(cm == 2)
    pix = (rtd & 0x3F) | (color & 0xFFC0);
   else if(cm == 3)
    pix = (rtd & 0x7F) | (color & 0xFF80);
   else
    pix = rtd | (color & 0xFF00);
  }
  else
  {
   rtd = (cm >= 6) ? vram(0) : vram(base + t);

   if(!ecd && (rtd & 0xC000) == 0x4000)
    discard;

   if(!spd && rtd < 0x4000)
    discard;

   pix = rtd;
  }
 }
 //
 // Gouraud value at this pixel; see GourauderTheTerrible::Step().
 //
 bool gouraud = ((mode & 0x8004) == 0x4);
 int g = vC.z;

 if(gouraud)
 {
  int m = k - 1;

  for(int c = 0; c < 3; c++)
  {
   int cnt = m * vGi[c];
   int num = m * vGinc[c] - vGe0[c];

   if(vGadj[c] > 0 && num > 0)
    cnt += vGs[c] * ((num - 1) / max(vGadj[c], 1) + 1);

   g += cnt * (1 << (c * 5));
  }
 }
 //
 // Color calculation; see PlotPixel().
 //
 if((mode & 0x8000) != 0)
  pix = int(texelFetch(uBg, f, 0).r) | 0x8000;
 else
 {
  bool half_bg = (mode & 0x1) != 0;
  bool half_fg = (mode & 0x2) != 0;

  if(half_bg)
  {
   int bg = int(texelFetch(uBg, f, 0).r);

   if((bg & 0x8000) != 0)
   {
    if(half_fg)
    {
     if(gouraud)
      pix = gapply(pix, g);

     pix = ((pix + bg) - ((pix ^ bg) & 0x8421)) >> 1;
    }
    else
     pix = gouraud ? 0 : (((bg & 0x7BDE) >> 1) | (bg & 0x8000));
   }
   else
   {
    if(half_fg)
    {
     if(gouraud)
      pix = gapply(pix, g);
    }
    else
     pix = gouraud ? 0 : bg;
   }
  }
  else
  {
   if(gouraud)
    pix = gapply(pix, g);

   if(half_fg)
    pix = ((pix & 0x7BDE) >> 1) | (pix & 0x8000);
  }
 }

 int cat = vP.w;
 //
 // "ss.vdp1.mesh_blend": instead of drawing every other original pixel, every pixel is drawn as the average of what the
 // mesh would leave there(the pixel as drawn, or what was under it).  uBg holds the framebuffer as it was before the
 // primitive, so pixels drawn more than once aren't mixed again.  Mixed pixels aren't marked as mesh, so the output
 // pass fills gaps next to them as usual.
 //
 // Only RGB colors can be mixed here.  Otherwise(palette colors, or nothing under the mesh but the VDP2's layers) the
 // mesh is drawn as usual, and its pixels and its holes(written back unchanged) are marked(CAT_MESHAREA) for the VDP2
 // renderer to mix: each original pixel with the one beside it, which is the other half of the mesh.
 //
 if(mblend)
 {
  uvec4 bgt = texelFetch(uBg, f, 0);
  int bg = int(bgt.r);

  if((pix & 0x8000) != 0 && (bg & 0x8000) != 0)
  {
   pix = ((pix + bg) - ((pix ^ bg) & 0x8421)) >> 1;
   cat &= ~0x20;
  }
  else if(hole)
  {
   oOut = uvec4(bgt.r, bgt.g | 0x100u, bgt.b, bgt.a);
   return;
  }
  else
   cat |= 0x100;
 }

 oOut = uvec4(uint(pix & 0xFFFF), uint(cat), uint(vSerial & 0xFFFF), uint(uEpoch));
}
