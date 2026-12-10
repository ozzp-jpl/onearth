/*
* An AHTSE module that serves tiles from an MRF opened with the GDAL MRF driver
*
* GDAL reads the MRF header and provides the raster structure. A tile request is
* translated to an overview band and a block of that band, and the stored tile
* bytes are returned unchanged from the index and data files.
*/

#include <ahtse.h>

#include <gdal.h>
#include <cpl_conv.h>
#include <cpl_minixml.h>
#include <cpl_string.h>

#include <http_log.h>
#include <http_request.h>

#include <atomic>
#include <cerrno>
#include <cctype>
#include <climits>
#include <condition_variable>
#include <deque>
#include <cstring>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <endian.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace std;
NS_AHTSE_USE
NS_ICD_USE

struct gdal_config_option {
    const char *key;
    const char *value;
};

struct gdal_mrf_conf {
    // array of guard regexp, one of them has to match
    apr_array_header_t *arr_rxp;

    // The MRF header file, opened by GDAL
    char *mrf;

    // Optional, override the file names from the MRF header
    char *idx;
    char *data;

    // Levels skipped at the top of the pyramid
    int skip;
    int fill_group;

    apr_array_header_t *gdal_config;

    apr_uint64_t seed;
    empty_conf_t missing;

    // If set, only secondary requests are allowed
    int indirect;
};

// One resolution of the MRF, as a GDAL band: the base band or one of its overviews
struct level_t {
    // In blocks
    apr_uint64_t w, h;
    // Index record number of the first block of this level
    apr_uint64_t first;
};

// The structure of an opened MRF, shared by all the threads of a process
struct mrf_layout {
    // levels[0] is the base band, levels[i] is GetOverview(i - 1)
    vector<level_t> levels;
    apr_uint64_t zsize;
    string mrf_name, idx_name, data_name;
    atomic<int> idx_fd, data_fd;
    string error;

    // Only for an MRF with a cached source, the index and data files are a cache.
    // Threads of this module fill it, since a GDAL dataset is not thread safe and GDAL
    // shares the source dataset between the datasets opened by the same thread.
    // Each one has two datasets of the MRF: fetch_ds only reads the source, store_ds also
    // appends to the cache. The slow read from the source is then done without holding
    // the lock that the append needs, and the two share the source dataset. Tiles in a
    // FillGroup block are routed to the same slot while it has pending work.
    struct filler {
        GDALDatasetH fetch_ds, store_ds;
        int lock_fd;
    };
    struct fill_group_key {
        size_t level;
        int x, y;

        bool operator<(const fill_group_key &other) const {
            if (level != other.level)
                return level < other.level;
            if (x != other.x)
                return x < other.x;
            return y < other.y;
        }
    };
    // A tile to fill, which the request thread waits for
    struct fill_job {
        size_t level;
        int xblk, yblk;
        fill_group_key group;
        apr_off_t tidx_offset;
        range_t index;
        const char *message;
        string gdal_error;
        bool done;
    };
    struct filler_slot {
        deque<fill_job *> jobs;
        bool busy;
        map<fill_group_key, int> pending;
        condition_variable cv;
        thread worker;

        filler_slot() : busy(false) {}
    };
    bool cached;
    int fill_group_size;
    vector<pair<string, string>> gdal_config;
    string lock_name;
    mutex fill_mx, files_mx;
    condition_variable done_cv;
    vector<unique_ptr<filler_slot>> fill_slots;
    map<fill_group_key, size_t> home;
    bool stop;
    // Bytes of one decoded block, for the buffer GDAL reads into
    size_t block_bytes;

    mrf_layout() : zsize(1), idx_fd(-1), data_fd(-1), cached(false), fill_group_size(4),
        stop(false), block_bytes(0) {}
    ~mrf_layout() {
        {
            lock_guard<mutex> lock(fill_mx);
            stop = true;
        }
        for (auto &slot : fill_slots)
            slot->cv.notify_all();
        for (auto &slot : fill_slots)
            if (slot->worker.joinable())
                slot->worker.join();
        if (idx_fd >= 0) close(idx_fd);
        if (data_fd >= 0) close(data_fd);
    }

    static void close_filler(filler &f) {
        if (f.fetch_ds) GDALClose(f.fetch_ds);
        if (f.store_ds) GDALClose(f.store_ds);
        if (f.lock_fd >= 0) close(f.lock_fd);
        f.fetch_ds = f.store_ds = nullptr;
        f.lock_fd = -1;
    }

    // The cache files are created by GDAL on the first fill
    void open_files() {
        lock_guard<mutex> lock(files_mx);
        if (idx_fd < 0)
            idx_fd = open(idx_name.c_str(), O_RDONLY | O_CLOEXEC);
        if (data_fd < 0)
            data_fd = open(data_name.c_str(), O_RDONLY | O_CLOEXEC);
    }
};

// Threads filling the cache, per cached MRF and process. Each one opens the cached source.
#define MAX_FILLERS 8

extern module AP_MODULE_DECLARE_DATA gdal_mrf_module;

#if defined(APLOG_USE_MODULE)
APLOG_USE_MODULE(gdal_mrf);
#endif

static void *create_dir_config(apr_pool_t *p, char *dummy) {
    auto *c = static_cast<gdal_mrf_conf *>(apr_pcalloc(p, sizeof(gdal_mrf_conf)));
    c->fill_group = 4;
    c->gdal_config = apr_array_make(p, 0, sizeof(gdal_config_option));
    return c;
}

//
// Unique directives:
// MRF : The MRF header file, required
// IndexFile, DataFile : Optional, override the names from the MRF header
// SkippedLevels, ETagSeed, EmptyTile : Same as mod_mrf
// The raster size, page size and levels are read from the MRF by GDAL
//
struct gdal_config_parse_context {
    apr_pool_t *pool;
    apr_array_header_t *options;
    const char *error;
};

static int parse_gdal_config(void *baton, const char *key, const char *value) {
    if (!EQUAL(key, "GDALConfig"))
        return 1;

    auto *context = static_cast<gdal_config_parse_context *>(baton);
    if (!value) {
        context->error = "GDALConfig needs a key and a value";
        return 0;
    }
    const char *key_start = value;
    while (*key_start && isspace(static_cast<unsigned char>(*key_start)))
        key_start++;
    const char *key_end = key_start;
    while (*key_end && !isspace(static_cast<unsigned char>(*key_end)))
        key_end++;
    const char *value_start = key_end;
    while (*value_start && isspace(static_cast<unsigned char>(*value_start)))
        value_start++;
    const char *value_end = value + strlen(value);
    while (value_end > value_start && isspace(static_cast<unsigned char>(value_end[-1])))
        value_end--;
    if (key_start == key_end || value_start == value_end) {
        context->error = "GDALConfig needs a key and a value";
        return 0;
    }

    auto *option = static_cast<gdal_config_option *>(apr_array_push(context->options));
    option->key = apr_pstrndup(context->pool, key_start, key_end - key_start);
    option->value = apr_pstrndup(context->pool, value_start, value_end - value_start);
    return 1;
}

static const char *file_set(cmd_parms *cmd, void *dconf, const char *arg)
{
    ap_assert(sizeof(apr_off_t) == 8);
    gdal_mrf_conf *c = (gdal_mrf_conf *)dconf;
    const char *err_message, *line;

    apr_table_t *kvp = readAHTSEConfig(cmd->temp_pool, arg, &err_message);
    if (NULL == kvp)
        return err_message;

    line = apr_table_get(kvp, "MRF");
    if (!line || !strlen(line))
        return "MRF directive is mandatory";
    c->mrf = apr_pstrdup(cmd->pool, line);

    if ((line = apr_table_get(kvp, "IndexFile")))
        c->idx = apr_pstrdup(cmd->pool, line);
    if ((line = apr_table_get(kvp, "DataFile")))
        c->data = apr_pstrdup(cmd->pool, line);

    if ((line = apr_table_get(kvp, "SkippedLevels")))
        c->skip = int(apr_atoi64(line));
    if (c->skip < 0)
        return "Invalid SkippedLevels value";

    if ((line = apr_table_get(kvp, "FillGroup"))) {
        char *end = nullptr;
        errno = 0;
        long value = strtol(line, &end, 10);
        while (end && isspace(static_cast<unsigned char>(*end)))
            end++;
        if (errno || end == line || !end || *end || value < 1 || value > INT_MAX)
            return "Invalid FillGroup value";
        c->fill_group = static_cast<int>(value);
    }

    c->gdal_config = apr_array_make(cmd->pool, 0, sizeof(gdal_config_option));
    gdal_config_parse_context config_context = { cmd->pool, c->gdal_config, nullptr };
    apr_table_do(parse_gdal_config, &config_context, kvp, nullptr);
    if (config_context.error)
        return config_context.error;

    if ((line = apr_table_get(kvp, "ETagSeed"))) {
        int flag;
        c->seed = base32decode(line, &flag);
    }
    // The empty tile etag has the flag set
    tobase32(c->seed, c->missing.eTag, 1);

    // If an empty tile is not provided, sendEmptyTile results in a 404 error
    line = apr_table_get(kvp, "EmptyTile");
    if (line && strlen(line) && (err_message = readFile(
        cmd->pool, c->missing.data, line)))
        return err_message;

    return NULL;
}

// Default data file extension by MRF compression, as used by the GDAL MRF driver
static const char *data_ext(const char *comp) {
    static const char *const table[][2] = {
        {"PNG", ".ppg"}, {"PPNG", ".ppg"}, {"JPEG", ".pjg"}, {"JPNG", ".pjp"},
        {"NONE", ".til"}, {"DEFLATE", ".pzp"}, {"TIF", ".ptf"}, {"LERC", ".lrc"},
        {"ZSTD", ".pzs"}, {"QB3", ".pq3"}
    };
    for (auto &entry : table)
        if (comp && EQUAL(comp, entry[0]))
            return entry[1];
    return nullptr;
}

// A file name from the MRF header, resolved the way the GDAL MRF driver does it:
// only a plain name, or one that starts with dots and a slash, is relative to the header.
// If it is not in the header, the header name with the last characters replaced by ext
static string header_fname(CPLXMLNode *raster, const char *token,
    const string &mrf, const char *ext)
{
    string fn(CPLGetXMLValue(raster, token, ""));
    if (fn.empty()) {
        if (!ext)
            return fn;
        size_t extlen = strlen(ext);
        if (mrf.size() < extlen)
            return ext;
        return mrf.substr(0, mrf.size() - extlen) + ext;
    }
    size_t slash = fn.find_first_of("\\/");
    if (0 == slash || (2 == slash && ':' == fn[1])
        || (slash != string::npos && slash != fn.find_first_not_of('.'))
        || mrf.find_first_of("\\/") == string::npos)
        return fn;
    return mrf.substr(0, mrf.find_last_of("\\/") + 1) + fn;
}

// With caching the MRF driver stores what it reads from a cached source, otherwise it
// reads the source on every request and stores nothing
static GDALDatasetH open_mrf(const char *mrf, bool caching = true) {
    const char *const drivers[] = { "MRF", nullptr };
    CPLSetThreadLocalConfigOption("MRF_ENABLE_CACHING", caching ? "YES" : "NO");
    GDALDatasetH ds = GDALOpenEx(mrf, GDAL_OF_RASTER | GDAL_OF_READONLY,
        drivers, nullptr, nullptr);
    CPLSetThreadLocalConfigOption("MRF_ENABLE_CACHING", nullptr);
    return ds;
}

// Uses GDAL to read the structure of the MRF, then opens the index and data files
static shared_ptr<mrf_layout> load_layout(const gdal_mrf_conf *cfg) {
    static once_flag registered;
    call_once(registered, GDALAllRegister);

    auto layout = make_shared<mrf_layout>();
    layout->fill_group_size = cfg->fill_group;
    if (cfg->gdal_config) {
        auto *options = reinterpret_cast<gdal_config_option *>(cfg->gdal_config->elts);
        for (int i = 0; i < cfg->gdal_config->nelts; i++)
            layout->gdal_config.emplace_back(options[i].key, options[i].value);
    }
    GDALDatasetH ds = open_mrf(cfg->mrf);
    if (!ds) {
        layout->error = string("GDAL can't open ") + cfg->mrf + " as MRF: "
            + CPLGetLastErrorMsg();
        return layout;
    }

    GDALRasterBandH band = GDALGetRasterBand(ds, 1);
    const char *zsize = GDALGetMetadataItem(ds, "ZSIZE", "IMAGE_STRUCTURE");
    if (zsize && atoi(zsize) > 1)
        layout->zsize = atoi(zsize);
    string comp(CPLSPrintf("%s", GDALGetMetadataItem(ds, "COMPRESSION", "IMAGE_STRUCTURE")
        ? GDALGetMetadataItem(ds, "COMPRESSION", "IMAGE_STRUCTURE") : ""));

    // The index of a band separate MRF has a record per band, which has no tile request
    const char *interleave = GDALGetMetadataItem(ds, "INTERLEAVE", "IMAGE_STRUCTURE");
    if (GDALGetRasterCount(ds) > 1 && interleave && EQUAL(interleave, "BAND")) {
        layout->error = string("Band separate MRF is not supported, ") + cfg->mrf;
        GDALClose(ds);
        return layout;
    }

    // A level with tiles that extend past the raster
    bool clipped = false;
    apr_uint64_t first = 0;
    int n_levels = band ? 1 + GDALGetOverviewCount(band) : 0;
    for (int i = 0; i < n_levels; i++) {
        GDALRasterBandH b = i ? GDALGetOverview(band, i - 1) : band;
        int bx = 0, by = 0;
        if (b)
            GDALGetBlockSize(b, &bx, &by);
        if (!b || bx <= 0 || by <= 0) {
            layout->error = string("Can't get the block size of ") + cfg->mrf;
            break;
        }
        if (GDALGetRasterBandXSize(b) % bx || GDALGetRasterBandYSize(b) % by)
            clipped = true;
        level_t level;
        level.w = (GDALGetRasterBandXSize(b) + bx - 1) / bx;
        level.h = (GDALGetRasterBandYSize(b) + by - 1) / by;
        level.first = first;
        first += layout->zsize * level.w * level.h;
        layout->levels.push_back(level);
        if (!i)
            layout->block_bytes = static_cast<size_t>(bx) * by *
                GDALGetDataTypeSizeBytes(GDALGetRasterDataType(b));
    }
    if (layout->error.empty() && layout->levels.empty())
        layout->error = string("No raster bands in ") + cfg->mrf;
    if (!layout->error.empty()) {
        GDALClose(ds);
        return layout;
    }

    // The index and data file names are not available from the dataset
    string mrf(cfg->mrf);
    layout->mrf_name = mrf;
    CPLXMLNode *header = CPLParseXMLFile(cfg->mrf);
    CPLXMLNode *raster = header ? CPLGetXMLNode(header, "=MRF_META.Raster") : nullptr;
    layout->idx_name = cfg->idx ? cfg->idx : header_fname(raster, "IndexFile", mrf, ".idx");
    layout->data_name = cfg->data ? cfg->data
        : header_fname(raster, "DataFile", mrf, data_ext(comp.c_str()));
    bool cached = header && CPLGetXMLNode(header, "=MRF_META.CachedSource.Source");
    if (header)
        CPLDestroyXMLNode(header);

    if (layout->data_name.empty()) {
        layout->error = "Can't tell the data file name of " + mrf;
        GDALClose(ds);
        return layout;
    }

    // GDAL fills the cache in the files named by the header
    if (cached && (cfg->idx || cfg->data))
        layout->error = "IndexFile and DataFile can't be set for a caching MRF, " + mrf;
    // GDAL might not initialize the part of a pixel interleaved tile outside of the raster
    else if (cached && clipped && GDALGetRasterCount(ds) > 1)
        layout->error = "A caching MRF with more than one band needs the size of every level "
            "to be a multiple of the tile size, " + mrf;
    else if (cached) {
        layout->cached = true;
        layout->lock_name = layout->idx_name + ".lock";
        int lock_fd = open(layout->lock_name.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (lock_fd < 0)
            layout->error = "Can't create the cache lock file " + layout->lock_name;
        else
            close(lock_fd);
    }
    GDALClose(ds);
    if (!layout->error.empty())
        return layout;

    // Missing files are not a configuration error, they result in Not Found
    layout->open_files();
    return layout;
}

// The MRF structure is read once per process and set of MRF, index and data files
static shared_ptr<mrf_layout> get_layout(const gdal_mrf_conf *cfg) {
    static mutex mx;
    static map<string, shared_ptr<mrf_layout>> layouts;
    lock_guard<mutex> lock(mx);
    string key = string(cfg->mrf) + '\n' + (cfg->idx ? cfg->idx : "") + '\n'
        + (cfg->data ? cfg->data : "");
    key += "\nFillGroup:" + to_string(cfg->fill_group);
    if (cfg->gdal_config) {
        auto *options = reinterpret_cast<gdal_config_option *>(cfg->gdal_config->elts);
        for (int i = 0; i < cfg->gdal_config->nelts; i++) {
            key += "\nGDALConfig:" + to_string(strlen(options[i].key)) + ":";
            key += options[i].key;
            key += ":" + to_string(strlen(options[i].value)) + ":";
            key += options[i].value;
        }
    }
    auto it = layouts.find(key);
    if (it != layouts.end())
        return it->second;
    auto layout = load_layout(cfg);
    layouts[key] = layout;
    return layout;
}

// Reads an index record, in host order. A missing or short index file reads as empty
static bool read_index(mrf_layout *layout, apr_off_t offset, range_t &index) {
    index.offset = index.size = 0;
    if (layout->idx_fd < 0)
        return true;
    ssize_t got = pread(layout->idx_fd, &index, sizeof(range_t), offset);
    if (got < 0)
        return false;
    if (got != static_cast<ssize_t>(sizeof(range_t))) {
        index.offset = index.size = 0;
        return true;
    }
    // MRF index record is in network order
    index.offset = be64toh(index.offset);
    index.size = be64toh(index.size);
    return true;
}

// A cache index record that is all zero has not been checked against the source yet
static inline bool unchecked(const range_t &index) {
    return 0 == index.size && 0 == index.offset;
}

// Has GDAL read the block of the cached MRF, which stores it in the cache
// level is the GDAL one, 0 for the base band. Returns an error message or null
static bool open_filler(mrf_layout *layout, mrf_layout::filler &f) {
    if (!f.fetch_ds)
        f.fetch_ds = open_mrf(layout->mrf_name.c_str(), false);
    if (!f.store_ds)
        f.store_ds = open_mrf(layout->mrf_name.c_str());
    if (f.lock_fd < 0)
        f.lock_fd = open(layout->lock_name.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    return f.fetch_ds && f.store_ds && f.lock_fd >= 0;
}

static CPLErr read_block(GDALDatasetH ds, size_t level, int xblk, int yblk, void *buffer) {
    GDALRasterBandH band = GDALGetRasterBand(ds, 1);
    if (band && level)
        band = GDALGetOverview(band, static_cast<int>(level) - 1);
    return band ? GDALReadBlock(band, xblk, yblk, buffer) : CE_Failure;
}

// Locks one tile of the cache for this filler, against other threads and processes.
// Open file description locks, since the fillers of a process have separate descriptors
static bool lock_tile(const mrf_layout::filler &f, apr_off_t record, short type) {
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = type;
    fl.l_whence = SEEK_SET;
    fl.l_start = record;
    fl.l_len = 1;
    while (fcntl(f.lock_fd, F_OFD_SETLKW, &fl))
        if (errno != EINTR)
            return false;
    return true;
}

// Has GDAL read a tile from the cached source, which stores it in the cache.
// Different tiles are filled at the same time, a tile is filled only once.
static const char *fill_block(mrf_layout *layout, mrf_layout::filler &f,
    mrf_layout::fill_job *job)
{
    if (!open_filler(layout, f))
        return "GDAL can't open the cache";
    apr_off_t record = job->tidx_offset / sizeof(range_t);
    // Past any tile record, held while GDAL appends to the cache
    const apr_off_t append = static_cast<apr_off_t>(1) << 60;
    if (!lock_tile(f, record, F_WRLCK))
        return "Can't lock the cache";

    const char *message = nullptr;
    range_t &index = job->index;
    layout->open_files();
    // Another thread or process might have stored this tile while this one waited
    if (!read_index(layout, job->tidx_offset, index))
        message = "Index read error";

    if (!message && unchecked(index)) {
        void *buffer = VSI_MALLOC_VERBOSE(layout->block_bytes);
        if (!buffer)
            message = "Can't get the buffer for the cache fill";
        CPLErrorReset();
        // The read from the source, GDAL keeps the result for the read that stores it
        if (!message && CE_None !=
            read_block(f.fetch_ds, job->level, job->xblk, job->yblk, buffer))
            message = "GDAL failed to read the block from the cached source";
        if (!message && !lock_tile(f, append, F_WRLCK))
            message = "Can't lock the cache";
        else if (!message) {
            // GDAL buffers what it writes. The index record reaches the file on its next
            // index access, which a second read of the block triggers. The tile itself has
            // to be in the data file before the lock is released, since the next append
            // starts at the end of the file. Flushing, then closing the dataset, make sure.
            auto stored = [&]() {
                struct stat st;
                return !unchecked(index) && (0 == index.size || (layout->data_fd >= 0
                    && 0 == fstat(layout->data_fd, &st)
                    && static_cast<apr_uint64_t>(st.st_size) >= index.offset + index.size));
            };
            for (int pass = 0; !message && pass < 4 && !stored(); pass++) {
                if (3 == pass) {
                    GDALClose(f.store_ds);
                    f.store_ds = nullptr;
                    if (!open_filler(layout, f))
                        message = "GDAL can't reopen the cache";
                }
                else if (2 == pass) {
                    GDALFlushCache(f.store_ds);
                }
                else if (CE_None !=
                    read_block(f.store_ds, job->level, job->xblk, job->yblk, buffer)) {
                    message = "GDAL failed to store the block in the cache";
                }
                layout->open_files();
                if (!message && !read_index(layout, job->tidx_offset, index))
                    message = "Index read error";
            }
            if (!message && !stored())
                message = "The tile GDAL stored is not in the cache files";
            lock_tile(f, append, F_UNLCK);
        }
        VSIFree(buffer);
    }

    lock_tile(f, record, F_UNLCK);
    return message;
}

static void fill_thread(mrf_layout *layout, mrf_layout::filler_slot *slot_ptr) {
    for (const auto &option : layout->gdal_config)
        CPLSetThreadLocalConfigOption(option.first.c_str(), option.second.c_str());

    mrf_layout::filler f = { nullptr, nullptr, -1 };
    auto &slot = *slot_ptr;
    unique_lock<mutex> lock(layout->fill_mx);
    for (;;) {
        slot.cv.wait(lock, [layout, &slot] {
            return layout->stop || !slot.jobs.empty();
        });
        if (layout->stop)
            break;
        mrf_layout::fill_job *job = slot.jobs.front();
        slot.jobs.pop_front();
        slot.busy = true;
        lock.unlock();
        job->message = fill_block(layout, f, job);
        if (job->message) {
            job->gdal_error = CPLGetLastErrorMsg();
            // Start again from the header on the next tile
            mrf_layout::close_filler(f);
        }
        lock.lock();
        auto pending = slot.pending.find(job->group);
        if (pending != slot.pending.end() && --pending->second == 0)
            slot.pending.erase(pending);
        slot.busy = false;
        job->done = true;
        layout->done_cv.notify_all();
    }
    lock.unlock();
    mrf_layout::close_filler(f);
    for (const auto &option : layout->gdal_config)
        CPLSetThreadLocalConfigOption(option.first.c_str(), nullptr);
}

// Waits for a filler thread to get the tile in the cache, returns an error message or null
static const char *fill_tile(mrf_layout *layout, mrf_layout::fill_job &job) {
    job.message = nullptr;
    job.done = false;
    job.group = { job.level, job.xblk / layout->fill_group_size,
        job.yblk / layout->fill_group_size };
    unique_lock<mutex> lock(layout->fill_mx);

    size_t selected = layout->fill_slots.size();
    auto home = layout->home.find(job.group);
    if (home != layout->home.end() && home->second < layout->fill_slots.size()) {
        auto &slot = *layout->fill_slots[home->second];
        auto pending = slot.pending.find(job.group);
        if (pending != slot.pending.end() && pending->second > 0)
            selected = home->second;
    }
    if (selected == layout->fill_slots.size() && home != layout->home.end() &&
        home->second < layout->fill_slots.size()) {
        auto &slot = *layout->fill_slots[home->second];
        if (slot.jobs.empty() && !slot.busy)
            selected = home->second;
    }
    if (selected == layout->fill_slots.size()) {
        for (size_t i = 0; i < layout->fill_slots.size(); i++) {
            if (layout->fill_slots[i]->jobs.empty() && !layout->fill_slots[i]->busy) {
                selected = i;
                break;
            }
        }
    }
    if (selected == layout->fill_slots.size() && layout->fill_slots.size() < MAX_FILLERS) {
        layout->fill_slots.emplace_back(
            unique_ptr<mrf_layout::filler_slot>(new mrf_layout::filler_slot()));
        selected = layout->fill_slots.size() - 1;
        auto *slot_ptr = layout->fill_slots[selected].get();
        slot_ptr->worker = thread(fill_thread, layout, slot_ptr);
    }
    if (selected == layout->fill_slots.size()) {
        selected = 0;
        for (size_t i = 1; i < layout->fill_slots.size(); i++)
            if (layout->fill_slots[i]->jobs.size() < layout->fill_slots[selected]->jobs.size())
                selected = i;
    }

    auto &slot = *layout->fill_slots[selected];
    layout->home[job.group] = selected;
    if (layout->home.size() > 65536) {
        layout->home.clear();
        layout->home[job.group] = selected;
    }
    slot.pending[job.group]++;
    slot.jobs.push_back(&job);
    slot.cv.notify_one();
    layout->done_cv.wait(lock, [&job] { return job.done; });
    return job.message;
}

#define REQ_ERR_IF(X) if (X) {\
    return HTTP_BAD_REQUEST; \
}

// Not Found error
#define REQ_NF_IF(X) if (X) {\
    return HTTP_NOT_FOUND; \
}

// Logged error
#define SERR_IF(X, msg) if (X) { \
    ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r, "%s", msg);\
    return HTTP_INTERNAL_SERVER_ERROR; \
}

static int handler(request_rec *r) {
    if (r->method_number != M_GET)
        return DECLINED;

    auto cfg = get_conf<gdal_mrf_conf>(r, &gdal_mrf_module);
    if (!cfg->mrf || (cfg->indirect && !r->main) ||
        !requestMatches(r, cfg->arr_rxp))
        return DECLINED;

    apr_array_header_t *tokens = tokenize(r->pool, r->uri, '/');
    if (tokens->nelts < 3)
        return DECLINED; // At least Level Row Column

    // Input order is M/Level/Row/Column, with M being optional
    sz5 tile;
    memset(&tile, 0, sizeof(tile));

    // Need at least three numerical arguments
    tile.x = apr_atoi64(*(char **)apr_array_pop(tokens)); REQ_ERR_IF(errno);
    tile.y = apr_atoi64(*(char **)apr_array_pop(tokens)); REQ_ERR_IF(errno);
    tile.l = apr_atoi64(*(char **)apr_array_pop(tokens)); REQ_ERR_IF(errno);

    auto layout = get_layout(cfg);
    SERR_IF(!layout->error.empty(), layout->error.c_str());

    // The parameter before the level is M, for an MRF with more than one slice
    if (tokens->nelts && layout->zsize != 1)
        tile.z = apr_atoi64(*(char **)apr_array_pop(tokens));

    // Don't allow access to levels less than zero, send the empty tile instead
    if (tile.l < 0 || tile.x < 0 || tile.y < 0 || tile.z < 0)
        return sendEmptyTile(r, cfg->missing);

    // Tile levels count from the top of the pyramid, GDAL overviews from the base band
    apr_uint64_t n_levels = layout->levels.size();
    apr_uint64_t l = static_cast<apr_uint64_t>(tile.l) + cfg->skip;
    REQ_ERR_IF(l >= n_levels);
    const level_t &level = layout->levels[n_levels - 1 - l];

    // The tile column and row are the GDAL block coordinates in that band
    apr_uint64_t xblk = static_cast<apr_uint64_t>(tile.x);
    apr_uint64_t yblk = static_cast<apr_uint64_t>(tile.y);
    REQ_ERR_IF(xblk >= level.w || yblk >= level.h);
    apr_uint64_t zslice = static_cast<apr_uint64_t>(tile.z);
    REQ_ERR_IF(zslice >= layout->zsize);

    REQ_NF_IF(layout->idx_fd < 0 && !layout->cached);
    range_t index;
    apr_off_t tidx_offset = sizeof(range_t) * (level.first +
        level.w * (zslice * level.h + yblk) + xblk);
    SERR_IF(!read_index(layout.get(), tidx_offset, index),
        apr_pstrcat(r->pool, "Read error in ", layout->idx_name.c_str(), NULL));

    // A tile that is not in the cache yet is read from the source by GDAL, which stores it
    if (layout->cached && unchecked(index)) {
        mrf_layout::fill_job job;
        job.level = n_levels - 1 - l;
        job.xblk = static_cast<int>(xblk);
        job.yblk = static_cast<int>(yblk);
        job.tidx_offset = tidx_offset;
        job.index = index;
        if (fill_tile(layout.get(), job)) {
            ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r, "%s, %s: %s", job.message,
                cfg->mrf, job.gdal_error.c_str());
            return HTTP_INTERNAL_SERVER_ERROR;
        }
        index = job.index;
    }

    if (index.size < 4) // Need at least four bytes for signature check
        return sendEmptyTile(r, cfg->missing);

    SERR_IF(MAX_TILE_SIZE < index.size, apr_pstrcat(r->pool,
        "Tile too large found in ", layout->idx_name.c_str(), NULL));

    // Check for conditional ETag here, no need to get the data
    char ETag[16];
    // Same as mod_mrf, the two modules return the same ETag for a tile
    tobase32((cfg->seed ^ (index.size << 40)) ^ index.offset, ETag);
    if (etagMatches(r, ETag)) {
        apr_table_set(r->headers_out, "ETag", ETag);
        return HTTP_NOT_MODIFIED;
    }

    apr_size_t size = static_cast<apr_size_t>(index.size);
    storage_manager img(apr_palloc(r->pool, size), size);
    SERR_IF(!img.buffer, "Memory allocation error in mod_gdal_mrf");
    // Another process might have created the data file of the cache
    if (layout->data_fd < 0 && layout->cached)
        layout->open_files();
    REQ_NF_IF(layout->data_fd < 0);
    REQ_NF_IF(static_cast<ssize_t>(size) !=
        pread(layout->data_fd, img.buffer, size, static_cast<off_t>(index.offset)));

    // Pass-through headers
    static const char *const notes[] = { "Layer-Identifier-Request", "Layer-Identifier-Actual",
        "Layer-Time-Request", "Layer-Time-Actual" };
    for (auto note : notes) {
        const char *value = apr_table_get(r->notes, note);
        if (value)
            apr_table_set(r->headers_out, note, value);
    }

    // CORS safelist
    apr_table_set(r->headers_out, "Access-Control-Expose-Headers", "layer-identifier-request, layer-identifier-actual, layer-time-request, layer-time-actual");
    apr_table_set(r->headers_out, "Access-Control-Allow-Origin", "*");

    apr_table_set(r->headers_out, "ETag", ETag);
    return sendImage(r, img);
}

static const command_rec cmds[] = {
    AP_INIT_TAKE1(
    "GDAL_MRF_RegExp",
    (cmd_func)set_regexp<gdal_mrf_conf>,
    0, // Self-pass argument
    ACCESS_CONF, // availability
    "Regular expression that the URL has to match.  At least one is required."
    ),

    AP_INIT_FLAG(
    "GDAL_MRF_Indirect",
    (cmd_func) ap_set_flag_slot,
    (void *)APR_OFFSETOF(gdal_mrf_conf, indirect),
    ACCESS_CONF,
    "If set, this configuration only responds to subrequests"
    ),

    AP_INIT_TAKE1(
    "GDAL_MRF_ConfigurationFile",
    (cmd_func) file_set, // Callback
    0, // Self-pass argument
    ACCESS_CONF, // availability
    "The configuration file for this module"
    ),

    { NULL }
};

static void register_hooks(apr_pool_t *p) {
    // Up in the stack, but leave APR_HOOK_FIRST available
    ap_hook_handler(handler, NULL, NULL, APR_HOOK_FIRST + 1);
}

module AP_MODULE_DECLARE_DATA gdal_mrf_module = {
    STANDARD20_MODULE_STUFF,
    create_dir_config,
    0, // No dir_merge
    0, // No server_config
    0, // No server_merge
    cmds, // configuration directives
    register_hooks // processing hooks
};
