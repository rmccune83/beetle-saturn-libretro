#define SPRITE_FILTER 1
uniform usampler2D uColors;	// For each framebuffer word: luma, color differences, kind; see RT_SetColors().
const uint FNOTHING = 0x10000u;	// Transparent texel

uint FWord(ivec2 o);
bool FAllowed(ivec2 o);

uvec4 FColor(uint w)
{
 return (w == FNOTHING) ? uvec4(0u, 0u, 0u, 255u) : texelFetch(uColors, ivec2(int(w & 255u), int(w >> 8)), 0);
}

// Twice xBR's color distance(so that it's a whole number).
int FDist(uvec4 a, uvec4 b)
{
 ivec3 d = abs(ivec3(a.rgb) - ivec3(b.rgb));

 return (a.a != b.a) ? 320 : (2 * d.x + d.y + d.z);
}

//
// p: position in the original pixel, 0 to 1.  Returns the offset of the original pixel whose word is to be used.
//
// The current pixel is E.  Each of its corners is looked at in turn, with these pixels around it(turned accordingly):
//
//	. B C .
//	D E F F4
//	G H I I4
//	. H5 I5 .
//
ivec2 EdgeFilter(vec2 p)
{
 const int EQ = 24;	// Colors closer than this are the same.
 uint we = FWord(ivec2(0));
 ivec2 ret = ivec2(0);
 int best = -1;

 p -= 0.5;

 for(int r = 0; r < 4; r++)
 {
  ivec2 x = ivec2((r == 0) ? 1 : ((r == 2) ? -1 : 0), (r == 1) ? 1 : ((r == 3) ? -1 : 0));	// Towards F
  ivec2 y = ivec2(-x.y, x.x);	// Towards H
  float px = dot(p, vec2(x));
  float py = dot(p, vec2(y));
  // Beyond the line that would cut off this corner, for an edge at 45 degrees, a flat one, and a steep one?
  bool in_e = (px + py) > 0.5;
  bool in_l = (px + 2.0 * py) > 0.5;
  bool in_u = (2.0 * px + py) > 0.5;

  if(!in_e && !in_l && !in_u)
   continue;

  if(FWord(x) == we || FWord(y) == we)
   continue;

  if(!FAllowed(x) && !FAllowed(y))
   continue;

  uvec4 e = FColor(we);
  uvec4 b = FColor(FWord(-y));
  uvec4 c = FColor(FWord(x - y));
  uvec4 d = FColor(FWord(-x));
  uvec4 f = FColor(FWord(x));
  uvec4 g = FColor(FWord(y - x));
  uvec4 h = FColor(FWord(y));
  uvec4 i = FColor(FWord(x + y));
  uvec4 f4 = FColor(FWord(2 * x));
  uvec4 i4 = FColor(FWord(2 * x + y));
  uvec4 h5 = FColor(FWord(2 * y));
  uvec4 i5 = FColor(FWord(x + 2 * y));
  int ec = FDist(e, c), eg = FDist(e, g), ei = FDist(e, i), ef = FDist(e, f), eh = FDist(e, h);
  int fb = FDist(f, b), fi4 = FDist(f, i4), hd = FDist(h, d), hi5 = FDist(h, i5);

  // Is there an edge between E and I(from H to F), rather than one that E and I are both on?
  if((ec + eg + FDist(i, h5) + FDist(i, f4) + 4 * FDist(h, f)) >= (hd + hi5 + fi4 + fb + 4 * ei))
   continue;

  if(!((fb >= EQ && FDist(f, c) >= EQ) || (hd >= EQ && FDist(h, g) >= EQ) ||
	(ei < EQ && ((FDist(f, f4) >= EQ && fi4 >= EQ) || (FDist(h, h5) >= EQ && hi5 >= EQ))) || eg < EQ || ec < EQ))
   continue;

  int fg = FDist(f, g), hc = FDist(h, c);
  bool flat_edge = (2 * fg <= hc) && eg >= EQ && FDist(d, g) >= EQ;
  bool steep_edge = (2 * hc <= fg) && ec >= EQ && FDist(b, c) >= EQ;

  if(in_e || (in_l && flat_edge) || (in_u && steep_edge))
  {
   ivec2 o = (ef <= eh) ? x : y;
   int strength = min(ef, eh);

   if(strength > best && FAllowed(o))
   {
    best = strength;
    ret = o;
   }
  }
 }

 return ret;
}
