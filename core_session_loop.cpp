// The session's work every loop: SDL events, timing, pads, fast forward, running the
// core's frames and waiting for the next. Lifecycle: core_session.cpp; the picture:
// core_session_video.cpp.

#include "core_session_internal.h"

#include <SDL3/SDL.h>

#include "app_shell.h"
#include "host_log.h"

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

// The RetroPad of every port, buttons and sticks, copied into `to`.
static void copy_pads(LibretroInputState* to, const uint16_t buttons[LIBRETRO_MAX_PORTS],
                      const int16_t analog[LIBRETRO_MAX_PORTS][2][2])
{
    for (unsigned port = 0; port < LIBRETRO_MAX_PORTS; port++)
    {
        to->joypad_buttons[port] = buttons[port];
        for (int stick = 0; stick < 2; stick++)
        {
            to->analog[port][stick][0] = analog[port][stick][0];
            to->analog[port][stick][1] = analog[port][stick][1];
        }
    }
}

void core_session_set_pads(CoreSession* session, const uint16_t buttons[LIBRETRO_MAX_PORTS],
                           const int16_t analog[LIBRETRO_MAX_PORTS][2][2])
{
    session->external_pads = true;
    copy_pads(&session->pads, buttons, analog);
}

bool core_session_fast_forwarding(const CoreSession* session)
{
    return core_session_running(session) && !session->paused && (session->fast_forward || session->fast_forward_held);
}

bool core_session_slow_motion(const CoreSession* session)
{
    bool dvr = session->rewind != nullptr && session->rewind->dvr_open;
    return session->slow_motion_held && core_session_running(session) && !session->paused && !dvr &&
           !core_session_fast_forwarding(session);
}

bool core_session_own_speed(const CoreSession* session)
{
    return !core_session_fast_forwarding(session) && !core_session_slow_motion(session);
}

double core_session_target_fps(const CoreSession* session)
{
    double fps = session->host->av_info.timing.fps;
    return core_session_slow_motion(session) ? fps / static_cast<double>(CORE_SESSION_SLOW_MOTION) : fps;
}

void core_session_add_slowed(const int16_t* samples, size_t frames, std::vector<int16_t>* to)
{
    constexpr int32_t STEPS = static_cast<int32_t>(CORE_SESSION_SLOW_MOTION);
    for (size_t i = 0; i < frames; i++)
    {
        const int16_t* pair = samples + i * 2;
        const int16_t* next = i + 1 < frames ? pair + 2 : pair;
        for (int32_t step = 0; step < STEPS; step++)
        {
            for (int32_t side = 0; side < 2; side++)
            {
                int32_t from = pair[side];
                to->push_back(static_cast<int16_t>(from + (next[side] - from) * step / STEPS));
            }
        }
    }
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
    // Fast forward runs loops of its own length on purpose: not a missed
    // refresh. Slow motion has nothing to catch up with.
    frame_timing_measure(&session->timing, running && !session->paused && !minimized && core_session_own_speed(session));
    bool vsync = session->timing.effective == TimingMode::vsync;
    if (!app_shell_set_vsync(shell, vsync))
    {
        host_log(LogLevel::error, "Could not switch vsync %s", vsync ? "on" : "off");
    }
    // DRC in both modes. Vsync: on top of display Hz / core fps. Exact: on top
    // of ratio 1, because the frame timer (SDL_GetTicksNS) and the audio device
    // clock differ by tens of ppm, enough to drain or fill the queue in minutes.
    // DRC can be turned off in the frontend's settings (then only the base speed applies).
    audio_output_configure(&session->audio, &session->audio_config);
    // In slow motion its sound lasts longer, played slower.
    double slower = core_session_slow_motion(session) ? static_cast<double>(CORE_SESSION_SLOW_MOTION) : 1.0;
    audio_output_set_speed(&session->audio, frame_timing_audio_ratio(&session->timing) / slower,
                           session->audio_config.rate_control);
    double fps = session->timing.core_fps;
    audio_output_set_period(&session->audio, fps > 0.0 ? 1.0 / fps : 0.0);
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

// Slow motion: the last core frame's sound goes out in as many parts as frames
// due it lasts, one each, so the queue is fed as evenly as at the game's speed.
static void push_slow_part(CoreSession* session, uint32_t part)
{
    size_t frames = session->host->audio.frames;
    size_t from = frames * part / CORE_SESSION_SLOW_MOTION;
    size_t to = frames * (part + 1) / CORE_SESSION_SLOW_MOTION;
    audio_output_push(&session->audio, session->host->audio.samples + from * 2, to - from);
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
    core_session_fit_texture(session, shell);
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
    if (!session->run_minimized && (SDL_GetWindowFlags(shell->window) & SDL_WINDOW_MINIMIZED) != 0)
    {
        // The queue runs dry on purpose: clear it so restoring isn't an underrun.
        audio_output_clear(&session->audio);
        return CoreSessionFrame::skipped;
    }
    session->step_once = false;

    bool slow = core_session_slow_motion(session);
    uint32_t turn = slow ? session->slow_motion_turn : 0;
    session->slow_motion_turn = slow ? (turn + 1) % CORE_SESSION_SLOW_MOTION : 0;
    if (turn > 0)
    {
        push_slow_part(session, turn);
        return CoreSessionFrame::skipped;
    }

    LibretroInputState input = {};
    if (session->external_pads)
    {
        copy_pads(&input, session->pads.joypad_buttons, session->pads.analog);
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
    uint32_t frames = 1 + (session->paused || slow ? 0 : session->timing.catch_up_frames);
    for (uint32_t i = 0; fast || i < frames; i++)
    {
        uint64_t frame_started = SDL_GetTicksNS();
        if (fast && i > 0 && frame_started - loop_started >= budget)
        {
            break;
        }
        CoreSessionDrive drive = CoreSessionDrive::own;
        if (session->driver != nullptr)
        {
            drive = session->driver(session->driver_user, session->host, &input);
        }
        if (drive == CoreSessionDrive::waited)
        {
            if (i == 0)
            {
                return CoreSessionFrame::skipped;
            }
            break;
        }
        // Linked to a second console: no rewind (it can't go back alone),
        // and no recording or AUTO measuring meanwhile. The same for a frame
        // the driver ran: going back is its business.
        bool rewinds = session->rewind != nullptr && !libretro_host_linked(session->host) && drive == CoreSessionDrive::own;
        if (rewinds)
        {
            core_rewind_before_frame(session->rewind, &input);
        }
        if (drive == CoreSessionDrive::own)
        {
            libretro_host_run_frame(session->host);
        }
        uint64_t frame_ns = SDL_GetTicksNS() - frame_started;
        session->stats.frames++;
        session->stats.run_ns += frame_ns;
        if (rewinds)
        {
            core_rewind_after_frame(session->rewind, frame_ns);
        }
        else if (session->rewind != nullptr)
        {
            core_rewind_ran_unrecorded(session->rewind);   // its next state starts afresh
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
        if (slow)
        {
            push_slow_part(session, 0);
            if (session->capture_audio)
            {
                core_session_add_slowed(session->host->audio.samples, session->host->audio.frames, &session->captured_audio);
            }
        }
        else if (!session->paused && !fast)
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
    core_session_fit_texture(session, shell);
    return CoreSessionFrame::ran;
}

void core_session_wait(const CoreSession* session)
{
    frame_timing_wait(&session->timing);
}
