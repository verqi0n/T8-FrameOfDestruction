// Run headlessly: exercise the production memory reader against real page protections.
#include "stdafx.h"
#include "TekkenBot/GameReader.h"
#include <cassert>
#include <filesystem>

static std::string test_directory;
static std::vector<std::string> errors;
namespace helper {
    std::string GetCurrentDllDirectory() { return test_directory; }
}
namespace console {
    void AddLogError(const std::string& text) { errors.push_back(text); }
}

static const auto root = std::filesystem::temp_directory_path() /
    ("t8_reader_memory_" + std::to_string(GetCurrentProcessId()));

static void configure(const std::string& text) {
    std::ofstream config(root / "T8FrameOfDestruction/config/memory_address.ini", std::ios::binary | std::ios::trunc);
    config << text;
}

// The player fields a snapshot is made of, four bytes apart. One of them can
// be left out (no value given) or be given another value.
static std::string player_fields(const char* changed = nullptr, const char* value = nullptr) {
    std::string text = "[PlayerDataAddress]\n";
    int offset = 0;
    for (const std::string name : { "move_id", "simple_move_state", "attack_type", "attack_startup",
        "complex_move_state", "damage_taken", "move_timer", "recovery", "char_id", "throw_tech",
        "input_direction", "input_attack", "stun_type", "hit_outcome" }) {
        if (!changed || name != changed) text += std::format("{} = {:#x}\n", name, offset);
        else if (value) text += name + " = " + value + "\n";
        offset += 4;
    }
    return text;
}

// What making a snapshot with this INI fails with; empty when it works.
static std::string snapshot_error(const std::string& ini) {
    configure(ini);
    GameReader reader;
    try { reader.make_snapshot(1, std::vector<uint8_t>(0x100), 0x80, true); }
    catch (const std::exception& e) { return e.what(); }
    return {};
}

static bool mentions(const std::string& text, const char* part) {
    return text.find(part) != std::string::npos;
}

// The reader reports what it cannot work without by name, once, and stops.
static void expect_report(const std::string& ini, const char* named) {
    configure(ini);
    GameReader reader;
    const auto before = errors.size();
    assert(reader.get_recent_states(4).empty());
    assert(errors.size() == before + 1);
    assert(mentions(errors.back(), named));
    assert(reader.get_recent_states(4).empty() && !reader.get_updated_state(0));
    assert(errors.size() == before + 1);
}

static void expect_failure(uintptr_t address, int size) {
    GameReader reader;
    const auto before = errors.size();
    bool caught = false;
    try { reader.get_block_of_data(address, size); }
    catch (const ReadProcessMemoryException&) { caught = true; }
    assert(caught);
    assert(errors.size() == before + 1);
    assert(errors.back().find("Update T8FrameOfDestruction and memory_address.ini") != std::string::npos);
    // Subsequent render ticks must not retry reads or flood the console.
    assert(!reader.get_updated_state(0));
    assert(!reader.read_local_is_p1());
    assert(!reader.read_camera());
    try { reader.get_block_of_data(address, size); }
    catch (const ReadProcessMemoryException&) {}
    assert(errors.size() == before + 1);
}

int main() {
    test_directory = root.string();
    std::filesystem::create_directories(root / "T8FrameOfDestruction/config");
    configure("[MemoryAddressOffsets]\nplayer_data_pointer_offset = 0\n");

    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const auto page = info.dwPageSize;
    auto memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, page * 2,
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    assert(memory);
    memory[0] = 42;
    GameReader reader;
    assert(reader.get_block_of_data(reinterpret_cast<uintptr_t>(memory), 1)[0] == 42);
    DWORD previous = 0;
    assert(VirtualProtect(memory + page, page, PAGE_NOACCESS, &previous));
    expect_failure(UINTPTR_MAX, 8); // Address from the reported crash.
    expect_failure(reinterpret_cast<uintptr_t>(memory + page - 4), 8);
    expect_failure(reinterpret_cast<uintptr_t>(memory + page), 8);
    assert(VirtualFree(memory, 0, MEM_RELEASE));
    expect_failure(reinterpret_cast<uintptr_t>(memory), 8);
    bool caught = false;
    try { GameReader::get_4_bytes_from_data_block({1, 2, 3}, 0); }
    catch (const std::runtime_error&) { caught = true; }
    assert(caught);

    // The INI is edited by hand after a game update. What an editor does to
    // the file must not change what is read from it, and a value that is not
    // a number must not be taken for another number.
    {
        const auto path = root / "parser.ini";
        { std::ofstream out(path, std::ios::binary);
          out << "\xEF\xBB\xBF[ First ]\r\n"
                 "trail = 0x959a320 0X10\t68,8   0x88  ; the pointers to follow\r\n"
                 "\tspaced\t=\t0x1c440\t\r\n"
                 "# skipped = 1\r\n"
                 "empty =\r\n"
                 "typo = 0x1G40\r\n"
                 "prefix = 0x\r\n"
                 "negative = -0x10\r\n"
                 "word = 0x10 abc xyz\r\n"
                 "wide = 0x10000000000000000\r\n"
                 "largest = 0xFFFFFFFFFFFFFFFF\r\n"
                 "[Second]\r\nkey = 1\r\n"; }
        ConfigParser parser;
        assert(parser.load(path.string()));
        const auto& data = parser.data();
        assert(data.size() == 2 && data.count("First") && data.count("Second"));
        const auto& first = data.at("First");
        assert((first.at("trail") == std::vector<uintptr_t>{ 0x959a320, 0x10, 0x68, 0x8, 0x88 }));
        assert((first.at("spaced") == std::vector<uintptr_t>{ 0x1c440 }));
        assert(first.size() == 9 && !first.count("skipped"));
        for (const char* rejected : { "empty", "typo", "prefix", "negative", "word", "wide" })
            assert(first.at(rejected).empty());
        assert((first.at("largest") == std::vector<uintptr_t>{ UINT64_MAX }));
        assert((data.at("Second").at("key") == std::vector<uintptr_t>{ 1 }));
        assert(!ConfigParser().load((root / "missing.ini").string()));
    }

    // A byte order mark does not hide the first section. Nothing is reported:
    // there is no game here, which the reader takes for being outside a match.
    {
        configure("\xEF\xBB\xBF[MemoryAddressOffsets]\r\nplayer_data_pointer_offset = 0\r\n");
        GameReader marked;
        const auto before = errors.size();
        assert(marked.get_recent_states(4).empty() && errors.size() == before);
    }
    // An empty pointer trail used to end at the game's own module, whose
    // header was then read as the players' data.
    expect_report("[MemoryAddressOffsets]\nrollback_frame_offset = 0x1c440\n", "player_data_pointer_offset");
    expect_report("[MemoryAddressOffsets]\nplayer_data_pointer_offset =\n", "player_data_pointer_offset");
    expect_report("[MemoryAddressOffsets]\nplayer_data_pointer_offset = 0x959a320 0x1O\n",
        "player_data_pointer_offset");
    expect_report("[Renamed]\nplayer_data_pointer_offset = 0\n", "[MemoryAddressOffsets]");

    // The same goes for the fields of a frame.
    const std::string head = "[MemoryAddressOffsets]\nplayer_data_pointer_offset = 0\n";
    const std::string game = "[GameDataAddress]\nfacing = 0x70\n";
    assert(snapshot_error(head + game + player_fields()).empty());
    assert(mentions(snapshot_error(head + game), "[PlayerDataAddress] is missing"));
    assert(mentions(snapshot_error(head + player_fields()), "[GameDataAddress] facing"));
    assert(mentions(snapshot_error(head + game + player_fields("recovery")), "\"recovery\""));
    assert(mentions(snapshot_error(head + game + player_fields("stun_type", "")), "[PlayerDataAddress] stun_type"));
    assert(mentions(snapshot_error(head + game + player_fields("stun_type", "0x3G")), "[PlayerDataAddress] stun_type"));
    assert(mentions(snapshot_error(head + game + player_fields("hit_outcome", "0x20000000")), "out of range"));
    assert(mentions(snapshot_error(head + game + player_fields("hit_outcome", "0xfe")), "outside the memory block"));

    std::filesystem::remove_all(root);
    std::cout << "Reader memory checks passed\n";
}
