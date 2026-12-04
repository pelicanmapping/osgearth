#version 330
#pragma import_defines(OE_LOG_DEPTH_BUFFER)
layout(location=0) in vec3 position;
layout(location=1) in vec3 covarianceA; // xx, xy, xz
layout(location=2) in vec3 covarianceB; // yy, yz, zz
layout(location=3) in vec4 diffuseOpacity;
layout(location=4) in vec4 harmonics[12]; // up to 45 RGB components, consecutive in degree/order

uniform mat4 osg_ModelViewMatrix;
uniform mat4 osg_ProjectionMatrix;
uniform vec3 oe_splat_eye;
uniform vec2 oe_splat_pixelSize;
uniform int oe_splat_degree;
uniform int oe_splat_maxDegree;
uniform float oe_splat_scale;
uniform float oe_splat_shFactor;
uniform bool oe_splat_antialiased;
out vec4 ellipseAxes;
out vec4 splatColor;

// Fetches one RGB coefficient spanning up to two vertex attributes.
vec3 coefficient(int i)
{
    int c = 3*i;
    return oe_splat_shFactor * vec3(harmonics[c/4][c%4], harmonics[(c+1)/4][(c+1)%4], harmonics[(c+2)/4][(c+2)%4]);
}

// Evaluates the authored real SH basis along the local camera-to-mean direction.
vec3 radiance(vec3 d)
{
    vec3 rgb = diffuseOpacity.rgb;
    int degree = min(oe_splat_degree, oe_splat_maxDegree);
    float x = d.x, y = d.y, z = d.z;
    if (degree >= 1)
        rgb += 0.48860251 * (-y*coefficient(0) + z*coefficient(1) - x*coefficient(2));
    if (degree >= 2)
        rgb += 1.09254843 * (x*y*coefficient(3) - y*z*coefficient(4) - x*z*coefficient(6))
            + 0.31539157 * (3.0*z*z-1.0)*coefficient(5) + 0.54627422 * (x*x-y*y)*coefficient(7);
    if (degree >= 3)
        rgb += -0.59004359*y*(3.0*x*x-y*y)*coefficient(8) + 2.89061144*x*y*z*coefficient(9)
            - 0.45704580*y*(5.0*z*z-1.0)*coefficient(10) + 0.37317633*z*(5.0*z*z-3.0)*coefficient(11)
            - 0.45704580*x*(5.0*z*z-1.0)*coefficient(12) + 1.44530572*z*(x*x-y*y)*coefficient(13)
            - 0.59004359*x*(x*x-3.0*y*y)*coefficient(14);
    return max(rgb, vec3(0.0));
}

// Projects the local covariance through the actual node, camera and projection transforms.
void main()
{
    vec4 clip = osg_ProjectionMatrix * (osg_ModelViewMatrix * vec4(position, 1.0));
    gl_Position = clip;
    ellipseAxes = vec4(0.0);
    splatColor = vec4(0.0);
    if (clip.w <= 0.0) return;
#ifdef OE_LOG_DEPTH_BUFFER
    // All four corners have the mean's depth. Match the active terrain depth mapping, including precise log depth.
    if (osg_ProjectionMatrix[3][3] == 0.0)
    {
        float farPlane = osg_ProjectionMatrix[3][2] / (osg_ProjectionMatrix[2][2] + 1.0);
#if OE_LOG_DEPTH_BUFFER == 2
        float logDepth = log(0.001*clip.w+1.0) / log(0.001*farPlane+1.0);
#else
        float logDepth = log2(clip.w+1.0) / log2(farPlane+1.0);
#endif
        gl_Position.z = (2.0*logDepth-1.0)*clip.w;
    }
#endif

    mat4 rows = transpose(osg_ProjectionMatrix * osg_ModelViewMatrix);
    vec2 center = clip.xy / clip.w;
    // Bound the perspective derivative in a 30% guard band. Near the eye its off-axis term grows as 1/w^2.
    // Keep the actual center for placement and viewport overlap.
    vec2 slope = clamp(center, vec2(-1.3), vec2(1.3));
    vec3 jx = (rows[0].xyz - rows[3].xyz*slope.x) / clip.w;
    vec3 jy = (rows[1].xyz - rows[3].xyz*slope.y) / clip.w;
    mat3 cov = mat3(covarianceA, covarianceA.y, covarianceB.xy, covarianceA.z, covarianceB.yz);
    float scale = clamp(oe_splat_scale, 0.0, 2.0);
    cov *= scale*scale;
    float a = dot(jx, cov*jx), b = dot(jx, cov*jy), c = dot(jy, cov*jy);
    // A three-sigma ellipsoid crossing the eye plane has unbounded perspective support. Limit its
    // projected standard deviation on each screen axis to half the viewport, preserving the axis ratio.
    float extent = max(a, c);
    if (extent > 1.0 && 9.0*dot(rows[3].xyz, cov*rows[3].xyz) >= clip.w*clip.w)
    {
        a /= extent;
        b /= extent;
        c /= extent;
    }
    float det = max(0.0, a*c-b*b);
    // The EWA low-pass filter adds 0.3 square pixels to each screen-space variance.
    vec2 filterVariance = 0.3 * oe_splat_pixelSize * oe_splat_pixelSize;
    a += filterVariance.x;
    c += filterVariance.y;
    // Keep ellipses centered outside the viewport if their filtered three-sigma support overlaps it.
    vec2 outside = max(abs(center) - 1.0 - oe_splat_pixelSize, 0.0);
    if (outside.x*outside.x > 9.0*a || outside.y*outside.y > 9.0*c) return;
    float filteredDet = max(0.0, a*c-b*b);
    if (a <= 0.0 || filteredDet <= 0.0) return;
    float l = sqrt(a);
    // Cholesky columns map the unit disk to exactly the same ellipse as an eigendecomposition.
    ellipseAxes = vec4(l, b/l, 0.0, sqrt(filteredDet/a));
    splatColor = vec4(radiance(normalize(position-oe_splat_eye)), diffuseOpacity.a);
    if (oe_splat_antialiased) splatColor.a *= sqrt(det/filteredDet);
}
