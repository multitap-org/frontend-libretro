// The thumbnail image of a savestate or a picture: the core's last frame cropped,
// scaled and written as a PNG. Used by core_session_states.cpp.

#include "core_session_internal.h"

#include <SDL3/SDL.h>

#include "host_log.h"

// The core's last frame, cropped and scaled (or not: native) as in
// StateThumbnail, as a PNG.
bool core_session_write_thumbnail(const LibretroVideoFrame* video, const StateThumbnail* thumbnail, const char* path)
{
    if (thumbnail == nullptr || thumbnail->width == 0 || thumbnail->height == 0 || video->pixels == nullptr ||
        video->width == 0 || video->height == 0)
    {
        return false;
    }
    // A crop that leaves nothing on an axis is ignored on it (like viewport).
    uint32_t left = thumbnail->crop.left;
    uint32_t top = thumbnail->crop.top;
    uint32_t width = video->width;
    uint32_t height = video->height;
    if (left + thumbnail->crop.right < width)
    {
        width -= left + thumbnail->crop.right;
    }
    else
    {
        left = 0;
    }
    if (top + thumbnail->crop.bottom < height)
    {
        height -= top + thumbnail->crop.bottom;
    }
    else
    {
        top = 0;
    }

    // The frame as the host keeps it (converted or the core's own format);
    // SDL converts while blitting. XRGB1555 is libretro's 0RGB1555.
    SDL_PixelFormat frame_format = SDL_PIXELFORMAT_XRGB8888;
    if (video->format == RETRO_PIXEL_FORMAT_RGB565)
    {
        frame_format = SDL_PIXELFORMAT_RGB565;
    }
    else if (video->format == RETRO_PIXEL_FORMAT_0RGB1555)
    {
        frame_format = SDL_PIXELFORMAT_XRGB1555;
    }
    SDL_Surface* frame = SDL_CreateSurfaceFrom(static_cast<int>(video->width), static_cast<int>(video->height),
                                               frame_format, video->pixels,
                                               static_cast<int>(video->width * video->bytes_per_pixel));
    SDL_Surface* cropped = SDL_CreateSurface(static_cast<int>(width), static_cast<int>(height), SDL_PIXELFORMAT_XRGB8888);
    SDL_Surface* scaled = nullptr;
    bool ok = false;
    if (frame != nullptr && cropped != nullptr)
    {
        SDL_Rect source = {static_cast<int>(left), static_cast<int>(top), static_cast<int>(width), static_cast<int>(height)};
        SDL_Surface* written = nullptr;
        if (SDL_BlitSurface(frame, &source, cropped, nullptr))
        {
            if (thumbnail->native)
            {
                written = cropped;
            }
            else
            {
                scaled = SDL_ScaleSurface(cropped, static_cast<int>(thumbnail->width),
                                          static_cast<int>(thumbnail->height), SDL_SCALEMODE_LINEAR);
                written = scaled;
            }
        }
        ok = written != nullptr && SDL_SavePNG(written, path);
    }
    if (!ok)
    {
        host_log(LogLevel::warning, "Savestate thumbnail: could not write %s: %s", path, SDL_GetError());
    }
    SDL_DestroySurface(scaled);
    SDL_DestroySurface(cropped);
    SDL_DestroySurface(frame);
    return ok;
}
