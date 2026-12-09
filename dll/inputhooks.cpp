#include "stdafx.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace inputhook {
    // Maps each hooked window handle to its original WndProc.
    // Using a map instead of a single static variable ensures that:
    //   - Each window correctly forwards messages to its own original WndProc.
    //   - Remove() restores every hooked window individually.
    //   - No window is left pointing to unloaded DLL code after removal.
    static std::map<HWND, WNDPROC> sOriginalWndProcs;

    void Init(HWND hWindow)
    {
        DebugLog("[inputhook] Initializing input hook for window %p\n", hWindow);

        // Skip if this window is already hooked
        if (sOriginalWndProcs.count(hWindow)) {
            DebugLog("[inputhook] Window %p is already hooked, skipping.\n", hWindow);
            return;
        }

        // Store window globally for later use during release
        globals::mainWindow = hWindow;

        WNDPROC original = (WNDPROC)SetWindowLongPtr(hWindow, GWLP_WNDPROC, (LONG_PTR)WndProc);
        if (!original) {
            DebugLog("[inputhook] Failed to set WndProc for window %p: %d\n", hWindow, GetLastError());
        }
        else {
            sOriginalWndProcs[hWindow] = original;
            DebugLog("[inputhook] WndProc hook set for window %p. Original WndProc=%p\n", hWindow, original);
        }
    }

    void Remove(HWND hWindow)
    {
        auto it = sOriginalWndProcs.find(hWindow);
        if (it == sOriginalWndProcs.end()) {
            DebugLog("[inputhook] WndProc hook for window %p was already removed or never set.\n", hWindow);
            return;
        }

        DebugLog("[inputhook] Removing input hook for window %p\n", hWindow);
        if (SetWindowLongPtr(hWindow, GWLP_WNDPROC, (LONG_PTR)it->second) == 0) {
            DebugLog("[inputhook] Failed to restore WndProc for window %p: %d\n", hWindow, GetLastError());
        }
        else {
            DebugLog("[inputhook] WndProc restored to %p for window %p\n", it->second, hWindow);
        }

        sOriginalWndProcs.erase(it);

        // Clear the global handle only if it matched this window
        if (globals::mainWindow == hWindow)
            globals::mainWindow = nullptr;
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
        // Look up the original WndProc for this specific window
        auto it = sOriginalWndProcs.find(hwnd);
        WNDPROC original = (it != sOriginalWndProcs.end()) ? it->second : nullptr;

        if (menu::isOpen)
        {
            ImGui_ImplWin32_WndProcHandler(hwnd, uMsg, wParam, lParam);
            ImGuiIO& io = ImGui::GetIO();
            if ((io.WantCaptureMouse || io.WantCaptureKeyboard) && IsInputMessage(uMsg))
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
                    return DefWindowProc(hwnd, uMsg, wParam, lParam);
                default:
                    return TRUE;
                }
            }
        }

        if (original)
            return CallWindowProc(original, hwnd, uMsg, wParam, lParam);
        return DefWindowProc(hwnd, uMsg, wParam, lParam);
    }
}
