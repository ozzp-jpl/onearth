#!/usr/bin/env python3

#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

#
# Tests for mod_mrf_gdal
# Static MRFs are served by mod_mrf and by mod_mrf_gdal, the responses have to be identical
#

import os
import re
import sys
import unittest
import xmlrunner
from optparse import OptionParser
import shutil
import requests
from osgeo import gdal
from oe_test_utils import restart_apache, make_dir_tree

APACHE_CONFIG_DIR = "/etc/httpd/conf.d"
APACHE_ERROR_LOG = "/etc/httpd/logs/error_log"

START_SERVER = False

TEST_DATA_DIR = os.path.dirname(os.path.abspath(__file__))

# MRF header, relative to the test folder, and the data file extension
TEST_MRFS = [
    ('mapserver_test_data/test_imagery/test_static_jpg/test_static_jpg', '.pjg'),
    ('mapserver_test_data/test_imagery/snap_test_3a/snap_test_3a-2015001000000', '.pjg'),
    ('mapserver_test_data/test_imagery/test_zenjpeg_ZENJPEG/2012/test_zenjpeg_ZENJPEG-2012053000000', '.pjg'),
    ('convert_mrf_files/source_png_mrf/mrf_convert_src', '.ppg'),
]

APACHE_HEADER = """<IfModule !mrf_module>
   LoadModule mrf_module modules/mod_mrf.so
</IfModule>

<IfModule !mrf_gdal_module>
   LoadModule mrf_gdal_module modules/mod_mrf_gdal.so
</IfModule>

<IfModule !receive_module>
    LoadModule receive_module modules/mod_receive.so
</IfModule>

<Directory {root}>
    Require all granted
</Directory>

Alias /test_mod_mrf_gdal {root}
"""

APACHE_LAYER = """
<Directory {root}/mrf/{name}>
    MRF_ConfigurationFile {root}/mrf/{name}/layer.config
    MRF_RegExp {name}
</Directory>

<Directory {root}/gdal/{name}>
    MRF_GDAL_ConfigurationFile {root}/gdal/{name}/layer.config
    MRF_GDAL_RegExp {name}
</Directory>
"""

MOD_MRF_CONFIG = """Size {x} {y} 1 {bands}
PageSize {px} {py} 1 {bands}
SkippedLevels {skip}
ETagSeed abcde
IndexFile {mrf}.idx
DataFile {mrf}{ext}
{empty}
"""

MOD_MRF_GDAL_CONFIG = """MRF {mrf}.mrf
SkippedLevels {skip}
ETagSeed abcde
{empty}
"""

COMPARED_HEADERS = ('ETag', 'Content-Type', 'Content-Length',
                    'Access-Control-Allow-Origin', 'Access-Control-Expose-Headers')


class TestModMrfGdal(unittest.TestCase):
    @classmethod
    def setUpClass(self):
        self.root = '/build/test/ci_tests/tmp/mod_mrf_gdal_test'
        make_dir_tree(self.root, ignore_existing=True)
        empty_tile = os.path.join(self.root, 'empty.bin')
        with open(empty_tile, 'wb') as f:
            f.write(b'EMPTYTILE' * 10)

        apache_config = APACHE_HEADER.format(root=self.root)
        # (name, [(width, height) in tiles per served level, top first])
        self.layers = []
        for i, (mrf, ext) in enumerate(TEST_MRFS):
            mrf = os.path.join(TEST_DATA_DIR, mrf)
            ds = gdal.Open(mrf + '.mrf')
            band = ds.GetRasterBand(1)
            px, py = band.GetBlockSize()
            sizes = [(band.XSize, band.YSize)] + [
                (band.GetOverview(k).XSize, band.GetOverview(k).YSize)
                for k in range(band.GetOverviewCount())]
            levels = [((x + px - 1) // px, (y + py - 1) // py) for x, y in sizes][::-1]
            skip = 1 if len(levels) > 2 else 0
            name = 'layer{}'.format(i)
            values = {'x': ds.RasterXSize, 'y': ds.RasterYSize, 'bands': ds.RasterCount,
                      'px': px, 'py': py, 'skip': skip, 'mrf': mrf, 'ext': ext,
                      # Every other layer has an empty tile, the others return 404
                      'empty': 'EmptyTile ' + empty_tile if i % 2 else ''}
            for module, template in (('mrf', MOD_MRF_CONFIG), ('gdal', MOD_MRF_GDAL_CONFIG)):
                path = os.path.join(self.root, module, name)
                make_dir_tree(path, ignore_existing=True)
                with open(os.path.join(path, 'layer.config'), 'w') as f:
                    f.write(template.format(**values))
            apache_config += APACHE_LAYER.format(root=self.root, name=name)
            self.layers.append((name, levels[skip:]))

        self.apache_config_path = os.path.join(APACHE_CONFIG_DIR, 'test_mod_mrf_gdal.conf')
        with open(self.apache_config_path, 'w+') as f:
            f.write(apache_config)
        restart_apache()

    def compare(self, name, tile, headers=None):
        responses = [requests.get('http://localhost/test_mod_mrf_gdal/{}/{}/{}'.format(
            module, name, tile), headers=headers) for module in ('mrf', 'gdal')]
        ref, out = responses
        msg = 'mod_mrf_gdal differs from mod_mrf for {} {}'.format(name, tile)
        self.assertEqual(ref.status_code, out.status_code, msg)
        for h in COMPARED_HEADERS:
            self.assertEqual(ref.headers.get(h), out.headers.get(h), msg + ', header ' + h)
        if ref.status_code < 400:
            self.assertEqual(ref.content, out.content, msg)
        return ref

    def test_tiles_match_mod_mrf(self):
        served = 0
        for name, levels in self.layers:
            for l, (w, h) in enumerate(levels):
                step = max(1, (w * h) // 200)
                for k in range(0, w * h, step):
                    served += self.compare(name, '{}/{}/{}'.format(l, k // w, k % w)).status_code == 200
        self.assertGreater(served, 0, 'No tile was served')

    def test_out_of_bounds_match_mod_mrf(self):
        for name, levels in self.layers:
            for l, (w, h) in enumerate(levels):
                for tile in ('{}/{}/0'.format(l, h), '{}/0/{}'.format(l, w), '{}/-1/0'.format(l)):
                    self.assertGreaterEqual(self.compare(name, tile).status_code, 400)
            self.assertGreaterEqual(self.compare(name, '{}/0/0'.format(len(levels))).status_code, 400)
            # Malformed requests, only required to behave as mod_mrf does
            for tile in ('-1/0/0', 'x/0/0', '0/0'):
                self.compare(name, tile)

    def test_etag_match_mod_mrf(self):
        for name, levels in self.layers:
            etag = self.compare(name, '0/0/0').headers.get('ETag')
            self.assertIsNotNone(etag)
            self.assertEqual(
                self.compare(name, '0/0/0', {'If-None-Match': etag}).status_code, 304)

    @classmethod
    def tearDownClass(self):
        if not START_SERVER:
            os.remove(self.apache_config_path)
            shutil.rmtree(self.root)


class TestModMrfGdalCached(unittest.TestCase):
    """An MRF with a cached source: tiles are read from the source by GDAL on the
    first request, stored in the cache MRF and served from there afterwards."""

    @classmethod
    def setUpClass(self):
        self.root = '/build/test/ci_tests/tmp/mod_mrf_gdal_cached_test'
        make_dir_tree(self.root, ignore_existing=True)
        rgb_source = os.path.join(TEST_DATA_DIR, TEST_MRFS[0][0] + '.mrf')
        # One band, a cache with more bands and tiles past the raster edge is refused
        self.source = os.path.join(self.root, 'source.vrt')
        gdal.Translate(self.source, rgb_source, format='VRT', bandList=[1])
        group_source_file = os.path.join(
            TEST_DATA_DIR, TEST_MRFS[3][0] + '.mrf')
        self.group_source = os.path.join(self.root, 'group_source.vrt')
        gdal.Translate(self.group_source, group_source_file, format='VRT', bandList=[1])
        self.cache = os.path.join(self.root, 'cache')
        gdal.Translate(self.cache + '.mrf', self.source, format='MRF', creationOptions=[
            'COMPRESS=PNG', 'UNIFORM_SCALE=2', 'NOCOPY=true', 'CACHEDSOURCE=' + self.source])
        gdal.Translate(os.path.join(self.root, 'rgb.mrf'), rgb_source, format='MRF',
                       creationOptions=['COMPRESS=PNG', 'UNIFORM_SCALE=2', 'NOCOPY=true',
                                        'CACHEDSOURCE=' + rgb_source])
        ds = gdal.Open(self.cache + '.mrf')
        band = ds.GetRasterBand(1)
        px, py = band.GetBlockSize()
        self.level = band.GetOverviewCount()
        self.width = (band.XSize + px - 1) // px
        self.height = (band.YSize + py - 1) // py
        ds = None
        # httpd creates the index and data files of the cache
        os.chmod(self.root, 0o777)
        with open(os.path.join(self.root, 'layer.config'), 'w') as f:
            f.write('MRF {}.mrf\n'.format(self.cache))
        with open(os.path.join(self.root, 'rgb.config'), 'w') as f:
            f.write('MRF {}\n'.format(os.path.join(self.root, 'rgb.mrf')))

        self.extra_caches = {}
        extra_configs = [
            ('plain', []),
            ('debug', ['GDALConfig CPL_DEBUG ON']),
            ('fill_group_1', ['FillGroup 1']),
            ('fill_group_2', ['FillGroup 2']),
            ('fill_group_4', ['FillGroup 4']),
        ]
        for name, directives in extra_configs:
            path = os.path.join(self.root, name)
            make_dir_tree(path, ignore_existing=True)
            os.chmod(path, 0o777)
            cache = os.path.join(path, 'cache')
            gdal.Translate(cache + '.mrf', self.group_source, format='MRF', creationOptions=[
                'COMPRESS=PNG', 'UNIFORM_SCALE=2', 'NOCOPY=true',
                'CACHEDSOURCE=' + self.group_source])
            with open(os.path.join(path, 'layer.config'), 'w') as f:
                f.write('MRF {}.mrf\n'.format(cache))
                f.writelines('{}\n'.format(directive) for directive in directives)
            self.extra_caches[name] = cache
        group_ds = gdal.Open(self.extra_caches['fill_group_1'] + '.mrf')
        group_band = group_ds.GetRasterBand(1)
        group_px, group_py = group_band.GetBlockSize()
        self.group_level = group_band.GetOverviewCount()
        self.group_width = (group_band.XSize + group_px - 1) // group_px
        self.group_height = (group_band.YSize + group_py - 1) // group_py
        group_ds = None

        self.apache_config_path = os.path.join(APACHE_CONFIG_DIR, 'test_mod_mrf_gdal_cached.conf')
        with open(self.apache_config_path, 'w+') as f:
            apache_config = APACHE_HEADER.format(root=self.root).replace(
                '/test_mod_mrf_gdal ', '/test_mod_mrf_gdal_cached ') + """
<Directory {root}/cached>
    MRF_GDAL_ConfigurationFile {root}/layer.config
    MRF_GDAL_RegExp cached
</Directory>

<Directory {root}/rgb>
    MRF_GDAL_ConfigurationFile {root}/rgb.config
    MRF_GDAL_RegExp rgb
</Directory>
""".format(root=self.root)
            for name in self.extra_caches:
                apache_config += """
<Directory {root}/{name}>
    MRF_GDAL_ConfigurationFile {root}/{name}/layer.config
    MRF_GDAL_RegExp {name}
</Directory>
""".format(root=self.root, name=name)
            f.write(apache_config)
        make_dir_tree(os.path.join(self.root, 'cached'), ignore_existing=True)
        make_dir_tree(os.path.join(self.root, 'rgb'), ignore_existing=True)
        restart_apache()

    def get(self, tile):
        row, col = tile
        return requests.get('http://localhost/test_mod_mrf_gdal_cached/cached/{}/{}/{}'.format(
            self.level, row, col))

    def get_from(self, layer, tile, level=None):
        row, col = tile
        if level is None:
            level = self.level
        return requests.get(
            'http://localhost/test_mod_mrf_gdal_cached/{}/{}/{}/{}'.format(
                layer, level, row, col))

    @staticmethod
    def error_log_since(offset):
        with open(APACHE_ERROR_LOG, 'rb') as error_log:
            error_log.seek(offset)
            return error_log.read().decode('utf-8', errors='replace')

    @staticmethod
    def gdal_debug_lines(log):
        return [line for line in log.splitlines()
                if re.search(r'\b(?:GDAL|MRF|GTiff):', line)]

    def test_concurrent_fill_stores_each_tile_once(self):
        from concurrent.futures import ThreadPoolExecutor
        tiles = [(row, col) for row in range(min(self.height, 3))
                 for col in range(min(self.width, 4))]
        with ThreadPoolExecutor(32) as executor:
            cold = list(executor.map(self.get, tiles * 8))
        bodies = {}
        for tile, response in zip(tiles * 8, cold):
            self.assertEqual(response.status_code, 200, tile)
            self.assertEqual(response.headers['Content-Type'], 'image/png')
            self.assertEqual(bodies.setdefault(tile, response.content), response.content,
                             'Different responses for tile {}'.format(tile))
        # Every tile is appended to the cache data file once
        data_size = os.path.getsize(self.cache + '.ppg')
        self.assertEqual(data_size, sum(len(body) for body in bodies.values()))

        for tile in tiles:
            warm = self.get(tile)
            self.assertEqual(warm.status_code, 200)
            self.assertEqual(warm.content, bodies[tile])
        self.assertEqual(data_size, os.path.getsize(self.cache + '.ppg'))

        # The cached tiles hold the pixels of the source
        source = gdal.Open(self.source)
        for tile in tiles[:2]:
            gdal.FileFromMemBuffer('/vsimem/cached_tile.png', bodies[tile])
            served = gdal.Open('/vsimem/cached_tile.png')
            xsize, ysize = served.RasterXSize, served.RasterYSize
            expected = source.ReadRaster(tile[1] * xsize, tile[0] * ysize, xsize, ysize)
            self.assertEqual(served.ReadRaster(), expected)
            served = None
            gdal.Unlink('/vsimem/cached_tile.png')

    def test_fill_group_concurrent_cold_fills(self):
        from concurrent.futures import ThreadPoolExecutor

        self.assertGreaterEqual(self.group_width, 4)
        self.assertGreaterEqual(self.group_height, 4)
        tiles = [(row, col) for row in range(4) for col in range(4)]
        reference = {}
        for group in (2, 1, 4):
            cache = self.extra_caches['fill_group_{}'.format(group)]
            with ThreadPoolExecutor(32) as executor:
                cold = list(executor.map(
                    lambda tile: self.get_from(
                        'fill_group_{}'.format(group), tile, self.group_level),
                    tiles * 8))
            bodies = {}
            for tile, response in zip(tiles * 8, cold):
                self.assertEqual(response.status_code, 200, tile)
                self.assertEqual(response.headers['Content-Type'], 'image/png')
                expected = reference.setdefault(tile, response.content)
                self.assertEqual(response.content, expected, 'Different response for {}'.format(tile))
                bodies[tile] = response.content

            data_size = os.path.getsize(cache + '.ppg')
            self.assertEqual(data_size, sum(len(body) for body in bodies.values()))
            for tile in tiles:
                warm = self.get_from(
                    'fill_group_{}'.format(group), tile, self.group_level)
                self.assertEqual(warm.status_code, 200)
                self.assertEqual(warm.content, reference[tile])
            self.assertEqual(data_size, os.path.getsize(cache + '.ppg'))

    def test_gdal_config_reaches_fill_threads(self):
        plain_offset = os.path.getsize(APACHE_ERROR_LOG)
        plain = self.get_from('plain', (0, 0), self.group_level)
        self.assertEqual(plain.status_code, 200)
        plain_lines = self.gdal_debug_lines(self.error_log_since(plain_offset))
        self.assertFalse(plain_lines, 'GDAL debug output without GDALConfig: {}'.format(plain_lines))

        debug_offset = os.path.getsize(APACHE_ERROR_LOG)
        debug = self.get_from('debug', (0, 0), self.group_level)
        self.assertEqual(debug.status_code, 200)
        debug_lines = self.gdal_debug_lines(self.error_log_since(debug_offset))
        self.assertTrue(debug_lines, 'No GDAL debug output from the configured fill thread')

    def test_multiband_cache_with_clipped_tiles_is_refused(self):
        # The low resolution levels of this three band cache have tiles larger than the raster
        response = requests.get(
            'http://localhost/test_mod_mrf_gdal_cached/rgb/{}/0/0'.format(self.level))
        self.assertEqual(response.status_code, 500)
        self.assertFalse(os.path.exists(os.path.join(self.root, 'rgb.ppg')))

    def test_multiband_cache_with_clipped_tiles_is_refused(self):
        # The low resolution levels of this three band cache have tiles larger than the raster
        response = requests.get(
            'http://localhost/test_mod_mrf_gdal_cached/rgb/{}/0/0'.format(self.level))
        self.assertEqual(response.status_code, 500)
        self.assertFalse(os.path.exists(os.path.join(self.root, 'rgb.ppg')))

    @classmethod
    def tearDownClass(self):
        if not START_SERVER:
            os.remove(self.apache_config_path)
            shutil.rmtree(self.root)


if __name__ == '__main__':
    # Parse options before running tests
    parser = OptionParser()
    parser.add_option(
        '-o',
        '--output',
        action='store',
        type='string',
        dest='outfile',
        default='test_mod_mrf_gdal_results.xml',
        help='Specify XML output file (default is test_mod_mrf_gdal_results.xml'
    )

    parser.add_option(
        '-s',
        '--start_server',
        action='store_true',
        dest='start_server',
        help='Start server but do not clean up')
    (options, args) = parser.parse_args()

    START_SERVER = options.start_server

    # Have to delete the arguments as they confuse unittest
    del sys.argv[1:]

    with open(options.outfile, 'wb') as f:
        print('\nStoring test results in "{0}"'.format(options.outfile))
        unittest.main(testRunner=xmlrunner.XMLTestRunner(output=f))
