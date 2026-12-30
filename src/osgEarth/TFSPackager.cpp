/* osgEarth
* Copyright 2025 Pelican Mapping
* MIT License
*/
#include <osgEarth/TFSPackager>
#include <osgEarth/FileUtils>
#include <osgEarth/TFS>
#include <osgDB/FileUtils>

#define LC "[TFSPackager] "

using namespace osgEarth;
using namespace osgEarth::Contrib;

/******************************************************************************************/

namespace
{
    class FeatureTileVisitor;

    typedef std::list< osgEarth::FeatureID > FeatureIDList;

    class FeatureTile : public osg::Referenced
    {
    public:
        FeatureTile( const TileKey& key ):
          _key( key ),
              _isSplit( false )
          {        
          }

          GeoExtent getExtent() const
          {
              return _key.getExtent();
          }

          const TileKey& getKey() const
          {
              return _key;
          }

          bool getIsSplit() const { return _isSplit;}

          void split()
          {
              if (!_isSplit)
              {
                  for (unsigned int i = 0; i < 4; ++i)
                  {  
                      _children[i] = new FeatureTile(_key.createChildKey( i ) );
                  }
                  _isSplit = true;
              }
          }

          void accept( FeatureTileVisitor* v);

          void traverse( FeatureTileVisitor* v )
          {
              if (_isSplit)
              {
                  for (unsigned int i = 0; i < 4; ++i)
                  {
                      _children[i]->accept( v );
                  }
              }
          }

          FeatureIDList& getFeatures()
          {
              return _features;
          }


    private:    
        FeatureIDList _features;
        TileKey _key;   
        osg::ref_ptr<FeatureTile> _children[4];
        bool _isSplit;
    };

    class FeatureTileVisitor : public osg::Referenced
    {
    public:
        virtual void traverse(FeatureTile* tile)
        {
            tile->traverse( this );
        }
    };

    void FeatureTile::accept(FeatureTileVisitor* v)
    {    
        v->traverse( this );
    }

    /******************************************************************************************/

    class AddFeatureVisitor : public FeatureTileVisitor
    {
    public:
        AddFeatureVisitor( Feature* feature, int maxFeatures, int firstLevel, int maxLevel,
              CropFilter::Method cropMethod, const FeatureProfile* featureProfile):
          _feature( feature ),
              _maxFeatures( maxFeatures ),      
              _maxLevel( maxLevel ),
              _firstLevel( firstLevel ),
              _added(false),
              _numAdded( 0 ),
              _levelAdded(-1),
              _cropMethod( cropMethod ),
              _featureProfile( featureProfile )
          {

          }

          virtual void traverse( FeatureTile* tile)
          {        
              if (_added && _cropMethod != CropFilter::METHOD_CROP_TO_EXTENT) return;
              if (!_feature.valid() || !_feature->getSRS() || !_feature->getGeometry()) return;

              bool traverse = true;

              GeoExtent featureExtent(_feature->getSRS(), _feature->getGeometry()->getBounds());

              bool valid = false;
              // It's a single point, so we do a contains check instead of an intersection check b/c the bounds really aren't valid.
              if (featureExtent.width() == 0 && featureExtent.height() == 0)
              {                            
                  valid = tile->getExtent().contains( featureExtent.xMin(), featureExtent.yMin());
              }
              else
              {
                  // Do a normal intersection check
                  valid = featureExtent.intersects( tile->getExtent());
              }

              if (valid)
              {
                  //If the node contains the feature, and it doesn't contain the max number of features add it.  If it's already full then 
                  //split it.
                  if (tile->getKey().getLevelOfDetail() >= (unsigned int)_firstLevel && 
                      (tile->getFeatures().size() < (unsigned int)_maxFeatures || tile->getKey().getLevelOfDetail() == _maxLevel || tile->getKey().getLevelOfDetail() == _levelAdded))
                  {
                      if (_levelAdded < 0 || _levelAdded == tile->getKey().getLevelOfDetail())
                      {
                          osg::ref_ptr< Feature > clone = new Feature(*_feature);
                          FeatureList features;
                          features.push_back( clone );

                          CropFilter cropFilter(_cropMethod);
                          FilterContext context;
                          context.setFeatureProfile(_featureProfile.get());
                          context.setWorkingExtent(tile->getExtent());
                          cropFilter.push( features, context );


                          if (!features.empty() && clone->getGeometry() && clone->getGeometry()->isValid())
                          {
                              //tile->getFeatures().push_back( clone );
                              tile->getFeatures().push_back( clone->getFID() );
                              _added = true;
                              _levelAdded = tile->getKey().getLevelOfDetail();
                              _numAdded++;                   
                              traverse = false;
                          }
                      }

                      if (traverse || _cropMethod == CropFilter::METHOD_CROP_TO_EXTENT)
                      {
                          tile->traverse( this );
                      }
                  }
                  else
                  {   
                      tile->split();
                      tile->traverse( this );
                  }

              }          
          }

          int _levelAdded;

          bool _added;
          int _maxFeatures;
          int _firstLevel;
          int _maxLevel;
          int _numAdded;

          CropFilter::Method _cropMethod;

          osg::ref_ptr< const FeatureProfile > _featureProfile;

          osg::ref_ptr< Feature > _feature;
    };


    /******************************************************************************************/
    class WriteFeaturesVisitor : public FeatureTileVisitor
    {
    public:
        WriteFeaturesVisitor(FeatureSource* features, const std::string& dest,
              CropFilter::Method cropMethod, const SpatialReference* srs,
              const FeatureProfile* featureProfile):
          _dest( dest ),
              _features( features ),
              _cropMethod( cropMethod ),
              _srs( srs ),
              _featureProfile( featureProfile )
          {

          }

          virtual void traverse( FeatureTile* tile)
          {
              if (tile->getFeatures().size() > 0)
              {                 
                  //Actually load up the features
                  FeatureList features;
                  for (FeatureIDList::const_iterator i = tile->getFeatures().begin(); i != tile->getFeatures().end(); i++)
                  {
                      Feature* f = _features->getFeature( *i );                  

                      if (f)
                      {
                          //Reproject the feature to the dest SRS if it's not already
                          if (!f->getSRS()->isEquivalentTo( _srs.get() ) )
                          {
                              f->transform( _srs.get() );
                          }
                          features.push_back( f );
                      }
                      else
                      {
                          OE_NOTICE << "couldn't get feature " << *i << std::endl;
                      }
                  }

                  //Need to do the cropping again since these are brand new features coming from the feature source.
                  CropFilter cropFilter(_cropMethod);
                  FilterContext context;
                  context.setFeatureProfile(_featureProfile.get());
                  context.setWorkingExtent(tile->getExtent());
                  cropFilter.push( features, context );

                  std::string contents = Feature::featuresToGeoJSON( features );
                  std::stringstream buf;
                  int x =  tile->getKey().getTileX();
                  unsigned int numRows, numCols;
                  tile->getKey().getProfile()->getNumTiles(tile->getKey().getLevelOfDetail(), numCols, numRows);
                  int y  = numRows - tile->getKey().getTileY() - 1;

                  buf << _dest << "/" << tile->getKey().getLevelOfDetail() << "/" << x << "/" << y << ".json";
                  std::string filename = buf.str();
                  //OE_NOTICE << "Writing " << features.size() << " features to " << filename << std::endl;

                  if ( !osgDB::fileExists( osgDB::getFilePath(filename) ) )
                      osgEarth::makeDirectoryForFile( filename );


                  std::fstream output( filename.c_str(), std::ios_base::out );
                  if ( output.is_open() )
                  {
                      output << contents;
                      output.flush();
                      output.close();                
                  }            
              }
              tile->traverse( this );        
          }

          osg::ref_ptr< FeatureSource > _features;
          std::string _dest;      
          CropFilter::Method _cropMethod;
          osg::ref_ptr< const SpatialReference > _srs;
          osg::ref_ptr< const FeatureProfile > _featureProfile;
    };
}


/******************************************************************************************/

TFSPackager::TFSPackager():
_firstLevel( 0 ),
    _maxLevel( 10 ),
    _maxFeatures( 300 ),
    _method( CropFilter::METHOD_CENTROID )
{
}

void
TFSPackager::package( FeatureSource* features, const std::string& destination, const std::string& layername, const std::string& description )
{   
    if (!_destSRSString.empty())
    {
        _srs = SpatialReference::create( _destSRSString );
    }

    //Get the destination SRS from the feature source if it's not already set
    if (!_srs.valid())
    {
        _srs = features->getFeatureProfile()->getSRS();
    }
	
    //Get the extent of the dataset, or use the custom extent value
    GeoExtent srsExtent = _customExtent;
    if (!srsExtent.isValid())
        srsExtent = features->getFeatureProfile()->getExtent();

    //Transform to lat/lon extents
    GeoExtent extent = srsExtent.transform( _srs.get() );

    osg::ref_ptr< const FeatureProfile > featureProfile = new FeatureProfile(extent);

    osg::ref_ptr< const osgEarth::Profile > profile = osgEarth::Profile::create(extent.getSRS(), extent.xMin(), extent.yMin(), extent.xMax(), extent.yMax(), 1, 1);


    TileKey rootKey = TileKey(0, 0, 0, profile.get() );    


    osg::ref_ptr< FeatureTile > root = new FeatureTile( rootKey );
    //Loop through all the features and try to insert them into the quadtree
    osg::ref_ptr< FeatureCursor > cursor = features->createFeatureCursor(_query); // TODO: progress.
    int added = 0;
    int failed = 0;
    int skipped = 0;
    int highestLevel = 0;

    while (cursor.valid() && cursor->hasMore())
    {        
        osg::ref_ptr< Feature > feature = cursor->nextFeature();

        //Reproject the feature to the dest SRS if it's not already
        if (!feature->getSRS()->isEquivalentTo( _srs.get() ) )
        {
            feature->transform( _srs.get() );
        }

        if (feature->getGeometry() && feature->getGeometry()->getBounds().valid() && feature->getGeometry()->isValid())
        {

            AddFeatureVisitor v(feature.get(), _maxFeatures, _firstLevel, _maxLevel, _method, featureProfile.get());
            root->accept( &v );
            if (!v._added)
            {
                OE_NOTICE << "Failed to add feature " << feature->getFID() << std::endl;
                failed++;
            }
            else
            {                
                if (highestLevel < v._levelAdded)
                {
                    highestLevel = v._levelAdded;
                }
                added++;
            }   
        }
        else
        {
            OE_NOTICE << "Skipping feature " << feature->getFID() << " with null or invalid geometry" << std::endl;
            skipped++;
        }
    }   
    OE_NOTICE << "Added=" << added << " Skipped=" << skipped << " Failed=" << failed << std::endl;

#if 1
    // Print the width of tiles at each level
    for (int i = 0; i <= highestLevel; ++i)
    {
        TileKey tileKey(i, 0, 0, profile.get());
        GeoExtent tileExtent = tileKey.getExtent();
        OE_NOTICE << "Level " << i << " tile size: " << tileExtent.width() << std::endl;
    }
#endif

    WriteFeaturesVisitor write(features, destination, _method, _srs.get(), featureProfile.get());
    root->accept( &write );

    //Write out the meta doc
    TFS::Layer layer;
    layer.setTitle( layername );
    layer.setAbstract( description );
    layer.setFirstLevel( _firstLevel );
    layer.setMaxLevel( highestLevel );
    layer.setExtent( profile->getExtent() );
    layer.setSRS( _srs.get() );
    TFS::ReaderWriter::write( layer, osgDB::concatPaths( destination, "tfs.xml"));

}

