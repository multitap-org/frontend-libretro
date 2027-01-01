// Checks core_catalog: a core's subsystems come from peeking it, survive the
// cache file (read back without peeking again), and a cache from an older
// format is ignored. Each unusable file's reason code (error_code) survives
// the cache. A core updated while it, or the version before it, is in memory is
// never kept with another core's answers or the old version's. Also
// core_session_special_game_name.
//
// Usage: frontend_core_catalog_test <host-libretro's test core> <its core missing a symbol> <scratch folder>
//                                   <its test core with another name> <its test link core>
// Exit code 0 = all checks passed. Each failure is printed.

#include <cstdio>
#include <cstring>
#include <string>

#include <SDL3/SDL.h>

#include "core_catalog.h"
#include "core_session.h"
#include "dynamic_library.h"
#include "host_fs.h"
#include "test_check.h"

// What the test core declares (deps/libretro/host-libretro/tests/test_core.cpp).
static void check_test_core_subsystems(const CoreCatalog* catalog, const char* when)
{
    char what[256] = {};
    std::snprintf(what, sizeof(what), "%s: one core", when);
    check(catalog->count == 1, what);
    if (catalog->count != 1)
    {
        return;
    }
    const LibretroSubsystems* subsystems = &catalog->entries[0].info.subsystems;
    std::snprintf(what, sizeof(what), "%s: one subsystem (the one without ident dropped)", when);
    check(subsystems->list.size() == 1, what);
    const LibretroSubsystem* link = libretro_subsystem_find(subsystems, "testlink");
    std::snprintf(what, sizeof(what), "%s: testlink found", when);
    check(link != nullptr, what);
    if (link == nullptr)
    {
        return;
    }
    std::snprintf(what, sizeof(what), "%s: testlink's id and description", when);
    check(link->id == 0x10 && std::strcmp(link->description, "Test Link") == 0, what);
    std::snprintf(what, sizeof(what), "%s: two files", when);
    check(link->roms.size() == 2, what);
    if (link->roms.size() != 2)
    {
        return;
    }
    const LibretroSubsystemRom* a = &link->roms[0];
    const LibretroSubsystemRom* b = &link->roms[1];
    std::snprintf(what, sizeof(what), "%s: cart A", when);
    check(std::strcmp(a->description, "Test Cart A") == 0 && std::strcmp(a->extensions, "bin") == 0 && a->required &&
              !a->need_fullpath && a->memory_count == 1 && a->memory[0].type == 0x100 &&
              std::strcmp(a->memory[0].extension, "sava") == 0,
          what);
    std::snprintf(what, sizeof(what), "%s: cart B (memory extension without its dot)", when);
    check(std::strcmp(b->description, "Test Cart B") == 0 && std::strcmp(b->extensions, "bin|txt") == 0 && !b->required &&
              b->need_fullpath && b->memory_count == 1 && b->memory[0].type == 0x101 &&
              std::strcmp(b->memory[0].extension, "savb") == 0,
          what);
}

static void test_catalog(const char* test_core, const char* scratch)
{
    std::string cores = std::string(scratch) + "/cores";
    std::string cache = std::string(scratch) + "/core_info_cache.cfg";
    std::string copy = cores + "/test_core_libretro.so";

    uint8_t* data = nullptr;
    size_t size = 0;
    check(host_fs_read_file(test_core, &data, &size), "read the test core");
    check(data != nullptr && host_fs_write_file(copy.c_str(), data, size), "copy the test core");
    delete[] data;

    // A cache from before subsystems were cached (no version line): ignored.
    static const char OLD_CACHE[] = "[test_core_libretro.so]\nsize=1\nmtime=1\nusable=1\nname=stale\n\n";
    check(host_fs_write_file(cache.c_str(), OLD_CACHE, sizeof(OLD_CACHE) - 1), "write an old cache");

    CoreCatalog* catalog = new CoreCatalog{};
    core_catalog_init(catalog, cores.c_str(), cache.c_str());
    check(catalog->count == 0, "old cache ignored");
    core_catalog_scan(catalog, nullptr);
    check(catalog->peeked_last_scan == 1, "first scan peeks the core");
    check_test_core_subsystems(catalog, "peeked");
    check(catalog->count == 1 && catalog->entries[0].info.error_code == LibretroCoreError::none, "a usable core's code is none");
    delete catalog;

    // A new catalog reads the cache: same subsystems, nothing peeked.
    catalog = new CoreCatalog{};
    core_catalog_init(catalog, cores.c_str(), cache.c_str());
    check_test_core_subsystems(catalog, "from the cache");
    core_catalog_scan(catalog, nullptr);
    check(catalog->peeked_last_scan == 0, "second scan peeks nothing");
    check_test_core_subsystems(catalog, "after the second scan");
    check(!host_fs_exists((cache + ".peeking").c_str()), "a normal scan leaves no peek marker");
    delete catalog;

    // A hand-edited cache can't steer a save file out of the saves folder:
    // a memory extension with a path separator is dropped, like when a core
    // declares one.
    uint8_t* text = nullptr;
    size_t text_size = 0;
    check(host_fs_read_file(cache.c_str(), &text, &text_size), "read the cache");
    std::string edited(static_cast<const char*>(static_cast<const void*>(text)), text_size);
    delete[] text;
    size_t at = edited.find(" sava\n");
    check(at != std::string::npos, "the cache lists the first memory extension");
    if (at != std::string::npos)
    {
        edited.replace(at, 6, " ../../sava\n");
        check(host_fs_write_file(cache.c_str(), edited.data(), edited.size()), "write the edited cache");
        catalog = new CoreCatalog{};
        core_catalog_init(catalog, cores.c_str(), cache.c_str());
        const LibretroSubsystem* link = catalog->count == 1 ? libretro_subsystem_find(&catalog->entries[0].info.subsystems, "testlink")
                                                            : nullptr;
        check(link != nullptr && link->roms.size() == 2 && link->roms[0].memory_count == 0 && link->roms[1].memory_count == 1,
              "a cached memory extension with '/' is dropped, the others stay");
        delete catalog;
    }
}

// A core that killed the app while it was peeked: the marker it left means
// the next scan records it as not usable and does not load it again, until
// the file changes.
static void test_crash_marker(const char* scratch)
{
    std::string cores = std::string(scratch) + "/cores";
    std::string cache = std::string(scratch) + "/crash_cache.cfg";
    std::string marker = cache + ".peeking";
    std::string copy = cores + "/test_core_libretro.so";

    // The marker as the catalog writes it (SDL_Time is nanoseconds, with
    // the sub-second part: the same call the catalog uses).
    SDL_PathInfo info = {};
    check(SDL_GetPathInfo(copy.c_str(), &info), "file info of the core");
    char text[512] = {};
    std::snprintf(text, sizeof(text), "[test_core_libretro.so]\nsize=%llu\nmtime=%lld\n",
                  static_cast<unsigned long long>(info.size), static_cast<long long>(info.modify_time));
    check(host_fs_write_file(marker.c_str(), text, std::strlen(text)), "write the marker");

    CoreCatalog* catalog = new CoreCatalog{};
    core_catalog_init(catalog, cores.c_str(), cache.c_str());
    core_catalog_scan(catalog, nullptr);
    check(catalog->peeked_last_scan == 0, "crashed core: not peeked again");
    check(catalog->count == 1 && !catalog->entries[0].info.usable, "crashed core: not usable");
    check(catalog->count == 1 && std::strstr(catalog->entries[0].info.error, "crashed") != nullptr,
          "crashed core: the error says it crashed");
    check(catalog->count == 1 && catalog->entries[0].info.error_code == LibretroCoreError::crashed,
          "crashed core: its code is crashed");
    check(!host_fs_exists(marker.c_str()), "crashed core: marker removed");
    delete catalog;

    // The record is in the cache: a new run still does not peek it.
    catalog = new CoreCatalog{};
    core_catalog_init(catalog, cores.c_str(), cache.c_str());
    core_catalog_scan(catalog, nullptr);
    check(catalog->peeked_last_scan == 0, "crashed core: still not peeked on the next run");
    check(catalog->count == 1 && !catalog->entries[0].info.usable, "crashed core: still not usable from the cache");
    check(catalog->count == 1 && catalog->entries[0].info.error_code == LibretroCoreError::crashed,
          "crashed core: still crashed from the cache");
    delete catalog;

    // The user replaced the core: a changed file is peeked like any other.
    check(host_fs_set_mtime(copy.c_str(), static_cast<uint64_t>(info.modify_time / 1000000000) + 100), "change the core's mtime");
    catalog = new CoreCatalog{};
    core_catalog_init(catalog, cores.c_str(), cache.c_str());
    core_catalog_scan(catalog, nullptr);
    check(catalog->peeked_last_scan == 1, "changed core: peeked again");
    check(catalog->count == 1 && catalog->entries[0].info.usable, "changed core: usable");
    check(!host_fs_exists(marker.c_str()), "changed core: no marker left");
    delete catalog;
}

static bool copy_file(const char* from, const char* to)
{
    uint8_t* data = nullptr;
    size_t size = 0;
    bool copied = host_fs_read_file(from, &data, &size) && data != nullptr && host_fs_write_file(to, data, size);
    delete[] data;
    return copied;
}

static const CoreCatalogEntry* find_entry(const CoreCatalog* catalog, const char* file_name)
{
    for (int32_t i = 0; i < catalog->count; i++)
    {
        if (std::strcmp(catalog->entries[i].file_name, file_name) == 0)
        {
            return &catalog->entries[i];
        }
    }
    return nullptr;
}

static LibretroCoreError code_of(const CoreCatalog* catalog, const char* file_name)
{
    const CoreCatalogEntry* entry = find_entry(catalog, file_name);
    return entry != nullptr ? entry->info.error_code : LibretroCoreError::unknown;
}

// "[name]\nsize=..\nmtime=..\n" for a file as the scan sees it.
static std::string block_of(const char* folder, const char* file_name)
{
    SDL_PathInfo info = {};
    SDL_GetPathInfo((std::string(folder) + "/" + file_name).c_str(), &info);
    char text[512] = {};
    std::snprintf(text, sizeof(text), "[%s]\nsize=%llu\nmtime=%lld\n", file_name, static_cast<unsigned long long>(info.size),
                  static_cast<long long>(info.modify_time));
    return text;
}

// Unusable files keep their reason code through the cache: a core missing a
// retro_* symbol and a file that isn't a library.
static void test_error_codes(const char* missing_symbol_core, const char* scratch)
{
    std::string cores = std::string(scratch) + "/cores_bad";
    std::string cache = std::string(scratch) + "/bad_cache.cfg";
    check(copy_file(missing_symbol_core, (cores + "/broken_libretro.so").c_str()), "copy the core missing a symbol");
    static const char JUNK[] = "not a library\n";
    check(host_fs_write_file((cores + "/junk_libretro.so").c_str(), JUNK, sizeof(JUNK) - 1), "write a file that isn't a library");

    CoreCatalog* catalog = new CoreCatalog{};
    core_catalog_init(catalog, cores.c_str(), cache.c_str());
    core_catalog_scan(catalog, nullptr);
    check(catalog->peeked_last_scan == 2, "codes: both files peeked");
    check(code_of(catalog, "broken_libretro.so") == LibretroCoreError::missing_symbol, "codes: missing symbol");
    check(code_of(catalog, "junk_libretro.so") == LibretroCoreError::cant_load, "codes: not a library");
    delete catalog;

    uint8_t* text = nullptr;
    size_t size = 0;
    check(host_fs_read_file(cache.c_str(), &text, &size), "codes: read the cache");
    std::string written(static_cast<const char*>(static_cast<const void*>(text)), size);
    delete[] text;
    check(written.find("error_code = core_error_missing_symbol\n") != std::string::npos, "codes: the cache keeps the key");

    catalog = new CoreCatalog{};
    core_catalog_init(catalog, cores.c_str(), cache.c_str());
    check(code_of(catalog, "broken_libretro.so") == LibretroCoreError::missing_symbol, "codes: missing symbol from the cache");
    check(code_of(catalog, "junk_libretro.so") == LibretroCoreError::cant_load, "codes: not a library from the cache");
    core_catalog_scan(catalog, nullptr);
    check(catalog->peeked_last_scan == 0, "codes: nothing peeked again");
    delete catalog;

    // A key this version doesn't know (a newer cache): unknown, text kept.
    size_t at = written.find("error_code = core_error_cant_load\n");
    check(at != std::string::npos, "codes: the cache keeps cant_load");
    if (at != std::string::npos)
    {
        written.replace(at, std::strlen("error_code = core_error_cant_load\n"), "error_code = core_error_from_the_future\n");
        check(host_fs_write_file(cache.c_str(), written.data(), written.size()), "codes: write a newer cache");
        catalog = new CoreCatalog{};
        core_catalog_init(catalog, cores.c_str(), cache.c_str());
        const CoreCatalogEntry* junk = find_entry(catalog, "junk_libretro.so");
        check(junk != nullptr && junk->info.error_code == LibretroCoreError::unknown && junk->info.error[0] != '\0',
              "codes: an unknown key reads as unknown, its text kept");
        delete catalog;
    }
}

// A cache of version 2 (files that are unchanged, one marked as the core that
// crashed): ignored, so every core is peeked again once, and only once.
static void test_old_version(const char* test_core, const char* missing_symbol_core, const char* scratch)
{
    std::string cores = std::string(scratch) + "/cores_old";
    std::string cache = std::string(scratch) + "/old_version_cache.cfg";
    check(copy_file(test_core, (cores + "/test_core_libretro.so").c_str()), "old cache: copy the test core");
    check(copy_file(missing_symbol_core, (cores + "/broken_libretro.so").c_str()), "old cache: copy the core missing a symbol");

    std::string old = "version=2\n\n";
    old += block_of(cores.c_str(), "test_core_libretro.so") + "usable=1\nerror=\nname=stale\nsubsystem=a\nsubsystem=b\n\n";
    old += block_of(cores.c_str(), "broken_libretro.so") + "usable=0\nerror=crashed the app while it was being inspected\n\n";
    check(host_fs_write_file(cache.c_str(), old.data(), old.size()), "old cache: write it");

    CoreCatalog* catalog = new CoreCatalog{};
    core_catalog_init(catalog, cores.c_str(), cache.c_str());
    check(catalog->count == 0, "old cache: ignored");
    core_catalog_scan(catalog, nullptr);
    check(catalog->peeked_last_scan == 2, "old cache: every core peeked again");
    const CoreCatalogEntry* core = find_entry(catalog, "test_core_libretro.so");
    check(core != nullptr && std::strcmp(core->info.name, "multitap test core") == 0, "old cache: what the core says now");
    check(code_of(catalog, "broken_libretro.so") == LibretroCoreError::missing_symbol, "old cache: its reason, afresh");
    delete catalog;

    catalog = new CoreCatalog{};
    core_catalog_init(catalog, cores.c_str(), cache.c_str());
    core_catalog_scan(catalog, nullptr);
    check(catalog->peeked_last_scan == 0, "old cache: nothing peeked on the next run");
    delete catalog;
}

// Another version at `path`, as the updater puts it there: the old file is moved
// away first (Windows replaces no library that is loaded).
static void put_version(const char* core, const std::string* path, uint64_t mtime)
{
    std::string old = *path + ".old";
    check(!host_fs_exists(path->c_str()) || host_fs_rename(path->c_str(), old.c_str()), "update: move the old file away");
    check(copy_file(core, path->c_str()) && host_fs_set_mtime(path->c_str(), mtime), "update: put the new one there");
}

static std::string name_of(const CoreCatalog* catalog, const char* file_name)
{
    const CoreCatalogEntry* entry = find_entry(catalog, file_name);
    return entry != nullptr && entry->info.usable ? entry->info.name : "";
}

// An app's next start: what the cache kept, and how many cores it asks again.
static int32_t scan_afresh(CoreCatalog* catalog, const std::string* cores, const std::string* cache)
{
    core_catalog_init(catalog, cores->c_str(), cache->c_str());
    core_catalog_scan(catalog, nullptr);
    return catalog->peeked_last_scan;
}

constexpr const char* FIRST_NAME = "multitap test core";
constexpr const char* SECOND_NAME = "multitap second core";
constexpr const char* OTHER_NAME = "Test Link Core";

// `first` and `second` stand for two versions of a core; `other_core` is another one.
static void test_updated_core(const char* first, const char* second, const char* other_core, const char* scratch)
{
    std::string cores = std::string(scratch) + "/cores_updated";
    std::string cache = std::string(scratch) + "/updated_cache.cfg";
    std::string played = cores + "/played_libretro.so";
    std::string other = cores + "/other_libretro.so";
    put_version(first, &played, 1000000);
    put_version(other_core, &other, 1000000);
    CoreCatalog* catalog = new CoreCatalog{};
    check(scan_afresh(catalog, &cores, &cache) == 2 && name_of(catalog, "played_libretro.so") == FIRST_NAME,
          "update: both peeked");

    // Played and closed, but it stays in memory, as some C++ cores do (here
    // because we hold it). Then it is updated, with the other core running.
    DynamicLibrary stays;
    check(dynamic_library_open(&stays, played.c_str()), "update: the core stays in memory");
    put_version(second, &played, 1000100);
    LibretroHost* host = new LibretroHost{};
    LibretroHostConfig config;
    check(libretro_host_load_core(host, other.c_str(), &config), "update: the other core runs");
    core_catalog_scan(catalog, host);
    std::string name = name_of(catalog, "played_libretro.so");
    check(name == FIRST_NAME || name == SECOND_NAME,
          "update: the updated core is usable, and isn't taken for the one that runs");
    check(name_of(catalog, "other_libretro.so") == OTHER_NAME, "update: the other is itself");
    libretro_host_unload_core(host);
    core_catalog_scan(catalog, nullptr);
    check(name_of(catalog, "played_libretro.so") != "", "update: usable with nothing running too");
    dynamic_library_close(&stays);
    check(scan_afresh(catalog, &cores, &cache) == 1 && name_of(catalog, "played_libretro.so") == SECOND_NAME,
          "update: after a restart it is asked again, and is the new one");
    check(scan_afresh(catalog, &cores, &cache) == 0 && name_of(catalog, "played_libretro.so") == SECOND_NAME,
          "update: and that is kept");

    // Updated while it runs: what its host has is the version that runs.
    check(libretro_host_load_core(host, played.c_str(), &config), "update: the core runs");
    put_version(first, &played, 1000200);
    core_catalog_scan(catalog, host);
    check(catalog->peeked_last_scan == 0 && name_of(catalog, "played_libretro.so") == SECOND_NAME,
          "update: a running core isn't peeked");
    libretro_host_unload_core(host);
    check(scan_afresh(catalog, &cores, &cache) == 1 && name_of(catalog, "played_libretro.so") == FIRST_NAME,
          "update: and isn't kept as the new file's");

    // The running core's path spelled another way is the same file.
    check(libretro_host_load_core(host, (cores + "/./other_libretro.so").c_str(), &config), "update: another spelling runs");
    core_catalog_refresh(catalog, host);
    check(catalog->peeked_last_scan == 1 && name_of(catalog, "other_libretro.so") == OTHER_NAME,
          "update: it has the running core's info");
    libretro_host_unload_core(host);
    delete host;
    delete catalog;
}

static void test_special_game_name()
{
    const char* paths[] = { "/games/SGB.sfc", nullptr, "/games/gb.7z#Puzzle/Tetris (World).gb" };
    char name[256] = {};
    check(core_session_special_game_name(paths, 3, name, sizeof(name)), "special name");
    check(std::strcmp(name, "SGB + Tetris (World)") == 0, "special name: file names joined, archive's inner name");

    const char* none[] = { nullptr, "" };
    check(!core_session_special_game_name(none, 2, name, sizeof(name)) && name[0] == '\0', "special name: no files");

    char tiny[8] = {};
    check(!core_session_special_game_name(paths, 3, tiny, sizeof(tiny)) && tiny[0] == '\0', "special name: too long");
}

int main(int argc, char** argv)
{
    if (argc != 6)
    {
        std::printf("usage: frontend_core_catalog_test <test core> <core missing a symbol> <scratch folder> "
                    "<the test core with another name> <another core>\n");
        return 2;
    }
    test_catalog(argv[1], argv[3]);
    test_crash_marker(argv[3]);
    test_error_codes(argv[2], argv[3]);
    test_old_version(argv[1], argv[2], argv[3]);
    test_updated_core(argv[1], argv[4], argv[5], argv[3]);
    test_special_game_name();
    return test_result("core catalog");
}
