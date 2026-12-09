#include "stdafx.h"
#include "VoiceChat/SteamDiagnostics.h"
#include "VoiceChat/SteamPeerTrace.h"
#include "VoiceChat/SteamProfileTrace.h"
#include "helper.h"
#include <atomic>
#include <filesystem>

// An unload has been requested and its thread is still at work.
static std::atomic<bool> gUnloadRequested{ false };
// The hooks have been taken out, by the unload thread or by a
// DLL_PROCESS_DETACH that did not come from it. It is done once: the
// FreeLibrary that ends an explicit unload delivers that notification too,
// and by then the objects it would release are gone.
static std::atomic<bool> gHooksRemoved{ false };

static bool TryInitDX12()
{
    if (!GetModuleHandleA("d3d12.dll") && !GetModuleHandleA("dxgi.dll"))
        return false;

    DebugLog("[DllMain] Attempting DX12 initialization.\n");
    if (!hooks::Init()) return false;
    // Installing hooks and rendering the first frame are separate milestones.
    // Atlas generation/loading can take arbitrarily long. Never tear down the
    // render thread's resources just because it has not finished yet.
    globals::activeBackend = globals::Backend::DX12;
    DebugLog("[DllMain] DX12 hooks installed; waiting for Present.\n");
    return true;
}

// Disables every hook and releases the overlay. False when a hooked call has
// still not returned: its return address is in this module, which then has to
// stay loaded, trampolines included.
static bool RemoveHooks()
{
    // Disabling comes first, so that no new call enters a detour while the
    // ones already inside are waited for. Their trampolines stay valid.
    MH_DisableHook(MH_ALL_HOOKS);
    if (globals::activeBackend == globals::Backend::DX12)
        return d3d12hook::release();
    return hooks::WaitUntilIdle(2000);
}

static DWORD WINAPI UninjectThread(LPVOID)
{
    DebugLog("[DllMain] Uninject thread starting.\n");
    if (SteamDiagnostics::IsSteamShuttingDown() || SteamDiagnostics::PeerTrace::IsPinned() || SteamDiagnostics::ProfileTrace::IsPinned()) {
        DebugLog("[DllMain] Steam shutdown or pinned trace is active; exit the game to unload.\n");
        gUnloadRequested = false;
        return 0;
    }
    SteamDiagnostics::Stop();
    if (SteamDiagnostics::IsSteamShuttingDown() || SteamDiagnostics::PeerTrace::IsPinned() || SteamDiagnostics::ProfileTrace::IsPinned()) {
        DebugLog("[DllMain] Steam shutdown or pinned trace is active; exit the game to unload.\n");
        gUnloadRequested = false;
        return 0;
    }
    if (gHooksRemoved.exchange(true)) return 0;
    if (!RemoveHooks()) {
        DebugLog("[DllMain] A hooked call has not returned; the module stays loaded with its hooks disabled.\n");
        return 0;
    }
    mousehooks::Remove();
    MH_Uninitialize();
    DebugLog("[DllMain] Unloading module and exiting thread.\n");
    FreeLibraryAndExitThread(globals::mainModule, 0);
}

void Uninject()
{
    // One unload thread at a time: a second one would still be running in a
    // module that the first is about to free.
    if (gUnloadRequested.exchange(true)) return;
    HANDLE hThread = CreateThread(nullptr, 0, UninjectThread, nullptr, 0, nullptr);
    if (hThread)
        CloseHandle(hThread);
    else
        gUnloadRequested = false;
}

static DWORD WINAPI onAttach(LPVOID)
{
    DebugLog("[DllMain] onAttach starting.\n");
    MH_STATUS mhStatus = MH_Initialize();
    if (mhStatus != MH_OK) {
        DebugLog("[DllMain] MinHook initialization failed: %s\n", MH_StatusToString(mhStatus));
        return 1;
    }

    const auto options = std::filesystem::path(helper::GetCurrentDllDirectory()) /
        "T8FrameOfDestruction" / "config" / "launch_options.ini";
    globals::voiceOnly = GetPrivateProfileIntW(L"Launch", L"VoiceOnly", 0, options.c_str()) == 1;
    globals::hideOnlineCombatHints = GetPrivateProfileIntW(L"Launch", L"HideOnlineCombatHints", 0, options.c_str()) != 0;
    SteamDiagnostics::Start();
    mousehooks::Init();
    // Retry on this worker only, including when DX12 loads after injection.
    // LoadLibrary callbacks can re-enter initialization on arbitrary threads.
    while (!TryInitDX12()) Sleep(1000);
    DebugLog("[DllMain] Hook initialization completed.\n");
    return 0;
}

BOOL WINAPI DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    switch (ul_reason_for_call) {
    case DLL_PROCESS_ATTACH:
        DebugLog("[DllMain] DLL_PROCESS_ATTACH: hModule=%p\n", hModule);
        globals::mainModule = hModule;
        {
            HANDLE thread = CreateThread(nullptr, 0, onAttach, nullptr, 0, nullptr);
            if (thread) CloseHandle(thread);
            else DebugLog("[DllMain] Failed to create hook thread: %d\n", GetLastError());
        }
        break;
    case DLL_PROCESS_DETACH:
        // Process termination has already stopped other threads. GPU/Steam and
        // CRT locks may no longer be usable; let the OS reclaim these resources.
        // Explicit F11 unload performs its cleanup on UninjectThread instead.
        if (lpReserved) return TRUE;
        if (gHooksRemoved.exchange(true)) break;
        DebugLog("[DllMain] DLL_PROCESS_DETACH. Releasing hooks and uninitializing MinHook.\n");
        // The module is going away whatever a hooked call is doing; this is
        // only reached when something other than the unload thread frees it.
        RemoveHooks();
        mousehooks::Remove();
        MH_Uninitialize();
        break;
    }
    return TRUE;
}
