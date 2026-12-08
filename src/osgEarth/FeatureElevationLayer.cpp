/* osgEarth
 * Copyright 2025 Pelican Mapping
 * MIT License
 */
#include <osgEarth/FeatureElevationLayer>
#include <osgEarth/HeightFieldUtils>
#include <osgEarth/MapModelChange>
#include <osgEarth/MemCache>
#include <osgEarth/Math>
#include <osgEarth/VerticalDatum>
#include <osgEarth/rtree.h>
#include <algorithm>
#include <cmath>
#include <set>
#include <tuple>

using namespace osgEarth;

#define LC "[FeatureElevationLayer] "

#define OE_TEST OE_DEBUG

REGISTER_OSGEARTH_LAYER(featureelevation, FeatureElevationLayer);
REGISTER_OSGEARTH_LAYER(feature_elevation, FeatureElevationLayer);

namespace
{
    // Return a nonnegative width in meters, or -1 for an invalid result.
    double bufferMeters(const Distance& value)
    {
        if (!value.fullyParsed() || !value.getUnits().isLinear())
            return -1.0;
        const double meters = value.as(Units::METERS);
        return std::isfinite(meters) && meters >= 0.0 ? meters : -1.0;
    }

    // Pad in geographic coordinates so coverage follows ground meters even on distorted projected maps.
    GeoExtent bufferedExtent(const GeoExtent& extent, double meters)
    {
        if (meters == 0.0 || !extent.isValid())
            return extent;
        auto geo = extent.transform(extent.getSRS()->getGeographicSRS());
        if (!geo.isValid())
            return geo;
        const auto& ellipsoid = geo.getSRS()->getEllipsoid();
        const double b = ellipsoid.getSemiMinorAxis();
        const double minRadius = b * b / ellipsoid.getSemiMajorAxis();
        const double dy = osg::RadiansToDegrees(meters / minRadius);
        const double south = std::max(-90.0, geo.south() - dy);
        const double north = std::min(90.0, geo.north() + dy);
        const double latitude = std::max(std::abs(south), std::abs(north));
        const double dx = latitude >= 90.0 ? 180.0 : dy / std::cos(osg::DegreesToRadians(latitude));
        if (geo.width() + 2.0 * dx >= 360.0)
            return GeoExtent(geo.getSRS(), -180.0, south, 180.0, north);
        return GeoExtent(geo.getSRS(), geo.west() - dx, south, geo.west() + geo.width() + dx, north);
    }

    // Index the original straight ring segments in a local metric at the polygon center. The affine
    // mapping preserves the exact edges used by contains2D, including on projected and non-meter sources.
    struct BoundaryEdges
    {
        osg::Vec3d origin, xAxis, yAxis;
        std::vector<Segment2d> segments;
        RTree<unsigned, double, 2> index;

        // Convert feature XY to ground-meter vectors relative to the polygon center.
        osg::Vec3d local(double x, double y) const
        {
            return xAxis * (x - origin.x()) + yAxis * (y - origin.y());
        }

        // Include closing segments of open rings and ignore repeated vertices.
        void addRing(const Ring& ring)
        {
            if (ring.empty())
                return;
            auto a = local(ring.back().x(), ring.back().y());
            for (const auto& vertex : ring)
            {
                auto b = local(vertex.x(), vertex.y());
                if (a != b)
                {
                    const double lo[] = { std::min(a.x(), b.x()), std::min(a.y(), b.y()) };
                    const double hi[] = { std::max(a.x(), b.x()), std::max(a.y(), b.y()) };
                    index.Insert(lo, hi, static_cast<unsigned>(segments.size()));
                    segments.emplace_back(a, b);
                }
                a = b;
            }
        }

        // Measure the two source-coordinate axes in a local east/north frame, once per polygon.
        void build(const Polygon& polygon, const SpatialReference* srs, const osg::Vec3d& center)
        {
            origin.set(center.x(), center.y(), 0.0);
            osg::ref_ptr<const SpatialReference> tangent = srs->createTangentPlaneSRS(origin);
            const double step = srs->isGeographic() ? 1e-5 : Units::METERS.convertTo(srs->getUnits(), 1.0);
            osg::Vec3d base;
            if (!tangent.valid() || !srs->transform(origin, tangent.get(), base) ||
                !srs->transform(origin + osg::Vec3d(step, 0, 0), tangent.get(), xAxis) ||
                !srs->transform(origin + osg::Vec3d(0, step, 0), tangent.get(), yAxis))
                return;
            xAxis = (xAxis - base) / step;
            yAxis = (yAxis - base) / step;
            xAxis.z() = yAxis.z() = 0.0;
            addRing(polygon);
            for (const auto& hole : polygon.getHoles())
                addRing(*hole);
        }

        // Return the closest boundary distance, capped at the configured width.
        double distance(double x, double y, double width) const
        {
            const auto point = local(x, y);
            const double lo[] = { point.x() - width, point.y() - width };
            const double hi[] = { point.x() + width, point.y() + width };
            double best = width * width;
            index.Search(lo, hi, [&](unsigned i)
            {
                best = std::min(best, segments[i].squaredDistanceTo(point));
                return best > 0.0;
            });
            return std::sqrt(best);
        }
    };

    // Quintic interpolation gives the transition zero first and second derivatives at each end.
    double smootherstep(double t)
    {
        return t * t * t * (10.0 + t * (6.0 * t - 15.0));
    }

    // The tile's feature list retains ownership of the polygon referenced by its prepared plane.
    struct FeaturePlane
    {
        const Polygon* polygon = nullptr;
        Bounds bounds;
        float height = NO_DATA_VALUE;
        double bufferWidth = 0.0;
        osg::Matrixd localToWorld, worldToLocal;
        std::unique_ptr<BoundaryEdges> edges;

        // Reproduce the layer's original tangent-plane projection, with the attribute rounded to a float.
        float elevation(GeoPoint point, bool geographic) const
        {
            if (!geographic)
                return height;
            osg::Vec3d world;
            if (!point.toWorld(world))
                return NO_DATA_VALUE;
            auto local = world * worldToLocal;
            local.z() = 0.0;
            return point.fromWorld(point.getSRS(), local * localToWorld) ? static_cast<float>(point.z()) : NO_DATA_VALUE;
        }
    };
}

void
FeatureElevationLayer::TerrainSampler::setMap(const Map* next)
{
    std::lock_guard<std::mutex> lock(_mutex);
    osg::ref_ptr<const Map> previous;
    if (_map.lock(previous))
        previous->removeMapCallback(this);
    _workingSet.reset();
    _mapRevision = -1;
    _map = next;
    if (next)
        next->addMapCallback(this);
}

void
FeatureElevationLayer::TerrainSampler::onMapModelChanged(const MapModelChange& change)
{
    if (change.getElevationLayer())
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _workingSet.reset();
        _mapRevision = -1;
    }
}

bool
FeatureElevationLayer::TerrainSampler::sample(const FeatureElevationLayer* owner, std::vector<osg::Vec3d>& points,
    const Distance& resolution, ProgressCallback* progress)
{
    osg::ref_ptr<const Map> map;
    std::shared_ptr<ElevationPool::WorkingSet> selection;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (!_map.lock(map))
            return false;
        ElevationLayerVector layers;
        const int revision = map->getOpenLayers<ElevationLayer>(layers);
        if (revision != _mapRevision)
        {
            auto self = std::find_if(layers.begin(), layers.end(),
                [owner](const auto& item) { return item.get() == owner; });
            _workingSet.reset();
            // An empty pool selection means "all layers", which would include this layer.
            if (self != layers.end() && self != layers.begin())
            {
                layers.erase(self, layers.end());
                auto next = std::make_shared<ElevationPool::WorkingSet>();
                next->setElevationLayers(layers);
                _workingSet = std::move(next);
            }
            _mapRevision = revision;
        }
        selection = _workingSet;
    }

    // Each request retains its selection across a map edit. Pool reads can reenter other layers.
    if (!selection || map->getElevationPool()->sampleMapCoords(points.begin(), points.end(), resolution,
        selection.get(), progress) <= 0)
        return false;

    // This layer uses the map's horizontal profile. Pool samples are ellipsoidal heights.
    const auto* layerSRS = owner->getProfile()->getSRS();
    if (const auto* datum = layerSRS->getVerticalDatum())
    {
        for (auto& point : points)
        {
            if (point.z() == NO_DATA_VALUE)
                continue;
            double lon = point.x(), lat = point.y();
            if (!layerSRS->isGeographic() &&
                !layerSRS->transform2D(point.x(), point.y(), layerSRS->getGeographicSRS(), lon, lat))
                point.z() = NO_DATA_VALUE;
            else
                VerticalDatum::transform(nullptr, datum, lat, lon, point.z());
        }
    }
    return true;
}

//............................................................................

void
FeatureElevationLayer::Options::fromConfig(const Config& conf)
{
    attr().init("ELEVATION");
    offset().init(-1.0);

    conf.get("buffer_width", bufferWidth());
    conf.get("attr", attr());
    conf.get("offset", offset());
    featureSource().get(conf, "features");
}

Config
FeatureElevationLayer::Options::getConfig() const
{
    Config conf = ElevationLayer::Options::getConfig();
    conf.set("buffer_width", bufferWidth());
    conf.set("attr", attr());
    conf.set("offset", offset());
    featureSource().set(conf, "features");
    return conf;
}

//............................................................................

//OE_LAYER_PROPERTY_IMPL(FeatureElevationLayer, std::string, Attr, attr);
//OE_LAYER_PROPERTY_IMPL(FeatureElevationLayer, double, Offset, offset);

FeatureElevationLayer::~FeatureElevationLayer()
{
    if (_terrainSampler.valid())
        _terrainSampler->setMap(nullptr);
}

void
FeatureElevationLayer::init()
{
    ElevationLayer::init();
    setTileSize(257u);
    _terrainSampler = new TerrainSampler();
}

Config
FeatureElevationLayer::getConfig() const
{
    Config c = ElevationLayer::getConfig();
    return c;
}

void
FeatureElevationLayer::setReadOptions(const osgDB::Options* readOptions)
{
    ElevationLayer::setReadOptions(readOptions);
    if (isOpen())
        configureBlendCache();
}

void
FeatureElevationLayer::configureBlendCache()
{
    const auto& width = options().bufferWidth().get();
    if (!width.isLiteral() || width.literal().getValue() > 0.0)
    {
        // Generated heightfields depend on lower-layer revisions. Keep the cache and policy used
        // by the inputs, but bypass this layer's disk bin and L2 cache. The pool caches the composite.
        getCacheSettings()->setCacheBin(nullptr);
        _memCache = nullptr;
    }
}

Status
FeatureElevationLayer::openImplementation()
{
    const auto& expression = options().bufferWidth().get();
    const double width = expression.isLiteral() ? bufferMeters(expression.literal()) : 0.0;
    if (width < 0.0)
        return Status(Status::ConfigurationError, "buffer_width must be a finite, non-negative linear distance");
    _maxBufferWidth = width;
    Status parent = ElevationLayer::openImplementation();
    if (parent.isError())
        return parent;

    Status fsStatus = options().featureSource().open(getReadOptions());
    if (fsStatus.isError())
        return fsStatus;

    configureBlendCache();
    return Status::NoError;
}

void
FeatureElevationLayer::addedToMap(const Map* map)
{
    ElevationLayer::addedToMap(map);
    options().featureSource().addedToMap(map);

    FeatureSource* features = options().featureSource().getLayer();
    if (!features) {
        setStatus(Status::ServiceUnavailable, "Cannot access feature source");
        return;
    }
    if (!features->getFeatureProfile()) {
        setStatus(Status::ServiceUnavailable, "Cannot establish feature data profile");
        return;
    }

    setProfile(map->getProfile() ? map->getProfile() : Profile::create(Profile::GLOBAL_GEODETIC));
    const auto& expression = options().bufferWidth().get();
    _maxBufferWidth = expression.isLiteral() ? bufferMeters(expression.literal()) : 0.0;
    if (!expression.isLiteral() || _maxBufferWidth > 0.0)
    {
        // TileLayer::addedToMap may have allocated a new L2 cache.
        configureBlendCache();
        _terrainSampler->setMap(map);
    }
    _widthContext = Util::FilterContext();
    if (!expression.isLiteral())
    {
        osg::ref_ptr<Util::Session> session = new Util::Session(map, nullptr, features, getReadOptions());
        _widthContext = Util::FilterContext(session.get());
    }

    // Keep sparse datasets sparse. A tile touching only the graded margin still needs this layer.
    DataExtentList dataExtents;
    // Store each part in the layer profile so projected maps also index both sides of the date line.
    auto addExtent = [&](const GeoExtent& part)
    {
        auto extent = part.transform(getProfile()->getSRS());
        if (extent.isValid())
            dataExtents.emplace_back(extent, getMinLevel(), getMaxDataLevel());
    };
    osg::ref_ptr<FeatureCursor> cursor = features->createFeatureCursor();
    while (cursor.valid() && cursor->hasMore())
    {
        osg::ref_ptr<Feature> feature = cursor->nextFeature();
        if (feature && feature->getGeometry())
        {
            const double width = widthForFeature(feature.get());
            _maxBufferWidth = std::max(_maxBufferWidth, width);
            auto extent = bufferedExtent(feature->getExtent(), width);
            GeoExtent west, east;
            if (width > 0.0 && extent.crossesAntimeridian() && extent.splitAcrossAntimeridian(west, east))
            {
                addExtent(west);
                addExtent(east);
            }
            else
                addExtent(extent);
        }
    }
    _extent = bufferedExtent(features->getFeatureProfile()->getExtent(), _maxBufferWidth);
    setDataExtents(dataExtents);
}

void
FeatureElevationLayer::removedFromMap(const Map* map)
{
    if (_terrainSampler.valid())
        _terrainSampler->setMap(nullptr);
    options().featureSource().removedFromMap(map);
    ElevationLayer::removedFromMap(map);
}

GeoHeightField
FeatureElevationLayer::createHeightFieldImplementation(const TileKey& key, ProgressCallback* progress) const
{
    if (getStatus().isError())
        return GeoHeightField(getStatus());

    FeatureSource* features = options().featureSource().getLayer();
    if (!features)
        return GeoHeightField(Status::ServiceUnavailable);

    const auto& widthExpression = options().bufferWidth().get();
    const SpatialReference* featureSRS = features->getFeatureProfile()->getSRS();
    const SpatialReference* keySRS = key.getProfile()->getSRS();
    const SpatialReference* layerSRS = getProfile()->getSRS();
    const bool transformRequired = !keySRS->isHorizEquivalentTo(featureSRS);
    const bool hasVerticalDatum = !options().verticalDatum().get().empty();
    const SpatialReference* elevationSRS = hasVerticalDatum ?
        SpatialReference::create(featureSRS->getHorizInitString(), layerSRS->getVertInitString()) : featureSRS;

    FeatureList featureList;
    // Append features from one non-wrapping part of the tile search area.
    auto queryFeatures = [&](const GeoExtent& extent)
    {
        const GeoExtent search = extent.transform(featureSRS);
        if (!search.isValid())
            return;
        Query query;
        query.bounds() = search.bounds();
        auto cursor = features->createFeatureCursor(query, {}, nullptr, progress);
        if (cursor.valid())
            cursor->fill(featureList);
    };
    // Split a wrapped search before reprojecting it into the feature source.
    // Query far enough to pick up the widest exterior, then use each candidate's own width below.
    const auto search = bufferedExtent(key.getExtent(), _maxBufferWidth);
    GeoExtent west, east;
    const bool split = _maxBufferWidth > 0.0 && search.crossesAntimeridian() && search.splitAcrossAntimeridian(west, east);
    if (split)
    {
        queryFeatures(west);
        queryFeatures(east);
    }
    else
        queryFeatures(search);

    std::vector<FeaturePlane> planes;
    std::set<std::tuple<FeatureID, double, double, double, double, float>> seen;
    for (auto& feature : featureList)
    {
        if (progress && progress->isCanceled())
            return GeoHeightField::INVALID;
        if (!feature || !feature->getGeometry())
            continue;
        const auto* geometry = feature->getGeometry();
        float height = static_cast<float>(feature->getDouble(options().attr().get()));
        if (split)
        {
            const auto b = geometry->getBounds();
            if (!seen.emplace(feature->getFID(), b.xMin(), b.yMin(), b.xMax(), b.yMax(), height).second)
                continue;
        }

        // Preserve legacy handling of non-polygons when grading is disabled. In buffered mode
        // only polygon components have an interior or boundary to grade.
        if (widthExpression.isLiteral() && _maxBufferWidth == 0.0 && !dynamic_cast<const Polygon*>(geometry))
        {
            planes.emplace_back();
            planes.back().height = height;
            continue;
        }

        const double bufferWidth = widthForFeature(feature.get());
        ConstGeometryIterator parts(geometry, false);
        while (parts.hasMore())
        {
            const auto* polygon = dynamic_cast<const Polygon*>(parts.next());
            if (!polygon || polygon->empty())
                continue;
            FeaturePlane plane;
            plane.polygon = polygon;
            plane.bounds = polygon->getBounds();
            plane.height = height;
            const auto center = plane.bounds.center();
            if (keySRS->isGeographic())
            {
                GeoPoint anchor(elevationSRS, center.x(), center.y(), height);
                if (hasVerticalDatum)
                    anchor = anchor.transform(layerSRS);
                else if (transformRequired)
                    anchor = anchor.transform(keySRS);
                if (!anchor.createLocalToWorld(plane.localToWorld) || !plane.worldToLocal.invert(plane.localToWorld))
                    continue;
            }
            if (bufferWidth > 0.0)
            {
                plane.bufferWidth = bufferWidth;
                plane.edges = std::make_unique<BoundaryEdges>();
                plane.edges->build(*polygon, featureSRS, center);
            }
            planes.push_back(std::move(plane));
        }
    }

    const unsigned size = getTileSize();
    auto hf = Util::HeightFieldUtils::createReferenceHeightField(key.getExtent(), size, size, 0, false, NO_DATA_VALUE);
    const double dx = key.getExtent().width() / (size - 1);
    const double dy = key.getExtent().height() / (size - 1);
    const double offset = options().offset().get();
    struct MarginSample
    {
        unsigned column, row;
        double target, influence;
    };
    std::vector<MarginSample> margin;

    for (unsigned r = 0; r < size && !planes.empty(); ++r)
    {
        if (progress && progress->isCanceled())
            return GeoHeightField::INVALID;
        const double y = key.getExtent().south() + r * dy;
        for (unsigned c = 0; c < size; ++c)
        {
            const double x = key.getExtent().west() + c * dx;
            GeoPoint geo(keySRS, x, y, 0.0);
            if (transformRequired)
                geo = geo.transform(featureSRS);
            if (!geo.isValid())
                continue;
            const GeoPoint planePoint = hasVerticalDatum ? GeoPoint(layerSRS, x, y, 0.0) : geo;
            float h = NO_DATA_VALUE;
            double weightSum = 0.0, weightedHeight = 0.0;
            for (const auto& plane : planes)
            {
                if (!plane.polygon)
                {
                    h = plane.height;
                    continue;
                }
                double px = geo.x();
                if (plane.edges && featureSRS->isGeographic())
                    px += 360.0 * std::round((plane.bounds.center().x() - px) / 360.0);
                if (contains(plane.bounds, px, geo.y()) && plane.polygon->contains2D(px, geo.y()))
                {
                    h = plane.elevation(planePoint, keySRS->isGeographic());
                    break;
                }
                if (!plane.edges)
                    continue;

                const double d = plane.edges->distance(px, geo.y(), plane.bufferWidth);
                if (d >= plane.bufferWidth)
                    continue;
                const float z = plane.elevation(planePoint, keySRS->isGeographic());
                if (z == NO_DATA_VALUE)
                    continue;
                const double t = d / plane.bufferWidth;
                if (t <= 1e-12)
                {
                    h = z;
                    break;
                }
                // Give the terrain unit weight. These odds reproduce smootherstep for a single polygon
                // and approach the appropriate plane continuously where several exterior margins overlap.
                const double weight = smootherstep(1.0 - t) / smootherstep(t);
                weightSum += weight;
                weightedHeight += weight * (z + offset);
            }
            if (h != NO_DATA_VALUE)
            {
                hf->setHeight(c, r, static_cast<float>(h + offset));
            }
            else if (weightSum > 0.0)
            {
                margin.push_back({ c, r, weightedHeight / weightSum, weightSum / (1.0 + weightSum) });
            }
        }
    }

    if (progress && progress->isCanceled())
        return GeoHeightField::INVALID;
    if (!margin.empty())
    {
        // A layer of deltas fades to zero. Absolute heights fade to the current terrain below this layer.
        const bool offsets = getInterpretValuesAsOffsets();
        std::vector<osg::Vec3d> points;
        if (!offsets)
        {
            points.reserve(margin.size());
            for (const auto& sample : margin)
                points.emplace_back(key.getExtent().west() + sample.column * dx,
                    key.getExtent().south() + sample.row * dy, 0.0);
        }
        if (offsets || _terrainSampler->sample(this, points, Distance(dx, keySRS->getUnits()), progress))
        {
            for (std::size_t i = 0; i < margin.size(); ++i)
            {
                const double base = offsets ? 0.0 : points[i].z();
                if (base != NO_DATA_VALUE)
                {
                    const auto& sample = margin[i];
                    const double height = base + sample.influence * (sample.target - base);
                    hf->setHeight(sample.column, sample.row, static_cast<float>(height));
                }
            }
        }
        if (progress && progress->isCanceled())
            return GeoHeightField::INVALID;
    }
    return GeoHeightField(hf.get(), key.getExtent());
}

double
FeatureElevationLayer::widthForFeature(Feature* feature) const
{
    const auto& expression = options().bufferWidth().get();
    return expression.isLiteral() ? _maxBufferWidth : std::max(0.0, bufferMeters(expression.eval(feature, _widthContext)));
}

bool
FeatureElevationLayer::intersects(const TileKey& key) const
{
    return key.getExtent().intersects(_extent);
}
