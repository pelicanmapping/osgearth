/* osgEarth
 * Copyright 2026 Pelican Mapping
 * MIT License
 */
#pragma once

#include <cgltf.h>
#include <osg/Geometry>
#include <osg/Program>

namespace gltf
{
    inline constexpr char splatExtension[] = "KHR_gaussian_splatting";
    inline constexpr char spzExtension[] = "KHR_gaussian_splatting_compression_spz_2";

    //! Builds an independent drawable from a validated, buffer-resident glTF primitive or sets error on failure.
    osg::ref_ptr<osg::Geometry> readGaussianSplats(const cgltf_data& data, const cgltf_primitive& primitive,
        const char* extensionJSON, std::string& error);

    //! Returns the shared immutable program. Thread-safe for concurrent tile reads.
    osg::Program* gaussianSplatProgram();
}
