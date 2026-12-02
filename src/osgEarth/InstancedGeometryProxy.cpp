/* osgEarth
 * Copyright 2026 Pelican Mapping
 * MIT License
 */
#include <osgEarth/InstancedGeometryProxy>
#include <osgEarth/NodeUtils>

#include <osg/Group>
#include <osg/KdTree>
#include <osg/Transform>
#include <osgDB/Registry>
#include <osgUtil/IntersectionVisitor>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <utility>
#include <vector>

using namespace osgEarth;
using namespace osgEarth::Util;

namespace
{
    // Placements per leaf of the placement tree. Smaller leaves cull more tightly and cost more
    // tree memory; at 4 the tree is about 20 bytes per placement.
    const unsigned LEAF_SIZE = 4u;

    // One mesh and the placements that draw it.
    struct Batch
    {
        osg::ref_ptr<osg::Geometry> mesh; // never null, and already carrying its KdTree
        const char* matrices = nullptr; // first placement matrix, owned by the caller
        unsigned count = 0u;            // number of placements
        unsigned stride = 0u;           // bytes between consecutive matrices
        unsigned first = 0u;            // proxy-wide id of this batch's first placement
        osg::Vec3f center;              // center of the mesh's bounding box
        osg::Vec3f halfExtent;          // half the size of the mesh's bounding box
    };

    // A node of the bounding-sphere tree over the placements. The left child of an inner node is
    // the node stored right after it, so only the right child needs an index.
    struct TreeNode
    {
        osg::Vec3f center;
        float radius;
        unsigned first; // leaf: offset of its first placement id in Index::order. inner: the right child.
        unsigned count; // leaf: how many placements it holds. inner: 0.
    };

    // Everything built on the first query.
    struct Index
    {
        std::vector<TreeNode> nodes;  // nodes[0] is the root
        std::vector<unsigned> order;  // placement ids, grouped by leaf
    };

    // Reads one placement as an affine float matrix. The last column is replaced with (0,0,0,1)
    // because some owners keep an object ID there.
    inline osg::Matrixf affine(const Batch& batch, unsigned i)
    {
        const float* p = reinterpret_cast<const osg::Matrixf*>(batch.matrices + std::size_t(i) * batch.stride)->ptr();
        return osg::Matrixf(
            p[0], p[1], p[2], 0.0f,
            p[4], p[5], p[6], 0.0f,
            p[8], p[9], p[10], 0.0f,
            p[12], p[13], p[14], 1.0f);
    }

    // Widens a sphere computed in float so that rounding in its center cannot leave part of its
    // contents outside. A ray that only grazes the padding costs one wasted test, while a ray
    // that misses a sphere it should have hit loses a real intersection.
    inline float padded(const osg::Vec3f& center, float radius)
    {
        return radius + (std::fabs(center.x()) + std::fabs(center.y()) + std::fabs(center.z()) + radius) * 1e-6f;
    }

    // The mesh box's three half-edges after the placement `m`, as vectors in owner coordinates.
    inline void placedHalfEdges(const Batch& batch, const osg::Matrixf& m, osg::Vec3f& ax, osg::Vec3f& ay, osg::Vec3f& az)
    {
        const float* p = m.ptr();
        const osg::Vec3f& h = batch.halfExtent;
        ax.set(p[0] * h.x(), p[1] * h.x(), p[2] * h.x());
        ay.set(p[4] * h.y(), p[5] * h.y(), p[6] * h.y());
        az.set(p[8] * h.z(), p[9] * h.z(), p[10] * h.z());
    }

    // Bounding sphere of one placed mesh: centered on the placed box, reaching its farthest
    // corner. Testing the corners keeps this exact for the box under scale, rotation and shear.
    inline void placedSphere(const Batch& batch, const osg::Matrixf& m, osg::Vec3f& center, float& radius)
    {
        osg::Vec3f ax, ay, az;
        placedHalfEdges(batch, m, ax, ay, az);
        center = batch.center * m;
        const float r2 = std::max(
            std::max((ax + ay + az).length2(), (ax + ay - az).length2()),
            std::max((ax - ay + az).length2(), (ax - ay - az).length2()));
        radius = padded(center, std::sqrt(r2));
    }

    // Finds the batch that owns a proxy-wide placement id. Batches are few and ordered by id.
    inline const Batch& batchOf(const std::vector<Batch>& batches, unsigned id)
    {
        auto next = std::upper_bound(batches.begin(), batches.end(), id,
            [](unsigned value, const Batch& batch) { return value < batch.first; });
        return *(next - 1);
    }

    // Builds the placement tree by splitting at the median of the longest axis. The per-placement
    // spheres exist only while building; a query recomputes the few it needs.
    struct TreeBuilder
    {
        std::vector<osg::Vec3f> centers;
        std::vector<float> radii;
        Index& index;

        explicit TreeBuilder(Index& in_index) : index(in_index) { }

        // Appends the subtree for `count` ids starting at order[first] and returns its root's index.
        unsigned split(unsigned first, unsigned count)
        {
            std::vector<unsigned>& order = index.order;

            osg::BoundingBoxf box;
            for (unsigned k = 0u; k < count; ++k)
                box.expandBy(centers[order[first + k]]);

            TreeNode node;
            node.center = box.center();
            node.radius = 0.0f;
            node.first = first;
            node.count = count;
            for (unsigned k = 0u; k < count; ++k)
            {
                const unsigned id = order[first + k];
                node.radius = std::max(node.radius, (centers[id] - node.center).length() + radii[id]);
            }
            node.radius = padded(node.center, node.radius);

            const unsigned self = unsigned(index.nodes.size());
            index.nodes.push_back(node);
            if (count <= LEAF_SIZE)
                return self;

            const osg::Vec3f size = box._max - box._min;
            const int axis = size.x() > size.y() ? (size.x() > size.z() ? 0 : 2) : (size.y() > size.z() ? 1 : 2);
            const unsigned half = count / 2u;
            std::nth_element(order.begin() + first, order.begin() + first + half, order.begin() + first + count,
                [&](unsigned lhs, unsigned rhs) { return centers[lhs][axis] < centers[rhs][axis]; });

            split(first, half); // the left child, stored at self + 1
            const unsigned right = split(first + half, count - half);
            index.nodes[self].first = right;
            index.nodes[self].count = 0u;
            return self;
        }
    };

    // Builds the placement tree for a set of batches.
    void buildIndex(const std::vector<Batch>& batches, unsigned placements, Index& index)
    {
        index.nodes.clear();
        index.order.resize(placements);
        if (placements == 0u)
            return;

        TreeBuilder builder(index);
        builder.centers.resize(placements);
        builder.radii.resize(placements);
        for (const Batch& batch : batches)
        {
            for (unsigned i = 0u; i < batch.count; ++i)
            {
                const unsigned id = batch.first + i;
                placedSphere(batch, affine(batch, i), builder.centers[id], builder.radii[id]);
                index.order[id] = id;
            }
        }

        index.nodes.reserve(placements / 2u + 1u);
        builder.split(0u, placements);
        index.nodes.shrink_to_fit();
    }

    // True for a mesh the proxy can read: one with a non-empty osg::Vec3Array of vertices.
    inline bool readable(const osg::Geometry* mesh)
    {
        const osg::Vec3Array* verts = mesh ? dynamic_cast<const osg::Vec3Array*>(mesh->getVertexArray()) : nullptr;
        return verts && !verts->empty();
    }

    // State of one traversal of one proxy. Two stand-in nodes are reused for every tree node and
    // every placement the traversal touches.
    struct Walk;

    // Presents a tree node to the visitor as a group, so that the visitor's current intersector
    // (whatever kind it is, in whatever coordinate frame it has reached) decides whether to descend.
    class TreeProbe : public osg::Group
    {
    public:
        Walk* walk = nullptr;
        unsigned node = 0u;
        osg::BoundingSphere bound;

        osg::BoundingSphere computeBound() const override { return bound; }

        // Dispatches without joining the node path: a hit must never record this temporary.
        void accept(osg::NodeVisitor& nv) override { nv.apply(static_cast<osg::Group&>(*this)); }

        // Called by the visitor once its intersector has accepted this node's bound.
        void traverse(osg::NodeVisitor& nv) override;

    protected:
        ~TreeProbe() { }
    };

    // Presents one placement to the visitor as a transform over its mesh. The visitor then pushes
    // the placement matrix and clones its intersector into mesh space, as for a MatrixTransform.
    class PlacementProbe : public osg::Transform
    {
    public:
        Walk* walk = nullptr;
        unsigned batch = 0u;
        osg::Matrixf matrix;
        osg::BoundingSphere bound;

        osg::BoundingSphere computeBound() const override { return bound; }

        // Dispatches without joining the node path: a hit must never record this temporary.
        void accept(osg::NodeVisitor& nv) override { nv.apply(static_cast<osg::Transform&>(*this)); }

        // Called by the visitor once it has decided to enter this placement. For an intersection
        // visitor that means its intersector accepted the placement's bound.
        void traverse(osg::NodeVisitor& nv) override;

        bool computeLocalToWorldMatrix(osg::Matrix& m, osg::NodeVisitor*) const override
        {
            m.preMult(osg::Matrixd(matrix));
            return true;
        }

        bool computeWorldToLocalMatrix(osg::Matrix& m, osg::NodeVisitor*) const override
        {
            m.postMult(osg::Matrixd::inverse(osg::Matrixd(matrix)));
            return true;
        }

    protected:
        ~PlacementProbe() { }
    };

    struct Walk
    {
        osg::NodeVisitor& nv;
        const std::vector<Batch>& batches;
        const Index* index;  // the placement tree, or null for a walk that offers every placement
        osg::ref_ptr<TreeProbe> tree;
        osg::ref_ptr<PlacementProbe> placement;

        Walk(osg::NodeVisitor& in_nv, const std::vector<Batch>& in_batches, const Index* in_index) :
            nv(in_nv), batches(in_batches), index(in_index),
            tree(new TreeProbe), placement(new PlacementProbe)
        {
            tree->walk = this;
            placement->walk = this;
        }

        // Offers tree node `n` to the visitor.
        void visit(unsigned n)
        {
            const TreeNode& node = index->nodes[n];
            tree->node = n;
            tree->bound.set(node.center, node.radius);
            tree->dirtyBound();
            tree->accept(nv);
        }

        // The visitor entered tree node `n`: offer it both children, or each placement of a leaf.
        void descend(unsigned n)
        {
            const TreeNode node = index->nodes[n]; // by value: the probe is reused below
            if (node.count == 0u)
            {
                visit(n + 1u);
                visit(node.first);
                return;
            }

            for (unsigned k = 0u; k < node.count; ++k)
            {
                const unsigned id = index->order[node.first + k];
                const Batch& batch = batchOf(batches, id);
                offer(unsigned(&batch - &batches.front()), id - batch.first);
            }
        }

        // Offers placement `i` of batch `b` to the visitor.
        void offer(unsigned b, unsigned i)
        {
            const Batch& batch = batches[b];
            PlacementProbe& p = *placement;
            p.batch = b;
            p.matrix = affine(batch, i);
            osg::Vec3f center;
            float radius;
            placedSphere(batch, p.matrix, center, radius);
            p.bound.set(center, radius);
            p.dirtyBound();
            p.accept(nv);
        }

        // Offers every placement to the visitor, with no tree and so no culling.
        void offerAll()
        {
            for (unsigned b = 0u; b < unsigned(batches.size()); ++b)
                for (unsigned i = 0u; i < batches[b].count; ++i)
                    offer(b, i);
        }
    };

    void TreeProbe::traverse(osg::NodeVisitor&)
    {
        walk->descend(node);
    }

    void PlacementProbe::traverse(osg::NodeVisitor& nv)
    {
        // a normal accept, so the mesh joins the node path and becomes the hit's drawable
        walk->batches[batch].mesh->accept(nv);
    }

    // Sends every placement of every batch through `functor`, which is a PrimitiveFunctor or a
    // PrimitiveIndexFunctor. Each placement's vertices are transformed into `scratch` with the
    // same float arithmetic a baked proxy mesh would have used.
    template<typename FUNCTOR>
    void stream(const std::vector<Batch>& batches, FUNCTOR& functor)
    {
        std::vector<osg::Vec3f> scratch;
        for (const Batch& batch : batches)
        {
            const osg::Geometry* mesh = batch.mesh.get();
            const osg::Vec3Array& verts = *static_cast<const osg::Vec3Array*>(mesh->getVertexArray());
            scratch.resize(verts.size());
            for (unsigned i = 0u; i < batch.count; ++i)
            {
                const osg::Matrixf m = affine(batch, i);
                for (std::size_t v = 0; v < verts.size(); ++v)
                    scratch[v] = verts[v] * m;

                functor.setVertexArray(unsigned(scratch.size()), scratch.data());
                for (const auto& primitives : mesh->getPrimitiveSetList())
                    primitives->accept(functor);
            }
        }
    }
}

struct InstancedGeometryProxy::Data
{
    std::vector<Batch> batches;
    unsigned placements = 0u;

    std::mutex mutex;                   // held while building `index`
    std::atomic<bool> indexed{ false }; // `index` is complete and may be read without the mutex
    Index index;

    // Returns the placement tree, building it if this is the first query since the last change.
    const Index& getIndex()
    {
        if (!indexed.load(std::memory_order_acquire))
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!indexed.load(std::memory_order_relaxed))
            {
                buildIndex(batches, placements, index);
                indexed.store(true, std::memory_order_release);
            }
        }
        return index;
    }
};

InstancedGeometryProxy::Owner::~Owner()
{
}

InstancedGeometryProxy::InstancedGeometryProxy() :
    _data(new Data)
{
}

InstancedGeometryProxy::~InstancedGeometryProxy()
{
}

void
InstancedGeometryProxy::add(osg::Geometry* mesh, const osg::Matrixf* matrices, unsigned count, unsigned stride)
{
    if (!matrices || count == 0u || !readable(mesh))
        return;

    const osg::BoundingBox& box = mesh->getBoundingBox();
    if (!box.valid())
        return;

    buildKdTree(*mesh);

    Batch batch;
    batch.mesh = mesh;
    batch.matrices = reinterpret_cast<const char*>(matrices);
    batch.count = count;
    batch.stride = stride;
    batch.first = _data->placements;
    batch.center = box.center();
    batch.halfExtent = (box._max - box._min) * 0.5f;
    _data->batches.push_back(batch);
    _data->placements += count;
    dirty();
}

void
InstancedGeometryProxy::buildKdTree(osg::Geometry& mesh)
{
    osg::KdTreeBuilder* prototype = osgDB::Registry::instance()->getKdTreeBuilder();
    if (mesh.getShape() || !prototype)
        return;

    // A clone of the registry's builder, the one osgEarth uses for everything else it loads.
    osg::ref_ptr<osg::KdTreeBuilder> builder = prototype->clone();
    mesh.accept(*builder);

    // OSG sizes a tree's storage from an estimate and keeps what it does not use, which for a
    // small mesh is most of it.
    trimKdTrees(&mesh);
}

void
InstancedGeometryProxy::buildPlacementTree() const
{
    if (!empty())
        _data->getIndex();
}

void
InstancedGeometryProxy::clear()
{
    _data->batches.clear();
    _data->placements = 0u;
    dirty();
}

void
InstancedGeometryProxy::dirty()
{
    _data->indexed.store(false, std::memory_order_release);
    _data->index = Index();
}

bool
InstancedGeometryProxy::empty() const
{
    return _data->placements == 0u;
}

unsigned
InstancedGeometryProxy::getNumPlacements() const
{
    return _data->placements;
}

bool
InstancedGeometryProxy::handles(osg::NodeVisitor& nv)
{
    if (nv.asIntersectionVisitor())
        return true;

    // A KdTreeBuilder is a plain NodeVisitor, so the type test keeps the cast off the cull path.
    return nv.getVisitorType() == osg::NodeVisitor::NODE_VISITOR && dynamic_cast<osg::KdTreeBuilder*>(&nv) != nullptr;
}

void
InstancedGeometryProxy::accept(osg::NodeVisitor& nv, osg::Node& owner) const
{
    const bool intersecting = nv.asIntersectionVisitor() != nullptr;
    if (empty() || (intersecting && !nv.validNodeMask(owner)))
        return;

    // Built here if this is the first visit since the placements changed. It is all a
    // KdTreeBuilder comes for: every mesh got its own tree when it was added.
    const Index& index = _data->getIndex();

    if (intersecting)
    {
        nv.pushOntoNodePath(&owner);
        Walk walk(nv, _data->batches, &index);
        walk.visit(0u);
        nv.popFromNodePath();
    }
}

void
InstancedGeometryProxy::traverse(osg::NodeVisitor& nv) const
{
    Walk walk(nv, _data->batches, nullptr);
    walk.offerAll();
}

void
InstancedGeometryProxy::accept(osg::PrimitiveFunctor& functor) const
{
    stream(_data->batches, functor);
}

void
InstancedGeometryProxy::accept(osg::PrimitiveIndexFunctor& functor) const
{
    stream(_data->batches, functor);
}

osg::BoundingBox
InstancedGeometryProxy::computeBoundingBox() const
{
    osg::BoundingBox box;
    for (const Batch& batch : _data->batches)
    {
        for (unsigned i = 0u; i < batch.count; ++i)
        {
            const osg::Matrixf m = affine(batch, i);
            osg::Vec3f ax, ay, az;
            placedHalfEdges(batch, m, ax, ay, az);
            const osg::Vec3f center = batch.center * m;
            const osg::Vec3f reach(
                std::fabs(ax.x()) + std::fabs(ay.x()) + std::fabs(az.x()),
                std::fabs(ax.y()) + std::fabs(ay.y()) + std::fabs(az.y()),
                std::fabs(ax.z()) + std::fabs(ay.z()) + std::fabs(az.z()));
            box.expandBy(center - reach);
            box.expandBy(center + reach);
        }
    }
    return box;
}
