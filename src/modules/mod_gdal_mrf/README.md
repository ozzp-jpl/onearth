# mod_gdal_mrf

An Apache module that serves tiles from MRF files, using the GDAL MRF driver to read the structure of the MRF. It coexists with [mod_mrf](../mod_mrf/README.md) and is selected per layer.

The MRF header is opened once per process through GDAL. The raster size, page size and overview levels come from the GDAL dataset, so they are not repeated in the module configuration. A tile request `.../level/row/column` is mapped to an overview band and a block of that band, and the tile is returned exactly as it is stored in the MRF data file, without decoding.

Current scope: static MRFs and caching MRFs, with local index and data files. Data files read by range requests (`Redirect`), canned indexes and the `M` (third dimension) parameter are not supported yet. Band separate MRFs are refused. A caching MRF with more than one band is refused when any of its levels has a size that is not a multiple of the tile size, because GDAL does not initialize all of a pixel interleaved tile that extends past the raster. MVT MRFs cannot be opened by GDAL and have to be served by mod_mrf.

## Caching MRFs

An MRF whose header has a `<CachedSource><Source>` element is a cache: its index and data files start empty or missing. When the index record of a requested tile is still blank, the GDAL MRF driver reads the tile from the source, which can be anything GDAL opens, compresses it and appends it to the data file. The module then sends the stored bytes, as it does for every later request of that tile. No module configuration is needed, the header decides.

- Up to 8 fill threads per httpd process and cache are started on demand. Tiles in one `FillGroup`×`FillGroup` block are filled serially by the same thread, so they share what GDAL read from the source. Each thread opens the MRF and its source, since a GDAL dataset can't be shared between threads.
- A lock file, named as the index file with `.lock` appended, makes the threads and processes that serve the same cache store each tile once. Different tiles are read from the source at the same time, only the append to the data file is exclusive.
- httpd needs write access to the folder of the index and data files. GDAL sees the environment httpd is started with; `PassEnv` and `SetEnv` do not change the environment GDAL sees. Per-cache options can be set with `GDALConfig`. Options GDAL reads once per process, including `GDAL_CACHEMAX` and `CPL_VSIL_CURL_CACHE_SIZE`, have to be in that environment.
- A tile that is all NoData in the source is recorded as empty and gets the `EmptyTile` response.
- The tiles are whatever the compression of the cache MRF produces. For LERC tiles that mod_convert has to read, create the cache with `OPTIONS="V1:YES"`.
- The cache is never evicted or refreshed. Remove the index and data files while httpd is stopped to start over.
- Reading low resolution levels from a full resolution source is slow, those levels should be requested once after the cache is created.

## Build

Requires GDAL built with the MRF driver (`gdal-config` in the path), httpd, and [libahtse](https://github.com/lucianpls/libahtse). Copy `Makefile.lcl.example` to `Makefile.lcl`, adjust it, then `make && make install`.

## Apache directives

**GDAL_MRF_RegExp** _pattern_

Required, can be repeated. The module only handles requests that match one of the patterns.

**GDAL_MRF_ConfigurationFile** _file_

Required. The AHTSE style configuration file for this location, see below.

**GDAL_MRF_Indirect** _On|Off_

If on, the module only responds to internal subrequests.

## Configuration file directives

**MRF** _path_

Required. The MRF header file.

**IndexFile** _path_, **DataFile** _path_

Optional. By default the names are taken from the MRF header, or derived from the header file name the same way GDAL does. Not allowed for a caching MRF, since GDAL fills the files named by the header.

**SkippedLevels** _N_

Optional, defaults to 0. Number of levels at the top of the MRF pyramid that are not part of the tile matrix set, same as mod_mrf.

**FillGroup** _N_

Optional, defaults to 4. Positive integer tile-block width and height for cache-fill affinity. Tiles in the same `N`×`N` block at a level are filled serially by the same fill thread while that group has pending work, allowing GDAL to reuse that thread's source-read cache.

**GDALConfig** _KEY VALUE_

Optional and repeatable. Sets a GDAL thread-local config option in each cache fill thread before it opens any dataset; the option is reset when the thread exits. It has no effect for a static MRF. For a NISAR granule source, `GDALConfig NISAR_PREFETCH_GRID 3` merges the source chunks under a tile into one request (measured in us-west-2 on a GCOV granule: cold-tile median 125 ms → 27 ms at one client).

**ETagSeed** _value_

Optional. A base32 64-bit number used as the seed for ETag generation, same as mod_mrf.

**EmptyTile** _file_

Optional. The file sent when the requested tile is not present in the MRF. Without it such requests return HTTP 404.

## Example

```
<Directory /var/www/html/wmts/epsg4326/my_layer/default/250m>
    GDAL_MRF_ConfigurationFile /etc/onearth/config/my_layer.config
    GDAL_MRF_RegExp my_layer
</Directory>
```

```
MRF /data/my_layer/my_layer.mrf
SkippedLevels 1
EmptyTile /data/empty_tiles/transparent.png
```
