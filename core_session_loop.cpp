// The session's work every loop: SDL events, timing, pads, fast forward, running the
// core's frames and waiting for the next. Lifecycle: core_session.cpp; the picture:
// core_session_video.cpp.

#include "core_session_internal.h"

#include <SDL3/SDL.h>

#include "app_shell.h"

bool core_session_handle_event(CoreSession* session, AppShell* shell, const SDL_Event* event, bool keyboard_for_joypad)
{
    // Keys and typed text go to the core too while the game has the keyboard.
    keyboard_input_handle_event(&session->keyboard, event, session->host);
    bool keyboard_enabled = keyboard_for_joypad;
    if (!session->external_pads)
    {
        fixed_input_handle_event(&session->fixed_input, event, keyboard_enabled, session->gamepad);
    }

    // Fast forward while Space is held. A key-up always counts, so focus moving
    // to a text field mid-press can't leave it stuck on.
    if (!session->external_pads && (event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_KEY_UP) &&
        event->key.scancode == SDL_SCANCODE_SPACE)
    {
        if (event->type == SDL_EVENT_KEY_UP)
        {
            session->fast_forward_held = false;
        }
        else if (keyboard_enabled && !event->key.repeat)
        {
            session->fast_forward_held = true;
        }
    }
    if (event->type == SDL_EVENT_WINDOW_FOCUS_LOST && event->window.windowID == SDL_GetWindowID(shell->window))
    {
        session->fast_forward_held = false;   // the key-up goes to another window
    }

    if ((event->type == SDL_EVENT_WINDOW_FOCUS_LOST || event->type == SDL_EVENT_WINDOW_FOCUS_GAINED) &&
        event->window.windowID == SDL_GetWindowID(shell->window))
    {
        audio_output_set_background(&session->audio, event->type == SDL_EVENT_WINDOW_FOCUS_LOST);
    }
    if (event->type == SDL_EVENT_AUDIO_DEVICE_ADDED || event->type == SDL_EVENT_AUDIO_DEVICE_REMOVED)
    {
        if (!event->adevice.recording)
        {
            audio_output_devices_changed(&session->audio);
        }
    }
    if (event->type == SDL_EVENT_GAMEPAD_ADDED && session->gamepad == nullptr && !session->external_pads)
    {
        session->gamepad = SDL_OpenGamepad(event->gdevice.which);
    }
    if (event->type == SDL_EVENT_GAMEPAD_REMOVED && session->gamepad != nullptr &&
        SDL_GetGamepadID(session->gamepad) == event->gdevice.which)
    {
        SDL_CloseGamepad(session->gamepad);
        session->gamepad = nullptr;
    }
    return false;
}

void core_session_set_pads(CoreSession* session, const uint16_t buttons[LIBRETRO_MAX_PORTS],
                           const int16_t analog[LIBRETRO_MAX_PORTS][2][2])
{
    session->external_pads = true;
    for (unsigned port = 0; port < LIBRETRO_MAX_PORTS; port++)
    {
        session->pads.joypad_buttons[port] = buttons[port];
        for (int stick = 0; stick < 2; stick++)
        {
            session->pads.analog[port][stick][0] = analog[port][stick][0];
            session->pads.analog[port][stick][1] = analog[port][stick][1];
        }
    }
}

bool core_session_fast_forwarding(const CoreSession* session)
{
    return core_session_running(session) && !session->paused && (session->fast_forward || session->fast_forward_held);
}

void core_session_update(CoreSession* session, AppShell* shell, bool keyboard_for_core)
{
    keyboard_input_update(&session->keyboard, keyboard_for_core, session->host, &shell->text_input);

    bool running = core_session_running(session);
    // vsync_forced comes from the swapchain as it is now (set_vsync below may
    // change it; the next loop sees the result).
    frame_timing_update(&session->timing, running, running ? session->host->av_info.timing.fps : 0.0,
                        app_shell_display_refresh_hz(shell), app_shell_vsync_forced(shell));
    // Missed refreshes (and the catch-up frames for them) only count while
    // core frames run: a paused or minimized game has nothing to make up.
    bool minimized = (SDL_GetWindowFlags(shell->window) & SDL_WINDOW_MINIMIZED) != 0;
    // Fast forward runs loops of its own length on purpose: not a missed refresh.
    frame_timing_measure(&session->timing,
                         running && !session->paused && !minimized && !core_session_fast_forwarding(session));
    bool vsync = session->timing.effective == TimingMode::vsync;
    if (!app_shell_set_vsync(shell, vsync))
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not switch vsync %s", vsync ? "on" : "off");
    }
    // DRC in both modes. Vsync: on top of display Hz / core fps. Exact: on top
    // of ratio 1, because the frame timer (SDL_GetTicksNS) and the audio device
    // clock differ by tens of ppm, enough to drain or fill the queue in minutes.
    // DRC can be turned off in the frontend's settings (then only the base speed applies).
    audio_output_configure(&session->audio, &session->audio_config);
    audio_output_set_speed(&session->audio, frame_timing_audio_ratio(&session->timing),
                           session->audio_config.rate_control);
}

// How long one loop may spend running core frames while fast-forwarding: a
// share of the period the loop is paced at (the display's refresh in Vsync,
// the core's frame in Exact).
static uint64_t fast_forward_budget_ns(const CoreSession* session)
{
    double rate = session->timing.effective == TimingMode::vsync ? session->timing.display_hz : session->timing.core_fps;
    if (rate <= 0.0)
    {
        rate = 60.0;
    }
    return static_cast<uint64_t>(CORE_SESSION_FAST_FORWARD_BUDGET * 1e9 / rate);
}

// The DVR is open: the game waits; PLAY runs the recorded frames, one per
// frame due, heard and shown like the game's.
static CoreSessionFrame run_dvr_frame(CoreSession* session, AppShell* shell)
{
    if (!core_rewind_dvr_tick(session->rewind))
    {
        return CoreSessionFrame::skipped;
    }
    audio_output_set_sample_rate(&session->audio, session->host->av_info.timing.sample_rate);
    audio_output_push(&session->audio, session->host->audio.samples, session->host->audio.frames);
    const LibretroVideoFrame* video = &session->host->video;
    if (video->width > 0 && video->height > 0)
    {
        core_session_ensure_texture(session, shell, video->width, video->height, core_session_frame_texture_format(session->host));
    }
    return CoreSessionFrame::ran;
}

CoreSessionFrame core_session_run_frame(CoreSession* session, AppShell* shell, const LibretroInputState* pointer,
                                        bool keyboard_for_joypad)
{
    // The due check is a loop tick, not "the core will run": it comes BEFORE
    // the paused/minimized checks on purpose, so the Exact timer keeps
    // advancing while paused. With vsync off, frame_timing_wait() is the only
    // thing throttling the loop; if the timer stood still, a paused session
    // would spin at 100% CPU. Don't move it below those checks.
    if (!frame_timing_frame_due(&session->timing))
    {
        return CoreSessionFrame::skipped;
    }
    if (!core_session_running(session))
    {
        return CoreSessionFrame::skipped;
    }
    if (session->rewind != nullptr && session->rewind->dvr_open)
    {
        return run_dvr_frame(session, shell);
    }
    if (session->paused && !session->step_once)
    {
        return CoreSessionFrame::skipped;
    }
    // Minimized: nothing is presented, so vsync wouldn't pace the core.
    if (SDL_GetWindowFlags(shell->window) & SDL_WINDOW_MINIMIZED)
    {
        // The queue runs dry on purpose: clear it so restoring isn't an underrun.
        audio_output_clear(&session->audio);
        return CoreSessionFrame::skipped;
    }
    session->step_once = false;

    LibretroInputState input = {};
    if (session->external_pads)
    {
        for (unsigned port = 0; port < LIBRETRO_MAX_PORTS; port++)
        {
            input.joypad_buttons[port] = session->pads.joypad_buttons[port];
            for (int stick = 0; stick < 2; stick++)
            {
                input.analog[port][stick][0] = session->pads.analog[port][stick][0];
                input.analog[port][stick][1] = session->pads.analog[port][stick][1];
            }
        }
    }
    else
    {
        fixed_input_read(&session->fixed_input, &input, keyboard_for_joypad,
                         session->gamepad);
    }
    keyboard_input_read(&session->keyboard, &input);
    if (pointer != nullptr)
    {
        for (unsigned port = 0; port < LIBRETRO_MAX_PORTS; port++)
        {
            input.cursor[port] = pointer->cursor[port];
        }
    }

    libretro_host_set_input(session->host, &input);

    // The frame, plus the ones a missed refresh lost (Vsync catch-up,
    // frame_timing.h). Each one's audio is queued; only the last picture is
    // uploaded and shown. Fast forward instead runs frames until its budget
    // is used up, silently.
    bool fast = core_session_fast_forwarding(session);
    libretro_host_set_fast_forward(session->host, fast);
    uint64_t loop_started = SDL_GetTicksNS();
    uint64_t budget = fast ? fast_forward_budget_ns(session) : 0;
    uint32_t frames = 1 + (session->paused ? 0 : session->timing.catch_up_frames);
    for (uint32_t i = 0; fast || i < frames; i++)
    {
        uint64_t frame_started = SDL_GetTicksNS();
        if (fast && i > 0 && frame_started - loop_started >= budget)
        {
            break;
        }
        if (session->rewind != nullptr)
        {
            core_rewind_before_frame(session->rewind, &input);
        }
        libretro_host_run_frame(session->host);
        uint64_t frame_ns = SDL_GetTicksNS() - frame_started;
        session->stats.frames++;
        session->stats.run_ns += frame_ns;
        if (session->rewind != nullptr)
        {
            core_rewind_after_frame(session->rewind, frame_ns);
        }

        if (session->host->shutdown_requested)
        {
            core_session_stop(session, shell);
            core_session_set_message(session, "The core asked to shut down (RETRO_ENVIRONMENT_SHUTDOWN)");
            return CoreSessionFrame::shut_down;
        }

        // A core may change its sample rate (SET_SYSTEM_AV_INFO): follow it first.
        // Single-stepping stays silent: one frame of audio after a gap is just a blip.
        audio_output_set_sample_rate(&session->audio, session->host->av_info.timing.sample_rate);
        if (!session->paused && !fast)
        {
            audio_output_push(&session->audio, session->host->audio.samples, session->host->audio.frames);
            if (session->capture_audio && session->host->audio.frames > 0)
            {
                const int16_t* samples = session->host->audio.samples;
                session->captured_audio.insert(session->captured_audio.end(), samples,
                                               samples + session->host->audio.frames * 2);
            }
        }
    }
    if (fast)
    {
        // Muted: an empty queue isn't an underrun after a clear, and normal
        // speed starts again from a fresh cushion.
        audio_output_clear(&session->audio);
    }

    core_session_cache_options(session);   // a core may declare its options again at runtime

    // A core may grow its image at runtime (SET_SYSTEM_AV_INFO).
    const LibretroVideoFrame* video = &session->host->video;
    if (video->width > 0 && video->height > 0)
    {
        core_session_ensure_texture(session, shell, video->width, video->height, core_session_frame_texture_format(session->host));
    }
    return CoreSessionFrame::ran;
}

void core_session_wait(const CoreSession* session)
{
    frame_timing_wait(&session->timing);
}
