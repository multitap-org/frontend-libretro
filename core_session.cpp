// The session's lifecycle: create and destroy, start (core, content and its options),
// start of a subsystem, stop, and setting core options. The rest of the session:
// core_session_loop.cpp (every loop), core_session_video.cpp (the picture on the GPU),
// core_session_states.cpp (savestates), core_session_thumbnail.cpp (the thumbnail image).

#include "core_session_internal.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <new>

#include <SDL3/SDL.h>

#include "app_shell.h"
#include "archive.h"
#include "content_archive.h"
#include "host_fs.h"
#include "host_log.h"

void core_session_set_message(CoreSession* session, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    std::vsnprintf(session->message, sizeof(session->message), format, args);
    va_end(args);
    session->message_key = "";
    host_log(LogLevel::info, "%s", session->message);
}

bool core_session_create(CoreSession* session)
{
    *session = CoreSession{};
    // ~20 KB of path buffers: on the heap.
    session->host = new (std::nothrow) LibretroHost{};
    return session->host != nullptr;
}

bool core_session_running(const CoreSession* session)
{
    return session->host != nullptr && session->host->game_loaded;
}

void core_session_stop(CoreSession* session, AppShell* shell)
{
    if (core_session_running(session))
    {
        // How the session's pacing went: missed refreshes, catch-up frames,
        // audio underruns (what a log is read for after a stuttery run).
        host_log(LogLevel::info, "Session: %llu missed refreshes, %llu frames caught up, %llu audio underruns",
                 static_cast<unsigned long long>(session->timing.missed_total),
                 static_cast<unsigned long long>(session->timing.caught_up_total),
                 static_cast<unsigned long long>(session->audio.underruns));
    }
    session->timing.missed_total = 0;
    session->timing.caught_up_total = 0;
    if (session->rewind != nullptr)
    {
        core_rewind_stop(session->rewind);
    }
    core_session_destroy_texture(session, shell);
    audio_output_destroy(&session->audio);
    libretro_host_unload_core(session->host);   // writes save RAM first
    session->paused = false;
    session->step_once = false;
    session->fast_forward = false;
    session->fast_forward_held = false;
    session->slow_motion_held = false;
    session->slow_motion_turn = 0;
    session->stats = CoreSessionStats{};
}

void core_session_destroy(CoreSession* session, AppShell* shell)
{
    if (session->host != nullptr)
    {
        core_session_stop(session, shell);
        delete session->host;
    }
    if (session->gamepad != nullptr)
    {
        SDL_CloseGamepad(session->gamepad);
    }
    *session = CoreSession{};
}

// ---------------------------------------------------------------------------
// Options
// ---------------------------------------------------------------------------

void core_session_folder_name(const char* content_path, char* out, size_t out_size)
{
    out[0] = '\0';
    if (content_path == nullptr)
    {
        return;
    }
    std::string archive;
    std::string inside;
    if (archive_split_path(content_path, &archive, &inside))
    {
        content_path = archive.c_str();
    }
    const char* end = std::strrchr(content_path, '/');
    if (end == nullptr || end == content_path)
    {
        return;
    }
    const char* start = end - 1;
    while (start > content_path && *(start - 1) != '/')
    {
        start--;
    }
    size_t length = static_cast<size_t>(end - start);
    if (length >= out_size)
    {
        length = out_size - 1;
    }
    std::memcpy(out, start, length);
    out[length] = '\0';
}

// The running core declared (or re-declared) its options: cache them.
void core_session_cache_options(CoreSession* session)
{
    if (session->option_cache == nullptr || session->host->options.serial == session->options_serial)
    {
        return;
    }
    session->options_serial = session->host->options.serial;
    char core[256] = {};
    if (libretro_core_short_name(session->host->core_path, core, sizeof(core)))
    {
        core_options_cache_update(session->option_cache, core, &session->host->options);
    }
}

bool core_session_set_option(CoreSession* session, CoreOptionLayer layer, const char* key, const char* value)
{
    const LibretroOption* option = libretro_options_find(&session->host->options, key);
    if (session->option_store == nullptr || option == nullptr)
    {
        return false;
    }
    if (!core_options_store_set(session->option_store, layer, key, value, option->values[option->default_index].c_str()))
    {
        return false;
    }
    const char* effective = core_options_store_get(session->option_store, key, nullptr);
    return libretro_host_set_option(session->host, key, effective != nullptr ? effective : value);
}

bool core_session_reset_option(CoreSession* session, CoreOptionLayer layer, const char* key)
{
    const LibretroOption* option = libretro_options_find(&session->host->options, key);
    if (session->option_store == nullptr || option == nullptr)
    {
        return false;
    }
    core_options_store_reset(session->option_store, layer, key);
    const char* effective = core_options_store_get(session->option_store, key, nullptr);
    return libretro_host_set_option(session->host, key,
                                    effective != nullptr ? effective : option->values[option->default_index].c_str());
}

// ---------------------------------------------------------------------------
// Start
// ---------------------------------------------------------------------------

std::string core_session_saves_folder(SavesScope scope, const char* core, const char* folder, const char* game)
{
    switch (scope)
    {
        case SavesScope::off:
            return "";
        case SavesScope::folder:
            // A drive's root ("Y:") or no content: the saves directory itself.
            return std::strchr(folder, ':') != nullptr ? "" : folder;
        case SavesScope::core:
            return core;
        case SavesScope::game:
            return std::string(core) + "/" + (game[0] != '\0' ? game : core);
    }
    return core;
}

// Loads the core with the stored option values for this core, folder and
// game (the host applies them as the core declares its options). `folder_of`
// is the content path the folder layer comes from, `game` the game layer's
// name; both nullptr / "" without content.
static bool load_core(CoreSession* session, AppShell* shell, const char* core_path, const char* folder_of, const char* game)
{
    std::vector<LibretroOptionValue> saved;
    char core[256] = {};
    char folder[LIBRETRO_PATH_MAX] = {};
    libretro_core_short_name(core_path, core, sizeof(core));
    core_session_folder_name(folder_of, folder, sizeof(folder));
    if (session->option_store != nullptr)
    {
        core_options_store_set_context(session->option_store, core, folder, game != nullptr ? game : "");
        core_options_store_effective(session->option_store, &saved);
        if (session->skip_stored_options_once)
        {
            host_log(LogLevel::info, "Core options: starting with the core's defaults (%u stored value(s) kept, not used)",
                     static_cast<unsigned>(saved.size()));
            saved.clear();
        }
    }
    session->skip_stored_options_once = false;

    LibretroHostConfig config = {};
    config.core_options_version = session->options_version;
    config.language = session->language;
    config.username = session->username;
    // SCOPED SAVES: SRAM and the core's own files (melonDS DS's SD card) in
    // the same folder, known before retro_set_environment: some cores ask
    // for it there (Andrés, 2026-12-25).
    std::string saves_folder = core_session_saves_folder(session->saves_scope, core, folder, game != nullptr ? game : "");
    std::string states_directory = session->states_directory;
    if (session->own_folder[0] != '\0')
    {
        saves_folder += saves_folder.empty() ? session->own_folder : std::string("/") + session->own_folder;
        states_directory += states_directory.empty() ? std::string() : std::string("/") + session->own_folder;
    }
    std::string save_directory = session->saves_directory;
    if (!save_directory.empty() && !saves_folder.empty())
    {
        save_directory += "/" + saves_folder;
    }
    if (!save_directory.empty() && !host_fs_make_directories(save_directory.c_str()))
    {
        host_log(LogLevel::warning, "Could not make the saves folder %s", save_directory.c_str());
    }
    config.saves_directory = session->saves_directory;
    config.saves_folder = saves_folder.c_str();
    config.save_directory = save_directory.c_str();
    config.states_directory = states_directory.c_str();
    config.system_directory = session->system_directory;
    config.saved_options = saved.data();
    config.saved_option_count = static_cast<uint32_t>(saved.size());
    config.native_pixel_formats = core_session_use_native_pixel_formats(shell);
    // Cores that can make any rate (SameBoy) make the device's: no resampling.
    config.target_sample_rate = static_cast<uint32_t>(audio_output_device_rate(&session->audio_config));
    if (!libretro_host_load_core(session->host, core_path, &config))
    {
        LibretroCoreError error = session->host->load_error;
        if (error != LibretroCoreError::none)
        {
            core_session_set_message(session, "Could not load the core %s: %s", core_path,
                                     libretro_core_error_english(error));
            session->message_key = libretro_core_error_key(error);
        }
        else
        {
            core_session_set_message(session, "Could not load the core %s (see the log)", core_path);
        }
        return false;
    }
    if (!saved.empty())
    {
        host_log(LogLevel::info, "Core options: %u stored value(s) for this core / folder / game",
                 static_cast<unsigned>(saved.size()));
    }
    session->options_serial = 0;
    core_session_cache_options(session);   // declared in retro_set_environment
    return true;
}

// After the game loaded: the texture and the sound. False (core unloaded) if
// the texture couldn't be made.
static bool finish_start(CoreSession* session, AppShell* shell)
{
    // Texture at the core's maximum size, so it rarely needs recreating.
    const retro_game_geometry* geometry = &session->host->av_info.geometry;
    uint32_t width = geometry->max_width > 0 ? geometry->max_width : geometry->base_width;
    uint32_t height = geometry->max_height > 0 ? geometry->max_height : geometry->base_height;
    if (width == 0 || height == 0)
    {
        width = 640;
        height = 480;
    }
    if (!core_session_ensure_texture(session, shell, width, height, core_session_frame_texture_format(session->host)))
    {
        libretro_host_unload_core(session->host);
        return false;
    }

    // No sound is not fatal: the core still runs (the reason is logged).
    audio_output_create(&session->audio, session->host->av_info.timing.sample_rate, &session->audio_config);

    const char* name = session->host->system_info.library_name;
    if (libretro_host_save_unreadable(session->host))
    {
        // An unreadable save must not look like a new game.
        core_session_set_message(session, "Running %s; its save file couldn't be read and won't be written over",
                                 name != nullptr ? name : "core");
        session->message_key = CORE_SESSION_KEY_SAVE_UNREADABLE;
    }
    else
    {
        core_session_set_message(session, "Running %s", name != nullptr ? name : "core");
    }
    return true;
}

bool core_session_start(CoreSession* session, AppShell* shell, const char* core_path, const char* content_path)
{
    core_session_stop(session, shell);
    if (session->host != nullptr)
    {
        session->host->load_error = LibretroCoreError::none;   // this start's reason only
    }
    if (core_path == nullptr || core_path[0] == '\0')
    {
        core_session_set_message(session, "Choose a core first");
        return false;
    }

    // A file inside an archive: extracted (or found in the cache) before the
    // core loads, so a failure leaves nothing to undo.
    const char* content = content_path != nullptr && content_path[0] != '\0' ? content_path : nullptr;
    std::string load_path;
    if (content != nullptr && !content_archive_resolve(content, session->cache_directory, &load_path))
    {
        core_session_set_message(session, "Could not extract %s (see the log)", content);
        return false;
    }

    char game[LIBRETRO_PATH_MAX] = {};
    if (content != nullptr)
    {
        content_archive_game_name(content, game, sizeof(game));
    }
    if (!load_core(session, shell, core_path, content, game))
    {
        return false;
    }

    if (!libretro_host_load_game(session->host, content != nullptr ? load_path.c_str() : nullptr))
    {
        core_session_set_message(session, "The core could not start%s (see the log)", content != nullptr ? " this content" : " without content");
        libretro_host_unload_core(session->host);
        return false;
    }
    return finish_start(session, shell);
}

bool core_session_special_game_name(const char* const* content_paths, uint32_t content_count, char* out, size_t out_size)
{
    if (out_size == 0)
    {
        return false;
    }
    out[0] = '\0';
    std::vector<std::string> names;
    for (uint32_t i = 0; i < content_count; i++)
    {
        char name[LIBRETRO_PATH_MAX] = {};
        if (content_paths[i] == nullptr || content_paths[i][0] == '\0')
        {
            continue;
        }
        if (!content_archive_game_name(content_paths[i], name, sizeof(name)))
        {
            return false;
        }
        names.push_back(name);
    }
    return libretro_join_game_names(&names, out, out_size);
}

bool core_session_start_special(CoreSession* session, AppShell* shell, const char* core_path, const char* subsystem,
                                const char* const* content_paths, uint32_t content_count)
{
    core_session_stop(session, shell);
    if (session->host != nullptr)
    {
        session->host->load_error = LibretroCoreError::none;   // this start's reason only
    }
    if (core_path == nullptr || core_path[0] == '\0')
    {
        core_session_set_message(session, "Choose a core first");
        return false;
    }
    if (content_count == 0 || content_count > LIBRETRO_SUBSYSTEM_ROMS_MAX)
    {
        core_session_set_message(session, "%s: no content files", subsystem != nullptr ? subsystem : "Subsystem");
        return false;
    }

    // Each file on its own: one inside an archive is extracted, a whole
    // archive or a plain file is passed as it is. Before the core loads.
    std::vector<std::string> load_paths(content_count);
    std::vector<const char*> paths(content_count, nullptr);
    const char* first = nullptr;
    for (uint32_t i = 0; i < content_count; i++)
    {
        const char* content = content_paths[i];
        if (content == nullptr || content[0] == '\0')
        {
            continue;   // an optional file left out; the host checks required ones
        }
        if (!content_archive_resolve(content, session->cache_directory, &load_paths[i]))
        {
            core_session_set_message(session, "Could not extract %s (see the log)", content);
            return false;
        }
        paths[i] = load_paths[i].c_str();
        first = first != nullptr ? first : content;
    }

    // Core options: the folder of the first file, the game layer named like
    // the savestates ("SGB + Tetris").
    char game[LIBRETRO_PATH_MAX] = {};
    core_session_special_game_name(content_paths, content_count, game, sizeof(game));
    if (!load_core(session, shell, core_path, first, game))
    {
        return false;
    }

    if (!libretro_host_load_game_special(session->host, subsystem, paths.data(), content_count))
    {
        core_session_set_message(session, "The core could not start %s with these files (see the log)",
                    subsystem != nullptr ? subsystem : "the subsystem");
        libretro_host_unload_core(session->host);
        return false;
    }
    return finish_start(session, shell);
}
