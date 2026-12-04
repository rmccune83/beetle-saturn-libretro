#version 330 core
layout(location = 0) in ivec4 aV0;
layout(location = 1) in ivec4 aV1;
layout(location = 2) in ivec4 aG;
layout(location = 3) in ivec4 aM;
layout(location = 4) in ivec4 aT;
layout(location = 5) in ivec4 aU;
layout(location = 6) in ivec4 aS;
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
 ivec2 v[4] = ivec2[4](aV0.xy, aV0.zw, aV1.xy, aV1.zw);
 int area2 = 0;

 for(int k = 0; k < 4; k++)
 {
  ivec2 a = v[k];
  ivec2 b = v[(k + 1) & 3];

  area2 += a.x * b.y - b.x * a.y;
 }

 int orient = (area2 >= 0) ? 1 : -1;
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
 vec2 d0 = normalize(vec2(v[i] - v[ip]));
 vec2 d1 = normalize(vec2(v[inx] - v[i]));
 vec2 n0 = float(orient) * vec2(d0.y, -d0.x);
 vec2 n1 = float(orient) * vec2(d1.y, -d1.x);
 vec2 pos = (vec2(v[i]) + 0.5) * S + (n0 + n1) * ((0.75 * S + 1.0) / max(1.0 + dot(n0, n1), 1.0 / 4096.0));

 gl_Position = vec4(pos.x / (256.0 * S) - 1.0, pos.y / (128.0 * S) - 1.0, 0.0, 1.0);

 vec2 o0 = vec2(aV0.xy);
 vec2 o1 = vec2(aV0.zw);
 vec2 o2 = vec2(aV1.xy);
 vec2 o3 = vec2(aV1.zw);

 vV0 = vec4(aV0);
 vV1 = vec4(aV1);
 vQ0 = vec4(o0, o1 - o0);
 vQ1 = vec4(o3 - o0, o0 - o1 + o2 - o3);
 vG = aG & 0x7FFF;
 vM = aM & 0xFFFF;
 vT = ivec4((aT.x & 511) | ((aT.y & 511) << 9), aT.z, aT.w, aS.z);
 vU = aU;
 vS = ivec4(aS.x, aS.y, aS.w, orient);
}
