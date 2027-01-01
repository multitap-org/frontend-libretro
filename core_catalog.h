#pragma once

// The cores in a folder and what each one says about itself.
//
// The information comes from the cores themselves (libretro_host_peek_core,
// in the host), not from .info files, which can be out of date. Peeking means
// loading the library, so the results are cached in a text file and a core
// is only peeked again when its file changes (size or modification time).
// Files that aren't usable cores are cached too, with the reason, so they
// aren't retried on every scan. What may be an older version's answer isn't
// cached as the file's, and is asked again by the next scan: a core that is
// loaded, or still in memory from before, keeps running as it was while its
// file is replaced (an update).
//
// Cache file (hosts-common's settings_file): one section per core file,
//   [snes9x_libretro.so]
//   size = 3015784
//   mtime = 1762955160000000000
//   usable = 1
//   error =                     why not usable, in English (the host's words)
//   error_code =                the same as LibretroCoreError's key ("core_error_cant_load"; "" usable)
//   name = Snes9x
//   ...
// A cache from another version of the format is ignored: every core is peeked
// again once.
//
// Peeking runs the core's code in our process, so a core can crash the app.
// Before each peek a marker file (the cache's path + ".peeking", one section
// like the cache's) names the core, and it is removed when the peek returns.
// The next scan that finds one records that core as not usable ("crashed the
// app while it was being inspected", LibretroCoreError::crashed) and does not
// peek it again until its file changes.
//
// An unusable entry's reason for the user: libretro_core_error_key(
// entry->info.error_code) in the app's strings, libretro_core_error_english
// without them (libretro_host_peek.h).

#include <cstdint>

#include "libretro_host.h"

constexpr int32_t CORE_CATALOG_MAX = 128;

struct CoreCatalogEntry
{
    char             file_name[256] = {};
    uint64_t         size           = 0;
    int64_t          mtime          = 0;   // SDL_Time (nanoseconds)
    LibretroCoreInfo info           = {};
};

struct CoreCatalog
{
    char             directory[LIBRETRO_PATH_MAX]  = {};   // the folder with the cores
    char             cache_path[LIBRETRO_PATH_MAX] = {};   // the cache file
    CoreCatalogEntry entries[CORE_CATALOG_MAX]     = {};   // sorted by core name (unusable files last)
    int32_t          count                         = 0;
    int32_t          peeked_last_scan              = 0;    // how many cores the last scan had to load
};

// Remembers the folder and the cache file, and reads the cache (if any).
void core_catalog_init(CoreCatalog* catalog, const char* directory, const char* cache_path);

// Lists the folder; peeks new or changed cores; writes the cache if anything
// changed. `running` (may be nullptr) is a host with a core loaded: its file is
// never peeked (it's the same library), its info is taken from the host.
void core_catalog_scan(CoreCatalog* catalog, const LibretroHost* running);

// Forgets every cached result and scans again, peeking every core (except
// the running one). For when a core changed in a way size + mtime can't see,
// or to rule out a stale cache.
void core_catalog_refresh(CoreCatalog* catalog, const LibretroHost* running);

// "<directory>/<file_name>". False if it doesn't fit.
bool core_catalog_path(const CoreCatalog* catalog, const CoreCatalogEntry* entry, char* out, size_t out_size);
