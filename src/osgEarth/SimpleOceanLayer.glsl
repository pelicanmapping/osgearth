#pragma vp_entryPoint oe_ocean_VS
#pragma vp_location vertex_view
#pragma import_defines(OE_USE_GL4)
#pragma import_defines(OE_OCEAN_MASK_MATRIX)
#ifdef OE_OCEAN_MASK_MATRIX
#pragma oe_use_shared_layer(ocean_mask, ocean_mask_matrix)
#endif

#define OE_OCEAN_DISP 1
#define OE_PI 3.14159265359
#define OE_G  9.81
#define OE_SIGMA_UNIT 0.488478

uniform float oe_ocean_seaLevel;
uniform float oe_ocean_waveLOD;
uniform float oe_ocean_minLevel;
uniform float oe_ocean_maxLevel;
uniform float oe_ocean_maxAltitude;
uniform float oe_ocean_cameraAlt;
uniform float oe_ocean_time;
uniform vec2  oe_ocean_windDir;
uniform float oe_ocean_waveHeight;
uniform float oe_ocean_swellWavelength;
uniform float oe_ocean_depth;
uniform float oe_ocean_seaHs;
uniform float oe_ocean_seaLp;
uniform float oe_ocean_choppy;
uniform float oe_ocean_choppyFactor;
uniform float oe_ocean_shoreWidth;
uniform float oe_ocean_fftMix;
uniform vec2  oe_ocean_fftL;
uniform sampler2D oe_ocean_fftA0;
uniform sampler2D oe_ocean_fftA1;

#ifdef OE_USE_GL4
flat out vec4 oe_tile_key;
out vec4 oe_layer_tilec;
out vec3 oe_UpVectorView;
#else
vec4 oe_tile_key;
vec4 oe_layer_tilec;
vec3 oe_UpVectorView;
#endif

#ifdef OE_USE_GL4
uint64_t oe_terrain_getElevationHandle();
vec2 oe_terrain_getElevationCoords(in vec2);
vec2 oe_terrain_getElevationMinMax();
flat out uint64_t oe_ocean_elevTex;
flat out vec2 oe_ocean_elevMinMax;
#endif
// Declared exactly once, unconditionally: FS reads both in legacy
// and NVGL (legacy writes hasElev=0, elevCoord=0). Declaring inside
// OE_USE_GL4 was the reviewer legacy undefined-variable failure.
flat out float oe_ocean_hasElev;
out vec2 oe_ocean_elevCoord;

vec2 oe_terrain_scaleCoordsToRefLOD(in vec2 tc, in float refLOD);

out vec2 oe_ocean_waveCoord;
out float oe_ocean_range;
out vec3 oe_ocean_viewDir;
out vec3 oe_ocean_upView;
out vec3 oe_ocean_viewPos;
flat out mat3 oe_ocean_normalMatrix;
flat out float oe_ocean_lodFade;
flat out float oe_ocean_level;
out vec2 oe_ocean_tilec;
out vec2 oe_ocean_maskCoord;
flat out float oe_ocean_elevScale;
flat out float oe_ocean_cosLat;

float oe_ocean_wrapLen() { return 64.0 * 20037508.0 / exp2(oe_ocean_waveLOD); }

struct OE_Band { float k0; float k; float w; float a; };
mat2 oe_ocean_jac = mat2(0.0);  // d(analytic chop)/d(warped p)
float oe_ocean_varAll = 0.0;    // analytic slope variance
float oe_ocean_varLost = 0.0;   // part removed by the pixel filter

float oe_ocean_localK(in float k0, in float hDepth)
{
    float d = max(hDepth, 0.25);
    float w = sqrt(OE_G * k0);
    float k = k0 / sqrt(max(tanh(min(k0 * d, 10.0)), 0.02));
    for (int i = 0; i < 3; i++)
    {
        float kd = min(k * d, 20.0);
        float th = tanh(kd);
        float f = OE_G * k * th - w * w;
        float df = OE_G * (th + kd * (1.0 - th * th));
        k = max(k - f / max(df, 1e-4), 1e-4);
    }
    return k;
}

float oe_ocean_shoalingKs(in float k, in float k0, in float hDepth)
{
    float d = max(hDepth, 0.25);
    float kd = min(k * d, 20.0);
    float th = tanh(kd);
    float c = sqrt((OE_G / k) * th);
    float n = 0.5 * (1.0 + kd * (1.0 - th * th) / max(th, 1e-4));
    float cgLocal = max(c * n, 0.15);
    float cgDeep = 0.5 * sqrt(OE_G / max(k0, 1e-4));
    return clamp(sqrt(cgDeep / cgLocal), 0.8, 1.85);
}

OE_Band oe_ocean_band(in float wavelength, in float weight,
    in float ampScale, in float hDepth,
    in float nyquistCut)
{
    OE_Band b;
    float wl = max(wavelength, 0.25);
    b.k0 = (2.0 * OE_PI) / wl;
    float wrapLen = oe_ocean_wrapLen();
    b.k0 = floor(b.k0 * wrapLen / (2.0 * OE_PI) + 0.5)
        * (2.0 * OE_PI) / wrapLen;
    b.k = b.k0; b.w = 0.0; b.a = 0.0;
    float ksVar = oe_ocean_shoalingKs(oe_ocean_localK(b.k0, hDepth), b.k0, hDepth);
    float ak = weight * ampScale * ksVar * b.k0;
    oe_ocean_varAll += 1.5303 * ak * ak; // 1.5 * E[detune q^2]=1.0202
    if (wl <= 2.0 * max(nyquistCut, 0.1)) { oe_ocean_varLost += 1.5303 * ak * ak; return b; }

    float w = sqrt(OE_G * b.k0);
    w = floor(w * (3600.0 / (2.0 * OE_PI)) + 0.5) * ((2.0 * OE_PI) / 3600.0);
    b.w = w;
    float d = max(hDepth, 0.25);
    float k = b.k0 / sqrt(max(tanh(min(b.k0 * d, 10.0)), 0.02));
    for (int i = 0; i < 3; i++)
    {
        float kd = min(k * d, 20.0);
        float th = tanh(kd);
        float f = OE_G * k * th - w * w;
        float df = OE_G * (th + kd * (1.0 - th * th));
        k = max(k - f / max(df, 1e-4), 1e-4);
    }
    b.k = k;
    float wlLocal = (2.0 * OE_PI) / k;
    float modeMask = smoothstep(2.0, 4.0, wlLocal / max(nyquistCut, 0.1));
    oe_ocean_varLost += 1.5303 * ak * ak * (1.0 - modeMask * modeMask);
    if (modeMask <= 0.0001) return b;
    float ks = oe_ocean_shoalingKs(k, b.k0, hDepth);
    b.a = weight * ampScale * ks * modeMask;
    return b;
}

vec2 oe_ocean_rot(in vec2 v, in float ang)
{
    float c = cos(ang), sn = sin(ang);
    return vec2(v.x * c - v.y * sn, v.x * sn + v.y * c);
}

// Anti-tiling domain warp for the analytic field only (not FFT).
// Three long waves (~1130/710/437 m) displace p by 40/25/15 m.
// J = d(warped)/dp; gradient w.r.t. p is grad * J.
// MUST stay identical in VS, FS and getSurfaceHeightAt().
vec2 oe_ocean_warp(in vec2 p, out mat2 J)
{
    const vec4 W[3] = vec4[3](   // wavelength, angle, phase, unused
        vec4(1130.0, 0.35, 1.3, 0.0),
        vec4( 710.0, 2.05, 4.2, 0.0),
        vec4( 437.0, 4.40, 0.6, 0.0));
    float q = 6.28318530718 / oe_ocean_wrapLen();
    vec2 r = p;
    J = mat2(1.0);
    for (int i = 0; i < 3; i++)
    {
        float K0 = 6.28318530718 / W[i].x;
        vec2 e = vec2(-sin(W[i].y), cos(W[i].y));
        // periodic over the waveCoord wrap
        vec2 K = floor(K0 * vec2(cos(W[i].y), sin(W[i].y)) / q + 0.5) * q;
        float a = 0.2222 / K0;
        float ph = dot(K, p) + W[i].z;
        r += a * sin(ph) * e;
        J += outerProduct(e, K) * (a * cos(ph));
    }
    return r;
}

void oe_ocean_evalDir(in vec2 p, in vec2 dir, in float phase0,
    in float t, in OE_Band b, in float dirAmp,
    inout float eta, inout vec2 gradEta, inout vec2 chop)
{
    if (b.a == 0.0) return;
    b.a *= dirAmp;
    // Anti-tiling: 8 bands x 5 directions form a visible lattice. Detune
    // each of the 40 modes (+-0.25 octave, +-14 deg), keyed by phase0.
    // MUST stay identical in VS, FS and getSurfaceHeightAt().
    float q = exp2(0.5 * (fract(phase0 * 7.31) - 0.5));
    float ang = 0.48 * (fract(phase0 * 3.17) - 0.5);
    dir = vec2(dir.x * cos(ang) - dir.y * sin(ang),
               dir.x * sin(ang) + dir.y * cos(ang));
    b.k0 *= q;
    b.w = floor(b.w * sqrt(q) * (3600.0 / (2.0 * OE_PI)) + 0.5)
        * ((2.0 * OE_PI) / 3600.0);
    float phase = b.k0 * dot(dir, p) - b.w * t + phase0;
    eta += b.a * cos(phase);
    gradEta += (-b.a * b.k0 * sin(phase)) * dir;
    chop -= (b.a * sin(phase)) * dir;
    oe_ocean_jac += (-b.a * b.k0 * cos(phase)) * outerProduct(dir, dir);
}

void oe_ocean_VS(inout vec4 vertexView)
{
#ifdef OE_USE_GL4
    oe_ocean_elevCoord = oe_terrain_getElevationCoords(oe_layer_tilec.st);
    oe_ocean_elevTex = oe_terrain_getElevationHandle();
    oe_ocean_elevMinMax = oe_terrain_getElevationMinMax();
    vec2 e0 = oe_terrain_getElevationCoords(vec2(0.0, 0.0));
    vec2 e1 = oe_terrain_getElevationCoords(vec2(1.0, 0.0));
    oe_ocean_elevScale = max(abs(e1.x - e0.x), 1e-6);
    oe_ocean_hasElev = (oe_ocean_elevTex > uint64_t(0)) ? 1.0 : 0.0;
#else
    oe_ocean_elevScale = 1.0;
    oe_ocean_hasElev = 0.0;
    oe_ocean_elevCoord = vec2(0.0);
#endif
    oe_ocean_tilec = oe_layer_tilec.st;
#ifdef OE_OCEAN_MASK_MATRIX
    oe_ocean_maskCoord = (ocean_mask_matrix * oe_layer_tilec).st;
#else
    oe_ocean_maskCoord = oe_layer_tilec.st;
#endif

    vec2 refCoord = oe_terrain_scaleCoordsToRefLOD(oe_layer_tilec.st, oe_ocean_waveLOD);
    vec2 refOrigin = floor(oe_tile_key.xy * exp2(oe_ocean_waveLOD - oe_tile_key.z));
    float lodMeters = 20037508.0 / exp2(oe_ocean_waveLOD);
    oe_ocean_waveCoord = mod(refOrigin + refCoord, 64.0) * lodMeters;

    float lodF = oe_tile_key.z;
    float numTilesY = exp2(max(lodF, 0.0));
    float gySouth = oe_tile_key.y + (1.0 - oe_layer_tilec.t);
    float latRad = 1.5707963 - (gySouth / numTilesY) * 3.14159265;
    oe_ocean_cosLat = clamp(cos(latRad), 0.15, 1.0);

    oe_ocean_range = length(vertexView.xyz);
    oe_ocean_viewDir = normalize(-vertexView.xyz);
    oe_ocean_upView = oe_UpVectorView;
    oe_ocean_viewPos = vertexView.xyz;
    oe_ocean_normalMatrix = gl_NormalMatrix;

    oe_ocean_level = lodF;
    float altGate = (oe_ocean_maxAltitude > 0.0)
        ? (1.0 - smoothstep(oe_ocean_maxAltitude * 0.85, oe_ocean_maxAltitude, oe_ocean_cameraAlt))
        : 1.0;
    // Three-level ramp: lodF is an integer tile level and lodFade is
    // flat per tile, so a step() (or one-level ramp) is a visible
    // cut line at the tile boundary (reviewer screenshot).
    oe_ocean_lodFade = smoothstep(oe_ocean_minLevel - 3.0, oe_ocean_minLevel, lodF)
        * (1.0 - smoothstep(oe_ocean_maxLevel, oe_ocean_maxLevel + 3.0, lodF)) * altGate;

    float vElev = 0.0;
#ifdef OE_USE_GL4
    if (oe_ocean_hasElev > 0.5)
    {
        float vEnc = texture(sampler2D(oe_ocean_elevTex), oe_ocean_elevCoord).r;
        vElev = (oe_ocean_elevMinMax.x > oe_ocean_elevMinMax.y)
            ? vEnc : mix(oe_ocean_elevMinMax.x, oe_ocean_elevMinMax.y, vEnc);
    }
#endif
    float hDepth = (oe_ocean_hasElev < 0.5)
        ? max(oe_ocean_depth, 1.0)
        : max(oe_ocean_seaLevel - vElev, 0.25);

    float disp = 0.0;
    if (OE_OCEAN_DISP == 1 && oe_ocean_waveHeight > 0.0)
    {
        vec2 d0 = length(oe_ocean_windDir) > 0.001
            ? normalize(oe_ocean_windDir)
            : vec2(-0.70710678, -0.70710678);
        vec2 d1 = vec2(d0.x * 0.866025 - d0.y * 0.5, d0.x * 0.5 + d0.y * 0.866025);
        vec2 d2 = vec2(d0.x * 0.866025 + d0.y * 0.5, -d0.x * 0.5 + d0.y * 0.866025);
        vec2 d3 = vec2(d0.x * 0.5 - d0.y * 0.866025, d0.x * 0.866025 + d0.y * 0.5);
        vec2 d4 = vec2(d0.x * 0.5 + d0.y * 0.866025, -d0.x * 0.866025 + d0.y * 0.5);

        float Hs = oe_ocean_seaHs;
        float lamScale = oe_ocean_seaLp / 90.0;
        float ampScale = (Hs * 0.25) / OE_SIGMA_UNIT;
        float shoreMaxVS = max(oe_ocean_shoreWidth, 2.0);
        float offWVS = (oe_ocean_hasElev > 0.5 && vElev != 0.0)
            ? smoothstep(0.5 * shoreMaxVS, 2.5 * shoreMaxVS, hDepth) : 1.0;
        ampScale *= 1.0 - offWVS * (1.0 - sqrt(1.0 - clamp(oe_ocean_fftMix, 0.0, 1.0)));

        float tileMeters = 20037508.0 / exp2(max(lodF, 0.0));
        float nyquistCutVS = tileMeters / 16.0;

        vec2 p = oe_ocean_waveCoord;
        float t = oe_ocean_time;
        vec2 dummyGrad = vec2(0.0);
        vec2 chopVS = vec2(0.0);
        vec2 chopFFTVS = vec2(0.0); // FFT D' (lambda already applied on the CPU)

        mat2 warpJ;
        vec2 pa = oe_ocean_warp(p, warpJ);

        OE_Band band0 = oe_ocean_band(303.8 * lamScale, 0.0041, ampScale, hDepth, nyquistCutVS);
        oe_ocean_evalDir(pa, d0, 0.000, t, band0, 1.0, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d1, 5.791, t, band0, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d2, 0.360, t, band0, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d3, 3.507, t, band0, 0.5, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d4, 2.348, t, band0, 0.5, disp, dummyGrad, chopVS);

        OE_Band band1 = oe_ocean_band(202.5 * lamScale, 0.0651, ampScale, hDepth, nyquistCutVS);
        oe_ocean_evalDir(pa, d0, 2.849, t, band1, 1.0, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d1, 3.934, t, band1, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d2, 1.040, t, band1, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d3, 2.068, t, band1, 0.5, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d4, 3.391, t, band1, 0.5, disp, dummyGrad, chopVS);

        OE_Band band2 = oe_ocean_band(135.0 * lamScale, 0.1771, ampScale, hDepth, nyquistCutVS);
        oe_ocean_evalDir(pa, d0, 6.104, t, band2, 1.0, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d1, 5.160, t, band2, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d2, 1.125, t, band2, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d3, 6.253, t, band2, 0.5, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d4, 5.127, t, band2, 0.5, disp, dummyGrad, chopVS);

        OE_Band band3 = oe_ocean_band(90.0 * lamScale, 0.2206, ampScale, hDepth, nyquistCutVS);
        oe_ocean_evalDir(pa, d0, 2.776, t, band3, 1.0, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d1, 5.824, t, band3, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d2, 2.728, t, band3, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d3, 4.048, t, band3, 0.5, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d4, 2.027, t, band3, 0.5, disp, dummyGrad, chopVS);

        OE_Band band4 = oe_ocean_band(60.0 * lamScale, 0.1942, ampScale, hDepth, nyquistCutVS);
        oe_ocean_evalDir(pa, d0, 4.778, t, band4, 1.0, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d1, 3.494, t, band4, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d2, 4.152, t, band4, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d3, 2.635, t, band4, 0.5, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d4, 0.853, t, band4, 0.5, disp, dummyGrad, chopVS);

        OE_Band band5 = oe_ocean_band(40.0 * lamScale, 0.1465, ampScale, hDepth, nyquistCutVS);
        oe_ocean_evalDir(pa, d0, 2.076, t, band5, 1.0, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d1, 3.112, t, band5, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d2, 0.002, t, band5, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d3, 1.017, t, band5, 0.5, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d4, 2.640, t, band5, 0.5, disp, dummyGrad, chopVS);

        OE_Band band6 = oe_ocean_band(26.7 * lamScale, 0.1031, ampScale, hDepth, nyquistCutVS);
        oe_ocean_evalDir(pa, d0, 6.189, t, band6, 1.0, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d1, 4.545, t, band6, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d2, 1.795, t, band6, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d3, 2.627, t, band6, 0.5, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d4, 1.260, t, band6, 0.5, disp, dummyGrad, chopVS);

        OE_Band band7 = oe_ocean_band(17.8 * lamScale, 0.0705, ampScale, hDepth, nyquistCutVS);
        oe_ocean_evalDir(pa, d0, 3.619, t, band7, 1.0, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d1, 6.167, t, band7, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d2, 5.784, t, band7, 0.866025, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d3, 2.955, t, band7, 0.5, disp, dummyGrad, chopVS);
        oe_ocean_evalDir(pa, d4, 4.827, t, band7, 0.5, disp, dummyGrad, chopVS);

        if (oe_ocean_fftMix > 0.0)
        {
            vec2 n0 = vec2(textureSize(oe_ocean_fftA0, 0));
            vec2 n1 = vec2(textureSize(oe_ocean_fftA1, 0));
            float lod0 = max(log2(nyquistCutVS / (oe_ocean_fftL.x / n0.x)), 0.0);
            float lod1 = max(log2(nyquistCutVS / (oe_ocean_fftL.y / n1.x)), 0.0);
            vec4 fa0 = textureLod(oe_ocean_fftA0,
                oe_ocean_rot(p, -0.401) * 0.83 / oe_ocean_fftL.x + 0.5 / n0, lod0);
            vec4 fa1 = textureLod(oe_ocean_fftA1,
                oe_ocean_rot(p, 0.646) * 1.31 / oe_ocean_fftL.y + 0.5 / n1, lod1);
            disp += offWVS * (fa0.r + fa1.r);
            chopFFTVS = offWVS * (oe_ocean_rot(fa0.gb, 0.401) / 0.83
                + oe_ocean_rot(fa1.gb, -0.646) / 1.31);
        }

        if (oe_ocean_hasElev > 0.5)
        {
            float kPeak = 6.2831853 / max(90.0 * lamScale, 1.0);
            float ksEff = oe_ocean_shoalingKs(oe_ocean_localK(kPeak, hDepth), kPeak, hDepth);
            float breakScale = (vElev == 0.0) ? 1.0 : clamp(0.55 * max(oe_ocean_seaLevel - vElev, 0.0)
                / max(Hs * ksEff, 0.01), 0.0, 1.0);
            disp *= breakScale;
        }
        disp *= oe_ocean_lodFade;

        if (oe_ocean_choppy > 0.5)
        {
            vec2 D = (oe_ocean_choppyFactor * chopVS + chopFFTVS) * oe_ocean_lodFade;
            float dLen = length(D);
            float maxD = max(oe_ocean_swellWavelength * 0.12, 2.0);
            if (dLen > maxD) D *= maxD / dLen;
            vertexView.xyz += (oe_ocean_normalMatrix[0] * D.x
                + oe_ocean_normalMatrix[1] * D.y);
        }
    }

    const float CLEARANCE = 0.0;
    float vWater = (oe_ocean_hasElev < 0.5) ? 1.0
        : (1.0 - smoothstep(oe_ocean_seaLevel - 0.5, oe_ocean_seaLevel + 0.5, vElev));
    vertexView.xyz += oe_UpVectorView * (oe_ocean_seaLevel + CLEARANCE + disp) * vWater * oe_ocean_lodFade;
}

[break]

#pragma vp_entryPoint oe_ocean_FS
#pragma vp_location fragment_coloring
#pragma import_defines(OE_USE_GL4)
#pragma import_defines(OE_OCEAN_MASK)
#ifdef OE_OCEAN_MASK
#pragma oe_use_shared_layer(ocean_mask, ocean_mask_matrix)
#endif

#define OE_OCEAN_SHORE 1
#define OE_OCEAN_DIAG 0
#define OE_PI 3.14159265359
#define OE_G  9.81
#define OE_SIGMA_UNIT 0.488478

#ifdef OE_USE_GL4
flat in uint64_t oe_ocean_elevTex;
flat in vec2 oe_ocean_elevMinMax;
#endif
flat in float oe_ocean_hasElev;
in vec2 oe_ocean_elevCoord; // exactly once, both modes (see VS)

uniform float oe_ocean_seaLevel;
uniform float oe_ocean_time;
uniform vec2  oe_ocean_windDir;
uniform float oe_ocean_windSpeed;
uniform vec2  oe_ocean_windDisp;
uniform float oe_ocean_waveHeight;
uniform float oe_ocean_swellWavelength;
uniform float oe_ocean_depth;
uniform float oe_ocean_choppy;
uniform float oe_ocean_choppyFactor;
uniform float oe_ocean_crestFoamHeight;
uniform float oe_ocean_shoreWidth;
uniform float oe_ocean_detailStrength;
uniform vec3 oe_ocean_baseColor;
uniform float oe_ocean_waveLOD;
uniform float oe_ocean_seaHs;
uniform float oe_ocean_seaLp;
uniform float oe_ocean_cameraAlt;
uniform float oe_ocean_fftMix;
uniform vec2  oe_ocean_fftL;
uniform sampler2D oe_ocean_fftA0;
uniform sampler2D oe_ocean_fftB0;
uniform sampler2D oe_ocean_fftA1;
uniform sampler2D oe_ocean_fftB1;

in vec2 oe_ocean_waveCoord;
in float oe_ocean_range;
in vec3 oe_ocean_viewDir;
in vec3 oe_ocean_upView;
in vec3 oe_ocean_viewPos;
uniform sampler2D oe_ocean_reflectionTex;
uniform float oe_ocean_reflection;
uniform mat4  oe_ocean_reflectionMatrix;
uniform vec4  oe_ocean_aircraft;
uniform vec2  oe_ocean_aircraftDir;
flat in mat3 oe_ocean_normalMatrix;
flat in float oe_ocean_lodFade;
flat in float oe_ocean_level;
in vec2 oe_ocean_tilec;
in vec2 oe_ocean_maskCoord;
flat in float oe_ocean_elevScale;
flat in float oe_ocean_cosLat;
in vec3 vp_Normal;

struct OE_PBR { float displacement, roughness, ao, metal; } oe_pbr;

float oe_ocean_decodeElev(in vec2 uv)
{
#ifdef OE_USE_GL4
    if (oe_ocean_hasElev < 0.5) return 0.0;
    float enc = texture(sampler2D(oe_ocean_elevTex), uv).r;
    return (oe_ocean_elevMinMax.x > oe_ocean_elevMinMax.y)
        ? enc : mix(oe_ocean_elevMinMax.x, oe_ocean_elevMinMax.y, enc);
#else
    return 0.0;
#endif
}

float oe_ocean_elevAtFS(in vec2 tilec)
{
#ifdef OE_USE_GL4
    if (oe_ocean_hasElev < 0.5) return 0.0;
    vec2 ec = oe_ocean_elevCoord + (tilec - oe_ocean_tilec) * oe_ocean_elevScale;
    return oe_ocean_decodeElev(ec);
#else
    return 0.0;
#endif
}

float oe_ocean_remap(float val, float vmin, float vmax, float r0, float r1)
{
    float vr = clamp((val - vmin) / max(vmax - vmin, 1e-5), 0.0, 1.0);
    return r0 + vr * (r1 - r0);
}

float oe_ocean_hash(in vec2 q)
{
    return fract(sin(dot(q, vec2(127.1, 311.7))) * 43758.5453123);
}

float oe_ocean_vnoiseP(in vec2 q, in vec2 period)
{
    vec2 i = mod(floor(q), period);
    vec2 f = fract(q);
    vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(
        mix(oe_ocean_hash(i), oe_ocean_hash(mod(i + vec2(1.0, 0.0), period)), u.x),
        mix(oe_ocean_hash(mod(i + vec2(0.0, 1.0), period)), oe_ocean_hash(mod(i + vec2(1.0, 1.0), period)), u.x),
        u.y
    );
}

float oe_ocean_vnoise(in vec2 q) { return oe_ocean_vnoiseP(q, vec2(1024.0)); }

float oe_ocean_wrapLen() { return 64.0 * 20037508.0 / exp2(oe_ocean_waveLOD); }

struct OE_Band { float k0; float k; float w; float a; };
mat2 oe_ocean_jac = mat2(0.0);  // d(analytic chop)/d(warped p)
float oe_ocean_varAll = 0.0;    // analytic slope variance
float oe_ocean_varLost = 0.0;   // part removed by the pixel filter

float oe_ocean_localK(in float k0, in float hDepth)
{
    float d = max(hDepth, 0.25);
    float w = sqrt(OE_G * k0);
    float k = k0 / sqrt(max(tanh(min(k0 * d, 10.0)), 0.02));
    for (int i = 0; i < 3; i++)
    {
        float kd = min(k * d, 20.0);
        float th = tanh(kd);
        float f = OE_G * k * th - w * w;
        float df = OE_G * (th + kd * (1.0 - th * th));
        k = max(k - f / max(df, 1e-4), 1e-4);
    }
    return k;
}

float oe_ocean_shoalingKs(in float k, in float k0, in float hDepth)
{
    float d = max(hDepth, 0.25);
    float kd = min(k * d, 20.0);
    float th = tanh(kd);
    float c = sqrt((OE_G / k) * th);
    float n = 0.5 * (1.0 + kd * (1.0 - th * th) / max(th, 1e-4));
    float cgLocal = max(c * n, 0.15);
    float cgDeep = 0.5 * sqrt(OE_G / max(k0, 1e-4));
    return clamp(sqrt(cgDeep / cgLocal), 0.8, 1.85);
}

OE_Band oe_ocean_band(in float wavelength, in float weight,
    in float ampScale, in float hDepth,
    in float nyquistCut)
{
    OE_Band b;
    float wl = max(wavelength, 0.25);
    b.k0 = (2.0 * OE_PI) / wl;
    float wrapLen = oe_ocean_wrapLen();
    b.k0 = floor(b.k0 * wrapLen / (2.0 * OE_PI) + 0.5)
        * (2.0 * OE_PI) / wrapLen;
    b.k = b.k0; b.w = 0.0; b.a = 0.0;
    float ksVar = oe_ocean_shoalingKs(oe_ocean_localK(b.k0, hDepth), b.k0, hDepth);
    float ak = weight * ampScale * ksVar * b.k0;
    oe_ocean_varAll += 1.5303 * ak * ak; // 1.5 * E[detune q^2]=1.0202
    if (wl <= 2.0 * max(nyquistCut, 0.1)) { oe_ocean_varLost += 1.5303 * ak * ak; return b; }

    float w = sqrt(OE_G * b.k0);
    w = floor(w * (3600.0 / (2.0 * OE_PI)) + 0.5) * ((2.0 * OE_PI) / 3600.0);
    b.w = w;
    float d = max(hDepth, 0.25);
    float k = b.k0 / sqrt(max(tanh(min(b.k0 * d, 10.0)), 0.02));
    for (int i = 0; i < 3; i++)
    {
        float kd = min(k * d, 20.0);
        float th = tanh(kd);
        float f = OE_G * k * th - w * w;
        float df = OE_G * (th + kd * (1.0 - th * th));
        k = max(k - f / max(df, 1e-4), 1e-4);
    }
    b.k = k;
    float wlLocal = (2.0 * OE_PI) / k;
    float modeMask = smoothstep(2.0, 4.0, wlLocal / max(nyquistCut, 0.1));
    oe_ocean_varLost += 1.5303 * ak * ak * (1.0 - modeMask * modeMask);
    if (modeMask <= 0.0001) return b;
    float ks = oe_ocean_shoalingKs(k, b.k0, hDepth);
    b.a = weight * ampScale * ks * modeMask;
    return b;
}

vec2 oe_ocean_rot(in vec2 v, in float ang)
{
    float c = cos(ang), sn = sin(ang);
    return vec2(v.x * c - v.y * sn, v.x * sn + v.y * c);
}

// Anti-tiling domain warp for the analytic field only (not FFT).
// Three long waves (~1130/710/437 m) displace p by 40/25/15 m.
// J = d(warped)/dp; gradient w.r.t. p is grad * J.
// MUST stay identical in VS, FS and getSurfaceHeightAt().
vec2 oe_ocean_warp(in vec2 p, out mat2 J)
{
    const vec4 W[3] = vec4[3](   // wavelength, angle, phase, unused
        vec4(1130.0, 0.35, 1.3, 0.0),
        vec4( 710.0, 2.05, 4.2, 0.0),
        vec4( 437.0, 4.40, 0.6, 0.0));
    float q = 6.28318530718 / oe_ocean_wrapLen();
    vec2 r = p;
    J = mat2(1.0);
    for (int i = 0; i < 3; i++)
    {
        float K0 = 6.28318530718 / W[i].x;
        vec2 e = vec2(-sin(W[i].y), cos(W[i].y));
        // periodic over the waveCoord wrap
        vec2 K = floor(K0 * vec2(cos(W[i].y), sin(W[i].y)) / q + 0.5) * q;
        float a = 0.2222 / K0;
        float ph = dot(K, p) + W[i].z;
        r += a * sin(ph) * e;
        J += outerProduct(e, K) * (a * cos(ph));
    }
    return r;
}

void oe_ocean_evalDir(in vec2 p, in vec2 dir, in float phase0,
    in float t, in OE_Band b, in float dirAmp,
    inout float eta, inout vec2 gradEta, inout vec2 chop)
{
    if (b.a == 0.0) return;
    b.a *= dirAmp;
    // Anti-tiling: 8 bands x 5 directions form a visible lattice. Detune
    // each of the 40 modes (+-0.25 octave, +-14 deg), keyed by phase0.
    // MUST stay identical in VS, FS and getSurfaceHeightAt().
    float q = exp2(0.5 * (fract(phase0 * 7.31) - 0.5));
    float ang = 0.48 * (fract(phase0 * 3.17) - 0.5);
    dir = vec2(dir.x * cos(ang) - dir.y * sin(ang),
               dir.x * sin(ang) + dir.y * cos(ang));
    b.k0 *= q;
    b.w = floor(b.w * sqrt(q) * (3600.0 / (2.0 * OE_PI)) + 0.5)
        * ((2.0 * OE_PI) / 3600.0);
    float phase = b.k0 * dot(dir, p) - b.w * t + phase0;
    eta += b.a * cos(phase);
    gradEta += (-b.a * b.k0 * sin(phase)) * dir;
    chop -= (b.a * sin(phase)) * dir;
    oe_ocean_jac += (-b.a * b.k0 * cos(phase)) * outerProduct(dir, dir);
}

float oe_ocean_caustics(in vec2 uv, in float t)
{
    vec2 u1 = uv * 0.35 + vec2(t * 0.08, -t * 0.06);
    vec2 u2 = uv * 0.52 - vec2(t * 0.05, t * 0.09);
    float c1 = abs(sin(u1.x * 3.1 + sin(u1.y * 2.7)) + cos(u1.y * 3.4 + cos(u1.x * 2.3)));
    float c2 = abs(sin(u2.x * 4.1 - cos(u2.y * 3.9)) + cos(u2.y * 3.7 + sin(u2.x * 4.3)));
    float ridge1 = pow(clamp(1.0 - c1 * 0.55, 0.0, 1.0), 3.0);
    float ridge2 = pow(clamp(1.0 - c2 * 0.55, 0.0, 1.0), 3.0);
    return clamp(ridge1 + ridge2 * 0.75, 0.0, 1.5);
}

vec3 oe_ocean_underwaterEffects(in vec3 baseCol, in vec2 p, in vec3 viewDir, in vec3 upView, in float dist, in float t)
{
    vec3 sigma = vec3(0.045, 0.015, 0.009);
    vec3 transmittance = exp(-sigma * max(dist, 0.0));

    float cosT = clamp(dot(normalize(viewDir), normalize(upView)), -1.0, 1.0);
    float snell = smoothstep(0.58, 0.74, cosT);

    float rayAngle = atan(p.x * 0.015 + viewDir.x * 1.4, p.y * 0.015 + 1.2);
    float rays = pow(max(0.0, 0.5 + 0.5 * sin(rayAngle * 14.0 + t * 0.35 + oe_ocean_vnoise(p * 0.03) * 3.0)), 4.0)
        * (0.4 + 0.6 * snell)
        * (1.0 - smoothstep(10.0, 180.0, dist));

    float silt = pow(oe_ocean_vnoise(p * 0.65 + vec2(t * 0.12, -t * 0.18)), 7.0)
        * (1.0 - smoothstep(5.0, 90.0, dist));

    vec3 deepScatter = vec3(0.02, 0.11, 0.16);
    vec3 rayCol = vec3(0.45, 0.78, 0.85) * rays * 0.42;
    vec3 siltCol = vec3(0.75, 0.85, 0.88) * silt * 0.35;

    vec3 col = mix(deepScatter, baseCol * transmittance, 0.35 + 0.65 * transmittance.b);
    col = mix(col, vec3(0.68, 0.82, 0.88), snell * 0.65);
    return col + rayCol + siltCol;
}

void oe_ocean_FS(inout vec4 color)
{
    if (OE_OCEAN_DIAG == 1) { color = vec4(1.0, 0.0, 1.0, 0.0); return; }
    // No lodFade discard: base coverage draws at every level;
    // lodFade attenuates detail only (cut-line fix).

    vec3 V = normalize(oe_ocean_viewDir);
    vec3 U = normalize(oe_ocean_upView);
    bool isUnderwater = (oe_ocean_cameraAlt < 0.0);

    if (!gl_FrontFacing && !isUnderwater)
        discard;

    float elevation = (oe_ocean_hasElev > 0.5) ? oe_ocean_decodeElev(oe_ocean_elevCoord) : 0.0;
    float waterMask = (oe_ocean_hasElev < 0.5) ? 1.0
        : (oe_ocean_remap(elevation, oe_ocean_seaLevel - 0.8, oe_ocean_seaLevel + 0.02, 1.0, 0.0)
            * (1.0 - smoothstep(0.0, 0.10, elevation - oe_ocean_seaLevel)));

#ifdef OE_OCEAN_MASK
    // No bathymetry: shared mask alpha is the land/sea source
    // (stock contract). Valid elevation is never overridden.
    if (oe_ocean_hasElev < 0.5)
        waterMask *= texture(ocean_mask, oe_ocean_maskCoord).a;
#endif
    if (waterMask < 0.02) discard;

    bool elevNodata = (oe_ocean_hasElev < 0.5) || (elevation == 0.0);
    if (elevNodata && oe_ocean_hasElev > 0.5)
    {
        float seaVotes = 0.0; float landVotes = 0.0;
        for (int ring = 0; ring < 2; ring++)
        {
            float r = (ring == 0) ? 0.0625 : 0.25;
            vec2 offs[8];
            offs[0] = vec2(r, 0.0); offs[1] = vec2(-r, 0.0);
            offs[2] = vec2(0.0, r); offs[3] = vec2(0.0, -r);
            offs[4] = vec2(r, r); offs[5] = vec2(-r, r);
            offs[6] = vec2(r, -r); offs[7] = vec2(-r, -r);
            for (int i = 0; i < 8; i++)
            {
                vec2 uv = clamp(oe_ocean_tilec + offs[i], 0.0, 1.0);
                float e = oe_ocean_elevAtFS(uv);
                if (e > oe_ocean_seaLevel + 1.0) landVotes += 1.0;
                else seaVotes += 1.0;
            }
        }
        if (landVotes > seaVotes) discard;
        waterMask = 1.0;
    }

    float depth = elevNodata ? max(oe_ocean_depth, 10.0) : (oe_ocean_seaLevel - elevation);
    float hDepth = max(depth, 0.25);
    float slant = max(depth, 0.0) / max(dot(V, U), 0.20);
    float cover = 1.0 - exp(-0.045 * slant);
    // Depth-graded body: shallow turquoise to deep blue (presentation
    // over Beer-Lambert cover; baseColor remains the deep anchor).
    float shallowF = (oe_ocean_hasElev > 0.5)
        ? 1.0 - smoothstep(0.5, 18.0, max(depth, 0.0)) : 0.0;
    vec3 bodyCol = mix(oe_ocean_baseColor, vec3(0.13, 0.42, 0.42), shallowF * 0.40);
    color = vec4(bodyCol, waterMask * cover);

    oe_pbr.roughness = 0.28;
    oe_pbr.ao = 1.0;

    if (oe_ocean_waveHeight > 0.0)
    {
        vec2 d0 = length(oe_ocean_windDir) > 0.001
            ? normalize(oe_ocean_windDir)
            : vec2(-0.70710678, -0.70710678);
        vec2 d1 = vec2(d0.x * 0.866025 - d0.y * 0.5, d0.x * 0.5 + d0.y * 0.866025);
        vec2 d2 = vec2(d0.x * 0.866025 + d0.y * 0.5, -d0.x * 0.5 + d0.y * 0.866025);
        vec2 d3 = vec2(d0.x * 0.5 - d0.y * 0.866025, d0.x * 0.866025 + d0.y * 0.5);
        vec2 d4 = vec2(d0.x * 0.5 + d0.y * 0.866025, -d0.x * 0.866025 + d0.y * 0.5);

        float wSpeed = oe_ocean_windSpeed;
        vec2 wDisp = oe_ocean_windDisp;

        float Hs = oe_ocean_seaHs;
        float lamScale = oe_ocean_seaLp / 90.0;
        float ampScale = (Hs * 0.25) / OE_SIGMA_UNIT;
        float shoreMaxFS = max(oe_ocean_shoreWidth, 2.0);
        float offWFS = elevNodata ? 1.0
            : smoothstep(0.5 * shoreMaxFS, 2.5 * shoreMaxFS, depth);
        ampScale *= 1.0 - offWFS * (1.0 - sqrt(1.0 - clamp(oe_ocean_fftMix, 0.0, 1.0)));

        float fp = max(length(fwidth(oe_ocean_waveCoord)), 0.001);
        vec2 dPdx = dFdx(oe_ocean_waveCoord);
        vec2 dPdy = dFdy(oe_ocean_waveCoord);
        float fftMipVar = 0.0;
        float nyquistCutFS = max(fp, 0.1); // fade 4 -> 2 pixels per wave

        float eta = 0.0;
        float etaLong = 0.0; // bands 0-3 only: swell relief, no camo patches
        vec2 chopFS = vec2(0.0);
        vec2 chopFFTFS = vec2(0.0); // FFT D' (lambda already applied on the CPU)
        vec2 gradEta = vec2(0.0);
        vec2 p = oe_ocean_waveCoord;
        float t = oe_ocean_time;

        mat2 warpJ;
        vec2 pa = oe_ocean_warp(p, warpJ);

        OE_Band band0 = oe_ocean_band(303.8 * lamScale, 0.0041, ampScale, hDepth, nyquistCutFS);
        oe_ocean_evalDir(pa, d0, 0.000, t, band0, 1.0, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d1, 5.791, t, band0, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d2, 0.360, t, band0, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d3, 3.507, t, band0, 0.5, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d4, 2.348, t, band0, 0.5, eta, gradEta, chopFS);

        OE_Band band1 = oe_ocean_band(202.5 * lamScale, 0.0651, ampScale, hDepth, nyquistCutFS);
        oe_ocean_evalDir(pa, d0, 2.849, t, band1, 1.0, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d1, 3.934, t, band1, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d2, 1.040, t, band1, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d3, 2.068, t, band1, 0.5, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d4, 3.391, t, band1, 0.5, eta, gradEta, chopFS);

        OE_Band band2 = oe_ocean_band(135.0 * lamScale, 0.1771, ampScale, hDepth, nyquistCutFS);
        oe_ocean_evalDir(pa, d0, 6.104, t, band2, 1.0, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d1, 5.160, t, band2, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d2, 1.125, t, band2, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d3, 6.253, t, band2, 0.5, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d4, 5.127, t, band2, 0.5, eta, gradEta, chopFS);

        OE_Band band3 = oe_ocean_band(90.0 * lamScale, 0.2206, ampScale, hDepth, nyquistCutFS);
        oe_ocean_evalDir(pa, d0, 2.776, t, band3, 1.0, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d1, 5.824, t, band3, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d2, 2.728, t, band3, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d3, 4.048, t, band3, 0.5, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d4, 2.027, t, band3, 0.5, eta, gradEta, chopFS);

        etaLong = eta;

        OE_Band band4 = oe_ocean_band(60.0 * lamScale, 0.1942, ampScale, hDepth, nyquistCutFS);
        oe_ocean_evalDir(pa, d0, 4.778, t, band4, 1.0, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d1, 3.494, t, band4, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d2, 4.152, t, band4, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d3, 2.635, t, band4, 0.5, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d4, 0.853, t, band4, 0.5, eta, gradEta, chopFS);

        OE_Band band5 = oe_ocean_band(40.0 * lamScale, 0.1465, ampScale, hDepth, nyquistCutFS);
        oe_ocean_evalDir(pa, d0, 2.076, t, band5, 1.0, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d1, 3.112, t, band5, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d2, 0.002, t, band5, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d3, 1.017, t, band5, 0.5, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d4, 2.640, t, band5, 0.5, eta, gradEta, chopFS);

        OE_Band band6 = oe_ocean_band(26.7 * lamScale, 0.1031, ampScale, hDepth, nyquistCutFS);
        oe_ocean_evalDir(pa, d0, 6.189, t, band6, 1.0, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d1, 4.545, t, band6, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d2, 1.795, t, band6, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d3, 2.627, t, band6, 0.5, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d4, 1.260, t, band6, 0.5, eta, gradEta, chopFS);

        OE_Band band7 = oe_ocean_band(17.8 * lamScale, 0.0705, ampScale, hDepth, nyquistCutFS);
        oe_ocean_evalDir(pa, d0, 3.619, t, band7, 1.0, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d1, 6.167, t, band7, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d2, 5.784, t, band7, 0.866025, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d3, 2.955, t, band7, 0.5, eta, gradEta, chopFS);
        oe_ocean_evalDir(pa, d4, 4.827, t, band7, 0.5, eta, gradEta, chopFS);

        gradEta = gradEta * warpJ; // analytic part only, before FFT
        if (oe_ocean_choppy > 0.5)
        {
            // X = p + D(p): world gradient = M^-T grad_p, M = I + dD/dp
            mat2 M = mat2(1.0) + (oe_ocean_choppyFactor * oe_ocean_lodFade)
                * (oe_ocean_jac * warpJ);
            if (determinant(M) > 0.2) gradEta = gradEta * inverse(M);
        }

        if (oe_ocean_fftMix > 0.0 && offWFS > 0.001)
        {
            vec2 n0 = vec2(textureSize(oe_ocean_fftA0, 0));
            vec2 n1 = vec2(textureSize(oe_ocean_fftA1, 0));
            vec2 o0 = vec2(0.5) / n0;
            vec2 o1 = vec2(0.5) / n1;
            vec2 g0x = oe_ocean_rot(dPdx, -0.401) * (2.828 * 0.83 / oe_ocean_fftL.x); // mip bias 1.5
            vec2 g0y = oe_ocean_rot(dPdy, -0.401) * (2.828 * 0.83 / oe_ocean_fftL.x);
            vec2 g1x = oe_ocean_rot(dPdx, 0.646) * (2.828 * 1.31 / oe_ocean_fftL.y);
            vec2 g1y = oe_ocean_rot(dPdy, 0.646) * (2.828 * 1.31 / oe_ocean_fftL.y);
            vec2 dsp = oe_ocean_rot(textureGrad(oe_ocean_fftA0,
                    oe_ocean_rot(p, -0.401) * 0.83 / oe_ocean_fftL.x + o0, g0x, g0y).gb, 0.401) / 0.83
                + oe_ocean_rot(textureGrad(oe_ocean_fftA1,
                    oe_ocean_rot(p, 0.646) * 1.31 / oe_ocean_fftL.y + o1, g1x, g1y).gb, -0.646) / 1.31;
            vec2 pu = p - dsp;
            vec4 fa0 = textureGrad(oe_ocean_fftA0,
                oe_ocean_rot(pu, -0.401) * 0.83 / oe_ocean_fftL.x + o0, g0x, g0y);
            vec4 fa1 = textureGrad(oe_ocean_fftA1,
                oe_ocean_rot(pu, 0.646) * 1.31 / oe_ocean_fftL.y + o1, g1x, g1y);
            vec4 fb0 = textureGrad(oe_ocean_fftB0,
                oe_ocean_rot(pu, -0.401) * 0.83 / oe_ocean_fftL.x + o0, g0x, g0y);
            vec4 fb1 = textureGrad(oe_ocean_fftB1,
                oe_ocean_rot(pu, 0.646) * 1.31 / oe_ocean_fftL.y + o1, g1x, g1y);
            eta += offWFS * (fa0.r + fa1.r);
            gradEta += offWFS * (0.83 * oe_ocean_rot(fb0.rg, 0.401)
                + 1.31 * oe_ocean_rot(fb1.rg, -0.646));
            chopFFTFS = offWFS * (oe_ocean_rot(fa0.gb, 0.401) / 0.83
                + oe_ocean_rot(fa1.gb, -0.646) / 1.31);
            fftMipVar = offWFS * (0.83 * 0.83 * max(fb0.b - dot(fb0.rg, fb0.rg), 0.0)
                + 1.31 * 1.31 * max(fb1.b - dot(fb1.rg, fb1.rg), 0.0));
        }

        float kPeak = 6.2831853 / max(90.0 * lamScale, 1.0);
        float ksEff = oe_ocean_shoalingKs(oe_ocean_localK(kPeak, hDepth), kPeak, hDepth);
        float breakScale = (oe_ocean_hasElev > 0.5)
            ? clamp(0.55 * max(depth, 0.0) / max(Hs * ksEff, 0.01), 0.0, 1.0)
            : 1.0;
        eta *= breakScale;
        etaLong *= breakScale;
        gradEta *= breakScale;
        // Footprint LOD: unresolved detail transfers to roughness
        // before the tile boundary so both sides converge (pattern).
        float farDetail = 1.0 - smoothstep(3.0, 40.0, fp);

        // Near-shore wave refraction by rotating summed gradEta
        float shoreMaxDepth = max(oe_ocean_shoreWidth, 2.0);
        float shoreF = 0.0;
        vec2 shoreDir = d0;
        if (OE_OCEAN_SHORE == 1 && oe_ocean_hasElev > 0.5 && depth > 0.05 && depth < shoreMaxDepth)
        {
            vec2 uvE = clamp(oe_ocean_tilec + vec2(0.0625, 0.0), 0.0, 1.0);
            vec2 uvW = clamp(oe_ocean_tilec - vec2(0.0625, 0.0), 0.0, 1.0);
            vec2 uvN = clamp(oe_ocean_tilec + vec2(0.0, 0.0625), 0.0, 1.0);
            vec2 uvS = clamp(oe_ocean_tilec - vec2(0.0, 0.0625), 0.0, 1.0);
            float tileSpan = 20037508.0 / exp2(max(oe_ocean_level, 1.0));
            float spanE = (uvE.x - uvW.x) * tileSpan * oe_ocean_cosLat;
            float spanN = (uvN.y - uvS.y) * tileSpan;
            if (spanE > 1.0 && spanN > 1.0)
            {
                vec2 gWorld = vec2(
                    (oe_ocean_elevAtFS(uvE) - oe_ocean_elevAtFS(uvW)) / spanE,
                    (oe_ocean_elevAtFS(uvN) - oe_ocean_elevAtFS(uvS)) / spanN
                );
                float gl2 = dot(gWorld, gWorld);
                if (gl2 > 1e-10)
                {
                    shoreDir = gWorld * inversesqrt(gl2);
                    float cRatio = clamp(band3.k0 / max(band3.k, band3.k0), 0.0, 1.0);
                    float sinRef = abs(d0.x * shoreDir.y - d0.y * shoreDir.x);
                    float thetaRef = asin(clamp(sinRef, 0.0, 1.0));
                    float thetaLoc = asin(clamp(sinRef * cRatio, 0.0, 1.0));
                    shoreF = (thetaRef > 1e-4)
                        ? clamp((thetaRef - thetaLoc) / thetaRef, 0.0, 1.0)
                        * smoothstep(0.05, 1.2, depth)
                        : 0.0;
                }
            }
        }

        if (shoreF > 0.001)
        {
            float ca = dot(d0, shoreDir);
            float sa = d0.x * shoreDir.y - d0.y * shoreDir.x;
            float ang = atan(sa, ca) * shoreF;
            float cA = cos(ang), sA = sin(ang);
            gradEta = vec2(gradEta.x * cA - gradEta.y * sA,
                gradEta.x * sA + gradEta.y * cA);
        }

        vec2 pChop = p;
        if (oe_ocean_choppy > 0.5)
        {
            vec2 D = oe_ocean_choppyFactor * chopFS + chopFFTFS;
            float dLen = length(D);
            float maxD = max(oe_ocean_swellWavelength * 0.12, 2.0);
            if (dLen > maxD) D *= maxD / dLen;
            pChop += D;
        }

        // Capillary micro-normal: 3 analytic directions, wavelengths
        // 2.3/0.9/0.37 m, footprint-gated so unresolved variance goes
        // to roughness instead of aliasing (near sparkle, far calm).
        {
            float microAmp = 0.055 * clamp(wSpeed / 10.0, 0.25, 1.6)
                * clamp(oe_ocean_detailStrength, 0.0, 1.0) / 0.35;
            vec2 mp = pChop - wDisp * 0.55;
            float g1 = 1.0 - smoothstep(0.55, 1.15, fp);
            float g2 = 1.0 - smoothstep(0.22, 0.45, fp);
            float g3 = 1.0 - smoothstep(0.09, 0.19, fp);
            if (g1 > 0.001)
            {
                // break the fixed 3-sine grid near the camera
                float warp = 6.2832 * oe_ocean_vnoise(mp * 0.13);
                vec2 m1 = vec2(d0.x * 0.94 - d0.y * 0.34, d0.x * 0.34 + d0.y * 0.94);
                vec2 m2 = vec2(d0.x * 0.71 + d0.y * 0.71, -d0.x * 0.71 + d0.y * 0.71);
                vec2 m3 = vec2(d0.x * 0.34 + d0.y * 0.94, -d0.x * 0.94 + d0.y * 0.34);
                gradEta += microAmp * (
                    m1 * (g1 * cos(dot(m1, mp) * 2.73 - t * 5.2 + warp))
                    + m2 * (g2 * 0.7 * cos(dot(m2, mp) * 6.98 - t * 8.3 + 1.7 + 1.7 * warp))
                    + m3 * (g3 * 0.45 * cos(dot(m3, mp) * 16.98 - t * 12.6 + 4.1 + 1.7 * warp)));
            }
        }
        float normalBlend = 1.0; // waves are already filtered per mode
        float mssCM = 0.003 + 0.00512 * max(wSpeed, 0.0);
        float bs2 = breakScale * breakScale;
        float mssSub = max(mssCM - oe_ocean_varAll * bs2, 0.001)
            + oe_ocean_varLost * bs2 + fftMipVar;
        oe_pbr.roughness = clamp(sqrt(sqrt(mssSub)), 0.05, 0.60);
        float fresnel = 0.0;
        // Not gated: reflection/alpha below are not weighted by normalBlend,
        // so a gate here cuts a hard line at fp ~100 m/pixel.
        {
            vec3 nTangent = normalize(vec3(-gradEta.x, -gradEta.y, 1.0));
            vec3 nView = normalize(oe_ocean_normalMatrix * nTangent);
            vp_Normal = normalize(mix(vp_Normal, nView, normalBlend));

            float dotEN = clamp(dot(V, nView), 0.0, 1.0);
            float sv = sqrt(0.5 * mssSub);
            fresnel = 0.0204 + 0.9796 * pow(1.0 - dotEN, 5.0 * exp(-2.69 * sv))
                / (1.0 + 22.7 * pow(sv, 1.5));
            vec3 R = reflect(-V, nView);
            float skyF = clamp(dot(R, U) * 0.5 + 0.5, 0.0, 1.0);
            vec3 envCol = mix(vec3(0.72, 0.82, 0.90), vec3(0.20, 0.42, 0.68),
                pow(skyF, 0.65));
            if (oe_ocean_reflection > 0.5)
            {
                vec4 rc = oe_ocean_reflectionMatrix * vec4(oe_ocean_viewPos, 1.0);
                vec2 ruv = rc.xy / max(rc.w, 1e-6) + gradEta * 0.35;
                if (all(greaterThanEqual(ruv, vec2(0.0))) && all(lessThanEqual(ruv, vec2(1.0))))
                    envCol = texture(oe_ocean_reflectionTex, ruv).rgb;
            }
            // Reflection variation tied to real wave slope, not value
            // noise: the 50 m noise cells painted camouflage blotches
            // unrelated to eta/gradEta (V81). Slope faces reflect more.
            float slopeF = smoothstep(0.04, 0.30, length(gradEta));
            float detailScale = clamp(oe_ocean_detailStrength, 0.0, 1.0) / 0.35;
            float fresnelDyn = fresnel * mix(1.0, mix(0.90, 1.10, slopeF), detailScale * farDetail);
            color.rgb = mix(color.rgb, envCol, clamp(fresnelDyn, 0.0, 1.0));
            color.a = max(color.a, waterMask * clamp(max(cover, fresnel), 0.0, 1.0));

            vec2 ripUv = (pChop - wDisp * 0.9) * 0.36 + d0 * (t * 1.0);
            float microVar = (oe_ocean_vnoiseP(ripUv, vec2(2262.0)) - 0.5) * 0.02 * detailScale * farDetail;
            oe_pbr.roughness = clamp(oe_pbr.roughness + microVar, 0.03, 0.60);
        }

        // Shallow water caustics
        if (oe_ocean_hasElev > 0.5 && depth > 0.05 && depth < 15.0)
        {
            float caustF = (1.0 - smoothstep(1.0, 15.0, depth))
                * smoothstep(0.05, 0.6, depth)
                * (1.0 - smoothstep(400.0, 1500.0, oe_ocean_range));
            float caust = oe_ocean_caustics(pChop, t) * caustF;
            color.rgb += vec3(0.22, 0.42, 0.45) * caust;
        }

        // Aircraft shadow blob (presentation)
        if (oe_ocean_aircraft.w > 0.001)
        {
            vec2 dAc = pChop - oe_ocean_aircraft.xy;
            float wrapLen = oe_ocean_wrapLen();
            dAc -= wrapLen * round(dAc / wrapLen);
            float along = dot(dAc, oe_ocean_aircraftDir);
            float across = dot(dAc, vec2(-oe_ocean_aircraftDir.y, oe_ocean_aircraftDir.x));
            float alt = max(oe_ocean_aircraft.z, 0.0);
            float sigA = 18.0 + alt * 0.06;
            float sigC = 7.0 + alt * 0.035;
            float blob = exp(-0.5 * ((along * along) / (sigA * sigA)
                + (across * across) / (sigC * sigC)));
            float altFade = 1.0 - smoothstep(300.0, 2500.0, alt);
            float crestBreak = clamp(0.75 + eta / max(Hs, 0.01) * 0.5, 0.35, 1.0);
            color.rgb *= 1.0 - blob * altFade * crestBreak
                * clamp(oe_ocean_aircraft.w, 0.0, 1.0) * 0.55;
        }

        // SSS crest backlight (presentation)
        float sss = clamp(etaLong / max(Hs * 0.7, 0.01), 0.0, 1.0)
            * pow(1.0 - clamp(dot(V, U), 0.0, 1.0), 2.0) * 0.08;
        color.rgb += vec3(0.10, 0.35, 0.32) * sss;

        // WHITECAP MODEL (Monahan coverage + slope gate + aging + lace)
        float W = clamp(3.84e-6 * pow(max(wSpeed, 0.0), 3.41), 1e-6, 0.6);
        float sigmaEta = max(Hs * 0.25, 0.01);
        float q = 1.0 - W;
        float zW = (q < 0.5)
            ? -sqrt(-2.0 * log(q)) : sqrt(-2.0 * log(1.0 - q));
        zW = clamp(zW * 0.92, 0.5, 4.0);
        float etaC = (oe_ocean_crestFoamHeight > 0.0)
            ? oe_ocean_crestFoamHeight : sigmaEta * zW;

        float slopeMag = length(gradEta);
        float slopeGate = smoothstep(0.08, 0.30, slopeMag) * 1.6;
        float cPeak = sqrt(OE_G * max(90.0 * lamScale, 1.0) / (2.0 * OE_PI));
        float lambdaC = clamp(pow(12.0 / max(cPeak, 1.0), 1.5), 0.4, 2.0);

        vec2 pFoam = pChop - wDisp * 0.02;
        float uAlong = dot(d0, pFoam);
        float vCross = dot(vec2(-d0.y, d0.x), pFoam);
        float streak = oe_ocean_vnoiseP(vec2(vCross * 0.18, uAlong * 0.025), vec2(1131.0, 157.0));
        float agedFoam = smoothstep(etaC, etaC + 0.5 * sigmaEta, eta * 0.8)
            * exp(-0.5) * slopeGate;
        float laceEdge = 0.75 + 0.25 * streak;
        float crestFoam = clamp(max(
            smoothstep(etaC, etaC + 0.5 * sigmaEta, eta) * slopeGate,
            agedFoam) * lambdaC * laceEdge, 0.0, 1.0)
            ;
        crestFoam = mix(crestFoam, W, smoothstep(10.0, 40.0, fp));

        // Near-shore foam
        float shoreFoam = 0.0;
        float breakDepth = max(clamp(Hs / 0.55, 0.5, 6.0),
            max(oe_ocean_shoreWidth, 2.0));
        if (OE_OCEAN_SHORE == 1 && oe_ocean_hasElev > 0.5 && depth > 0.02 && depth < breakDepth)
        {
            float coastPhase = oe_ocean_vnoise(pChop * 0.005) * (2.0 * OE_PI);
            float travel = band3.k * depth * 4.0 - band3.w * t + coastPhase;
            float wavePh = sin(travel) * 0.5 + 0.5;
            float breaker = smoothstep(0.72, 0.96, wavePh)
                * (1.0 - smoothstep(breakDepth * 0.4, breakDepth, depth))
                * smoothstep(0.02, 0.25, depth);
            float swash = (1.0 - smoothstep(0.0, 0.35, depth))
                * (0.5 + 0.5 * sin(t * 0.45 + coastPhase));
            float lace = oe_ocean_vnoise(pChop * 0.09 + vec2(t * 0.05, -t * 0.03));
            shoreFoam = clamp((breaker + swash * 0.8) * (0.6 + 0.4 * lace), 0.0, 1.0)
                * (1.0 - smoothstep(6.0, 45.0, fp));
        }

        float foam = clamp(crestFoam + shoreFoam, 0.0, 1.0) * waterMask;
        if (foam > 0.001)
        {
            float foamTex = mix(0.86, 0.72 + 0.28 * oe_ocean_vnoiseP(
                (pChop - wDisp * 0.35) * 0.55, vec2(3464.0)), farDetail);
            color.rgb = mix(color.rgb, vec3(0.94, 0.97, 0.98),
                clamp(foam * foamTex, 0.0, 1.0) * 0.85);
            color.a = max(color.a, foam * 0.92);
            oe_pbr.roughness = mix(oe_pbr.roughness, 0.62, foam);
        }

        // Crest vs trough relief normalized by Hs
        float shoal = (oe_ocean_hasElev > 0.5 && depth > 0.0 && depth < 8.0)
            ? mix(1.35, 1.0, smoothstep(1.0, 8.0, depth))
            : 1.0;
        // Crest/trough relief from swell etaLong (sigma ~0.17 Hs for
        // bands 0-3, so 0.34 Hs ~ 2 sigma): luminance contrast up,
        // turquoise/dark body-colour paint down -- full-eta paint at
        // 0.20/0.28 was the camouflage (V81). Slope-facing term adds
        // real face contrast along the propagation direction.
        float hNorm = clamp((etaLong / max(Hs * 0.34, 0.1)) * shoal, -1.0, 1.0)
            * (0.35 + 0.65 * (1.0 - smoothstep(30.0, 300.0, fp)));
        float hShape = sign(hNorm) * pow(abs(hNorm), 1.4);
        float face = clamp(-dot(gradEta, d0) * 2.2, -1.0, 1.0);
        color.rgb *= 1.0 + 0.22 * hShape + 0.10 * face * farDetail;
        color.rgb = mix(color.rgb, vec3(0.18, 0.46, 0.44), max(hShape, 0.0) * 0.06);
        color.rgb = mix(color.rgb, vec3(0.02, 0.10, 0.18), max(-hShape, 0.0) * 0.10);
    }

    if (isUnderwater)
    {
        vec3 under = oe_ocean_underwaterEffects(color.rgb, oe_ocean_waveCoord, V, U, oe_ocean_range, oe_ocean_time);
        color = vec4(under, clamp(waterMask * 0.92, 0.0, 1.0));
        oe_pbr.roughness = 0.35;
    }
}