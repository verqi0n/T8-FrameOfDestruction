// External, read-only check of ActionFrame.h against the running game: it
// watches both players and compares the frame the walk expects with the one
// the game publishes in actionable_frame. Perform stance entries while it runs.
#include "TekkenBot/ActionFrame.h"
#include "TekkenBot/ConfigParser.h"
#include <Windows.h>
#include <TlHelp32.h>
#include <iostream>
#include <set>
#include <string>
#include <tuple>

static HANDLE process;
static bool Read(uintptr_t address, void* output, size_t size) {
    SIZE_T copied = 0;
    return address && ReadProcessMemory(process, reinterpret_cast<const void*>(address), output, size, &copied) &&
        copied == size;
}
template<class T> static T Get(uintptr_t address) {
    T value{};
    Read(address, &value, sizeof(value));
    return value;
}

int main(int argc, char** argv) {
    if (argc < 3) { std::cerr << "Usage: action_frame_probe PID memory_address.ini [seconds]\n"; return 2; }
    const auto pid = strtoul(argv[1], nullptr, 10);
    const auto seconds = argc > 3 ? strtoul(argv[3], nullptr, 10) : 60;
    ConfigParser parser;
    if (!pid || !parser.load(argv[2])) { std::cerr << "Cannot read the arguments\n"; return 2; }
    auto config = parser.data();
    const auto offset = [&](const char* section, const char* key) -> uintptr_t {
        const auto& values = config[section][key];
        if (values.empty()) { std::cerr << "Missing [" << section << "] " << key << '\n'; exit(2); }
        return values.front();
    };
    const auto trail = config["MemoryAddressOffsets"]["player_data_pointer_offset"];
    if (trail.empty()) { std::cerr << "Missing [MemoryAddressOffsets] player_data_pointer_offset\n"; return 2; }
    const auto stride = offset("MemoryAddressOffsets", "rollback_frame_offset");
    const auto second = offset("MemoryAddressOffsets", "p2_data_offset");
    const auto frame_count = offset("GameDataAddress", "frame_count");
    const auto character = offset("PlayerDataAddress", "char_id"), move_id = offset("PlayerDataAddress", "move_id");
    const auto timer = offset("PlayerDataAddress", "move_timer"), recovery = offset("PlayerDataAddress", "recovery");
    const auto published = offset("PlayerDataAddress", "actionable_frame");
    const auto move_pointer = offset("MovesetPlayerData", "move_pointer");
    const auto moveset_pointer = offset("MovesetPlayerData", "moveset_pointer");
    const auto own_moveset_pointer = offset("MovesetPlayerData", "own_moveset_pointer");
    const auto frames_in_move = offset("MovesetPlayerData", "frames_in_move");

    const auto modules = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (modules == INVALID_HANDLE_VALUE) { std::cerr << "Cannot enumerate modules\n"; return 2; }
    MODULEENTRY32 module{}; module.dwSize = sizeof(module);
    uintptr_t base = 0;
    if (Module32First(modules, &module)) do {
        if (_stricmp(module.szModule, "Polaris-Win64-Shipping.exe") == 0) {
            base = reinterpret_cast<uintptr_t>(module.modBaseAddr); break;
        }
    } while (Module32Next(modules, &module));
    CloseHandle(modules);
    process = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!base || !process) { std::cerr << "Cannot open the game for reading\n"; return 2; }

    std::map<std::tuple<uintptr_t, uintptr_t, uintptr_t>, ActionFrameRule> rules;
    struct Seen { int frame = 0, move = 0, timer = 0, expected = 0; } previous[2];
    std::set<std::pair<int, int>> reported;
    int last = -1, frames = 0, matches = 0, ahead = 0, mismatches = 0, unexplained = 0;
    const auto report = [&](const char* what, int who, int id, int move, int at, int expected, int live) {
        if (!reported.insert({ id, move }).second) return;
        std::cout << what << ": player " << who + 1 << " character " << id << " move " << move
            << " timer " << at << " expected " << expected << " published " << live << '\n';
    };
    for (const auto end = GetTickCount64() + seconds * 1000ULL; GetTickCount64() < end; Sleep(50)) {
        uintptr_t ring = base;
        for (const auto step : trail) ring = ring ? Get<uintptr_t>(ring + step) : 0;
        if (!ring) continue;
        std::map<int, uintptr_t> blocks;
        for (int i = 0; i < 32; ++i) blocks[Get<int>(ring + i * stride + frame_count)] = ring + i * stride;
        if (!blocks.empty() && blocks.rbegin()->first < last) last = -1;   // the counter restarted
        for (const auto& [frame, block] : blocks) {
            if (frame <= last) continue;
            Seen now[2];
            for (int who = 0; who < 2; ++who) {
                const auto player = block + who * second;
                const auto move = Get<uintptr_t>(player + move_pointer);
                const auto moveset = Get<uintptr_t>(player + moveset_pointer);
                const auto own = Get<uintptr_t>(player + own_moveset_pointer);
                auto rule = rules.find({ move, moveset, own });
                if (rule == rules.end())
                    rule = rules.emplace(std::make_tuple(move, moveset, own),
                        ReadActionFrameRule(move, { moveset, own }, Read)).first;
                const int at = Get<int>(player + timer), live = Get<int>(player + published);
                const int id = Get<int>(player + character), number = Get<int>(player + move_id);
                const int expected = rule->second.predict(at, Get<int>(player + frames_in_move));
                now[who] = { frame, number, at, live > 0 ? 0 : expected };
                // Past the move's end the value shortens nothing and is not used.
                if (live <= 0 || live >= Get<int>(player + recovery)) continue;
                const auto& before = previous[who];
                if (expected > 0) {
                    if (expected == live) ++matches;
                    else { ++mismatches; report("MISMATCH", who, id, number, at, expected, live); }
                }
                else if (rule->second.trigger == ActionFrameRule::Trigger::None) {
                    ++unexplained;
                    report("published without a rule", who, id, number, at, 0, live);
                }
                if (before.expected > 0 && before.frame + 1 == frame && before.move == number &&
                    before.timer + 1 == at) {
                    if (before.expected == live) ++ahead;
                    else { ++mismatches; report("MISMATCH a frame ahead", who, id, number, at, before.expected, live); }
                }
            }
            // The slot was reused while it was being read.
            if (Get<int>(block + frame_count) != frame) break;
            previous[0] = now[0];
            previous[1] = now[1];
            last = frame;
            ++frames;
        }
    }
    CloseHandle(process);
    std::cout << "frames=" << frames << " moves=" << rules.size() << " publications matched=" << matches
        << " known a frame ahead=" << ahead << " mismatches=" << mismatches
        << " frames published without a rule=" << unexplained << '\n';
    if (mismatches) return 1;
    return matches ? 0 : 3;   // 3: no stance entry was seen
}
