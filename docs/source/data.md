# Working with Imagery Data

osgEarth can load many different open standard data formats of imagery, elevation data, and vector features. Read on for tips on preparing your data to get the best results.

## Preparing your Data

osgEarth needs to chop the source data up into grids of "tiles" for display. You can usually load data directly from source with no pre-processing, but if the data is not optimized, it might be slow! So a little pre-processing is usually a good idea when using large datasets.

Load you data directly first. If it's fast enough, you are good to go! Otherwise, here are some tips to optimize your data for tiled access. There are two ways to approach it: optimizing a GeoTIFF, or building tilesets. We will also discuss how to combine a folder full of data into a single layer for use in osgEarth.

### Optimizing a GeoTIFF

GeoTIFF is the most common format for local imagery or elevation data. Here are some steps you can take to speed up osgEarth's access to GeoTIFFs.

#### Reproject your imagery

osgEarth will reproject your data on-the-fly if it does not have the necessary coordinate system. For instance, if you are trying to view a UTM image on a geodetic globe (epsg:4326), osgEarth needs to do that conversion on the fly -- but doing it offline beforehand will be faster.

You can use any tool you want to reproject your data such as GDAL, Global Mapper or ArcGIS.

For example, to reproject a UTM image to geodetic using ```gdal_warp```:
```
gdalwarp -t_srs epsg:4326 my_utm_image.tif my_wgs84_image.tif
```

#### Build internal tiles
Typically formats such as GeoTiff store their pixel data in scanlines. However, using a tiled dataset will be more efficient for osgEarth because of how it uses tiles internally.

To create a tiled GeoTiff using ```gdal_translate```, issue the following command:
```
gdal_translate -of GTiff -co TILED=YES input.tif output.tif
```

Take it a step further and use compression to save space. You can use internal JPEG compression if your data contains no transparency:
```
gdal_translate -of GTiff -co TILED=YES -co COMPRESS=JPG input.tif output.tif
```

#### Build overviews
Adding overviews (also called ''pyramids'' or ''rsets'') can sometimes increase the performance of a large data source in osgEarth. You can use the [gdaladdo](http://gdal.org/gdaladdo.html) utility to add overviews to a dataset:
```
gdaladdo -r average myimage.tif
```

### Building Imagery Tilesets
Pre-tiling your imagery can speed up load time dramatically, especially over the network. In fact, if you want to serve your data over the network, this is the only way!

**[osgearth_conv](osgearth_conv.md)** is a command-line conversion tool that comes with osgEarth. One useful application of the tool is tile up a large GeoTIFF (or other input) in a tiled format. Note: this approach only works with drivers that support writing (MBTiles, TMS).

To make a portable MBTiles file:
```
osgearth_conv --in driver GDALImage --in url myLargeFile.tif
              --out driver MBTilesImage --out filename myData.mbtiles
              --out format jpg
```

If you want to serve tiles from a web server, use TMS:
```
osgearth_conv --in driver GDALImage --in url myLargeData.tif
              --out driver TMSImage --out url myLargeData/tms.xml
              --out format jpg
```

That will yield a folder (called "myLargeData" in this case) that you can deploy on the web behind any standard web server like Apache.

**Tip:** The `jpg` format does NOT support transparency. If your data has an alpha channel, use `png` instead.

Just type ```osgearth_conv``` for a full list of options. The `--in` and `--out` options correspond directly to properties you would normally include in an Earth file.

### Loading a Directory of Files

Sometimes the data you have will consist of lots of individual files that make up a single dataset. DTED elevation data is a common example of this. Instead of loading each individual file into osgEarth as a separate layer, it is best to combine them into one "virtual" dataset.

Use the GDAL [``gdalbuildvrt``](https://gdal.org/programs/gdalbuildvrt.html) utility to create a VRT. A VRT is a "virtual format" that combines multiple files into a single data source.

Say you have a folder full of ".dt1" files. You can create a single layer like so:
```
gdalbuildvrt output.vrt *.dt1
```
Now you can just load ``output.vrt`` directly in osgEarth, like so:
```
<GDALElevation name="My DTED data">
    <url>output.vrt</url>
    <vdatum>egm96</vdatum>
</GDALElevation>
```

# Working with Vector Features

## Building a Spatial Index
Large vector feature datasets (e.g., shapefiles) will benefit greatly from a spatial index. Using the ```ogrinfo``` tool (included with GDAL/OGR binary distributions) you can create a spatial index for your vector data like so:

```
ogrinfo -sql "CREATE SPATIAL INDEX ON myfile" myfile.shp
```

For shapefiles, this will generate a ".qix" file that contains the spatial index information.

## Tiling Feature Data
If you want to stream feature tiles from a web server, you need to tile it. You also have the option of creating multiple levels of detail and applying simplification.

The canonical way to do this is to use the Mapnik Vector Tiles (MVT) format. The GDAL `ogr2ogr` tool will help you convert local data (like an ESRI Shapefile) into MVT format. For example:
```
ogr2ogr -of MVT tiled_data_folder input.shp -dsco MINZOOM=0 -dsco MAXZOOM=12
```
This will generate a hierarchy of folders, one for each level of detail from 0 to 12.

Please refer to the [GDAL MVT documentation](https://gdal.org/en/stable/drivers/vector/mvt.html) for more options and tips.

## Reading Tiled Features
Once you have tiled you data in MVT format (see above), you can access it with the osgEarth `XYZFeatureSource` layer, either locally or streaming from a web server. Here is an example:

```xml
    <xyzfeatures name="tiled-data">
        <url>https://server/tiled_data_folder/{z}/{x}/{y}.pbf</url>
        <min_level>0</min_level>
        <max_level>10</max_level>
        <format>pbf</format>
        <profile>spherical-mercator</profile>
    </xyzfeatures>
    
    <featureimage name="Features">
        <features>tiled-data</features>
        <styles>
            <style type="text/css">
                default {
                    fill: #ffff00;
                    stroke: #1f1f1f;
                }
            </style>
        </styles>
    </featureimage>
```


## Where to Find Data

Help us add useful sources of freely available data to this list. Always check on attribution and distribution requirements from the provider when using 3rd party data!

**Raster data**

- [ReadyMap.org](https://www.pelicanmapping.com/home-1/readymap) - 15m imagery, 90m elevation, and street tiles for osgEarth developers. Free for development and demo purposes only.
- [USGS National Map](http://nationalmap.gov/viewer.html) - Elevation, orthoimagery, hydrography, geographic names, boundaries, transportation, structures, and land cover products for the US.
- [NASA BlueMarble](http://visibleearth.nasa.gov/view_cat.php?categoryID=1484) - NASA's whole-earth imagery (including topography and bathymetry maps)
- [Natural Earth](http://www.naturalearthdata.com/) - Free vector and raster map data at various scales

**Elevation data**

- [CGIAR](http://srtm.csi.cgiar.org/) - World 90m elevation data derived from SRTM and ETOPO (CGIAR European mirror)
- [GEBCO](http://www.gebco.net/) - General Bathymetry Chart of the Oceans

**Feature data**

- [OpenStreetMap](http://openstreetmap.org/) - Worldwide, community-sources street and land use data (vectors and rasterized tiles)
- [Natural Earth](http://www.naturalearthdata.com/) - Free vector and raster map data at various scales

## Gaussian splats in glTF and 3D Tiles

Open a standalone splat model with `osgearth_imgui model.gltf` or `osgearth_viewer model.glb`.
The glTF plugin renders point primitives that declare `KHR_gaussian_splatting`. It reads
the ellipse scale, rotation, opacity and spherical harmonics through degree 3. Other
primitives in the same scene continue to use their glTF materials.

A `ThreeDTiles` layer streams splat content through the same plugin. Run
`osgearth_imgui tests/gaussian-splats.earth` to open the public demo at Esri's Redlands campus.
The Viewpoints panel also offers Alcatraz Island (VCTO Labs), Boston (Bluesky International),
and Notre-Dame in Mantes-la-Jolie (Esri France and SDIS 78).
For a tileset in Cesium ion, use a `CesiumIon3DTiles` layer with its `asset_id` and set
`OSGEARTH_CESIUMION_KEY`. SPZ-compressed content requires libspz at build time.
The vcpkg manifest includes it.

Open **Tools → Rendering → Gaussian splats** to change the footprint, opacity or maximum
spherical harmonic degree while moving the camera. Degree 0 shows the diffuse component.
For a tiled layer, the SSE control in **Tools → Layers** also controls refinement.

Applications can set the following OSG uniforms with `osg::StateAttribute::OVERRIDE` on
the camera, layer or model root. The settings also apply to subsequently loaded tiles.

| Uniform | Type | Range | Default |
| --- | --- | --- | --- |
| `oe_splat_scale` | float | 0 to 2 | 1 |
| `oe_splat_opacity` | float | 0 to 1 | 1 |
| `oe_splat_maxDegree` | int | 0 to 3 | 3 |

The renderer projects each ellipsoid to a three-sigma ellipse, depth-tests it against
opaque geometry, and blends it back to front. It sorts splats by camera distance within
each primitive and uses OSG's transparent drawable order between primitives. In continuous
views, large primitives keep drawing their last completed order while a background worker
sorts for the moving camera. When the camera stops, the order converges to that exact view.
The first draw, on-demand views and primitives drawn at multiple placements in the same
frame sort synchronously. Intersecting tiles or overlapping instances can show blending
artifacts at their boundaries.
