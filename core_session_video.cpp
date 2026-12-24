// The core's picture on the GPU: the texture (create, size), the upload of each frame,
// a copy into another texture, and the pixel formats. The rest of the session:
// core_session.cpp and the files named after it.

#include "core_session_internal.h"

#include <cstring>

#include <SDL3/SDL.h>

#include "app_shell.h"
#include "host_log.h"

void core_session_destroy_texture(CoreSession* session, AppShell* shell)
{
    video_texture_destroy(&session->texture, shell);   // waits for the GPU: it may still be drawing it
    session->uploaded_serial = 0;
}

FramePixelFormat core_session_pixel_format(retro_pixel_format format)
{
    switch (format)
    {
        case RETRO_PIXEL_FORMAT_RGB565:   return FramePixelFormat::rgb565;
        case RETRO_PIXEL_FORMAT_0RGB1555: return FramePixelFormat::xrgb1555;
        default:                          return FramePixelFormat::xrgb8888;
    }
}

// Whether the host should keep frames in the core's own format (uploaded as
// is) or convert them to XRGB8888 (the software fallback): native when this
// GPU takes all three formats. MULTITAP_CONVERT_PIXELS=1 forces the fallback
// (to test it, or compare the two).
bool core_session_use_native_pixel_formats(const AppShell* shell)
{
    const char* force = SDL_getenv("MULTITAP_CONVERT_PIXELS");
    if (force != nullptr && std::strcmp(force, "1") == 0)
    {
        return false;
    }
    return video_texture_format_supported(shell, FramePixelFormat::rgb565) &&
           video_texture_format_supported(shell, FramePixelFormat::xrgb1555) &&
           video_texture_format_supported(shell, FramePixelFormat::xrgb8888);
}

// The texture format the host's frames come in: the core's format when the
// host keeps it native, XRGB8888 when it converts.
FramePixelFormat core_session_frame_texture_format(const LibretroHost* host)
{
    return host->native_pixel_formats ? core_session_pixel_format(host->pixel_format) : FramePixelFormat::xrgb8888;
}

// Makes sure the texture can hold width x height in `format`. Recreating it
// waits for the GPU, so it's sized to the core's maximum geometry up front
// (and the format only changes if the core changes its pixel format).
bool core_session_ensure_texture(CoreSession* session, AppShell* shell, uint32_t width, uint32_t height,
                                 FramePixelFormat format)
{
    VideoTexture* texture = &session->texture;
    if (video_texture_created(texture) && width <= texture->capacity_width && height <= texture->capacity_height &&
        texture->format == format)
    {
        return true;
    }
    uint32_t new_width = width > texture->capacity_width ? width : texture->capacity_width;
    uint32_t new_height = height > texture->capacity_height ? height : texture->capacity_height;

    core_session_destroy_texture(session, shell);
    // Opaque: a core's picture has no alpha (native frames leave those bits unused).
    if (!video_texture_create(texture, shell, new_width, new_height, format, true))
    {
        core_session_set_message(session, "Could not create a %ux%u texture for the core's video", new_width, new_height);
        return false;
    }
    host_log(LogLevel::info, "Core video texture: %ux%u, %s", new_width, new_height,
             session->host->native_pixel_formats ? "the core's own pixel format" : "converted to XRGB8888");
    return true;
}

// Grows the texture to the size of the core's last frame (a core may do that
// at runtime). Nothing if there is no frame yet.
void core_session_fit_texture(CoreSession* session, AppShell* shell)
{
    const LibretroVideoFrame* video = &session->host->video;
    if (video->width > 0 && video->height > 0)
    {
        core_session_ensure_texture(session, shell, video->width, video->height, core_session_frame_texture_format(session->host));
    }
}

void core_session_upload_video(CoreSession* session, AppShell* shell)
{
    const LibretroVideoFrame* video = &session->host->video;
    if (!core_session_running(session) || video->pixels == nullptr || video->serial == session->uploaded_serial)
    {
        return;
    }
    // A frame in another format than the texture (the core changed it) waits
    // for run_frame's core_session_ensure_texture.
    if (video->bytes_per_pixel != session->texture.bytes_per_pixel ||
        (session->host->native_pixel_formats ? core_session_pixel_format(video->format) : FramePixelFormat::xrgb8888) !=
            session->texture.format)
    {
        return;
    }
    if (!app_shell_acquire(shell))
    {
        return;   // no frame this time (e.g. swapchain being recreated); try next frame
    }
    uint64_t started = SDL_GetTicksNS();
    if (video_texture_upload(&session->texture, shell, video->pixels, video->width, video->height))
    {
        session->uploaded_serial = video->serial;
        session->stats.uploads++;
        session->stats.upload_ns += SDL_GetTicksNS() - started;
    }
}

bool core_session_copy_picture(CoreSession* session, AppShell* shell, VideoTexture* target)
{
    const LibretroVideoFrame* video = &session->host->video;
    if (!core_session_running(session) || video->pixels == nullptr || video->width == 0 || video->height == 0)
    {
        return false;
    }
    FramePixelFormat format = core_session_frame_texture_format(session->host);
    if (video->bytes_per_pixel != (format == FramePixelFormat::xrgb8888 ? 4u : 2u))
    {
        return false;   // the core just changed its format: run_frame catches up first
    }
    if (!video_texture_created(target) || target->format != format || video->width > target->capacity_width ||
        video->height > target->capacity_height)
    {
        // Sized like the session's texture (the core's maximum), so it's made once.
        uint32_t width = session->texture.capacity_width > video->width ? session->texture.capacity_width : video->width;
        uint32_t height = session->texture.capacity_height > video->height ? session->texture.capacity_height : video->height;
        video_texture_destroy(target, shell);
        if (!video_texture_create(target, shell, width, height, format, true))
        {
            return false;
        }
    }
    return app_shell_acquire(shell) && video_texture_upload(target, shell, video->pixels, video->width, video->height);
}
