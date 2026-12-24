#version 330 core
layout(location = 0) in ivec4 aV0;
layout(location = 1) in ivec4 aV1;
layout(location = 2) in ivec4 aG;
layout(location = 3) in ivec4 aM;
layout(location = 4) in ivec4 aT;
layout(location = 5) in ivec4 aU;
layout(location = 6) in ivec4 aS;
layout(location = 7) in ivec4 aF0;
layout(location = 8) in ivec4 aF1;
uniform int uScale;
flat out vec4 vV0;	// vertices A, B
flat out vec4 vV1;	// C, D
flat out vec4 vQ0;	// bilinear mapping: A, B - A
flat out vec4 vQ1;	// D - A, A - B + C - D
flat out ivec4 vG;	// Gouraud values at the vertices
flat out ivec4 vM;	// mode, color, category, primitive
flat out ivec4 vT;	// texture address, width, height, flags
flat out ivec4 vU;	// user clip
flat out ivec4 vS;	// system clip x, y, edge steps, orientation(1 or -1)
const int Corner[6] = int[6](0, 1, 2, 0, 2, 3);
void main()
{
 // (Exact: there are no more than 21 bits in a coordinate.)
 vec4 p0 = vec4(aV0) + vec4(aF0) * (1.0 / 256.0);
 vec4 p1 = vec4(aV1) + vec4(aF1) * (1.0 / 256.0);
 vec2 v[4] = vec2[4](p0.xy, p0.zw, p1.xy, p1.zw);
 int orient = ((aS.z & 0x40) == 0) ? 1 : -1;
 //
 // Move the corner out so that both of its edges are well beyond the half pixel of coverage(the quadrilateral is
 // convex; vertices that coincide with this one are skipped over).
 //
 int i = Corner[gl_VertexID];
 int ip = (i + 3) & 3;
 int inx = (i + 1) & 3;

 if(v[ip] == v[i])
  ip = (ip + 3) & 3;

 if(v[ip] == v[i])
  ip = (ip + 3) & 3;

 if(v[inx] == v[i])
  inx = (inx + 1) & 3;

 if(v[inx] == v[i])
  inx = (inx + 1) & 3;

 float S = float(uScale);
 vec2 d0 = normalize(v[i] - v[ip]);
 vec2 d1 = normalize(v[inx] - v[i]);
 vec2 n0 = float(orient) * vec2(d0.y, -d0.x);
 vec2 n1 = float(orient) * vec2(d1.y, -d1.x);
 vec2 pos = (v[i] + 0.5) * S + (n0 + n1) * ((0.75 * S + 1.0) / max(1.0 + dot(n0, n1), 1.0 / 4096.0));

 gl_Position = vec4(pos.x / (256.0 * S) - 1.0, pos.y / (128.0 * S) - 1.0, 0.0, 1.0);

 vV0 = p0;
 vV1 = p1;
 vQ0 = vec4(v[0], v[1] - v[0]);
 vQ1 = vec4(v[3] - v[0], v[0] - v[1] + v[2] - v[3]);
 vG = aG & 0x7FFF;
 vM = aM & 0xFFFF;
 vT = ivec4((aT.x & 511) | ((aT.y & 511) << 9), aT.z, aT.w, aS.z);
 vU = aU;
 vS = ivec4(aS.x, aS.y, aS.w, orient);
}
