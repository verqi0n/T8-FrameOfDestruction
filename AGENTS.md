# Repository notes

## Build
- Use Windows MSVC v143 and the Windows 10 SDK, in an x64 Visual Studio developer shell. The bundled `dll/minhook/lib/libMinHook.x64.lib` holds v143 link-time-optimized objects: a newer toolset compiles the project but cannot link it (C1047) without a MinHook library built by that toolset. The DLL's C++20/include settings are configured only for `Release|x64`; `Debug|x64` incorrectly declares an application. Use Release/x64 for verification.
- From the repository root, build either project independently:
  ```bat
  msbuild dll\dll.vcxproj /p:Configuration=Release /p:Platform=x64 /m
  msbuild injector\injector.vcxproj /p:Configuration=Release /p:Platform=x64 /m
  ```
- Direct DLL project builds produce `dll/x64/Release/dll.dll`. The project currently targets `.dll`, even if older `.asi` artifacts exist locally. Config deployment is manual; there is no post-build copy step.
- `.github/workflows/build.yml` builds every push to `main` with Visual Studio 2026 (`/p:PlatformToolset=v145`). In the runner's checkout only, it replaces the bundled MinHook library with one compiled from the MinHook source pinned there. It attests `T8FrameOfDestruction.asi` alone and uploads it, with `memory_address.ini`, laid out as in the game's `plugins` folder. Actions are pinned by commit hash; keep the version comment beside each in step with it.
- Sources are explicitly listed in `.vcxproj`; register new compilation units there. `dll/stdafx.h` links bundled MinHook and DXGI/D3D12 libraries via pragmas.

## Runtime and code boundaries
- `injector/main.cpp` ignores CLI arguments: it waits for `Polaris-Win64-Shipping.exe` and loads `./dll.dll` relative to the **working directory**. Run elevated from the staged DLL directory.
- Deploy `config/memory_address.ini` to `<DLL directory>/T8FrameOfDestruction/config/memory_address.ini`; a plain `config/` beside the DLL is insufficient. Keep this file in sync with reader changes.
- `dll/dllmain.cpp` initializes DX12 hooks on a worker thread. The DLL is DX12-only; other renderer hooks and backend selection have been removed. Only ImGui's DX12 and Win32 backends are compiled; its demo is excluded.
- Both present hooks end in `OnPresent` (`dll/d3d12hook.cpp`), which builds the overlay on the first frame and again after every `ResizeBuffers`; what it owns is guarded by `gOverlayMutex`. ImGui is used by two threads: the presenting one, and the window's, which hands it input through `dll/inputhooks.cpp`. Whatever starts an ImGui frame or destroys the context does so under `inputhook::LockImGui` / `AllowImGui`.
- Every detour and the window procedure start with `hooks::ActiveCall`; a new one needs the same first line. Unloading disables the hooks, waits for those calls to return and only then frees the module. If one has not returned after two seconds, or another module has subclassed the window since, the module stays loaded with its hooks disabled.
- The unload key (`F11`) is polled by the `Present1` hook alone; in `Present` it has been disabled since the first version. DXGI's `Present` does not pass through `Present1` (the hook host reports it), so the key only works where the game itself presents with `Present1`.
- Frame-data flow: `dll/d3d12hook.cpp` owns the reader/log, `dll/TekkenBot/GameReader.h` reads configured memory fields, `GameSnapshot.h` models them, and `GameLog.h` computes frame advantage and updates `dll/overlay.cpp` labels. Most game logic is header-defined.
- The frame a stance entry can be left from is worked out from the move's own cancels as soon as the move starts (`dll/TekkenBot/ActionFrame.h`, through the pointers in `[MovesetPlayerData]`); the game's own publication (`actionable_frame`) replaces it when it arrives, a frame or two later. Nothing is learned or saved: `actionable_frames.json` is no longer read. Offsets inside the move tables are in that header, not in the INI.
- `GameLog::update` re-reads the newest frames of the rollback ring with every new frame and replays the log from a checkpoint when they changed (online rollback, or a slot read mid-write). Keep every value derived from processed frames inside `GameLogState`, or it will not be restored.
- The compiled ImGui backends are `dll/imgui/imgui_impl_*.cpp`, **not** the duplicate files under `dll/imgui/backends/`. ImGui's examples, workflows, and formatter config belong to the vendored library.

## Focused verification
- For game-version address migrations, load the project skill `update-tekken-addresses` at `.opencode/skills/update-tekken-addresses/SKILL.md`. It covers frame/throw/spatial memory, voice RVAs, CE capture validation, replay checks, and deployment.
- The headless replay harness is outside the Visual Studio projects. From `dll/`, in an x64 developer **cmd** prompt:
  ```bat
  cl /nologo /std:c++20 /EHsc /MD /I. tests\replay.cpp TekkenBot\MoveInfoEnums.cpp /Fo%TEMP%\ /Fe%TEMP%\t8_replay.exe /link /OPT:REF
  python tests/compare_replay.py --exe "%TEMP%\t8_replay.exe" --python-root "PATH\TekkenBot420" --out "%TEMP%\cpp_replay"
  ```
- Requires a separate Python checkout with `tools/replay_fields.py` and six captures listed in `dll/tests/README.md`; they are not bundled here. The comparison checks emission/update frames and values with both player orientations, without opening the game.
- After conversion, replay one capture with `%TEMP%\t8_replay.exe %TEMP%\cpp_replay\jin_defs1.txt` (append `swap` to exchange players). This prints events; Python comparison is what checks expected results. Keep assertions enabled: the harness also checks signed decoding and persistence.
- `dll/tests/contact_timing.cpp` needs no captures: a scripted model checks late contacts, whiffed and late throws, juggles, stance entries and rollback corrections. Build it like the replay harness (`tests\contact_timing.cpp TekkenBot\MoveInfoEnums.cpp`) and run it without arguments.
- `dll/tests/action_frame.cpp` builds the same way and checks the cancel walk on move tables laid out in the test process. `dll/tests/action_frame_probe.cpp` (a single source, `PID memory_address.ini [seconds]`) compares the walk with what the running game publishes; rerun it after a game update, while performing stance entries.
- `dll/tests/hook_host.cpp` (a single source: `cl /nologo /std:c++20 /EHsc /MD tests\hook_host.cpp`, then `t8_hook_host.exe x64\Release\dll.dll ..\config\memory_address.ini [busy|quiet|subclass] [cycles] [--debug-layer]`) loads the built DLL into a stand-in process with a hidden window and a WARP swap chain. It checks hooking, drawing, input routing, resizes under message traffic and unloading, without the game, the keyboard or the focus. Run all three modes after a change to the hooks, the overlay's lifetime or the window procedure.
- See `dll/tests/README.md` for validated move cases and capture prerequisites. Rendering/hook changes still need in-game verification (`F1` menu, `F11` unload): the hook host does not have the game's renderer, fullscreen modes or other overlays.
