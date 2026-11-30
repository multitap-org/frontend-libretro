#pragma once

// What the core_session*.cpp files share (not for frontends: core_session.h is
// their API). core_session.cpp is the lifecycle, core_session_loop.cpp what
// runs every loop, core_session_video.cpp the picture on the GPU,
// core_session_states.cpp the savestates, core_session_thumbnail.cpp the
// thumbnail image.

#include "core_session.h"
#include "host_log.h"

// What the last start/stop/state call did, formatted into session->message
// and logged.
void core_session_set_message(CoreSession* session, const char* format, ...) HOST_PRINTF_FORMAT(2, 3);

// The running core declared (or re-declared) its options: cache them.
void core_session_cache_options(CoreSession* session);

// The video texture's helpers (core_session_video.cpp).
void core_session_destroy_texture(CoreSession* session, AppShell* shell);
bool core_session_ensure_texture(CoreSession* session, AppShell* shell, uint32_t width, uint32_t height,
                                 FramePixelFormat format);
FramePixelFormat core_session_frame_texture_format(const LibretroHost* host);
void core_session_fit_texture(CoreSession* session, AppShell* shell);
bool core_session_use_native_pixel_formats(const AppShell* shell);

// The core's last frame, cropped and scaled (or not: native) as in
// StateThumbnail, as a PNG (core_session_thumbnail.cpp).
bool core_session_write_thumbnail(const LibretroVideoFrame* video, const StateThumbnail* thumbnail, const char* path);
