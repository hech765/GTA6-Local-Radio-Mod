#include "common.hpp"
#include "engine_hooks.hpp"
#include "hook.hpp"
#include "station_manager.hpp"

#include <atomic>
#include <memory>

namespace {

HMODULE g_self = nullptr;
HANDLE g_instance_mutex = nullptr;
HANDLE g_boot_thread = nullptr;
std::atomic<bool> g_quit{false};
std::unique_ptr<lr::StationManager> g_manager;

bool sleep_interruptible(int total_ms) {
    for (int elapsed = 0; elapsed < total_ms; elapsed += 100) {
        if (g_quit.load(std::memory_order_relaxed)) return false;
        Sleep(100);
    }
    return !g_quit.load(std::memory_order_relaxed);
}

DWORD WINAPI boot_thread_proc(LPVOID) {
    auto dir = lr::module_dir(g_self);
    lr::Logger::init(dir / "local_radio.log");
    lr::Logger::write("GTA6 Local Multi-Station Radio v1.2.0 starting...");

    // Single active instance per game process
    wchar_t mname[64];
    swprintf(mname, 64, L"Local\\GTA6LocalRadio_%lu", GetCurrentProcessId());
    g_instance_mutex = CreateMutexW(nullptr, FALSE, mname);
    if (!g_instance_mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        lr::Logger::write("boot: another instance is already loaded in this process; exiting");
        if (g_instance_mutex) { CloseHandle(g_instance_mutex); g_instance_mutex = nullptr; }
        return 0;
    }

    // 1. Initialize config, scan stations & icons early while the game is booting
    g_manager = std::make_unique<lr::StationManager>(dir);
    auto stations = g_manager->initialize();
    if (stations.empty()) {
        lr::Logger::write("boot: no stations with music found; add audio files inside 'stations\\<StationName>\\' and restart");
        return 0;
    }

    // 2. Locate GTA VI 1.0.2.1 game image by code signature
    uintptr_t image = 0;
    size_t img_size = 0;
    std::string img_name;
    while (!g_quit.load(std::memory_order_relaxed)) {
        image = lr::hook::find_game_image(&img_size, &img_name);
        if (image) break;
        if (!sleep_interruptible(1000)) return 0;
    }
    if (!image) return 0;
    lr::Logger::write("boot: found GTA VI 1.0.2.1 image '%s' at 0x%llX (size 0x%zX)",
                      img_name.c_str(), static_cast<unsigned long long>(image), img_size);

    // 3. Wait until radio manager, template station, UI table, and texture slots are ready
    int waited_s = 0;
    while (!g_quit.load(std::memory_order_relaxed)) {
        if (lr::engine::is_game_ready(image)) break;
        if (waited_s == 0) lr::Logger::write("boot: waiting for game radio system to initialize...");
        if (!sleep_interruptible(1500)) return 0;
        waited_s += 2;
    }
    if (g_quit.load(std::memory_order_relaxed)) return 0;

    if (waited_s >= 2) {
        lr::Logger::write("boot: radio system ready after %ds; settling 3s...", waited_s);
        if (!sleep_interruptible(3000)) return 0;
    }

    // 4. Install multi-station engine hooks & start playback threads
    if (!lr::engine::install_all(image, stations, g_manager->ring(), g_manager->wheel_order())) {
        lr::Logger::write("boot: failed to install engine hooks");
        return 1;
    }

    g_manager->start(image);
    lr::Logger::write("boot: ready (%zu custom stations active)", stations.size());
    return 0;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = hModule;
        DisableThreadLibraryCalls(hModule);
        wchar_t presync_env[8]{};
        DWORD n = GetEnvironmentVariableW(L"LOCAL_RADIO_PRESYNC", presync_env, 8);
        if (n == 1 && presync_env[0] == L'1') {
            // Loaded by Install-Local-Radio.cmd strictly for offline pre-syncing; skip game boot thread.
            return TRUE;
        }
        g_boot_thread = CreateThread(nullptr, 0, boot_thread_proc, nullptr, 0, nullptr);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_quit.store(true, std::memory_order_seq_cst);
        if (reserved == nullptr) {
            // Explicit FreeLibrary unload: cleanly tear down threads & hooks
            if (g_boot_thread) {
                WaitForSingleObject(g_boot_thread, 2000);
                CloseHandle(g_boot_thread);
                g_boot_thread = nullptr;
            }
            if (g_manager) {
                g_manager->stop();
                g_manager.reset();
            }
            lr::engine::teardown_all();
            if (g_instance_mutex) {
                CloseHandle(g_instance_mutex);
                g_instance_mutex = nullptr;
            }
        }
    }
    return TRUE;
}

extern "C" __declspec(dllexport) int __cdecl local_radio_presync_w(const wchar_t* mod_dir_w) {
    std::filesystem::path dir = (mod_dir_w && *mod_dir_w)
        ? std::filesystem::path(mod_dir_w)
        : lr::module_dir(g_self);
    lr::Logger::init(dir / "local_radio_presync.log");
    lr::Logger::write("GTA6 Local Multi-Station Radio v1.2.0 pre-sync starting...");
    lr::StationManager mgr(dir);
    return mgr.presync_now();
}
