#include "stdafx.h"
#include "VoiceChat/VoicePresentation.h"
#include "VoiceChat/MemoryLayout.h"
#include "TekkenBot/GameLog.h"
#include "TekkenBot/GameReader.h"
#include "helper.h"
#include "msdf_text.h"
#include <atomic>
#include <mutex>

namespace d3d12hook {
    std::shared_ptr<GameReader> gameReader = nullptr;
    GameLog gameLog;
    ImFont* overlayFont = NULL;
    ImFont* menuFont = nullptr;

    // An exception must never leave a hook: the frames above it belong to the
    // game and nothing there catches it. A failure that repeats every frame
    // is written to the console once, not sixty times a second.
    static void ReportException(const char* where, const char* what) {
        static std::string last;
        const std::string message = std::format("{}: {}", where, what);
        if (message == last) return;
        last = message;
        console::AddLogError(message);
    }

    static bool HideCombatHints() {
        if (globals::voiceOnly) return true;
        if (!globals::hideOnlineCombatHints) return false;
        static const auto config = std::filesystem::path(helper::GetCurrentDllDirectory()) /
            "T8FrameOfDestruction" / "config";

        static const auto identities = [] {
            VoiceChat::MemoryLayout layout;
            std::string error;
            VoiceChat::LoadMemoryLayout(config / "memory_address.ini", layout, error);
            return VoiceChat::PlayerIdentityReader(reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)), layout.identity);
        }();
        const auto snapshot = identities.Read();
        if (snapshot.status != VoiceChat::IdentityReadStatus::Ok) return true;
        // Role 0 is a placeholder, 1 is local. Hide for remote or unknown roles.
        return std::any_of(snapshot.players.begin(), snapshot.players.end(),
            [](const auto& player) { return player.rawWords[0] > 1; });
    }

    static void DrawCombatOverlay(ImGuiIO& io) {
        if (!overlayFont) return;
        const bool hidden = HideCombatHints();
        static bool previouslyHidden = false;
        if (hidden && !previouslyHidden) {
            gameLog = GameLog{};
            console::p1.reset();
            console::p2.reset();
        }
        previouslyHidden = hidden;
        overlay::SetCamera(std::nullopt);
        if (gameReader) {
            try {
                if (!hidden) gameLog.update(gameReader);
                const auto localP1 = gameReader->read_local_is_p1();
                VoiceChat::localPlayerSlot = localP1 ? (*localP1 ? 0 : 1) : -1;
                if (!hidden) overlay::SetCamera(gameReader->read_camera());
            } catch (const std::exception& e) {
                ReportException("gameReader update", e.what());
                VoiceChat::localPlayerSlot = -1;
            }
        }
        overlay::Init(io, overlayFont, hidden);
    }

    PresentD3D12            oPresentD3D12 = nullptr;
    Present1Fn              oPresent1D3D12 = nullptr;
    ExecuteCommandListsFn   oExecuteCommandListsD3D12 = nullptr;
    ResizeBuffersFn         oResizeBuffersD3D12 = nullptr;

    static ID3D12Device* gDevice = nullptr;
    static ID3D12CommandQueue* gCommandQueue = nullptr;
    static ID3D12DescriptorHeap* gHeapRTV = nullptr;
    static ID3D12DescriptorHeap* gHeapSRV = nullptr;
    static ID3D12GraphicsCommandList* gCommandList = nullptr;
    static ID3D12Fence* gOverlayFence = nullptr;
    static HANDLE                   gFenceEvent = nullptr;
    static UINT64                  gOverlayFenceValue = 0;

    struct FrameContext {
        ID3D12CommandAllocator* allocator = nullptr;
        ID3D12Resource* renderTarget = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = {};
    };
    // One per buffer of the swap chain.
    static std::vector<FrameContext> gFrames;
    static std::atomic<bool>      gInitialized = false;
    // Set for good when the module is being unloaded or the device is lost:
    // nothing is drawn or captured after that.
    static std::atomic<bool>      gShutdown = false;
    // When a failed initialization may be attempted again.
    static ULONGLONG              gNextInitialization = 0;
    // Guards gDevice and gCommandQueue: ExecuteCommandLists captures the
    // queue on whichever of the game's threads submits first.
    static std::mutex gQueueMutex;
    // Guards the rest of the overlay's state, ImGui included. The presenting
    // thread builds, uses and rebuilds it; the unloading thread releases it.
    // Taken before gQueueMutex when both are needed.
    static std::mutex gOverlayMutex;

    template <typename T>
    static void SafeRelease(T*& object) {
        if (object) {
            object->Release();
            object = nullptr;
        }
    }

    // Utility to log HRESULTs
    inline void LogHRESULT(const char* label, HRESULT hr) {
        DebugLog("[d3d12hook] %s: hr=0x%08X\n", label, hr);
    }

    static bool GameIsForeground() {
        DWORD process = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &process);
        return process == GetCurrentProcessId();
    }

    // The key state is asked for on every frame, so that a press made while
    // another program had the focus is used up there and not acted on here.
    static bool KeyPressed(int key) {
        const bool pressed = (GetAsyncKeyState(key) & 1) != 0;
        return pressed && GameIsForeground();
    }

    static bool HasCommandQueue(IDXGISwapChain3* swapChain) {
        std::lock_guard lock(gQueueMutex);
        if (!gDevice) {
            const HRESULT hr = swapChain->GetDevice(IID_PPV_ARGS(&gDevice));
            if (FAILED(hr)) DebugLog("[d3d12hook] GetDevice: hr=0x%08X\n", hr);
        }
        return gCommandQueue != nullptr;
    }

    // MSDF upload/vertex resources are shared across frames and must outlive submissions.
    static bool WaitForOverlayGPU() {
        if (!gOverlayFence || gOverlayFence->GetCompletedValue() >= gOverlayFenceValue) return true;
        if (gDevice && FAILED(gDevice->GetDeviceRemovedReason())) return true;
        if (!gFenceEvent || FAILED(gOverlayFence->SetEventOnCompletion(gOverlayFenceValue, gFenceEvent))) return false;
        return WaitForSingleObject(gFenceEvent, INFINITE) == WAIT_OBJECT_0;
    }

    // Releases what CreateOverlay made: the objects that depend on the swap
    // chain's buffers, ImGui and the window procedure hook. Safe on a partly
    // built overlay. The GPU must have finished with the overlay's last frame.
    static void DestroyOverlay() {
        msdftext::Shutdown();
        overlayFont = nullptr;
        menuFont = nullptr;

        // The window's own thread hands its messages to ImGui while this one
        // is here: it is kept out before the context goes.
        inputhook::AllowImGui(false);
        if (globals::mainWindow) inputhook::Remove(globals::mainWindow);
        if (ImGui::GetCurrentContext()) {
            ImGui_ImplDX12_Shutdown();
            ImGui_ImplWin32_Shutdown();
            ImGui::DestroyContext();
        }

        SafeRelease(gCommandList);
        SafeRelease(gHeapRTV);
        SafeRelease(gHeapSRV);
        for (auto& frame : gFrames) {
            SafeRelease(frame.renderTarget);
            SafeRelease(frame.allocator);
        }
        gFrames.clear();
        gInitialized = false;
    }

    // Builds the overlay for the swap chain's current buffers. When it
    // returns false the caller releases whatever was made, so that the next
    // attempt starts from nothing instead of adding a second set.
    static bool CreateOverlay(IDXGISwapChain3* swapChain) {
        DebugLog("[d3d12hook] Initializing the overlay.\n");

        DXGI_SWAP_CHAIN_DESC desc = {};
        HRESULT hr = swapChain->GetDesc(&desc);
        if (FAILED(hr) || desc.BufferCount == 0) {
            LogHRESULT("GetDesc", hr);
            return false;
        }
        DebugLog("[d3d12hook] BufferCount=%u\n", desc.BufferCount);

        // Create descriptor heaps
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heapDesc.NumDescriptors = desc.BufferCount;
        hr = gDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&gHeapRTV));
        if (FAILED(hr)) {
            LogHRESULT("CreateDescriptorHeap RTV", hr);
            return false;
        }

        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hr = gDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&gHeapSRV));
        if (FAILED(hr)) {
            LogHRESULT("CreateDescriptorHeap SRV", hr);
            return false;
        }

        // A command allocator and a render target view for each back buffer
        gFrames.assign(desc.BufferCount, FrameContext{});
        const UINT rtvSize = gDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        auto rtvHandle = gHeapRTV->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < desc.BufferCount; ++i) {
            FrameContext& frame = gFrames[i];
            hr = gDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator));
            if (FAILED(hr)) {
                LogHRESULT("CreateCommandAllocator", hr);
                return false;
            }
            hr = swapChain->GetBuffer(i, IID_PPV_ARGS(&frame.renderTarget));
            if (FAILED(hr)) {
                LogHRESULT("GetBuffer", hr);
                return false;
            }
            gDevice->CreateRenderTargetView(frame.renderTarget, nullptr, rtvHandle);
            frame.rtvHandle = rtvHandle;
            rtvHandle.ptr += rtvSize;
        }

        // The fence and its event outlive a resize; unloading releases them.
        if (!gOverlayFence) {
            hr = gDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gOverlayFence));
            if (FAILED(hr)) {
                LogHRESULT("CreateFence", hr);
                return false;
            }
        }
        if (!gFenceEvent) {
            gFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
            if (!gFenceEvent) {
                DebugLog("[d3d12hook] Failed to create fence event: %lu\n", GetLastError());
                return false;
            }
        }

        // ImGui setup. Nothing between the context and its two backends can
        // fail, which is what lets DestroyOverlay take the context as the
        // sign that the backends are there to shut down.
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        ImGui::StyleColorsDark();
        ImGui_ImplWin32_Init(desc.OutputWindow);
        ImGui_ImplDX12_Init(gDevice, static_cast<int>(desc.BufferCount),
            desc.BufferDesc.Format,
            gHeapSRV,
            gHeapSRV->GetCPUDescriptorHandleForHeapStart(),
            gHeapSRV->GetGPUDescriptorHandleForHeapStart());

        io.Fonts->AddFontDefault();
        const std::string fontPath = helper::GetWindowsDir() + "\\Fonts\\consolab.ttf";
        overlayFont = io.Fonts->AddFontFromFileTTF(fontPath.c_str(), 100.0f, NULL);
        if (!overlayFont) overlayFont = io.Fonts->Fonts[0];
        const std::string menuFontPath = helper::GetWindowsDir() + "\\Fonts\\consola.ttf";
        menuFont = io.Fonts->AddFontFromFileTTF(menuFontPath.c_str(), 100.0f, nullptr, io.Fonts->GetGlyphRangesCyrillic());
        if (!menuFont) menuFont = io.Fonts->Fonts[0];
        msdftext::Initialize(gDevice, desc.BufferDesc.Format, fontPath);

        try {
            gameReader = std::make_shared<GameReader>();
        }
        catch (const std::exception& e) {
            console::AddLogError(std::format("gameReader init: {}", e.what()));
        }

        // The menu's settings are loaded even when the file could not be
        // read: they then come from the copy read before, or are defaults.
        try {
            kv::ReadAll();
        }
        catch (const std::exception& e) {
            console::AddLogError(std::format("kv::ReadAll init: {}", e.what()));
        }
        try {
            menu::LoadSettings();
        }
        catch (const std::exception& e) {
            console::AddLogError(std::format("menu::LoadSettings init: {}", e.what()));
        }

        inputhook::Init(desc.OutputWindow);
        inputhook::AllowImGui(true);

        DebugLog("[d3d12hook] Overlay initialized.\n");
        gInitialized = true;
        return true;
    }

    // Records what ImGui has built on top of the back buffer that is about
    // to be presented, and queues it. False when nothing was drawn, which
    // leaves the ImGui frame for the caller to end.
    static bool SubmitFrame(IDXGISwapChain3* swapChain, const ImGuiIO& io) {
        const UINT frameIdx = swapChain->GetCurrentBackBufferIndex();
        if (frameIdx >= gFrames.size() || !gOverlayFence || !gFenceEvent) return false;
        FrameContext& ctx = gFrames[frameIdx];

        // Wait for the GPU to finish with the previous frame
        if (gOverlayFence->GetCompletedValue() < gOverlayFenceValue) {
            const HRESULT waitHr = gOverlayFence->SetEventOnCompletion(gOverlayFenceValue, gFenceEvent);
            if (FAILED(waitHr)) {
                LogHRESULT("SetEventOnCompletion", waitHr);
                return false;
            }
            const DWORD waitTimeoutMs = 2000; // Extended timeout
            const DWORD waitRes = WaitForSingleObject(gFenceEvent, waitTimeoutMs);
            if (waitRes == WAIT_TIMEOUT) {
                DebugLog("[d3d12hook] WaitForSingleObject timeout\n");
                return false;
            }
            if (waitRes != WAIT_OBJECT_0) {
                DebugLog("[d3d12hook] WaitForSingleObject failed: %lu\n", GetLastError());
                return false;
            }
        }

        // Reset allocator and command list using frame-specific allocator
        HRESULT hr = ctx.allocator->Reset();
        if (FAILED(hr)) {
            LogHRESULT("CommandAllocator->Reset", hr);
            return false;
        }

        if (!gCommandList) {
            hr = gDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                ctx.allocator, nullptr, IID_PPV_ARGS(&gCommandList));
            if (FAILED(hr)) {
                LogHRESULT("CreateCommandList", hr);
                return false;
            }
            gCommandList->Close();
        }
        hr = gCommandList->Reset(ctx.allocator, nullptr);
        if (FAILED(hr)) {
            LogHRESULT("CommandList->Reset", hr);
            return false;
        }

        // Transition to render target
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = ctx.renderTarget;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        gCommandList->ResourceBarrier(1, &barrier);

        gCommandList->OMSetRenderTargets(1, &ctx.rtvHandle, FALSE, nullptr);
        ID3D12DescriptorHeap* heaps[] = { gHeapSRV };
        gCommandList->SetDescriptorHeaps(1, heaps);

        ImGui::Render();
        msdftext::Render(gCommandList, io.DisplaySize);
        gCommandList->SetDescriptorHeaps(1, heaps);
        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), gCommandList);

        // Transition back to present
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        gCommandList->ResourceBarrier(1, &barrier);
        gCommandList->Close();

        // Execute
        oExecuteCommandListsD3D12(gCommandQueue, 1, reinterpret_cast<ID3D12CommandList* const*>(&gCommandList));
        // Call Signal directly on the command queue to synchronize the internal overlay.
        hr = gCommandQueue->Signal(gOverlayFence, ++gOverlayFenceValue);
        if (FAILED(hr)) {
            LogHRESULT("Signal", hr);
            // The fence is not going to reach a value that was never queued.
            --gOverlayFenceValue;
            const HRESULT reason = gDevice->GetDeviceRemovedReason();
            DebugLog("[d3d12hook] DeviceRemovedReason=0x%08X\n", reason);
            if (reason != S_OK) {
                // The game cannot go on without its device. Drawing stops;
                // the hooks stay, as this one is running, and the process
                // takes the overlay's objects with it.
                DebugLog("[d3d12hook] Device lost. The overlay stops drawing.\n");
                gShutdown = true;
            }
        }
        return true;
    }

    // One overlay frame. The ImGui frame it opens is closed on every path.
    static void RenderOverlay(IDXGISwapChain3* swapChain) {
        {
            // Starting a frame consumes the input that the window's thread
            // has been handing to ImGui, so that thread is kept out of it
            // meanwhile. A frame without overlay is better than a stall if
            // it does not leave in time.
            const auto input = inputhook::LockImGui(250);
            if (!input.owns_lock()) return;
            ImGui_ImplDX12_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
        }

        ImGuiIO& io = ImGui::GetIO();
        io.MouseDrawCursor = false;
        try {
            menu::Init(io, menuFont);
            DrawCombatOverlay(io);
        }
        catch (const std::exception& e) {
            ReportException("overlay", e.what());
        }
        catch (...) {
            ReportException("overlay", "unknown exception");
        }

        // Whatever the windows above managed to build is still drawn, the
        // console with the error among it.
        bool submitted = false;
        try {
            submitted = SubmitFrame(swapChain, io);
        }
        catch (const std::exception& e) {
            ReportException("overlay frame", e.what());
            // It may have been left open; the next frame makes a new one.
            SafeRelease(gCommandList);
        }
        catch (...) {
            ReportException("overlay frame", "unknown exception");
            SafeRelease(gCommandList);
        }
        if (!submitted) {
            DebugLog("[d3d12hook] Skipping ImGui render for this frame\n");
            ImGui::EndFrame();
        }
    }

    // Runs on the presenting thread, before the frame goes to the screen.
    static void OnPresent(IDXGISwapChain3* swapChain) {
        if (KeyPressed(globals::openMenuKey)) {
            menu::isOpen = !menu::isOpen;
            console::isOpen = !console::isOpen;
            DebugLog("[d3d12hook] Toggle menu: isOpen=%d\n", menu::isOpen);
        }

        std::lock_guard lock(gOverlayMutex);
        if (gShutdown || !HasCommandQueue(swapChain)) return;

        if (!gInitialized) {
            if (GetTickCount64() < gNextInitialization) return;
            bool created = false;
            try {
                created = CreateOverlay(swapChain);
            }
            catch (const std::exception& e) {
                ReportException("overlay init", e.what());
            }
            catch (...) {
                ReportException("overlay init", "unknown exception");
            }
            if (!created) {
                DestroyOverlay();
                // Not on every frame: whatever made it fail is unlikely to
                // be gone by the next one.
                gNextInitialization = GetTickCount64() + 1000;
                return;
            }
        }

        RenderOverlay(swapChain);
    }

    // DXGI is free to implement one of its two present calls on top of the
    // other, and both hooks would then run for the same frame. The overlay
    // is drawn by the outer one alone.
    static thread_local int tPresentDepth = 0;
    struct PresentCall {
        PresentCall() { ++tPresentDepth; }
        ~PresentCall() { --tPresentDepth; }
        PresentCall(const PresentCall&) = delete;
        PresentCall& operator=(const PresentCall&) = delete;
        bool Outermost() const { return tPresentDepth == 1; }
    };

    long __fastcall hookPresentD3D12(IDXGISwapChain3* pSwapChain, UINT SyncInterval, UINT Flags) {
        hooks::ActiveCall call;
        PresentCall present;
        if (present.Outermost()) OnPresent(pSwapChain);
        return oPresentD3D12(pSwapChain, SyncInterval, Flags);
    }

    long __fastcall hookPresent1D3D12(IDXGISwapChain3* pSwapChain, UINT SyncInterval, UINT Flags, const DXGI_PRESENT_PARAMETERS* pParams) {
        hooks::ActiveCall call;
        PresentCall present;
        // The unload key is handled by this entry point only, as it always
        // has been: in Present it was disabled from the start.
        if (KeyPressed(globals::uninjectKey)) Uninject();
        else if (present.Outermost()) OnPresent(pSwapChain);
        return oPresent1D3D12(pSwapChain, SyncInterval, Flags, pParams);
    }

    void STDMETHODCALLTYPE hookExecuteCommandListsD3D12(
        ID3D12CommandQueue* _this,
        UINT                          NumCommandLists,
        ID3D12CommandList* const* ppCommandLists) {
        hooks::ActiveCall call;
        {
            std::lock_guard lock(gQueueMutex);
            // Compute/copy submissions must not consume the capture opportunity:
            // keep looking until a direct queue for the presenting device appears.
            if (!gShutdown && !gCommandQueue && gDevice && _this->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                ID3D12Device* queueDevice = nullptr;
                if (SUCCEEDED(_this->GetDevice(IID_PPV_ARGS(&queueDevice)))) {
                    if (queueDevice == gDevice) {
                        _this->AddRef();
                        gCommandQueue = _this;
                        DebugLog("[d3d12hook] Captured CommandQueue=%p\n", _this);
                    }
                    queueDevice->Release();
                }
            }
        }
        oExecuteCommandListsD3D12(_this, NumCommandLists, ppCommandLists);
    }

    HRESULT STDMETHODCALLTYPE hookResizeBuffersD3D12(
        IDXGISwapChain3* pSwapChain,
        UINT BufferCount,
        UINT Width,
        UINT Height,
        DXGI_FORMAT NewFormat,
        UINT SwapChainFlags)
    {
        hooks::ActiveCall call;
        DebugLog("[d3d12hook] ResizeBuffers called: %ux%u Buffers=%u\n",
            Width, Height, BufferCount);

        {
            std::lock_guard lock(gOverlayMutex);
            if (gInitialized)
            {
                // The swap chain cannot resize buffers that are still
                // referenced; the next Present builds the overlay again.
                DebugLog("[d3d12hook] Releasing resources for resize\n");
                if (!WaitForOverlayGPU()) return DXGI_ERROR_WAS_STILL_DRAWING;
                DestroyOverlay();
            }
        }

        return oResizeBuffersD3D12(
            pSwapChain, BufferCount, Width, Height, NewFormat, SwapChainFlags);
    }

    bool release() {
        DebugLog("[d3d12hook] Releasing the overlay.\n");
        gShutdown = true;
        bool unhooked = true;
        {
            // The window procedure is restored ahead of the wait below, which
            // covers the messages that are inside it right now.
            std::lock_guard lock(gOverlayMutex);
            inputhook::AllowImGui(false);
            if (globals::mainWindow) unhooked = inputhook::Remove(globals::mainWindow);
        }
        // Not under the lock: a call that is drawing needs it to finish.
        const bool idle = hooks::WaitUntilIdle(2000) && unhooked;
        if (!idle) DebugLog("[d3d12hook] A hooked call has not returned, or the window procedure is still in use.\n");

        std::lock_guard lock(gOverlayMutex);
        if (!WaitForOverlayGPU()) {
            // The GPU may still be using them. They stay as they are, which
            // only costs their memory; nothing draws with them again.
            DebugLog("[d3d12hook] Cannot synchronize overlay shutdown\n");
            return idle;
        }
        DestroyOverlay();
        SafeRelease(gOverlayFence);
        if (gFenceEvent) {
            CloseHandle(gFenceEvent);
            gFenceEvent = nullptr;
        }
        {
            std::lock_guard queueLock(gQueueMutex);
            SafeRelease(gCommandQueue);
            SafeRelease(gDevice);
        }
        return idle;
    }

    bool IsInitialized()
    {
        return gInitialized;
    }
}
