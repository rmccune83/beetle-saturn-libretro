#version 330 core
// Enlarges what has been copied from the software framebuffer.  Drawn rather than done with glBlitFramebuffer(), which
// crashes in the iOS simulator's renderer when it has to enlarge integers.
uniform usampler2D uUp;
uniform int uScale;
layout(location = 0) out uvec4 oOut;
void main()
{
 oOut = texelFetch(uUp, ivec2(gl_FragCoord.xy) / uScale, 0);
}
