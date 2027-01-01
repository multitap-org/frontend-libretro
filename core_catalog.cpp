// The cores installed in a folder: what each one says about itself, kept in a cache
// file (read, written, and the marker that keeps a crashing core from being
// peeked again) and the scan of the folder that fills the catalog.

#include "core_catalog.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include <SDL3/SDL.h>

#include "core_index.h"   // core_index_is_core_file_name
#include "host_fs.h"
#include "host_log.h"
#include "settings_file.h"

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------

static void copy_text(char* destination, size_t size, const char* source)
{
    std::snprintf(destination, size, "%s", source != nullptr ? source : "");
}

// ---------------------------------------------------------------------------
// Cache file (settings_file: one section per core file)
// ---------------------------------------------------------------------------

// The cache's format. A file with another version (or none) is ignored, so
// every core is peeked again once. (4: one of before may have a core with the
// answers of another that ran.)
static const char CACHE_VERSION[] = "4";

static void set_text(SettingsFile* file, const char* section, const char* key, const char* value)
{
    settings_file_set(file, section, key, settings_file_flat_text(value).c_str());
}

static void set_number(SettingsFile* file, const char* section, const char* key, unsigned long long value)
{
    settings_file_set(file, section, key, std::to_string(value).c_str());
}

// The value of `key`, "" when it isn't there.
static const char* text_of(const SettingsFile* file, const char* section, const char* key)
{
    const char* value = settings_file_get(file, section, key);
    return value != nullptr ? value : "";
}

static unsigned long number_of(const SettingsFile* file, const char* section, const char* key)
{
    return std::strtoul(text_of(file, section, key), nullptr, 10);
}

static bool flag_of(const SettingsFile* file, const char* section, const char* key)
{
    return std::strcmp(text_of(file, section, key), "1") == 0;
}

// A section's name is the core's file name, so one with a line break or outer
// blanks can't be written: that core is only peeked again every time.
static bool can_be_section(const char* file_name)
{
    return settings_file_flat_text(file_name) == file_name;
}

// The file's size and time: what tells a changed core, for the cache and the
// peek marker.
static void write_stamp(SettingsFile* file, const CoreCatalogEntry* entry)
{
    set_number(file, entry->file_name, "size", entry->size);
    settings_file_set(file, entry->file_name, "mtime", std::to_string(entry->mtime).c_str());
}

static void read_stamp(const SettingsFile* file, const char* section, CoreCatalogEntry* entry)
{
    copy_text(entry->file_name, sizeof(entry->file_name), section);
    entry->size = std::strtoull(text_of(file, section, "size"), nullptr, 10);
    entry->mtime = std::strtoll(text_of(file, section, "mtime"), nullptr, 10);
}

// Subsystems and their files, numbered from 1 (a repeated key keeps only its
// last value):
//   subsystem1 = sgb                        its ident
//   subsystem1.id = 257
//   subsystem1.description = Super Game Boy
//   subsystem1.rom1 = Game Boy ROM          the file's description
//   subsystem1.rom1.extensions = gb|gbc
//   subsystem1.rom1.flags = 101             required, need_fullpath, block_extract
//   subsystem1.rom1.memory1 = 0x101 sav
static void write_subsystems(SettingsFile* file, const char* section, const LibretroSubsystems* subsystems)
{
    for (size_t i = 0; i < subsystems->list.size(); i++)
    {
        const LibretroSubsystem* subsystem = &subsystems->list[i];
        std::string key = "subsystem" + std::to_string(i + 1);
        set_text(file, section, key.c_str(), subsystem->ident);
        set_number(file, section, (key + ".id").c_str(), subsystem->id);
        set_text(file, section, (key + ".description").c_str(), subsystem->description);
        for (size_t r = 0; r < subsystem->roms.size(); r++)
        {
            const LibretroSubsystemRom* rom = &subsystem->roms[r];
            std::string rom_key = key + ".rom" + std::to_string(r + 1);
            char flags[4] = { rom->required ? '1' : '0', rom->need_fullpath ? '1' : '0', rom->block_extract ? '1' : '0', '\0' };
            set_text(file, section, rom_key.c_str(), rom->description);
            set_text(file, section, (rom_key + ".extensions").c_str(), rom->extensions);
            set_text(file, section, (rom_key + ".flags").c_str(), flags);
            for (uint32_t m = 0; m < rom->memory_count; m++)
            {
                char memory[64] = {};
                std::snprintf(memory, sizeof(memory), "0x%x %s", rom->memory[m].type, rom->memory[m].extension);
                set_text(file, section, (rom_key + ".memory" + std::to_string(m + 1)).c_str(), memory);
            }
        }
    }
}

static void read_subsystem_rom(const SettingsFile* file, const char* section, const std::string* key,
                               LibretroSubsystemRom* rom)
{
    copy_text(rom->description, sizeof(rom->description), text_of(file, section, key->c_str()));
    copy_text(rom->extensions, sizeof(rom->extensions), text_of(file, section, (*key + ".extensions").c_str()));
    const char* flags = text_of(file, section, (*key + ".flags").c_str());
    if (std::strlen(flags) == 3)
    {
        rom->required      = flags[0] == '1';
        rom->need_fullpath = flags[1] == '1';
        rom->block_extract = flags[2] == '1';
    }
    for (uint32_t m = 0; m < LIBRETRO_SUBSYSTEM_MEMORY_MAX; m++)
    {
        const char* value = text_of(file, section, (*key + ".memory" + std::to_string(m + 1)).c_str());
        LibretroSubsystemMemory* memory = &rom->memory[rom->memory_count];
        char* end = nullptr;
        memory->type = static_cast<unsigned>(std::strtoul(value, &end, 16));
        // The same rules as when a core declares it: the extension is part
        // of a save file's name, so a hand-edited cache can't steer a
        // save out of the saves folder.
        if (end != value && *end == ' ' && libretro_subsystem_copy_memory_extension(memory->extension, end + 1))
        {
            rom->memory_count++;
        }
    }
}

static void read_subsystems(const SettingsFile* file, const char* section, LibretroSubsystems* subsystems)
{
    for (uint32_t i = 0; i < LIBRETRO_SUBSYSTEMS_MAX; i++)
    {
        std::string key = "subsystem" + std::to_string(i + 1);
        if (settings_file_get(file, section, key.c_str()) == nullptr)
        {
            return;
        }
        LibretroSubsystem subsystem = {};
        copy_text(subsystem.ident, sizeof(subsystem.ident), text_of(file, section, key.c_str()));
        subsystem.id = static_cast<unsigned>(number_of(file, section, (key + ".id").c_str()));
        copy_text(subsystem.description, sizeof(subsystem.description), text_of(file, section, (key + ".description").c_str()));
        for (uint32_t r = 0; r < LIBRETRO_SUBSYSTEM_ROMS_MAX; r++)
        {
            std::string rom_key = key + ".rom" + std::to_string(r + 1);
            if (settings_file_get(file, section, rom_key.c_str()) == nullptr)
            {
                break;
            }
            LibretroSubsystemRom rom = {};
            read_subsystem_rom(file, section, &rom_key, &rom);
            subsystem.roms.push_back(rom);
        }
        subsystems->list.push_back(subsystem);
    }
}

static void write_entry(SettingsFile* file, const CoreCatalogEntry* entry)
{
    const char* section = entry->file_name;
    const LibretroCoreInfo* info = &entry->info;
    write_stamp(file, entry);
    set_number(file, section, "usable", info->usable ? 1 : 0);
    set_text(file, section, "error", info->error);
    set_text(file, section, "error_code", libretro_core_error_key(info->error_code));
    set_text(file, section, "name", info->name);
    set_text(file, section, "version", info->version);
    set_text(file, section, "extensions", info->extensions);
    set_number(file, section, "need_fullpath", info->need_fullpath ? 1 : 0);
    set_number(file, section, "block_extract", info->block_extract ? 1 : 0);
    set_number(file, section, "supports_no_game", info->supports_no_game ? 1 : 0);
    set_number(file, section, "option_count", info->option_count);
    set_number(file, section, "options_api", info->options_api);
    set_number(file, section, "api_version", info->api_version);
    write_subsystems(file, section, &info->subsystems);
}

static void read_entry(const SettingsFile* file, const char* section, CoreCatalogEntry* entry)
{
    LibretroCoreInfo* info = &entry->info;
    read_stamp(file, section, entry);
    info->usable = flag_of(file, section, "usable");
    copy_text(info->error, sizeof(info->error), text_of(file, section, "error"));
    info->error_code = libretro_core_error_from_key(text_of(file, section, "error_code"));
    copy_text(info->name, sizeof(info->name), text_of(file, section, "name"));
    copy_text(info->version, sizeof(info->version), text_of(file, section, "version"));
    copy_text(info->extensions, sizeof(info->extensions), text_of(file, section, "extensions"));
    info->need_fullpath = flag_of(file, section, "need_fullpath");
    info->block_extract = flag_of(file, section, "block_extract");
    info->supports_no_game = flag_of(file, section, "supports_no_game");
    info->option_count = static_cast<uint32_t>(number_of(file, section, "option_count"));
    info->options_api = static_cast<uint32_t>(number_of(file, section, "options_api"));
    info->api_version = static_cast<unsigned>(number_of(file, section, "api_version"));
    read_subsystems(file, section, &info->subsystems);
}

static void load_cache(CoreCatalog* catalog)
{
    catalog->count = 0;
    SettingsFile file = {};
    if (!settings_file_load(&file, catalog->cache_path) || file.sections.empty())
    {
        return;   // no cache yet, or an unreadable one (logged)
    }
    if (std::strcmp(text_of(&file, "", "version"), CACHE_VERSION) != 0)
    {
        host_log(LogLevel::info, "Core catalog: %s is from another version, every core is peeked again",
                 catalog->cache_path);
        return;
    }
    for (size_t i = 0; i < file.sections.size() && catalog->count < CORE_CATALOG_MAX; i++)
    {
        const char* section = file.sections[i].name.c_str();
        if (section[0] == '\0')
        {
            continue;   // the global section: the version
        }
        CoreCatalogEntry* entry = &catalog->entries[catalog->count];
        *entry = CoreCatalogEntry{};
        read_entry(&file, section, entry);
        catalog->count++;
    }
}

static void save_cache(const CoreCatalog* catalog)
{
    SettingsFile file = {};
    set_text(&file, "", "version", CACHE_VERSION);
    for (int32_t i = 0; i < catalog->count; i++)
    {
        if (can_be_section(catalog->entries[i].file_name))
        {
            write_entry(&file, &catalog->entries[i]);
        }
    }
    settings_file_save(&file, catalog->cache_path, "What each core said about itself (rebuilt when a core's file changes)");
}

// ---------------------------------------------------------------------------
// Peek marker
// ---------------------------------------------------------------------------

// Peeking loads the core's library in our process and runs its constructors
// and retro_set_environment, so a broken core can kill the app, and the cache
// (written after the scan) would never hear of it: every start would crash
// again. So before each peek a marker file beside the cache says which core
// is being peeked, and it is removed when the peek returns. A marker found at
// the start of a scan means the app died inside that peek.
//
// Written as the cache is: the core's section, with only its size and mtime.

// The reason recorded, with LibretroCoreError::crashed.
static const char CRASH_ERROR[] = "crashed the app while it was being inspected";

static bool marker_path(const CoreCatalog* catalog, char* out, size_t out_size)
{
    int written = std::snprintf(out, out_size, "%s.peeking", catalog->cache_path);
    return written > 0 && static_cast<size_t>(written) < out_size;
}

// Written (flushed and renamed into place by host_fs_write_file) before the
// peek, so it is on disk if the process dies in it. Failure is logged; the
// peek goes on without the protection.
static void marker_write(const CoreCatalog* catalog, const CoreCatalogEntry* entry)
{
    char path[LIBRETRO_PATH_MAX] = {};
    if (!marker_path(catalog, path, sizeof(path)))
    {
        host_log(LogLevel::warning, "Core catalog: no room for the peek marker's path");
        return;
    }
    if (!can_be_section(entry->file_name))
    {
        host_log(LogLevel::warning, "Core catalog: \"%s\" can't be named in the peek marker", entry->file_name);
        return;
    }
    SettingsFile marker = {};
    write_stamp(&marker, entry);
    settings_file_save(&marker, path, nullptr);
}

static void marker_clear(const CoreCatalog* catalog)
{
    char path[LIBRETRO_PATH_MAX] = {};
    if (marker_path(catalog, path, sizeof(path)))
    {
        host_fs_remove_file(path);
    }
}

// If a marker was left by a peek that never returned: records that core as
// not usable (name, size and mtime from the marker, so the scan sees it as
// cached and does not peek it again until the file changes), saves the cache
// right away (a second crashing core in the folder must not lose this record
// if the app dies again before the scan ends), and removes the marker.
static void marker_handle(CoreCatalog* catalog)
{
    char path[LIBRETRO_PATH_MAX] = {};
    if (!marker_path(catalog, path, sizeof(path)) || !host_fs_exists(path))
    {
        return;
    }
    SettingsFile marker = {};
    CoreCatalogEntry crashed = {};
    settings_file_load(&marker, path);
    for (size_t i = 0; i < marker.sections.size() && crashed.file_name[0] == '\0'; i++)
    {
        const char* section = marker.sections[i].name.c_str();
        if (section[0] != '\0')
        {
            read_stamp(&marker, section, &crashed);
        }
    }
    marker_clear(catalog);
    if (crashed.file_name[0] == '\0')
    {
        return;
    }

    host_log(LogLevel::warning, "Core catalog: %s crashed the app while it was being inspected; not inspecting it again unless the file changes",
             crashed.file_name);
    crashed.info.usable = false;
    copy_text(crashed.info.error, sizeof(crashed.info.error), CRASH_ERROR);
    crashed.info.error_code = LibretroCoreError::crashed;

    int32_t slot = -1;
    for (int32_t i = 0; i < catalog->count; i++)
    {
        if (std::strcmp(catalog->entries[i].file_name, crashed.file_name) == 0)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0 && catalog->count < CORE_CATALOG_MAX)
    {
        slot = catalog->count++;
    }
    if (slot < 0)
    {
        return;
    }
    catalog->entries[slot] = crashed;
    save_cache(catalog);
}

// ---------------------------------------------------------------------------
// Scan
// ---------------------------------------------------------------------------

// Usable cores first, by name (ignoring case), then the rest by file name.
static int compare_entries(const CoreCatalogEntry* x, const CoreCatalogEntry* y)
{
    if (x->info.usable != y->info.usable)
    {
        return x->info.usable ? -1 : 1;
    }
    int by_name = x->info.usable ? SDL_strcasecmp(x->info.name, y->info.name) : 0;
    return by_name != 0 ? by_name : std::strcmp(x->file_name, y->file_name);
}

// Insertion sort, not qsort: an entry holds std::vectors (the subsystems),
// which qsort's byte copies must not move. At most CORE_CATALOG_MAX entries.
static void sort_entries(CoreCatalogEntry* entries, int32_t count)
{
    for (int32_t i = 1; i < count; i++)
    {
        for (int32_t j = i; j > 0 && compare_entries(&entries[j], &entries[j - 1]) < 0; j--)
        {
            std::swap(entries[j], entries[j - 1]);
        }
    }
}

// Is `path` the file of the core `running` has open, however each is spelled?
static bool is_running_file(const LibretroHost* running, const char* path)
{
    if (running == nullptr || running->core.library.handle == nullptr)
    {
        return false;
    }
    char here[LIBRETRO_PATH_MAX] = {};
    char there[LIBRETRO_PATH_MAX] = {};
    return std::strcmp(running->core_path, path) == 0 ||
           (host_fs_canonical(path, here, sizeof(here)) && host_fs_canonical(running->core_path, there, sizeof(there)) &&
            std::strcmp(here, there) == 0);
}

void core_catalog_init(CoreCatalog* catalog, const char* directory, const char* cache_path)
{
    copy_text(catalog->directory, sizeof(catalog->directory), directory);
    copy_text(catalog->cache_path, sizeof(catalog->cache_path), cache_path);
    load_cache(catalog);
}

void core_catalog_scan(CoreCatalog* catalog, const LibretroHost* running)
{
    catalog->peeked_last_scan = 0;
    marker_handle(catalog);
    int file_count = 0;
    char** names = SDL_GlobDirectory(catalog->directory, "*", 0, &file_count);

    CoreCatalogEntry* found = new CoreCatalogEntry[CORE_CATALOG_MAX];
    int32_t found_count = 0;
    bool changed = false;

    for (int i = 0; names != nullptr && i < file_count && found_count < CORE_CATALOG_MAX; i++)
    {
        CoreCatalogEntry* entry = &found[found_count];
        if (!core_index_is_core_file_name(names[i]) || std::strlen(names[i]) >= sizeof(entry->file_name))
        {
            continue;
        }
        *entry = CoreCatalogEntry{};
        copy_text(entry->file_name, sizeof(entry->file_name), names[i]);

        char path[LIBRETRO_PATH_MAX] = {};
        SDL_PathInfo file = {};
        if (!core_catalog_path(catalog, entry, path, sizeof(path)) || !SDL_GetPathInfo(path, &file))
        {
            continue;
        }
        entry->size = file.size;
        entry->mtime = file.modify_time;
        found_count++;

        // Cached and unchanged: nothing to load.
        bool cached = false;
        for (int32_t j = 0; j < catalog->count; j++)
        {
            const CoreCatalogEntry* old = &catalog->entries[j];
            if (std::strcmp(old->file_name, entry->file_name) == 0 && old->size == entry->size && old->mtime == entry->mtime)
            {
                entry->info = old->info;
                cached = true;
                break;
            }
        }
        if (cached)
        {
            continue;
        }

        changed = true;
        bool file_says = true;   // what this file says, and not what is in memory from before it
        if (is_running_file(running, path))
        {
            libretro_host_core_info(running, &entry->info);   // (it can't be peeked: same library)
            file_says = false;   // (and it may be the version before an update)
        }
        else
        {
            marker_write(catalog, entry);
            libretro_host_peek_core(path, &entry->info);
            marker_clear(catalog);
            catalog->peeked_last_scan++;
            file_says = !entry->info.already_loaded && !entry->info.maybe_old;
        }
        if (!file_says)
        {
            entry->mtime = -1;   // no file's: the next scan asks again
        }
    }
    if (names != nullptr)
    {
        SDL_free(names);
    }

    // Cores removed from the folder also change the cache.
    changed = changed || found_count != catalog->count;

    sort_entries(found, found_count);
    for (int32_t i = 0; i < found_count; i++)
    {
        catalog->entries[i] = found[i];
    }
    catalog->count = found_count;
    delete[] found;

    if (changed)
    {
        save_cache(catalog);
        host_log(LogLevel::info, "Core catalog: %d cores, %d peeked, cache written to %s",
                 catalog->count, catalog->peeked_last_scan, catalog->cache_path);
    }
}

bool core_catalog_path(const CoreCatalog* catalog, const CoreCatalogEntry* entry, char* out, size_t out_size)
{
    int written = std::snprintf(out, out_size, "%s/%s", catalog->directory, entry->file_name);
    return written > 0 && static_cast<size_t>(written) < out_size;
}

void core_catalog_refresh(CoreCatalog* catalog, const LibretroHost* running)
{
    catalog->count = 0;   // nothing cached: every core gets peeked
    core_catalog_scan(catalog, running);
}
