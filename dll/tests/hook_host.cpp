// Stands in for the game around the built DLL: this process owns a window
// whose thread pumps messages and a D3D12 swap chain that a second thread
// presents to, the way the game's render thread does. It checks what a
// headless test of the frame logic cannot: that the hooks come up and draw,
// that they survive resizes and messages arriving while they work, and that
// unloading puts everything back.
//
//   hook_host <dll> <memory_address.ini> [busy|quiet|subclass] [cycles] [--debug-layer]
//
//   busy      a stream of messages arrives while frames are presented, and
//             the DLL is unloaded in the middle of both (default)
//   quiet     no such stream, and the DLL is unloaded with the swap chain idle
//   subclass  subclasses the window after the DLL did, which has to make the
//             DLL stay loaded with its hooks disabled
//
// The DLL is copied to a directory of its own under %TEMP%, together with the
// INI, and keeps its settings there; the test runs in that directory, which
// is removed at the end. Its key polling and its idea of the foreground
// window are replaced through its import table: the test neither reads the
// keyboard nor takes the focus, and its window is never shown. The device is
// WARP, so it needs no GPU of its own and can run beside the game.
#include <windows.h>
#include <shlobj.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <string>
#include <vector>
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")

using Microsoft::WRL::ComPtr;

namespace {
constexpr UINT WM_HOST_ECHO = WM_APP + 0x51;
// A key that means nothing to the menu or to Windows.
constexpr WPARAM TestKey = VK_F13;
constexpr LPARAM TestKeyDown = 0x00640001, TestKeyUp = static_cast<LPARAM>(0xC0640001);
// DEVANAGARI OM: a character that no ANSI code page of Windows holds.
constexpr WPARAM TestCharacter = 0x0950;
constexpr wchar_t StagedDll[] = L"t8_hook_host_target.dll";
constexpr DXGI_FORMAT Format = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr float ClearColor[4] = { 0.25f, 0.5f, 0.75f, 1.0f };

enum class Mode { Busy, Quiet, Subclass };

// --- Reporting --------------------------------------------------------------

std::atomic<int> failures{ 0 };
std::atomic<ULONGLONG> progressAt{ 0 };
std::atomic<const char*> currentStep{ "start" };
// Where the DLL was last mapped, to tell a fault in freed code from the rest.
std::atomic<uintptr_t> imageBegin{ 0 }, imageEnd{ 0 };

void Line(const char* tag, const char* format, va_list arguments) {
    char text[1024];
    vsnprintf(text, sizeof(text), format, arguments);
    printf("%s%s\n", tag, text);
    fflush(stdout);
}

void Note(const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    Line("       ", format, arguments);
    va_end(arguments);
}

bool Expect(bool passed, const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    Line(passed ? "[ ok ] " : "[FAIL] ", format, arguments);
    va_end(arguments);
    if (!passed) ++failures;
    return passed;
}

[[noreturn]] void Fatal(const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    Line("[FATAL] ", format, arguments);
    va_end(arguments);
    // Not ExitProcess: the DLL may be half way through something.
    TerminateProcess(GetCurrentProcess(), 2);
    ExitProcess(2);
}

void Step(const char* name) {
    currentStep = name;
    progressAt = GetTickCount64();
    printf("-- %s\n", name);
    fflush(stdout);
}

void Require(HRESULT result, const char* what) {
    if (FAILED(result)) Fatal("%s: 0x%08lX", what, static_cast<unsigned long>(result));
}

const char* Whereabouts(uintptr_t address) {
    if (address >= imageBegin && address < imageEnd)
        return GetModuleHandleW(StagedDll) ? " (inside the DLL)" : " (inside the unloaded DLL)";
    return "";
}

LONG WINAPI OnCrash(EXCEPTION_POINTERS* exception) {
    const auto* record = exception->ExceptionRecord;
    const auto at = reinterpret_cast<uintptr_t>(record->ExceptionAddress);
    printf("[FAIL] unhandled exception 0x%08lX at %p%s during \"%s\"\n", record->ExceptionCode,
        record->ExceptionAddress, Whereabouts(at), currentStep.load());
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2)
        printf("       it %s %p%s\n", record->ExceptionInformation[0] == 8 ? "executed" :
            record->ExceptionInformation[0] ? "wrote to" : "read",
            reinterpret_cast<void*>(record->ExceptionInformation[1]),
            Whereabouts(record->ExceptionInformation[1]));
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_EXECUTE_HANDLER;
}

DWORD WINAPI Watchdog(void*) {
    for (;;) {
        Sleep(500);
        if (GetTickCount64() - progressAt.load() < 120000) continue;
        printf("[FAIL] no progress for two minutes during \"%s\"\n", currentStep.load());
        fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 4);
    }
}

// --- What the DLL is given instead of the real keyboard and desktop ---------

std::atomic<int> pressedKey{ 0 };
// How often the DLL has asked for each key: it asks from known places, which
// tells how many times it ran them.
std::atomic<long> keyQueries[256];
HWND focusProxy = nullptr;
std::string stagedAppData;

struct KeyPress {
    explicit KeyPress(int key) { pressedKey = key; }
    ~KeyPress() { pressedKey = 0; }
};

SHORT WINAPI FakeGetAsyncKeyState(int key) {
    if (key >= 0 && key < 256) ++keyQueries[key];
    return key == pressedKey.load() ? static_cast<SHORT>(0x8001) : 0;
}

// A window of this process, so that the DLL takes the game for focused, but
// not the one it draws to: ImGui would follow the real cursor otherwise.
HWND WINAPI FakeGetForegroundWindow() {
    return focusProxy;
}

HRESULT WINAPI FakeSHGetFolderPathA(HWND owner, int folder, HANDLE token, DWORD flags, LPSTR path) {
    if ((folder & 0xFF) != CSIDL_LOCAL_APPDATA) return SHGetFolderPathA(owner, folder, token, flags, path);
    strcpy_s(path, MAX_PATH, stagedAppData.c_str());
    return S_OK;
}

bool PatchImport(HMODULE module, const char* library, const char* function, void* replacement) {
    auto* base = reinterpret_cast<BYTE*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress) return false;
    for (auto* import = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress); import->Name; ++import) {
        if (_stricmp(reinterpret_cast<const char*>(base + import->Name), library) != 0) continue;
        auto* name = reinterpret_cast<IMAGE_THUNK_DATA*>(base +
            (import->OriginalFirstThunk ? import->OriginalFirstThunk : import->FirstThunk));
        auto* slot = reinterpret_cast<IMAGE_THUNK_DATA*>(base + import->FirstThunk);
        for (; name->u1.AddressOfData; ++name, ++slot) {
            if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal)) continue;
            const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData);
            if (strcmp(byName->Name, function) != 0) continue;
            DWORD protection = 0;
            if (!VirtualProtect(&slot->u1.Function, sizeof(void*), PAGE_READWRITE, &protection)) return false;
            slot->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
            VirtualProtect(&slot->u1.Function, sizeof(void*), protection, &protection);
            return true;
        }
    }
    return false;
}

// --- The window, on the main thread -----------------------------------------

std::atomic<long> hostKeyDowns{ 0 }, hostKeyUps{ 0 }, hostMouseMoves{ 0 }, lateCalls{ 0 }, lostEchoes{ 0 };
std::atomic<unsigned long long> hostCharacter{ 0 };
std::atomic<bool> traffic{ false };
WNDPROC lateOriginal = nullptr;

LRESULT CALLBACK HostWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_HOST_ECHO:
        return static_cast<LRESULT>(wParam + lParam);
    case WM_KEYDOWN:
        if (wParam == TestKey) { ++hostKeyDowns; return 0; }
        break;
    case WM_KEYUP:
        if (wParam == TestKey) { ++hostKeyUps; return 0; }
        break;
    case WM_MOUSEMOVE:
        ++hostMouseMoves;
        return 0;
    case WM_CHAR:
        hostCharacter = wParam;
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

// What another mod would install on top of the DLL's window procedure.
LRESULT CALLBACK LateWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    ++lateCalls;
    return CallWindowProcW(lateOriginal, window, message, wParam, lParam);
}

bool Echo(HWND window, WPARAM a, LPARAM b) {
    return SendMessageW(window, WM_HOST_ECHO, a, b) == static_cast<LRESULT>(a + b);
}

// The input and the other messages a game window gets while it is used, sent
// from the window's own thread while the other one presents.
void SendTraffic(HWND window) {
    static int tick = 0;
    for (int i = 0; i < 16; ++i, ++tick) {
        SendMessageW(window, WM_MOUSEMOVE, 0, MAKELPARAM(200 + tick % 600, 150 + tick % 300));
        if (!Echo(window, tick, 7)) ++lostEchoes;
        SendMessageW(window, WM_KEYDOWN, TestKey, TestKeyDown);
        SendMessageW(window, WM_KEYUP, TestKey, TestKeyUp);
    }
}

// --- The renderer, on the second thread -------------------------------------

struct Renderer {
    static constexpr UINT BufferCount = 2;
    HWND window = nullptr;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12InfoQueue> messages;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> swapChain;
    ComPtr<ID3D12DescriptorHeap> viewHeap;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> buffers[BufferCount], readback;
    D3D12_CPU_DESCRIPTOR_HANDLE views[BufferCount]{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    HANDLE fenceEvent = nullptr, pace = nullptr;
    UINT64 fenceValue = 0;
    UINT width = 0, height = 0, presented = 0;
    long failedPresents = 0;

    void Create(HWND target, bool debugLayer) {
        window = target;
        if (debugLayer) {
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
            else Note("the D3D12 debug layer is not installed; running without it");
        }
        ComPtr<IDXGIFactory4> factory;
        Require(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
        ComPtr<IDXGIAdapter> adapter;
        Require(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter");
        Require(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
        device.As(&messages);
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        Require(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
        Require(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
        Require(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
        Require(list->Close(), "Close");
        Require(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        // Two milliseconds a frame without raising the system's timer rate.
        pace = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heapDesc.NumDescriptors = BufferCount;
        Require(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&viewHeap)), "CreateDescriptorHeap");

        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.BufferCount = BufferCount;
        desc.Format = Format;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        // Sequential, so that a presented buffer still holds what was drawn.
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.SampleDesc.Count = 1;
        ComPtr<IDXGISwapChain1> created;
        Require(factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, &created), "CreateSwapChainForHwnd");
        factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        Require(created.As(&swapChain), "IDXGISwapChain3");
        AcquireBuffers();
    }

    void AcquireBuffers() {
        const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        auto view = viewHeap->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < BufferCount; ++i, view.ptr += step) {
            Require(swapChain->GetBuffer(i, IID_PPV_ARGS(&buffers[i])), "GetBuffer");
            device->CreateRenderTargetView(buffers[i].Get(), nullptr, view);
            views[i] = view;
        }
        const D3D12_RESOURCE_DESC target = buffers[0]->GetDesc();
        width = static_cast<UINT>(target.Width);
        height = target.Height;
        UINT64 bytes = 0;
        device->GetCopyableFootprints(&target, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = bytes;
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        readback.Reset();
        Require(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)), "CreateCommittedResource");
    }

    void WaitForGpu() {
        Require(queue->Signal(fence.Get(), ++fenceValue), "Signal");
        Require(fence->SetEventOnCompletion(fenceValue, fenceEvent), "SetEventOnCompletion");
        if (WaitForSingleObject(fenceEvent, 60000) != WAIT_OBJECT_0) Fatal("the GPU did not finish a frame");
    }

    void Begin() {
        Require(allocator->Reset(), "allocator Reset");
        Require(list->Reset(allocator.Get(), nullptr), "list Reset");
    }

    void Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = { resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after };
        list->ResourceBarrier(1, &barrier);
    }

    void Submit() {
        Require(list->Close(), "Close");
        ID3D12CommandList* lists[] = { list.Get() };
        queue->ExecuteCommandLists(1, lists);
    }

    // What the game does every frame: draw, then present.
    void Frame(bool present1 = false) {
        progressAt = GetTickCount64();
        presented = swapChain->GetCurrentBackBufferIndex();
        Begin();
        Transition(buffers[presented].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ClearRenderTargetView(views[presented], ClearColor, 0, nullptr);
        Transition(buffers[presented].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        Submit();
        const DXGI_PRESENT_PARAMETERS parameters{};
        const HRESULT result = present1 ? swapChain->Present1(0, 0, &parameters) : swapChain->Present(0, 0);
        if (FAILED(result)) {
            if (!failedPresents++) Note("Present failed: 0x%08lX", static_cast<unsigned long>(result));
        }
        WaitForGpu();
        LARGE_INTEGER due;
        due.QuadPart = -20000; // 2 ms
        if (pace && SetWaitableTimer(pace, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(pace, 100);
        else Sleep(1);
    }

    void Frames(int count) {
        for (int i = 0; i < count; ++i) Frame();
    }

    void FramesFor(DWORD milliseconds) {
        const ULONGLONG until = GetTickCount64() + milliseconds;
        do Frame(); while (GetTickCount64() < until);
    }

    // The buffer that was presented last, as RGBA bytes.
    std::vector<BYTE> Presented() {
        Begin();
        Transition(buffers[presented].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION source{}, destination{};
        source.pResource = buffers[presented].Get();
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.pResource = readback.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = footprint;
        list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        Transition(buffers[presented].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
        Submit();
        WaitForGpu();
        std::vector<BYTE> image(static_cast<size_t>(width) * height * 4);
        BYTE* mapped = nullptr;
        Require(readback->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Map");
        for (UINT y = 0; y < height; ++y)
            memcpy(image.data() + static_cast<size_t>(y) * width * 4,
                mapped + footprint.Offset + static_cast<size_t>(y) * footprint.Footprint.RowPitch, static_cast<size_t>(width) * 4);
        const D3D12_RANGE nothingWritten{ 0, 0 };
        readback->Unmap(0, &nothingWritten);
        return image;
    }

    // Resizes the window and then the swap chain, which fails for as long as
    // anybody else holds one of its buffers.
    HRESULT Resize(int outerWidth, int outerHeight) {
        SetWindowPos(window, nullptr, 0, 0, outerWidth, outerHeight,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
        WaitForGpu();
        for (auto& buffer : buffers) buffer.Reset();
        const HRESULT result = swapChain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
        AcquireBuffers();
        return result;
    }

    // Errors the debug layer has recorded since the last call.
    int DebugErrors() {
        if (!messages) return 0;
        int errors = 0;
        const UINT64 count = messages->GetNumStoredMessages();
        for (UINT64 i = 0; i < count; ++i) {
            SIZE_T size = 0;
            messages->GetMessage(i, nullptr, &size);
            std::vector<BYTE> storage(size);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (FAILED(messages->GetMessage(i, message, &size))) continue;
            if (message->Severity > D3D12_MESSAGE_SEVERITY_ERROR) continue;
            if (errors++ < 5) Note("D3D12: %s", message->pDescription);
        }
        messages->ClearStoredMessages();
        return errors;
    }
};

struct Probe {
    const char* name;
    const BYTE* code;
    std::array<BYTE, 16> original{};
    void Remember() { memcpy(original.data(), code, original.size()); }
    bool Patched() const { return memcmp(code, original.data(), original.size()) != 0; }
};

ULONG References(IUnknown* object) {
    object->AddRef();
    return object->Release();
}

// Pixels that are not the clear colour: what the overlay has drawn.
size_t Drawn(const std::vector<BYTE>& image, const BYTE* clear) {
    size_t count = 0;
    for (size_t i = 0; i + 3 < image.size(); i += 4)
        if (abs(image[i] - clear[0]) > 2 || abs(image[i + 1] - clear[1]) > 2 || abs(image[i + 2] - clear[2]) > 2) ++count;
    return count;
}

struct Scenario {
    Renderer& renderer;
    std::filesystem::path dll;
    Mode mode;
    int cycles;
    bool debugLayer;
};

bool Hooked(HWND window) {
    return GetWindowLongPtrW(window, GWLP_WNDPROC) != reinterpret_cast<LONG_PTR>(&HostWndProc);
}

void RunCycle(const Scenario& scenario, int cycle) {
    Renderer& renderer = scenario.renderer;
    const HWND window = renderer.window;
    const Mode mode = scenario.mode;
    printf("== cycle %d\n", cycle + 1);

    Step("before loading");
    renderer.Frames(3);
    const std::vector<BYTE> plain = renderer.Presented();
    const BYTE clear[3] = { plain[0], plain[1], plain[2] };
    Expect(Drawn(plain, clear) == 0, "without the DLL a frame is the clear colour alone");
    void** swapChainMethods = *reinterpret_cast<void***>(renderer.swapChain.Get());
    void** queueMethods = *reinterpret_cast<void***>(renderer.queue.Get());
    const HMODULE user32 = GetModuleHandleW(L"user32.dll");
    Probe probes[] = {
        { "Present", static_cast<const BYTE*>(swapChainMethods[8]) },
        { "Present1", static_cast<const BYTE*>(swapChainMethods[22]) },
        { "ResizeBuffers", static_cast<const BYTE*>(swapChainMethods[13]) },
        { "ExecuteCommandLists", static_cast<const BYTE*>(queueMethods[10]) },
        { "SetCursorPos", reinterpret_cast<const BYTE*>(GetProcAddress(user32, "SetCursorPos")) },
        { "ClipCursor", reinterpret_cast<const BYTE*>(GetProcAddress(user32, "ClipCursor")) },
    };
    for (auto& probe : probes) probe.Remember();
    const ULONG deviceReferences = References(renderer.device.Get());
    const ULONG queueReferences = References(renderer.queue.Get());
    renderer.failedPresents = 0;

    Step("loading");
    const HMODULE module = LoadLibraryW(scenario.dll.c_str());
    if (!module) Fatal("LoadLibrary failed: %lu", GetLastError());
    const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const BYTE*>(module) +
        reinterpret_cast<const IMAGE_DOS_HEADER*>(module)->e_lfanew);
    imageBegin = reinterpret_cast<uintptr_t>(module);
    imageEnd = reinterpret_cast<uintptr_t>(module) + headers->OptionalHeader.SizeOfImage;
    // Nothing of the DLL polls a key or asks for a folder before its hooks
    // are called, and no frame is presented until these are in place.
    if (!PatchImport(module, "USER32.dll", "GetAsyncKeyState", &FakeGetAsyncKeyState) ||
        !PatchImport(module, "USER32.dll", "GetForegroundWindow", &FakeGetForegroundWindow) ||
        !PatchImport(module, "SHELL32.dll", "SHGetFolderPathA", &FakeSHGetFolderPathA))
        Fatal("the DLL does not import what the test replaces");
    for (ULONGLONG until = GetTickCount64() + 60000; !probes[0].Patched() && GetTickCount64() < until;) Sleep(10);
    // The hooks are enabled together; give the last of them a moment.
    Sleep(100);
    for (int i = 0; i < 4; ++i) Expect(probes[i].Patched(), "%s is hooked", probes[i].name);

    Step("first frames");
    for (ULONGLONG until = GetTickCount64() + 30000; !Hooked(window) && GetTickCount64() < until;) renderer.Frame();
    Expect(Hooked(window), "the overlay starts and takes the window procedure");
    renderer.FramesFor(500);
    const size_t notice = Drawn(renderer.Presented(), clear);
    Expect(notice > 500, "the overlay draws its notice (%zu pixels)", notice);
    Expect(Echo(window, 40, 2), "a message reaches the game through the hook");
    long downs = hostKeyDowns, ups = hostKeyUps;
    SendMessageW(window, WM_KEYDOWN, TestKey, TestKeyDown);
    SendMessageW(window, WM_KEYUP, TestKey, TestKeyUp);
    Expect(hostKeyDowns == downs + 1 && hostKeyUps == ups + 1, "with the menu closed the game gets the keyboard");
    // The game's window takes its text in Unicode, and has to go on doing so
    // with the DLL's procedure in front of its own. As an ANSI window it
    // would get every character through the code page, and one that the
    // code page does not hold as a question mark.
    Expect(IsWindowUnicode(window) != FALSE, "the window still takes its text in Unicode");
    hostCharacter = 0;
    SendMessageW(window, WM_CHAR, TestCharacter, 1);
    Expect(hostCharacter == TestCharacter, "a character outside the ANSI code page reaches the game as typed (U+%04llX)",
        hostCharacter.load());

    // The DLL asks for the menu key once when a frame is presented and once
    // more when it draws its menu, and for the unload key in Present1 and in
    // that same drawing.
    Step("one overlay frame for each presented frame");
    long menuKey = keyQueries[VK_F1], unloadKey = keyQueries[VK_F11];
    renderer.Frame();
    const long nested = keyQueries[VK_F11] - unloadKey - 1;
    Expect(keyQueries[VK_F1] - menuKey == 2, "Present draws the overlay once (%ld key queries)", keyQueries[VK_F1] - menuKey);
    Note("on this system Present %s through the Present1 hook", nested > 0 ? "goes" : "does not go");
    menuKey = keyQueries[VK_F1];
    renderer.Frame(true);
    Expect(keyQueries[VK_F1] - menuKey == 2, "so does Present1 (%ld key queries)", keyQueries[VK_F1] - menuKey);

    Step("menu");
    {
        KeyPress key(VK_F1);
        renderer.Frame();
    }
    renderer.Frames(8);
    const size_t area = static_cast<size_t>(renderer.width) * renderer.height;
    const size_t menu = Drawn(renderer.Presented(), clear);
    Expect(menu > area / 10, "the menu opens (%zu of %zu pixels)", menu, area);
    downs = hostKeyDowns, ups = hostKeyUps;
    SendMessageW(window, WM_KEYDOWN, TestKey, TestKeyDown);
    Expect(hostKeyDowns == downs, "with the menu open a key press stays in the menu");
    SendMessageW(window, WM_KEYUP, TestKey, TestKeyUp);
    Expect(hostKeyUps == ups + 1, "the game still gets the key release");
    Expect(Echo(window, 40, 2), "the game still gets the messages that are not input");

    Step(mode == Mode::Quiet ? "resizing" : "resizing while messages arrive");
    lostEchoes = 0;
    traffic = mode != Mode::Quiet;
    renderer.FramesFor(400);
    const int sizes[][2] = { { 1024, 640 }, { 800, 500 }, { 1280, 720 } };
    for (const auto& size : sizes) {
        const HRESULT resized = renderer.Resize(size[0], size[1]);
        Expect(SUCCEEDED(resized), "ResizeBuffers succeeds with the overlay up (%dx%d, 0x%08lX)",
            size[0], size[1], static_cast<unsigned long>(resized));
        renderer.FramesFor(300);
    }
    Expect(Hooked(window), "the overlay is back after the resizes");
    const size_t resizedArea = static_cast<size_t>(renderer.width) * renderer.height;
    const size_t redrawn = Drawn(renderer.Presented(), clear);
    Expect(redrawn > resizedArea / 10, "and draws the menu again (%zu of %zu pixels)", redrawn, resizedArea);
    Expect(lostEchoes == 0, "no message was lost meanwhile (%ld)", lostEchoes.load());
    if (cycle % 2) {
        // Every other cycle unloads with the menu closed.
        KeyPress key(VK_F1);
        renderer.Frame();
    }
    renderer.Frames(3);

    if (mode == Mode::Subclass) {
        // Known before it is installed; nobody else changes it meanwhile.
        lateOriginal = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window, GWLP_WNDPROC));
        SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&LateWndProc));
    }
    Step("unloading");
    {
        KeyPress key(VK_F11);
        renderer.Frame(true);
    }
    // The DLL waits two seconds for calls that do not return before it
    // gives up; with a second subclass that is what it has to do.
    const ULONGLONG until = GetTickCount64() + (mode == Mode::Subclass ? 5000 : 20000);
    while (GetTickCount64() < until && (mode == Mode::Subclass || GetModuleHandleW(StagedDll))) {
        if (mode == Mode::Quiet) Sleep(5);
        else renderer.Frame();
    }
    const bool loaded = GetModuleHandleW(StagedDll) != nullptr;
    if (mode == Mode::Subclass) Expect(loaded, "the DLL stays loaded: another subclass still refers to its window procedure");
    else Expect(!loaded, "the DLL unloads");

    Step("after unloading");
    renderer.FramesFor(300);
    traffic = false;
    for (const auto& probe : probes) Expect(!probe.Patched(), "%s is as it was", probe.name);
    if (mode == Mode::Subclass) {
        const long before = lateCalls;
        Expect(Echo(window, 40, 2) && lateCalls > before, "the later subclass is still part of the chain");
    }
    else {
        Expect(!Hooked(window), "the window procedure is the game's again");
        Expect(Echo(window, 40, 2), "and answers");
    }
    Expect(IsWindowUnicode(window) != FALSE, "the window takes its text in Unicode");
    const HRESULT resized = renderer.Resize(1280, 720);
    Expect(SUCCEEDED(resized), "ResizeBuffers succeeds: no buffer is still held (0x%08lX)", static_cast<unsigned long>(resized));
    renderer.Frames(5);
    const size_t leftover = Drawn(renderer.Presented(), clear);
    Expect(leftover == 0, "nothing is drawn any more (%zu pixels)", leftover);
    const ULONG deviceNow = References(renderer.device.Get()), queueNow = References(renderer.queue.Get());
    Expect(deviceNow == deviceReferences, "the device has the references it had (%lu, before %lu)", deviceNow, deviceReferences);
    Expect(queueNow == queueReferences, "so has the command queue (%lu, before %lu)", queueNow, queueReferences);
    Expect(renderer.failedPresents == 0, "every Present succeeded (%ld failed)", renderer.failedPresents);
    if (scenario.debugLayer) {
        const int errors = renderer.DebugErrors();
        Expect(errors == 0, "the D3D12 debug layer has no error to report (%d)", errors);
    }
}

DWORD WINAPI RenderThread(void* parameter) {
    const Scenario& scenario = *static_cast<const Scenario*>(parameter);
    for (int cycle = 0; cycle < scenario.cycles; ++cycle) RunCycle(scenario, cycle);
    return 0;
}
}

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetUnhandledExceptionFilter(OnCrash);
    // It may be running beside the game, which goes first.
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);

    Mode mode = Mode::Busy;
    int cycles = 2;
    bool debugLayer = false;
    std::vector<std::wstring> paths;
    for (int i = 1; i < argc; ++i) {
        const std::wstring argument = argv[i];
        if (argument == L"busy") mode = Mode::Busy;
        else if (argument == L"quiet") mode = Mode::Quiet;
        else if (argument == L"subclass") mode = Mode::Subclass;
        else if (argument == L"--debug-layer") debugLayer = true;
        else if (!argument.empty() && iswdigit(argument[0]) && paths.size() == 2) cycles = _wtoi(argument.c_str());
        else paths.push_back(argument);
    }
    if (paths.size() != 2 || cycles < 1) {
        printf("usage: hook_host <dll> <memory_address.ini> [busy|quiet|subclass] [cycles] [--debug-layer]\n");
        return 2;
    }
    // A DLL that stayed loaded cannot be loaded again.
    if (mode == Mode::Subclass) cycles = 1;

    // Its own directory, emptied first: a run that ends with the DLL still
    // loaded cannot remove it.
    std::error_code error;
    const auto stage = std::filesystem::temp_directory_path() / L"t8_hook_host";
    std::filesystem::remove_all(stage, error);
    const auto appData = stage / L"LocalAppData";
    std::filesystem::create_directories(stage / L"T8FrameOfDestruction" / L"config", error);
    std::filesystem::create_directories(appData, error);
    std::filesystem::copy_file(paths[0], stage / StagedDll, std::filesystem::copy_options::overwrite_existing, error);
    if (error) Fatal("cannot copy the DLL: %s", error.message().c_str());
    std::filesystem::copy_file(paths[1], stage / L"T8FrameOfDestruction" / L"config" / L"memory_address.ini",
        std::filesystem::copy_options::overwrite_existing, error);
    if (error) Fatal("cannot copy memory_address.ini: %s", error.message().c_str());
    // The DLL asks for its paths in the ANSI code page.
    char narrow[MAX_PATH]{};
    BOOL lossy = FALSE;
    if (!WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, appData.c_str(), -1, narrow, MAX_PATH, nullptr, &lossy) || lossy)
        Fatal("%%TEMP%% has to be a path the ANSI code page can hold");
    stagedAppData = narrow;
    // Where the DLL's ImGui leaves imgui.ini: beside the game's executable
    // when it is in the game, and not in whatever directory this was run from.
    if (!SetCurrentDirectoryW(stage.c_str())) Fatal("cannot enter the staging directory: %lu", GetLastError());

    WNDCLASSEXW windowClass{ sizeof(windowClass) };
    windowClass.lpfnWndProc = HostWndProc;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"T8HookHostWindow";
    if (!RegisterClassExW(&windowClass)) Fatal("RegisterClassEx failed: %lu", GetLastError());
    // Neither is ever shown.
    const HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, windowClass.lpszClassName, L"hook host",
        WS_OVERLAPPEDWINDOW, 0, 0, 1280, 720, nullptr, nullptr, windowClass.hInstance, nullptr);
    focusProxy = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, windowClass.lpszClassName, L"hook host focus",
        WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, nullptr, nullptr, windowClass.hInstance, nullptr);
    if (!window || !focusProxy) Fatal("CreateWindowEx failed: %lu", GetLastError());

    Renderer renderer;
    renderer.Create(window, debugLayer);
    Scenario scenario{ renderer, stage / StagedDll, mode, cycles, debugLayer };
    progressAt = GetTickCount64();
    CloseHandle(CreateThread(nullptr, 0, Watchdog, nullptr, 0, nullptr));
    const HANDLE thread = CreateThread(nullptr, 0, RenderThread, &scenario, 0, nullptr);
    if (!thread) Fatal("CreateThread failed: %lu", GetLastError());
    while (MsgWaitForMultipleObjects(1, &thread, FALSE, 1, QS_ALLINPUT) != WAIT_OBJECT_0) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        if (traffic) SendTraffic(window);
    }
    CloseHandle(thread);

    const int failed = failures;
    printf(failed ? "hook host: %d check(s) FAILED\n" : "hook host OK\n", failed);
    fflush(stdout);
    const bool loaded = GetModuleHandleW(StagedDll) != nullptr;
    if (!loaded) {
        SetCurrentDirectoryW(stage.parent_path().c_str());
        std::filesystem::remove_all(stage, error);
    }
    // With the DLL still in the process, leave without running its exit code.
    if (loaded) TerminateProcess(GetCurrentProcess(), failed ? 1 : 0);
    return failed ? 1 : 0;
}
