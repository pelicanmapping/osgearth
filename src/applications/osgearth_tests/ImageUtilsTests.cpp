/* osgEarth
* Copyright 2025 Pelican Mapping
* MIT License
*/

#include <osgEarth/catch.hpp>
#include <osgEarth/GeoCommon>
#include <osgEarth/ImageUtils>
#include <algorithm>

using namespace osgEarth;
using namespace osgEarth::Util;

namespace
{
    osg::ref_ptr<osg::Image> createTestImage()
    {
        osg::ref_ptr<osg::Image> image = new osg::Image();
        image->allocateImage(4, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE);

        for (int t = 0; t < image->t(); ++t)
        {
            for (int s = 0; s < image->s(); ++s)
            {
                unsigned char* pixel = image->data(s, t);
                pixel[0] = static_cast<unsigned char>(s * 40);
                pixel[1] = static_cast<unsigned char>(t * 50);
                pixel[2] = static_cast<unsigned char>(s * 20 + t * 10);
                pixel[3] = static_cast<unsigned char>(255 - s * 5 - t * 3);
            }
        }

        return image;
    }
}

TEST_CASE("resizeImage bilinear RGBA8 output is stable")
{
    osg::ref_ptr<osg::Image> input = createTestImage();
    osg::ref_ptr<osg::Image> output;

    REQUIRE(ImageUtils::resizeImage(input.get(), 3, 3, output, 0, true));
    REQUIRE(output.valid());
    REQUIRE(output->s() == 3);
    REQUIRE(output->t() == 3);

    const unsigned char* center = output->data(1, 1);
    REQUIRE(center[0] == 53);
    REQUIRE(center[1] == 66);
    REQUIRE(center[2] == 40);
    REQUIRE(center[3] == 244);

    const unsigned char* lowerRight = output->data(2, 2);
    REQUIRE(lowerRight[0] == 106);
    REQUIRE(lowerRight[1] == 133);
    REQUIRE(lowerRight[2] == 80);
    REQUIRE(lowerRight[3] == 233);
}

TEST_CASE("resizeImage nearest RGBA8 output is stable")
{
    osg::ref_ptr<osg::Image> input = createTestImage();
    osg::ref_ptr<osg::Image> output;

    REQUIRE(ImageUtils::resizeImage(input.get(), 3, 3, output, 0, false));
    REQUIRE(output.valid());
    REQUIRE(output->s() == 3);
    REQUIRE(output->t() == 3);

    const unsigned char* center = output->data(1, 1);
    REQUIRE(center[0] == 40);
    REQUIRE(center[1] == 50);
    REQUIRE(center[2] == 30);
    REQUIRE(center[3] == 247);

    const unsigned char* lowerRight = output->data(2, 2);
    REQUIRE(lowerRight[0] == 120);
    REQUIRE(lowerRight[1] == 150);
    REQUIRE(lowerRight[2] == 90);
    REQUIRE(lowerRight[3] == 231);
}

TEST_CASE("ImageUtils RGBA8 fast paths handle SIMD lanes and odd tail pixels")
{
    // 7x5 exercises both 4-pixel SSE2 chunks and the 3-pixel scalar tail on every row.
    osg::ref_ptr<osg::Image> img = new osg::Image();
    img->allocateImage(7, 5, 1, GL_RGBA, GL_UNSIGNED_BYTE);

    // PixelWriter::assign fills all pixels identically.
    ImageUtils::PixelWriter write(img.get());
    write.assign(osg::Vec4(64 / 255.0f, 128 / 255.0f, 192 / 255.0f, 1.0f));
    REQUIRE(ImageUtils::isSingleColorImage(img.get(), 0.0f));
    REQUIRE_FALSE(ImageUtils::hasTransparency(img.get(), 1.0f));
    REQUIRE_FALSE(ImageUtils::hasTransparency(img.get(), 0.0f));
    REQUIRE(ImageUtils::hasTransparency(img.get(), 1.5f));
    REQUIRE_FALSE(ImageUtils::isEmptyImage(img.get(), 0.0f));

    // Perturb a pixel in the scalar tail (col 6, row 4) to verify tail checks.
    unsigned char* tail = img->data(6, 4);
    tail[3] = 250;
    REQUIRE(ImageUtils::hasTransparency(img.get(), 1.0f));
    REQUIRE_FALSE(ImageUtils::hasTransparency(img.get(), 240.0f / 255.0f));
    REQUIRE_FALSE(ImageUtils::isSingleColorImage(img.get(), 0.0f));
    REQUIRE(ImageUtils::isSingleColorImage(img.get(), 6.0f / 255.0f));

    // Perturb a pixel in the SIMD body (col 2, row 1).
    unsigned char* body = img->data(2, 1);
    body[0] = 10;
    REQUIRE_FALSE(ImageUtils::isSingleColorImage(img.get(), 6.0f / 255.0f));

    // isEmptyImage: all alpha == 0 is empty; single pixel in tail with alpha > 0 is not.
    write.assign(osg::Vec4(0.5f, 0.5f, 0.5f, 0.0f));
    REQUIRE(ImageUtils::isEmptyImage(img.get(), 0.0f));
    img->data(5, 3)[3] = 1;
    REQUIRE_FALSE(ImageUtils::isEmptyImage(img.get(), 0.0f));
    REQUIRE(ImageUtils::isEmptyImage(img.get(), 2.0f / 255.0f));
}

TEST_CASE("ImageUtils convertToPremultipliedAlpha matches exact integer floor(c*a/255)")
{
    // Include all boundary byte values across both SSE2 lanes and scalar tail (width 7).
    const unsigned char vals[7] = { 0, 1, 64, 127, 128, 254, 255 };
    osg::ref_ptr<osg::Image> img = new osg::Image();
    img->allocateImage(7, 7, 1, GL_RGBA, GL_UNSIGNED_BYTE);
    for (int t = 0; t < 7; ++t)
    {
        for (int s = 0; s < 7; ++s)
        {
            unsigned char* p = img->data(s, t);
            p[0] = vals[s];
            p[1] = vals[(s + 2) % 7];
            p[2] = vals[(s + 5) % 7];
            p[3] = vals[t];
        }
    }

    REQUIRE(ImageUtils::convertToPremultipliedAlpha(img.get()));
    for (int t = 0; t < 7; ++t)
    {
        const unsigned a = vals[t];
        for (int s = 0; s < 7; ++s)
        {
            const unsigned char* p = img->data(s, t);
            REQUIRE(p[0] == static_cast<unsigned char>((vals[s] * a) / 255u));
            REQUIRE(p[1] == static_cast<unsigned char>((vals[(s + 2) % 7] * a) / 255u));
            REQUIRE(p[2] == static_cast<unsigned char>((vals[(s + 5) % 7] * a) / 255u));
            REQUIRE(p[3] == vals[t]);
        }
    }
}

TEST_CASE("ImageUtils convert, sharpen, mix, mipmap, areEquivalent, and replaceNoDataValues")
{
    // RGBA8 -> RGB8 and RGBA8 <-> BGRA8 conversions + areEquivalent
    osg::ref_ptr<osg::Image> rgba = createTestImage();
    osg::ref_ptr<osg::Image> clone = ImageUtils::cloneImage(rgba.get());
    REQUIRE(ImageUtils::areEquivalent(rgba.get(), clone.get()));

    osg::ref_ptr<osg::Image> rgb = ImageUtils::convertToRGB8(rgba.get());
    REQUIRE(rgb.valid());
    REQUIRE(rgb->getPixelFormat() == GL_RGB);
    REQUIRE(rgb->data(2, 3)[0] == rgba->data(2, 3)[0]);
    REQUIRE(rgb->data(2, 3)[1] == rgba->data(2, 3)[1]);
    REQUIRE(rgb->data(2, 3)[2] == rgba->data(2, 3)[2]);

    osg::ref_ptr<osg::Image> bgra = ImageUtils::convert(rgba.get(), GL_BGRA, GL_UNSIGNED_BYTE);
    REQUIRE(bgra.valid());
    REQUIRE(bgra->data(1, 2)[0] == rgba->data(1, 2)[2]);
    REQUIRE(bgra->data(1, 2)[1] == rgba->data(1, 2)[1]);
    REQUIRE(bgra->data(1, 2)[2] == rgba->data(1, 2)[0]);
    REQUIRE(bgra->data(1, 2)[3] == rgba->data(1, 2)[3]);

    // createSharpenedImage preserves border and sharpens interior (5*c - u - d - l - r).
    osg::ref_ptr<osg::Image> sharp = ImageUtils::createSharpenedImage(rgba.get());
    REQUIRE(sharp.valid());
    REQUIRE(sharp->data(0, 0)[0] == rgba->data(0, 0)[0]);
    const int expectedR = 5 * rgba->data(1, 1)[0]
        - rgba->data(1, 0)[0] - rgba->data(1, 2)[0]
        - rgba->data(0, 1)[0] - rgba->data(2, 1)[0];
    REQUIRE(sharp->data(1, 1)[0] == static_cast<unsigned char>(std::max(0, std::min(255, expectedR))));

    // mix blends RGBA8 images without modifying unchanged pixels outside alpha.
    osg::ref_ptr<osg::Image> dst = ImageUtils::cloneImage(rgba.get());
    osg::ref_ptr<osg::Image> src = new osg::Image();
    src->allocateImage(4, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE);
    ImageUtils::PixelWriter(src.get()).assign(osg::Vec4(1.0f, 0.0f, 0.0f, 1.0f));
    REQUIRE(ImageUtils::mix(dst.get(), src.get(), 0.5f));
    REQUIRE(dst->data(0, 0)[0] == static_cast<unsigned char>(rgba->data(0, 0)[0] * 0.5f + 255.0f * 0.5f));
    REQUIRE(dst->data(0, 0)[3] == 255);

    // mipmapImage generates 16x16 -> 8x8 (2 levels with minLevelSize=4) and averages 2x2 blocks.
    osg::ref_ptr<osg::Image> mipSrc = new osg::Image();
    mipSrc->allocateImage(16, 16, 1, GL_RGBA, GL_UNSIGNED_BYTE);
    for (int t = 0; t < 16; ++t)
    {
        for (int s = 0; s < 16; ++s)
        {
            unsigned char* p = mipSrc->data(s, t);
            p[0] = static_cast<unsigned char>((s + t) * 8);
            p[1] = 100;
            p[2] = 200;
            p[3] = 255;
        }
    }
    osg::ref_ptr<const osg::Image> mipped = ImageUtils::mipmapImage(mipSrc.get(), 4);
    REQUIRE(mipped.valid());
    REQUIRE(mipped->getNumMipmapLevels() == 2u);
    const unsigned char* mip1 = mipped->getMipmapData(1);
    REQUIRE(mip1 != nullptr);
    // Top-left 2x2 block of R values: (0, 8, 8, 16) -> (0 + 8 + 8 + 16 + 2) >> 2 = 8.
    REQUIRE(mip1[0] == 8);
    REQUIRE(mip1[1] == 100);
    REQUIRE(mip1[2] == 200);
    REQUIRE(mip1[3] == 255);

    // replaceNoDataValues R32F fast path replaces matching nodata floats.
    osg::ref_ptr<osg::Image> elev = new osg::Image();
    elev->allocateImage(4, 4, 1, GL_RED, GL_FLOAT);
    osg::ref_ptr<osg::Image> fallback = new osg::Image();
    fallback->allocateImage(4, 4, 1, GL_RED, GL_FLOAT);
    float* eData = reinterpret_cast<float*>(elev->data());
    float* fData = reinterpret_cast<float*>(fallback->data());
    for (int i = 0; i < 16; ++i)
    {
        eData[i] = (i % 3 == 0) ? NO_DATA_VALUE : static_cast<float>(i * 10);
        fData[i] = static_cast<float>(100 + i);
    }
    const Bounds unitBounds(0.0, 0.0, 0.0, 1.0, 1.0, 0.0);
    REQUIRE(ImageUtils::replaceNoDataValues(elev.get(), unitBounds, fallback.get(), unitBounds));
    REQUIRE(eData[0] == Approx(100.0f));
    REQUIRE(eData[1] == Approx(10.0f));
    REQUIRE(eData[3] == Approx(103.0f));
}
