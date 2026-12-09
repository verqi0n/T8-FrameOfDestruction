#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <map>
#include <utility>
#include <vector>

// A move that can be left before its animation ends (most stance entries)
// carries extra property 0x82ef. When it runs, a frame or two into the move,
// the game walks the move's cancels and publishes the first frame a cancel
// starts from at or after the current one (actionable_frame). The same walk is
// done here on the same data, so the frame is known as soon as the move
// starts instead of when the game publishes it.
struct ActionFrameRule {
    enum class Trigger { None, Entered, Timer };
    Trigger trigger = Trigger::None;
    int trigger_frame = 0;      // frames spent in the move (Entered) or move timer (Timer)
    int length = 0;             // the result when no cancel is ahead
    std::vector<int> frames;    // frames the counted cancels start from, ascending

    // What the game publishes when the property runs with this move timer.
    int at(int timer) const {
        const auto next = std::lower_bound(frames.begin(), frames.end(), timer);
        return next == frames.end() ? length : (std::min)(length, *next);
    }

    // What the game is going to publish, given the move timer and the frames
    // spent in the move; 0 once the property has run, and when it never will.
    int predict(int timer, int entered) const {
        if (trigger == Trigger::Entered) {
            if (entered < 1 || entered > trigger_frame) return 0;
            return at(timer + trigger_frame - entered);
        }
        if (trigger == Trigger::Timer) return timer > trigger_frame ? 0 : at(trigger_frame);
        return 0;
    }
};

// Offsets inside the game's move tables (not the player structure, which
// memory_address.ini describes). Checked on 3.03.02; see dll/tests/README.md.
namespace ActionFrameLayout {
    constexpr uintptr_t MoveCancels = 0x98, MoveLength = 0x120, MoveProperties = 0x138;
    constexpr uintptr_t MovesetGroupCancels = 0x1e0, MovesetMoves = 0x230, MovesetMoveCount = 0x238;
    constexpr size_t MoveSize = 0x448, CancelSize = 0x28, PropertySize = 0x28, RequirementSize = 0x14;
    constexpr uint32_t ActionProperty = 0x82ef, RequirementEnd = 0x44c;
    constexpr uint32_t CancelEnd = 0x8000, GroupBegin = 0x8012, GroupEnd = 0x8013;
    // Cancels holding one of these requirements are not counted by the game.
    constexpr uint32_t IgnoredRequirements[] = { 0x29b, 0x29c, 0x3ff, 0x2e9, 0x321, 0x322 };
}

// `movesets` are the tables the move may belong to: a player's current
// moveset pointer can still be the opponent's on the first frame after a
// throw, and group cancels must come from the move's own moveset.
// Every read is checked and every walk bounded; anything unexpected gives a
// rule without a trigger, which leaves the game's own publication in charge.
template<class Read>
ActionFrameRule ReadActionFrameRule(uintptr_t move, std::initializer_list<uintptr_t> movesets, Read read) {
    using namespace ActionFrameLayout;
    struct PropertyEntry { uint32_t frame, unused; uint64_t requirements; uint32_t id; };
    struct Cancel {
        uint32_t command, command_high;
        uint64_t requirements, extradata;
        int32_t window_start, window_end, starting_frame;
        uint16_t target, option;
    };
    static_assert(sizeof(Cancel) == CancelSize);

    ActionFrameRule rule;
    uintptr_t properties = 0;
    if (!move || !read(move + MoveProperties, &properties, sizeof(properties)) || !properties) return {};

    // The game's own loops end at a zero frame.
    bool found = false;
    for (int i = 0; ; ++i) {
        PropertyEntry property{};
        if (i == 512 || !read(properties + i * PropertySize, &property, sizeof(property))) return {};
        if (!property.frame) break;
        if (property.id != ActionProperty) continue;
        if (found) return {};   // several publications: not seen, not guessed
        found = true;
        // It must run whatever the players are doing: nothing but empty
        // requirements before the end of its list.
        for (int j = 0; ; ++j) {
            uint32_t requirement = 0;
            if (j == 8 || !read(property.requirements + j * RequirementSize, &requirement, sizeof(requirement)))
                return {};
            if (requirement == RequirementEnd) break;
            if (requirement) return {};
        }
        // Bit 15: the frame counts from the entry into the move, which is not
        // the move timer when the move is entered part-way. Bit 14: every
        // frame from that timer on. Bit 13 (up to that timer) runs at once.
        if (property.frame & 0x8000) {
            rule.trigger = ActionFrameRule::Trigger::Entered;
            rule.trigger_frame = static_cast<int>(property.frame & 0x7fff);
        }
        else if (!(property.frame & 0x2000)) {
            rule.trigger = ActionFrameRule::Trigger::Timer;
            rule.trigger_frame = static_cast<int>(property.frame & 0x3fff);
        }
    }
    if (rule.trigger == ActionFrameRule::Trigger::None || rule.trigger_frame < 1) return {};

    uintptr_t cancels = 0, groups = 0;
    int32_t length = 0;
    for (const auto moveset : movesets) {
        uintptr_t moves = 0;
        uint64_t count = 0;
        if (!moveset || !read(moveset + MovesetMoves, &moves, sizeof(moves)) ||
            !read(moveset + MovesetMoveCount, &count, sizeof(count)) ||
            !moves || move < moves || (move - moves) % MoveSize || (move - moves) / MoveSize >= count) continue;
        if (!read(moveset + MovesetGroupCancels, &groups, sizeof(groups))) return {};
        break;
    }
    if (!groups || !read(move + MoveCancels, &cancels, sizeof(cancels)) || !cancels ||
        !read(move + MoveLength, &length, sizeof(length))) return {};

    // Requirement lists and cancel flags are shared by many cancels.
    std::map<std::pair<uint64_t, uint64_t>, bool> ignored;
    const auto is_ignored = [&](const Cancel& cancel, bool& failed) {
        const auto known = ignored.find({ cancel.requirements, cancel.extradata });
        if (known != ignored.end()) return known->second;
        uint32_t flags = 0;
        if (!read(cancel.extradata, &flags, sizeof(flags))) { failed = true; return true; }
        bool result = (flags & 0x3c00) == 0x2800 || (flags & 0x3c00) == 0x2c00 || (flags & 0x200000);
        for (int j = 0; !result; ++j) {
            uint32_t requirement = 0;
            if (j == 256 || !read(cancel.requirements + j * RequirementSize, &requirement, sizeof(requirement))) {
                failed = true;
                return true;
            }
            if (requirement == RequirementEnd) break;
            result = std::find(std::begin(IgnoredRequirements), std::end(IgnoredRequirements), requirement) !=
                std::end(IgnoredRequirements);
        }
        ignored[{ cancel.requirements, cancel.extradata }] = result;
        return result;
    };

    // The walk of the game: a group cancel continues in the moveset's shared
    // list and comes back at that list's end marker.
    uintptr_t at = cancels, resume = 0;
    Cancel cancel{};
    if (!read(at, &cancel, sizeof(cancel))) return {};
    for (int visited = 0; cancel.command != CancelEnd; ++visited) {
        if (visited == 4096) return {};
        bool skip = false;
        if (cancel.command == GroupBegin) {
            resume = at;
            at = groups + cancel.target * CancelSize;
            if (!read(at, &cancel, sizeof(cancel))) return {};
        }
        else if (cancel.command == GroupEnd) {
            if (!resume) return {};
            at = resume;
            skip = true;
        }
        if (!skip) {
            bool failed = false;
            if (!is_ignored(cancel, failed)) rule.frames.push_back(cancel.starting_frame);
            if (failed) return {};
        }
        at += CancelSize;
        if (!read(at, &cancel, sizeof(cancel))) return {};
    }
    if (cancel.window_start > 0) rule.frames.push_back(cancel.window_start);
    std::sort(rule.frames.begin(), rule.frames.end());
    rule.frames.erase(std::unique(rule.frames.begin(), rule.frames.end()), rule.frames.end());
    rule.length = length;
    return rule;
}
