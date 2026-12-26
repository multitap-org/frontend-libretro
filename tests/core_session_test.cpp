// Checks what CoreSession says itself, without a window (no AppShell: only
// the calls that don't draw), with host-libretro's test core:
//   - a core that can't load: host->load_error's English in `message`, its
//     key in `message_key`; load_error reset by every start;
//   - a state slot whose file is there but unreadable: its load says so
//     (CORE_SESSION_KEY_STATE_UNREADABLE), a save writes over it, and core_session_slot_info marks
//     it unreadable, not unused (POSIX only, not as root).
//
// Usage: frontend_core_session_test <test core> <scratch folder>
// Exit code 0 = all checks passed. Each failure is printed.

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <SDL3/SDL.h>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "core_session.h"
#include "host_fs.h"
#include "host_log.h"
#include "libretro_host.h"
#include "test_check.h"

static void test_slowed_sound()
{
    const int16_t samples[4] = {0, 100, 10, -100};
    std::vector<int16_t> slowed;
    core_session_add_slowed(samples, 2, &slowed);
    check(slowed.size() == 4 * CORE_SESSION_SLOW_MOTION && slowed[0] == 0 && slowed[1] == 100 && slowed[2] == 5 && slowed[3] == 0 &&
              slowed[4] == 10 && slowed[5] == -100 && slowed[6] == 10 && slowed[7] == -100,
          "slow motion: the sound twice as long, straight lines between its samples");
}

static void test_start_errors(const char* core_path)
{
    CoreSession session;
    check(core_session_create(&session), "start: session created");
    check(!core_session_start(&session, nullptr, "/no/such/folder/missing_core.so", nullptr),
          "start: a missing core fails");
    check(session.host->load_error == LibretroCoreError::cant_load &&
              std::strcmp(session.message_key, libretro_core_error_key(LibretroCoreError::cant_load)) == 0,
          "start: the reason's key is given");
    check(std::strstr(session.message, libretro_core_error_english(LibretroCoreError::cant_load)) != nullptr,
          "start: and its English");
    check(!core_session_start(&session, nullptr, "", nullptr), "start: no core fails");
    check(session.host->load_error == LibretroCoreError::none && session.message_key[0] == '\0',
          "start: the older refusal is reset, not shown again");

    // The core already loaded by another host in this process.
    LibretroHost* other = new LibretroHost{};
    LibretroHostConfig config;
    check(libretro_host_load_core(other, core_path, &config), "start: another host runs the core");
    check(!core_session_start(&session, nullptr, core_path, nullptr) &&
              std::strcmp(session.message_key, libretro_core_error_key(LibretroCoreError::already_loaded)) == 0,
          "start: a core loaded elsewhere says already_loaded");
    libretro_host_unload_core(other);
    delete other;
    core_session_destroy(&session, nullptr);
}

#if !defined(_WIN32)
static void test_unreadable_state(const char* core_path, const std::string* scratch)
{
    if (geteuid() == 0)
    {
        std::printf("note: running as root, the unreadable state checks are skipped\n");
        return;
    }
    std::string states = *scratch + "/states";
    char core_name[256] = {};
    check(libretro_core_short_name(core_path, core_name, sizeof(core_name)), "state: the core's short name");
    std::string state_folder = states + "/" + core_name;
    chmod(state_folder.c_str(), 0700);   // an earlier run that failed may have left it closed
    host_fs_make_directories(state_folder.c_str());

    CoreSession session;
    check(core_session_create(&session), "state: session created");
    // Started by hand (core_session_start needs a window for its texture).
    LibretroHostConfig config;
    config.states_directory = states.c_str();
    check(libretro_host_load_core(session.host, core_path, &config) && libretro_host_load_game(session.host, nullptr),
          "state: test core running");
    session.state_slot = 1;
    char path[LIBRETRO_PATH_MAX] = {};
    check(libretro_host_state_path(session.host, 1, path, sizeof(path)), "state: slot 1's path");
    host_fs_remove_file(path);
    StateSlotInfo info;
    check(core_session_slot_info(&session, 1, &info) && !info.used && !info.unreadable, "state: no file, empty");
    check(core_session_save_state(&session, nullptr) && session.message_key[0] == '\0', "state: slot 1 saved");
    check(core_session_slot_info(&session, 1, &info) && info.used && !info.unreadable, "state: slot 1 used");

    chmod(path, 0);
    check(core_session_slot_info(&session, 1, &info) && !info.used && info.unreadable,
          "state: a file without read permission is unreadable, not empty");
    check(!core_session_load_state(&session) &&
              std::strcmp(session.message_key, CORE_SESSION_KEY_STATE_UNREADABLE) == 0,
          "state: its load fails, saying unreadable");
    check(core_session_save_state(&session, nullptr) && session.message_key[0] == '\0',
          "state: the player may save over it");
    check(core_session_slot_info(&session, 1, &info) && info.used && !info.unreadable && core_session_load_state(&session),
          "state: and it reads and loads again");

    session.state_slot = 2;
    chmod(state_folder.c_str(), 0);
    check(core_session_slot_info(&session, 2, &info) && !info.used && info.unreadable,
          "state: a slot in a folder that can't be entered is unreadable");
    chmod(state_folder.c_str(), 0700);
    session.state_slot = 3;
    char missing[LIBRETRO_PATH_MAX] = {};
    libretro_host_state_path(session.host, 3, missing, sizeof(missing));
    host_fs_remove_file(missing);
    check(!core_session_load_state(&session) && session.message_key[0] == '\0',
          "state: a missing slot fails without the unreadable key");

    libretro_host_unload_core(session.host);
    core_session_destroy(&session, nullptr);
}
#endif

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::printf("FAIL usage: frontend_core_session_test <test core> <scratch folder>\n");
        return 1;
    }
    host_log_set_min_level(LogLevel::warning);
    // No window: the native pixel formats aren't asked of a renderer.
    SDL_setenv_unsafe("MULTITAP_CONVERT_PIXELS", "1", 1);
    std::string scratch = argv[2];
    host_fs_make_directories(scratch.c_str());
    test_slowed_sound();
    test_start_errors(argv[1]);
#if !defined(_WIN32)
    test_unreadable_state(argv[1], &scratch);
#endif
    return test_result("core session");
}
