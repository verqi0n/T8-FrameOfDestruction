// Headless frame-advantage checks on scripted exchanges, without captures.
// A small model of the simulation feeds the production snapshots and GameLog:
// the outcome is registered on the contact frame, the reaction (and its
// recovery) starts on the next one, and the game latches its own advantage once
// both moves are past their active frames. The rollback cases show the log a
// mispredicted timeline first and the re-simulated frames afterwards.
// Run without arguments to check the expected labels; pass "print" to list
// every label event instead.
#include "stdafx.h"
#include "TekkenBot/GameLog.h"
#include <cassert>
#include <functional>

namespace console {
    std::shared_ptr<PlayerSnapshot> p1, p2;
    void AddLog(const std::string&) {}
    void AddLogError(const std::string& text) { throw std::runtime_error(text); }
}

static int current_frame;
struct Label { std::string text; bool ring = false; bool removed = false; int frame = 0; int updates = 0; };
static std::map<uint64_t, Label> labels;
static bool print_events = false;

namespace overlay {
    void UpdateThrowTimeline(int, const ThrowTimeline&) {}
    void ClearThrowTimelines() {}
    static uint64_t next_id = 0;
    uint64_t AddFlyingText(const std::string& text, const std::optional<ScreenAnchor>&,
        const std::string& hit_type, const std::optional<WorldPoint>&) {
        labels[++next_id] = { text, !hit_type.empty(), false, current_frame };
        if (print_events) std::cout << "  " << current_frame << " add " << text << '\n';
        return next_id;
    }
    void UpdateFlyingText(uint64_t id, const std::string& text) {
        if (!labels.count(id) || labels[id].removed) return;
        if (labels[id].text != text) ++labels[id].updates;
        labels[id].text = text;
        if (print_events) std::cout << "  " << current_frame << " update " << text << '\n';
    }
    void RemoveFlyingText(uint64_t id) {
        if (!labels.count(id)) return;
        labels[id].removed = true;
        if (print_events) std::cout << "  " << current_frame << " remove " << labels[id].text << '\n';
    }
}

namespace {
    using Outcome = MoveInfoEnums::HitOutcome;
    constexpr int Standing = 32769;
    constexpr int High = 10485765, Mid = 8388610, Throw = 6291466;
    constexpr uint32_t ThrowTag = 3758096415u; // TE2

    struct Move {
        int id = 0, startup = 0, last_active = 0, recovery = 0, type = 0;
        int cancel_end = 0;   // last frame of the input cancel windows
        int action = -1;      // published actionable frame (stance entries)
        int action_at = 2;    // frame on which the game publishes it
        bool walked = true;   // the reader worked that frame out from the move's cancels
    };
    struct Reaction {
        int id = 0, length = 0;
        Outcome outcome = Outcome::NONE;
        int simple = 3, complex = 0, damage = 0;
        int block_lag = 0;    // frames spent in a guard state before the block reaction
        bool thrown = false;
    };

    struct Fighter {
        int character = 0;
        Move move{ Standing, 0, 0, 100, 0 };
        int timer = 1;
        Outcome outcome = Outcome::NONE;
        int simple = 3, complex = 0, damage = 0, published = 0, actionable = -1;
        uint32_t tech = 0;
        bool latched = false;
        std::optional<Move> next;
        std::optional<Reaction> reaction;
        int reaction_delay = 0;

        void start(const Move& value) {
            move = value; timer = 1; published = 0; latched = false; actionable = -1;
        }
        void idle() {
            start({ Standing, 0, 0, 100, 0 });
            outcome = Outcome::NONE; simple = 3; complex = 0; tech = 0;
        }
        bool attacking() const { return move.startup > 0 && timer <= move.last_active; }
        int remaining() const { return move.recovery - timer; }
    };

    class Match {
    public:
        Fighter fighters[2];
        GameLog log;
        std::vector<std::shared_ptr<GameSnapshot>> history;
        int frame = 1000;
        bool swap = false;
        bool record_only = false;

        Match(bool swapped, bool recording = false) : swap(swapped), record_only(recording) {
            fighters[0].character = 6;
            fighters[1].character = 8;
        }

        void act(int side, const Move& move) { fighters[side].next = move; }

        // The attacker's hitbox reaches the defender on the given move frame.
        void connect(int side, int move_frame, const Reaction& reaction) {
            contacts.push_back({ side, move_frame, reaction });
        }

        void run(int frames) {
            for (int i = 0; i < frames; ++i) tick();
        }

        void tick() {
            ++frame;
            for (auto& fighter : fighters) {
                if (fighter.reaction && fighter.reaction_delay-- == 0) {
                    const auto reaction = *fighter.reaction;
                    fighter.reaction.reset();
                    fighter.start({ reaction.id, 0, 0, reaction.length, 0 });
                    fighter.simple = reaction.simple;
                    fighter.complex = reaction.complex;
                    fighter.next.reset();
                }
                else if (fighter.next) {
                    fighter.start(*fighter.next);
                    fighter.next.reset();
                }
                else if (++fighter.timer > fighter.move.recovery) {
                    fighter.idle();
                }
                if (fighter.move.action > 0 && fighter.timer == fighter.move.action_at)
                    fighter.actionable = fighter.move.action;
            }
            for (auto it = contacts.begin(); it != contacts.end();) {
                auto& attacker = fighters[it->side];
                auto& defender = fighters[1 - it->side];
                if (attacker.move.startup == 0 || attacker.timer != it->move_frame) { ++it; continue; }
                defender.outcome = it->reaction.outcome;
                defender.damage += it->reaction.damage;
                if (it->reaction.thrown) {
                    // A throw swaps both fighters into paired animations at once.
                    defender.tech = ThrowTag;
                    defender.start({ it->reaction.id, 0, 0, it->reaction.length, 0 });
                    attacker.start({ attacker.move.id + 1, 0, 0, attacker.move.recovery, Throw });
                }
                else {
                    defender.reaction = it->reaction;
                    defender.reaction_delay = it->reaction.block_lag;
                    if (it->reaction.block_lag) defender.complex = 12; // walk/guard
                }
                it = contacts.erase(it);
            }
            // The game latches its advantage once per move, when nothing can
            // interrupt either animation any more.
            for (int side = 0; side < 2; ++side) {
                auto& self = fighters[side];
                const auto& other = fighters[1 - side];
                // Nothing is published for an airborne opponent.
                const bool open = self.attacking() || other.attacking() ||
                    self.simple == 14 || other.simple == 14 ||
                    self.timer <= self.move.cancel_end || other.timer <= other.move.cancel_end;
                if (!open && !self.latched && self.timer > 1) {
                    self.published = std::max(0, other.remaining()) - std::max(0, self.remaining());
                    self.latched = true;
                }
            }
            auto first = snapshot(fighters[0]), second = snapshot(fighters[1]);
            if (swap) std::swap(first, second);
            history.push_back(std::make_shared<GameSnapshot>(first, second, frame, false));
            if (record_only) return;
            current_frame = frame;
            log.track_gamedata(history.back());
        }

    private:
        struct Contact { int side, move_frame; Reaction reaction; };
        std::vector<Contact> contacts;

        static std::shared_ptr<PlayerSnapshot> snapshot(const Fighter& fighter) {
            return std::make_shared<PlayerSnapshot>(std::map<std::string, int>{
                { "move_id", fighter.move.id }, { "simple_move_state", fighter.simple },
                { "attack_type", fighter.move.type }, { "attack_startup", fighter.move.startup },
                { "complex_move_state", fighter.complex }, { "damage_taken", fighter.damage },
                { "move_timer", fighter.timer }, { "recovery", fighter.move.recovery },
                { "actionable_frame", fighter.actionable },
                { "expected_action_frame", fighter.move.action > 0 && fighter.move.walked &&
                    fighter.timer <= fighter.move.action_at ? fighter.move.action : 0 },
                { "published_frame_advantage", fighter.published },
                { "char_id", fighter.character }, { "throw_tech", static_cast<int>(fighter.tech) },
                { "input_direction", 0x20 }, { "input_attack", 0 },
                { "stun_type", fighter.outcome == Outcome::NONE ? 0 : 0x100 },
                { "hit_outcome", static_cast<int>(fighter.outcome) }
            });
        }
    };

    // Jin's jab from the 3.03.02 address checks: startup 10, recovery 27,
    // 18 frames of block stun and 25 of hit stun.
    const Move Jab{ 1596, 10, 12, 27, High, 16 };
    const Reaction JabBlock{ 300, 18, Outcome::BLOCKED_STANDING, 3, 11 };
    const Reaction JabHit{ 310, 25, Outcome::NORMAL_HIT_STANDING, 3, 16, 5 };
    const Move Slow{ 1700, 15, 20, 45, Mid, 22 };
    const Reaction SlowHit{ 320, 30, Outcome::NORMAL_HIT_STANDING, 3, 16, 20 };
    const Reaction SlowBlock{ 330, 22, Outcome::BLOCKED_STANDING, 3, 11 };

    struct Expected { std::string text; bool ring; };

    std::vector<Expected> shown() {
        std::vector<Expected> actual;
        for (const auto& [id, label] : labels)
            if (!label.removed) actual.push_back({ label.text, label.ring });
        return actual;
    }

    void check(const std::string& name, const std::vector<Expected>& expected) {
        const auto actual = shown();
        if (print_events) {
            std::cout << "  =>";
            for (const auto& label : actual) std::cout << ' ' << label.text << (label.ring ? "(ring)" : "");
            std::cout << '\n';
            return;
        }
        bool same = actual.size() == expected.size();
        for (size_t i = 0; same && i < actual.size(); ++i)
            same = actual[i].text == expected[i].text && actual[i].ring == expected[i].ring;
        if (same) return;
        std::cerr << name << ": got";
        for (const auto& label : actual) std::cerr << ' ' << label.text << (label.ring ? "(ring)" : "");
        std::cerr << '\n';
        std::exit(1);
    }

    // `steady`: every label must be right when it appears, never corrected.
    void scenario(const char* name, const std::function<void(Match&)>& script,
        const std::vector<Expected>& expected, bool steady = false) {
        for (bool swap : { false, true }) {
            labels.clear();
            overlay::next_id = 0;
            const auto title = std::string(name) + (swap ? " (swapped)" : "");
            if (print_events) std::cout << title << '\n';
            Match match(swap);
            match.run(5);
            script(match);
            check(title, expected);
            for (const auto& [id, label] : labels) {
                if (!steady || print_events || (!label.removed && !label.updates)) continue;
                std::cerr << title << ": a label was corrected after it appeared" << std::endl;
                std::exit(1);
            }
        }
    }

    // Online, the game shows a predicted timeline and re-simulates its last
    // frames once the remote input arrives. The log sees `shown` frames of the
    // prediction, then the newest frames of the corrected timeline on every
    // update, the way GameLog::update reads them from the rollback ring.
    void rollback(const char* name, const std::function<void(Match&)>& predicted,
        const std::function<void(Match&)>& corrected, int shown_frames,
        const std::vector<Expected>& expected, size_t created) {
        for (bool swap : { false, true }) {
            labels.clear();
            overlay::next_id = 0;
            const auto title = std::string(name) + (swap ? " (swapped)" : "");
            if (print_events) std::cout << title << '\n';
            Match prediction(swap, true), correction(swap, true);
            prediction.run(5);
            correction.run(5);
            predicted(prediction);
            corrected(correction);
            GameLog log;
            const auto feed = [&](const Match& match, size_t index) {
                const size_t first = index >= 8 ? index - 8 : 0;
                current_frame = match.history[index]->frame_count;
                log.track_recent({ match.history.begin() + first, match.history.begin() + index + 1 });
            };
            const size_t seen = 5 + shown_frames;
            for (size_t index = 0; index < seen; ++index) feed(prediction, index);
            for (size_t index = seen; index < correction.history.size(); ++index) feed(correction, index);
            check(title, expected);
            // A label both timelines agree on must not be created twice.
            if (!print_events && labels.size() != created) {
                std::cerr << title << ": " << labels.size() << " labels were created\n";
                std::exit(1);
            }
        }
    }

    void ring_order() {
        using Slot = GameReader::RingSlot;
        // Written in address order starting at slot 3: 13 14 15 16, then a
        // rollback to 14 and the frames 14 15 16 17 simulated again.
        std::vector<Slot> slots{ { 15, 0 }, { 16, 1 }, { 17, 2 }, { 13, 3 }, { 14, 4 }, { 15, 5 }, { 16, 6 }, { 14, 7 } };
        GameReader::order_ring(slots);
        const std::vector<std::pair<int, uintptr_t>> expected{ { 17, 2 }, { 16, 1 }, { 15, 0 }, { 14, 7 }, { 13, 3 } };
        assert(slots.size() == expected.size());
        for (size_t i = 0; i < slots.size(); ++i)
            assert(slots[i].frame_count == expected[i].first && slots[i].address == expected[i].second);
        // Without a rollback the order is simply newest first.
        std::vector<Slot> plain;
        for (int i = 0; i < 32; ++i) plain.push_back({ 2247 + (i + 20) % 32, static_cast<uintptr_t>(i) });
        GameReader::order_ring(plain);
        assert(plain.size() == 32);
        for (int i = 0; i < 32; ++i) assert(plain[i].frame_count == 2278 - i);
    }
}

int main(int argc, char** argv) {
    print_events = argc > 1 && std::string(argv[1]) == "print";
    ring_order();

    // Contact on the first active frame: the documented reference values.
    scenario("jab blocked", [](Match& m) {
        m.act(0, Jab); m.connect(0, 10, JabBlock); m.run(60);
    }, { { "+1", true } });
    scenario("jab blocked from a guard state", [](Match& m) {
        auto block = JabBlock; block.block_lag = 1; block.length = 17;
        m.act(0, Jab); m.connect(0, 10, block); m.run(60);
    }, { { "+1", true } });
    scenario("jab hit", [](Match& m) {
        m.act(0, Jab); m.connect(0, 10, JabHit); m.run(60);
    }, { { "+8", true } });
    scenario("jab whiff", [](Match& m) {
        m.act(0, Jab); m.run(60);
    }, { { "-16", false } });

    // Every frame the contact is late gives the attacker one more frame.
    scenario("jab hit on the second active frame", [](Match& m) {
        m.act(0, Jab); m.connect(0, 11, JabHit); m.run(60);
    }, { { "+9", true } });
    scenario("jab hit on the third active frame", [](Match& m) {
        m.act(0, Jab); m.connect(0, 12, JabHit); m.run(60);
    }, { { "+10", true } });
    scenario("slow mid hit on the fifth active frame", [](Match& m) {
        m.act(0, Slow); m.connect(0, 19, SlowHit); m.run(80);
    }, { { "+4", true } });
    scenario("slow mid blocked on the second active frame", [](Match& m) {
        m.act(0, Slow); m.connect(0, 16, SlowBlock); m.run(80);
    }, { { "-7", true } });
    scenario("slow mid blocked on the last active frame", [](Match& m) {
        m.act(0, Slow); m.connect(0, 20, SlowBlock); m.run(80);
    }, { { "-3", true } });
    scenario("late hit while the defender attacks", [](Match& m) {
        m.act(1, Slow); m.run(3);
        auto counter = JabHit; counter.outcome = Outcome::COUNTER_HIT_STANDING;
        m.act(0, Jab); m.connect(0, 11, counter); m.run(60);
    }, { { "+9", true } });

    // A string: the second hit lands while the first reaction is still running.
    scenario("string, second hit on its first active frame", [](Match& m) {
        const Move second{ 1597, 10, 12, 30, High, 0 };
        m.act(0, Jab); m.connect(0, 10, JabHit); m.run(12);
        m.act(0, second); m.connect(0, 10, JabHit); m.run(60);
    }, { { "+8", true }, { "+5", true } });
    scenario("string, second hit on its second active frame", [](Match& m) {
        const Move second{ 1597, 10, 12, 30, High, 0 };
        m.act(0, Jab); m.connect(0, 10, JabHit); m.run(12);
        m.act(0, second); m.connect(0, 11, JabHit); m.run(60);
    }, { { "+8", true }, { "+6", true } });

    // Air hits have no frame advantage; their text stays hidden.
    scenario("launcher and juggle hits", [](Match& m) {
        const Move launcher{ 1800, 15, 16, 40, Mid, 0 };
        const Reaction launch{ 400, 70, Outcome::JUGGLE, 14, 0, 13 };
        const Reaction screw{ 410, 80, Outcome::SCREW, 14, 0, 9 };
        m.act(0, launcher); m.connect(0, 15, launch); m.run(45);
        m.act(0, Jab); m.connect(0, 10, screw); m.run(30);
        m.act(0, Jab); m.connect(0, 11, launch); m.run(60);
    }, { { "JGL", true }, { "JGL", true }, { "JGL", true } });

    // Jin f+4~f from the address checks: 25 frames of block stun against a
    // stance entry that becomes actionable on its frame 26. The game publishes
    // no advantage of its own while the stance can still be cancelled, and
    // publishes that frame a little into the stance; the reader has it from
    // the first one, so the label is right as soon as it appears.
    for (int publication : { 2, 6 }) {
        scenario("stance entry", [=](Match& m) {
            const Move kick{ 1891, 16, 17, 49, Mid, 0 };
            const Move stance{ 1897, 0, 0, 55, 0, 55, 26, publication };
            const Reaction block{ 340, 25, Outcome::BLOCKED_STANDING, 3, 11 };
            m.act(0, kick); m.connect(0, 16, block); m.run(16);
            m.act(0, stance); m.run(90);
            m.act(0, kick); m.connect(0, 16, block); m.run(16);
            m.act(0, stance); m.run(90);
        }, { { "-1", true }, { "-1", true } }, true);
        // Without the moveset walk (an INI that lacks its pointers) the label
        // waits for the game's publication, or is measured again when it comes.
        scenario("stance entry, publication only", [=](Match& m) {
            const Move kick{ 1891, 16, 17, 49, Mid, 0 };
            const Move stance{ 1897, 0, 0, 55, 0, 55, 26, publication, false };
            const Reaction block{ 340, 25, Outcome::BLOCKED_STANDING, 3, 11 };
            m.act(0, kick); m.connect(0, 16, block); m.run(16);
            m.act(0, stance); m.run(90);
            m.act(0, kick); m.connect(0, 16, block); m.run(16);
            m.act(0, stance); m.run(90);
        }, { { "-1", true }, { "-1", true } });
    }

    // Throws lock both fighters without a hit outcome.
    scenario("throw whiff", [](Match& m) {
        const Move grab{ 2102, 12, 14, 40, Throw, 0 };
        m.run(37); m.act(0, grab); m.run(80);
    }, { { "-27", false } });
    scenario("throw connects on its first active frame", [](Match& m) {
        const Move grab{ 2102, 12, 14, 40, Throw, 0 };
        const Reaction thrown{ 2103, 43, Outcome::NONE, 3, 0, 35, 0, true };
        m.act(0, grab); m.connect(0, 12, thrown); m.run(80);
    }, { { "+3", false } });
    scenario("throw connects on its second active frame", [](Match& m) {
        const Move grab{ 2102, 12, 14, 40, Throw, 0 };
        const Reaction thrown{ 2103, 43, Outcome::NONE, 3, 0, 35, 0, true };
        m.act(0, grab); m.connect(0, 13, thrown); m.run(80);
    }, { { "+3", false } });
    scenario("throw connects on its third active frame", [](Match& m) {
        const Move grab{ 2102, 12, 14, 40, Throw, 0 };
        const Reaction thrown{ 2103, 43, Outcome::NONE, 3, 0, 35, 0, true };
        m.act(0, grab); m.connect(0, 14, thrown); m.run(80);
    }, { { "+3", false } });

    // Rollback: the remote player was predicted to keep standing still and
    // turned out to be holding back.
    rollback("predicted hit, corrected to a block",
        [](Match& m) { m.act(0, Jab); m.connect(0, 10, JabHit); m.run(60); },
        [](Match& m) { m.act(0, Jab); m.connect(0, 10, JabBlock); m.run(60); },
        13, { { "+1", true } }, 1);
    rollback("predicted block, corrected to a hit",
        [](Match& m) { m.act(0, Jab); m.connect(0, 10, JabBlock); m.run(60); },
        [](Match& m) { m.act(0, Jab); m.connect(0, 10, JabHit); m.run(60); },
        13, { { "+8", true } }, 1);
    rollback("predicted whiff, corrected to a hit",
        [](Match& m) { m.act(0, Jab); m.run(60); },
        [](Match& m) { m.act(0, Jab); m.connect(0, 10, JabHit); m.run(60); },
        13, { { "+8", true } }, 2);
    rollback("predicted attack that never happened",
        [](Match& m) { m.run(4); m.act(1, Jab); m.run(60); },
        [](Match& m) { m.run(64); },
        17, {}, 1);
    rollback("correction of frames that changed nothing",
        [](Match& m) { m.act(0, Jab); m.connect(0, 10, JabHit); m.run(60); },
        [](Match& m) { m.act(0, Jab); m.connect(0, 10, JabHit); m.run(60); },
        13, { { "+8", true } }, 1);
    // The remote attack started three frames earlier than the prediction showed.
    rollback("attack that started earlier than predicted",
        [](Match& m) { m.run(3); m.act(1, Jab); m.connect(1, 10, JabHit); m.run(60); },
        [](Match& m) { m.act(1, Jab); m.connect(1, 10, JabHit); m.run(63); },
        5, { { "+8", true } }, 1);

    if (!print_events) std::cout << "Contact timing checks passed\n";
    return 0;
}
