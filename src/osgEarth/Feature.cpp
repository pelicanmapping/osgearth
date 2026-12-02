/* osgEarth
 * Copyright 2025 Pelican Mapping
 * MIT License
 */
#include <osgEarth/Feature>
#include <osgEarth/FilterContext>
#include <osgEarth/GeometryUtils>
#include <osgEarth/ScriptEngine>

#include <osgEarth/StringUtils>
#include <osgEarth/JsonUtils>
#include <utility>

using namespace osgEarth;
using namespace osgEarth::Util;

#define LC "[Feature] "

//----------------------------------------------------------------------------

FeatureProfile::FeatureProfile(const GeoExtent& extent) :
    _extent(extent)
{
    //nop
}

FeatureProfile::FeatureProfile(const Profile* tilingProfile) :
    _tilingProfile(tilingProfile),
    _extent(tilingProfile ? tilingProfile->getExtent() : GeoExtent::INVALID)
{
    //nop
}

bool
FeatureProfile::isTiled() const
{
    return getTilingProfile() != 0L;
}

int
FeatureProfile::getFirstLevel() const
{
    return _firstLevel;
}

void
FeatureProfile::setFirstLevel(int firstLevel )
{
    _firstLevel = firstLevel;
}

int
FeatureProfile::getMaxLevel() const
{
    return _maxLevel;
}

void
FeatureProfile::setMaxLevel(int maxLevel)
{
    _maxLevel = maxLevel;
}

const osgEarth::Profile*
FeatureProfile::getTilingProfile() const
{
    return _tilingProfile.get();
}

void
FeatureProfile::setTilingProfile( const osgEarth::Profile* profile )
{
    _tilingProfile = profile;
}

//----------------------------------------------------------------------------

Feature::Feature(FeatureID fid) :
    _fid(fid)
{
    //NOP
}

Feature::Feature(Geometry* geom, const SpatialReference* srs, const Style& style, FeatureID fid) :
    _geom(geom),
    _srs(srs),
    _fid(fid)
{
    if (!style.empty())
    {
        _style = std::make_shared<Style>(style);
    }
}

Feature::Feature(const Feature& rhs) :
    _fid(rhs._fid),
    _attrs(rhs._attrs),
    _style(rhs._style),
    _geoInterp(rhs._geoInterp),
    _srs(rhs._srs.get())
{
    OE_SOFT_ASSERT(rhs._geom.valid());

    if (rhs._geom.valid())
        _geom = rhs._geom->clone();
}

void
Feature::setFID(FeatureID fid)
{
    _fid = fid;
}

GeoExtent
Feature::getExtent() const
{
    if (!getSRS() || !getGeometry())
    {
        return GeoExtent::INVALID;
    }
    return GeoExtent(getSRS(), getGeometry()->getBounds());
}

void
Feature::setSRS( const SpatialReference* srs )
{
    _srs = srs;
}

void
Feature::setGeometry( Geometry* geom )
{
    OE_HARD_ASSERT(geom != nullptr);
    _geom = geom;
}

void
Feature::setStyle(const Style& style)
{
    if (style.empty())
        _style = nullptr;
    else
        _style = std::make_shared<Style>(style);
}

Style&
Feature::getOrCreateStyle()
{
    if (!_style)
    {
        _style = std::make_shared<Style>();
    }
    return *_style.get();
}

namespace
{
    //! Finds a lowercase-keyed attribute using case-insensitive comparison without allocating a lowercase copy.
    inline AttributeTable::const_iterator findAttrCI(const AttributeTable& attrs, const std::string& name)
    {
        for (auto it = attrs.begin(); it != attrs.end(); ++it)
        {
            if (ci_equals(it->first, name))
                return it;
        }
        return attrs.end();
    }

    //! Mutable overload for updating or removing an existing attribute without allocating a lowercase key string.
    inline AttributeTable::iterator findAttrCI(AttributeTable& attrs, const std::string& name)
    {
        for (auto it = attrs.begin(); it != attrs.end(); ++it)
        {
            if (ci_equals(it->first, name))
                return it;
        }
        return attrs.end();
    }

    //! Returns an existing attribute slot or appends a new lowercase-keyed entry in a single scan,
    //! avoiding toLower() allocations on hits and on already-lowercase ASCII keys.
    inline AttributeValue& findOrCreateAttr(AttributeTable& attrs, const std::string& name)
    {
        auto it = findAttrCI(attrs, name);
        if (it != attrs.end())
            return it->second;

        bool needsLower = false;
        for (unsigned char c : name)
        {
            if ((c >= 'A' && c <= 'Z') || c >= 0x80)
            {
                needsLower = true;
                break;
            }
        }

        auto& entry = attrs._container.emplace_back();
        entry.first = needsLower ? toLower(name) : name;
        return entry.second;
    }

    //! Expands a world-space bounding box by points already expressed in `srs`.
    template<typename Iter>
    inline void expandWorldBox(
        const SpatialReference* srs,
        Iter begin,
        Iter end,
        osg::BoundingBoxd& box)
    {
        if (!srs->valid())
            return;

        if (srs->isGeographic() && !srs->isCube() && !srs->isUserDefined() && srs->getVerticalDatum() == nullptr)
        {
            const Ellipsoid& ellipsoid = srs->getEllipsoid();
            for (auto it = begin; it != end; ++it)
                box.expandBy(ellipsoid.geodeticToGeocentric(*it));
        }
        else if (!srs->isGeographic() && !srs->isCube() && srs->getVerticalDatum() == nullptr)
        {
            for (auto it = begin; it != end; ++it)
                box.expandBy(*it);
        }
        else
        {
            osg::Vec3d world;
            for (auto it = begin; it != end; ++it)
            {
                if (srs->transformToWorld(*it, world))
                    box.expandBy(world);
            }
        }
    }
}

void
Feature::set(const std::string& name, const std::string& value)
{
    findOrCreateAttr(_attrs, name).emplace<std::string>(value);
}

void
Feature::set(const std::string& name, const char* value)
{
    findOrCreateAttr(_attrs, name).emplace<std::string>(value);
}

void
Feature::set(const std::string& name, double value)
{
    findOrCreateAttr(_attrs, name).emplace<double>(value);
}

void
Feature::set(const std::string& name, std::int64_t value)
{
    findOrCreateAttr(_attrs, name).emplace<std::int64_t>(value);
}

void
Feature::set(const std::string& name, bool value)
{
    findOrCreateAttr(_attrs, name).emplace<bool>(value);
}

void
Feature::set(const std::string& name, const AttributeValue& value)
{
    findOrCreateAttr(_attrs, name) = value;
}

void
Feature::setNull(const std::string& name)
{
    findOrCreateAttr(_attrs, name).emplace<std::monostate>();
}

void
Feature::removeAttribute(const std::string& name)
{
    auto it = findAttrCI(_attrs, name);
    if (it != _attrs.end())
    {
        auto last = _attrs._container.end() - 1;
        if (it != last)
            *it = std::move(*last);
        _attrs._container.pop_back();
    }
}

bool
Feature::hasAttr( const std::string& name ) const
{
    return findAttrCI(_attrs, name) != _attrs.end();
}

std::string
Feature::getString( const std::string& name ) const
{
    auto i = findAttrCI(_attrs, name);
    return i != _attrs.end() ? i->second.getAsString({}) : EMPTY_STRING;
}

double
Feature::getDouble( const std::string& name, double defaultValue ) const
{
    auto i = findAttrCI(_attrs, name);
    return i != _attrs.end()? i->second.getAsDouble(defaultValue) : defaultValue;
}

std::int64_t
Feature::getInt( const std::string& name, std::int64_t defaultValue ) const
{
    auto i = findAttrCI(_attrs, name);
    return i != _attrs.end()? i->second.getAsInt(defaultValue) : defaultValue;
}

bool
Feature::getBool( const std::string& name, bool defaultValue ) const
{
    auto i = findAttrCI(_attrs, name);
    return i != _attrs.end()? i->second.getAsBool(defaultValue) : defaultValue;
}

bool
Feature::isSet(const std::string& name) const
{
    auto i = findAttrCI(_attrs, name);
    return i != _attrs.end() ? i->second.getType() != ATTRTYPE_UNSPECIFIED : false;
}

bool
Feature::getWorldBound(const SpatialReference* srs,
                       osg::BoundingSphered&   out_bound) const
{
    const SpatialReference* srcSRS = getSRS();
    const Geometry* geom = getGeometry();
    if ( srs && srcSRS && geom )
    {
        osg::BoundingBoxd box;

        if (srcSRS->valid() && srs->valid())
        {
            if (srcSRS->isEquivalentTo(srs))
            {
                // Same SRS: expand directly without copying vertices into a staging buffer.
                ConstGeometryIterator iter(geom, false);
                while (iter.hasMore())
                {
                    const Geometry* g = iter.next();
                    expandWorldBox(srs, g->begin(), g->end(), box);
                }
            }
            else
            {
                // Batch-transform all vertices in one SRS call instead of per-vertex GeoPoint transforms.
                std::size_t totalVerts = 0;
                {
                    ConstGeometryIterator countIter(geom, false);
                    while (countIter.hasMore())
                        totalVerts += countIter.next()->size();
                }

                if (totalVerts > 0u)
                {
                    std::vector<osg::Vec3d> points;
                    points.reserve(totalVerts);
                    ConstGeometryIterator iter(geom, false);
                    while (iter.hasMore())
                    {
                        const Geometry* g = iter.next();
                        points.insert(points.end(), g->begin(), g->end());
                    }

                    if (srcSRS->transform(points, srs))
                    {
                        expandWorldBox(srs, points.begin(), points.end(), box);
                    }
                    else
                    {
                        // Batch transform may mutate `points` before failing, so re-iterate original geometry.
                        ConstGeometryIterator fallbackIter(geom, false);
                        while (fallbackIter.hasMore())
                        {
                            const Geometry* g = fallbackIter.next();
                            for (const auto& p : *g)
                            {
                                GeoPoint point(srcSRS, p, ALTMODE_ABSOLUTE);
                                GeoPoint srs_point;
                                if (point.transform(srs, srs_point))
                                {
                                    osg::Vec3d world;
                                    if (srs_point.toWorld(world))
                                        box.expandBy(world);
                                }
                            }
                        }
                    }
                }
            }
        }

        out_bound = osg::BoundingSphered(box);

        if ( out_bound.valid() && out_bound.radius() == 0.0 )
        {
            out_bound.radius() = 1.0;
        }
        return true;
    }
    return false;
}


bool
Feature::getWorldBoundingPolytope(const SpatialReference* srs,
                                  osg::Polytope&          out_polytope) const
{
    osg::BoundingSphered bs;
    if ( getWorldBound(srs, bs) && bs.valid() )
    {
        return getWorldBoundingPolytope( bs, srs, out_polytope );
    }
    return false;
}

bool Feature::getWorldBoundingPolytope( const osg::BoundingSphered& bs, const SpatialReference* srs, osg::Polytope& out_polytope )
{
    if ( bs.valid() )
    {
        out_polytope.getMaskStack().clear();
        out_polytope.clear();

        // add planes for the four sides of the BS. Normals point inwards.
        out_polytope.add( osg::Plane(osg::Vec3d( 1, 0,0), osg::Vec3d(-bs.radius(),0,0)) );
        out_polytope.add( osg::Plane(osg::Vec3d(-1, 0,0), osg::Vec3d( bs.radius(),0,0)) );
        out_polytope.add( osg::Plane(osg::Vec3d( 0, 1,0), osg::Vec3d(0, -bs.radius(),0)) );
        out_polytope.add( osg::Plane(osg::Vec3d( 0,-1,0), osg::Vec3d(0,  bs.radius(),0)) );

        // for a projected feature, we're done. For a geocentric one, transform the polytope
        // into world (ECEF) space.
        if ( srs->isGeographic() )
        {
            const Ellipsoid& e = srs->getEllipsoid();

            // add a bottom cap, unless the bounds are sufficiently large.
            double minRad = std::min(e.getRadiusPolar(), e.getRadiusEquator());
            double maxRad = std::max(e.getRadiusPolar(), e.getRadiusEquator());
            double zeroOffset = bs.center().length();
            if ( zeroOffset > minRad * 0.1 )
            {
                out_polytope.add( osg::Plane(osg::Vec3d(0,0,1), osg::Vec3d(0,0,-maxRad+zeroOffset)) );
            }
        }

        // transform the clipping planes ito ECEF space
        GeoPoint refPoint;
        refPoint.fromWorld( srs, bs.center() );

        osg::Matrix local2world;
        refPoint.createLocalToWorld( local2world );

        out_polytope.transform( local2world );

        return true;
    }
    return false;
}

GeoExtent
Feature::calculateExtent() const
{
    GeoExtent e(getSRS());
    ConstGeometryIterator gi(getGeometry(), false);
    while (gi.hasMore()) {
        const Geometry* part = gi.next();
        for (Geometry::const_iterator v = part->begin(); v != part->end(); ++v)
            e.expandToInclude(*v);
    }
    return e;
}

std::string
Feature::getGeoJSON(bool includeNulls) const
{
    std::string geometry = GeometryUtils::geometryToGeoJSON( getGeometry(), getSRS() );

    Json::Value root(Json::objectValue);
    root["type"] = "Feature";
    root["id"] = (double)getFID(); //TODO:  Update JSON to use unsigned longs

    Json::Reader reader;
    Json::Value geometryValue( Json::objectValue );
    if ( reader.parse( geometry, geometryValue ) )
    {
        root["geometry"] = geometryValue;
    }

    //Write out all the properties
    Json::Value props(Json::objectValue);

    for (auto& attr : getAttrs())
    {
        auto& value = attr.second;
        if (value.is<std::string>())
            props[attr.first] = value.get<std::string>();
        else if (value.is<double>())
            props[attr.first] = value.get<double>();
        else if (value.is<std::int64_t>())
            props[attr.first] = static_cast<int>(value.get<std::int64_t>());
        else if (value.is<bool>())
            props[attr.first] = value.get<bool>();
        else if (includeNulls)
            props[attr.first] = Json::nullValue;
    }

    root["properties"] = props;
    return Json::FastWriter().write( root );
}

std::string Feature::featuresToGeoJSON(const FeatureList& features, bool includeNulls)
{
    std::stringstream buf;

    buf << "{\"type\": \"FeatureCollection\", \"features\": [";


    auto last = features.end();
    last--;

    for (FeatureList::const_iterator i = features.begin(); i != features.end(); i++)
    {
        buf << i->get()->getGeoJSON(includeNulls);
        if (i != last)
        {
            buf << ",";
        }
    }

    buf << "]}";

    return buf.str();

}

void Feature::transform( const SpatialReference* srs )
{
    if (!getGeometry())
        return;

    if (!getSRS() || !srs)
        return;

    if (getSRS()->isEquivalentTo( srs ))
        return;

    // iterate over the feature geometry.
    GeometryIterator iter( getGeometry() );
    while( iter.hasMore() )
    {
        Geometry* geom = iter.next();
        getSRS()->transform( geom->asVector(), srs );
    }
    setSRS( srs );
}

void
Feature::splitAcrossAntimeridian()
{
    // If the feature is geodetic, try to split it across the dateline.
    if (getSRS() && getSRS()->isGeodetic() && getGeometry())
    {
        auto* split_geom = getGeometry()->splitAcrossAntimeridian();
        setGeometry(split_geom);
    }
}



std::string
osgEarth::evaluateExpression(const std::string& expr, Feature* feature, const FilterContext& context)
{
    OE_SOFT_ASSERT_AND_RETURN(feature, {});

    if (expr.empty())
        return {};

    // shortcut #1: old [attr]-style syntax
    if (expr.front() == '[' && expr.back() == ']')
    {
        return feature->getString(expr.substr(1, expr.size() - 2));
    }

    // shortcut #2: direct attribute access (don't fire up the script engine if not necessary)
    if (osgEarth::startsWith(expr, "feature.properties."))
    {
        static const std::string allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
        if (expr.find_first_not_of(allowed, 19) == std::string::npos)
        {
            return feature->getString(expr.substr(19));
        }
    }

    if (!context.session())
    {
        OE_WARN << LC << "An expression could not be resolved to its intended type: " << expr << std::endl;
        return {};
    }

    auto* engine = context.session()->getScriptEngine();
    OE_SOFT_ASSERT_AND_RETURN(engine, {});

    auto result = engine->run(expr, feature, &context);

    if (result.success())
        return result.asString();

    return {};
}

std::string
osgEarth::evaluateExpression(const std::string& expr, osg::ref_ptr<Feature> feature, const FilterContext& context)
{
    return evaluateExpression(expr, feature.get(), context);
}

