#version 330 core
uniform usampler2D uVRAM;
uniform int uScale;
uniform int uEpoch;
flat in vec4 vV0;
flat in vec4 vV1;
flat in vec4 vQ0;
flat in vec4 vQ1;
flat in ivec4 vG;
flat in ivec4 vM;
flat in ivec4 vT;
flat in ivec4 vU;
flat in ivec4 vS;
layout(location = 0) out uvec4 oOut;

int vram(int a)
{
 a &= 0x3FFFF;
 return int(texelFetch(uVRAM, ivec2(a & 511, a >> 9), 0).r);
}

float cr(vec2 a, vec2 b)
{
 return a.x * b.y - a.y * b.x;
}

// Which of the steps 0 through d the VDP1 is on at position 'pos'(0 to len - 1, fractional) of 'len' pixels; see
// VileTex::Setup() and PreStep().  At whole positions it's what they give(for a forward direction).
int vstep(float pos, float len, int d)
{
 if(d <= 0)
  return 0;

 float fd = float(d);
 int n;

 if(len > fd)	// More pixels than steps
  n = int(floor(pos * fd / (len - 1.0) + (len - 2.0) / (2.0 * (len - 1.0))));
 else
  n = int(floor((pos + 0.5) * (fd + 1.0) / len));

 return clamp(n, 0, d);
}

#ifdef SPRITE_FILTER
// How far into step n(what vstep() returned for the same arguments) that is, 0 to 1.
float vstepf(float pos, float len, int d, int n)
{
 if(d <= 0)
  return 0.5;

 float fd = float(d);
 float x = (len > fd) ? (pos * fd / (len - 1.0) + (len - 2.0) / (2.0 * (len - 1.0))) : ((pos + 0.5) * (fd + 1.0) / len);

 return clamp(x - float(n), 0.0, 1.0);
}

ivec2 ftexel;	// Column and row of the current texel.

bool FAllowed(ivec2 o)
{
 return true;
}

// Same as in main().
uint FWord(ivec2 o)
{
 int cm = (vM.x >> 3) & 7;
 bool ecd = (vM.x & 0x80) != 0;
 bool spd = (vM.x & 0x40) != 0;
 int t = clamp(ftexel.x + o.x, 0, vT.y - 1);
 int base = vT.x + clamp(ftexel.y + o.y, 0, vT.z - 1) * (vT.y >> ((cm <= 1) ? 2 : ((cm <= 4) ? 1 : 0)));
 int c;

 if(cm <= 1)
 {
  c = (vram(base + (t >> 2)) >> (((t & 3) ^ 3) << 2)) & 0xF;

  if((!ecd && c == 0xF) || (!spd && c == 0))
   return FNOTHING;

  return uint((cm == 0) ? (c | (vM.y & 0xFFF0)) : vram(((vM.y & 0xFFFC) << 2) | c));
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

// Gouraud value(one component) at position 'pos' of 'len' pixels, going from g0 to g1.
int gstep(int g0, int g1, float pos, float len)
{
 int n = vstep(pos, len, abs(g1 - g0));

 return (g1 >= g0) ? (g0 + n) : (g0 - n);
}

// Distance from h to the nearest point of the line at position t(clamped to 0...1) between the edges, within the
// quadrilateral; see main().
float invdist(vec2 h, vec2 e, vec2 ef, vec2 g, float t)
{
 t = clamp(t, 0.0, 1.0);

 vec2 ld = e + g * t;
 vec2 ln = h - ef * t;
 float s = clamp(dot(ln, ld) / max(dot(ld, ld), 1.0e-12), 0.0, 1.0);

 return length(ln - ld * s);
}

int gapply(int pix, int g)
{
 int r = clamp((pix & 31) + (g & 31) - 16, 0, 31);
 int gr = clamp(((pix >> 5) & 31) + ((g >> 5) & 31) - 16, 0, 31);
 int b = clamp(((pix >> 10) & 31) + ((g >> 10) & 31) - 16, 0, 31);

 return (pix & 0x8000) | r | (gr << 5) | (b << 10);
}

void main()
{
 ivec2 f = ivec2(gl_FragCoord.xy);
 vec2 q = (vec2(f) + 0.5) / float(uScale) - 0.5;	// Center of this pixel, at the original size.
 //
 // Within half a pixel of the quadrilateral, horizontally and vertically?  (Inside its bounding box made larger by
 // half a pixel, and no further outside each edge than (|n.x| + |n.y|) / 2 for the edge's unit normal n.)
 //
 {
  float hp = ((vT.w & 0x80) != 0) ? (0.5 / float(uScale)) : 0.5;
  vec2 v[4] = vec2[4](vV0.xy, vV0.zw, vV1.xy, vV1.zw);
  vec2 bmin = min(min(v[0], v[1]), min(v[2], v[3])) - hp;
  vec2 bmax = max(max(v[0], v[1]), max(v[2], v[3])) + hp;

  if(any(lessThan(q, bmin)) || any(greaterThan(q, bmax)))
   discard;

  for(int k = 0; k < 4; k++)
  {
   vec2 a = v[k];
   vec2 ed = v[(k + 1) & 3] - a;

   if(cr(ed, q - a) * float(vS.w) < -hp * (abs(ed.x) + abs(ed.y)) - 1.0e-3)
    discard;
  }
 }
 //
 // Clipping and mesh
 //
 int mode = vM.x;
 {
  bool in_s = (f.x <= vS.x && f.y <= vS.y);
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

 if((mode & 0x100) != 0 && (((f.x / uScale) ^ (f.y / uScale)) & 1) != 0)
  discard;
 //
 // Position within the quadrilateral at the original size: s along the lines(from edge A-D to edge B-C), t along the
 // edges(from A-B to D-C).  P(s, t) = A + (B - A)s + (D - A)t + (A - B + C - D)st.
 //
 vec2 a = vQ0.xy;
 vec2 e = vQ0.zw;
 vec2 ef = vQ1.xy;
 vec2 g = vQ1.zw;
 vec2 h = q - a;
 float k2 = cr(g, ef);
 float k1 = cr(e, ef) + cr(h, g);
 float k0 = cr(h, e);
 float t;

 if(abs(k2) <= abs(k1) * 1.0e-6)
  t = (k1 != 0.0) ? (-k0 / k1) : 0.0;
 else
 {
  float w = sqrt(max(k1 * k1 - 4.0 * k0 * k2, 0.0));
  float qq = -0.5 * (k1 + ((k1 >= 0.0) ? w : -w));	// (Without cancellation, for quadrilaterals close to parallelograms)
  float t0 = qq / k2;
  float t1 = (qq != 0.0) ? (k0 / qq) : t0;

  // The root in(or nearer to) 0...1; beside a thin quadrilateral, that's the line whose extension passes through this
  // pixel, as with the extra pixels the VDP1's lines have.  Both can be within(or close to) 0...1 where an edge has no
  // length(a triangle, with two vertices in one place): the line through there is a single point, and that value of
  // t is always a root.  Then it's the root whose point(within the quadrilateral) is nearer to this pixel.
  float o0 = abs(t0 - clamp(t0, 0.0, 1.0));
  float o1 = abs(t1 - clamp(t1, 0.0, 1.0));

  if(max(o0, o1) <= 0.25)
   t = (invdist(h, e, ef, g, t1) < invdist(h, e, ef, g, t0)) ? t1 : t0;
  else
   t = (o1 < o0) ? t1 : t0;
 }

 vec2 ld = e + g * t;	// The line through this pixel.
 vec2 ln = h - ef * t;
 float s = (abs(ld.x) >= abs(ld.y)) ? ((ld.x != 0.0) ? (ln.x / ld.x) : 0.0) : (ln.y / ld.y);
 //
 // Where lines are less than a pixel apart, the VDP1 draws each pixel several times, and the last line(largest t)
 // that reaches it wins, on average half a pixel less half the spacing of the lines further on: move on to that line,
 // at the same position along the major axis.
 //
 {
  float r = abs(cr(ld, ef + g * s)) / max(max(abs(ld.x), abs(ld.y)), 1.0e-6);	// Minor-axis movement per unit of t.
  float sp = min(r / max(float(vS.z), 1.0), 1.0);	// Spacing of the lines.

  t = min(t + (0.5 - 0.5 * sp) / max(r, 1.0e-6), max(t, 1.0));
  ld = e + g * t;
  ln = h - ef * t;
  s = (abs(ld.x) >= abs(ld.y)) ? ((ld.x != 0.0) ? (ln.x / ld.x) : 0.0) : (ln.y / ld.y);
 }
 float len = max(abs(ld.x), abs(ld.y)) + 1.0;	// Pixels in that line.

 s = clamp(s, 0.0, 1.0);
 t = clamp(t, 0.0, 1.0);
 //
 // Texel; see TexFetch().
 //
 int pix = vM.y;

 if((vT.w & 2) != 0)
 {
  int cm = (mode >> 3) & 7;
  int shift = (cm <= 1) ? 2 : ((cm <= 4) ? 1 : 0);
  float rows = float(vS.z) + 1.0;
  float rpos = t * float(vS.z);
  float cpos = s * (len - 1.0);
  int row = vstep(((vT.w & 8) != 0) ? (rows - 1.0 - rpos) : rpos, rows, vT.z - 1);
  float cpos_d = ((vT.w & 4) != 0) ? (len - 1.0 - cpos) : cpos;
  int tx;

  // High-speed shrink, on lines with fewer pixels than texels: every other texel, even or odd ones.
  if((vT.w & 16) != 0 && (len - 1.0) < float(vT.y - 1))
   tx = (vstep(cpos_d, len, (vT.y - 1) >> 1) << 1) | ((vT.w >> 5) & 1);
  else
   tx = vstep(cpos_d, len, vT.y - 1);
#ifdef SPRITE_FILTER
  if((vT.w & 0x100) != 0)
  {
   ftexel = ivec2(tx, row);

   ivec2 o = EdgeFilter(vec2(vstepf(cpos_d, len, vT.y - 1, tx), vstepf(((vT.w & 8) != 0) ? (rows - 1.0 - rpos) : rpos, rows, vT.z - 1, row)));

   tx += o.x;
   row += o.y;
  }
#endif
  int base = vT.x + row * (vT.y >> shift);
  int color = vM.y;
  bool ecd = (mode & 0x80) != 0;
  bool spd = (mode & 0x40) != 0;
  int rtd;

  if(cm <= 1)
  {
   rtd = (vram(base + (tx >> 2)) >> (((tx & 3) ^ 3) << 2)) & 0xF;

   if(!ecd && rtd == 0xF)
    discard;

   if(!spd && rtd == 0)
    discard;

   if(cm == 0)
    pix = rtd | (color & 0xFFF0);
   else	// Lookup table in VRAM(as it was when the primitive was drawn: VRAM written during it is never drawn this way).
    pix = vram(((color & 0xFFFC) << 2) | rtd);
  }
  else if(cm <= 4)
  {
   rtd = (vram(base + (tx >> 1)) >> (((tx & 1) ^ 1) << 3)) & 0xFF;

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
   rtd = vram(base + tx);

   if(!ecd && (rtd & 0xC000) == 0x4000)
    discard;

   if(!spd && rtd < 0x4000)
    discard;

   pix = rtd;
  }
 }
 //
 // Gouraud shading, and color calculation(half-luminance is the only kind left that doesn't read the framebuffer).
 //
 if((mode & 0x4) != 0)
 {
  // Stepped along the edges, then along the line between the values reached there; see GourauderTheTerrible.
  vec2 bc = ef + g;
  float len_ad = max(abs(ef.x), abs(ef.y));
  float len_bc = max(abs(bc.x), abs(bc.y));
  int gv = 0;

  for(int c = 0; c < 15; c += 5)
  {
   int gl = gstep((vG.x >> c) & 31, (vG.w >> c) & 31, t * len_ad, len_ad + 1.0);
   int gr = gstep((vG.y >> c) & 31, (vG.z >> c) & 31, t * len_bc, len_bc + 1.0);

   gv |= gstep(gl, gr, s * (len - 1.0), len) << c;
  }

  pix = gapply(pix, gv);
 }

 if((mode & 0x2) != 0)
  pix = ((pix & 0x7BDE) >> 1) | (pix & 0x8000);

 oOut = uvec4(uint(pix & 0xFFFF), uint(vM.z), uint(vM.w), uint(uEpoch));
}
