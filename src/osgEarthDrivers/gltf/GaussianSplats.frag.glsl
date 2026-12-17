#version 330
in vec2 kernel;
flat in vec4 color;
uniform float oe_splat_opacity;
uniform float oe_VisibleLayer_opacityUniform = 1.0;
out vec4 fragColor;

// Evaluates the Gaussian falloff for straight-alpha compositing into the viewer's display target.
void main()
{
    float r2 = dot(kernel, kernel);
    float alpha = min(0.99, color.a * oe_splat_opacity * oe_VisibleLayer_opacityUniform * exp(-0.5*r2));
    if (r2 > 9.0 || alpha < 1.0/255.0) discard;
    fragColor = vec4(color.rgb, alpha);
}
