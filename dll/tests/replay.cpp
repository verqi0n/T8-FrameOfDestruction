// Headless replay of the production reader, snapshots and GameLog.
// Rendering/logging endpoints are stubs; no process attachment or DLL loading.
#include "stdafx.h"
#include "TekkenBot/GameLog.h"
#include <fstream>
#include <cassert>

static int current_frame;
namespace console {
    std::shared_ptr<PlayerSnapshot> p1, p2;
    void AddLog(const std::string&) {}
    void AddLogError(const std::string& text) { throw std::runtime_error(text); }
}
namespace overlay {
    void UpdateThrowTimeline(int, const ThrowTimeline&) {}
    void ClearThrowTimelines() {}
    static uint64_t next_id = 0;
    static std::map<uint64_t, std::string> texts;
    uint64_t AddFlyingText(const std::string& text, const std::optional<ScreenAnchor>&, const std::string&,
        const std::optional<WorldPoint>&) {
        texts[++next_id] = text;
        std::cout << current_frame << '\t' << text << '\n';
        return next_id;
    }
    void UpdateFlyingText(uint64_t id, const std::string& text) {
        assert(texts.count(id) == 1);
        texts[id] = text;
        std::cout << current_frame << '\t' << text << '\n';
    }
    void RemoveFlyingText(uint64_t id) {
        assert(texts.count(id) == 1);
        texts.erase(id);
        std::cout << current_frame << "\tremoved\n";
    }
}

// The frame a move can be left from: what the game published, and before that
// what the reader expects it to publish.
static void test_action_frame(const std::shared_ptr<PlayerSnapshot>& template_player) {
    auto player = std::make_shared<PlayerSnapshot>(*template_player);
    player->recovery = 55;
    player->actionable_frame = -1;
    player->expected_action_frame = 0;
    assert(!GameLog::get_action_frame(player));
    player->expected_action_frame = 26;
    assert(GameLog::get_action_frame(player) == 26);
    // The publication belongs to the running move and replaces the expectation.
    player->actionable_frame = 24;
    assert(GameLog::get_action_frame(player) == 24);
    // A frame at or past the move's end shortens nothing.
    player->actionable_frame = 55;
    player->expected_action_frame = 55;
    assert(!GameLog::get_action_frame(player));
}

struct ReplayFrame {
    int frame = 0;
    std::shared_ptr<PlayerSnapshot> players[2];
};

// Captures hold the player fields only, not the move tables the reader walks.
// Within one run of a move the game publishes what the reader would have
// worked out, so the frames before the publication take it from there.
static void expect_action_frames(std::vector<ReplayFrame>& frames) {
    for (int side = 0; side < 2; ++side) {
        for (size_t i = frames.size(); i-- > 1;) {
            const auto& later = frames[i].players[side];
            auto& earlier = frames[i - 1].players[side];
            const int value = later->actionable_frame > 0 ? later->actionable_frame : later->expected_action_frame;
            if (value > 0 && earlier->actionable_frame <= 0 && !earlier->expected_action_frame &&
                earlier->char_id == later->char_id && earlier->move_id == later->move_id &&
                earlier->raw_move_timer + 1 == later->raw_move_timer &&
                frames[i - 1].frame + 1 == frames[i].frame) {
                earlier->expected_action_frame = value;
            }
        }
    }
}

int main(int argc, char** argv) {
    assert(MoveInfoEnums::SafeEnum<MoveInfoEnums::AttackType>::to_string(
        static_cast<MoveInfoEnums::AttackType>(6291460)) == "S.LOW");
    assert(MoveInfoEnums::SafeEnum<MoveInfoEnums::AttackType>::to_string(
        static_cast<MoveInfoEnums::AttackType>(1048579)) == "S.MID");
    if (argc < 2) return 2;
    assert(GameReader::get_4_bytes_from_data_block({ 0xf7, 0xff, 0xff, 0xff }, 0) == -9);
    assert(GameReader::get_4_bytes_from_data_block({ 0xff, 0xff, 0xff, 0xff }, 0) == -1);
    std::ifstream input(argv[1]);
    size_t count;
    if (!(input >> count) || count > 100) return 2;
    std::vector<std::string> names(count);
    for (auto& name : names) input >> name;
    std::vector<ReplayFrame> frames;
    for (ReplayFrame frame; input >> frame.frame; frames.push_back(frame)) {
        for (auto& player : frame.players) {
            std::map<std::string, int> fields;
            for (const auto& name : names) {
                uint32_t value;
                if (!(input >> value)) return 3;
                std::vector<uint8_t> bytes(4);
                for (int i = 0; i < 4; ++i) bytes[i] = static_cast<uint8_t>(value >> (8 * i));
                fields[name] = GameReader::get_4_bytes_from_data_block(bytes, 0);
            }
            player = std::make_shared<PlayerSnapshot>(fields);
        }
    }
    if (!frames.empty()) test_action_frame(frames.front().players[0]);
    expect_action_frames(frames);
    GameLog log;
    for (auto& frame : frames) {
        current_frame = frame.frame;
        if (argc > 2) std::swap(frame.players[0], frame.players[1]);
        try {
            log.track_gamedata(std::make_shared<GameSnapshot>(frame.players[0], frame.players[1], current_frame, false));
        }
        catch (const std::exception& error) {
            std::cerr << "frame " << current_frame << ": " << error.what() << '\n';
            return 4;
        }
    }
    return 0;
}
