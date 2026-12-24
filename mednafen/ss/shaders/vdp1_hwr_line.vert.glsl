#version 330 core
layout(location = 0) in ivec4 aP;
layout(location = 1) in ivec4 aG;
layout(location = 2) in ivec4 aT;
layout(location = 3) in ivec4 aT2;
layout(location = 4) in ivec4 aC;
layout(location = 5) in ivec4 aU;
layout(location = 6) in ivec4 aX;
uniform int uSerialBase;
uniform int uScale;
flat out int vSerial;
flat out ivec4 vP;	// x0, y0, flags, category
flat out ivec4 vL;	// x-major, major length, minor length, error offset
flat out ivec4 vL2;	// major increment, minor increment, anti-aliasing pixel type, texture row address
flat out ivec4 vT;	// texture coordinate start, increment, initial error, error increment
flat out ivec4 vM;	// mode, color, texture error adjustment, end code stop
flat out ivec4 vC;	// system clip x, y, initial Gouraud value, unused
flat out ivec4 vU;	// user clip
flat out ivec3 vGs;	// Gouraud, per component: direction
flat out ivec3 vGi;	// ...whole steps per pixel(signed)
flat out ivec3 vGinc;	// ...error increment
flat out ivec3 vGadj;	// ...error adjustment
flat out ivec3 vGe0;	// ...initial error
#ifdef SPRITE_FILTER
flat out ivec4 vF;	// pattern to be filtered: width(0 if it isn't to be), height, row, position in the row(0...256)
#endif
void main()
{
 int dx = aP.z - aP.x;
 int dy = aP.w - aP.y;
 int adx = abs(dx);
 int ady = abs(dy);
 bool xmaj = !(ady > adx);
 int ada = xmaj ? adx : ady;
 int adb = xmaj ? ady : adx;
 int da = xmaj ? dx : dy;
 int db = xmaj ? dy : dx;
 int ainc = (da >= 0) ? 1 : -1;
 int binc = (db >= 0) ? 1 : -1;
 bool aa = (aT2.z & 1) != 0;
 int aoff = -ada - 1;
 int aat = 0;

 if(!aa && da < 0)
  aoff = -ada;

 // The extra pixel fills the corner of each step; which corner depends on the direction of the line.
 if(aa)
 {
  if(xmaj)
   aat = (ainc != binc) ? 2 : 1;
  else
   aat = (ainc == binc) ? 2 : 1;
 }

 // Primitive number, for the gap filling in the output pass(uSerialBase + gl_InstanceID would be the line number).
 vSerial = aX.x & 0xFFFF;
#ifdef SPRITE_FILTER
 vF = ivec4((aX.y & 63) << 3, (aX.y >> 6) & 255, aX.z, aX.w);
#endif
 vP = ivec4(aP.x, aP.y, aT2.z, aT2.w);
 vL = ivec4(xmaj ? 1 : 0, ada, adb, aoff);
 vL2 = ivec4(ainc, binc, aat, (aC.z & 511) | ((aC.w & 511) << 9));
 vT = aT;
 vM = ivec4(aG.z & 0xFFFF, aG.w & 0xFFFF, aT2.x, aT2.y);
 vU = aU;
 //
 // Gouraud stepper setup; see GourauderTheTerrible::Setup().
 //
 {
  int len = ada + 1;
  int gs = aG.x & 0x7FFF;
  int ge = aG.y & 0x7FFF;
  int gb = gs;

  for(int c = 0; c < 3; c++)
  {
   int sv = (gs >> (c * 5)) & 31;
   int ev = (ge >> (c * 5)) & 31;
   int dg = ev - sv;
   int adg = abs(dg);
   int sg = (dg >= 0) ? 1 : -1;
   int neg = (dg < 0) ? 1 : 0;
   int mul = 1 << (c * 5);
   int inc, adj, err;
   int ints = 0;

   if(len <= adg)
   {
    inc = (adg + 1) * 2;
    adj = len * 2;
    err = adg + 1 - (len * 2 + neg);

    if(err >= 0)
    {
     int q = err / adj + 1;

     gb += sg * q * mul;
     err -= q * adj;
    }
    ints = inc / adj;
    inc -= ints * adj;
   }
   else
   {
    inc = adg * 2;
    adj = (len - 1) * 2;
    err = len - (len * 2 - neg);

    if(err >= 0)
    {
     gb += sg * mul;
     err -= adj;
    }

    if(inc >= adj)
    {
     ints = 1;
     inc -= adj;
    }
   }

   vGs[c] = sg;
   vGi[c] = sg * ints;
   vGinc[c] = inc;
   vGadj[c] = adj;
   vGe0[c] = -err - 1;
  }

  vC = ivec4(aC.x, aC.y, gb, 0);
 }
 //
 // A thin quad around the line; the fragment shader decides which of the pixels in it are really part of the line.
 // The padding is lopsided so that the diagonal of the quad doesn't pass exactly through pixel centers(a quad that is
 // exactly one pixel was seen to produce no fragment at all).
 //
 {
  float i = float(gl_VertexID & 1);
  float j = float(gl_VertexID >> 1);
  float ext = (adb == 0) ? 0.25 : 1.0;
  float hw0 = (adb == 0) ? 0.75 : 2.0;
  float hw1 = (adb == 0) ? 0.875 : 2.125;
  float a0 = float(xmaj ? aP.x : aP.y);
  float a1 = float(xmaj ? aP.z : aP.w);
  float b0 = float(xmaj ? aP.y : aP.x);
  float ae = mix(min(a0, a1) - ext, max(a0, a1) + 1.125 + ext, i);
  float slope = (ada == 0) ? 0.0 : (float(db) / float(da));
  float be = b0 + 0.5 + (ae - (a0 + 0.5)) * slope + mix(-hw0, hw1, j);
  vec2 pos = xmaj ? vec2(ae, be) : vec2(be, ae);

  gl_Position = vec4(pos.x / (256.0 * float(uScale)) - 1.0, pos.y / (128.0 * float(uScale)) - 1.0, 0.0, 1.0);
 }
}
