/* osgEarth
 * Copyright 2025 Pelican Mapping
 * MIT License
 */
#include <osgEarth/SimpleOceanLayer>
#include <osgEarth/Shaders>
#include <osgEarth/VirtualProgram>
#include <osgEarth/ImageLayer>
#include <osgEarth/Lighting>
#include <osgEarth/TerrainEngineNode>
#include <osgEarth/SpatialReference>
#include <osgUtil/CullVisitor>
#include <osg/BlendFunc>
#include <osg/CullFace>
#include <osg/PolygonOffset>
#include <osg/Depth>
#include <osg/Texture2D>
#include <osg/Timer>
#include <osg/Math>
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <map>
#include <random>
#include <vector>

using namespace osgEarth;

#define LC "[SimpleOceanLayer] "

//...................................................................
// Embedded SimpleOceanFFT core (osgOcean FFTSimulation port, double precision)
namespace oceanfft
{
    typedef std::complex<double> cplx;
    constexpr double G = 9.81;
    constexpr double TWO_PI = 6.283185307179586476925286766559;

    struct Dir { double x, y; };

    struct FFT2D
    {
        int N = 0;
        std::vector<int> rev;
        std::vector<cplx> tw, col;

        void init(int n)
        {
            N = n;
            rev.assign(n, 0);
            int lg = 0;
            while ((1 << lg) < n) ++lg;
            for (int i = 0; i < n; ++i)
            {
                int r = 0;
                for (int b = 0; b < lg; ++b)
                    if (i & (1 << b)) r |= 1 << (lg - 1 - b);
                rev[i] = r;
            }
            tw.resize(n / 2);
            for (int k = 0; k < n / 2; ++k)
                tw[k] = std::polar(1.0, TWO_PI * k / n);
            col.resize(n);
        }

        void line(cplx* a) const
        {
            for (int i = 0; i < N; ++i)
                if (i < rev[i]) std::swap(a[i], a[rev[i]]);
            for (int len = 2; len <= N; len <<= 1)
            {
                int half = len >> 1, step = N / len;
                for (int i = 0; i < N; i += len)
                    for (int j = 0; j < half; ++j)
                    {
                        cplx u = a[i + j], v = a[i + j + half] * tw[j * step];
                        a[i + j] = u + v;
                        a[i + j + half] = u - v;
                    }
            }
        }

        void inverse2D(cplx* d)
        {
            for (int r = 0; r < N; ++r) line(d + r * N);
            for (int c = 0; c < N; ++c)
            {
                for (int r = 0; r < N; ++r) col[r] = d[r * N + c];
                line(col.data());
                for (int r = 0; r < N; ++r) d[r * N + c] = col[r];
            }
        }
    };

    inline double phillips(double kx, double ky, double U, Dir w, double back)
    {
        double k2 = kx * kx + ky * ky;
        if (k2 < 1e-14) return 0.0;
        double Lw = U * U / G;
        double kdw = kx * w.x + ky * w.y;
        double s = std::exp(-1.0 / (k2 * Lw * Lw)) / (k2 * k2) * (kdw * kdw / k2);
        if (kdw < 0.0) s *= back;
        return s;
    }

    struct Cascade
    {
        int N = 0;
        double L = 0, kMin = 0, kMax = 0, dk = 0;
        std::vector<double> kx, ky, kl, omega, amp;
        std::vector<cplx> xi, c1, c2, c3;
        std::vector<char> keep;
        FFT2D fft;
        std::vector<float> outA, outB; // RGBA texels: A=(h,Dx',Dy',J) B=(sx,sy,s^2,0)

        static inline int sgnIndex(int i, int N) { return i < N / 2 ? i : i - N; }

        void setup(int n, double len, double kmin, double kmax,
            double depth, double loopTime, uint32_t seed)
        {
            N = n; L = len; kMin = kmin; kMax = kmax; dk = TWO_PI / L;
            size_t M = (size_t)N * N;
            kx.assign(M, 0); ky.assign(M, 0); kl.assign(M, 0);
            omega.assign(M, 0); amp.assign(M, 0); keep.assign(M, 0);
            xi.resize(M); c1.resize(M); c2.resize(M); c3.resize(M);
            outA.assign(M * 4, 0.f); outB.assign(M * 4, 0.f);
            fft.init(N);
            std::mt19937 rng(seed);
            std::normal_distribution<double> nd(0.0, 1.0);
            const double w0 = TWO_PI / loopTime;
            for (int iy = 0; iy < N; ++iy)
            {
                for (int ix = 0; ix < N; ++ix)
                {
                    size_t i = (size_t)iy * N + ix;
                    int nx = sgnIndex(ix, N), ny = sgnIndex(iy, N);
                    xi[i] = cplx(nd(rng), nd(rng));
                    kx[i] = dk * nx; ky[i] = dk * ny;
                    kl[i] = std::sqrt(kx[i] * kx[i] + ky[i] * ky[i]);
                    bool nyq = (ix == N / 2) || (iy == N / 2);
                    keep[i] = (!nyq && kl[i] > 0.0 && kl[i] >= kMin && kl[i] < kMax) ? 1 : 0;
                    double w = std::sqrt(G * kl[i] * std::tanh(std::min(kl[i] * depth, 50.0)));
                    omega[i] = std::floor(w / w0) * w0;
                }
            }
        }

        double spectrumSum(double U, Dir w, double back) const
        {
            double s = 0;
            for (size_t i = 0; i < kl.size(); ++i)
                if (keep[i]) s += phillips(kx[i], ky[i], U, w, back) * dk * dk;
            return s;
        }

        double slopeSum(double U, Dir w, double back) const
        {
            double s = 0;
            for (size_t i = 0; i < kl.size(); ++i)
                if (keep[i]) s += kl[i] * kl[i] * phillips(kx[i], ky[i], U, w, back) * dk * dk;
            return s;
        }

        void setAmplitudes(double A, double U, Dir w, double back)
        {
            for (size_t i = 0; i < kl.size(); ++i)
                amp[i] = keep[i] ? std::sqrt(0.5 * A * phillips(kx[i], ky[i], U, w, back) * dk * dk) : 0.0;
        }

        void evaluate(double t, double lambda)
        {
            const cplx I(0, 1);
            const int M = N * N;
            for (int iy = 0; iy < N; ++iy)
            {
                for (int ix = 0; ix < N; ++ix)
                {
                    int i = iy * N + ix;
                    int j = ((N - iy) % N) * N + ((N - ix) % N);
                    if (!keep[i]) { c1[i] = c2[i] = c3[i] = 0; continue; }
                    cplx e = std::polar(1.0, -omega[i] * t);
                    cplx hk = xi[i] * amp[i] * e + std::conj(xi[j] * amp[j]) * std::conj(e);
                    double kxn = kx[i] / kl[i], kyn = ky[i] / kl[i];
                    c1[i] = hk * (1.0 - kx[i]);                   // h + i sx
                    c2[i] = hk * (I * ky[i] + kxn);               // sy + i Dx
                    c3[i] = hk * (I * (-kyn));                    // Dy (Jacobian channel unused)
                }
            }
            fft.inverse2D(c1.data());
            fft.inverse2D(c2.data());
            fft.inverse2D(c3.data());
            for (int i = 0; i < M; ++i)
            {
                double h = c1[i].real(), sx = c1[i].imag();
                double sy = c2[i].real(), Dx = c2[i].imag();
                double Dy = c3[i].real();
                float* A = &outA[(size_t)i * 4];
                float* B = &outB[(size_t)i * 4];
                A[0] = (float)h;
                A[1] = (float)(-lambda * Dx);
                A[2] = (float)(-lambda * Dy);
                A[3] = 1.0f; // reserved; Jacobian foam not used
                B[0] = (float)sx;
                B[1] = (float)sy;
                B[2] = (float)(sx * sx + sy * sy);
                B[3] = 0.f;
            }
        }

        float sampleA(double x, double y, int ch) const { return sample(outA, x, y, ch); }
        float sampleB(double x, double y, int ch) const { return sample(outB, x, y, ch); }

        float sample(const std::vector<float>& arr, double x, double y, int ch) const
        {
            double u = x / L * N, v = y / L * N;
            double fu = std::floor(u), fv = std::floor(v);
            double tu = u - fu, tv = v - fv;
            int x0 = ((int)fu % N + N) % N, y0 = ((int)fv % N + N) % N;
            int x1 = (x0 + 1) % N, y1 = (y0 + 1) % N;
            auto at = [&](int X, int Y) { return arr[((size_t)Y * N + X) * 4 + ch]; };
            return (float)((1 - tv) * ((1 - tu) * at(x0, y0) + tu * at(x1, y0))
                + tv * ((1 - tu) * at(x0, y1) + tu * at(x1, y1)));
        }
    };
}

//...................................................................

namespace
{
    osg::Vec2f windDirVector(float degreesToward)
    {
        double r = osg::DegreesToRadians(degreesToward);
        return osg::Vec2f((float)std::sin(r), (float)std::cos(r));
    }

    constexpr double WIND_DISP_WRAP_METERS = 6283.185307179586;

    double wrapWindDisp(double v)
    {
        double m = std::fmod(v, WIND_DISP_WRAP_METERS);
        if (m < 0.0) m += WIND_DISP_WRAP_METERS;
        return m;
    }

    void computeTargetSeaState(double U, double baseHs, double baseLp, double fetch,
        double& outHs, double& outLp)
    {
        double uR = std::max(U, 0.0) / 12.0;
        double lamScale = osg::clampBetween(baseLp / 90.0, 0.25, 4.0)
            * osg::clampBetween(uR * uR, 0.35, 2.5);
        double targetHs = std::max(0.0, baseHs) * uR * uR;
        if (fetch > 0.0 && U > 0.1)
        {
            double hsF = 0.0016 * U * std::sqrt(fetch / oceanfft::G);
            double fp = 3.5 * (oceanfft::G / U) * std::pow(oceanfft::G * fetch / (U * U), -1.0 / 3.0);
            double lpF = oceanfft::G / (2.0 * osg::PI * fp * fp);
            targetHs = std::min(targetHs, hsF);
            lamScale = std::min(lamScale, lpF / 90.0);
        }
        outHs = targetHs;
        outLp = 90.0 * lamScale;
    }
}

//...................................................................

struct SimpleOceanLayer::FftRuntime
{
    static constexpr unsigned RING = 8;
    oceanfft::Cascade casc[2];
    unsigned N = 0;
    double L0 = 0.0, L1 = 0.0;
    bool built = false;
    bool texReady = false;
    TextureImageUnitReservation units[4];
    TextureImageUnitReservation reflUnit;     // reflection RTT unit (was hard-coded 7)
    osg::ref_ptr<osg::Texture2D> reflTex;     // app texture, kept to re-bind after reservation
    int reflBoundUnit = -1;                   // unit the texture is currently attached to
    double lastLayerTime = 0.0;               // fmod(t,3600) of the last FFT evaluation
    bool warnedNoFft = false;
    osg::ref_ptr<osg::Image> img[RING][2][2];
    osg::ref_ptr<osg::Texture2D> tex[RING][2][2];
    unsigned nextSlot = 0;
    int currentSlot = -1;
    float mixEff = 0.0f;

    static unsigned floorPow2(unsigned v)
    {
        unsigned p = 16;
        while (p * 2 <= v && p < 128) p *= 2;
        return p;
    }

    void build(unsigned n, double depth, double wrapLen)
    {
        N = floorPow2(n);
        L0 = wrapLen / 160.0;
        L1 = wrapLen / 1537.0;
        const double kSplit = 0.5 * oceanfft::TWO_PI / (4.0 * L0 / N);
        casc[0].setup((int)N, L0, 0.0, kSplit, std::max(depth, 1.0), 3600.0, 0x5EA0u);
        casc[1].setup((int)N, L1, kSplit, 1e9, std::max(depth, 1.0), 3600.0, 0xCA11u);
        for (unsigned slot = 0; slot < RING; ++slot)
        {
            for (int cI = 0; cI < 2; ++cI)
            {
                for (int tI = 0; tI < 2; ++tI)
                {
                    osg::Image* im = new osg::Image();
                    im->allocateImage((int)N, (int)N, 1, GL_RGBA, GL_FLOAT);
                    im->setInternalTextureFormat(GL_RGBA16F_ARB);
                    im->setDataVariance(osg::Object::DYNAMIC);
                    std::memset(im->data(), 0, (size_t)N * N * 16);
                    osg::Texture2D* tx = new osg::Texture2D(im);
                    tx->setInternalFormat(GL_RGBA16F_ARB);
                    tx->setWrap(osg::Texture::WRAP_S, osg::Texture::REPEAT);
                    tx->setWrap(osg::Texture::WRAP_T, osg::Texture::REPEAT);
                    tx->setFilter(osg::Texture::MIN_FILTER, osg::Texture::LINEAR_MIPMAP_LINEAR);
                    tx->setFilter(osg::Texture::MAG_FILTER, osg::Texture::LINEAR);
                    tx->setMaxAnisotropy(8.0f);
                    tx->setUseHardwareMipMapGeneration(true);
                    tx->setResizeNonPowerOfTwoHint(false);
                    tx->setUnRefImageDataAfterApply(false);
                    tx->setDataVariance(osg::Object::DYNAMIC);
                    img[slot][cI][tI] = im;
                    tex[slot][cI][tI] = tx;
                }
            }
        }
        built = true;
        currentSlot = -1;
        mixEff = 0.0f;
    }

    void releaseUnits()
    {
        reflUnit.release();
        for (int i = 0; i < 4; ++i) units[i].release();
        texReady = false;
        mixEff = 0.0f;
    }

    bool update(double mix, double seaHs, double seaLp,
        const osg::Vec2d& windDir, double t, double lambda)
    {
        mixEff = 0.0f;
        if (!built || !texReady || mix <= 0.0 || seaHs <= 0.0)
            return false;
        oceanfft::Dir dir{ windDir.x(), windDir.y() };
        const double dl = std::sqrt(dir.x * dir.x + dir.y * dir.y);
        if (dl > 1e-6) { dir.x /= dl; dir.y /= dl; }
        else { dir.x = -0.70710678; dir.y = -0.70710678; }

        const double Lp = std::max(seaLp, 5.0);
        const double U = std::sqrt(oceanfft::G * Lp / (oceanfft::TWO_PI * std::sqrt(2.0)));
        const double HsFFT = seaHs * std::sqrt(mix);
        const double back = 0.35;
        const double sum = casc[0].spectrumSum(U, dir, back)
            + casc[1].spectrumSum(U, dir, back);
        const double A = sum > 0.0
            ? (HsFFT * 0.25) * (HsFFT * 0.25) / (2.0 * sum) : 0.0;
        casc[0].setAmplitudes(A, U, dir, back);
        casc[1].setAmplitudes(A, U, dir, back);
        casc[0].evaluate(t, lambda);
        casc[1].evaluate(t, lambda);
        lastLayerTime = std::fmod(t, 3600.0);
        currentSlot = (int)(nextSlot++ % RING);
        const size_t bytes = (size_t)N * N * 16;
        for (int cI = 0; cI < 2; ++cI)
        {
            std::memcpy(img[currentSlot][cI][0]->data(), casc[cI].outA.data(), bytes);
            std::memcpy(img[currentSlot][cI][1]->data(), casc[cI].outB.data(), bytes);
            img[currentSlot][cI][0]->dirty();
            img[currentSlot][cI][1]->dirty();
        }
        mixEff = (float)mix;
        return true;
    }

    void bind(osg::StateSet* ss) const
    {
        if (!ss || !texReady || mixEff <= 0.0f || currentSlot < 0)
            return;
        static const char* names[4] = {
            "oe_ocean_fftA0", "oe_ocean_fftB0", "oe_ocean_fftA1", "oe_ocean_fftB1" };
        for (int cI = 0; cI < 2; ++cI)
        {
            for (int tI = 0; tI < 2; ++tI)
            {
                const int idx = cI * 2 + tI;
                const int u = units[idx].unit();
                ss->setTextureAttributeAndModes(
                    u, tex[currentSlot][cI][tI].get(), osg::StateAttribute::ON);
                ss->getOrCreateUniform(names[idx], osg::Uniform::SAMPLER_2D)->set(u);
            }
        }
    }
};

//...................................................................

struct SimpleOceanLayer::CameraStates
{
    struct Cam
    {
        std::array<osg::ref_ptr<osg::StateSet>, 16> ss;
        std::array<osg::ref_ptr<osg::Uniform>, 16> alt;
        unsigned next = 0;
        osg::observer_ptr<const osg::Camera> cam;
    };
    std::map<const osg::Camera*, Cam> cams;
    unsigned pruneCounter = 0;
    std::array<osg::ref_ptr<osg::StateSet>, 16> fallbackSs;
    std::array<osg::ref_ptr<osg::Uniform>, 16> fallbackAlt;
    unsigned fallbackNext = 0;

    osg::StateSet* get(const osg::Camera* camera, float relativeAlt,
        const FftRuntime* fft)
    {
        if (!camera)
        {
            const unsigned i = fallbackNext++ % (unsigned)fallbackSs.size();
            if (!fallbackSs[i].valid())
            {
                fallbackSs[i] = new osg::StateSet();
                fallbackSs[i]->setDataVariance(osg::Object::DYNAMIC);
                fallbackAlt[i] = new osg::Uniform(
                    osg::Uniform::FLOAT, "oe_ocean_cameraAlt");
                fallbackAlt[i]->setDataVariance(osg::Object::DYNAMIC);
                fallbackSs[i]->addUniform(fallbackAlt[i].get());
            }
            fallbackAlt[i]->set(0.0f);
            if (fft) fft->bind(fallbackSs[i].get());
            return fallbackSs[i].get();
        }

        if (++pruneCounter % 4096u == 0u)
        {
            for (auto it = cams.begin(); it != cams.end();)
            {
                if (it->first != camera && !it->second.cam.valid())
                    it = cams.erase(it);
                else
                    ++it;
            }
        }

        Cam& c = cams[camera];
        c.cam = camera;
        const unsigned i = c.next++ % (unsigned)c.ss.size();
        if (!c.ss[i].valid())
        {
            c.ss[i] = new osg::StateSet();
            c.ss[i]->setDataVariance(osg::Object::DYNAMIC);
            c.alt[i] = new osg::Uniform(osg::Uniform::FLOAT, "oe_ocean_cameraAlt");
            c.alt[i]->setDataVariance(osg::Object::DYNAMIC);
            c.ss[i]->addUniform(c.alt[i].get());
        }
        c.alt[i]->set(relativeAlt);
        if (fft) fft->bind(c.ss[i].get());
        return c.ss[i].get();
    }
};

SimpleOceanLayer::~SimpleOceanLayer() = default;

Config
SimpleOceanLayer::Options::getConfig() const
{
    Config conf = VisibleLayer::Options::getConfig();
    conf.set("max_altitude", _maxAltitude);
    conf.set("sea_level", _seaLevel);
    conf.set("wind_direction", _windDirection);
    conf.set("wind_speed", _windSpeed);
    conf.set("wave_height", _waveHeight);
    conf.set("swell_wavelength", _swellWavelength);
    conf.set("min_level", _minLevel);
    conf.set("max_level", _maxLevel);
    conf.set("depth", _depth);
    conf.set("choppy", _choppy);
    conf.set("choppy_factor", _choppyFactor);
    conf.set("crest_foam_height", _crestFoamHeight);
    conf.set("fetch", _fetch);
    conf.set("shore_width", _shoreWidth);
    conf.set("growth_lag", _growthLag);
    conf.set("detail_strength", _detailStrength);
    conf.set("fft_mix", _fftMix);
    conf.set("fft_resolution", _fftResolution);
    conf.set("fft_choppy", _fftChoppy);
    conf.set("color", _color);
    maskLayer().set(conf, "mask_layer");
    conf.set("use_bathymetry", _useBathymetry);
    conf.set("texture", _textureURI);
    conf.set("texture_lod", _textureLOD);
    return conf;
}

void
SimpleOceanLayer::Options::fromConfig(const Config& conf)
{
    maxAltitude().setDefault(500000.f);
    seaLevel().setDefault(0.0f);
    windDirection().setDefault(225.0f);
    windSpeed().setDefault(10.3f);
    waveHeight().setDefault(2.0f);
    swellWavelength().setDefault(132.0f);
    minLevel().setDefault(0u);
    maxLevel().setDefault(99u);
    depth().setDefault(10000.0f);
    choppy().setDefault(true);
    choppyFactor().setDefault(2.5f);
    crestFoamHeight().setDefault(0.0f);
    fetch().setDefault(0.0f);
    shoreWidth().setDefault(6.0f);
    growthLag().setDefault(true);
    detailStrength().setDefault(0.35f);
    fftMix().setDefault(0.0f);
    fftResolution().setDefault(64u);
    fftChoppy().setDefault(1.0f);
    color().setDefault(Color(0.07f, 0.24f, 0.32f, 1.0f));
    useBathymetry().setDefault(true);
    textureLOD().setDefault(13u);

    conf.get("max_altitude", _maxAltitude);
    conf.get("sea_level", _seaLevel);
    conf.get("wind_direction", _windDirection);
    conf.get("wind_speed", _windSpeed);
    conf.get("wave_height", _waveHeight);
    conf.get("swell_wavelength", _swellWavelength);
    conf.get("min_level", _minLevel);
    conf.get("max_level", _maxLevel);
    conf.get("depth", _depth);
    conf.get("choppy", _choppy);
    conf.get("choppy_factor", _choppyFactor);
    conf.get("crest_foam_height", _crestFoamHeight);
    conf.get("fetch", _fetch);
    conf.get("shore_width", _shoreWidth);
    conf.get("growth_lag", _growthLag);
    conf.get("detail_strength", _detailStrength);
    conf.get("fft_mix", _fftMix);
    conf.get("fft_resolution", _fftResolution);
    conf.get("fft_choppy", _fftChoppy);
    conf.get("color", _color);
    maskLayer().get(conf, "mask_layer");
    conf.get("use_bathymetry", _useBathymetry);
    conf.get("texture", _textureURI);
    conf.get("texture_lod", _textureLOD);
}

//...................................................................

REGISTER_OSGEARTH_LAYER(ocean, SimpleOceanLayer);
REGISTER_OSGEARTH_LAYER(simple_ocean, SimpleOceanLayer);

void
SimpleOceanLayer::init()
{
    VisibleLayer::init();

    this->setName("Simple Ocean");
    setRenderType(RENDERTYPE_TERRAIN_SURFACE);

    osg::StateSet* ss = getOrCreateStateSet();
    ss->setDataVariance(osg::Object::DYNAMIC);

    // Shader loads in prepareForRendering(), not init(): Rex
    // registers the oe_use_shared_layer pragma callback in setMap(),
    // which MapNode runs before prepareForRendering(). Loading here
    // left the pragma unexpanded ("keyword not matched").

    ss->setDefine("OE_TERRAIN_RENDER_ELEVATION", osg::StateAttribute::OFF);
    ss->setDefine("OE_TERRAIN_RENDER_NORMAL_MAP", osg::StateAttribute::OFF);

    ss->addUniform(new osg::Uniform("oe_cloud_enabled", false));
    ss->addUniform(new osg::Uniform("oe_cloud_fade", 0.0f));
    ss->addUniform(new osg::Uniform("oe_cloud_raysEnabled", false));

    ss->setAttributeAndModes(new osg::CullFace(), osg::StateAttribute::OFF);
    ss->setAttributeAndModes(new osg::PolygonOffset(-4.0f, -8.0f), osg::StateAttribute::ON);
    ss->setAttributeAndModes(
        new osg::BlendFunc(osg::BlendFunc::SRC_ALPHA, osg::BlendFunc::ONE_MINUS_SRC_ALPHA),
        osg::StateAttribute::ON);
    ss->setMode(GL_BLEND, osg::StateAttribute::ON);

    ss->setRenderBinDetails(9, "DepthSortedBin");
    ss->setAttributeAndModes(new osg::Depth(osg::Depth::LESS, 0.0, 1.0, false), osg::StateAttribute::ON);

    osg::Material* m = new MaterialGL3();
    m->setAmbient(m->FRONT, osg::Vec4(1, 1, 1, 1));
    m->setDiffuse(m->FRONT, osg::Vec4(1, 1, 1, 1));
    m->setSpecular(m->FRONT, osg::Vec4(1, 1, 1, 1));
    m->setEmission(m->FRONT, osg::Vec4(0, 0, 0, 1));
    m->setShininess(m->FRONT, 32.0);
    ss->setAttributeAndModes(m, 1);
    MaterialCallback().operator()(m, nullptr);

    syncUniformsFromOptions();
    setColor(options().color().get());
    if (!options().textureURI()->empty() || options().surfaceImage().get())
        OE_WARN << LC << "texture/surface image are deprecated and ignored by the spectral ocean model\n";

    ss->getOrCreateUniform("oe_ocean_waveLOD", osg::Uniform::FLOAT)->set((float)_waveLOD);
    {
        double U = std::max(0.0f, options().windSpeed().get());
        computeTargetSeaState(
            U,
            options().waveHeight().get(),
            options().swellWavelength().get(),
            options().fetch().get(),
            _seaHs,
            _seaLp);
        ss->getOrCreateUniform("oe_ocean_seaHs", osg::Uniform::FLOAT)->set((float)_seaHs);
        ss->getOrCreateUniform("oe_ocean_seaLp", osg::Uniform::FLOAT)->set((float)_seaLp);
    }
    ss->getOrCreateUniform("oe_ocean_time", osg::Uniform::FLOAT)->set(0.0f);
    ss->getOrCreateUniform("oe_ocean_windDisp", osg::Uniform::FLOAT_VEC2)->set(osg::Vec2f(0.0f, 0.0f));

    if (!_cams)
        _cams = std::make_shared<CameraStates>();
    if (!_fft)
        _fft = std::make_shared<FftRuntime>();

    ss->getOrCreateUniform("oe_ocean_fftMix", osg::Uniform::FLOAT)->set(0.0f);
    {
        const double wrapLen = 64.0 * 20037508.0 / std::pow(2.0, _waveLOD);
        ss->getOrCreateUniform("oe_ocean_fftL", osg::Uniform::FLOAT_VEC2)->set(
            osg::Vec2f((float)(wrapLen / 160.0), (float)(wrapLen / 1537.0)));
    }
    ss->getOrCreateUniform("oe_ocean_reflection", osg::Uniform::FLOAT)->set(0.0f);
    ss->getOrCreateUniform("oe_ocean_reflectionTex", osg::Uniform::SAMPLER_2D)->set(7);
    ss->getOrCreateUniform("oe_ocean_reflectionMatrix", osg::Uniform::FLOAT_MAT4)->set(osg::Matrix::identity());
    ss->getOrCreateUniform("oe_ocean_aircraft", osg::Uniform::FLOAT_VEC4)->set(osg::Vec4f(0, 0, 0, 0));
    ss->getOrCreateUniform("oe_ocean_aircraftDir", osg::Uniform::FLOAT_VEC2)->set(osg::Vec2f(0, 1));
}

Config
SimpleOceanLayer::getConfig() const
{
    Config conf = VisibleLayer::getConfig();
    conf.merge(options().getConfig());
    return conf;
}

Status
SimpleOceanLayer::openImplementation()
{
    Status parent = VisibleLayer::openImplementation();
    if (parent.isError())
        return parent;
    Status maskStatus = options().maskLayer().open(getReadOptions());
    if (maskStatus.isError())
        OE_WARN << LC << "mask layer failed to open: " << maskStatus.message() << "\n";
    updateMaskLayer();
    return Status::NoError;
}

void
SimpleOceanLayer::updateMaskLayer()
{
    ImageLayer* layer = options().maskLayer().getLayer();
    osg::StateSet* ss = getOrCreateStateSet();
    if (layer && layer->isOpen() && layer->isShared()
        && layer->getSharedTextureUniformName() == "ocean_mask"
        && layer->getSharedTextureMatrixUniformName() == "ocean_mask_matrix")
    {
        ss->setDefine("OE_OCEAN_MASK", "1");
        ss->setDefine("OE_OCEAN_MASK_MATRIX", "1");
    }
    else
    {
        if (layer && layer->isOpen())
            OE_WARN << LC << "mask layer must be shared with shared_sampler=ocean_mask"
                    << " and shared_matrix=ocean_mask_matrix; mask disabled\n";
        ss->removeDefine("OE_OCEAN_MASK");
        ss->removeDefine("OE_OCEAN_MASK_MATRIX");
    }
}

void
SimpleOceanLayer::prepareForRendering(TerrainEngine* engine)
{
    VisibleLayer::prepareForRendering(engine);
    if (!engine)
        return;
    if (!_shaderLoaded)
    {
        osg::StateSet* ss = getOrCreateStateSet();
        VirtualProgram* vp = VirtualProgram::getOrCreate(ss);
        vp->setName(typeid(*this).name());
        Shaders shaders;
        shaders.load(vp, shaders.SimpleOceanLayer);
        _shaderLoaded = true;
    }
    updateMaskLayer();

    std::lock_guard<std::recursive_mutex> lock(_windMutex);
    if (!_fft)
        _fft = std::make_shared<FftRuntime>();

    // Reflection unit: reserved like the FFT units instead of the hard-coded 7. On the
    // classic (non-NVGL) path Rex holds units 0-4, so the FFT reservations land on 5-8
    // and unit 7 would collide (the layer StateSet's texture overrides the MapNode-level
    // FFT bind).
    if (_fft->reflUnit.unit() < 0)
    {
        if (engine->getResources()->reserveTextureImageUnitForLayer(
                _fft->reflUnit, this, "SimpleOcean reflection"))
            bindReflectionUnit();
        else
            OE_WARN << LC << "no free texture image unit for reflection; falling back to unit 7\n";
    }

    if (options().fftMix().get() <= 0.0f || _fft->texReady)
        return;

    bool ok = true;
    for (int i = 0; i < 4; ++i)
    {
        ok = ok && engine->getResources()->reserveTextureImageUnitForLayer(
            _fft->units[i], this, "SimpleOcean FFT");
    }
    if (!ok)
    {
        for (int i = 0; i < 4; ++i) _fft->units[i].release();
        OE_WARN << LC << "no free texture image units for FFT; running analytic-only\n";
        return;
    }

    const double wrapLen = 64.0 * 20037508.0 / std::pow(2.0, _waveLOD);
    _fft->build(options().fftResolution().get(), options().depth().get(), wrapLen);
    _fft->texReady = true;
    if (osg::StateSet* ss = getStateSet())
    {
        ss->getOrCreateUniform("oe_ocean_fftL", osg::Uniform::FLOAT_VEC2)->set(
            osg::Vec2f((float)_fft->L0, (float)_fft->L1));
    }
    OE_INFO << LC << "FFT field ready (" << _fft->N << "^2 x 2 cascades)\n";
}

void
SimpleOceanLayer::addedToMap(const Map* map)
{
    VisibleLayer::addedToMap(map);
    options().maskLayer().addedToMap(map);
    updateMaskLayer();
    bindWindLayer(map);
}

void
SimpleOceanLayer::updateSeaStateLocked(double nowSec, double windSpeed, osg::StateSet* ss) const
{
    double targetHs = 0.0;
    double targetLp = 90.0;
    computeTargetSeaState(
        windSpeed,
        options().waveHeight().get(),
        options().swellWavelength().get(),
        options().fetch().get(),
        targetHs,
        targetLp);

    if (!_hasSeaState || !options().growthLag().get())
    {
        _seaHs = targetHs;
        _seaLp = targetLp;
        _hasSeaState = true;
    }
    else
    {
        double cg = 0.5 * std::sqrt(oceanfft::G * std::max(targetLp, 1.0) / (2.0 * osg::PI));
        double fetch = options().fetch().get();
        double Feff = (fetch > 0.0) ? fetch : 400.0 * std::max(targetLp, 1.0);
        double tau = osg::clampBetween(Feff / std::max(cg, 0.1), 30.0, 1800.0);
        double dt = (_lastGrowthTime < 0.0) ? 0.0 : std::min(std::max(nowSec - _lastGrowthTime, 0.0), 60.0);
        double a = 1.0 - std::exp(-dt / tau);
        _seaHs += (targetHs - _seaHs) * a;
        _seaLp += (targetLp - _seaLp) * a;
    }
    _lastGrowthTime = nowSec;

    if (ss)
    {
        if (osg::Uniform* u = ss->getOrCreateUniform("oe_ocean_seaHs", osg::Uniform::FLOAT))
            u->set((float)_seaHs);
        if (osg::Uniform* u = ss->getOrCreateUniform("oe_ocean_seaLp", osg::Uniform::FLOAT))
            u->set((float)_seaLp);
    }
}

osg::StateSet*
SimpleOceanLayer::getSharedStateSet(osg::NodeVisitor* nv) const
{
    std::lock_guard<std::recursive_mutex> lock(_windMutex);

    const osg::Camera* camera = nullptr;
    float relativeAlt = 0.0f;
    if (osgUtil::CullVisitor* cv = dynamic_cast<osgUtil::CullVisitor*>(nv))
    {
        camera = cv->getCurrentCamera();
        osg::Vec3d eye = cv->getEyePoint();
        double alt = eye.z();
        if (_map && _map->getProfile() && _map->getProfile()->getSRS() && _map->getProfile()->getSRS()->isGeographic())
        {
            osg::Vec3d lla;
            _map->getProfile()->getSRS()->transformFromWorld(eye, lla);
            alt = lla.z();
        }
        relativeAlt = (float)(alt - (double)options().seaLevel().get());
    }

    const osg::FrameStamp* fs = nv ? nv->getFrameStamp() : nullptr;
    const unsigned int frame = fs ? fs->getFrameNumber() : 0xFFFFFFFEu;
    if (fs && frame == _lastWindFrame)
        return _cams ? _cams->get(camera, relativeAlt, _fft.get()) : nullptr;
    _lastWindFrame = frame;

    bindWindLayer(_map);

    osg::StateSet* ss = getStateSet();
    if (ss)
    {
        double t = osg::Timer::instance()->time_s();
        _lastFrameTimeSec = t;
        osg::Vec2d vel = updateSmoothedWind(t);

        if (osg::Uniform* u = ss->getUniform("oe_ocean_time"))
            u->set((float)std::fmod(t, 3600.0));

        if (vel.length2() > 1e-6)
        {
            if (osg::Uniform* u = ss->getUniform("oe_ocean_windDir"))
            {
                osg::Vec2d dir = vel;
                dir.normalize();
                u->set(osg::Vec2f((float)dir.x(), (float)dir.y()));
            }
        }

        if (osg::Uniform* u = ss->getUniform("oe_ocean_windSpeed"))
            u->set((float)vel.length());

        updateSeaStateLocked(t, vel.length(), ss);

        if (osg::Uniform* u = ss->getUniform("oe_ocean_windDisp"))
        {
            osg::Vec2d disp = _integratedDisp;
            u->set(osg::Vec2f((float)wrapWindDisp(disp.x()), (float)wrapWindDisp(disp.y())));
        }

        if (_fft)
        {
            const double mix = std::isfinite(options().fftMix().get())
                ? osg::clampBetween((double)options().fftMix().get(), 0.0, 1.0) : 0.0;
            const double lambda = options().choppy().get()
                ? osg::clampBetween((double)options().fftChoppy().get(), 0.0, 2.5) : 0.0;
            if (mix > 0.0 && !_fft->texReady && !_fft->warnedNoFft)
            {
                _fft->warnedNoFft = true;
                OE_WARN << LC << "fft_mix > 0 but no FFT texture units were reserved (the layer was "
                    "prepared with fft_mix = 0, or reservation failed): FFT stays off. Set fft_mix "
                    "in the earth file / options before the layer is added.\n";
            }
            _fft->update(mix, _seaHs, _seaLp, vel, t, lambda);
            ss->getOrCreateUniform("oe_ocean_fftMix", osg::Uniform::FLOAT)
                ->set(_fft->mixEff);
        }
    }

    return _cams ? _cams->get(camera, relativeAlt, _fft.get()) : nullptr;
}

void
SimpleOceanLayer::removedFromMap(const Map* map)
{
    std::lock_guard<std::recursive_mutex> lock(_windMutex);
    _windLayer = nullptr;
    _map = nullptr;
    _hasSmoothedWind = false;
    _lastWindUpdateTime = -1.0;
    _hasSeaState = false;
    _lastGrowthTime = -1.0;
    _integratedDisp = osg::Vec2d(0.0, 0.0);
    if (_fft) { _fft->releaseUnits(); _fft->reflBoundUnit = -1; }
    if (osg::StateSet* ss = getStateSet())
        ss->getOrCreateUniform("oe_ocean_fftMix", osg::Uniform::FLOAT)->set(0.0f);

    VisibleLayer::removedFromMap(map);
}

void
SimpleOceanLayer::syncUniformsFromOptions()
{
    setMaxAltitude(options().maxAltitude().get());
    setSeaLevel(options().seaLevel().get());
    setWindDirection(options().windDirection().get());
    setWindSpeed(options().windSpeed().get());
    setWaveHeight(options().waveHeight().get());
    setSwellWavelength(options().swellWavelength().get());
    setMinLevel(options().minLevel().get());
    setMaxLevel(options().maxLevel().get());
    setDepth(options().depth().get());
    setChoppy(options().choppy().get());
    setChoppyFactor(options().choppyFactor().get());
    setCrestFoamHeight(options().crestFoamHeight().get());
    setFetch(options().fetch().get());
    setShoreWidth(options().shoreWidth().get());
    setGrowthLag(options().growthLag().get());
    setDetailStrength(options().detailStrength().get());
    setFftMix(options().fftMix().get());
    setFftResolution(options().fftResolution().get());
    setFftChoppy(options().fftChoppy().get());
}

void
SimpleOceanLayer::bindWindLayer(const Map* map) const
{
    _map = map;
    WindLayer* found = nullptr;
    if (map)
    {
        std::vector<osg::ref_ptr<WindLayer> > windLayers;
        map->getLayers<WindLayer>(windLayers);
        if (!windLayers.empty() && windLayers[0].valid())
            found = windLayers[0].get();
    }
    osg::ref_ptr<WindLayer> current;
    _windLayer.lock(current);
    if (current.get() != found)
        _windLayer = found;
}

osg::Vec2d
SimpleOceanLayer::computeRawWindVelocity() const
{
    bindWindLayer(_map);
    osg::ref_ptr<WindLayer> windLayer;
    if (_windLayer.lock(windLayer) && windLayer->isOpen())
        return windLayer->getDirectionalVelocity();

    osg::Vec2f d = windDirVector(options().windDirection().get());
    double s = std::max(0.0f, options().windSpeed().get());
    return osg::Vec2d(d.x() * s, d.y() * s);
}

osg::Vec2d
SimpleOceanLayer::updateSmoothedWind(double nowSec) const
{
    osg::Vec2d targetVel = computeRawWindVelocity();

    if (!_hasSmoothedWind)
    {
        _smoothedWindVel = targetVel;
        _hasSmoothedWind = true;
    }
    else
    {
        double dt = nowSec - _lastWindUpdateTime;
        if (dt > 0.0)
        {
            const double k = 0.25;
            _smoothedWindVel += (targetVel - _smoothedWindVel)
                * (1.0 - std::exp(-k * dt));
            _integratedDisp += _smoothedWindVel * std::min(dt, 1.0);
            _integratedDisp.x() = wrapWindDisp(_integratedDisp.x());
            _integratedDisp.y() = wrapWindDisp(_integratedDisp.y());
        }
    }
    _lastWindUpdateTime = nowSec;
    return _smoothedWindVel;
}

osg::Vec2d
SimpleOceanLayer::getWindVelocity() const
{
    std::lock_guard<std::recursive_mutex> lock(_windMutex);
    return updateSmoothedWind(osg::Timer::instance()->time_s());
}

osg::Vec2d
SimpleOceanLayer::getWindDisplacement(double simulationTime) const
{
    bindWindLayer(_map);
    osg::ref_ptr<WindLayer> windLayer;
    if (_windLayer.lock(windLayer) && windLayer->isOpen())
        return windLayer->getDirectionalDisplacement(simulationTime);

    std::lock_guard<std::recursive_mutex> lock(_windMutex);
    return _integratedDisp;
}

void
SimpleOceanLayer::setMaxAltitude(const float& value)
{
    options().maxAltitude() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_maxAltitude", osg::Uniform::FLOAT)->set(value);
}

const float&
SimpleOceanLayer::getMaxAltitude() const
{
    return options().maxAltitude().get();
}

void
SimpleOceanLayer::modifyTileBoundingBox(const TileKey& key, osg::BoundingBox& box) const
{
    float sea = options().seaLevel().get();
    float amp = 5.42f * std::max(0.0f, options().waveHeight().get());
    box.zMax() = osg::maximum(box.zMax(), (osg::BoundingBox::value_type)(sea + amp));
}

void
SimpleOceanLayer::setSeaLevel(const float& value)
{
    options().seaLevel() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_seaLevel", osg::Uniform::FLOAT)->set(value);
}

const float&
SimpleOceanLayer::getSeaLevel() const
{
    return options().seaLevel().get();
}

void
SimpleOceanLayer::setWindDirection(const float& value)
{
    options().windDirection() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_windDir", osg::Uniform::FLOAT_VEC2)->set(windDirVector(value));
}

const float&
SimpleOceanLayer::getWindDirection() const
{
    return options().windDirection().get();
}

void
SimpleOceanLayer::setWindSpeed(const float& value)
{
    options().windSpeed() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_windSpeed", osg::Uniform::FLOAT)->set(value);
}

const float&
SimpleOceanLayer::getWindSpeed() const
{
    return options().windSpeed().get();
}

void
SimpleOceanLayer::setWaveHeight(const float& value)
{
    options().waveHeight() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_waveHeight", osg::Uniform::FLOAT)->set(value);
}

const float&
SimpleOceanLayer::getWaveHeight() const
{
    return options().waveHeight().get();
}

void
SimpleOceanLayer::setSwellWavelength(const float& value)
{
    options().swellWavelength() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_swellWavelength", osg::Uniform::FLOAT)->set(value);
}

const float&
SimpleOceanLayer::getSwellWavelength() const
{
    return options().swellWavelength().get();
}

void
SimpleOceanLayer::setDepth(const float& value)
{
    options().depth() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_depth", osg::Uniform::FLOAT)->set(value);
}

const float&
SimpleOceanLayer::getDepth() const
{
    return options().depth().get();
}

void
SimpleOceanLayer::setChoppy(const bool& value)
{
    options().choppy() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_choppy", osg::Uniform::FLOAT)->set(value ? 1.0f : 0.0f);
}

const bool&
SimpleOceanLayer::getChoppy() const
{
    return options().choppy().get();
}

void
SimpleOceanLayer::setChoppyFactor(const float& value)
{
    options().choppyFactor() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_choppyFactor", osg::Uniform::FLOAT)->set(value);
}

const float&
SimpleOceanLayer::getChoppyFactor() const
{
    return options().choppyFactor().get();
}

void
SimpleOceanLayer::setCrestFoamHeight(const float& value)
{
    options().crestFoamHeight() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_crestFoamHeight", osg::Uniform::FLOAT)->set(value);
}

const float&
SimpleOceanLayer::getCrestFoamHeight() const
{
    return options().crestFoamHeight().get();
}

void
SimpleOceanLayer::setFetch(const float& value)
{
    options().fetch() = value;
    // Fetch is consumed on CPU in computeTargetSeaState (seaHs/seaLp);
    // the shader intentionally has no oe_ocean_fetch uniform.
}

const float&
SimpleOceanLayer::getFetch() const
{
    return options().fetch().get();
}

void
SimpleOceanLayer::setShoreWidth(const float& value)
{
    options().shoreWidth() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_shoreWidth", osg::Uniform::FLOAT)->set(value);
}

const float&
SimpleOceanLayer::getShoreWidth() const
{
    return options().shoreWidth().get();
}

void
SimpleOceanLayer::bindReflectionUnit() const
{
    // caller holds _windMutex or runs before rendering starts
    osg::StateSet* ss = const_cast<SimpleOceanLayer*>(this)->getOrCreateStateSet();
    int unit = (_fft && _fft->reflUnit.unit() >= 0) ? _fft->reflUnit.unit() : 7;
    if (_fft && _fft->reflUnit.unit() < 0)
    {
        // Unit 7 fallback is only safe if FFT did not reserve it.
        for (int i = 0; i < 4; ++i)
            if (_fft->units[i].unit() == unit) unit = -1;
    }
    if (_fft && _fft->reflBoundUnit >= 0 && _fft->reflBoundUnit != unit)
        ss->removeTextureAttribute(_fft->reflBoundUnit, osg::StateAttribute::TEXTURE);
    if (_fft && _fft->reflTex.valid() && unit >= 0)
        ss->setTextureAttributeAndModes(unit, _fft->reflTex.get(), osg::StateAttribute::ON);
    ss->getOrCreateUniform("oe_ocean_reflectionTex", osg::Uniform::SAMPLER_2D)->set(unit >= 0 ? unit : 0);
    if (_fft) _fft->reflBoundUnit = unit;
}

void
SimpleOceanLayer::setReflectionTexture(osg::Texture2D* tex, const osg::Matrix& viewToReflectionClip)
{
    std::lock_guard<std::recursive_mutex> lock(_windMutex);
    osg::StateSet* ss = getOrCreateStateSet();
    if (_fft) _fft->reflTex = tex;
    if (!tex && _fft && _fft->reflBoundUnit >= 0)
    {
        ss->removeTextureAttribute(_fft->reflBoundUnit, osg::StateAttribute::TEXTURE);
        _fft->reflBoundUnit = -1;
    }
    bindReflectionUnit();
    ss->getOrCreateUniform("oe_ocean_reflection", osg::Uniform::FLOAT)->set(tex ? 1.0f : 0.0f);
    ss->getOrCreateUniform("oe_ocean_reflectionMatrix", osg::Uniform::FLOAT_MAT4)->set(viewToReflectionClip);
}

double
SimpleOceanLayer::getLayerTime() const
{
    std::lock_guard<std::recursive_mutex> lock(_windMutex);
    return (_fft && _fft->mixEff > 0.0f) ? _fft->lastLayerTime : std::fmod(_lastFrameTimeSec, 3600.0);
}

void
SimpleOceanLayer::setAircraftShadow(const osg::Vec2d& waveCoord, double altitude,
    double headingDeg, double strength)
{
    osg::StateSet* ss = getOrCreateStateSet();
    double r = osg::DegreesToRadians(headingDeg);
    ss->getOrCreateUniform("oe_ocean_aircraft", osg::Uniform::FLOAT_VEC4)->set(
        osg::Vec4f((float)waveCoord.x(), (float)waveCoord.y(),
            (float)altitude, (float)strength));
    ss->getOrCreateUniform("oe_ocean_aircraftDir", osg::Uniform::FLOAT_VEC2)->set(
        osg::Vec2f((float)std::sin(r), (float)std::cos(r)));
}

void
SimpleOceanLayer::setGrowthLag(const bool& value)
{
    options().growthLag() = value;
    if (!value) _hasSeaState = false;
}

const bool&
SimpleOceanLayer::getGrowthLag() const
{
    return options().growthLag().get();
}

void
SimpleOceanLayer::setDetailStrength(const float& value)
{
    float v = std::isfinite(value)
        ? osg::clampBetween(value, 0.0f, 1.0f) : 0.35f;
    options().detailStrength() = v;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_detailStrength", osg::Uniform::FLOAT)->set(v);
}

const float&
SimpleOceanLayer::getDetailStrength() const
{
    return options().detailStrength().get();
}

void
SimpleOceanLayer::setFftMix(const float& value)
{
    float v = std::isfinite(value) ? osg::clampBetween(value, 0.0f, 1.0f) : 0.0f;
    options().fftMix() = v;
    if (v <= 0.0f)
    {
        getOrCreateStateSet()->getOrCreateUniform(
            "oe_ocean_fftMix", osg::Uniform::FLOAT)->set(0.0f);
    }
}

const float&
SimpleOceanLayer::getFftMix() const
{
    return options().fftMix().get();
}

void
SimpleOceanLayer::setFftResolution(const unsigned& value)
{
    unsigned v = 16;
    while (v * 2 <= value && v < 128) v *= 2;
    options().fftResolution() = v;
}

const unsigned&
SimpleOceanLayer::getFftResolution() const
{
    return options().fftResolution().get();
}

void
SimpleOceanLayer::setFftChoppy(const float& value)
{
    float v = std::isfinite(value) ? osg::clampBetween(value, 0.0f, 2.5f) : 1.0f;
    options().fftChoppy() = v;
}

const float&
SimpleOceanLayer::getFftChoppy() const
{
    return options().fftChoppy().get();
}

void
SimpleOceanLayer::setMinLevel(const unsigned& value)
{
    options().minLevel() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_minLevel", osg::Uniform::FLOAT)->set((float)value);
}

const unsigned&
SimpleOceanLayer::getMinLevel() const
{
    return options().minLevel().get();
}

void
SimpleOceanLayer::setMaxLevel(const unsigned& value)
{
    options().maxLevel() = value;
    getOrCreateStateSet()->getOrCreateUniform(
        "oe_ocean_maxLevel", osg::Uniform::FLOAT)->set((float)value);
}

const unsigned&
SimpleOceanLayer::getMaxLevel() const
{
    return options().maxLevel().get();
}

void SimpleOceanLayer::setColor(const Color& color)
{
    options().color() = color;
    getOrCreateStateSet()->getOrCreateUniform("oe_ocean_baseColor", osg::Uniform::FLOAT_VEC3)
        ->set(osg::Vec3f(color.r(), color.g(), color.b()));
}
const Color& SimpleOceanLayer::getColor() const { return options().color().get(); }
void SimpleOceanLayer::setMaskLayer(ImageLayer* layer) { options().maskLayer().setLayer(layer); updateMaskLayer(); }
ImageLayer* SimpleOceanLayer::getMaskLayer() const { return options().maskLayer().getLayer(); }
void SimpleOceanLayer::setUseBathymetry(const bool& value) { options().useBathymetry() = value; }
const bool& SimpleOceanLayer::getUseBathymetry() const { return options().useBathymetry().get(); }
void SimpleOceanLayer::setSurfaceImage(osg::Image* value) { options().surfaceImage() = value; }
void SimpleOceanLayer::setSurfaceTextureLOD(const unsigned& value) { options().textureLOD() = value; }
const unsigned& SimpleOceanLayer::getSurfaceTextureLOD() const { return options().textureLOD().get(); }

double SimpleOceanLayer::getSurfaceHeightAt(double x, double y, double t, osg::Vec3d* normal) const
{
    static const double wl[8] = { 303.8, 202.5, 135.0, 90.0, 60.0, 40.0, 26.7, 17.8 };
    static const double wt[8] = { 0.0041, 0.0651, 0.1771, 0.2206, 0.1942, 0.1465, 0.1031, 0.0705 };
    static const double ph[8][5] = {
        { 0.000, 5.791, 0.360, 3.507, 2.348 },
        { 2.849, 3.934, 1.040, 2.068, 3.391 },
        { 6.104, 5.160, 1.125, 6.253, 5.127 },
        { 2.776, 5.824, 2.728, 4.048, 2.027 },
        { 4.778, 3.494, 4.152, 2.635, 0.853 },
        { 2.076, 3.112, 0.002, 1.017, 2.640 },
        { 6.189, 4.545, 1.795, 2.627, 1.260 },
        { 3.619, 6.167, 5.784, 2.955, 4.827 }
    };
    static const double dirAmp[5] = { 1.0, 0.866025, 0.866025, 0.5, 0.5 };
    static const double dirAng[5] = { 0.0, 0.523599, -0.523599, 1.047198, -1.047198 };

    std::lock_guard<std::recursive_mutex> lockAll(_windMutex); // FFT field and sea state must not change mid-call
    osg::Vec2d wind = getWindVelocity();
    double U = wind.length();
    osg::Vec2d d0 = (U > 0.001) ? wind / U : osg::Vec2d(-0.70710678, -0.70710678);

    double Hs = 0.0;
    double Lp = 90.0;
    double fftMixEff = 0.0;
    {
        std::lock_guard<std::recursive_mutex> lock(_windMutex);
        if (_hasSeaState)
        {
            Hs = _seaHs;
            Lp = _seaLp;
        }
        else
        {
            computeTargetSeaState(
                U,
                options().waveHeight().get(),
                options().swellWavelength().get(),
                options().fetch().get(),
                Hs,
                Lp);
        }
        if (_fft && _fft->mixEff > 0.0f)
        {
            fftMixEff = (double)_fft->mixEff;
            t = _fft->lastLayerTime; // FFT part is frozen at the last rendered frame: match it
        }
    }

    double lamScale = Lp / 90.0;
    double ampScale = (Hs * 0.25) / 0.488478;
    if (fftMixEff > 0.0)
        ampScale *= std::sqrt(1.0 - fftMixEff);

    const double Lwrap = 64.0 * 20037508.0 / std::pow(2.0, _waveLOD);
    double eta = 0.0, gx = 0.0, gy = 0.0;
    // Domain warp: identical to oe_ocean_warp in the shader.
    double xa = x, ya = y, j00 = 1.0, j01 = 0.0, j10 = 0.0, j11 = 1.0;
    {
        static const double W[3][3] = { {1130.0, 0.35, 1.3}, {710.0, 2.05, 4.2}, {437.0, 4.40, 0.6} };
        const double q = 2.0 * osg::PI / Lwrap;
        for (int i = 0; i < 3; ++i)
        {
            const double K0 = 2.0 * osg::PI / W[i][0];
            const double ex = -std::sin(W[i][1]), ey = std::cos(W[i][1]);
            const double Kx = std::floor(K0 * ey / q + 0.5) * q;
            const double Ky = std::floor(K0 * -ex / q + 0.5) * q;
            const double amp = 0.2222 / K0;
            const double ph2 = Kx * x + Ky * y + W[i][2];
            const double sn = amp * std::sin(ph2), cs = amp * std::cos(ph2);
            xa += sn * ex; ya += sn * ey;
            j00 += cs * ex * Kx; j01 += cs * ex * Ky; // d(xa)/dx, d(xa)/dy
            j10 += cs * ey * Kx; j11 += cs * ey * Ky;
        }
    }
    for (int b = 0; b < 8; b++)
    {
        double k0 = 2.0 * osg::PI / (wl[b] * lamScale);
        k0 = std::floor(k0 * Lwrap / (2.0 * osg::PI) + 0.5) * (2.0 * osg::PI) / Lwrap;
        double w = std::sqrt(oceanfft::G * k0);
        w = std::floor(w * (3600.0 / (2.0 * osg::PI)) + 0.5) * ((2.0 * osg::PI) / 3600.0);
        double a = wt[b] * ampScale;
        for (int d = 0; d < 5; d++)
        {
            double ca = std::cos(dirAng[d]), sa = std::sin(dirAng[d]);
            osg::Vec2d dir(d0.x() * ca - d0.y() * sa, d0.x() * sa + d0.y() * ca);
            // Anti-tiling detune: identical to oe_ocean_evalDir in the shader.
            const double p0 = ph[b][d];
            const double q = std::pow(2.0, 0.5 * (p0 * 7.31 - std::floor(p0 * 7.31) - 0.5));
            const double ang = 0.48 * (p0 * 3.17 - std::floor(p0 * 3.17) - 0.5);
            dir.set(dir.x() * std::cos(ang) - dir.y() * std::sin(ang),
                    dir.x() * std::sin(ang) + dir.y() * std::cos(ang));
            const double kq = k0 * q;
            const double wq = std::floor(w * std::sqrt(q) * (3600.0 / (2.0 * osg::PI)) + 0.5)
                * ((2.0 * osg::PI) / 3600.0);
            double phase = kq * (dir.x() * xa + dir.y() * ya) - wq * t + p0;
            double ad = a * dirAmp[d];
            eta += ad * std::cos(phase);
            gx += -ad * kq * std::sin(phase) * dir.x();
            gy += -ad * kq * std::sin(phase) * dir.y();
        }
    }
    {
        const double g0 = gx, g1 = gy; // chain rule: J^T * grad
        gx = j00 * g0 + j10 * g1;
        gy = j01 * g0 + j11 * g1;
    }

    {
        std::lock_guard<std::recursive_mutex> lock(_windMutex);
        if (_fft && _fft->built && _fft->mixEff > 0.0f)
        {
            // Mirror the shader FFT anti-tiling transform exactly:
            // cascade coord = scale * rot(p, angle); gradient chain
            // rule grad_p = scale * rot(grad_coord, -angle).
            const double fftAng[2] = { -0.401, 0.646 };
            const double fftScale[2] = { 0.83, 1.31 };
            for (int c = 0; c < 2; c++)
            {
                const double ca = std::cos(fftAng[c]), sa = std::sin(fftAng[c]);
                const double qx = fftScale[c] * (x * ca - y * sa);
                const double qy = fftScale[c] * (x * sa + y * ca);
                eta += _fft->casc[c].sampleA(qx, qy, 0);
                const double gu = _fft->casc[c].sampleB(qx, qy, 0);
                const double gv = _fft->casc[c].sampleB(qx, qy, 1);
                gx += fftScale[c] * (gu * ca + gv * sa);
                gy += fftScale[c] * (-gu * sa + gv * ca);
            }
        }
    }

    if (normal)
    {
        normal->set(-gx, -gy, 1.0);
        normal->normalize();
    }
    return eta;
}