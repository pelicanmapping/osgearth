#version 330
layout(points) in;
layout(triangle_strip, max_vertices=4) out;
in vec4 ellipseAxes[];
in vec4 splatColor[];
out vec2 kernel;
flat out vec4 color;

// Emits one corner of the three-sigma support in homogeneous clip space.
void corner(vec2 uv)
{
    kernel = uv;
    color = splatColor[0];
    gl_Position = gl_in[0].gl_Position;
    gl_Position.xy += gl_Position.w * (uv.x*ellipseAxes[0].xy + uv.y*ellipseAxes[0].zw);
    EmitVertex();
}

// Expands each visible mean into two triangles; clipping happens after expansion.
void main()
{
    if (splatColor[0].a <= 0.0) return;
    corner(vec2(-3.0, -3.0));
    corner(vec2( 3.0, -3.0));
    corner(vec2(-3.0,  3.0));
    corner(vec2( 3.0,  3.0));
    EndPrimitive();
}
