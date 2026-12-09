#include "stdafx.h"
#include <atomic>
#include <chrono>
#include <mutex>
#include <shared_mutex>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace inputhook {
    struct Subclass {
        WNDPROC original = nullptr;
        // False once the original has been put back. The entry itself stays:
        // a message that entered WndProc just before that still has to find
        // where to go.
        bool installed = false;
        // Whether the window takes its text in Unicode, as the game's does.
        bool unicode = false;
    };
    // Maps each hooked window handle to its original WndProc.
    // Using a map instead of a single static variable ensures that:
    //   - Each window correctly forwards messages to its own original WndProc.
    //   - Remove() restores every hooked window individually.
    //   - No window is left pointing to unloaded DLL code after removal.
    // The window's own thread reads it for every message while the presenting
    // thread adds and removes windows, hence the lock.
    static std::map<HWND, Subclass> sWindows;
    static std::shared_mutex sWndProcMutex;

    // A window takes its text in Unicode or in the ANSI code page, and the
    // functions that subclass it decide which from then on. These follow
    // what the window already is. Subclassed as an ANSI window, the game's
    // Unicode one got every typed character through the code page and back,
    // and a character the code page does not hold arrived as a question mark.
    static WNDPROC GetProcedure(HWND window, bool unicode)
    {
        return (WNDPROC)(unicode ? GetWindowLongPtrW(window, GWLP_WNDPROC) : GetWindowLongPtrA(window, GWLP_WNDPROC));
    }

    static WNDPROC SetProcedure(HWND window, bool unicode, WNDPROC procedure)
    {
        return (WNDPROC)(unicode ? SetWindowLongPtrW(window, GWLP_WNDPROC, (LONG_PTR)procedure)
            : SetWindowLongPtrA(window, GWLP_WNDPROC, (LONG_PTR)procedure));
    }

    // ImGui is not thread safe, and two threads use it: the window's own
    // thread hands it the input it receives, while the presenting thread
    // starts the frames that consume that input and destroys the context when
    // the swap chain is resized or the module unloaded. This serializes them.
    // Recursive, because ImGui's handler can make the system send the window
    // another message before it returns (a change of mouse capture, for one).
    static std::recursive_timed_mutex sImGuiMutex;
    // Off while there is no context for the window's thread to use.
    static std::atomic<bool> sImGuiAllowed{ false };

    std::unique_lock<std::recursive_timed_mutex> LockImGui(DWORD timeoutMs)
    {
        return std::unique_lock(sImGuiMutex, std::chrono::milliseconds(timeoutMs));
    }

    void AllowImGui(bool allowed)
    {
        // Under the lock, so that turning it off returns once no message is
        // inside ImGui. The time limit only keeps a window procedure that is
        // stuck in there from stalling the presenting thread for good.
        const auto lock = LockImGui(1000);
        sImGuiAllowed = allowed;
    }

    void Init(HWND hWindow)
    {
        DebugLog("[inputhook] Initializing input hook for window %p\n", hWindow);

        const bool unicode = IsWindowUnicode(hWindow) != FALSE;
        {
            std::unique_lock lock(sWndProcMutex);

            // Skip if this window is already hooked
            Subclass& window = sWindows[hWindow];
            if (window.installed) {
                DebugLog("[inputhook] Window %p is already hooked, skipping.\n", hWindow);
                return;
            }

            // Known before WndProc is installed: the window's thread can be
            // in it for the very next message, and one that found no original
            // would be answered by DefWindowProc instead of the game.
            window.original = GetProcedure(hWindow, unicode);
            window.unicode = unicode;
            window.installed = true;
        }

        // Store window globally for later use during release
        globals::mainWindow = hWindow;

        // Not under the lock, which the window's thread may be waiting for.
        WNDPROC original = SetProcedure(hWindow, unicode, WndProc);

        std::unique_lock lock(sWndProcMutex);
        Subclass& window = sWindows[hWindow];
        if (!original) {
            DebugLog("[inputhook] Failed to set WndProc for window %p: %d\n", hWindow, GetLastError());
            window.installed = false;
        }
        else {
            window.original = original;
            DebugLog("[inputhook] WndProc hook set for window %p. Original WndProc=%p\n", hWindow, original);
        }
    }

    bool Remove(HWND hWindow)
    {
        WNDPROC original = nullptr;
        bool unicode = false;
        {
            std::shared_lock lock(sWndProcMutex);
            auto it = sWindows.find(hWindow);
            if (it == sWindows.end() || !it->second.installed) {
                DebugLog("[inputhook] WndProc hook for window %p was already removed or never set.\n", hWindow);
                return true;
            }
            original = it->second.original;
            unicode = it->second.unicode;
        }

        // Another module has subclassed the window since. Putting the
        // original back would cut that module out of the chain, and it still
        // holds this WndProc as the one to call and to restore. It stays, and
        // keeps forwarding to the original.
        if (GetProcedure(hWindow, unicode) != WndProc) {
            DebugLog("[inputhook] Window %p has been subclassed again; leaving the hook in place.\n", hWindow);
            return false;
        }

        DebugLog("[inputhook] Removing input hook for window %p\n", hWindow);
        if (SetProcedure(hWindow, unicode, original) == nullptr) {
            DebugLog("[inputhook] Failed to restore WndProc for window %p: %d\n", hWindow, GetLastError());
        }
        else {
            DebugLog("[inputhook] WndProc restored to %p for window %p\n", original, hWindow);
        }

        {
            std::unique_lock lock(sWndProcMutex);
            sWindows[hWindow].installed = false;
        }

        // Clear the global handle only if it matched this window
        if (globals::mainWindow == hWindow)
            globals::mainWindow = nullptr;
        return true;
    }

    // Hands the message to ImGui and tells whether ImGui wants the input.
    static bool ImGuiCaptures(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
    {
        if (!menu::isOpen || !sImGuiAllowed.load()) return false;
        std::lock_guard lock(sImGuiMutex);
        // Asked again now that AllowImGui(false) has to wait for this call.
        if (!sImGuiAllowed.load() || !ImGui::GetCurrentContext()) return false;
        ImGui_ImplWin32_WndProcHandler(hwnd, uMsg, wParam, lParam);
        const ImGuiIO& io = ImGui::GetIO();
        return io.WantCaptureMouse || io.WantCaptureKeyboard;
    }

    // What the menu takes away from the game while it has the input. Every
    // other message still has to reach the game with the menu open: that its
    // window was resized, deactivated or closed, among the rest.
    static bool IsInputMessage(UINT uMsg)
    {
        return (uMsg >= WM_KEYFIRST && uMsg <= WM_KEYLAST) ||
            (uMsg >= WM_MOUSEFIRST && uMsg <= WM_MOUSELAST) ||
            uMsg == WM_INPUT || uMsg == WM_SETCURSOR;
    }

    LRESULT APIENTRY WndProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
    {
        hooks::ActiveCall call;

        // Look up the original WndProc for this specific window
        WNDPROC original = nullptr;
        bool unicode = false;
        {
            std::shared_lock lock(sWndProcMutex);
            auto it = sWindows.find(hwnd);
            if (it != sWindows.end()) {
                original = it->second.original;
                unicode = it->second.unicode;
            }
        }
        // The default handling, for a message the menu keeps or a window
        // this procedure was never installed on.
        const auto defaultProcedure = [&] {
            return unicode ? DefWindowProcW(hwnd, uMsg, wParam, lParam) : DefWindowProcA(hwnd, uMsg, wParam, lParam);
        };

        if (ImGuiCaptures(hwnd, uMsg, wParam, lParam) && IsInputMessage(uMsg))
        {
            switch (uMsg)
            {
            case WM_KEYUP:
            case WM_SYSKEYUP:
            case WM_LBUTTONUP:
            case WM_RBUTTONUP:
            case WM_MBUTTONUP:
            case WM_XBUTTONUP:
                break; // The game still has to see the release.
            case WM_INPUT:
                // The system asks for this one even when the input is not used.
                return defaultProcedure();
            default:
                return TRUE;
            }
        }

        if (original)
            return unicode ? CallWindowProcW(original, hwnd, uMsg, wParam, lParam)
                : CallWindowProcA(original, hwnd, uMsg, wParam, lParam);
        return defaultProcedure();
    }
}
