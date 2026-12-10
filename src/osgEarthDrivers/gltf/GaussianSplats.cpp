/* osgEarth
 * Copyright 2026 Pelican Mapping
 * MIT License
 */
#include "GaussianSplats.h"
#include <osgEarth/JsonUtils>
#include <osgEarth/Threading>
#include <osg/BlendFunc>
#include <osg/Depth>
#include <osg/GLExtensions>
#include <osg/State>
#include <osg/observer_ptr>
#include <osgViewer/View>
#include <osgViewer/ViewerBase>
#ifdef OSGEARTH_GLTF_HAVE_SPZ
#include <load-spz.h>
#endif
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace
{
    namespace Json = osgEarth::Util::Json;
    constexpr float dcBasis = 0.2820947918f;

    //! On-demand and one-shot views need the exact order in the frame they request.
    bool rendersContinuously(osg::State& state)
    {
        auto* gc = state.getGraphicsContext();
        if (!gc || gc->getCameras().empty()) return false;
        for (auto* camera : gc->getCameras())
        {
            auto* view = dynamic_cast<osgViewer::View*>(camera->getView());
            if (!view || !view->getViewerBase() ||
                view->getViewerBase()->getRunFrameScheme() != osgViewer::ViewerBase::CONTINUOUS) return false;
        }
        return true;
    }

    // The draw thread owns the active EBO. A worker can fill the inactive indices without touching GL state.
    class SortedPoints : public osg::DrawElementsUInt
    {
        struct Order
        {
            osg::observer_ptr<osg::State> state;
            osg::Matrixd displayed, previousDraw;
            std::mutex requestMutex;
            osg::Matrixd latest; // guarded by requestMutex, sampled when the worker actually starts
            osg::ref_ptr<osg::DrawElements> elements, spare;
            std::optional<jobs::future<osg::Matrixd>> pending;
            unsigned frame = 0;
            bool sharedPlacements = false;
        };
        osg::ref_ptr<const osg::Vec3Array> _centers;
        mutable std::mutex _mutex;
        mutable std::unordered_map<const osg::State*, std::shared_ptr<Order>> _orders;

    public:
        //! Creates a point set whose source indices remain available to OSG visitors and cloning.
        explicit SortedPoints(const osg::Vec3Array* centers = nullptr) :
            osg::DrawElementsUInt(GL_POINTS), _centers(centers) { }

        //! Copies source indices and shares immutable centers. GL caches are private to the copy.
        SortedPoints(const SortedPoints& rhs, const osg::CopyOp& op) :
            osg::DrawElementsUInt(rhs, op), _centers(rhs._centers) { }
        META_Object(osgEarth, SortedPoints)

        //! Drops cached index buffers with the graphics context that owns them.
        void releaseGLObjects(osg::State* state) const override
        {
            std::lock_guard<std::mutex> lock(_mutex);
            if (!state) _orders.clear();
            else _orders.erase(state);
            osg::DrawElementsUInt::releaseGLObjects(state);
        }

        //! Sorts far-to-near on camera changes, then draws with the calling context's active vertex arrays.
        void draw(osg::State& state, bool useVBO) const override
        {
            const auto* program = state.getLastAppliedProgramObject();
            const auto* viewport = state.getCurrentViewport();
            if (!program || !_centers || !viewport || viewport->width() <= 0 || viewport->height() <= 0) return;
            std::shared_ptr<Order> order;
            {
                std::lock_guard<std::mutex> lock(_mutex);
                // Two draw threads may share a GL object namespace (context ID) but have independent OSG states.
                auto& slot = _orders[&state];
                if (!slot || !slot->state.valid())
                {
                    slot = std::make_shared<Order>();
                    slot->state = &state;
                }
                order = slot;
            }
            const osg::Matrixd& mv = state.getModelViewMatrix();
            updateOrder(order, mv, state);

            auto* gl = state.get<osg::GLExtensions>();
            static const auto pixelSizeID = osg::Uniform::getNameID("oe_splat_pixelSize");
            static const auto eyeID = osg::Uniform::getNameID("oe_splat_eye");
            const osg::Vec3d eye = osg::Matrixd::inverse(mv).getTrans();
            gl->glUniform3f(program->getUniformLocation(eyeID), float(eye.x()), float(eye.y()), float(eye.z()));
            gl->glUniform2f(program->getUniformLocation(pixelSizeID), 2.0f/viewport->width(), 2.0f/viewport->height());
            order->elements->draw(state, useVBO);
        }

    private:
        //! Allocates a context-private streaming EBO, reserving the fixed primitive-restart index for each width.
        osg::ref_ptr<osg::DrawElements> makeElements() const
        {
            osg::ref_ptr<osg::DrawElements> elements;
            if (_centers->size() <= std::numeric_limits<GLushort>::max())
                elements = new osg::DrawElementsUShort(GL_POINTS);
            else
                elements = new osg::DrawElementsUInt(GL_POINTS);
            elements->setElementBufferObject(new osg::ElementBufferObject());
            elements->getElementBufferObject()->setUsage(GL_STREAM_DRAW);
            return elements;
        }

        //! Publishes completed sorts without waiting. A tile has at most one job in flight in each drawing context.
        void updateOrder(const std::shared_ptr<Order>& owner, const osg::Matrixd& mv, osg::State& state) const
        {
            auto& order = *owner;
            const auto* stamp = state.getFrameStamp();
            if (stamp)
            {
                const unsigned frame = stamp->getFrameNumber();
                if (order.elements && frame == order.frame && mv != order.previousDraw) order.sharedPlacements = true;
                order.frame = frame;
                order.previousDraw = mv;
            }

            // Dispatch costs more than sorting small sets. A first draw or a second placement cannot reuse a prior order.
            const bool first = !order.elements;
            if (!first && mv == order.displayed && !order.pending) return;
            if (first || size() < 1024 || order.sharedPlacements || !stamp || !rendersContinuously(state))
            {
                if (order.pending)
                {
                    order.pending.reset();
                    order.spare = nullptr; // a canceled worker may still own and be filling it
                }
                if (first) order.elements = makeElements();
                if (first || mv != order.displayed)
                {
                    sort(mv, *order.elements);
                    order.elements->dirty();
                    order.displayed = mv;
                }
                return;
            }

            if (order.pending && order.pending->available())
            {
                if (mv != order.displayed)
                {
                    order.elements.swap(order.spare);
                    order.elements->dirty();
                    order.displayed = order.pending->value();
                }
                order.pending.reset();
            }

            if (mv == order.displayed && !order.pending) return;
            {
                std::lock_guard<std::mutex> lock(order.requestMutex);
                order.latest = mv;
            }
            if (order.pending) return;

            if (!order.spare) order.spare = makeElements();
            const osg::observer_ptr<const SortedPoints> weakSource(this);
            const std::weak_ptr<Order> weakOwner(owner);
            jobs::context job;
            static auto* pool = jobs::get_pool("oe.gaussiansort",
                std::clamp(std::thread::hardware_concurrency() / 2u, 1u, 4u));
            job.pool = pool;
            order.pending = jobs::dispatch([weakSource, weakOwner, target = order.spare](jobs::cancelable&)
            {
                osg::Matrixd view;
                auto owner = weakOwner.lock();
                osg::ref_ptr<const SortedPoints> source;
                if (owner && weakSource.lock(source))
                {
                    {
                        std::lock_guard<std::mutex> lock(owner->requestMutex);
                        view = owner->latest;
                    }
                    source->sort(view, *target);
                }
                return view;
            }, job);
        }

        //! Stable radix sort on positive squared eye distances. Each sorting thread reuses its scratch space across tiles.
        void sort(const osg::Matrixd& mv, osg::DrawElements& output) const
        {
            struct Entry { unsigned key, index; };
            static thread_local std::vector<Entry> entries, scratch;
            entries.resize(size());
            scratch.resize(size());
            // Affine model-view transforms preserve w=1 and need no per-point homogeneous divide.
            const bool affine = mv(0,3) == 0.0 && mv(1,3) == 0.0 && mv(2,3) == 0.0 && mv(3,3) == 1.0;
            // All three radix histograms count the same keys regardless of their order in each pass.
            std::array<std::array<unsigned, 2048>, 3> histograms{};
            for (std::size_t i = 0; i < size(); ++i)
            {
                const unsigned index = (*this)[i];
                const osg::Vec3d position((*_centers)[index]);
                osg::Vec3d eyePosition;
                if (affine)
                {
                    for (unsigned c = 0; c < 3; ++c)
                        eyePosition[c] = position.x()*mv(0,c) + position.y()*mv(1,c) + position.z()*mv(2,c) + mv(3,c);
                }
                else eyePosition = position * mv;
                const float distance2 = float(eyePosition.length2());
                unsigned bits;
                static_assert(sizeof(bits) == sizeof(distance2), "Expected 32-bit floats and indices");
                std::memcpy(&bits, &distance2, sizeof(bits));
                const unsigned key = ~bits;
                entries[i] = { key, index };
                ++histograms[0][key & 2047u];
                ++histograms[1][(key >> 11) & 2047u];
                ++histograms[2][key >> 22];
            }
            for (unsigned shift = 0; shift < 32; shift += 11)
            {
                auto& offsets = histograms[shift/11];
                // A stable radix pass over one occupied bucket leaves the order unchanged.
                if (!entries.empty() && offsets[(entries.front().key >> shift) & 2047u] == entries.size()) continue;
                std::exclusive_scan(offsets.begin(), offsets.end(), offsets.begin(), 0u);
                for (const auto& e : entries) scratch[offsets[(e.key >> shift) & 2047u]++] = e;
                entries.swap(scratch);
            }
            // Both index widths preserve the same stable permutation, including repeated source indices.
            auto copyIndices = [&](auto& elements)
            {
                using Index = typename std::decay_t<decltype(elements)>::value_type;
                elements.resize(size());
                for (std::size_t i = 0; i < size(); ++i) elements[i] = static_cast<Index>(entries[i].index);
            };
            if (output.getDataType() == GL_UNSIGNED_SHORT) copyIndices(static_cast<osg::DrawElementsUShort&>(output));
            else copyIndices(static_cast<osg::DrawElementsUInt&>(output));
        }
    };

    //! Looks up an exact semantic, including the colon-qualified Khronos attributes.
    const cgltf_accessor* attribute(const cgltf_primitive& p, const std::string& name)
    {
        for (cgltf_size i = 0; i < p.attributes_count; ++i)
            if (p.attributes[i].name && name == p.attributes[i].name) return p.attributes[i].data;
        return nullptr;
    }

    //! Unpacks validated strided, quantized or sparse accessors into their effective float values.
    bool unpack(const cgltf_accessor* a, size_t count, cgltf_type type, std::vector<float>& values)
    {
        const size_t components = cgltf_num_components(type);
        if (!a || a->count != count || a->type != type || count > values.max_size() / components) return false;
        values.resize(count * components);
        if (cgltf_accessor_unpack_floats(a, values.data(), values.size()) != values.size()) return false;
        if (a->normalized && (a->component_type == cgltf_component_type_r_8 || a->component_type == cgltf_component_type_r_16))
            for (float& v : values) v = std::max(v, -1.0f);
        return std::all_of(values.begin(), values.end(), [](float v) { return std::isfinite(v); });
    }

    // Both decoders feed the same geometry layout. Optional SH bands occupy only as many attribute slots as needed.
    struct Cloud
    {
        osg::ref_ptr<osg::Vec3Array> centers, covA, covB;
        osg::ref_ptr<osg::Vec4Array> colors;
        std::vector<osg::ref_ptr<osg::Vec4sArray>> sh;
        osg::BoundingBox bounds;
        float shRange = 1.0f;
        int degree = 0;
        bool antialiased = false;

        //! Allocates per-splat geometry and color after validating the required inputs.
        void allocatePoints(unsigned count)
        {
            centers = new osg::Vec3Array(count);
            covA = new osg::Vec3Array(count);
            covB = new osg::Vec3Array(count);
            colors = new osg::Vec4Array(count);
        }

        //! Reserves vertex attribute slots only for the SH bands present in this primitive.
        void allocateHarmonics(unsigned count, unsigned bands)
        {
            degree = bands;
            const unsigned components = 3 * ((bands+1)*(bands+1)-1);
            sh.resize((components+3)/4);
            for (auto& slot : sh) slot = new osg::Vec4sArray(count);
        }

        //! Precomputes R diag(scale^2) R^T and expands bounds to cover three sigma at the maximum runtime scale.
        bool setPoint(unsigned i, osg::Vec3 p, osg::Quat q, osg::Vec3 s, osg::Vec4 color)
        {
            const double length = q.length();
            if (!(length > 0.0) || !std::isfinite(length) || std::min({s.x(), s.y(), s.z()}) < 0.0f) return false;
            q /= length;
            const osg::Vec3d x = q * osg::Vec3d(s.x(), 0, 0);
            const osg::Vec3d y = q * osg::Vec3d(0, s.y(), 0);
            const osg::Vec3d z = q * osg::Vec3d(0, 0, s.z());
            const auto cov = [&](int a, int b) { return float(x[a]*x[b] + y[a]*y[b] + z[a]*z[b]); };
            (*covA)[i].set(cov(0,0), cov(0,1), cov(0,2));
            (*covB)[i].set(cov(1,1), cov(1,2), cov(2,2));
            const osg::Vec3 extent = osg::Vec3(std::sqrt(cov(0,0)), std::sqrt(cov(1,1)), std::sqrt(cov(2,2))) * 6.0f;
            for (int k = 0; k < 3; ++k)
                if (!std::isfinite(p[k]-extent[k]) || !std::isfinite(p[k]+extent[k])) return false;
            bounds.expandBy(p-extent);
            bounds.expandBy(p+extent);
            (*centers)[i] = p;
            (*colors)[i] = color;
            return true;
        }

        //! Packs one SH component into a signed short using this primitive's coefficient range.
        void setSH(unsigned point, unsigned component, float value)
        {
            (*sh[component/4])[point][component%4] = short(std::round(std::clamp(value/shRange, -1.0f, 1.0f)*32767.0f));
        }
    };

    //! Unpacks the required point data, including the COLOR_0 fallback in early assets.
    bool readPoints(const cgltf_primitive& p, const std::string& prefix, unsigned count, Cloud& cloud)
    {
        std::vector<float> position, rotation, scale, opacity, dc, rgba;
        if (!unpack(attribute(p, "POSITION"), count, cgltf_type_vec3, position) ||
            !unpack(attribute(p, prefix+"ROTATION"), count, cgltf_type_vec4, rotation) ||
            !unpack(attribute(p, prefix+"SCALE"), count, cgltf_type_vec3, scale)) return false;
        const auto* sh0 = attribute(p, prefix+"SH_DEGREE_0_COEF_0");
        const auto* alpha = attribute(p, prefix+"OPACITY");
        if ((sh0 && !unpack(sh0, count, cgltf_type_vec3, dc)) ||
            (alpha && !unpack(alpha, count, cgltf_type_scalar, opacity))) return false;
        if ((!sh0 || !alpha) && !unpack(attribute(p, "COLOR_0"), count, cgltf_type_vec4, rgba)) return false;

        cloud.allocatePoints(count);
        for (unsigned i = 0; i < count; ++i)
        {
            const size_t j = 3ull*i, k = 4ull*i;
            osg::Vec4 color;
            for (unsigned c = 0; c < 3; ++c) color[c] = sh0 ? 0.5f + dcBasis*dc[j+c] : rgba[k+c];
            color.a() = alpha ? opacity[i] : rgba[k+3];
            if (!cloud.setPoint(i, {position[j], position[j+1], position[j+2]},
                {rotation[k], rotation[k+1], rotation[k+2], rotation[k+3]}, {scale[j], scale[j+1], scale[j+2]}, color))
                return false;
        }
        return true;
    }

    //! Releases point accessor scratch before decoding and packing the optional complete SH bands.
    bool readAccessors(const cgltf_primitive& p, unsigned count, Cloud& cloud)
    {
        const std::string prefix = std::string(gltf::splatExtension) + ":";
        if (!readPoints(p, prefix, count, cloud)) return false;

        std::vector<std::vector<float>> coefficients;
        unsigned degree = 0;
        for (unsigned l = 1; l <= 3; ++l)
        {
            unsigned present = 0;
            for (unsigned j = 0; j < 2*l+1; ++j)
            {
                auto* a = attribute(p, prefix+"SH_DEGREE_"+std::to_string(l)+"_COEF_"+std::to_string(j));
                if (!a) continue;
                ++present;
                coefficients.emplace_back();
                auto& values = coefficients.back();
                if (!unpack(a, count, cgltf_type_vec3, values)) return false;
                for (float v : values) cloud.shRange = std::max(cloud.shRange, std::abs(v));
            }
            if (present == 0) continue;
            if (present != 2*l+1 || degree != l-1) return false;
            degree = l;
        }
        cloud.allocateHarmonics(count, degree);
        for (size_t k = 0; k < coefficients.size(); ++k)
            for (unsigned i = 0; i < count; ++i)
                for (unsigned c = 0; c < 3; ++c) cloud.setSH(i, unsigned(k*3+c), coefficients[k][3ull*i+c]);
        return true;
    }

#ifdef OSGEARTH_GLTF_HAVE_SPZ
    //! Decodes the packed buffer directly into drawable attributes, including the axes of early Cesium exports.
    bool readSPZ(const cgltf_buffer_view& view, unsigned count, bool legacyAxes, Cloud& cloud)
    {
        if (view.size > std::numeric_limits<int32_t>::max() || !cgltf_buffer_view_data(&view)) return false;
        auto packed = spz::loadSpzPacked(cgltf_buffer_view_data(&view), static_cast<int32_t>(view.size));
        if (packed.numPoints != static_cast<int32_t>(count) || packed.shDegree < 0 || packed.shDegree > 3 ||
            packed.fractionalBits < 0 || packed.fractionalBits > 30) return false;
        cloud.allocatePoints(count);
        cloud.allocateHarmonics(count, packed.shDegree);
        cloud.antialiased = packed.antialiased;
        // Pre-ratification Cesium content omits the kernel and color space. Its node transform already
        // accounts for the stored axes (CesiumJS requests UNSPECIFIED). The current SPZ draft specifies LUF.
        const auto target = legacyAxes ? spz::CoordinateSystem::UNSPECIFIED : spz::CoordinateSystem::LUF;
        const auto axes = spz::coordinateConverter(spz::CoordinateSystem::RUB, target);
        const unsigned coefficients = (packed.shDegree+1)*(packed.shDegree+1)-1;
        for (unsigned i = 0; i < count; ++i)
        {
            const auto g = packed.unpack(i, axes);
            if (!cloud.setPoint(i, {g.position[0], g.position[1], g.position[2]},
                {g.rotation[0], g.rotation[1], g.rotation[2], g.rotation[3]},
                {std::exp(g.scale[0]), std::exp(g.scale[1]), std::exp(g.scale[2])},
                {0.5f+dcBasis*g.color[0], 0.5f+dcBasis*g.color[1], 0.5f+dcBasis*g.color[2], packed.alphas[i]/255.0f}))
                return false;
            for (unsigned k = 0; k < coefficients; ++k)
            {
                cloud.setSH(i, 3*k, g.shR[k]);
                cloud.setSH(i, 3*k+1, g.shG[k]);
                cloud.setSH(i, 3*k+2, g.shB[k]);
            }
        }
        return true;
    }
#endif
}

osg::ref_ptr<osg::Geometry> gltf::readGaussianSplats(const cgltf_data& data, const cgltf_primitive& primitive,
    const char* extensionJSON, std::string& error)
{
    Json::Value ext;
    const auto* position = attribute(primitive, "POSITION");
    if (primitive.type != cgltf_primitive_type_points || !position || position->count == 0 ||
        position->count > std::numeric_limits<GLsizei>::max() || !extensionJSON ||
        !Json::Reader().parse(extensionJSON, ext) || !ext.isObject())
    {
        error = "Invalid Gaussian splat point primitive";
        return {};
    }
    const unsigned count = static_cast<unsigned>(position->count);
    for (const auto* field : {"kernel", "projection", "sortingMethod", "colorSpace"})
    {
        if (ext.isMember(field) && !ext[field].isString())
        {
            error = std::string("Invalid Gaussian splat ") + field;
            return {};
        }
    }
    const auto space = ext.get("colorSpace", "srgb_rec709_display").asString();
    if (ext.get("kernel", "ellipse").asString() != "ellipse" ||
        ext.get("projection", "perspective").asString() != "perspective" ||
        ext.get("sortingMethod", "cameraDistance").asString() != "cameraDistance" ||
        (space != "srgb_rec709_display" && space != "lin_rec709_display"))
    {
        error = "Unsupported Gaussian splat kernel, projection, sorting method or color space";
        return {};
    }
    Cloud cloud;
    const Json::Value& extensions = ext["extensions"];
    if (!extensions.isNull() && !extensions.isObject())
    {
        error = "Invalid Gaussian splat extensions object";
        return {};
    }
    if (extensions.isMember(spzExtension))
    {
#ifdef OSGEARTH_GLTF_HAVE_SPZ
        if (!extensions[spzExtension].isObject())
        {
            error = "Invalid SPZ compression extension";
            return {};
        }
        for (cgltf_size i = 0; i < primitive.attributes_count; ++i)
        {
            if (primitive.attributes[i].data->count != count)
            {
                error = "SPZ placeholder accessors have different point counts";
                return {};
            }
        }
        const auto& view = extensions[spzExtension]["bufferView"];
        const bool legacyAxes = !ext.isMember("kernel") && !ext.isMember("colorSpace");
        if (!(view.isUInt() || (view.isInt() && view.asInt() >= 0)) || view.asUInt() >= data.buffer_views_count ||
            !readSPZ(data.buffer_views[view.asUInt()], count, legacyAxes, cloud))
        {
            error = "Invalid SPZ bufferView, payload or point count";
            return {};
        }
#else
        bool required = false;
        for (cgltf_size i = 0; i < data.extensions_required_count; ++i)
            if (std::strcmp(data.extensions_required[i], spzExtension) == 0) required = true;
        if (required || !readAccessors(primitive, count, cloud))
        {
            error = "Gaussian splat compression requires libspz";
            return {};
        }
#endif
    }
    else if (!readAccessors(primitive, count, cloud))
    {
        error = "Invalid Gaussian splat attributes or incomplete spherical harmonic band";
        return {};
    }

    osg::ref_ptr<osg::Geometry> g = new osg::Geometry();
    g->setUseDisplayList(false);
    g->setUseVertexBufferObjects(true);
    g->setInitialBound(cloud.bounds);
    g->setVertexArray(cloud.centers);
    g->setVertexAttribArray(1, cloud.covA, osg::Array::BIND_PER_VERTEX);
    g->setVertexAttribArray(2, cloud.covB, osg::Array::BIND_PER_VERTEX);
    g->setVertexAttribArray(3, cloud.colors, osg::Array::BIND_PER_VERTEX);
    for (unsigned k = 0; k < cloud.sh.size(); ++k)
        g->setVertexAttribArray(4+k, cloud.sh[k], osg::Array::BIND_PER_VERTEX);
    osg::ref_ptr<SortedPoints> points = new SortedPoints(cloud.centers);
    if (const auto* indices = primitive.indices)
    {
        if (indices->type != cgltf_type_scalar || indices->count == 0 ||
            indices->count > std::numeric_limits<GLsizei>::max() ||
            (indices->component_type != cgltf_component_type_r_8u && indices->component_type != cgltf_component_type_r_16u &&
             indices->component_type != cgltf_component_type_r_32u))
        {
            error = "Invalid Gaussian splat index accessor";
            return {};
        }
        points->resize(indices->count);
        if (indices->is_sparse || !indices->buffer_view)
        {
            for (size_t i = 0; i < indices->count; ++i)
                (*points)[i] = static_cast<unsigned>(cgltf_accessor_read_index(indices, i));
        }
        else if (cgltf_accessor_unpack_indices(indices, &points->front(), sizeof(unsigned), indices->count) != indices->count)
        {
            error = "Unreadable Gaussian splat index buffer";
            return {};
        }
        if (std::any_of(points->begin(), points->end(), [count](unsigned i) { return i >= count; }))
        {
            error = "Out-of-range Gaussian splat index";
            return {};
        }
    }
    else
    {
        points->resize(count);
        std::iota(points->begin(), points->end(), 0u);
    }
    g->addPrimitiveSet(points);
    auto* ss = g->getOrCreateStateSet();
    const auto on = osg::StateAttribute::ON | osg::StateAttribute::PROTECTED;
    ss->setAttributeAndModes(gaussianSplatProgram(), on);
    ss->setMode(GL_CULL_FACE, osg::StateAttribute::PROTECTED);
    ss->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA), on);
    ss->setAttributeAndModes(new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, false), on);
    ss->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
    // Blend in the training color space. On sRGB targets OpenGL decodes the destination and
    // re-encodes the blended result for linear assets. Linear HDR targets retain linear values.
    ss->setMode(GL_FRAMEBUFFER_SRGB, space == "lin_rec709_display" ? on : osg::StateAttribute::PROTECTED);
    ss->addUniform(new osg::Uniform("oe_splat_degree", cloud.degree));
    ss->addUniform(new osg::Uniform("oe_splat_antialiased", cloud.antialiased));
    ss->addUniform(new osg::Uniform("oe_splat_shFactor", cloud.shRange/32767.0f));
    ss->addUniform(new osg::Uniform("oe_splat_maxDegree", 3));
    ss->addUniform(new osg::Uniform("oe_splat_scale", 1.0f));
    ss->addUniform(new osg::Uniform("oe_splat_opacity", 1.0f));
    return g;
}
