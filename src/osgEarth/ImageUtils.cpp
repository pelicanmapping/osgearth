/* osgEarth
 * Copyright 2025 Pelican Mapping
 * MIT License
 */

#include <osgEarth/ImageUtils>
#include <osgEarth/BuildConfig>
#include <osgEarth/Registry>
#include <osgEarth/Capabilities>
#include <osgEarth/Metrics>
#include <osgEarth/ImageLayer>
#include <osgEarth/Math>
#include <osgDB/Registry>

#include <osg/GLU>
#include <osg/ValueObject>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#    include <emmintrin.h>
#    define OSGEARTH_HAVE_SSE2 1
#endif

// Flip to 0 to compare against the old OSG GLU scaler path.
#ifndef OSGEARTH_USE_STB_IMAGE_RESIZE
#    define OSGEARTH_USE_STB_IMAGE_RESIZE 1
#endif

#if OSGEARTH_USE_STB_IMAGE_RESIZE
#    define STB_IMAGE_RESIZE_IMPLEMENTATION
#    include <third_party/stb_image_resize2.h>
#endif

#define LC "[ImageUtils] "


#if defined(OSG_GLES1_AVAILABLE) || defined(OSG_GLES2_AVAILABLE) || defined(OSG_GLES3_AVAILABLE)
#    define GL_RGB8_INTERNAL  GL_RGB8_OES
#    define GL_RGB8A_INTERNAL GL_RGBA8_OES
#else
#    define GL_RGB8_INTERNAL  GL_RGB8
#    define GL_RGB8A_INTERNAL GL_RGBA8
#endif


using namespace osgEarth;
using namespace osgEarth::Util;

namespace
{
    //! Borrow a registered CPU compressor, or return null so the caller can use its existing fallback.
    osgDB::ImageProcessor* compressionProcessor(const std::string& method)
    {
        auto* registry = osgDB::Registry::instance();
        if (method != "cpu" && method != "auto" && method.compare(0, 3, "dxt") != 0)
            return registry->getImageProcessorForExtension(method);

#ifdef OSGEARTH_HAVE_STBDXT
        if (auto* processor = registry->getImageProcessorForExtension("stbdxt"))
            return processor;
#endif
#ifdef OSGEARTH_HAVE_FASTDXT
        return registry->getImageProcessorForExtension("fastdxt");
#else
        return nullptr;
#endif
    }

    int
    mipmapDimension(int size, int level)
    {
        return std::max(size >> level, 1);
    }

    bool
    scaleImageWithGlu(
        const osg::Image* image,
        int in_s, int in_t, const void* inputData,
        int out_s, int out_t, void* outputData,
        int inputRowLength = 0,
        int outputRowLength = 0)
    {
        osg::PixelStorageModes psm;
        psm.pack_alignment = image->getPacking();
        psm.pack_row_length = outputRowLength;
        psm.unpack_alignment = image->getPacking();
        psm.unpack_row_length = inputRowLength;

        return gluScaleImage(
            &psm,
            image->getPixelFormat(),
            in_s,
            in_t,
            image->getDataType(),
            inputData,
            out_s,
            out_t,
            image->getDataType(),
            outputData) == 0;
    }

#if OSGEARTH_USE_STB_IMAGE_RESIZE
    bool
    getStbirPixelLayout(GLenum pixelFormat, stbir_pixel_layout& layout)
    {
        switch (pixelFormat)
        {
        case GL_DEPTH_COMPONENT:
        case GL_LUMINANCE:
        case GL_ALPHA:
        case GL_RED:
            layout = STBIR_1CHANNEL;
            return true;

        case GL_LUMINANCE_ALPHA:
        case GL_RG:
            layout = STBIR_2CHANNEL;
            return true;

        case GL_RGB:
            layout = STBIR_RGB;
            return true;

        case GL_BGR:
            layout = STBIR_BGR;
            return true;

        case GL_RGBA:
        case GL_BGRA:
            layout = STBIR_4CHANNEL;
            return true;

        default:
            return false;
        }
    }

    bool
    getStbirDataType(GLenum dataType, stbir_datatype& type)
    {
        switch (dataType)
        {
        case GL_UNSIGNED_BYTE:
            type = STBIR_TYPE_UINT8;
            return true;

        case GL_UNSIGNED_SHORT:
            type = STBIR_TYPE_UINT16;
            return true;

        case GL_FLOAT:
            type = STBIR_TYPE_FLOAT;
            return true;

#if defined(GL_HALF_FLOAT)
        case GL_HALF_FLOAT:
            type = STBIR_TYPE_HALF_FLOAT;
            return true;
#elif defined(GL_HALF_FLOAT_ARB)
        case GL_HALF_FLOAT_ARB:
            type = STBIR_TYPE_HALF_FLOAT;
            return true;
#elif defined(GL_HALF_FLOAT_OES)
        case GL_HALF_FLOAT_OES:
            type = STBIR_TYPE_HALF_FLOAT;
            return true;
#endif

        default:
            return false;
        }
    }

    //! Fast 2x2 integer box downsample for even-dimension unsigned-byte images (1, 2, or 4 channels).
    //! Preserves arbitrary row strides and rounds with (a + b + c + d + 2) >> 2.
    bool
    downsample2x2UByte(
        GLenum pixelFormat,
        int out_s, int out_t,
        const unsigned char* srcData, int srcStride,
        unsigned char* dstData, int dstStride)
    {
        int channels = 0;
        switch (pixelFormat)
        {
        case GL_RGBA:
        case GL_BGRA:
            channels = 4;
            break;
        case GL_RG:
        case GL_LUMINANCE_ALPHA:
            channels = 2;
            break;
        case GL_RED:
        case GL_LUMINANCE:
        case GL_ALPHA:
            channels = 1;
            break;
        default:
            return false;
        }

        if (channels == 4)
        {
            for (int y = 0; y < out_t; ++y)
            {
                const unsigned char* r0 = srcData + (2 * y) * srcStride;
                const unsigned char* r1 = r0 + srcStride;
                unsigned char* dst = dstData + y * dstStride;
                for (int x = 0; x < out_s; ++x)
                {
                    dst[0] = static_cast<unsigned char>((r0[0] + r0[4] + r1[0] + r1[4] + 2) >> 2);
                    dst[1] = static_cast<unsigned char>((r0[1] + r0[5] + r1[1] + r1[5] + 2) >> 2);
                    dst[2] = static_cast<unsigned char>((r0[2] + r0[6] + r1[2] + r1[6] + 2) >> 2);
                    dst[3] = static_cast<unsigned char>((r0[3] + r0[7] + r1[3] + r1[7] + 2) >> 2);
                    r0 += 8;
                    r1 += 8;
                    dst += 4;
                }
            }
            return true;
        }
        else if (channels == 2)
        {
            for (int y = 0; y < out_t; ++y)
            {
                const unsigned char* r0 = srcData + (2 * y) * srcStride;
                const unsigned char* r1 = r0 + srcStride;
                unsigned char* dst = dstData + y * dstStride;
                for (int x = 0; x < out_s; ++x)
                {
                    dst[0] = static_cast<unsigned char>((r0[0] + r0[2] + r1[0] + r1[2] + 2) >> 2);
                    dst[1] = static_cast<unsigned char>((r0[1] + r0[3] + r1[1] + r1[3] + 2) >> 2);
                    r0 += 4;
                    r1 += 4;
                    dst += 2;
                }
            }
            return true;
        }
        else // channels == 1
        {
            for (int y = 0; y < out_t; ++y)
            {
                const unsigned char* r0 = srcData + (2 * y) * srcStride;
                const unsigned char* r1 = r0 + srcStride;
                unsigned char* dst = dstData + y * dstStride;
                for (int x = 0; x < out_s; ++x)
                {
                    dst[0] = static_cast<unsigned char>((r0[0] + r0[1] + r1[0] + r1[1] + 2) >> 2);
                    r0 += 2;
                    r1 += 2;
                    dst += 1;
                }
            }
            return true;
        }
    }

    bool
    scaleImageForMipmap(
        const osg::Image* image,
        int in_s, int in_t, const void* inputData,
        int out_s, int out_t, void* outputData,
        int inputRowLength = 0,
        int outputRowLength = 0)
    {
        if (in_s == out_s * 2 && in_t == out_t * 2 &&
            image->getDataType() == GL_UNSIGNED_BYTE)
        {
            const int inputStride = osg::Image::computeRowWidthInBytes(
                inputRowLength > 0 ? inputRowLength : in_s,
                image->getPixelFormat(),
                image->getDataType(),
                image->getPacking());

            const int outputStride = osg::Image::computeRowWidthInBytes(
                outputRowLength > 0 ? outputRowLength : out_s,
                image->getPixelFormat(),
                image->getDataType(),
                image->getPacking());

            if (downsample2x2UByte(
                image->getPixelFormat(),
                out_s, out_t,
                static_cast<const unsigned char*>(inputData), inputStride,
                static_cast<unsigned char*>(outputData), outputStride))
            {
                return true;
            }
        }

        stbir_pixel_layout pixelLayout = STBIR_1CHANNEL;
        stbir_datatype dataType = STBIR_TYPE_UINT8;

        if (getStbirPixelLayout(image->getPixelFormat(), pixelLayout) &&
            getStbirDataType(image->getDataType(), dataType))
        {
            const int inputStride = osg::Image::computeRowWidthInBytes(
                inputRowLength > 0 ? inputRowLength : in_s,
                image->getPixelFormat(),
                image->getDataType(),
                image->getPacking());

            const int outputStride = osg::Image::computeRowWidthInBytes(
                outputRowLength > 0 ? outputRowLength : out_s,
                image->getPixelFormat(),
                image->getDataType(),
                image->getPacking());

            return stbir_resize(
                inputData,
                in_s,
                in_t,
                inputStride,
                outputData,
                out_s,
                out_t,
                outputStride,
                pixelLayout,
                dataType,
                STBIR_EDGE_CLAMP,
                STBIR_FILTER_BOX) == outputData;
        }

        return scaleImageWithGlu(
            image,
            in_s, in_t, inputData,
            out_s, out_t, outputData,
            inputRowLength,
            outputRowLength);
    }
#else
    bool
    scaleImageForMipmap(
        const osg::Image* image,
        int in_s, int in_t, const void* inputData,
        int out_s, int out_t, void* outputData,
        int inputRowLength = 0,
        int outputRowLength = 0)
    {
        return scaleImageWithGlu(
            image,
            in_s, in_t, inputData,
            out_s, out_t, outputData,
            inputRowLength,
            outputRowLength);
    }
#endif
}


osg::Image*
ImageUtils::cloneImage( const osg::Image* input )
{
    // Why not just call image->clone()? Because, the osg::Image copy constructor does not
    // clear out the underlying BufferData/BufferObject's GL handles. This can cause
    // exepected results if you are cloning an image that has already been used in GL.
    // Calling clone->dirty() might work, but we are not sure.

    if ( !input ) return 0L;

    osg::Image* clone = osg::clone( input, osg::CopyOp::DEEP_COPY_ALL );
    clone->dirty();
    return clone;
}

bool
ImageUtils::copyAsSubImage(const osg::Image* src, osg::Image* dst, int dst_start_col, int dst_start_row)
{
    if (!src || !dst ||
        dst_start_col + src->s() > dst->s() ||
        dst_start_row + src->t() > dst->t() ||
        src->r() != dst->r())
    {
        return false;
    }

    // check for fast bytewise copy:
    if (src->getPacking() == dst->getPacking() &&
        src->getDataType() == dst->getDataType() &&
        src->getPixelFormat() == dst->getPixelFormat() )
    {
        for(int r=0; r<src->r(); ++r) // each layer
        {
            for( int src_row=0, dst_row=dst_start_row; src_row < src->t(); src_row++, dst_row++ )
            {
                const void* src_data = src->data( 0, src_row, r );
                void* dst_data = dst->data( dst_start_col, dst_row, r );
                memcpy( dst_data, src_data, src->getRowSizeInBytes() );
            }
        }
    }

    // otherwise loop through an convert pixel-by-pixel.
    else
    {
        if ( !PixelReader::supports(src) || !PixelWriter::supports(dst) )
            return false;

        PixelReader read(src);
        PixelWriter write(dst);

        for (int r = 0; r < src->r(); ++r)
        {
            for (int src_t = 0, dst_t = dst_start_row; src_t < src->t(); src_t++, dst_t++)
            {
                for (int src_s = 0, dst_s = dst_start_col; src_s < src->s(); src_s++, dst_s++)
                {
                    write(read(src_s, src_t, r), dst_s, dst_t, r);
                }
            }
        }
    }

    return true;
}

osg::Image*
ImageUtils::createBumpMap(const osg::Image* input)
{
    if ( !PixelReader::supports(input) || !PixelWriter::supports(input) )
        return 0L;

    osg::Image* output = osg::clone(input, osg::CopyOp::DEEP_COPY_ALL);

    static const float kernel[] = {
        -1.0, -1.0, 0.0,
        -1.0,  0.0, 1.0,
         0.0,  1.0, 1.0
    };

    PixelReader read(input);
    PixelWriter write(output);

    osg::Vec4f mid(0.5f,0.5f,0.5f,0.5f);

    for( int t=0; t<input->t(); ++t )
    {
        for( int s=0; s<input->s(); ++s )
        {
            if ( t == 0 || t == input->t()-1 || s == 0 || s == input->s()-1 )
            {
                write( mid, s, t );
            }
            else
            {
                osg::Vec4f sum;

                // run the emboss kernel:
                for( int tt=0; tt<=2; ++tt )
                    for( int ss=0; ss<=2; ++ss )
                        sum += read(s+ss-1,t+tt-1) * kernel[tt*3+ss];
                sum /= 9.0f;

                // bias for bumpmapping:
                sum += osg::Vec4f(0.5f,0.5f,0.5f,0.5f);

                // convert to greyscale:
                sum.r() *= 0.2989f;
                sum.g() *= 0.5870f;
                sum.b() *= 0.1140f;

                sum.a() = read(s,t).a();
                write( sum, s, t );
            }
        }
    }
    return output;
}

bool
ImageUtils::resizeImage(const osg::Image* input,
                        unsigned int out_s, unsigned int out_t,
                        osg::ref_ptr<osg::Image>& output,
                        unsigned int mipmapLevel,
                        bool bilinear)
{
    if ( !input && out_s == 0 && out_t == 0 )
        return false;

    if ( !PixelReader::supports(input) )
    {
        OE_WARN << LC << "resizeImage: unsupported format" << std::endl;
        return false;
    }

    if ( output.valid() && !PixelWriter::supports(output.get()) )
    {
        OE_WARN << LC << "resizeImage: pre-allocated output image is in an unsupported format" << std::endl;
        return false;
    }

    unsigned int in_s = input->s();
    unsigned int in_t = input->t();

    if ( !output.valid() )
    {
        output = new osg::Image();

        if ( PixelWriter::supports(input) )
        {
            output->allocateImage( out_s, out_t, input->r(), input->getPixelFormat(), input->getDataType(), input->getPacking() );
            output->setInternalTextureFormat( input->getInternalTextureFormat() );
        }
        else
        {
            // for unsupported write formats, convert to normalized RGBA8 automatically.
            output->allocateImage( out_s, out_t, input->r(), GL_RGBA, GL_UNSIGNED_BYTE );
            output->setInternalTextureFormat( GL_RGB8A_INTERNAL );
        }
    }
    else
    {
        // make sure they match up
        output->setInternalTextureFormat( input->getInternalTextureFormat() );
    }

    if ( in_s == out_s && in_t == out_t && mipmapLevel == 0 && input->getInternalTextureFormat() == output->getInternalTextureFormat() )
    {
        memcpy( output->data(), input->data(), input->getTotalSizeInBytes() );
    }
    else
    {
        PixelReader read( input );
        PixelWriter write( output.get() );

        osg::Vec4 color;

        struct ResizeSample
        {
            int min;
            int max;
            int nearest;
            double weight0;
            double weight1;
        };

        auto makeSample = [](float input_coord, int input_size)
        {
            ResizeSample sample;

            if (input_coord >= input_size)
                input_coord = static_cast<float>(input_size - 1);
            else if (input_coord < 0.0f)
                input_coord = 0.0f;

            sample.min = osg::maximum(static_cast<int>(floor(input_coord)), 0);
            sample.max = osg::maximum(osg::minimum(static_cast<int>(ceil(input_coord)), input_size - 1), 0);

            if (sample.min > sample.max)
                sample.min = sample.max;

            sample.weight0 = static_cast<double>(sample.max) - static_cast<double>(input_coord);
            sample.weight1 = static_cast<double>(input_coord) - static_cast<double>(sample.min);

            const int base = static_cast<int>(input_coord);
            sample.nearest = (input_coord - base) <= (ceil(input_coord) - input_coord) ?
                base :
                osg::minimum(1 + base, input_size - 1);

            return sample;
        };

        std::vector<ResizeSample> rowSamples(out_t);
        for (unsigned int output_row = 0; output_row < out_t; ++output_row)
        {
            const float input_row = ((float)output_row / (float)out_t) * (float)in_t;
            rowSamples[output_row] = makeSample(input_row, static_cast<int>(in_t));
        }

        std::vector<ResizeSample> colSamples(out_s);
        for (unsigned int output_col = 0; output_col < out_s; ++output_col)
        {
            const float input_col = ((float)output_col / (float)out_s) * (float)in_s;
            colSamples[output_col] = makeSample(input_col, static_cast<int>(in_s));
        }

        const GLenum srcFmt = input->getPixelFormat();
        const GLenum dstFmt = output->getPixelFormat();
        const GLenum srcType = input->getDataType();
        const GLenum dstType = output->getDataType();
        const bool sameRGBA8 = (srcFmt == dstFmt) && (srcType == GL_UNSIGNED_BYTE) && (dstType == GL_UNSIGNED_BYTE) &&
            (srcFmt == GL_RGBA || srcFmt == GL_BGRA);
        const bool sameRGB8 = (srcFmt == dstFmt) && (srcType == GL_UNSIGNED_BYTE) && (dstType == GL_UNSIGNED_BYTE) &&
            (srcFmt == GL_RGB || srcFmt == GL_BGR);
        const bool sameR32F = (srcFmt == dstFmt) && (srcType == GL_FLOAT) && (dstType == GL_FLOAT) &&
            (srcFmt == GL_RED || srcFmt == GL_LUMINANCE);

        if (sameRGBA8)
        {
            const unsigned srcRowBytes = input->getRowStepInBytes();
            const unsigned srcImgBytes = input->getImageSizeInBytes();
            const unsigned dstRowBytes = mipmapLevel == 0 ?
                output->getRowStepInBytes() : (output->getRowStepInBytes() >> mipmapLevel);
            const unsigned dstImgBytes = mipmapLevel == 0 ?
                output->getImageSizeInBytes() : (output->getImageSizeInBytes() >> mipmapLevel);
            unsigned char* dstBase = mipmapLevel == 0 ? output->data() : output->getMipmapData(mipmapLevel);
            const unsigned char* srcBase = input->data();

            // Precompute float column weights once for fast SSE2/scalar inner loop.
            std::vector<float> colW0(out_s), colW1(out_s);
            for (unsigned int c = 0; c < out_s; ++c)
            {
                const bool exact = (colSamples[c].max == colSamples[c].min);
                colW0[c] = exact ? 1.0f : static_cast<float>(colSamples[c].weight0);
                colW1[c] = exact ? 0.0f : static_cast<float>(colSamples[c].weight1);
            }

            for (int layer = 0; layer < input->r(); ++layer)
            {
                const unsigned char* srcLayer = srcBase + layer * srcImgBytes;
                unsigned char* dstLayer = dstBase + layer * dstImgBytes;

                for (unsigned int output_row = 0; output_row < out_t; ++output_row)
                {
                    const ResizeSample& row = rowSamples[output_row];
                    unsigned char* dstRow = dstLayer + output_row * dstRowBytes;

                    if (!bilinear)
                    {
                        const unsigned char* srcRow = srcLayer + row.nearest * srcRowBytes;
                        for (unsigned int output_col = 0; output_col < out_s; ++output_col)
                        {
                            const unsigned char* sp = srcRow + colSamples[output_col].nearest * 4;
                            unsigned char* dp = dstRow + output_col * 4;
                            std::memcpy(dp, sp, 4);
                        }
                    }
                    else
                    {
                        const unsigned char* rowMin = srcLayer + row.min * srcRowBytes;
                        const unsigned char* rowMax = srcLayer + row.max * srcRowBytes;
                        const bool exactRow = (row.max == row.min);
                        const float rw0 = exactRow ? 1.0f : static_cast<float>(row.weight0);
                        const float rw1 = exactRow ? 0.0f : static_cast<float>(row.weight1);
#ifdef OSGEARTH_HAVE_SSE2
                        const __m128 zero = _mm_setzero_ps();
                        const __m128i izero = _mm_setzero_si128();
                        const __m128 vScale = _mm_set1_ps(static_cast<float>(1.0 / 255.0));
                        const __m128 v255 = _mm_set1_ps(255.0f);
                        const __m128 vRw0 = _mm_set1_ps(rw0);
                        const __m128 vRw1 = _mm_set1_ps(rw1);
                        for (unsigned int output_col = 0; output_col < out_s; ++output_col)
                        {
                            const int cMin = colSamples[output_col].min * 4;
                            const int cMax = colSamples[output_col].max * 4;
                            unsigned char* dp = dstRow + output_col * 4;
                            if (exactRow && cMin == cMax)
                            {
                                std::memcpy(dp, rowMin + cMin, 4);
                                continue;
                            }
                            const __m128 vCw0 = _mm_set1_ps(colW0[output_col]);
                            const __m128 vCw1 = _mm_set1_ps(colW1[output_col]);
                            int p00, p10, p01, p11;
                            std::memcpy(&p00, rowMin + cMin, 4);
                            std::memcpy(&p10, rowMin + cMax, 4);
                            __m128i u00 = _mm_unpacklo_epi8(_mm_cvtsi32_si128(p00), izero);
                            __m128i u10 = _mm_unpacklo_epi8(_mm_cvtsi32_si128(p10), izero);
                            __m128 f00 = _mm_mul_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(u00, izero)), vScale);
                            __m128 f10 = _mm_mul_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(u10, izero)), vScale);
                            __m128 r1 = _mm_add_ps(_mm_mul_ps(f00, vCw0), _mm_mul_ps(f10, vCw1));
                            __m128 res;
                            if (exactRow)
                            {
                                res = r1;
                            }
                            else
                            {
                                std::memcpy(&p01, rowMax + cMin, 4);
                                std::memcpy(&p11, rowMax + cMax, 4);
                                __m128i u01 = _mm_unpacklo_epi8(_mm_cvtsi32_si128(p01), izero);
                                __m128i u11 = _mm_unpacklo_epi8(_mm_cvtsi32_si128(p11), izero);
                                __m128 f01 = _mm_mul_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(u01, izero)), vScale);
                                __m128 f11 = _mm_mul_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(u11, izero)), vScale);
                                __m128 r2 = _mm_add_ps(_mm_mul_ps(f01, vCw0), _mm_mul_ps(f11, vCw1));
                                res = _mm_add_ps(_mm_mul_ps(r1, vRw0), _mm_mul_ps(r2, vRw1));
                            }
                            __m128i i32 = _mm_cvttps_epi32(_mm_max_ps(_mm_mul_ps(res, v255), zero));
                            __m128i i16 = _mm_packs_epi32(i32, i32);
                            __m128i u8  = _mm_packus_epi16(i16, i16);
                            int packed = _mm_cvtsi128_si32(u8);
                            std::memcpy(dp, &packed, 4);
                        }
#else
                        constexpr float kScale = static_cast<float>(1.0 / 255.0);
                        for (unsigned int output_col = 0; output_col < out_s; ++output_col)
                        {
                            const int cMin = colSamples[output_col].min * 4;
                            const int cMax = colSamples[output_col].max * 4;
                            const float cw0 = colW0[output_col];
                            const float cw1 = colW1[output_col];
                            const unsigned char* p00 = rowMin + cMin;
                            const unsigned char* p10 = rowMin + cMax;
                            const unsigned char* p01 = rowMax + cMin;
                            const unsigned char* p11 = rowMax + cMax;
                            unsigned char* dp = dstRow + output_col * 4;
                            for (int ch = 0; ch < 4; ++ch)
                            {
                                const float r1 = (p00[ch] * kScale) * cw0 + (p10[ch] * kScale) * cw1;
                                const float r2 = (p01[ch] * kScale) * cw0 + (p11[ch] * kScale) * cw1;
                                dp[ch] = static_cast<unsigned char>((r1 * rw0 + r2 * rw1) * 255.0);
                            }
                        }
#endif
                    }
                }
            }
        }
        else if (sameRGB8)
        {
            const unsigned srcRowBytes = input->getRowStepInBytes();
            const unsigned srcImgBytes = input->getImageSizeInBytes();
            const unsigned dstRowBytes = mipmapLevel == 0 ?
                output->getRowStepInBytes() : (output->getRowStepInBytes() >> mipmapLevel);
            const unsigned dstImgBytes = mipmapLevel == 0 ?
                output->getImageSizeInBytes() : (output->getImageSizeInBytes() >> mipmapLevel);
            unsigned char* dstBase = mipmapLevel == 0 ? output->data() : output->getMipmapData(mipmapLevel);
            const unsigned char* srcBase = input->data();

            for (int layer = 0; layer < input->r(); ++layer)
            {
                const unsigned char* srcLayer = srcBase + layer * srcImgBytes;
                unsigned char* dstLayer = dstBase + layer * dstImgBytes;

                for (unsigned int output_row = 0; output_row < out_t; ++output_row)
                {
                    const ResizeSample& row = rowSamples[output_row];
                    unsigned char* dstRow = dstLayer + output_row * dstRowBytes;

                    if (!bilinear)
                    {
                        const unsigned char* srcRow = srcLayer + row.nearest * srcRowBytes;
                        for (unsigned int output_col = 0; output_col < out_s; ++output_col)
                        {
                            const unsigned char* sp = srcRow + colSamples[output_col].nearest * 3;
                            unsigned char* dp = dstRow + output_col * 3;
                            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                        }
                    }
                    else
                    {
                        const unsigned char* rowMin = srcLayer + row.min * srcRowBytes;
                        const unsigned char* rowMax = srcLayer + row.max * srcRowBytes;
                        const bool exactRow = (row.max == row.min);
                        const float rw0 = exactRow ? 1.0f : static_cast<float>(row.weight0);
                        const float rw1 = exactRow ? 0.0f : static_cast<float>(row.weight1);

                        constexpr float kScale = static_cast<float>(1.0 / 255.0);
                        for (unsigned int output_col = 0; output_col < out_s; ++output_col)
                        {
                            const ResizeSample& col = colSamples[output_col];
                            const unsigned char* p00 = rowMin + col.min * 3;
                            const unsigned char* p10 = rowMin + col.max * 3;
                            const unsigned char* p01 = rowMax + col.min * 3;
                            const unsigned char* p11 = rowMax + col.max * 3;
                            const bool exactCol = (col.max == col.min);
                            const float cw0 = exactCol ? 1.0f : static_cast<float>(col.weight0);
                            const float cw1 = exactCol ? 0.0f : static_cast<float>(col.weight1);
                            unsigned char* dp = dstRow + output_col * 3;
                            for (int ch = 0; ch < 3; ++ch)
                            {
                                const float r1 = (p00[ch] * kScale) * cw0 + (p10[ch] * kScale) * cw1;
                                const float r2 = (p01[ch] * kScale) * cw0 + (p11[ch] * kScale) * cw1;
                                dp[ch] = static_cast<unsigned char>((r1 * rw0 + r2 * rw1) * 255.0);
                            }
                        }
                    }
                }
            }
        }
        else if (sameR32F)
        {
            const unsigned srcRowBytes = input->getRowStepInBytes();
            const unsigned srcImgBytes = input->getImageSizeInBytes();
            const unsigned dstRowBytes = mipmapLevel == 0 ?
                output->getRowStepInBytes() : (output->getRowStepInBytes() >> mipmapLevel);
            const unsigned dstImgBytes = mipmapLevel == 0 ?
                output->getImageSizeInBytes() : (output->getImageSizeInBytes() >> mipmapLevel);
            unsigned char* dstBase = mipmapLevel == 0 ? output->data() : output->getMipmapData(mipmapLevel);
            const unsigned char* srcBase = input->data();

            for (int layer = 0; layer < input->r(); ++layer)
            {
                const unsigned char* srcLayer = srcBase + layer * srcImgBytes;
                unsigned char* dstLayer = dstBase + layer * dstImgBytes;

                for (unsigned int output_row = 0; output_row < out_t; ++output_row)
                {
                    const ResizeSample& row = rowSamples[output_row];
                    float* dstRow = reinterpret_cast<float*>(dstLayer + output_row * dstRowBytes);

                    if (!bilinear)
                    {
                        const float* srcRow = reinterpret_cast<const float*>(srcLayer + row.nearest * srcRowBytes);
                        for (unsigned int output_col = 0; output_col < out_s; ++output_col)
                            dstRow[output_col] = srcRow[colSamples[output_col].nearest];
                    }
                    else
                    {
                        const float* rowMin = reinterpret_cast<const float*>(srcLayer + row.min * srcRowBytes);
                        const float* rowMax = reinterpret_cast<const float*>(srcLayer + row.max * srcRowBytes);
                        const bool exactRow = (row.max == row.min);
                        const float rw0 = exactRow ? 1.0f : static_cast<float>(row.weight0);
                        const float rw1 = exactRow ? 0.0f : static_cast<float>(row.weight1);
                        for (unsigned int output_col = 0; output_col < out_s; ++output_col)
                        {
                            const ResizeSample& col = colSamples[output_col];
                            const bool exactCol = (col.max == col.min);
                            const float cw0 = exactCol ? 1.0f : static_cast<float>(col.weight0);
                            const float cw1 = exactCol ? 0.0f : static_cast<float>(col.weight1);
                            const float r1 = rowMin[col.min] * cw0 + rowMin[col.max] * cw1;
                            const float r2 = rowMax[col.min] * cw0 + rowMax[col.max] * cw1;
                            dstRow[output_col] = r1 * rw0 + r2 * rw1;
                        }
                    }
                }
            }
        }
        else
        {
            for (int layer = 0; layer < input->r(); ++layer)
            {
                for (unsigned int output_row = 0; output_row < out_t; ++output_row)
                {
                    const ResizeSample& row = rowSamples[output_row];
                    const bool exactRow = (row.max == row.min);

                    for (unsigned int output_col = 0; output_col < out_s; ++output_col)
                    {
                        const ResizeSample& col = colSamples[output_col];

                        if (bilinear)
                        {
                            const bool exactCol = (col.max == col.min);
                            if (exactCol && exactRow)
                            {
                                read(color, col.min, row.min, layer);
                            }
                            else if (exactCol)
                            {
                                osg::Vec4 llColor = read(col.min, row.min, layer);
                                osg::Vec4 ulColor = read(col.min, row.max, layer);
                                color = llColor * row.weight0 + ulColor * row.weight1;
                            }
                            else if (exactRow)
                            {
                                osg::Vec4 llColor = read(col.min, row.min, layer);
                                osg::Vec4 lrColor = read(col.max, row.min, layer);
                                color = llColor * col.weight0 + lrColor * col.weight1;
                            }
                            else
                            {
                                osg::Vec4 llColor = read(col.min, row.min, layer);
                                osg::Vec4 lrColor = read(col.max, row.min, layer);
                                osg::Vec4 ulColor = read(col.min, row.max, layer);
                                osg::Vec4 urColor = read(col.max, row.max, layer);
                                osg::Vec4 r1 = llColor * col.weight0 + lrColor * col.weight1;
                                osg::Vec4 r2 = ulColor * col.weight0 + urColor * col.weight1;
                                color = r1 * row.weight0 + r2 * row.weight1;
                            }
                        }
                        else
                        {
                            read(color, col.nearest, row.nearest, layer);
                        }

                        write(color, output_col, output_row, layer, mipmapLevel);
                    }
                }
            }
        }
    }

    return true;
}

bool
ImageUtils::flattenImage(const osg::Image* input,
                         std::vector<osg::ref_ptr<osg::Image> >& output)
{
    if (input == 0L || input->r() < 2)
        return false;

    for(int r=0; r<input->r(); ++r)
    {
        osg::Image* layer = new osg::Image();
        layer->allocateImage(input->s(), input->t(), 1, input->getPixelFormat(), input->getDataType(), input->getPacking());
        layer->setPixelAspectRatio(input->getPixelAspectRatio());

        layer->setRowLength(input->getRowLength());
        layer->setOrigin(input->getOrigin());
        layer->setFileName(input->getFileName());
        layer->setWriteHint(input->getWriteHint());
        layer->setInternalTextureFormat(input->getInternalTextureFormat());
        ::memcpy(layer->data(), input->data(0,0,r), layer->getTotalSizeInBytes());
        output.push_back(layer);
    }

    return true;
}

bool
ImageUtils::bicubicUpsample(const osg::Image* source,
                            osg::Image* target,
                            unsigned quadrant,
                            unsigned stride)
{
    const int border = 1; // don't change this.

    int width = ((source->s() - 2*border)/2)+1 + 2*border;
    int height = ((source->t() - 2*border)/2)+1 + 2*border;

    int s_off = quadrant == 0 || quadrant == 2 ? 0 : source->s()-width;
    int t_off = quadrant == 2 || quadrant == 3 ? 0 : source->t()-height;

    const int targetS = target->s();
    const int targetT = target->t();

    struct CosWeight { int i0, i1; float w0, w1; };
    std::vector<CosWeight> sWeights(targetS);
    for (int s = 2; s < targetS - 2; s += 2)
    {
        int offset = (s - 1) % stride;
        int s0 = osg::maximum(s - offset, 0);
        int s1 = osg::minimum(s0 + (int)stride, targetS - 1);
        double mu = (double)offset / (double)(s1 - s0);
        double mu2 = (1.0 - std::cos(mu * osg::PI)) * 0.5;
        sWeights[s] = { s0, s1, static_cast<float>(1.0 - mu2), static_cast<float>(mu2) };
    }
    std::vector<CosWeight> tWeights(targetT);
    for (int t = 2; t < targetT - 2; t += 2)
    {
        int offset = (t - 1) % stride;
        int t0 = osg::maximum(t - offset, 0);
        int t1 = osg::minimum(t0 + (int)stride, targetT - 1);
        double mu = (double)offset / (double)(t1 - t0);
        double mu2 = (1.0 - std::cos(mu * osg::PI)) * 0.5;
        tWeights[t] = { t0, t1, static_cast<float>(1.0 - mu2), static_cast<float>(mu2) };
    }

    if (source->getPixelFormat() == GL_RGBA && source->getDataType() == GL_UNSIGNED_BYTE &&
        target->getPixelFormat() == GL_RGBA && target->getDataType() == GL_UNSIGNED_BYTE)
    {
        const unsigned char* srcBase = source->data();
        unsigned char* dstBase = target->data();
        const unsigned srcRow = source->getRowStepInBytes();
        const unsigned dstRow = target->getRowStepInBytes();

        // copy the main box (odd cells)
        for (int t = 1; t < height - 1; ++t)
        {
            const unsigned char* sr = srcBase + (t_off + t) * srcRow;
            unsigned char* dr = dstBase + ((t - 1) * 2 + 1) * dstRow;
            for (int s = 1; s < width - 1; ++s)
                std::memcpy(dr + ((s - 1) * 2 + 1) * 4, sr + (s_off + s) * 4, 4);
        }

        // corners
        std::memcpy(dstBase, srcBase + t_off * srcRow + s_off * 4, 4);
        std::memcpy(dstBase + (targetS - 1) * 4, srcBase + t_off * srcRow + (s_off + width - 1) * 4, 4);
        std::memcpy(dstBase + (targetT - 1) * dstRow, srcBase + (t_off + height - 1) * srcRow + s_off * 4, 4);
        std::memcpy(dstBase + (targetT - 1) * dstRow + (targetS - 1) * 4,
            srcBase + (t_off + height - 1) * srcRow + (s_off + width - 1) * 4, 4);

        // border intermediate cells
        const unsigned char* srcTop = srcBase + t_off * srcRow;
        const unsigned char* srcBot = srcBase + (t_off + height - 1) * srcRow;
        unsigned char* dstBot = dstBase + (targetT - 1) * dstRow;
        for (int s = 1; s < width - 1; ++s)
        {
            const int ds = ((s - 1) * 2 + 1) * 4;
            std::memcpy(dstBase + ds, srcTop + (s_off + s) * 4, 4);
            std::memcpy(dstBot + ds, srcBot + (s_off + s) * 4, 4);
        }
        for (int t = 1; t < height - 1; ++t)
        {
            const unsigned char* sr = srcBase + (t_off + t) * srcRow;
            unsigned char* dr = dstBase + ((t - 1) * 2 + 1) * dstRow;
            std::memcpy(dr, sr + s_off * 4, 4);
            std::memcpy(dr + (targetS - 1) * 4, sr + (s_off + width - 1) * 4, 4);
        }

        // interpolate missing columns (row-major)
        for (int t = 0; t < targetT; )
        {
            unsigned char* dr = dstBase + t * dstRow;
            for (int s = 2; s < targetS - 2; s += 2)
            {
                const CosWeight& sw = sWeights[s];
                const unsigned char* p1 = dr + sw.i0 * 4;
                const unsigned char* p2 = dr + sw.i1 * 4;
                unsigned char* dp = dr + s * 4;
                for (int c = 0; c < 4; ++c)
                    dp[c] = static_cast<unsigned char>(p1[c] * sw.w0 + p2[c] * sw.w1);
            }
            if (t == 0 || t == targetT - 2) t += 1; else t += 2;
        }

        // interpolate odd rows (row-major)
        for (int t = 2; t < targetT - 2; t += 2)
        {
            const CosWeight& tw = tWeights[t];
            const unsigned char* r0 = dstBase + tw.i0 * dstRow;
            const unsigned char* r1 = dstBase + tw.i1 * dstRow;
            unsigned char* dr = dstBase + t * dstRow;
            for (int s = 0; s < targetS; )
            {
                const unsigned char* p1 = r0 + s * 4;
                const unsigned char* p2 = r1 + s * 4;
                unsigned char* dp = dr + s * 4;
                for (int c = 0; c < 4; ++c)
                    dp[c] = static_cast<unsigned char>(p1[c] * tw.w0 + p2[c] * tw.w1);
                if (s == 0 || s == targetS - 2) s += 1; else s += 2;
            }
        }

        // interpolate centers (row-major)
        for (int t = 2; t < targetT - 2; t += 2)
        {
            const CosWeight& tw = tWeights[t];
            const unsigned char* r0 = dstBase + tw.i0 * dstRow;
            const unsigned char* r1 = dstBase + tw.i1 * dstRow;
            unsigned char* dr = dstBase + t * dstRow;
            for (int s = 2; s < targetS - 2; s += 2)
            {
                const CosWeight& sw = sWeights[s];
                const unsigned char* p1 = dr + sw.i0 * 4;
                const unsigned char* p2 = dr + sw.i1 * 4;
                const unsigned char* p3 = r0 + s * 4;
                const unsigned char* p4 = r1 + s * 4;
                unsigned char* dp = dr + s * 4;
                for (int c = 0; c < 4; ++c)
                {
                    float v1 = p1[c] * sw.w0 + p2[c] * sw.w1;
                    float v2 = p3[c] * tw.w0 + p4[c] * tw.w1;
                    dp[c] = static_cast<unsigned char>((v1 + v2) * 0.5f);
                }
            }
        }

        return true;
    }

    ImageUtils::PixelReader readSource(source);
    ImageUtils::PixelWriter writeTarget(target);
    ImageUtils::PixelReader readTarget(target);

    // copy the main box, which is all odd-numbered cells when there is a border size = 1.
    for (int t = 1; t<height-1; ++t)
    {
        for (int s = 1; s<width-1; ++s)
        {
            osg::Vec4 value = readSource(s_off+s, t_off+t);
            writeTarget(value, (s-1)*2+1, (t-1)*2+1);
        }
    }

    // copy the corner border cells.
    writeTarget(readSource(s_off, t_off), 0, 0); // upper left.
    writeTarget(readSource(s_off + width - 1, t_off), targetS - 1, 0);
    writeTarget(readSource(s_off, t_off + height - 1), 0, targetT - 1);
    writeTarget(readSource(s_off + width - 1, t_off + height - 1), targetS - 1, targetT - 1);

    // copy the border intermediate cells.
    for (int s=1; s<width-1; ++s) // top/bottom:
    {
        writeTarget(readSource(s_off+s, t_off), (s-1)*2+1, 0);
        writeTarget(readSource(s_off+s, t_off + height - 1), (s-1)*2+1, targetT - 1);
    }
    for (int t = 1; t < height-1; ++t) // left/right:
    {
        writeTarget(readSource(s_off, t_off+t), 0, (t-1)*2+1);
        writeTarget(readSource(s_off + width - 1, t_off + t), targetS - 1, (t-1)*2+1);
    }

    // now interpolate the missing columns, including the border cells (row-major).
    for (int t = 0; t < targetT; )
    {
        for (int s = 2; s < targetS - 2; s += 2)
        {
            const CosWeight& sw = sWeights[s];
            osg::Vec4 p1 = readTarget(sw.i0, t);
            osg::Vec4 p2 = readTarget(sw.i1, t);
            writeTarget(p1 * sw.w0 + p2 * sw.w1, s, t);
        }
        if (t == 0 || t == targetT - 2) t += 1; else t += 2;
    }

    // next interpolate the odd numbered rows (row-major).
    for (int t = 2; t < targetT - 2; t += 2)
    {
        const CosWeight& tw = tWeights[t];
        for (int s = 0; s < targetS; )
        {
            osg::Vec4 p1 = readTarget(s, tw.i0);
            osg::Vec4 p2 = readTarget(s, tw.i1);
            writeTarget(p1 * tw.w0 + p2 * tw.w1, s, t);
            if (s == 0 || s == targetS - 2) s += 1; else s += 2;
        }
    }

    // then interpolate the centers (row-major).
    for (int t = 2; t < targetT - 2; t += 2)
    {
        const CosWeight& tw = tWeights[t];
        for (int s = 2; s < targetS - 2; s += 2)
        {
            const CosWeight& sw = sWeights[s];
            osg::Vec4 p1 = readTarget(sw.i0, t);
            osg::Vec4 p2 = readTarget(sw.i1, t);
            osg::Vec4 v1 = p1 * sw.w0 + p2 * sw.w1;

            osg::Vec4 p3 = readTarget(s, tw.i0);
            osg::Vec4 p4 = readTarget(s, tw.i1);
            osg::Vec4 v2 = p3 * tw.w0 + p4 * tw.w1;

            writeTarget((v1 + v2) * 0.5f, s, t);
        }
    }

    return true;
}

// helper function for calculating memory requirements and mipmap offsets of an
// image without mipmaps.
//
// In OpenGL, the dimensions of map[n+1] are max(floor(s[n] / 2), 1),
// max(floor(t[n] / 2), 1). This means that, in order to account for rectangular
// maps, we cannot just divide the storage by 4 at each step.
//
// minSide - minimum for at least one side
// minLevelSize - final minimum for both sides

int computeMipmapMemory(const osg::Image* input, osg::Image::MipmapDataType& mipOffsets,
                        int minSide, int minLevelSize)
{
    const int numLevels = osg::Image::computeNumberOfMipmapLevels(input->s(), input->t(), input->r());
    int imageSizeBytes = input->getTotalSizeInBytes();
    // offset vector does not include level 0 (the full-resolution level)
    mipOffsets.reserve(numLevels-1);

    // calculate memory requirements:
    int totalSizeBytes = imageSizeBytes;
    int s = input->s();
    int t = input->t();
    for(int i = 1; i < numLevels; ++i)
    {
        if ((s < minLevelSize || t < minLevelSize)
            || (s < minSide && t < minSide))
            break;
        mipOffsets.push_back(totalSizeBytes);
        if (s > 1)
        {
            s >>= 1;
            imageSizeBytes >>= 1;
        }
        if (t > 1)
        {
            t >>= 1;
            imageSizeBytes >>= 1;
        }
        totalSizeBytes += imageSizeBytes;
    }
    return totalSizeBytes;
}

const osg::Image*
ImageUtils::mipmapImage(const osg::Image* input, int minLevelSize)
{
    OE_PROFILING_ZONE;

    if (!input)
    {
        OE_WARN << LC << "createMipmappedImage() called with NULL input" << std::endl;
        return input;
    }

    if (input->r() > 1)
    {
        OE_WARN << LC << "createMipmappedImage() not implemented for 3D image" << std::endl;
        return input;
    }

    // already has mipmaps?
    if (input->getNumMipmapLevels() > 1)
    {
        return input;
    }

    // compressed? this algorithm won't work
    if (input->isCompressed())
    {
        return input;
    }

    // too small? nope
    if (input->s() < 4 || input->t() < 4)
    {
        return input;
    }

    // first, build the image that will hold all the mipmap levels.
    // DXT compression has minimum mipmap sizes
    int minSize = 16;
    int imageSizeBytes = input->getTotalSizeInBytes();

    // offset vector does not include level 0 (the full-resolution level)
    osg::Image::MipmapDataType mipOffsets;
    const int totalSizeBytes = computeMipmapMemory(input, mipOffsets, minSize, minLevelSize);
    const int numLevels = mipOffsets.size() + 1;

    osg::Image* output = new osg::Image();
    output->setName(input->getName());

    // allocate space for the new data and copy over level 0 of the old data
    unsigned char* newData = new unsigned char[totalSizeBytes];
    ::memcpy(newData, input->data(), imageSizeBytes);

    output->setImage(
        input->s(), input->t(), input->r(),
        input->getInternalTextureFormat(),
        input->getPixelFormat(),
        input->getDataType(),
        newData,
        osg::Image::USE_NEW_DELETE,
        input->getPacking(),
        input->getRowLength());

    output->setMipmapLevels(mipOffsets);

    // now, populate the image levels.
    for(int level=1; level<numLevels; ++level)
    {
#if 0
        // Build mipmaps based on the full resolution image
        bool scaled = scaleImageForMipmap(
            output,
            output->s(),
            output->t(),
            output->data(),
            mipmapDimension(output->s(), level),
            mipmapDimension(output->t(), level),
            output->getMipmapData(level),
            0,
            output->getRowLength());
#else
        // Build mipmaps based on the previous level and not the full resolution for speed
        bool scaled = scaleImageForMipmap(
            output,
            mipmapDimension(output->s(), level - 1),
            mipmapDimension(output->t(), level - 1),
            output->getMipmapData(level - 1),
            mipmapDimension(output->s(), level),
            mipmapDimension(output->t(), level),
            output->getMipmapData(level),
            0,
            output->getRowLength());
#endif
        if (!scaled)
        {
            OE_WARN << LC << "mipmapImage: failed to scale image mip level " << level << std::endl;
            return input;
        }
    }

    return output;
}

void
ImageUtils::mipmapImageInPlace(osg::Image* input)
{
    OE_PROFILING_ZONE;

    if (!input)
    {
        OE_WARN << LC << "createMipmappedImage() called with NULL input" << std::endl;
        return;
    }

    if (input->r() > 1)
    {
        OE_WARN << LC << "createMipmappedImage() not implemented for 3D image" << std::endl;
        return;
    }

    // already has mipmaps?
    if (input->getNumMipmapLevels() > 1)
    {
        return;
    }

    // compressed? this algorithm won't work
    if (input->isCompressed())
    {
        return;
    }

    // too small? nope
    if (input->s() < 4 || input->t() < 4)
    {
        return;
    }

    // first, build the image that will hold all the mipmap levels.
    int imageSizeBytes = input->getTotalSizeInBytes();

    // offset vector does not include level 0 (the full-resolution level)
    osg::Image::MipmapDataType mipOffsets;
    const int totalSizeBytes = computeMipmapMemory(input, mipOffsets, 4, 4);
    const int numLevels = mipOffsets.size() + 1;

    // allocate space for the new data and copy over level 0 of the old data
    unsigned char* newData = new unsigned char[totalSizeBytes];
    ::memcpy(newData, input->data(), input->getTotalSizeInBytes());

    input->setImage(
        input->s(), input->t(), input->r(),
        input->getInternalTextureFormat(),
        input->getPixelFormat(),
        input->getDataType(),
        newData,
        osg::Image::USE_NEW_DELETE,
        input->getPacking(),
        input->getRowLength());

    input->setMipmapLevels(mipOffsets);

    // now, populate the image levels from each previous level for O(N) total work.
    for(int level=1; level<numLevels; ++level)
    {
        bool scaled = scaleImageForMipmap(
            input,
            mipmapDimension(input->s(), level - 1),
            mipmapDimension(input->t(), level - 1),
            input->getMipmapData(level - 1),
            mipmapDimension(input->s(), level),
            mipmapDimension(input->t(), level),
            input->getMipmapData(level),
            0,
            input->getRowLength());

        if (!scaled)
        {
            OE_WARN << LC << "mipmapImageInPlace: failed to scale image mip level " << level << std::endl;
            return;
        }
    }
}

const osg::Image*
ImageUtils::compressImage(const osg::Image* input, const std::string& method)
{
    OE_PROFILING_ZONE;

    if (!input)
        return input;

    if (input->isCompressed())
        return input;

    if (method.empty() || method == "none")
        return input;

    if (method == "gpu")
        return input;

    // return the input if nothing works
    osg::Image* output = const_cast<osg::Image*>(input);

    if (auto* ip = compressionProcessor(method))
    {
        output = osg::clone(input, osg::CopyOp::DEEP_COPY_ALL);


        osg::Texture::InternalFormatMode mode;

        if (input->getPixelFormat() == GL_RG)
            mode = osg::Texture::USE_RGTC2_COMPRESSION;
        else if (hasAlphaChannel(input))
            mode = osg::Texture::USE_S3TC_DXT5_COMPRESSION;
        else
            mode = osg::Texture::USE_S3TC_DXT1_COMPRESSION;

        ip->compress(
            *output,        // image to compress
            mode,           // compression mode
            true,           // generate mipmaps if possible
            true,           // resize to power of 2
            ip->USE_CPU,    // technique (always use CPU here)
            ip->FASTEST);   // quality
    }

    return output;
}

void
ImageUtils::compressImageInPlace(osg::Image* input, const std::string& method)
{
    OE_PROFILING_ZONE;

    // prevent 2 threads from compressing the same object at the same time
    static Threading::Gate<void*> gate;
    Threading::ScopedGate<void*> lock(gate, input);

    if (!input)
        return;

    if (input->isCompressed())
        return;

    if (method.empty() || method == "none")
        return;

    osg::Texture::InternalFormatMode mode;

    if (input->getPixelFormat() == GL_RG)
        mode = osg::Texture::USE_RGTC2_COMPRESSION;
    else if (hasAlphaChannel(input))
        mode = osg::Texture::USE_S3TC_DXT5_COMPRESSION;
    else
        mode = osg::Texture::USE_S3TC_DXT1_COMPRESSION;

    if (method == "gpu")
    {
        // cheat! don't tell anyone
        input->setInternalTextureFormat(mode);
        return;
    }
    else
    {
        if (auto* ip = compressionProcessor(method))
        {
            ip->compress(
                *input,         // image to compress
                mode,           // compression mode
                true,           // generate mipmaps if possible
                true,           // resize to power of 2
                ip->USE_CPU,    // technique (always use CPU here)
                ip->FASTEST);   // quality
        }

        else
        {
            // CPU didn't work so just use GPU. (cheating)
            input->setInternalTextureFormat(mode);
        }
    }
}

namespace
{
    struct CompressAndMipmapTextures : public TextureAndImageVisitor
    {
        void apply(osg::Texture& texture)
        {
            for (unsigned i = 0; i < texture.getNumImages(); ++i)
            {
                // Only process textures with valid images.
                osg::ref_ptr< osg::Image > image = texture.getImage(i);
                if (image.valid())
                {
                    ImageUtils::compressImageInPlace(image.get());
                    ImageUtils::mipmapImageInPlace(image.get());
                }
                else
                {
                    OE_WARN << "Skipping null image in CompressAndMipmapTextures" << std::endl;
                }
            }
        }
    };
}

void
ImageUtils::compressAndMipmapTextures(osg::Node* node)
{
    if (node)
    {
        CompressAndMipmapTextures visitor;
        node->accept(visitor);
    }
}

namespace
{
    osgDB::ReaderWriter* getReaderWriterForData(const char* data)
    {
        // Warning: don't call this with a short string!
        if (!data) return nullptr;

        // Modified from https://oroboro.com/image-format-magic-bytes/
        // .jpg:  FF D8 FF
        // .png:  89 50 4E 47 0D 0A 1A 0A
        // .gif:  GIF87a
        //        GIF89a
        // .tiff: 49 49 2A 00
        //        4D 4D 00 2A
        // .bmp:  BM
        // .webp: RIFF ???? WEBP
        // .ico   00 00 01 00
        //        00 00 02 00 ( cursor files )
        switch (data[0])
        {
        case '\xFF':
            return (!strncmp(data, "\xFF\xD8\xFF", 3)) ?
                osgDB::Registry::instance()->getReaderWriterForExtension("jpg") : 0;

        case '\x89':
            return (!strncmp(data,
                "\x89\x50\x4E\x47\x0D\x0A\x1A\x0A", 8)) ?
                osgDB::Registry::instance()->getReaderWriterForExtension("png") : 0;

        case 'G':
            return (!strncmp(data, "GIF87a", 6) || !strncmp(data, "GIF89a", 6)) ?
                osgDB::Registry::instance()->getReaderWriterForExtension("gif") : 0;

        case 'I':
            return (!strncmp(data, "\x49\x49\x2A\x00", 4)) ?
                osgDB::Registry::instance()->getReaderWriterForExtension("tif") : 0;

        case 'M':
            return (!strncmp(data, "\x4D\x4D\x00\x2A", 4)) ?
                osgDB::Registry::instance()->getReaderWriterForExtension("tif") : 0;

        case 'B':
            return ((data[1] == 'M')) ?
                osgDB::Registry::instance()->getReaderWriterForExtension("bmp") : 0;

        case 'R':
            return (!strncmp(data, "RIFF", 4)) ?
                osgDB::Registry::instance()->getReaderWriterForExtension("webp") : 0;

        default:
            return nullptr;
        }
    }
}

osgDB::ReaderWriter*
ImageUtils::getReaderWriterForString(const std::string& input)
{
    if (input.length() < 8)
        return nullptr;
    else
        return getReaderWriterForData(input.c_str());
}

osgDB::ReaderWriter*
ImageUtils::getReaderWriterForStream(std::istream& stream) 
{
    // Get the length of the stream
    stream.seekg(0, std::ios::end);
    unsigned int len = stream.tellg();
    stream.seekg(0, std::ios::beg);

    if (len < 8) return 0;

    // Read a 16 byte header
    char data[8];
    stream.read(data, 8);

    // Reset reading
    stream.seekg(0, std::ios::beg);

    return getReaderWriterForData(data);
}

osg::Image*
ImageUtils::readStream(std::istream& stream, const osgDB::Options* options) {

    osgDB::ReaderWriter* rw = getReaderWriterForStream(stream);
    if (!rw) {
        return 0;
    }

    osgDB::ReaderWriter::ReadResult rr = rw->readImage(stream, options);
    if (rr.validImage()) {
        return rr.takeImage();
    }
    return 0;
}

osg::Texture2DArray*
ImageUtils::makeTexture2DArray(osg::Image* image)
{
    std::vector< osg::ref_ptr<osg::Image> > images;
    if (image->r() > 1)
    {
        ImageUtils::flattenImage(image, images);
    }
    else
    {
        images.push_back(image);
    }
    osg::Texture2DArray* tex2dArray = new osg::Texture2DArray();

    tex2dArray->setTextureDepth(images.size());
    tex2dArray->setInternalFormat(images[0]->getInternalTextureFormat());
    tex2dArray->setSourceFormat(images[0]->getPixelFormat());
    for (int i = 0; i < (int)images.size(); ++i)
    {
        tex2dArray->setImage(i, const_cast<osg::Image*>(images[i].get()));
    }
    return tex2dArray;
}

bool
ImageUtils::mix(osg::Image* dest, const osg::Image* src, float a)
{
    if (!dest || !src || dest->s() != src->s() || dest->t() != src->t() || src->r() != dest->r() ||
        !PixelReader::supports(src) ||
        !PixelWriter::supports(dest) )
    {
        return false;
    }

    a = osg::clampBetween( a, 0.0f, 1.0f );

    // Fast path for RGBA8 + RGBA8 (most common composite case).
    if (dest->getPixelFormat() == GL_RGBA && dest->getDataType() == GL_UNSIGNED_BYTE &&
        src->getPixelFormat() == GL_RGBA && src->getDataType() == GL_UNSIGNED_BYTE)
    {
        const int sCount = dest->s();
        const int tCount = dest->t();
        const int rCount = dest->r();
        const unsigned dstRowBytes = dest->getRowStepInBytes();
        const unsigned srcRowBytes = src->getRowStepInBytes();
        const unsigned dstImgBytes = dest->getImageSizeInBytes();
        const unsigned srcImgBytes = src->getImageSizeInBytes();
        const float aScale = a * (1.0f / 255.0f);

        for (int r = 0; r < rCount; ++r)
        {
            unsigned char* dstLayer = dest->data() + r * dstImgBytes;
            const unsigned char* srcLayer = src->data() + r * srcImgBytes;
            for (int t = 0; t < tCount; ++t)
            {
                unsigned char* dp = dstLayer + t * dstRowBytes;
                const unsigned char* sp = srcLayer + t * srcRowBytes;
                for (int s = 0; s < sCount; ++s, dp += 4, sp += 4)
                {
                    const float sa = aScale * static_cast<float>(sp[3]);
                    const float invSa = 1.0f - sa;
                    dp[0] = static_cast<unsigned char>(dp[0] * invSa + sp[0] * sa);
                    dp[1] = static_cast<unsigned char>(dp[1] * invSa + sp[1] * sa);
                    dp[2] = static_cast<unsigned char>(dp[2] * invSa + sp[2] * sa);
                    const float saByte = sa * 255.0f;
                    dp[3] = static_cast<unsigned char>(saByte > dp[3] ? saByte : dp[3]);
                }
            }
        }
        return true;
    }

    // Fast path for RGB8 + RGB8.
    if (dest->getPixelFormat() == GL_RGB && dest->getDataType() == GL_UNSIGNED_BYTE &&
        src->getPixelFormat() == GL_RGB && src->getDataType() == GL_UNSIGNED_BYTE)
    {
        const int sCount = dest->s();
        const int tCount = dest->t();
        const int rCount = dest->r();
        const unsigned dstRowBytes = dest->getRowStepInBytes();
        const unsigned srcRowBytes = src->getRowStepInBytes();
        const unsigned dstImgBytes = dest->getImageSizeInBytes();
        const unsigned srcImgBytes = src->getImageSizeInBytes();
        const float invA = 1.0f - a;

        for (int r = 0; r < rCount; ++r)
        {
            unsigned char* dstLayer = dest->data() + r * dstImgBytes;
            const unsigned char* srcLayer = src->data() + r * srcImgBytes;
            for (int t = 0; t < tCount; ++t)
            {
                unsigned char* dp = dstLayer + t * dstRowBytes;
                const unsigned char* sp = srcLayer + t * srcRowBytes;
                const int bytes = sCount * 3;
                for (int i = 0; i < bytes; ++i)
                    dp[i] = static_cast<unsigned char>(dp[i] * invA + sp[i] * a);
            }
        }
        return true;
    }

    bool srcHasAlpha = hasAlphaChannel(src);
    bool destHasAlpha = hasAlphaChannel(dest);

    osg::Vec4 src_value, dest_value;
    PixelReader read_src(src), read_dest(dest);
    PixelWriter write_dest(dest);

    read_src.forEachPixel([&](auto& i)
        {
            read_src(src_value, i);
            read_dest(dest_value, i);
            float sa = srcHasAlpha ? a * src_value.a() : a;
            float da = destHasAlpha ? dest_value.a() : 1.0f;
            dest_value.set(
                dest_value.r() * (1.0f - sa) + src_value.r() * sa,
                dest_value.g() * (1.0f - sa) + src_value.g() * sa,
                dest_value.b() * (1.0f - sa) + src_value.b() * sa,
                osg::maximum(sa, da));
            write_dest(dest_value, i);
        });

    return true;
}

osg::Image*
ImageUtils::cropImage(const osg::Image* image,
                      double src_minx, double src_miny, double src_maxx, double src_maxy,
                      double &dst_minx, double &dst_miny, double &dst_maxx, double &dst_maxy)
{
    if ( image == 0L )
        return 0L;

    //Compute the desired cropping rectangle
    int windowX        = osg::clampBetween( (int)floor( (dst_minx - src_minx) / (src_maxx - src_minx) * (double)image->s()), 0, image->s()-1);
    int windowY        = osg::clampBetween( (int)floor( (dst_miny - src_miny) / (src_maxy - src_miny) * (double)image->t()), 0, image->t()-1);
    int windowWidth    = osg::clampBetween( (int)ceil(  (dst_maxx - src_minx) / (src_maxx - src_minx) * (double)image->s()) - windowX, 0, image->s());
    int windowHeight   = osg::clampBetween( (int)ceil(  (dst_maxy - src_miny) / (src_maxy - src_miny) * (double)image->t()) - windowY, 0, image->t());

    if (windowX + windowWidth > image->s())
    {
        windowWidth = image->s() - windowX;
    }

    if (windowY + windowHeight > image->t())
    {
        windowHeight = image->t() - windowY;
    }

    if ((windowWidth * windowHeight) == 0)
    {
        return NULL;
    }

    //Compute the actual bounds of the area we are computing
    double res_s = (src_maxx - src_minx) / (double)image->s();
    double res_t = (src_maxy - src_miny) / (double)image->t();

    dst_minx = src_minx + (double)windowX * res_s;
    dst_miny = src_miny + (double)windowY * res_t;
    dst_maxx = dst_minx + (double)windowWidth * res_s;
    dst_maxy = dst_miny + (double)windowHeight * res_t;

    //OE_NOTICE << "Copying from " << windowX << ", " << windowY << ", " << windowWidth << ", " << windowHeight << std::endl;

    //Allocate the croppped image
    osg::Image* cropped = new osg::Image;
    cropped->allocateImage(windowWidth, windowHeight, image->r(), image->getPixelFormat(), image->getDataType());
    cropped->setInternalTextureFormat( image->getInternalTextureFormat() );

    for (int layer=0; layer<image->r(); ++layer)
    {
        for (int src_row = windowY, dst_row=0; dst_row < windowHeight; src_row++, dst_row++)
        {
            if (src_row > image->t()-1) OE_NOTICE << "HeightBroke" << std::endl;
            const void* src_data = image->data(windowX, src_row, layer);
            void* dst_data = cropped->data(0, dst_row, layer);
            memcpy( dst_data, src_data, cropped->getRowSizeInBytes());
        }
    }
    return cropped;
}

osg::Image*
ImageUtils::cropImage(osg::Image* image, unsigned int x, unsigned int y, unsigned int width, unsigned int height)
{
    osg::Image* cropped = new osg::Image;
    cropped->allocateImage(width, height, image->r(), image->getPixelFormat(), image->getDataType());
    cropped->setInternalTextureFormat(image->getInternalTextureFormat());

    for (int layer = 0; layer < image->r(); ++layer)
    {
        for (unsigned src_row = y, dst_row = 0; dst_row < height; src_row++, dst_row++)
        {
            const void* src_data = image->data(x, src_row, layer);
            void* dst_data = cropped->data(0, dst_row, layer);
            memcpy(dst_data, src_data, cropped->getRowSizeInBytes());
        }
    }
    return cropped;
}

bool
ImageUtils::isPowerOfTwo(const osg::Image* image)
{
    return (((image->s() & (image->s()-1))==0) &&
            ((image->t() & (image->t()-1))==0));
}


osg::Image*
ImageUtils::createSharpenedImage( const osg::Image* input )
{
    osg::Image* output = ImageUtils::cloneImage(input);
    const int width = input->s();
    const int height = input->t();
    const int depth = input->r();
    if (width < 3 || height < 3)
        return output;

    const unsigned rowBytes = input->getRowStepInBytes();
    const unsigned imgBytes = input->getImageSizeInBytes();
    const unsigned outRowBytes = output->getRowStepInBytes();
    const unsigned outImgBytes = output->getImageSizeInBytes();
    const int innerBytes = (width - 2) * 4;

    // Filter {0,-1,0, -1,5,-1, 0,-1,0}: 5*center - (up + down + left + right).
    for (int r = 0; r < depth; ++r)
    {
        const unsigned char* srcLayer = input->data() + r * imgBytes;
        unsigned char* dstLayer = output->data() + r * outImgBytes;

        for (int t = 1; t < height - 1; ++t)
        {
            const unsigned char* rowPrev = srcLayer + (t - 1) * rowBytes + 4;
            const unsigned char* rowCurr = srcLayer + t * rowBytes + 4;
            const unsigned char* rowNext = srcLayer + (t + 1) * rowBytes + 4;
            unsigned char* dst = dstLayer + t * outRowBytes + 4;

            for (int i = 0; i < innerBytes; ++i)
            {
                int sum = 5 * static_cast<int>(rowCurr[i])
                    - static_cast<int>(rowPrev[i])
                    - static_cast<int>(rowNext[i])
                    - static_cast<int>(rowCurr[i - 4])
                    - static_cast<int>(rowCurr[i + 4]);
                dst[i] = static_cast<unsigned char>(sum > 255 ? 255 : (sum < 0 ? 0 : sum));
            }
        }
    }
    return output;
}

namespace
{
    static std::mutex s_emptyImageMutex;
    static osg::ref_ptr<osg::Image> s_emptyImage;
}

osg::Image*
ImageUtils::createEmptyImage()
{
    if (!s_emptyImage.valid())
    {
        std::lock_guard<std::mutex> exclusive( s_emptyImageMutex );
        if (!s_emptyImage.valid())
        {
            s_emptyImage = createEmptyImage( 1, 1 );
        }
    }
    return s_emptyImage.get();
}

osg::Image*
ImageUtils::createEmptyImage(unsigned int s, unsigned int t, unsigned int r)
{
    osg::Image* empty = new osg::Image;
    empty->allocateImage(s,t, r, GL_RGBA, GL_UNSIGNED_BYTE);
    empty->setInternalTextureFormat( GL_RGB8A_INTERNAL );
    unsigned char *data = empty->data(0,0);
    memset(data, 0, 4 * s * t * r);
    return empty;
}

namespace
{
    //! Fast SSE2/direct-pointer check that all alpha values in an RGBA8/BGRA8 image are <= alphaThreshold.
    static bool isEmptyRGBA(const osg::Image* image, unsigned char alphaThreshold)
    {
        const int width = image->s();
        const int height = image->t();
        const int depth = image->r();
        const unsigned rowBytes = image->getRowStepInBytes();
        const unsigned imgBytes = image->getImageSizeInBytes();
        const unsigned char* base = image->data();

#ifdef OSGEARTH_HAVE_SSE2
        // Alpha sits in byte 3 of every 4-byte pixel; saturate-subtracting (alphaThreshold in byte 3, 255 in RGB)
        // yields a non-zero byte iff any pixel's alpha > alphaThreshold.
        const __m128i threshMask = _mm_set1_epi32(static_cast<int>(
            (static_cast<unsigned int>(alphaThreshold) << 24) | 0x00FFFFFFu));
        const __m128i zero = _mm_setzero_si128();
#endif
        for (int r = 0; r < depth; ++r)
        {
            const unsigned char* layer = base + r * imgBytes;
            for (int t = 0; t < height; ++t)
            {
                const unsigned char* ptr = layer + t * rowBytes;
                int s = 0;
#ifdef OSGEARTH_HAVE_SSE2
                for (; s + 4 <= width; s += 4, ptr += 16)
                {
                    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr));
                    __m128i excess = _mm_subs_epu8(v, threshMask);
                    if (_mm_movemask_epi8(_mm_cmpeq_epi8(excess, zero)) != 0xFFFF)
                        return false;
                }
#endif
                for (; s < width; ++s, ptr += 4)
                {
                    if (ptr[3] > alphaThreshold)
                        return false;
                }
            }
        }
        return true;
    }
}

bool
ImageUtils::isEmptyImage(const osg::Image* image, float alphaThreshold)
{
    if ( !hasAlphaChannel(image) || !PixelReader::supports(image) )
        return false;

    // Use the fast path RGBA/BGRA function
    if ((image->getPixelFormat() == GL_RGBA || image->getPixelFormat() == GL_BGRA) &&
        image->getDataType() == GL_UNSIGNED_BYTE)
    {
        return isEmptyRGBA(image, (unsigned char)(alphaThreshold * 255.0f));
    }

    bool is_empty = true;
    PixelReader read(image);

    read.forEachPixel([&](auto& iter)
        {
            osg::Vec4 color = read(iter);
            if (color.a() > alphaThreshold)
                is_empty = false, iter.quit();
        });

    return is_empty;
}

osg::Image*
ImageUtils::createOnePixelImage(const osg::Vec4& color)
{
    osg::Image* image = new osg::Image;
    image->allocateImage(1,1,1, GL_RGBA, GL_UNSIGNED_BYTE);
    image->setInternalTextureFormat( GL_RGB8A_INTERNAL );
    PixelWriter write(image);
    write(color, 0, 0);
    return image;
}

bool
ImageUtils::isSingleColorImage(const osg::Image* image, float threshold)
{
    if ( !PixelReader::supports(image) )
        return false;

    if ((image->getPixelFormat() == GL_RGBA || image->getPixelFormat() == GL_BGRA) &&
        image->getDataType() == GL_UNSIGNED_BYTE &&
        image->s() > 0 && image->t() > 0 && image->r() > 0)
    {
        const int width = image->s();
        const int height = image->t();
        const int depth = image->r();
        const unsigned rowBytes = image->getRowStepInBytes();
        const unsigned imgBytes = image->getImageSizeInBytes();
        const unsigned char* base = image->data();
        // Match fabs(byte/255.0f - ref/255.0f) > threshold -> |byte - ref| > floor(threshold * 255.0f)
        const int maxDiff = threshold < 0.0f ? -1 :
            (threshold >= 1.0f ? 255 : static_cast<int>(std::floor(threshold * 255.0f + 1e-6f)));
        if (maxDiff < 0)
            return false;

        int refPacked;
        std::memcpy(&refPacked, base, 4);
#ifdef OSGEARTH_HAVE_SSE2
        const __m128i vRef = _mm_set1_epi32(refPacked);
        const __m128i vDiff = _mm_set1_epi8(static_cast<char>(maxDiff));
        const __m128i zero = _mm_setzero_si128();
#endif
        for (int r = 0; r < depth; ++r)
        {
            const unsigned char* layer = base + r * imgBytes;
            for (int t = 0; t < height; ++t)
            {
                const unsigned char* ptr = layer + t * rowBytes;
                int s = 0;
#ifdef OSGEARTH_HAVE_SSE2
                for (; s + 4 <= width; s += 4, ptr += 16)
                {
                    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr));
                    __m128i absDiff = _mm_or_si128(_mm_subs_epu8(v, vRef), _mm_subs_epu8(vRef, v));
                    __m128i over = _mm_subs_epu8(absDiff, vDiff);
                    if (_mm_movemask_epi8(_mm_cmpeq_epi8(over, zero)) != 0xFFFF)
                        return false;
                }
#endif
                for (; s < width; ++s, ptr += 4)
                {
                    if (std::abs(int(ptr[0]) - int(base[0])) > maxDiff ||
                        std::abs(int(ptr[1]) - int(base[1])) > maxDiff ||
                        std::abs(int(ptr[2]) - int(base[2])) > maxDiff ||
                        std::abs(int(ptr[3]) - int(base[3])) > maxDiff)
                    {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    PixelReader read(image);

    osg::Vec4 referenceColor = read(0, 0, 0);
    float refR = referenceColor.r();
    float refG = referenceColor.g();
    float refB = referenceColor.b();
    float refA = referenceColor.a();

    for(unsigned r=0; r<(unsigned)image->r(); ++r)
    {
        for(unsigned t=0; t<(unsigned)image->t(); ++t)
        {
            for(unsigned s=0; s<(unsigned)image->s(); ++s)
            {
                osg::Vec4 color = read(s, t, r);
                if (   (fabs(color.r()-refR) > threshold)
                    || (fabs(color.g()-refG) > threshold)
                    || (fabs(color.b()-refB) > threshold)
                    || (fabs(color.a()-refA) > threshold) )
                {
                    return false;
                }
            }
        }
    }
    return true;
}

bool
ImageUtils::computeTextureCompressionMode(const osg::Image*                 image,
                                          osg::Texture::InternalFormatMode& out_mode)
{
    if (!image)
        return false;

    const Capabilities& caps = Registry::capabilities();

#if !defined(OSG_GLES2_AVAILABLE) && !defined(OSG_GLES3_AVAILABLE)

    if (image->getPixelFormat() == GL_RGBA && image->getPixelSizeInBits() == 32)
    {
        if (caps.supportsTextureCompression(osg::Texture::USE_S3TC_DXT5_COMPRESSION))
        {
            out_mode = osg::Texture::USE_S3TC_DXT5_COMPRESSION;
            return true;
        }
        //todo: add ETC2
        else if (caps.supportsTextureCompression(osg::Texture::USE_ARB_COMPRESSION))
        {
            out_mode = osg::Texture::USE_ARB_COMPRESSION;
            return true;
        }
    }
    else if (image->getPixelFormat() == GL_RGB && image->getPixelSizeInBits() == 24)
    {
        if (caps.supportsTextureCompression(osg::Texture::USE_S3TC_DXT1_COMPRESSION))
        {
            out_mode = osg::Texture::USE_S3TC_DXT1_COMPRESSION;
            return true;
        }
        else if (caps.supportsTextureCompression(osg::Texture::USE_ETC_COMPRESSION))
        {
            // ETC1 is RGB only
            out_mode = osg::Texture::USE_ETC_COMPRESSION;
            return true;
        }
        else if (caps.supportsTextureCompression(osg::Texture::USE_ARB_COMPRESSION))
        {
            out_mode = osg::Texture::USE_ARB_COMPRESSION;
            return true;
        }
    }

#else // OSG_GLES2_AVAILABLE

    if (caps.supportsTextureCompression(osg::Texture::USE_PVRTC_4BPP_COMPRESSION))
    {
        out_mode = osg::Texture::USE_PVRTC_4BPP_COMPRESSION;
        return true;
    }
    else if (caps.supportsTextureCompression(osg::Texture::USE_PVRTC_2BPP_COMPRESSION))
    {
        out_mode = osg::Texture::USE_PVRTC_2BPP_COMPRESSION;
        return true;
    }
    else if (caps.supportsTextureCompression(osg::Texture::USE_ETC_COMPRESSION))
    {
        out_mode = osg::Texture::USE_ETC_COMPRESSION;
        return true;
    }

#endif

    return false;
}

bool
ImageUtils::replaceNoDataValues(osg::Image*       target,
                                const Bounds&     targetBounds,
                                const osg::Image* reference,
                                const Bounds&     referenceBounds)
{
    if (target == 0L ||
        reference == 0L ||
        !targetBounds.intersects(referenceBounds) )
    {
        return false;
    }

    float
        xscale = width(targetBounds)/width(referenceBounds),
        yscale = height(targetBounds)/height(referenceBounds);

    float
        xbias = targetBounds.xMin() - referenceBounds.xMin(),
        ybias = targetBounds.yMin() - referenceBounds.yMin();

    // Fast direct float* path for single-channel R32F elevation rasters.
    if ((target->getPixelFormat() == GL_RED || target->getPixelFormat() == GL_LUMINANCE) &&
        target->getDataType() == GL_FLOAT &&
        (reference->getPixelFormat() == GL_RED || reference->getPixelFormat() == GL_LUMINANCE) &&
        reference->getDataType() == GL_FLOAT &&
        target->r() == 1 && reference->r() == 1)
    {
        const int ts = target->s();
        const int tt = target->t();
        const int rs = reference->s();
        const int rt = reference->t();
        const unsigned tRowBytes = target->getRowStepInBytes();
        const unsigned rRowBytes = reference->getRowStepInBytes();
        unsigned char* tBase = target->data();
        const unsigned char* rBase = reference->data();

        // Exact-aligned fast path when bounds and dimensions match.
        if (ts == rs && tt == rt && xscale == 1.0f && yscale == 1.0f && xbias == 0.0f && ybias == 0.0f)
        {
            for (int t = 0; t < tt; ++t)
            {
                float* tp = reinterpret_cast<float*>(tBase + t * tRowBytes);
                const float* rp = reinterpret_cast<const float*>(rBase + t * rRowBytes);
                for (int s = 0; s < ts; ++s)
                {
                    if (tp[s] == NO_DATA_VALUE)
                        tp[s] = rp[s];
                }
            }
            return true;
        }

        const float invTs = ts > 1 ? 1.0f / static_cast<float>(ts - 1) : 0.0f;
        const float invTt = tt > 1 ? 1.0f / static_cast<float>(tt - 1) : 0.0f;
        const float maxRS = static_cast<float>(rs - 1);
        const float maxRT = static_cast<float>(rt - 1);
        for (int t = 0; t < tt; ++t)
        {
            float* tp = reinterpret_cast<float*>(tBase + t * tRowBytes);
            const float v = std::max(0.0f, std::min(1.0f, yscale * (static_cast<float>(t) * invTt) + ybias));
            const float rf = v * maxRT;
            const int r0 = std::max(static_cast<int>(std::floor(rf)), 0);
            const int r1 = std::min(r0 + 1, rt - 1);
            const float tmix = r0 < r1 ? (rf - static_cast<float>(r0)) : 0.0f;
            const float* rRow0 = reinterpret_cast<const float*>(rBase + r0 * rRowBytes);
            const float* rRow1 = reinterpret_cast<const float*>(rBase + r1 * rRowBytes);
            for (int s = 0; s < ts; ++s)
            {
                if (tp[s] == NO_DATA_VALUE)
                {
                    const float u = std::max(0.0f, std::min(1.0f, xscale * (static_cast<float>(s) * invTs) + xbias));
                    const float sf = u * maxRS;
                    const int s0 = std::max(static_cast<int>(std::floor(sf)), 0);
                    const int s1 = std::min(s0 + 1, rs - 1);
                    const float smix = s0 < s1 ? (sf - static_cast<float>(s0)) : 0.0f;
                    const float top = rRow0[s0] * (1.0f - smix) + rRow0[s1] * smix;
                    const float bot = rRow1[s0] * (1.0f - smix) + rRow1[s1] * smix;
                    tp[s] = top * (1.0f - tmix) + bot * tmix;
                }
            }
        }
        return true;
    }

    PixelReader readTarget(target);
    PixelWriter writeTarget(target);
    PixelReader readReference(reference);
    osg::Vec4 pixel;

    readTarget.forEachPixel([&](auto& i) {
        readTarget(pixel, i);
        if (pixel.r() == NO_DATA_VALUE)
        {
            osg::Vec4f refValue = readReference(xscale*i.u() + xbias, yscale*i.v() + ybias);
            writeTarget(refValue, i);
        }
    });

    return true;
}

bool
ImageUtils::canConvert( const osg::Image* image, GLenum pixelFormat, GLenum dataType )
{
    if ( !image ) return false;
    return PixelReader::supports( image ) && PixelWriter::supports(pixelFormat, dataType);
}

osg::Image*
ImageUtils::convert(const osg::Image* image, GLenum pixelFormat, GLenum dataType)
{
    if ( !image )
        return 0L;

    // Very fast conversion if possible : clone image
    if ( image->getPixelFormat() == pixelFormat && image->getDataType() == dataType)
    {
        GLenum texFormat = image->getInternalTextureFormat();
        if (dataType != GL_UNSIGNED_BYTE
            || (pixelFormat == GL_RGB  && texFormat == GL_RGB8_INTERNAL)
            || (pixelFormat == GL_RGBA && texFormat == GL_RGB8A_INTERNAL))
        return cloneImage(image);
    }

    // Fast conversions for common GL_UNSIGNED_BYTE formats (respecting row strides and 3D depth).
    if (dataType == GL_UNSIGNED_BYTE && image->getDataType() == GL_UNSIGNED_BYTE)
    {
        const GLenum srcFmt = image->getPixelFormat();
        const int width = image->s();
        const int height = image->t();
        const int depth = image->r();
        const unsigned srcRowBytes = image->getRowStepInBytes();
        const unsigned srcImgBytes = image->getImageSizeInBytes();
        const unsigned char* srcBase = image->data();

        // RGB8 -> RGBA8
        if (srcFmt == GL_RGB && pixelFormat == GL_RGBA)
        {
            osg::Image* result = new osg::Image();
            result->allocateImage(width, height, depth, GL_RGBA, GL_UNSIGNED_BYTE);
            result->setInternalTextureFormat(GL_RGB8A_INTERNAL);
            const unsigned dstRowBytes = result->getRowStepInBytes();
            const unsigned dstImgBytes = result->getImageSizeInBytes();
            unsigned char* dstBase = result->data();

            for (int r = 0; r < depth; ++r)
            {
                const unsigned char* srcLayer = srcBase + r * srcImgBytes;
                unsigned char* dstLayer = dstBase + r * dstImgBytes;
                for (int t = 0; t < height; ++t)
                {
                    const unsigned char* sp = srcLayer + t * srcRowBytes;
                    unsigned char* dp = dstLayer + t * dstRowBytes;
                    int s = 0;
                    // Read 4 bytes safely while at least 4 bytes remain in the source row.
                    for (; s < width - 1; ++s, sp += 3, dp += 4)
                    {
                        unsigned int val;
                        std::memcpy(&val, sp, 4);
                        val |= 0xFF000000u;
                        std::memcpy(dp, &val, 4);
                    }
                    if (s < width)
                    {
                        dp[0] = sp[0];
                        dp[1] = sp[1];
                        dp[2] = sp[2];
                        dp[3] = 0xFFu;
                    }
                }
            }
            return result;
        }

        // RGBA8 -> RGB8 (common for JPEG/MBTiles/TMS tile writing)
        if (srcFmt == GL_RGBA && pixelFormat == GL_RGB)
        {
            osg::Image* result = new osg::Image();
            result->allocateImage(width, height, depth, GL_RGB, GL_UNSIGNED_BYTE);
            result->setInternalTextureFormat(GL_RGB8_INTERNAL);
            const unsigned dstRowBytes = result->getRowStepInBytes();
            const unsigned dstImgBytes = result->getImageSizeInBytes();
            unsigned char* dstBase = result->data();

            for (int r = 0; r < depth; ++r)
            {
                const unsigned char* srcLayer = srcBase + r * srcImgBytes;
                unsigned char* dstLayer = dstBase + r * dstImgBytes;
                for (int t = 0; t < height; ++t)
                {
                    const unsigned char* sp = srcLayer + t * srcRowBytes;
                    unsigned char* dp = dstLayer + t * dstRowBytes;
                    int s = 0;
                    // Write 4 bytes at a time while at least 4 destination bytes remain in the row.
                    for (; s + 4 <= width; s += 4, sp += 16, dp += 12)
                    {
                        dp[0]  = sp[0];  dp[1]  = sp[1];  dp[2]  = sp[2];
                        dp[3]  = sp[4];  dp[4]  = sp[5];  dp[5]  = sp[6];
                        dp[6]  = sp[8];  dp[7]  = sp[9];  dp[8]  = sp[10];
                        dp[9]  = sp[12]; dp[10] = sp[13]; dp[11] = sp[14];
                    }
                    for (; s < width; ++s, sp += 4, dp += 3)
                    {
                        dp[0] = sp[0];
                        dp[1] = sp[1];
                        dp[2] = sp[2];
                    }
                }
            }
            return result;
        }

        // BGRA8 <-> RGBA8 channel swizzle
        if ((srcFmt == GL_BGRA && pixelFormat == GL_RGBA) || (srcFmt == GL_RGBA && pixelFormat == GL_BGRA))
        {
            osg::Image* result = new osg::Image();
            result->allocateImage(width, height, depth, pixelFormat, GL_UNSIGNED_BYTE);
            result->setInternalTextureFormat(pixelFormat == GL_RGBA ? GL_RGB8A_INTERNAL : pixelFormat);
            const unsigned dstRowBytes = result->getRowStepInBytes();
            const unsigned dstImgBytes = result->getImageSizeInBytes();
            unsigned char* dstBase = result->data();
            for (int r = 0; r < depth; ++r)
            {
                const unsigned char* srcLayer = srcBase + r * srcImgBytes;
                unsigned char* dstLayer = dstBase + r * dstImgBytes;
                for (int t = 0; t < height; ++t)
                {
                    const unsigned char* sp = srcLayer + t * srcRowBytes;
                    unsigned char* dp = dstLayer + t * dstRowBytes;
                    for (int s = 0; s < width; ++s, sp += 4, dp += 4)
                    {
                        dp[0] = sp[2];
                        dp[1] = sp[1];
                        dp[2] = sp[0];
                        dp[3] = sp[3];
                    }
                }
            }
            return result;
        }

        // RED8 / LUMINANCE8 -> RGBA8 or RGB8
        if ((srcFmt == GL_RED || srcFmt == GL_LUMINANCE) && (pixelFormat == GL_RGBA || pixelFormat == GL_RGB))
        {
            osg::Image* result = new osg::Image();
            result->allocateImage(width, height, depth, pixelFormat, GL_UNSIGNED_BYTE);
            result->setInternalTextureFormat(pixelFormat == GL_RGBA ? GL_RGB8A_INTERNAL : GL_RGB8_INTERNAL);
            const unsigned dstRowBytes = result->getRowStepInBytes();
            const unsigned dstImgBytes = result->getImageSizeInBytes();
            unsigned char* dstBase = result->data();
            const bool isRGBA = (pixelFormat == GL_RGBA);

            for (int r = 0; r < depth; ++r)
            {
                const unsigned char* srcLayer = srcBase + r * srcImgBytes;
                unsigned char* dstLayer = dstBase + r * dstImgBytes;
                for (int t = 0; t < height; ++t)
                {
                    const unsigned char* sp = srcLayer + t * srcRowBytes;
                    unsigned char* dp = dstLayer + t * dstRowBytes;
                    if (isRGBA)
                    {
                        for (int s = 0; s < width; ++s, dp += 4)
                        {
                            const unsigned char v = sp[s];
                            dp[0] = v; dp[1] = v; dp[2] = v; dp[3] = 0xFFu;
                        }
                    }
                    else
                    {
                        for (int s = 0; s < width; ++s, dp += 3)
                        {
                            const unsigned char v = sp[s];
                            dp[0] = v; dp[1] = v; dp[2] = v;
                        }
                    }
                }
            }
            return result;
        }
    }

    // Test if generic conversion is possible
    if ( !canConvert(image, pixelFormat, dataType) )
        return 0L;

    // Generic conversion : use PixelVisitor (every pixel is overwritten below, so no memset needed)
    osg::Image* result = new osg::Image();
    result->allocateImage(image->s(), image->t(), image->r(), pixelFormat, dataType);

    if ( pixelFormat == GL_RGB && dataType == GL_UNSIGNED_BYTE )
        result->setInternalTextureFormat( GL_RGB8_INTERNAL );
    else if ( pixelFormat == GL_RGBA && dataType == GL_UNSIGNED_BYTE )
        result->setInternalTextureFormat( GL_RGB8A_INTERNAL );
    else
        result->setInternalTextureFormat( pixelFormat );

    // copy image to result
    PixelReader read(image);
    PixelWriter write(result);

    osg::Vec4 value;
    read.forEachPixel([&](auto& i) {
        read(value, i);
        write(value, i);
    });

    return result;
}

osg::Image*
ImageUtils::convertToRGB8(const osg::Image *image)
{
    return convert( image, GL_RGB, GL_UNSIGNED_BYTE );
}

osg::Image*
ImageUtils::convertToRGBA8(const osg::Image* image)
{
    return convert( image, GL_RGBA, GL_UNSIGNED_BYTE );
}

bool
ImageUtils::areEquivalent(const osg::Image *lhs, const osg::Image *rhs)
{
    if (lhs == rhs) return true;

    if ((lhs->s() == rhs->s()) &&
        (lhs->t() == rhs->t()) &&
        (lhs->r() == rhs->r()) &&
        (lhs->getInternalTextureFormat() == rhs->getInternalTextureFormat()) &&
        (lhs->getPixelFormat() == rhs->getPixelFormat()) &&
        (lhs->getDataType() == rhs->getDataType()) &&
        (lhs->getPacking() == rhs->getPacking()) &&
        (lhs->getImageSizeInBytes() == rhs->getImageSizeInBytes()))
    {
        return std::memcmp(lhs->data(), rhs->data(), lhs->getImageSizeInBytes()) == 0;
    }

    return false;
}

bool
ImageUtils::hasAlphaChannel(const osg::Image* image)
{
    return image && (
        image->getPixelFormat() == GL_RGBA ||
        image->getPixelFormat() == GL_BGRA ||
        image->getPixelFormat() == GL_LUMINANCE_ALPHA ||
        image->getPixelFormat() == GL_COMPRESSED_RGBA_S3TC_DXT1_EXT ||
        image->getPixelFormat() == GL_COMPRESSED_RGBA_S3TC_DXT3_EXT ||
        image->getPixelFormat() == GL_COMPRESSED_RGBA_S3TC_DXT5_EXT ||
        image->getPixelFormat() == GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG ||
        image->getPixelFormat() == GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG );
}


bool
ImageUtils::hasTransparency(const osg::Image* image, float threshold)
{
    if ( !image || !hasAlphaChannel(image) || !PixelReader::supports(image) )
        return false;

    if ((image->getPixelFormat() == GL_RGBA || image->getPixelFormat() == GL_BGRA) &&
        image->getDataType() == GL_UNSIGNED_BYTE)
    {
        if (threshold <= 0.0f)
            return false;
        const int width = image->s();
        const int height = image->t();
        const int depth = image->r();
        if (threshold > 1.0f)
            return width > 0 && height > 0 && depth > 0;
        const unsigned rowBytes = image->getRowStepInBytes();
        const unsigned imgBytes = image->getImageSizeInBytes();
        const unsigned char* base = image->data();

        // Find smallest integer byte value >= threshold * 255.0f; any alpha strictly less is transparent.
        const int byteThreshold = threshold >= 1.0f ? 255 :
            static_cast<int>(std::ceil(threshold * 255.0f - 1e-6f));
        if (byteThreshold <= 0)
            return false;

#ifdef OSGEARTH_HAVE_SSE2
        const __m128i alphaMask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
        const __m128i vThresh = _mm_set1_epi32(static_cast<int>(static_cast<unsigned int>(byteThreshold) << 24));
        const __m128i zero = _mm_setzero_si128();
#endif
        for (int r = 0; r < depth; ++r)
        {
            const unsigned char* layer = base + r * imgBytes;
            for (int t = 0; t < height; ++t)
            {
                const unsigned char* ptr = layer + t * rowBytes;
                int s = 0;
#ifdef OSGEARTH_HAVE_SSE2
                if (byteThreshold == 255)
                {
                    for (; s + 4 <= width; s += 4, ptr += 16)
                    {
                        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr));
                        __m128i a = _mm_and_si128(v, alphaMask);
                        if (_mm_movemask_epi8(_mm_cmpeq_epi32(a, alphaMask)) != 0xFFFF)
                            return true;
                    }
                }
                else
                {
                    for (; s + 4 <= width; s += 4, ptr += 16)
                    {
                        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr));
                        // subs_epu8(vThresh, v) is non-zero in byte 3 iff v.a < byteThreshold.
                        __m128i deficit = _mm_subs_epu8(vThresh, v);
                        if (_mm_movemask_epi8(_mm_cmpeq_epi8(deficit, zero)) != 0xFFFF)
                            return true;
                    }
                }
#endif
                for (; s < width; ++s, ptr += 4)
                {
                    if (ptr[3] < byteThreshold)
                        return true;
                }
            }
        }
        return false;
    }

    PixelReader read(image);
    for( int r=0; r<image->r(); ++r)
        for( int t=0; t<image->t(); ++t )
            for( int s=0; s<image->s(); ++s )
                if ( read(s, t, r).a() < threshold )
                    return true;

    return false;
}

#if 0
bool
ImageUtils::generateMipmaps(osg::Texture* tex)
{
    OE_PROFILING_ZONE;

    // Verify that this texture requests mipmaps:
    osg::Texture::FilterMode minFilter = tex->getFilter(tex->MIN_FILTER);

    bool mipsRequested =
        minFilter == tex->LINEAR_MIPMAP_LINEAR ||
        minFilter == tex->LINEAR_MIPMAP_NEAREST ||
        minFilter == tex->NEAREST_MIPMAP_LINEAR ||
        minFilter == tex->NEAREST_MIPMAP_NEAREST;

    bool mipsAdded = false;

    if (mipsRequested && tex->getNumImages() > 0)
    {
        for (unsigned i = 0; i < tex->getNumImages(); ++i)
        {
           //Can't use || since it short circuits when optimizations are on.
            mipsAdded |= generateMipmaps(tex->getImage(i));
        }
    }

    if (mipsAdded)
    {
        tex->setUseHardwareMipMapGeneration(false);
    }

    return mipsAdded;
}
#endif

bool
ImageUtils::convertToPremultipliedAlpha(osg::Image* image)
{
    if ( !PixelReader::supports(image) || !PixelWriter::supports(image) )
        return false;

    if ((image->getPixelFormat() == GL_RGBA || image->getPixelFormat() == GL_BGRA) &&
        image->getDataType() == GL_UNSIGNED_BYTE)
    {
        const int width = image->s();
        const int height = image->t();
        const int depth = image->r();
        const unsigned rowBytes = image->getRowStepInBytes();
        const unsigned imgBytes = image->getImageSizeInBytes();
        unsigned char* base = image->data();

#ifdef OSGEARTH_HAVE_SSE2
        const __m128i zero = _mm_setzero_si128();
        const __m128i alphaMask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
        const __m128i rgbMask = _mm_set1_epi32(static_cast<int>(0x00FFFFFFu));
        const __m128i ones = _mm_set1_epi16(1);
#endif
        for (int r = 0; r < depth; ++r)
        {
            unsigned char* layer = base + r * imgBytes;
            for (int t = 0; t < height; ++t)
            {
                unsigned char* ptr = layer + t * rowBytes;
                int s = 0;
#ifdef OSGEARTH_HAVE_SSE2
                // Process 4 RGBA/BGRA pixels per iteration; exact integer floor(c * a / 255) via
                // ((c * a) + 1 + ((c * a) >> 8)) >> 8 (exact for all c, a in [0..255], matching truncation).
                for (; s + 4 <= width; s += 4, ptr += 16)
                {
                    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr));
                    __m128i lo = _mm_unpacklo_epi8(v, zero); // [r0,g0,b0,a0, r1,g1,b1,a1]
                    __m128i hi = _mm_unpackhi_epi8(v, zero); // [r2,g2,b2,a2, r3,g3,b3,a3]

                    __m128i aLo = _mm_shufflelo_epi16(lo, _MM_SHUFFLE(3, 3, 3, 3));
                    aLo = _mm_shufflehi_epi16(aLo, _MM_SHUFFLE(3, 3, 3, 3));
                    __m128i aHi = _mm_shufflelo_epi16(hi, _MM_SHUFFLE(3, 3, 3, 3));
                    aHi = _mm_shufflehi_epi16(aHi, _MM_SHUFFLE(3, 3, 3, 3));

                    __m128i pLo = _mm_mullo_epi16(lo, aLo);
                    __m128i pHi = _mm_mullo_epi16(hi, aHi);

                    // Exact floor(x / 255) for all uint16 x in [0, 255*255]: ((x + 1 + (x >> 8)) >> 8)
                    // has max intermediate value 65025 + 1 + 254 = 65280 <= 65535 (no uint16 overflow).
                    __m128i qLo = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(pLo, ones), _mm_srli_epi16(pLo, 8)), 8);
                    __m128i qHi = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(pHi, ones), _mm_srli_epi16(pHi, 8)), 8);

                    __m128i packed = _mm_packus_epi16(qLo, qHi);
                    __m128i result = _mm_or_si128(_mm_and_si128(packed, rgbMask), _mm_and_si128(v, alphaMask));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(ptr), result);
                }
#endif
                for (; s < width; ++s, ptr += 4)
                {
                    const unsigned a = ptr[3];
                    ptr[0] = static_cast<unsigned char>((ptr[0] * a) / 255u);
                    ptr[1] = static_cast<unsigned char>((ptr[1] * a) / 255u);
                    ptr[2] = static_cast<unsigned char>((ptr[2] * a) / 255u);
                }
            }
        }
        return true;
    }

    PixelReader read(image);
    PixelWriter write(image);

    osg::Vec4 c;
    read.forEachPixel([&](auto& iter) {
        read(c, iter);
        c.set(c.r()*c.a(), c.g()*c.a(), c.b()*c.a(), c.a());
        write(c, iter);
    });
    return true;
}


bool
ImageUtils::isCompressed(const osg::Image *image)
{
    //Later versions of OSG have an Image::isCompressed function but earlier versions like 2.8.3 do not.  This is a workaround so that
    //we can tell if an image is compressed on all versions of OSG.
    switch(image->getPixelFormat())
    {
        case(GL_COMPRESSED_ALPHA_ARB):
        case(GL_COMPRESSED_INTENSITY_ARB):
        case(GL_COMPRESSED_LUMINANCE_ALPHA_ARB):
        case(GL_COMPRESSED_LUMINANCE_ARB):
        case(GL_COMPRESSED_RGBA_ARB):
        case(GL_COMPRESSED_RGB_ARB):
        case(GL_COMPRESSED_RGB_S3TC_DXT1_EXT):
        case(GL_COMPRESSED_RGBA_S3TC_DXT1_EXT):
        case(GL_COMPRESSED_RGBA_S3TC_DXT3_EXT):
        case(GL_COMPRESSED_RGBA_S3TC_DXT5_EXT):
        case(GL_COMPRESSED_SIGNED_RED_RGTC1_EXT):
        case(GL_COMPRESSED_RED_RGTC1_EXT):
        case(GL_COMPRESSED_SIGNED_RED_GREEN_RGTC2_EXT):
        case(GL_COMPRESSED_RED_GREEN_RGTC2_EXT):
        case(GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG):
        case(GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG):
        case(GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG):
        case(GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG):
            return true;
        default:
            return false;
    }
}


bool
ImageUtils::isFloatingPointInternalFormat(GLint i)
{
    return
        (i >= 0x8C10 && i <= 0x8C17) || // GL_TEXTURE_RED_TYPE_ARB, et al
        (i >= 0x8814 && i <= 0x881F);   // GL_RGBA32F_ARB, et al
}

std::string
ImageUtils::getInternalFormatString(GLint internalFormat)
{
    switch (internalFormat)
    {
        // Basic pixel formats
        case GL_ALPHA:          return "GL_ALPHA";
        case GL_LUMINANCE:      return "GL_LUMINANCE";
        case GL_LUMINANCE_ALPHA: return "GL_LUMINANCE_ALPHA";
        case GL_INTENSITY:      return "GL_INTENSITY";
        case GL_RED:            return "GL_RED";
        case GL_RG:             return "GL_RG";
        case GL_RGB:            return "GL_RGB";
        case GL_RGBA:           return "GL_RGBA";

        // Sized internal formats - Red/RG
        case GL_R8:             return "GL_R8";
        case GL_R16:            return "GL_R16";
        case GL_R16F:           return "GL_R16F";
        case GL_R32F:           return "GL_R32F";
        case GL_R8I:            return "GL_R8I";
        case GL_R8UI:           return "GL_R8UI";
        case GL_R16I:           return "GL_R16I";
        case GL_R16UI:          return "GL_R16UI";
        case GL_R32I:           return "GL_R32I";
        case GL_R32UI:          return "GL_R32UI";
        case GL_RG8:            return "GL_RG8";
        case GL_RG16:           return "GL_RG16";
        case GL_RG16F:          return "GL_RG16F";
        case GL_RG32F:          return "GL_RG32F";
        case GL_RG8I:           return "GL_RG8I";
        case GL_RG8UI:          return "GL_RG8UI";
        case GL_RG16I:          return "GL_RG16I";
        case GL_RG16UI:         return "GL_RG16UI";
        case GL_RG32I:          return "GL_RG32I";
        case GL_RG32UI:         return "GL_RG32UI";

        // Sized internal formats - RGB
        case GL_RGB8:           return "GL_RGB8";
        case GL_RGB16:          return "GL_RGB16";

        // Sized internal formats - RGBA
        case GL_RGBA8:          return "GL_RGBA8";
        case GL_RGBA16:         return "GL_RGBA16";

        // Depth formats
        case GL_DEPTH_COMPONENT:   return "GL_DEPTH_COMPONENT";
        case GL_DEPTH_COMPONENT16: return "GL_DEPTH_COMPONENT16";
        case GL_DEPTH_COMPONENT24: return "GL_DEPTH_COMPONENT24";
        case GL_DEPTH_COMPONENT32: return "GL_DEPTH_COMPONENT32";
        case GL_DEPTH_COMPONENT32F: return "GL_DEPTH_COMPONENT32F";

        // Compressed formats - generic
        case GL_COMPRESSED_ALPHA:           return "GL_COMPRESSED_ALPHA";
        case GL_COMPRESSED_LUMINANCE:       return "GL_COMPRESSED_LUMINANCE";
        case GL_COMPRESSED_LUMINANCE_ALPHA: return "GL_COMPRESSED_LUMINANCE_ALPHA";
        case GL_COMPRESSED_INTENSITY:       return "GL_COMPRESSED_INTENSITY";
        case GL_COMPRESSED_RGB:             return "GL_COMPRESSED_RGB";
        case GL_COMPRESSED_RGBA:            return "GL_COMPRESSED_RGBA";

        // Compressed formats - RGTC
        case GL_COMPRESSED_RED_RGTC1_EXT:           return "GL_COMPRESSED_RED_RGTC1_EXT";
        case GL_COMPRESSED_SIGNED_RED_RGTC1_EXT:    return "GL_COMPRESSED_SIGNED_RED_RGTC1_EXT";
        case GL_COMPRESSED_RED_GREEN_RGTC2_EXT:     return "GL_COMPRESSED_RED_GREEN_RGTC2_EXT";
        case GL_COMPRESSED_SIGNED_RED_GREEN_RGTC2_EXT: return "GL_COMPRESSED_SIGNED_RED_GREEN_RGTC2_EXT";

        // Compressed formats - S3TC/DXT
        case 0x83F0: /* GL_COMPRESSED_RGB_S3TC_DXT1_EXT */    return "GL_COMPRESSED_RGB_S3TC_DXT1_EXT";
        case 0x83F1: /* GL_COMPRESSED_RGBA_S3TC_DXT1_EXT */   return "GL_COMPRESSED_RGBA_S3TC_DXT1_EXT";
        case 0x83F2: /* GL_COMPRESSED_RGBA_S3TC_DXT3_EXT */   return "GL_COMPRESSED_RGBA_S3TC_DXT3_EXT";
        case 0x83F3: /* GL_COMPRESSED_RGBA_S3TC_DXT5_EXT */   return "GL_COMPRESSED_RGBA_S3TC_DXT5_EXT";

        // Compressed formats - PVRTC
        case GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG:    return "GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG";
        case GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG:    return "GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG";
        case GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG:   return "GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG";
        case GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG:   return "GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG";

        default:
            return "UNKNOWN";
    }
}

bool
ImageUtils::sameFormat(const osg::Image* lhs, const osg::Image* rhs)
{
    return
        lhs != 0L &&
        rhs != 0L &&
        lhs->getPixelFormat() == rhs->getPixelFormat() &&
        lhs->getDataType()    == rhs->getDataType();
}

bool
ImageUtils::textureArrayCompatible(const osg::Image* lhs, const osg::Image* rhs)
{
    return
        sameFormat(lhs, rhs) &&
        lhs->s() == rhs->s() &&
        lhs->t() == rhs->t() &&
        lhs->r() == rhs->r();
}

//------------------------------------------------------------------------

namespace
{
    //static const double r10= 1.0/1023.0;
    //static const double r8 = 1.0/255.0;
    //static const double r6 = 1.0/63.0;
    static const double r5 = 1.0/31.0;
    //static const double r4 = 1.0/15.0;
    static const double r3 = 1.0/7.0;
    static const double r2 = 1.0/3.0;

    // The scale factors to convert from an image data type to a
    // float. This is copied from OSG; I think the factors for the signed
    // types are wrong, but need to investigate further.

    template<typename T> struct GLTypeTraits;

    template<> struct GLTypeTraits<GLbyte>
    {
        static double scale(bool norm) { return norm? 1.0/128.0 : 1.0; } // XXX
        static double invScale(bool norm) { return norm? 128.0 : 1.0; }
    };

    template<> struct GLTypeTraits<GLubyte>
    {
        static double scale(bool norm) { return norm? 1.0/255.0 : 1.0; }
        static double invScale(bool norm) { return norm? 255.0 : 1.0; }
    };

    template<> struct GLTypeTraits<GLshort>
    {
        static double scale(bool norm) { return norm? 1.0/32768.0 : 1.0; } // XXX
        static double invScale(bool norm) { return norm? 32768.0 : 1.0; }
    };

    template<> struct GLTypeTraits<GLushort>
    {
        static double scale(bool norm) { return norm? 1.0/65535.0 : 1.0; }
        static double invScale(bool norm) { return norm? 65535.0 : 1.0; }
    };

    template<> struct GLTypeTraits<GLint>
    {
        static double scale(bool norm) { return norm? 1.0/2147483648.0 : 1.0; } // XXX
        static double invScale(bool norm) { return norm? 2147483648.0 : 1.0; }
    };

    template<> struct GLTypeTraits<GLuint>
    {
        static double scale(bool norm) { return norm? 1.0/4294967295.0 : 1.0; }
        static double invScale(bool norm) { return norm? 4294967295.0 : 1.0; }
    };

    template<> struct GLTypeTraits<GLfloat>
    {
        static double scale(bool norm) { return 1.0; }
        static double invScale(bool norm) { return 1.0; }
    };

    //! Inline pixel address helper for internal ColorWriter specializations
    //! (avoids cross-TU calls to exported PixelWriter::data).
    static inline unsigned char* writerData(const ImageUtils::PixelWriter* iw, int s, int t, int r, int m)
    {
        return m == 0 ?
            iw->_image->data() + s * iw->_colBytes + t * iw->_rowBytes + r * iw->_imageBytes :
            iw->_image->getMipmapData(m) + s * iw->_colBytes + t * (iw->_rowBytes >> m) + r * (iw->_imageBytes >> m);
    }

    // The Reader function that performs the read.
    template<int Format, typename T> struct ColorReader;
    template<int Format, typename T> struct ColorWriter;

    template<typename T>
    struct ColorReader<GL_DEPTH_COMPONENT, T>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            const T* ptr = (const T*)ia->data(s, t, r, m);
            float d = float(*ptr) * GLTypeTraits<T>::scale(ia->_normalized);
            return osg::Vec4f(d, d, d, 1.0f);
        }
    };

    template<typename T>
    struct ColorWriter<GL_DEPTH_COMPONENT, T>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m)
        {
            T* ptr = (T*)writerData(iw, s, t, r, m);
            (*ptr) = (T)(c.r() * GLTypeTraits<T>::invScale(iw->_normalized));
        }
    };

    template<typename T>
    struct ColorReader<GL_LUMINANCE, T>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            const T* ptr = (const T*)ia->data(s, t, r, m);
            float red = float(*ptr) * GLTypeTraits<T>::scale(ia->_normalized);
            return osg::Vec4f(red, red, red, 1.0f);
        }
    };

    template<typename T>
    struct ColorWriter<GL_LUMINANCE, T>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m)
        {
            T* ptr = (T*)writerData(iw, s, t, r, m);
            (*ptr) = (T)(c.r() * GLTypeTraits<T>::invScale(iw->_normalized));
        }
    };

    template<typename T>
    struct ColorReader<GL_RED, T>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            const T* ptr = (const T*)ia->data(s, t, r, m);
            float red = float(*ptr) * GLTypeTraits<T>::scale(ia->_normalized);
            return osg::Vec4f(red, red, red, 1.0f);
        }
    };

    template<typename T>
    struct ColorWriter<GL_RED, T>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m)
        {
            T* ptr = (T*)writerData(iw, s, t, r, m);
            (*ptr) = (T)(c.r() * GLTypeTraits<T>::invScale(iw->_normalized));
        }
    };

    template<typename T>
    struct ColorReader<GL_ALPHA, T>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            const T* ptr = (const T*)ia->data(s, t, r, m);
            float a = float(*ptr) * GLTypeTraits<T>::scale(ia->_normalized);
            return osg::Vec4f(1.0f, 1.0f, 1.0f, a);
        }
    };

    template<typename T>
    struct ColorWriter<GL_ALPHA, T>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m)
        {
            T* ptr = (T*)writerData(iw, s, t, r, m);
            (*ptr) = (T)(c.a() * GLTypeTraits<T>::invScale(iw->_normalized));
        }
    };

    template<typename T>
    struct ColorReader<GL_LUMINANCE_ALPHA, T>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            float scale = GLTypeTraits<T>::scale(ia->_normalized);
            const T* ptr = (const T*)ia->data(s, t, r, m);
            float l = float(*ptr++) * scale;
            float a = float(*ptr) * scale;
            return osg::Vec4f(l, l, l, a);
        }
    };

    template<typename T>
    struct ColorWriter<GL_LUMINANCE_ALPHA, T>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m )
        {
            double invScale = GLTypeTraits<T>::invScale(iw->_normalized);
            T* ptr = (T*)writerData(iw, s, t, r, m);
            *ptr++ = (T)( c.r() * invScale );
            *ptr   = (T)( c.a() * invScale );
        }
    };

    template<typename T>
    struct ColorReader<GL_RG, T>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            float scale = GLTypeTraits<T>::scale(ia->_normalized);
            const T* ptr = (const T*)ia->data(s, t, r, m);
            float red = float(*ptr++) * scale;
            float g = float(*ptr++) * scale;
            return osg::Vec4f(red, g, 0.0f, 1.0f);
        }
    };

    template<typename T>
    struct ColorWriter<GL_RG, T>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m )
        {
            double invScale = GLTypeTraits<T>::invScale(iw->_normalized);
            T* ptr = (T*)writerData(iw, s, t, r, m);
            *ptr++ = (T)( c.r() * invScale );
            *ptr++ = (T)( c.g() * invScale );
        }
    };

    template<typename T>
    struct ColorReader<GL_RGB, T>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            float scale = GLTypeTraits<T>::scale(ia->_normalized);
            const T* ptr = (const T*)ia->data(s, t, r, m);
            float red = float(*ptr++) * scale;
            float g = float(*ptr++) * scale;
            float b = float(*ptr) * scale;
            return osg::Vec4f(red, g, b, 1.0f);
        }
    };

    template<typename T>
    struct ColorWriter<GL_RGB, T>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m )
        {
            double invScale = GLTypeTraits<T>::invScale(iw->_normalized);
            T* ptr = (T*)writerData(iw, s, t, r, m);
            *ptr++ = (T)( c.r() * invScale );
            *ptr++ = (T)( c.g() * invScale );
            *ptr++ = (T)( c.b() * invScale );
        }
    };

    template<typename T>
    struct ColorReader<GL_RGBA, T>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            float scale = GLTypeTraits<T>::scale(ia->_normalized);
            const T* ptr = (const T*)ia->data(s, t, r, m);
            float red = float(*ptr++) * scale;
            float g = float(*ptr++) * scale;
            float b = float(*ptr++) * scale;
            float a = float(*ptr) * scale;
            return osg::Vec4f(red, g, b, a);
        }
    };

    template<typename T>
    struct ColorWriter<GL_RGBA, T>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m)
        {
            double invScale = GLTypeTraits<T>::invScale(iw->_normalized);
            T* ptr = (T*)writerData(iw, s, t, r, m);
            *ptr++ = (T)( c.r() * invScale );
            *ptr++ = (T)( c.g() * invScale );
            *ptr++ = (T)( c.b() * invScale );
            *ptr++ = (T)( c.a() * invScale );
        }
    };

    template<typename T>
    struct ColorReader<GL_BGR, T>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            float scale = GLTypeTraits<T>::scale(ia->_normalized);
            const T* ptr = (const T*)ia->data(s, t, r, m);
            float b = float(*ptr++) * scale;
            float g = float(*ptr++) * scale;
            float red = float(*ptr) * scale;
            return osg::Vec4f(red, g, b, 1.0f);
        }
    };

    template<typename T>
    struct ColorWriter<GL_BGR, T>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m )
        {
            double invScale = GLTypeTraits<T>::invScale(iw->_normalized);
            T* ptr = (T*)writerData(iw, s, t, r, m);
            *ptr++ = (T)( c.b() * invScale );
            *ptr++ = (T)( c.g() * invScale );
            *ptr++ = (T)( c.r() * invScale );
        }
    };

    template<typename T>
    struct ColorReader<GL_BGRA, T>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            float scale = GLTypeTraits<T>::scale(ia->_normalized);
            const T* ptr = (const T*)ia->data(s, t, r, m);
            float b = float(*ptr++) * scale;
            float g = float(*ptr++) * scale;
            float red = float(*ptr++) * scale;
            float a = float(*ptr) * scale;
            return osg::Vec4f(red, g, b, a);
        }
    };

    template<typename T>
    struct ColorWriter<GL_BGRA, T>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m )
        {
            double invScale = GLTypeTraits<T>::invScale(iw->_normalized);
            T* ptr = (T*)writerData(iw, s, t, r, m);
            *ptr++ = (T)( c.b() * invScale );
            *ptr++ = (T)( c.g() * invScale );
            *ptr++ = (T)( c.r() * invScale );
            *ptr++ = (T)( c.a() * invScale );
        }
    };

    template<typename T>
    struct ColorReader<0, T>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            return osg::Vec4f(1.0f, 1.0f, 1.0f, 1.0f);
        }
    };

    template<typename T>
    struct ColorWriter<0, T>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m )
        {
            //nop
        }
    };

    template<>
    struct ColorReader<GL_UNSIGNED_SHORT_5_5_5_1, GLushort>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            GLushort p = *(const GLushort*)ia->data(s, t, r, m);
            //internal format GL_RGB5_A1 is implied
            return osg::Vec4f(
                r5*(float)(p>>11),
                r5*(float)((p&0x7c0)>>6),
                r5*(float)((p&0x3e)>>1),
                (float)(p&0x1));
        }
    };

    template<>
    struct ColorWriter<GL_UNSIGNED_SHORT_5_5_5_1, GLushort>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m )
        {
            GLushort
                red = (unsigned short)(c.r()*255),
                g = (unsigned short)(c.g()*255),
                b = (unsigned short)(c.b()*255),
                a = c.a() < 0.15 ? 0 : 1;

            GLushort* ptr = (GLushort*)iw->data(s, t, r, m);
            *ptr = (((red) & (0xf8)) << 8) | (((g) & (0xf8)) << 3) | (((b) & (0xF8)) >> 2) | a;
        }
    };

    template<>
    struct ColorReader<GL_UNSIGNED_BYTE_3_3_2, GLubyte>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* ia, int s, int t, int r, int m)
        {
            GLubyte p = *(const GLubyte*)ia->data(s,t,r,m);
            // internal format GL_R3_G3_B2 is implied
            return osg::Vec4f( r3*(float)(p>>5), r3*(float)((p&0x28)>>2), r2*(float)(p&0x3), 1.0f );
        }
    };

    template<>
    struct ColorWriter<GL_UNSIGNED_BYTE_3_3_2, GLubyte>
    {
        static void write(const ImageUtils::PixelWriter* iw, const osg::Vec4f c, int s, int t, int r, int m )
        {
            GLubyte* ptr = (GLubyte*)iw->data(s,t,r,m);
            OE_WARN << LC << "Target GL_UNSIGNED_BYTE_3_3_2 not yet implemented" << std::endl;
        }
    };

    template<>
    struct ColorReader<GL_COMPRESSED_RED_GREEN_RGTC2_EXT, float>
    {
        // RGTC2 == BC5
        // https://learn.microsoft.com/en-us/windows/win32/direct3d10/d3d10-graphics-programming-guide-resources-block-compression#bc5
        static osg::Vec4f read(const ImageUtils::PixelReader* pr, int s, int t, int r, int m)
        {
            static const int BLOCK_SIZE_BYTES = 16;

            unsigned blocksPerRow = pr->_image->s() / 4;
            unsigned bs = s / 4, bt = t / 4;
            unsigned blockStart = (bt * blocksPerRow + bs) * BLOCK_SIZE_BYTES;
            int ls = s - 4 * bs, lt = t - 4 * bt;
            int index = ls + (4 * lt);

            osg::Vec4f out;

            const std::uint64_t* block_ptr = (const std::uint64_t*)(pr->data() + blockStart);

            for (int n = 0; n <= 1; n++)
            {
                const std::uint64_t& block = *block_ptr++;

                int i = (block >> (16 + (3 * index))) & 0x07;

                float palette[2] = {
                    float((block >> 0) & 0xFF) / 255.0f,
                    float((block >> 8) & 0xFF) / 255.0f
                };

                out[n] =
                    i == 0 ? palette[0] :
                    i == 1 ? palette[1] :
                    palette[0] > palette[1] ? (palette[0] * (float)(8 - i) + palette[1] * (float)(i - 1)) / 7.0f :
                    i == 6 ? 0.0f :
                    i == 7 ? 1.0f :
                    (palette[0] * (float)(6 - i) + palette[1] * (float)(i - 1)) / 5.0f;
            }

            out[2] = 0.0;
            out[3] = 1.0;

            return out;

#if 0 // decodes an entire block - left here as a reference
                float palette[8];
                palette[0] = float((block >> 0) & 0xFF) / 255.0f;
                palette[1] = float((block >> 8) & 0xFF) / 255.0f;

                if (palette[0] > palette[1]) {
                    palette[2] = (6.0f * palette[0] + 1.0f * palette[1]) / 7.0f;
                    palette[3] = (5.0f * palette[0] + 2.0f * palette[1]) / 7.0f;
                    palette[4] = (4.0f * palette[0] + 3.0f * palette[1]) / 7.0f;
                    palette[5] = (3.0f * palette[0] + 4.0f * palette[1]) / 7.0f;
                    palette[6] = (2.0f * palette[0] + 5.0f * palette[1]) / 7.0f;
                    palette[7] = (1.0f * palette[0] + 6.0f * palette[1]) / 7.0f;
                }
                else {
                    palette[2] = (4.0f * palette[0] + 1.0 * palette[1]) / 5.0f;
                    palette[3] = (3.0f * palette[0] + 2.0 * palette[1]) / 5.0f;
                    palette[4] = (2.0f * palette[0] + 3.0 * palette[1]) / 5.0f;
                    palette[5] = (1.0f * palette[0] + 4.0 * palette[1]) / 5.0f;
                    palette[6] = 0.0f;
                    palette[7] = 1.0f;
                }

                // decodes the whole block of indices (left here for reference)
                int indices[16];
                block >>= 16;
                for (int i = 0; i < 16; ++i) {
                    indices[i] = block & 0x07;
                    block >>= 3;
                }

                out[n] = palette[indices[i]];
#endif
        }
    };

    template<>
    struct ColorReader<GL_COMPRESSED_RGB_S3TC_DXT1_EXT, GLubyte>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* pr, int s, int t, int r, int m)
        {
            static const int BLOCK_SIZE_BYTES = 8;

            unsigned int blocksPerRow = pr->_image->s()/4;
            unsigned int bs = s/4, bt = t/4;
            unsigned int blockStart = (bt*blocksPerRow+bs) * BLOCK_SIZE_BYTES;

            const GLushort* p = (const GLushort*)(pr->data() + blockStart);

            GLushort c0p = *p++;
            osg::Vec4f c0(
                (float)(c0p >> 11)/31.0f,
                (float)((c0p & 0x07E0) >> 5)/63.0f,
                (float)((c0p & 0x001F))/31.0f,
                1.0f );

            GLushort c1p = *p++;
            osg::Vec4f c1(
                (float)(c1p >> 11)/31.0f,
                (float)((c1p & 0x07E0) >> 5)/63.0f,
                (float)((c1p & 0x001F))/31.0f,
                1.0f );

            static const float one_third  = 1.0f/3.0f;
            static const float two_thirds = 2.0f/3.0f;

            osg::Vec4f c2, c3;
            if ( c0p > c1p )
            {
                c2 = c0*two_thirds + c1*one_third;
                c3 = c0*one_third  + c1*two_thirds;
            }
            else
            {
                c2 = c0*0.5 + c1*0.5;
                c3.set(0,0,0,1);
            }

            unsigned int table = *(unsigned int*)p;
            int ls = s-4*bs, lt = t-4*bt; //int ls = s % 4, lt = t % 4;
            int x = ls + (4 * lt);

            unsigned int index = (table >> (2*x)) & 0x00000003;

            return
                index == 0? c0 :
                index == 1? c1 :
                index == 2? c2 : c3;
        }
    };

    template<>
    struct ColorReader<GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, GLubyte>
    {
        static osg::Vec4f read(const ImageUtils::PixelReader* pr, int s, int t, int r, int m)
        {
            static const int BLOCK_SIZE_BYTES = 16;

            // blocks are 4x4:
            int blocksPerRow = pr->_image->s() / 4;
            int bs = s / 4, bt = t / 4;
            int blockStart = (bt*blocksPerRow + bs) * BLOCK_SIZE_BYTES;
            int ls = s - 4 * bs, lt = t - 4 * bt;
            int blockIndex = ls + (4 * lt);

            auto ptr = pr->data() + blockStart;
            GLfloat a0 = (float)(*(ptr + 0)) / 255.0f;
            GLfloat a1 = (float)(*(ptr + 1)) / 255.0f;
            const GLubyte* bits = (ptr + 2);
            unsigned long ac1 = bits[2] | (bits[3] << 8) | (bits[4] << 16) | (bits[5] << 24);
            unsigned short ac2 = bits[0] | (bits[1] << 8);

            int ac;
            if (blockIndex <= 12)
                ac = (ac2 >> blockIndex) & 0x7;
            else if (blockIndex == 15)
                ac = (ac2 >> 15) | ((ac1 << 1) & 0x5);
            else
                ac = (ac1 >> (blockIndex - 16)) & 0x7;

            float alpha =
                ac == 0 ? a0 :
                ac == 1 ? a1 :
                a0 > a1 ? (float(8 - ac)*a0 + float(ac - 1)*a1) / 7.0f :
                ac == 6 ? 0.0f :
                ac == 7 ? 1.0f :
                ((float(6 - ac)*a0 + float(ac - 1)*a1)) / 5.0;
            
            // color (same as DXT1)
            const GLushort* p = (const GLushort*)(pr->data() + blockStart + 8);

            GLushort c0p = *p++;
            osg::Vec4f c0(
                (float)(c0p >> 11) / 31.0f,
                (float)((c0p & 0x07E0) >> 5) / 63.0f,
                (float)((c0p & 0x001F)) / 31.0f,
                alpha);

            GLushort c1p = *p++;
            osg::Vec4f c1(
                (float)(c1p >> 11) / 31.0f,
                (float)((c1p & 0x07E0) >> 5) / 63.0f,
                (float)((c1p & 0x001F)) / 31.0f,
                alpha);

            static const float one_third = 1.0f / 3.0f;
            static const float two_thirds = 2.0f / 3.0f;

            osg::Vec4f c2, c3;
            if (c0p > c1p)
            {
                c2 = c0 * two_thirds + c1 * one_third;
                c3 = c0 * one_third + c1 * two_thirds;
            }
            else
            {
                c2 = c0 * 0.5 + c1 * 0.5;
                c3.set(0, 0, 0, alpha);
            }

            unsigned color_lut = *(unsigned*)p;
            unsigned color_index = (color_lut >> (2 * blockIndex)) & 0x3; // 2-bit index

            return
                color_index == 0 ? c0 :
                color_index == 1 ? c1 :
                color_index == 2 ? c2 : c3;
        }
    };

    //! Select an appropriate reader for the given data type.
    //! 
    //! NOTE!!
    //! (Subnote!! We're not doing this anymore! ... if the issue arises again deal with it)
    //! For UNSIGNED data types, we are using a SIGNED reader, except in the case
    //! of GL_UNSIGNED_BYTE. This is because the OSG TIFF reader always declares
    //! the data to be unsigned even when it's not. That's a bug, but it does not
    //! hurt us to generate signed data for unsigned input, so this is an acceptable
    //! workaround.
    //! 
    //! The exception is GL_UNSIGNED_BYTE which is commonly normalized into [0..1]
    //! so we will maintain signed-ness for that.
    template<int GLFormat>
    inline ImageUtils::PixelReader::ReaderFunc
    chooseReader(GLenum dataType)
    {
        switch (dataType)
        {
        case GL_BYTE:
            return &ColorReader<GLFormat, GLbyte>::read;
        case GL_UNSIGNED_BYTE:
            return &ColorReader<GLFormat, GLubyte>::read;
        case GL_SHORT:
            return &ColorReader<GLFormat, GLshort>::read;
        case GL_UNSIGNED_SHORT:
            return &ColorReader<GLFormat, GLushort>::read;
        case GL_INT:
            return &ColorReader<GLFormat, GLint>::read;
        case GL_UNSIGNED_INT:
            return &ColorReader<GLFormat, GLuint>::read;
        case GL_FLOAT:
            return &ColorReader<GLFormat, GLfloat>::read;
        case GL_UNSIGNED_SHORT_5_5_5_1:
            return &ColorReader<GL_UNSIGNED_SHORT_5_5_5_1, GLushort>::read;
        case GL_UNSIGNED_BYTE_3_3_2:
            return &ColorReader<GL_UNSIGNED_BYTE_3_3_2, GLubyte>::read;
        case GL_UNSIGNED_INT_8_8_8_8_REV:
            return &ColorReader<GLFormat, GLubyte>::read;
        default:
            return &ColorReader<0, GLbyte>::read;
        }
    }

    //! Selects a reader based on the input pixel format and type.
    inline ImageUtils::PixelReader::ReaderFunc
    getReader( GLenum pixelFormat, GLenum dataType )
    {
        switch( pixelFormat )
        {
        case GL_DEPTH_COMPONENT:
            return chooseReader<GL_DEPTH_COMPONENT>(dataType);
            break;
        case GL_LUMINANCE:
            return chooseReader<GL_LUMINANCE>(dataType);
            break;
        case GL_RED:
            return chooseReader<GL_RED>(dataType);
            break;
        case GL_ALPHA:
            return chooseReader<GL_ALPHA>(dataType);
            break;
        case GL_LUMINANCE_ALPHA:
            return chooseReader<GL_LUMINANCE_ALPHA>(dataType);
            break;
        case GL_RG:
            return chooseReader<GL_RG>(dataType);
            break;
        case GL_RGB:
            return chooseReader<GL_RGB>(dataType);
            break;
        case GL_RGBA:
            return chooseReader<GL_RGBA>(dataType);
            break;
        case GL_BGR:
            return chooseReader<GL_BGR>(dataType);
            break;
        case GL_BGRA:
            return chooseReader<GL_BGRA>(dataType);
            break;
        case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
            return &ColorReader<GL_COMPRESSED_RGB_S3TC_DXT1_EXT, GLubyte>::read;
            break;
        case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
            return &ColorReader<GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, GLubyte>::read;
            break;
        case GL_COMPRESSED_RED_GREEN_RGTC2_EXT:
            return &ColorReader<GL_COMPRESSED_RED_GREEN_RGTC2_EXT, float>::read;
            break;
        default:
            return 0L;
            break;
        }
    }
}

ImageUtils::PixelReader::PixelReader() :
    _bilinear(false),
    _sampleAsTexture(false),
    _sampleAsRepeatingTexture(false),
    _image(nullptr),
    _read(nullptr)
{
    //nop
}

ImageUtils::PixelReader::PixelReader(const osg::Image* image) :
    _bilinear(false),
    _sampleAsTexture(false),
    _sampleAsRepeatingTexture(false),
    _image(nullptr),
    _read(nullptr)
{
    setImage(image);
}

void
ImageUtils::PixelReader::setImage(const osg::Image* image)
{
    _image = image;

    if (image)
    {
        _normalized = image->getDataType() == GL_UNSIGNED_BYTE;
        _colBytes = _image->getPixelSizeInBits() / 8;
        _rowBytes = _image->getRowStepInBytes(); //getRowSizeInBytes();
        _imageBytes = _image->getImageSizeInBytes();
        GLenum dataType = _image->getDataType();
        _read = getReader( _image->getPixelFormat(), dataType );
        if ( !_read)
        {
            OE_WARN << "[PixelReader] No reader found for pixel format " << std::hex << _image->getPixelFormat() << std::endl;
            _read = &ColorReader<0,GLbyte>::read;
        }
    }
}

void
ImageUtils::PixelReader::setTexture(const osg::Texture* tex)
{
    if (tex)
    {
        setImage(tex->getImage(0));
        setSampleAsTexture(true);
        setBilinear(tex->getFilter(tex->MAG_FILTER) != tex->NEAREST);
        setSampleAsRepeatingTexture(tex->getWrap(tex->WRAP_S) == tex->REPEAT);
    }
}

namespace {
    double fract(double x) {
        return x >= 0.0 ? (x - floor(x)) : (x - ceil(x));
    }
    float fractf(float x) {
        return x >= 0.0 ? (x - floorf(x)) : (x - ceilf(x));
    }
    //float clamp(double x, double a, double b) {
    //    return x<a ? a : x>b ? b : x;
    //}
    float clampf(float x, float a, float b) {
        return x<a ? a : x>b ? b : x;
    }
    double quantizeTo9bits(double x) {
        double frac, tmp = x - (double)(int)(x);
        double frac256 = (double)(int)(tmp*256.0 + 0.5);
        frac = frac256 / 256.0;
        return clamp(frac, 0.0, 1.0);
    }
    float quantizeTo9bitsf(float x) {
        float frac, tmp = x - (float)(int)(x);
        float frac256 = (float)(int)(tmp*256.0f + 0.5f);
        frac = frac256 / 256.0f;
        return clamp(frac, 0.0f, 1.0f);
    }

    // port of sample_2d_nearest from mesa
    /**
     * Sometimes we treat GLfloats as GLints.  On x86 systems, moving a float
     * as an int (thereby using integer registers instead of FP registers) is
     * a performance win.  Typically, this can be done with ordinary casts.
     * But with gcc's -fstrict-aliasing flag (which defaults to on in gcc 3.0)
     * these casts generate warnings.
     * The following union typedef is used to solve that.
     */
    typedef union { GLfloat f; GLint i; GLuint u; } fi_type;

    /** Return (as an integer) floor of float */
    static inline int ifloorf(float f)
    {
#if defined(USE_X86_ASM) && defined(__GNUC__) && defined(__i386__)
        /*
         * IEEE floor for computers that round to nearest or even.
         * 'f' must be between -4194304 and 4194303.
         * This floor operation is done by "(iround(f + .5) + iround(f - .5)) >> 1",
         * but uses some IEEE specific tricks for better speed.
         * Contributed by Josh Vanderhoof
         */
        int ai, bi;
        double af, bf;
        af = (3 << 22) + 0.5 + (double)f;
        bf = (3 << 22) + 0.5 - (double)f;
        /* GCC generates an extra fstp/fld without this. */
        __asm__("fstps %0" : "=m" (ai) : "t" (af) : "st");
        __asm__("fstps %0" : "=m" (bi) : "t" (bf) : "st");
        return (ai - bi) >> 1;
#else
        int ai, bi;
        double af, bf;
        fi_type u;
        af = (3 << 22) + 0.5 + (double)f;
        bf = (3 << 22) + 0.5 - (double)f;
        u.f = (float)af;  ai = u.i;
        u.f = (float)bf;  bi = u.i;
        return (ai - bi) >> 1;
#endif
    }
    //! Fast direct-pointer bilinear sampler for the most common mip-0 image formats, avoiding 4 indirect _read calls.
    static inline bool bilinearSampleFast(
        const ImageUtils::PixelReader* pr,
        int s0, int s1, int t0, int t1, int r,
        float smix, float tmix,
        osg::Vec4f& out)
    {
        const GLenum fmt = pr->_image->getPixelFormat();
        const GLenum dt = pr->_image->getDataType();
        const unsigned char* layer = pr->_image->data() + r * pr->_imageBytes;
        const unsigned char* row0 = layer + t0 * pr->_rowBytes;
        const unsigned char* row1 = layer + t1 * pr->_rowBytes;
        const float ism = 1.0f - smix;
        const float itm = 1.0f - tmix;

        if (dt == GL_UNSIGNED_SHORT && (fmt == GL_RED || fmt == GL_LUMINANCE))
        {
            const GLushort* r0 = reinterpret_cast<const GLushort*>(row0);
            const GLushort* r1 = reinterpret_cast<const GLushort*>(row1);
            const float scale = pr->_normalized ? (1.0f / 65535.0f) : 1.0f;
            const float top = (r0[s0] * ism + r0[s1] * smix);
            const float bot = (r1[s0] * ism + r1[s1] * smix);
            const float v = (top * itm + bot * tmix) * scale;
            out.set(v, v, v, 1.0f);
            return true;
        }
        if (dt == GL_FLOAT && (fmt == GL_RED || fmt == GL_LUMINANCE))
        {
            const float* r0 = reinterpret_cast<const float*>(row0);
            const float* r1 = reinterpret_cast<const float*>(row1);
            const float top = r0[s0] * ism + r0[s1] * smix;
            const float bot = r1[s0] * ism + r1[s1] * smix;
            const float v = top * itm + bot * tmix;
            out.set(v, v, v, 1.0f);
            return true;
        }
        if (dt == GL_UNSIGNED_BYTE && fmt == GL_RGBA)
        {
            const unsigned char* p00 = row0 + s0 * 4;
            const unsigned char* p10 = row0 + s1 * 4;
            const unsigned char* p01 = row1 + s0 * 4;
            const unsigned char* p11 = row1 + s1 * 4;
            const float scale = pr->_normalized ? (1.0f / 255.0f) : 1.0f;
            const float w00 = ism * itm * scale;
            const float w10 = smix * itm * scale;
            const float w01 = ism * tmix * scale;
            const float w11 = smix * tmix * scale;
            out.set(
                p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11,
                p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11,
                p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11,
                p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11);
            return true;
        }
        if (dt == GL_UNSIGNED_BYTE && fmt == GL_RGB)
        {
            const unsigned char* p00 = row0 + s0 * 3;
            const unsigned char* p10 = row0 + s1 * 3;
            const unsigned char* p01 = row1 + s0 * 3;
            const unsigned char* p11 = row1 + s1 * 3;
            const float scale = pr->_normalized ? (1.0f / 255.0f) : 1.0f;
            const float w00 = ism * itm * scale;
            const float w10 = smix * itm * scale;
            const float w01 = ism * tmix * scale;
            const float w11 = smix * tmix * scale;
            out.set(
                p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11,
                p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11,
                p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11,
                1.0f);
            return true;
        }
        if (dt == GL_UNSIGNED_BYTE && fmt == GL_RG)
        {
            const unsigned char* p00 = row0 + s0 * 2;
            const unsigned char* p10 = row0 + s1 * 2;
            const unsigned char* p01 = row1 + s0 * 2;
            const unsigned char* p11 = row1 + s1 * 2;
            const float scale = pr->_normalized ? (1.0f / 255.0f) : 1.0f;
            const float w00 = ism * itm * scale;
            const float w10 = smix * itm * scale;
            const float w01 = ism * tmix * scale;
            const float w11 = smix * tmix * scale;
            out.set(
                p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11,
                p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11,
                0.0f,
                1.0f);
            return true;
        }
        return false;
    }
}

osg::Vec4f
ImageUtils::PixelReader::operator()(float u, float v, int r, int m) const
{
    OE_SOFT_ASSERT(_image != nullptr);

    osg::Vec4f out;

    if (!_bilinear)
    {
        // NN sample with clamp-to-edge from mesa in s_texfilter.c
        unsigned s, t;
        nnUVtoST(u, v, s, t, _image->s(), _image->t());
        out = _read(this, s, t, r, m);
    }

    else if (_sampleAsTexture)
    {
        // port of Mesa sample_2d_linear() in s_texfilter.c

        float tex_size_x = (float)_image->s();
        float tex_size_y = (float)_image->t();

        float unnorm_tex_coord_x = (u * tex_size_x) - 0.5f;
        float unnorm_tex_coord_y = (v * tex_size_y) - 0.5f;

        float snap_tex_coord_x = (floorf(unnorm_tex_coord_x) + 0.5f) / tex_size_x;
        float snap_tex_coord_y = (floorf(unnorm_tex_coord_y) + 0.5f) / tex_size_y;

        // wut?
        // NVIDIA uses 9-bit fixed point format with 8-bit fractional value.
        // So we have to quantize our coordinates to match. If you don't
        // do this you will have a bad time and coords > 0.5 will return
        // different values than in GLSL's texture method.
        // https://docs.nvidia.com/cuda/cuda-c-programming-guide/index.html#linear-filtering
        snap_tex_coord_x = quantizeTo9bitsf(snap_tex_coord_x);
        snap_tex_coord_y = quantizeTo9bitsf(snap_tex_coord_y);

        float sf = floorf(snap_tex_coord_x * (tex_size_x - 1.0f));
        float tf = floorf(snap_tex_coord_y * (tex_size_y - 1.0f));

        int s, t;

        if (_sampleAsRepeatingTexture)
        {
            s = sf >= 0.0 ? (int)sf : (int)fmodf(sf, tex_size_x);
            t = tf >= 0.0 ? (int)tf : (int)fmodf(tf, tex_size_y);
        }
        else
        {
            s = (int)sf;
            t = (int)tf;
        }

        float fx = fractf(unnorm_tex_coord_x);
        float fy = fractf(unnorm_tex_coord_y);

        int splus1, tplus1;
        if (_sampleAsRepeatingTexture)
        {
            splus1 = (s + 1 < _image->s()) ? s + 1 : 0;
            tplus1 = (t + 1 < _image->t()) ? t + 1 : 0;
        }
        else
        {
            splus1 = (s + 1 < _image->s()) ? s + 1 : s;
            tplus1 = (t + 1 < _image->t()) ? t + 1 : t;
        }

        auto p1 = _read(this, s, t, r, m);
        auto p2 = _read(this, splus1, t, r, m);
        auto p3 = _read(this, s, tplus1, r, m);
        auto p4 = _read(this, splus1, tplus1, r, m);

        p1 = p1 * (1.0 - fx) + p2 * fx;
        p2 = p3 * (1.0 - fx) + p4 * fx;
        out = p1 * (1.0 - fy) + p2 * fy;
    }

    else // sample as image
    {
        float sizeS = (float)(_image->s() - 1);
        float sizeT = (float)(_image->t() - 1);

        if (_sampleAsRepeatingTexture)
        {
            u = fractf(u);
            v = fractf(v);
        }
        else
        {
            u = clampf(u, 0.0f, 1.0f);
            v = clampf(v, 0.0f, 1.0f);
        }

        // u, v => [0..1]
        float s = u * sizeS;
        float t = v * sizeT;

        float s0 = osg::maximum(floorf(s), 0.0f);
        float s1 = osg::minimum(s0 + 1.0f, sizeS);
        float smix = s0 < s1 ? (s - s0) : 0.0f;

        float t0 = osg::maximum(floorf(t), 0.0f);
        float t1 = osg::minimum(t0 + 1.0f, sizeT);
        float tmix = t0 < t1 ? (t - t0) : 0.0f;

        if (m == 0 && bilinearSampleFast(this, (int)s0, (int)s1, (int)t0, (int)t1, r, smix, tmix, out))
            return out;

        auto UL = _read(this, (int)s0, (int)t0, r, m); // upper left
        auto UR = _read(this, (int)s1, (int)t0, r, m); // upper right
        auto LL = _read(this, (int)s0, (int)t1, r, m); // lower left
        auto LR = _read(this, (int)s1, (int)t1, r, m); // lower right

        auto TOP = UL * (1.0f - smix) + UR * smix;
        auto BOT = LL * (1.0f - smix) + LR * smix;

        out = TOP * (1.0f - tmix) + BOT * tmix;
    }

    return out;
}

osg::Vec4f
ImageUtils::PixelReader::operator()(double u, double v, int r, int m) const
{
    OE_SOFT_ASSERT(_image != nullptr);

    osg::Vec4f out;

    if (!_bilinear)
    {
        // NN sample with clamp-to-edge from mesa in s_texfilter.c
        unsigned s, t;
        nnUVtoST(u, v, s, t, _image->s(), _image->t());
        out = _read(this, s, t, r, m);
    }

    else if (_sampleAsTexture)
    {
        // port of Mesa sample_2d_linear() in s_texfilter.c

        double tex_size_x = (double)_image->s();
        double tex_size_y = (double)_image->t();

        double unnorm_tex_coord_x = (u * tex_size_x) - 0.5;
        double unnorm_tex_coord_y = (v * tex_size_y) - 0.5;

        double snap_tex_coord_x = (floorf(unnorm_tex_coord_x) + 0.5) / tex_size_x;
        double snap_tex_coord_y = (floorf(unnorm_tex_coord_y) + 0.5) / tex_size_y;

        // wut?
        // NVIDIA uses 9-bit fixed point format with 8-bit fractional value.
        // So we have to quantize our coordinates to match. If you don't
        // do this you will have a bad time and coords > 0.5 will return
        // different values than in GLSL's texture method.
        // https://docs.nvidia.com/cuda/cuda-c-programming-guide/index.html#linear-filtering
        snap_tex_coord_x = quantizeTo9bitsf(snap_tex_coord_x);
        snap_tex_coord_y = quantizeTo9bitsf(snap_tex_coord_y);

        double sf = floor(snap_tex_coord_x * (tex_size_x - 1.0));
        double tf = floor(snap_tex_coord_y * (tex_size_y - 1.0));

        int s, t;

        if (_sampleAsRepeatingTexture)
        {
            s = sf >= 0.0 ? (int)sf : (int)fmod(sf, tex_size_x);
            t = tf >= 0.0 ? (int)tf : (int)fmod(tf, tex_size_y);
        }
        else
        {
            s = (int)sf;
            t = (int)tf;
        }

        double fx = fract(unnorm_tex_coord_x);
        double fy = fract(unnorm_tex_coord_y);

        int splus1, tplus1;
        if (_sampleAsRepeatingTexture)
        {
            splus1 = (s + 1 < _image->s()) ? s + 1 : 0;
            tplus1 = (t + 1 < _image->t()) ? t + 1 : 0;
        }
        else
        {
            splus1 = (s + 1 < _image->s()) ? s + 1 : s;
            tplus1 = (t + 1 < _image->t()) ? t + 1 : t;
        }

        auto p1 = _read(this, s, t, r, m);
        auto p2 = _read(this, splus1, t, r, m);
        auto p3 = _read(this, s, tplus1, r, m);
        auto p4 = _read(this, splus1, tplus1, r, m);

        p1 = p1 * (1.0 - fx) + p2 * fx;
        p2 = p3 * (1.0 - fx) + p4 * fx;
        out = p1 * (1.0 - fy) + p2 * fy;
    }

    else // sample as image
    {
        double sizeS = (double)(_image->s() - 1);
        double sizeT = (double)(_image->t() - 1);

        if (_sampleAsRepeatingTexture)
        {
            u = fract(u);
            v = fract(v);
        }
        else
        {
            u = clamp(u, 0.0, 1.0);
            v = clamp(v, 0.0, 1.0);
        }

        // u, v => [0..1]
        double s = u * sizeS;
        double t = v * sizeT;

        double s0 = osg::maximum(floor(s), 0.0);
        double s1 = osg::minimum(s0 + 1.0, sizeS);
        double smix = s0 < s1 ? (s - s0) : 0.0;

        double t0 = osg::maximum(floor(t), 0.0);
        double t1 = osg::minimum(t0 + 1.0, sizeT);
        double tmix = t0 < t1 ? (t - t0) : 0.0;

        if (m == 0 && bilinearSampleFast(this, (int)s0, (int)s1, (int)t0, (int)t1, r, (float)smix, (float)tmix, out))
            return out;

        auto UL = _read(this, (int)s0, (int)t0, r, m); // upper left
        auto UR = _read(this, (int)s1, (int)t0, r, m); // upper right
        auto LL = _read(this, (int)s0, (int)t1, r, m); // lower left
        auto LR = _read(this, (int)s1, (int)t1, r, m); // lower right

        auto TOP = UL * (1.0f - smix) + UR * smix;
        auto BOT = LL * (1.0f - smix) + LR * smix;

        out = TOP * (1.0f - tmix) + BOT * tmix;
    }

    return out;
}

bool
ImageUtils::PixelReader::supports( GLenum pixelFormat, GLenum dataType )
{
    return getReader(pixelFormat, dataType) != 0L;
}

//------------------------------------------------------------------------

namespace
{
    template<int GLFormat>
    inline ImageUtils::PixelWriter::WriterFunc chooseWriter(GLenum dataType)
    {
        switch (dataType)
        {
        case GL_BYTE:
            return &ColorWriter<GLFormat, GLbyte>::write;
        case GL_UNSIGNED_BYTE:
            return &ColorWriter<GLFormat, GLubyte>::write;
        case GL_SHORT:
            return &ColorWriter<GLFormat, GLshort>::write;
        case GL_UNSIGNED_SHORT:
            return &ColorWriter<GLFormat, GLushort>::write;
        case GL_INT:
            return &ColorWriter<GLFormat, GLint>::write;
        case GL_UNSIGNED_INT:
            return &ColorWriter<GLFormat, GLuint>::write;
        case GL_FLOAT:
            return &ColorWriter<GLFormat, GLfloat>::write;
        case GL_UNSIGNED_SHORT_5_5_5_1:
            return &ColorWriter<GL_UNSIGNED_SHORT_5_5_5_1, GLushort>::write;
        case GL_UNSIGNED_BYTE_3_3_2:
            return &ColorWriter<GL_UNSIGNED_BYTE_3_3_2, GLubyte>::write;
        default:
            return 0L;
        }
    }

    inline ImageUtils::PixelWriter::WriterFunc getWriter(GLenum pixelFormat, GLenum dataType)
    {
        switch( pixelFormat )
        {
        case GL_DEPTH_COMPONENT:
            return chooseWriter<GL_DEPTH_COMPONENT>(dataType);
            break;
        case GL_LUMINANCE:
            return chooseWriter<GL_LUMINANCE>(dataType);
            break;
        case GL_RED:
            return chooseWriter<GL_RED>(dataType);
            break;
        case GL_ALPHA:
            return chooseWriter<GL_ALPHA>(dataType);
            break;
        case GL_LUMINANCE_ALPHA:
            return chooseWriter<GL_LUMINANCE_ALPHA>(dataType);
            break;
        case GL_RG:
            return chooseWriter<GL_RG>(dataType);
            break;
        case GL_RGB:
            return chooseWriter<GL_RGB>(dataType);
            break;
        case GL_RGBA:
            return chooseWriter<GL_RGBA>(dataType);
            break;
        case GL_BGR:
            return chooseWriter<GL_BGR>(dataType);
            break;
        case GL_BGRA:
            return chooseWriter<GL_BGRA>(dataType);
            break;
        default:
            return 0L;
            break;
        }
    }
}

ImageUtils::PixelWriter::PixelWriter(osg::Image* image) :
_image(image)
{
    if (image)
    {
        _normalized = image->getDataType() == GL_UNSIGNED_BYTE;
        _colBytes = _image->getPixelSizeInBits() / 8;
        _rowBytes = _image->getRowStepInBytes();
        _imageBytes = _image->getImageSizeInBytes();
        GLenum dataType = _image->getDataType();
        _writer = getWriter( _image->getPixelFormat(), dataType );
        if ( !_writer )
        {
            OE_WARN << "[PixelWriter] No writer found for pixel format " << std::hex << _image->getPixelFormat() << std::endl;
            _writer = &ColorWriter<0, GLbyte>::write;
        }
    }
}

bool
ImageUtils::PixelWriter::supports( GLenum pixelFormat, GLenum dataType )
{
    return getWriter(pixelFormat, dataType) != 0L;
}

namespace
{
    //! Fill a single row of pixels by repeating the encoded pixel already stored at row[0..colBytes-1].
    static inline void fillRowFromFirstPixel(unsigned char* row, int numPixels, unsigned colBytes)
    {
        if (numPixels <= 1 || colBytes == 0)
            return;
        const std::size_t rowPayload = static_cast<std::size_t>(numPixels) * colBytes;
        if (colBytes == 1)
        {
            std::memset(row + 1, row[0], rowPayload - 1);
            return;
        }
        if (colBytes == 4)
        {
            int val;
            std::memcpy(&val, row, 4);
            for (int i = 1; i < numPixels; ++i)
                std::memcpy(row + i * 4, &val, 4);
            return;
        }
        // Generic memcpy doubling: O(log N) memcpy calls.
        std::size_t filled = colBytes;
        while (filled < rowPayload)
        {
            const std::size_t chunk = std::min(filled, rowPayload - filled);
            std::memcpy(row + filled, row, chunk);
            filled += chunk;
        }
    }
}

void
ImageUtils::PixelWriter::assign(const osg::Vec4& c)
{
    if (_image && _image->valid() && _image->s() > 0 && _image->t() > 0 && _image->r() > 0)
    {
        // Encode the color once into pixel (0, 0, 0), fill row 0, then copy row 0 to all remaining rows/layers.
        (*this)(c, 0, 0, 0);
        unsigned char* firstRow = _image->data();
        const int s = _image->s();
        const int tCount = _image->t();
        const int rCount = _image->r();
        const std::size_t rowPayload = static_cast<std::size_t>(s) * _colBytes;

        fillRowFromFirstPixel(firstRow, s, _colBytes);

        for (int r = 0; r < rCount; ++r)
        {
            unsigned char* layerPtr = _image->data() + r * _imageBytes;
            for (int t = (r == 0 ? 1 : 0); t < tCount; ++t)
                std::memcpy(layerPtr + t * _rowBytes, firstRow, rowPayload);
        }
    }
}

void
ImageUtils::PixelWriter::assign(const osg::Vec4& c, int layer)
{
    if (_image && _image->valid() && _image->s() > 0 && _image->t() > 0)
    {
        (*this)(c, 0, 0, layer);
        unsigned char* layerPtr = _image->data() + layer * _imageBytes;
        const int s = _image->s();
        const int tCount = _image->t();
        const std::size_t rowPayload = static_cast<std::size_t>(s) * _colBytes;

        fillRowFromFirstPixel(layerPtr, s, _colBytes);

        for (int t = 1; t < tCount; ++t)
            std::memcpy(layerPtr + t * _rowBytes, layerPtr, rowPayload);
    }
}

unsigned char*
ImageUtils::PixelWriter::data(int s, int t, int r, int m) const
{
    return m == 0 ?
        _image->data() + s*_colBytes + t*_rowBytes + r*_imageBytes :
        _image->getMipmapData(m) + (s)*_colBytes + (t)*(_rowBytes>>m) + r*(_imageBytes>>m);
//        _image->getMipmapData(m-1) + (s>>m)*_colBytes + (t>>m)*(_rowBytes>>m) + r*(_imageBytes>>m);
}

TextureAndImageVisitor::TextureAndImageVisitor() :
osg::NodeVisitor()
{
    setNodeMaskOverride( ~0L );
    setTraversalMode(TRAVERSE_ALL_CHILDREN);
}

void
TextureAndImageVisitor::apply(osg::Texture& texture)
{
    for (unsigned k = 0; k < texture.getNumImages(); ++k)
    {
        osg::Image* image = texture.getImage(k);
        if (image)
        {
            apply(*image);
        }
    }
}

void
TextureAndImageVisitor::apply(osg::Node& node)
{
    if (node.getStateSet())
        apply(*node.getStateSet());

    traverse(node);
}

void
TextureAndImageVisitor::apply(osg::StateSet& stateSet)
{
    osg::StateSet::TextureAttributeList& a = stateSet.getTextureAttributeList();
    for (osg::StateSet::TextureAttributeList::iterator i = a.begin(); i != a.end(); ++i)
    {
        osg::StateSet::AttributeList& b = *i;
        for (osg::StateSet::AttributeList::iterator j = b.begin(); j != b.end(); ++j)
        {
            osg::StateAttribute* sa = j->second.first.get();
            if (sa)
            {
                osg::Texture* tex = dynamic_cast<osg::Texture*>(sa);
                if (tex)
                {
                    apply(*tex);
                }
            }
        }
    }
}

optional<int>
ImageUtils::getMaxTextureSize(const osg::Image* image, const osgDB::Options* options)
{
    optional<int> out;

    int maxdim = Registry::instance()->getMaxTextureSize();
    if (maxdim < INT_MAX)
    {
        maxdim = std::max(maxdim, 1);
    }

    else if (options)
    {
        if (options->getUserValue("osgearth.max_texture_size", maxdim))
        {
            maxdim = std::max(maxdim, 1);
        }

        else if (!options->getOptionString().empty())
        {
            auto tokens = StringTokenizer()
                .whitespaceDelims()
                .standardQuotes()
                .tokenize(options->getOptionString());

            for (auto& token : tokens)
            {
                auto kvp = StringTokenizer().delim("=").standardQuotes().tokenize(token);

                if (kvp.size() == 2 && kvp[0] == "osgearth.max_texture_size")
                {
                    maxdim = std::max(as<int>(kvp[1], maxdim), 1);
                    break;
                }
            }
        }
    }

    if (maxdim < INT_MAX)
    {
        if (image == nullptr ||
            image->s() > maxdim ||
            image->t() > maxdim)
        {
            out = maxdim;
        }
    }

    return out;
}

void
ImageUtils::fixTextureForGlCoreProfile(osg::Texture* texture)
{
  if (!texture)
    return;

  // No change required for GLES2.x and below changes (GL_RED, GL_RG, and swizzle) are unsupported.
  // While GLES3.x still supports GL_LUMINANCE, below changes will not break images.
#if !defined(OSG_GLES2_AVAILABLE)
  for (unsigned int k = 0; k < texture->getNumImages(); ++k)
  {
    // Get a pointer to the image, continuing if none
    osg::Image* image = texture->getImage(k);
    if (!image)
      continue;

    // Detect the image's pixel format, changing it out for a GL3-compatible one, fixing swizzle
    if (image->getPixelFormat() == GL_LUMINANCE || image->getPixelFormat() == GL_RED)
    {
      image->setPixelFormat(GL_RED);
      texture->setSwizzle(osg::Vec4i(GL_RED, GL_RED, GL_RED, GL_ONE));
    }
    else if (image->getPixelFormat() == GL_LUMINANCE_ALPHA || image->getPixelFormat() == GL_RG)
    {
      image->setPixelFormat(GL_RG);
      texture->setSwizzle(osg::Vec4i(GL_RED, GL_RED, GL_RED, GL_GREEN));
    }
  }
#endif
}
