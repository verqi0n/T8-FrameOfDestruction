#pragma once
#include <vector>
#include <map>
#include <string>
#include <memory>
#include <cstdint>
#include <stdexcept>
#include <algorithm>
#include <Windows.h>
#include <iostream>
#include "MoveInfoEnums.h"
#include "ConfigParser.h"
#include "SpatialPosition.h"
#include "ThrowMetadata.h"
#include "ActionFrame.h"

#undef max
#undef min

struct Entry {
    int char_id = 0;
    std::string char_name;
    bool is_player = false;
    std::string move_id;
    std::string fa;
    std::string hit_type;
    std::string complex_state;
    std::optional<WorldPoint> flying_origin;
    bool contact = false;
};

class PlayerSnapshot {
public:
    int move_id;
    MoveInfoEnums::SimpleMoveStates simple_state;
    MoveInfoEnums::AttackType attack_type;
    int startup;
    MoveInfoEnums::ComplexMoveStates complex_state;
    int damage_taken;
    int move_timer;
    int raw_move_timer;
    int recovery;
    int actionable_frame;
    // What the game is about to publish in actionable_frame, worked out from
    // the move's own data; 0 when there is nothing to expect.
    int expected_action_frame = 0;
    int published_frame_advantage;
    int frames_til_next_move;
    MoveInfoEnums::CharacterCodes char_id;
    MoveInfoEnums::ThrowTechs throw_tech;
    MoveInfoEnums::InputDirectionCodes input_direction;
    MoveInfoEnums::InputAttackCodes input_button;
    MoveInfoEnums::StunStates stun_state;
    MoveInfoEnums::HitOutcome hit_outcome;
    std::optional<WorldPoint> contact_position;
    std::optional<WorldPoint> attack_hitbox_position;
    bool throw_fields_valid = false;
    bool ground_buffer_valid = false;
    int ground_buffer = 0;
    uint32_t raw_throw_tag = 0;
    uint32_t raw_throw_input = 0;
    bool throw_accepted = false;
    bool throw_counter = false;
    float throw_animation = 0;
    std::vector<ThrowBreakRule> throw_rules;

    PlayerSnapshot(const std::map<std::string, int>& player_data_dict) {
        // Names the field that is missing, which std::map::at does not.
        const auto field = [&](const char* name) {
            const auto entry = player_data_dict.find(name);
            if (entry == player_data_dict.end())
                throw std::out_of_range(std::string("player data has no \"") + name +
                    "\" field; check [PlayerDataAddress] in memory_address.ini");
            return entry->second;
        };
        move_id = field("move_id");
        simple_state = static_cast<MoveInfoEnums::SimpleMoveStates>(field("simple_move_state"));
        attack_type = static_cast<MoveInfoEnums::AttackType>(field("attack_type"));
        startup = field("attack_startup");
        complex_state = static_cast<MoveInfoEnums::ComplexMoveStates>(field("complex_move_state"));
        damage_taken = field("damage_taken");
        raw_move_timer = field("move_timer");
        move_timer = (startup == 0) ? 0 : raw_move_timer;
        recovery = field("recovery");
        auto action = player_data_dict.find("actionable_frame");
        actionable_frame = action == player_data_dict.end() ? -1 : action->second;
        auto expected = player_data_dict.find("expected_action_frame");
        if (expected != player_data_dict.end()) expected_action_frame = expected->second;
        auto advantage = player_data_dict.find("published_frame_advantage");
        published_frame_advantage = advantage == player_data_dict.end() ? 0 : advantage->second;
        // for block/hit reactions startup is 0 but the raw timer still counts
        // the frames already spent in the reaction
        frames_til_next_move = recovery - raw_move_timer;
        char_id = static_cast<MoveInfoEnums::CharacterCodes>(field("char_id"));
        throw_tech = static_cast<MoveInfoEnums::ThrowTechs>(
            static_cast<uint32_t>(field("throw_tech")));
        // Match Python's safeEnum: unrelated/unknown field values are NONE,
        // not a throw break. Otherwise Heat captures can enter get_throw_break.
        switch (throw_tech) {
        case MoveInfoEnums::ThrowTechs::TE1:
        case MoveInfoEnums::ThrowTechs::TE2:
        case MoveInfoEnums::ThrowTechs::TE1_2:
        case MoveInfoEnums::ThrowTechs::BROKEN_ThrowTechs:
            break;
        default:
            throw_tech = MoveInfoEnums::ThrowTechs::NONE;
        }
        input_direction = static_cast<MoveInfoEnums::InputDirectionCodes>(field("input_direction"));
        input_button = static_cast<MoveInfoEnums::InputAttackCodes>(
            field("input_attack") % static_cast<int>(MoveInfoEnums::InputAttackCodes::xRAGE));
        stun_state = static_cast<MoveInfoEnums::StunStates>(field("stun_type"));
        hit_outcome = static_cast<MoveInfoEnums::HitOutcome>(field("hit_outcome"));
    }
};

class GameSnapshot {
public:
    std::shared_ptr<PlayerSnapshot> p1;
    std::shared_ptr<PlayerSnapshot> p2;
    int frame_count;
    bool facing_bool;
    std::optional<CameraSnapshot> camera;

    GameSnapshot(std::shared_ptr<PlayerSnapshot> p1,
        std::shared_ptr<PlayerSnapshot> p2,
        int frame_count,
        bool facing_bool)
        : p1(p1), p2(p2), frame_count(frame_count), facing_bool(facing_bool) {
    }
};
