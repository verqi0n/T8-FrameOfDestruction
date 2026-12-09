// Run headlessly: the frame a move can be left from, worked out from move
// tables laid out in this process the way the game lays out its own, and read
// through the production reader.
#include "stdafx.h"
#include "TekkenBot/GameReader.h"
#include <array>
#include <cassert>
#include <filesystem>

static std::string test_directory;
namespace helper {
    std::string GetCurrentDllDirectory() { return test_directory; }
}
namespace console {
    void AddLogError(const std::string& text) { throw std::runtime_error(text); }
}

namespace {
    struct Requirement { uint32_t id, values[4]; };
    struct Property { uint32_t frame, unused; const Requirement* requirements; uint32_t id, values[5]; };
    struct Cancel {
        uint64_t command;
        const Requirement* requirements;
        const uint32_t* flags;
        int32_t window_start, window_end, starting_frame;
        uint16_t target, option;
    };
    static_assert(sizeof(Requirement) == 0x14 && sizeof(Property) == 0x28 && sizeof(Cancel) == 0x28);

    const Requirement Always[]{ { 0 }, { 0x44c } };
    const Requirement Conditional[]{ { 0x123 }, { 0x44c } };
    const Requirement Uncounted[]{ { 0x55 }, { 0x3ff }, { 0x44c } };
    const Requirement Ordinary[]{ { 0x55 }, { 0x87, { 5 } }, { 0x44c } };
    const uint32_t Plain = 0x51, Special = 0x2851, Flagged = 0x200051;

    // Shared lists of the moveset: the second one starts at index 2.
    const Cancel Groups[]{
        { 0, Ordinary, &Plain, 1, 9, 5, 100 },
        { 0x8013 },
        { 0, Ordinary, &Plain, 1, 60, 18, 101 },
        { 0x4000000300000000ULL, Ordinary, &Plain, 1, 60, 1, 102 },
        { 0x8013 },
    };
    // 12, 14 and 16 belong to cancels the game leaves out.
    const Cancel Cancels[]{
        { 0, Ordinary, &Plain, 1, 60, 30, 103 },
        { 0, Ordinary, &Special, 1, 60, 12, 104 },
        { 0, Uncounted, &Plain, 1, 60, 14, 105 },
        { 0, Ordinary, &Flagged, 1, 60, 16, 106 },
        { 0x8012, Always, &Plain, 0, 0, 0, 2 },
        { 0, Always, &Plain, 20, 22, 22, 107 },
        { 0x8000, Always, &Plain, 40, 40, 40, 32769 },
    };
    const Cancel Unending[]{ { 0, Ordinary, &Plain, 1, 60, 30, 103 } };

    struct Move {
        std::array<uint8_t, 0x448> bytes{};
        Move(const Cancel* cancels, int32_t length, const Property* properties) {
            std::memcpy(bytes.data() + 0x98, &cancels, sizeof(cancels));
            std::memcpy(bytes.data() + 0x120, &length, sizeof(length));
            std::memcpy(bytes.data() + 0x138, &properties, sizeof(properties));
        }
        uintptr_t address() const { return reinterpret_cast<uintptr_t>(bytes.data()); }
    };

    // A moveset holding one move: the group cancels and the move table.
    struct Moveset {
        std::array<uint8_t, 0x300> bytes{};
        void hold(uintptr_t move) {
            const Cancel* groups = Groups;
            const uint64_t count = 1;
            std::memcpy(bytes.data() + 0x1e0, &groups, sizeof(groups));
            std::memcpy(bytes.data() + 0x230, &move, sizeof(move));
            std::memcpy(bytes.data() + 0x238, &count, sizeof(count));
        }
        uintptr_t address() const { return reinterpret_cast<uintptr_t>(bytes.data()); }
    };
    Moveset moveset, other_moveset;

    bool read(uintptr_t address, void* out, size_t size) {
        SIZE_T bytes = 0;
        return address && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address),
            out, size, &bytes) && bytes == size;
    }

    ActionFrameRule rule(const Property* properties, int length = 50, const Cancel* cancels = Cancels) {
        const Move move(cancels, length, properties);
        moveset.hold(move.address());
        return ReadActionFrameRule(move.address(), { moveset.address() }, read);
    }
}

int main() {
    using Trigger = ActionFrameRule::Trigger;
    // The usual stance entry: published on the second frame spent in the move.
    const Property second[]{ { 0x8001, 0, Always, 0x8276 }, { 0x8002, 0, Always, 0x82ef }, { 0 } };
    const auto stance = rule(second);
    assert(stance.trigger == Trigger::Entered && stance.trigger_frame == 2 && stance.length == 50);
    assert((stance.frames == std::vector<int>{ 1, 18, 22, 30, 40 }));
    assert(stance.at(1) == 1 && stance.at(2) == 18 && stance.at(19) == 22 && stance.at(31) == 40);
    assert(stance.at(41) == 50);              // nothing ahead: the animation's length
    assert(stance.predict(1, 1) == 18);       // the cancel on frame 1 has passed by then
    assert(stance.predict(2, 2) == 18);
    assert(stance.predict(3, 3) == 0);        // published: the game's value is used
    assert(stance.predict(20, 1) == 22);      // entered part-way through the animation
    assert(stance.predict(1, 0) == 0);
    assert(rule(second, 15).predict(1, 1) == 15);

    // Other frame encodings of a property.
    const Property first[]{ { 0x8001, 0, Always, 0x82ef }, { 0 } };
    assert(rule(first).predict(1, 1) == 1);
    const Property timed[]{ { 6, 0, Always, 0x82ef }, { 0 } };
    assert(rule(timed).trigger == Trigger::Timer && rule(timed).predict(1, 1) == 18);
    assert(rule(timed).predict(6, 6) == 18 && rule(timed).predict(7, 7) == 0);
    const Property onwards[]{ { 0x4000 | 19, 0, Always, 0x82ef }, { 0 } };
    assert(rule(onwards).predict(3, 3) == 22 && rule(onwards).predict(20, 20) == 0);
    const Property until[]{ { 0x2000 | 19, 0, Always, 0x82ef }, { 0 } };
    assert(rule(until).trigger == Trigger::None);

    // Nothing is expected when the game may not publish, or the tables are
    // not what the walk knows.
    const Property none[]{ { 0x8001, 0, Always, 0x8276 }, { 0 } };
    assert(rule(none).trigger == Trigger::None && rule(none).predict(1, 1) == 0);
    const Property conditional[]{ { 0x8002, 0, Conditional, 0x82ef }, { 0 } };
    assert(rule(conditional).trigger == Trigger::None);
    const Property twice[]{ { 0x8002, 0, Always, 0x82ef }, { 30, 0, Always, 0x82ef }, { 0 } };
    assert(rule(twice).trigger == Trigger::None);
    assert(rule(nullptr).trigger == Trigger::None);
    assert(ReadActionFrameRule(0, { moveset.address() }, read).trigger == Trigger::None);
    assert(ReadActionFrameRule(UINTPTR_MAX - 0x200, { moveset.address() }, read).trigger == Trigger::None);

    // The tables must be the ones the move belongs to: after a throw the
    // current moveset can still be the opponent's on the move's first frame.
    {
        const Move own(Cancels, 50, second), foreign(Cancels, 50, second);
        moveset.hold(own.address());
        other_moveset.hold(foreign.address());
        assert(ReadActionFrameRule(own.address(), { other_moveset.address(), moveset.address() }, read)
            .predict(1, 1) == 18);
        assert(ReadActionFrameRule(own.address(), { other_moveset.address() }, read).trigger == Trigger::None);
        assert(ReadActionFrameRule(own.address(), { 0, 0 }, read).trigger == Trigger::None);
    }

    // A list that runs into unreadable memory is discarded as a whole.
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    auto memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, info.dwPageSize * 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    assert(memory);
    DWORD previous = 0;
    assert(VirtualProtect(memory + info.dwPageSize, info.dwPageSize, PAGE_NOACCESS, &previous));
    auto last = reinterpret_cast<Cancel*>(memory + info.dwPageSize - sizeof(Cancel));
    *last = Unending[0];
    assert(rule(second, 50, last).trigger == Trigger::None);
    assert(VirtualFree(memory, 0, MEM_RELEASE));

    // Through the reader: the pointers sit in the player block, as in the game.
    const auto root = std::filesystem::temp_directory_path() /
        ("t8_action_frame_" + std::to_string(GetCurrentProcessId()));
    test_directory = root.string();
    std::filesystem::create_directories(root / "T8FrameOfDestruction/config");
    const char* shared =
        "[MemoryAddressOffsets]\nplayer_data_pointer_offset = 0\n"
        "[GameDataAddress]\nfacing = 0x70\n"
        "[PlayerDataAddress]\nmove_id = 0x0\nsimple_move_state = 0x4\nattack_type = 0x8\n"
        "attack_startup = 0xc\ncomplex_move_state = 0x10\ndamage_taken = 0x14\nmove_timer = 0x18\n"
        "recovery = 0x1c\nactionable_frame = 0x20\nchar_id = 0x24\nthrow_tech = 0x28\n"
        "input_direction = 0x2c\ninput_attack = 0x30\nstun_type = 0x34\nhit_outcome = 0x38\n";
    const auto configure = [&](const char* extra) {
        std::ofstream config(root / "T8FrameOfDestruction/config/memory_address.ini");
        config << shared << extra;
    };
    const Move move(Cancels, 50, second);
    moveset.hold(move.address());
    const auto block = [&](int timer, int entered) {
        std::vector<uint8_t> data(0x100);
        const auto put = [&](size_t offset, auto value) { std::memcpy(data.data() + offset, &value, sizeof(value)); };
        put(0x0, 1897); put(0x18, timer); put(0x1c, 55); put(0x20, -1); put(0x24, 6);
        put(0x40, move.address()); put(0x48, other_moveset.address()); put(0x50, entered);
        put(0x58, moveset.address());
        return data;
    };
    configure("[MovesetPlayerData]\nmove_pointer = 0x40\nmoveset_pointer = 0x48\nframes_in_move = 0x50\n"
        "own_moveset_pointer = 0x58\n");
    {
        GameReader reader;
        const auto entry = reader.make_snapshot(1, block(1, 1), 0x80, true);
        assert(entry->p1->expected_action_frame == 18);
        assert(entry->p2->expected_action_frame == 0);    // no move behind the second player
        assert(reader.make_snapshot(2, block(2, 2), 0x80, true)->p1->expected_action_frame == 18);
        assert(reader.make_snapshot(3, block(3, 3), 0x80, true)->p1->expected_action_frame == 0);
    }
    // An INI from before the walk keeps working and expects nothing.
    configure("");
    {
        GameReader reader;
        assert(reader.make_snapshot(1, block(1, 1), 0x80, true)->p1->expected_action_frame == 0);
    }
    std::filesystem::remove_all(root);
    std::cout << "Action frame checks passed\n";
}
