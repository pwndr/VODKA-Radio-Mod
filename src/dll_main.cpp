#include "radio_engine.hpp"

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <memory>

namespace {

std::atomic<bool> g_shutdown{false};
std::unique_ptr<vradio::RadioEngine> g_engine;
HANDLE g_init_thread = nullptr;
HMODULE g_self_module = nullptr;

std::filesystem::path get_module_dir(HMODULE mod) {
    wchar_t buf[MAX_PATH * 4]{};
    DWORD len = GetModuleFileNameW(mod, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return std::filesystem::current_path();
    }
    return std::filesystem::path(buf).parent_path();
}

DWORD WINAPI radio_init_thread(LPVOID) {
    if (g_shutdown.load(std::memory_order_acquire)) return 0;
    const auto dir = get_module_dir(g_self_module);
    auto engine = std::make_unique<vradio::RadioEngine>(dir);
    engine->start();
    g_engine = std::move(engine);
    return 0;
}

} // namespace

// VODKA loads mods via LoadLibraryW before run::run() (before game_scarlett_master.exe is mapped).
// Keep DllMain strictly loader-lock-safe: no COM, no WASAPI, no file I/O, only CreateThread.
BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    switch (ul_reason_for_call) {
        case DLL_PROCESS_ATTACH: {
            g_self_module = hModule;
            DisableThreadLibraryCalls(hModule);
            g_init_thread = CreateThread(nullptr, 0, radio_init_thread, nullptr, 0, nullptr);
            break;
        }
        case DLL_PROCESS_DETACH: {
            g_shutdown.store(true, std::memory_order_release);
            // If process is terminating (lpReserved != nullptr), avoid waiting on threads under loader lock.
            if (lpReserved == nullptr) {
                if (g_init_thread) {
                    WaitForSingleObject(g_init_thread, 2000);
                    CloseHandle(g_init_thread);
                    g_init_thread = nullptr;
                }
                if (g_engine) {
                    g_engine->stop();
                    g_engine.reset();
                }
            } else if (g_init_thread) {
                CloseHandle(g_init_thread);
                g_init_thread = nullptr;
            }
            break;
        }
        default:
            break;
    }
    return TRUE;
}
