// Savestate slots (save, load, slot info, change slot) and the picture snapshot.
// The thumbnail's image is written by core_session_thumbnail.cpp.

#include "core_session_internal.h"

#include <cstdio>

#include <SDL3/SDL.h>

#include "host_fs.h"

// A state file's thumbnail: the state's path + ".png".
static void thumbnail_path(const char* state_path, char* out, size_t out_size)
{
    std::snprintf(out, out_size, "%s.png", state_path);
}

bool core_session_save_state(CoreSession* session, const StateThumbnail* thumbnail)
{
    if (!core_session_running(session))
    {
        return false;
    }
    if (!libretro_host_save_state(session->host, session->state_slot))
    {
        if (libretro_host_state_unreadable(session->host, session->state_slot))
        {
            core_session_set_message(session, "State slot %u couldn't be read: it isn't saved over",
                                     session->state_slot);
            session->message_key = CORE_SESSION_KEY_STATE_UNREADABLE;
        }
        else
        {
            core_session_set_message(session, "Could not save state slot %u (see the log)", session->state_slot);
        }
        return false;
    }
    char state_path[LIBRETRO_PATH_MAX] = {};
    if (libretro_host_state_path(session->host, session->state_slot, state_path, sizeof(state_path)))
    {
        char path[LIBRETRO_PATH_MAX + 8] = {};
        thumbnail_path(state_path, path, sizeof(path));
        if (!core_session_write_thumbnail(&session->host->video, thumbnail, path))
        {
            SDL_RemovePath(path);   // never another state's picture
        }
    }
    core_session_set_message(session, "Saved state slot %u", session->state_slot);
    return true;
}

bool core_session_save_picture(const CoreSession* session, const StateThumbnail* thumbnail, const char* path)
{
    if (!core_session_running(session))
    {
        return false;
    }
    return core_session_write_thumbnail(&session->host->video, thumbnail, path);
}

bool core_session_slot_info(const CoreSession* session, uint32_t slot, StateSlotInfo* info)
{
    *info = StateSlotInfo{};
    char path[LIBRETRO_PATH_MAX] = {};
    if (!core_session_running(session) || !libretro_host_state_path(session->host, slot, path, sizeof(path)))
    {
        return false;
    }
    // host_fs_access, not "is there a file": a state in a folder that can't
    // be entered looks missing to a stat, and must not look like an empty slot.
    HostFsAccess access = host_fs_access(path);
    if (access == HostFsAccess::unreadable)
    {
        info->unreadable = true;
        return true;
    }
    SDL_PathInfo path_info = {};
    if (access == HostFsAccess::readable && SDL_GetPathInfo(path, &path_info) && path_info.type == SDL_PATHTYPE_FILE)
    {
        info->used = true;
        info->modified = path_info.modify_time;
        thumbnail_path(path, info->thumbnail_path, sizeof(info->thumbnail_path));
        info->has_thumbnail = host_fs_exists(info->thumbnail_path);
    }
    return true;
}

bool core_session_load_state(CoreSession* session)
{
    if (!core_session_running(session))
    {
        return false;
    }
    if (!libretro_host_load_state(session->host, session->state_slot))
    {
        if (libretro_host_state_unreadable(session->host, session->state_slot))
        {
            core_session_set_message(session, "State slot %u couldn't be read", session->state_slot);
            session->message_key = CORE_SESSION_KEY_STATE_UNREADABLE;
        }
        else
        {
            core_session_set_message(session, "Could not load state slot %u (see the log)", session->state_slot);
        }
        return false;
    }
    // What was queued belongs to the time before the load.
    audio_output_clear(&session->audio);
    core_session_set_message(session, "Loaded state slot %u", session->state_slot);
    return true;
}

void core_session_change_slot(CoreSession* session, int32_t delta, uint32_t first, uint32_t last)
{
    if (last < first)
    {
        return;
    }
    int32_t start = static_cast<int32_t>(first);
    int32_t slots = static_cast<int32_t>(last - first + 1);
    int32_t index = static_cast<int32_t>(session->state_slot) - start + delta;
    session->state_slot = static_cast<uint32_t>(start + (index % slots + slots) % slots);
}
