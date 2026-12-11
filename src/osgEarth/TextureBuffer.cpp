/* osgEarth
* Copyright 2025 Pelican Mapping
* MIT License
*/

#include <osgEarth/TextureBuffer>
#include <osgDB/ObjectWrapper>

using namespace osgEarth;

TextureBuffer::TextureBuffer() :
    osg::TextureBuffer()
{
}

TextureBuffer::TextureBuffer(const osgEarth::TextureBuffer& rhs, const osg::CopyOp& copyop) :
    osg::TextureBuffer(rhs, copyop)
{
}

// The first argument only names the generated C symbols (wrapper_serializer_<NAME>); it must differ from OSG's
// own wrapper for osg::TextureBuffer, or static builds that link OSG's serializers get duplicate symbols. The
// class is still registered as "osgEarth::TextureBuffer".
REGISTER_OBJECT_WRAPPER(osgEarth_TextureBuffer,
    new osgEarth::TextureBuffer,
    osgEarth::TextureBuffer,
    // Don't include osg::TextureBuffer in the associates list b/c it's serializer doesn't properly work
    "osg::Object osg::StateAttribute osg::Texture osgEarth::TextureBuffer")
{
    ADD_IMAGE_SERIALIZER(Image, osg::Image, NULL);  // _image
    ADD_INT_SERIALIZER(TextureWidth, 0);  // _textureWidth
}

