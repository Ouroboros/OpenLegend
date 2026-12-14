#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "openlegend/battle/battle_data.hpp"
#include "openlegend/battle/battle_pathing.hpp"
#include "openlegend/battle/battle_renderer.hpp"
#include "openlegend/battle/battle_session.hpp"
#include "openlegend/battle/battle_setup.hpp"
#include "openlegend/diagnostics/log.hpp"
#include "openlegend/model/runtime_snapshot.hpp"
#include "openlegend/model/experience.hpp"
#include "openlegend/render/legacy_font_renderer.hpp"
#include "openlegend/resource/binary_file.hpp"
#include "test_support.hpp"

namespace {

namespace item_word = openlegend::model::item_word;
namespace magic_word = openlegend::model::magic_word;
namespace role_word = openlegend::model::role_word;

std::uint64_t fnv1a_bytes(const std::span<const std::uint8_t> bytes) {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const auto byte : bytes) {
        hash ^= byte;
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

void check_item_effect_number(
    const openlegend::resource::DataRoot& data_root,
    const openlegend::render::IndexedFramebuffer& actual,
    const int value_x,
    const int value_y,
    const std::u8string_view number,
    const bool negative,
    const bool compare_background = true) {
    const auto ascii = data_root.read("FONT3.E16");
    const auto big5 = data_root.read("FONT3.C16");
    OL_CHECK(ascii);
    OL_CHECK(big5);
    openlegend::render::Big5GlyphCache glyph_cache{big5.bytes};
    openlegend::render::IndexedFramebuffer expected;
    expected.clear(compare_background ? actual.row(value_y)[value_x - 114] : 0);
    namespace colors = openlegend::render::legacy_color::text;
    OL_CHECK(openlegend::render::draw_text_utf8(
        expected, value_x - 32, value_y, negative ? u8"減少" : u8"提升",
        ascii.bytes, glyph_cache, negative ? colors::negative_value : colors::notice));
    OL_CHECK(openlegend::render::draw_text_utf8(
        expected, value_x, value_y, number, ascii.bytes, glyph_cache, colors::notice));
    std::size_t mismatches = 0;
    for (int pixel_y = value_y; pixel_y < value_y + 16; ++pixel_y) {
        for (int pixel_x = value_x - 32;
             pixel_x < value_x + 8 * static_cast<int>(number.size()) + 1; ++pixel_x) {
            const auto expected_pixel = expected.row(pixel_y)[pixel_x];
            if (compare_background || expected_pixel != 0) {
                mismatches += actual.row(pixel_y)[pixel_x] != expected_pixel ? 1U : 0U;
            }
        }
    }
    if (mismatches != 0) {
        std::cerr << "item number x=" << value_x << " y=" << value_y
                  << " negative=" << negative << " mismatches=" << mismatches << '\n';
    }
    OL_CHECK(mismatches == 0);
}

std::uint64_t fnv1a_words(const std::span<const std::int16_t> words) {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const auto word : words) {
        const auto raw = static_cast<std::uint16_t>(word);
        hash ^= static_cast<std::uint8_t>(raw);
        hash *= 0x100000001b3ULL;
        hash ^= static_cast<std::uint8_t>(raw >> 8U);
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

std::vector<openlegend::battle::BattleAudioCommand> immediate_magic_audio_commands(
    const std::int16_t attack_sample,
    const std::int16_t effect_sample) {
    using namespace openlegend::battle;
    return {
        {BattleAudioBank::attack, attack_sample, BattleAudioAction::load},
        {BattleAudioBank::effect, effect_sample, BattleAudioAction::load},
        {BattleAudioBank::attack, attack_sample, BattleAudioAction::start_loaded},
        {BattleAudioBank::effect, effect_sample, BattleAudioAction::start_loaded},
    };
}

std::vector<openlegend::battle::BattleAudioCommand> immediate_effect_audio_commands(
    const std::int16_t effect_sample) {
    using namespace openlegend::battle;
    return {
        {BattleAudioBank::effect, effect_sample, BattleAudioAction::load},
        {BattleAudioBank::effect, effect_sample, BattleAudioAction::start_loaded},
    };
}

void move_player_action_cursor(
    openlegend::battle::BattleSession& session,
    const openlegend::battle::BattlePlayerAction target_action) {
    using namespace openlegend::battle;
    const auto target_index = static_cast<std::size_t>(target_action);
    const auto& menu = session.player_action_menu();
    OL_CHECK(target_index < menu.available.size() && menu.available[target_index] == 1);
    if (target_index >= menu.available.size() || menu.available[target_index] != 1) {
        return;
    }
    const auto target_ordinal = static_cast<std::size_t>(std::count(
        menu.available.begin(),
        menu.available.begin() + static_cast<std::ptrdiff_t>(target_index),
        std::int16_t{1}));
    const auto current_action = [&session]() {
        std::size_t ordinal = 0U;
        for (std::size_t action = 0U; action < session.player_action_menu().available.size(); ++action) {
            if (session.player_action_menu().available[action] != 1) {
                continue;
            }
            if (ordinal == session.player_action_menu().cursor) {
                return action;
            }
            ++ordinal;
        }
        return std::size_t{0U};
    };
    const auto target_row = target_index / kBattleActionMenuColumns;
    const auto target_col = target_index % kBattleActionMenuColumns;
    for (int step = 0; step < 16 && session.player_action_menu().cursor != target_ordinal; ++step) {
        const auto cur = current_action();
        const auto cur_row = cur / kBattleActionMenuColumns;
        const auto cur_col = cur % kBattleActionMenuColumns;
        const bool same_col_in_target_row =
            target_row * kBattleActionMenuColumns + cur_col < menu.available.size() &&
            menu.available[target_row * kBattleActionMenuColumns + cur_col] == 1;
        const std::uint8_t primary_key =
            (cur_row == target_row || (!same_col_in_target_row && cur_col != target_col))
                ? 0x9CU : 0x98U;
        if (session.handle_key(primary_key) == BattleSessionInputResult::ignored) {
            static_cast<void>(session.handle_key(primary_key == 0x9CU ? 0x98U : 0x9CU));
        }
    }
    OL_CHECK(session.player_action_menu().cursor == target_ordinal);
}

std::vector<openlegend::battle::BattleAudioCommand> throwing_prelude_audio_commands(
    const std::int16_t effect_sample) {
    using namespace openlegend::battle;
    return {
        {BattleAudioBank::attack, 13, BattleAudioAction::load},
        {BattleAudioBank::effect, effect_sample, BattleAudioAction::load},
        {BattleAudioBank::attack, 13, BattleAudioAction::start_loaded},
    };
}

void check_damage_present_state(
    const openlegend::battle::BattleSession& session,
    const std::size_t frame,
    const std::int16_t damage_kind,
    const bool suppress_flash) {
    const auto& state = session.render_state();
    OL_CHECK(state.damage_kind == damage_kind);
    OL_CHECK(state.damage_text_offset == static_cast<std::int16_t>(frame));
    OL_CHECK(state.highlight_enabled == (!suppress_flash && frame < 4U));
    OL_CHECK(state.highlight_mode == (damage_kind == 2 ? 2 : 1));
}

void check_damage_wait_state(
    const openlegend::battle::BattleSession& session,
    const std::size_t frame,
    const std::int16_t damage_kind,
    const bool suppress_flash) {
    const auto& state = session.render_state();
    OL_CHECK(state.damage_kind == damage_kind);
    OL_CHECK(state.damage_text_offset == static_cast<std::int16_t>(frame + 1U));
    OL_CHECK(state.highlight_enabled == (!suppress_flash && frame < 4U));
    OL_CHECK(state.highlight_mode == (damage_kind == 2 ? 2 : 1));
}

void check_damage_complete_state(const openlegend::battle::BattleSession& session) {
    const auto& state = session.render_state();
    OL_CHECK(state.damage_kind == 0);
    OL_CHECK(state.damage_text_offset == 10);
    OL_CHECK(!state.highlight_enabled);
}

std::uint64_t fnv1a_render_plan(const openlegend::battle::BattleRenderPlan& plan) {
    std::vector<std::int16_t> words;
    words.reserve(plan.commands.size() * 9U);
    for (const auto& command : plan.commands) {
        OL_CHECK(command.value >= std::numeric_limits<std::int16_t>::min());
        OL_CHECK(command.value <= std::numeric_limits<std::int16_t>::max());
        words.insert(
            words.end(),
            {
                static_cast<std::int16_t>(command.kind),
                command.map_x,
                command.map_y,
                static_cast<std::int16_t>(command.screen_x),
                static_cast<std::int16_t>(command.screen_y),
                static_cast<std::int16_t>(command.sprite_id),
                command.overlay_variant,
                command.style,
                static_cast<std::int16_t>(command.value),
            });
    }
    return fnv1a_words(words);
}

void finish_player_menu_redraw(openlegend::battle::BattleSession& session) {
    using openlegend::battle::BattleSessionPhase;
    if (session.phase() != BattleSessionPhase::player_action_initial_present &&
        session.phase() != BattleSessionPhase::player_action_return_present) {
        return;
    }
    openlegend::render::IndexedFramebuffer frame;
    OL_CHECK(session.render(frame));
    session.finish_presented_tick();
    if (session.phase() == BattleSessionPhase::player_action) {
        OL_CHECK(session.needs_immediate_frame(0U));
        OL_CHECK(session.render(frame));
        session.finish_presented_tick();
        OL_CHECK(!session.needs_immediate_frame(0U));
    }
}

void finish_cursor_presentations(openlegend::battle::BattleSession& session) {
    OL_CHECK(session.cursor_presentations_before_input() <= 2U);
    openlegend::render::IndexedFramebuffer frame;
    while (session.cursor_presentations_before_input() > 0U) {
        const auto previous = session.cursor_presentations_before_input();
        OL_CHECK(session.render(frame));
        session.finish_presented_tick();
        OL_CHECK(session.cursor_presentations_before_input() + 1U == previous);
    }
}

void finish_player_item_presentation(openlegend::battle::BattleSession& session) {
    OL_CHECK(session.player_item_presentations_before_input() <= 1U);
    openlegend::render::IndexedFramebuffer frame;
    while (session.player_item_presentations_before_input() > 0U) {
        const auto previous = session.player_item_presentations_before_input();
        OL_CHECK(session.render(frame));
        session.finish_presented_tick();
        OL_CHECK(session.player_item_presentations_before_input() + 1U == previous);
    }
}

void finish_player_item_context_presentation(
    openlegend::battle::BattleSession& session) {
    OL_CHECK(
        session.phase() ==
        openlegend::battle::BattleSessionPhase::player_item_context_present);
    openlegend::render::IndexedFramebuffer frame;
    OL_CHECK(session.render(frame));
    session.finish_presented_tick();
}

void run_real_asset_fixtures(const openlegend::resource::DataRoot& data_root) {
    struct Fixture {
        std::int16_t battle_id;
        std::int16_t battlefield_id;
        std::int16_t music_id;
        std::uint64_t definition_hash;
        std::uint64_t battlefield_hash;
    };
    constexpr std::array fixtures{
        Fixture{0, 0, 5, 0xca8bf0ffb5fb1174ULL, 0x004d07e3421dbf99ULL},
        Fixture{4, 2, 7, 0x703a3afde8945d4dULL, 0xae3409d798fd5167ULL},
        Fixture{93, 24, 7, 0x04873ba87ef6e4bdULL, 0xbe54d444b579fde5ULL},
        Fixture{139, 21, 7, 0x33392999c31679ceULL, 0x5b6319016ff6273fULL},
    };

    for (const auto& fixture : fixtures) {
        openlegend::battle::BattleData data{data_root, fixture.battle_id};
        OL_CHECK(data.valid());
        OL_CHECK(data.battle_id() == fixture.battle_id);
        OL_CHECK(data.battlefield_id() == fixture.battlefield_id);
        OL_CHECK(data.music_id() == fixture.music_id);
        OL_CHECK(fnv1a_words(data.definition()) == fixture.definition_hash);
        OL_CHECK(fnv1a_words(data.battlefield()) == fixture.battlefield_hash);
        OL_CHECK(std::ranges::all_of(data.occupancy(), [](const std::int16_t value) {
            return value == -1;
        }));
    }
}

void run_pathing_tests(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    struct Fixture {
        std::int16_t battle_id;
        BattlePathCoord source;
        BattlePathCoord target;
        BattlePathCoord occupied;
        BattlePathCoord first_step;
        std::int16_t target_distance;
        std::uint64_t movement_hash;
        std::uint64_t source_occupied_hash;
        std::uint64_t occupied_hash;
        std::uint64_t targeting_hash;
        std::size_t targeting_reachable_cells;
        std::uint64_t marked_hash;
    };
    constexpr std::array fixtures{
        Fixture{
            0,
            {32, 20},
            {21, 23},
            {33, 20},
            {31, 20},
            14,
            0x773478cb5fde310dULL,
            0x773478cb5fde310dULL,
            0x8b3c54e9cbef5effULL,
            0x773478cb5fde310dULL,
            457U,
            0x3555eec69bfdbfc0ULL,
        },
        Fixture{
            93,
            {34, 29},
            {12, 29},
            {35, 29},
            {33, 29},
            22,
            0xc4e9944b25f2c2bbULL,
            0xc4e9944b25f2c2bbULL,
            0x407e0a6bb5fd7397ULL,
            0xc4e9944b25f2c2bbULL,
            822U,
            0x6760d37356a2b33aULL,
        },
    };

    for (const auto& fixture : fixtures) {
        BattleData data{data_root, fixture.battle_id};
        OL_CHECK(data.valid());
        std::ranges::fill(data.occupancy(), static_cast<std::int16_t>(-1));
        BattlePathing pathing{data};

        pathing.build(fixture.source, BattlePathMode::movement);
        OL_CHECK(fnv1a_words(pathing.values()) == fixture.movement_hash);

        const auto source_index = static_cast<std::size_t>(fixture.source.y) * 64U +
            static_cast<std::size_t>(fixture.source.x);
        data.occupancy()[source_index] = 7;
        pathing.build(fixture.source, BattlePathMode::movement);
        OL_CHECK(fnv1a_words(pathing.values()) == fixture.source_occupied_hash);
        OL_CHECK(pathing.value(fixture.source) == 0);
        data.occupancy()[source_index] = -1;

        const auto occupied_index = static_cast<std::size_t>(fixture.occupied.y) * 64U +
            static_cast<std::size_t>(fixture.occupied.x);
        constexpr std::array blocking_occupancy_values{
            std::numeric_limits<std::int16_t>::min(),
            static_cast<std::int16_t>(-2),
            static_cast<std::int16_t>(0),
            std::numeric_limits<std::int16_t>::max(),
        };
        for (const auto occupancy_value : blocking_occupancy_values) {
            data.occupancy()[occupied_index] = occupancy_value;
            pathing.build(fixture.source, BattlePathMode::movement);
            OL_CHECK(fnv1a_words(pathing.values()) == fixture.occupied_hash);
            OL_CHECK(pathing.value(fixture.occupied) == kBattlePathBlocked);
        }
        data.occupancy()[occupied_index] = -1;
        pathing.build(fixture.source, BattlePathMode::movement);
        OL_CHECK(fnv1a_words(pathing.values()) == fixture.movement_hash);
        OL_CHECK(pathing.value(fixture.occupied) == 1);

        data.occupancy()[occupied_index] = std::numeric_limits<std::int16_t>::min();
        pathing.build(fixture.source, BattlePathMode::targeting);
        OL_CHECK(fnv1a_words(pathing.values()) == fixture.targeting_hash);
        OL_CHECK(static_cast<std::size_t>(std::ranges::count_if(
            pathing.values(), [](const std::int16_t value) {
                return value >= 0 && value < 128;
            })) == fixture.targeting_reachable_cells);
        OL_CHECK(pathing.value(fixture.occupied) == 1);
        OL_CHECK(pathing.value(fixture.target) == fixture.target_distance);
        constexpr std::array layer_directions{
            BattlePathCoord{0, -1},
            BattlePathCoord{1, 0},
            BattlePathCoord{-1, 0},
            BattlePathCoord{0, 1},
        };
        for (const auto direction : layer_directions) {
            OL_CHECK(pathing.value(BattlePathCoord{
                static_cast<std::int16_t>(fixture.source.x + direction.x),
                static_cast<std::int16_t>(fixture.source.y + direction.y),
            }) == 1);
            OL_CHECK(pathing.value(BattlePathCoord{
                static_cast<std::int16_t>(fixture.source.x + direction.x * 2),
                static_cast<std::int16_t>(fixture.source.y + direction.y * 2),
            }) == 2);
        }
        OL_CHECK(pathing.mark_shortest_path(fixture.source, fixture.target));
        OL_CHECK(fnv1a_words(pathing.values()) == fixture.marked_hash);
        OL_CHECK(pathing.next_marked_step(fixture.source) == fixture.first_step);
        pathing.consume(fixture.source);
        OL_CHECK(pathing.value(fixture.source) == kBattlePathConsumed);
    }

    struct BlockedSourceFixture {
        std::int16_t battle_id;
        BattlePathCoord source;
        std::uint64_t targeting_hash;
    };
    constexpr std::array blocked_source_fixtures{
        BlockedSourceFixture{0, {19, 11}, 0x27f67ce66dece4d6ULL},
        BlockedSourceFixture{93, {2, 0}, 0x804d8a6ca5fb4034ULL},
    };
    for (const auto& fixture : blocked_source_fixtures) {
        BattleData data{data_root, fixture.battle_id};
        OL_CHECK(data.valid());
        const auto source_index = static_cast<std::size_t>(fixture.source.y) * 64U +
            static_cast<std::size_t>(fixture.source.x);
        OL_CHECK(data.battlefield()[kBattleOccupancyCells + source_index] != 0);
        BattlePathing pathing{data};
        pathing.build(fixture.source, BattlePathMode::targeting);
        OL_CHECK(pathing.value(fixture.source) == 0);
        OL_CHECK(fnv1a_words(pathing.values()) == fixture.targeting_hash);
    }

    BattleData x64_alias_data{data_root, 0};
    OL_CHECK(x64_alias_data.valid());
    BattlePathing x64_alias_pathing{x64_alias_data};
    x64_alias_pathing.build(BattlePathCoord{64, 0}, BattlePathMode::targeting);
    OL_CHECK(x64_alias_pathing.value(BattlePathCoord{64, 0}) == 0);
    OL_CHECK(x64_alias_pathing.value(BattlePathCoord{0, 1}) == 0);
    OL_CHECK(fnv1a_words(x64_alias_pathing.values()) == 0x7e0528a84512f654ULL);

    BattleData ground_only_data{data_root, 89};
    OL_CHECK(ground_only_data.valid());
    OL_CHECK(ground_only_data.battlefield_id() == 13);
    constexpr BattlePathCoord ground_only_source{25, 18};
    constexpr BattlePathCoord ground_only_coordinate{26, 18};
    constexpr auto ground_only_index = 18U * 64U + 26U;
    OL_CHECK(ground_only_data.battlefield()[ground_only_index] == 0x0166);
    OL_CHECK(
        ground_only_data.battlefield()[kBattleOccupancyCells + ground_only_index] == 0);
    BattlePathing ground_only_pathing{ground_only_data};
    ground_only_pathing.build(ground_only_source, BattlePathMode::movement);
    OL_CHECK(ground_only_pathing.value(ground_only_coordinate) == kBattlePathBlocked);
    OL_CHECK(fnv1a_words(ground_only_pathing.values()) == 0x49229d1428a78825ULL);
    ground_only_pathing.build(ground_only_source, BattlePathMode::targeting);
    OL_CHECK(ground_only_pathing.value(ground_only_coordinate) == 1);
    OL_CHECK(fnv1a_words(ground_only_pathing.values()) == 0xd5b471aa864a88caULL);
}

void initialize_ranger(
    openlegend::model::RuntimeRangerState& ranger,
    const std::array<std::int16_t, openlegend::model::kTeamMemberCount>& party) {
    for (std::size_t role = 0U; role < ranger.roles.size(); ++role) {
        ranger.roles[role] = openlegend::model::decode_legacy_role(openlegend::model::RoleRecord{}).value();
        ranger.roles[role].set_word(
            openlegend::model::role_word::head_id,
            static_cast<std::int16_t>(role % 17U));
        for (std::size_t equipment = 0U;
             equipment < openlegend::model::role_word::equipment_count;
             ++equipment) {
            ranger.roles[role].set_word(
                openlegend::model::role_word::equipment_begin + equipment, -1);
        }
    }
    for (std::size_t index = 0U; index < party.size(); ++index) {
        ranger.header.set_team_member(index, openlegend::model::CharacterId{party[index]});
    }
}

openlegend::model::RuntimeRangerState make_ranger(
    const std::array<std::int16_t, openlegend::model::kTeamMemberCount>& party) {
    openlegend::model::RuntimeRangerState ranger;
    initialize_ranger(ranger, party);
    return ranger;
}

void finish_battle_entry_fade(openlegend::battle::BattleSession& session) {
    using namespace openlegend::battle;
    OL_CHECK(session.phase() == BattleSessionPhase::initial_fade_to_black);
    OL_CHECK(session.finish_initial_fade_to_black());
    OL_CHECK(session.phase() == BattleSessionPhase::initial_present);
}

void run_movement_step_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    ranger.roles[0U].set_word(openlegend::model::role_word::speed, 50);
    ranger.roles[0U].set_word(openlegend::model::role_word::physical_power, 1);
    BattleData data{data_root, 0};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.apply(PartySelectionAction::previous) == PartySelectionResult::changed);
    OL_CHECK(setup.apply(PartySelectionAction::activate) == PartySelectionResult::complete);

    auto& actor = setup.combatants()[0U].words;
    actor[combatant_word::initial_mode] = 3;
    actor[combatant_word::sprite] = 5112;
    setup.combatants()[0U].round_value = 5;
    BattlePathing pathing{data};
    const BattlePathCoord source{32, 20};
    const BattlePathCoord target{21, 23};
    pathing.build(source, BattlePathMode::targeting);
    OL_CHECK(pathing.mark_shortest_path(source, target));

    OL_CHECK((setup.move_one_marked_step(pathing, 0U) == BattlePathCoord{31, 20}));
    OL_CHECK(pathing.value(source) == kBattlePathConsumed);
    OL_CHECK(data.occupancy()[20U * 64U + 32U] == -1);
    OL_CHECK(data.occupancy()[20U * 64U + 31U] == 0);
    OL_CHECK(actor[combatant_word::x] == 31);
    OL_CHECK(actor[combatant_word::y] == 20);
    OL_CHECK(actor[combatant_word::initial_mode] == 2);
    OL_CHECK(actor[combatant_word::sprite] == 5110);
    OL_CHECK(setup.combatants()[0U].round_value == 4);
    OL_CHECK(ranger.roles[0U].word(openlegend::model::role_word::physical_power) == 0);
    OL_CHECK(setup.movement_should_stop(
        0U, BattlePathCoord{31, 20}, 1U, BattleMovementStopRule::destination, 0));
    OL_CHECK(!setup.movement_should_stop(
        0U, target, 1U, BattleMovementStopRule::destination, 0));
    OL_CHECK(setup.movement_should_stop(
        0U, target, 1U, BattleMovementStopRule::in_range, 13));
    OL_CHECK(!setup.movement_should_stop(
        0U, target, 1U, BattleMovementStopRule::aligned_in_range, 13));

    OL_CHECK((setup.move_one_marked_step(pathing, 0U) == BattlePathCoord{30, 20}));
    OL_CHECK(pathing.value(BattlePathCoord{31, 20}) == kBattlePathConsumed);
    OL_CHECK(data.occupancy()[20U * 64U + 31U] == -1);
    OL_CHECK(data.occupancy()[20U * 64U + 30U] == 0);
    OL_CHECK(setup.combatants()[0U].round_value == 3);
    OL_CHECK(ranger.roles[0U].word(openlegend::model::role_word::physical_power) == 0);
    setup.combatants()[0U].round_value = 0;
    OL_CHECK(setup.movement_should_stop(
        0U, target, 1U, BattleMovementStopRule::aligned_in_range, 0));
}

void run_attack_profile_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    auto& role = ranger.roles[1U];
    role.set_word(openlegend::model::role_word::magic_id_begin + 2U, 5);
    role.set_word(openlegend::model::role_word::magic_level_begin + 2U, 299);
    role.set_word(openlegend::model::role_word::attack_twice, 1);
    role.set_word(openlegend::model::role_word::mp, 3);
    role.set_word(openlegend::model::role_word::physical_power, 2);
    auto& magic = ranger.magics[5U];
    magic.set_word(openlegend::model::magic_word::select_distance_begin + 2U, 7);
    magic.set_word(openlegend::model::magic_word::attack_distance_begin + 2U, 3);
    magic.set_word(openlegend::model::magic_word::attack_area_type, 2);
    magic.set_word(openlegend::model::magic_word::hurt_type, 1);
    magic.set_word(openlegend::model::magic_word::need_mp, 4);

    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    OL_CHECK(setup.learned_magic_count(0U) == 1U);
    openlegend::random::LegacyRandom random{1U};
    OL_CHECK(setup.automatic_magic_slot(0U, random) == 0);
    OL_CHECK(random.state() == 1U);
    const auto legacy_single = setup.attack_profile(0U, 0);
    OL_CHECK(legacy_single.has_value());
    OL_CHECK(legacy_single->magic_id == 0);

    const auto profile = setup.attack_profile(0U, 2);
    OL_CHECK(profile.has_value());
    OL_CHECK(profile->magic_id == 5);
    OL_CHECK(profile->level_index == 2);
    OL_CHECK(profile->select_distance == 7);
    OL_CHECK(profile->attack_distance == 3);
    OL_CHECK(profile->area_type == 2);
    OL_CHECK(profile->hurt_type == 1);
    OL_CHECK(profile->attack_count == 2);
    OL_CHECK(profile->need_mp == 4);

    role.set_word(openlegend::model::role_word::magic_level_begin + 2U, -1);
    OL_CHECK(!setup.attack_profile(0U, 2).has_value());
    role.set_word(openlegend::model::role_word::magic_level_begin + 2U, 299);

    OL_CHECK(setup.commit_attack_iteration(0U, 2, random));
    OL_CHECK(random.state() == 1'103'527'590U);
    OL_CHECK(role.word(openlegend::model::role_word::magic_level_begin + 2U) == 300);
    OL_CHECK(role.word(openlegend::model::role_word::mp) == 3);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);
    OL_CHECK(setup.combatants()[0U].reward_experience == 2);
    OL_CHECK(setup.commit_attack_mp_cost(0U, 2, 3));
    OL_CHECK(role.word(openlegend::model::role_word::mp) == 0);

    role.set_word(openlegend::model::role_word::magic_level_begin + 2U, 999);
    role.set_word(openlegend::model::role_word::mp, 10);
    OL_CHECK(setup.commit_attack_iteration(0U, 2, random));
    OL_CHECK(role.word(openlegend::model::role_word::magic_level_begin + 2U) == 1000);
    OL_CHECK(role.word(openlegend::model::role_word::mp) == 10);
    OL_CHECK(setup.commit_attack_mp_cost(0U, 2, 2));
    OL_CHECK(role.word(openlegend::model::role_word::mp) == 6);
    OL_CHECK(setup.combatants()[0U].reward_experience == 4);
    OL_CHECK(setup.finish_attack(0U));
    OL_CHECK(role.word(openlegend::model::role_word::physical_power) == 0);

    role.set_word(openlegend::model::role_word::magic_id_begin, 6);
    role.set_word(openlegend::model::role_word::magic_id_begin + 4U, 7);
    ranger.magics[6U].set_word(openlegend::model::magic_word::need_mp, 6);
    ranger.magics[7U].set_word(openlegend::model::magic_word::need_mp, 7);
    auto selection = setup.begin_magic_selection(0U);
    OL_CHECK(selection.has_value());
    OL_CHECK(selection->learned_count == 3);
    OL_CHECK(selection->available_count == 2);
    OL_CHECK(selection->available_slots[0U] == 0);
    OL_CHECK(selection->available_slots[1U] == 2);
    OL_CHECK(selection->available_slots[2U] == -1);
    std::vector<std::int16_t> selection_words(
        selection->available_slots.begin(), selection->available_slots.end());
    selection_words.insert(
        selection_words.end(),
        {selection->learned_count, selection->available_count, selection->cursor});
    OL_CHECK(fnv1a_words(selection_words) == 0xc254d2cd83d7da76ULL);
    OL_CHECK(BattleSetup::apply_magic_selection(
                 *selection, BattleMagicSelectionAction::next) ==
             BattleMagicSelectionResult::changed);
    OL_CHECK(selection->cursor == 1);
    OL_CHECK(BattleSetup::apply_magic_selection(
                 *selection, BattleMagicSelectionAction::next) ==
             BattleMagicSelectionResult::changed);
    OL_CHECK(selection->cursor == 0);
    OL_CHECK(BattleSetup::apply_magic_selection(
                 *selection, BattleMagicSelectionAction::previous) ==
             BattleMagicSelectionResult::changed);
    OL_CHECK(selection->cursor == 1);
    OL_CHECK(BattleSetup::apply_magic_selection(
                 *selection, BattleMagicSelectionAction::activate) ==
             BattleMagicSelectionResult::selected);
    OL_CHECK(selection->selected_slot == 2);
    OL_CHECK(BattleSetup::apply_magic_selection(
                 *selection, BattleMagicSelectionAction::next) ==
             BattleMagicSelectionResult::invalid);

    auto cancelled = setup.begin_magic_selection(0U);
    OL_CHECK(cancelled.has_value());
    OL_CHECK(BattleSetup::apply_magic_selection(
                 *cancelled, BattleMagicSelectionAction::cancel) ==
             BattleMagicSelectionResult::cancelled);
    OL_CHECK(cancelled->cancelled);

    role.mp = 20'000'000'000;
    role.maximum_mp = role.mp;
    std::int64_t retained_scale = 5'000'000'001;
    BattleSetup wide_cost_setup{data, ranger, &retained_scale};
    OL_CHECK(wide_cost_setup.last_hp_cost_scale() == retained_scale);
    OL_CHECK(wide_cost_setup.commit_attack_mp_cost(0U, 2, retained_scale));
    OL_CHECK(role.mp == 10'000'000'000);
    OL_CHECK(wide_cost_setup.commit_attack_mp_cost(0U, 2, 0));
    OL_CHECK(role.mp == 10'000'000'000);
    const auto before_overflow = role;
    OL_CHECK(!wide_cost_setup.commit_attack_mp_cost(
        0U, 2, std::numeric_limits<std::int64_t>::max()));
    OL_CHECK(role == before_overflow);
    OL_CHECK(retained_scale == 5'000'000'001);

    for (const std::int64_t playthrough : {1, 2, 999}) {
        openlegend::model::NewGamePlusConfiguration configuration;
        configuration.enabled = true;
        for (const std::int16_t empty_id : std::array<std::int16_t, 2>{0, -1}) {
            for (const std::size_t learned_slot : {2U, 9U}) {
                auto sparse_ranger = make_ranger({0, 2, 3, -1, -1, -1});
                auto& sparse_role = sparse_ranger.roles[1U];
                sparse_role.magic_ids.fill(openlegend::model::MagicId{empty_id});
                sparse_role.magic_levels.fill(0);
                sparse_role.magic_ids[learned_slot] = openlegend::model::MagicId{5};
                sparse_role.magic_levels[learned_slot] = 299;
                BattleData sparse_data{data_root, 4};
                BattleSetup sparse_setup{
                    sparse_data, sparse_ranger, nullptr, configuration, playthrough};
                OL_CHECK(sparse_setup.valid());
                OL_CHECK(sparse_setup.learned_magic_count(0U) == 1U);
                const auto before = sparse_role;
                openlegend::random::LegacyRandom selection_random{1U};
                OL_CHECK(sparse_setup.automatic_magic_slot(0U, selection_random) ==
                         static_cast<std::int16_t>(learned_slot));
                OL_CHECK(selection_random.state() == 1U);
                openlegend::random::LegacyRandom planning_random{1U};
                const auto plan = sparse_setup.begin_ai_attack_plan(0U, planning_random);
                OL_CHECK(plan.has_value());
                if (plan) {
                    OL_CHECK(plan->magic_slot == static_cast<std::int16_t>(learned_slot));
                    OL_CHECK(plan->magic_id == 5);
                }
                OL_CHECK(sparse_role == before);
            }

            auto sparse_ranger = make_ranger({0, 2, 3, -1, -1, -1});
            auto& sparse_role = sparse_ranger.roles[1U];
            sparse_role.magic_ids.fill(openlegend::model::MagicId{empty_id});
            sparse_role.magic_levels.fill(0);
            sparse_role.magic_ids[2U] = openlegend::model::MagicId{5};
            sparse_role.magic_ids[9U] = openlegend::model::MagicId{6};
            BattleData sparse_data{data_root, 4};
            BattleSetup sparse_setup{
                sparse_data, sparse_ranger, nullptr, configuration, playthrough};
            OL_CHECK(sparse_setup.valid());
            const auto before = sparse_role;
            std::array<bool, 2> seen{};
            for (std::uint32_t seed = 1U; seed <= 8U; ++seed) {
                openlegend::random::LegacyRandom expected_random{seed};
                const auto rank = static_cast<std::size_t>(expected_random.bounded(2));
                seen[rank] = true;
                openlegend::random::LegacyRandom actual_random{seed};
                OL_CHECK(sparse_setup.automatic_magic_slot(0U, actual_random) ==
                         (rank == 0U ? 2 : 9));
                OL_CHECK(actual_random.state() == expected_random.state());
                OL_CHECK(sparse_role == before);
            }
            OL_CHECK(seen[0U] && seen[1U]);
        }
    }
}

void run_attack_animation_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    auto& actor = ranger.roles[1U];
    actor.set_word(openlegend::model::role_word::head_id, 9);
    actor.set_word(openlegend::model::role_word::magic_id_begin + 2U, 5);
    actor.set_word(openlegend::model::role_word::magic_level_begin + 2U, 200);
    actor.set_word(openlegend::model::role_word::frame_begin, 2);
    actor.set_word(openlegend::model::role_word::frame_begin + 1U, 3);
    actor.set_word(openlegend::model::role_word::frame_begin + 2U, 4);
    actor.set_word(openlegend::model::role_word::frame_begin + 5U + 2U, 3);
    actor.set_word(openlegend::model::role_word::frame_begin + 10U + 2U, 5);
    auto& magic = ranger.magics[5U];
    magic.set_word(openlegend::model::magic_word::sound_id, 7);
    magic.set_word(openlegend::model::magic_word::magic_type, 2);
    magic.set_word(openlegend::model::magic_word::effect_id, 2);

    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    setup.combatants()[0U].words[combatant_word::initial_mode] = 1;
    setup.combatants()[0U].words[combatant_word::sprite] = 5110;
    const auto plan = setup.magic_animation_plan(0U, 2, 100);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->fight_head_id == 9);
    OL_CHECK(plan->magic_sample_id == 7);
    OL_CHECK(plan->effect_sample_id == 2);
    OL_CHECK(plan->clear_effect_after_frames);
    OL_CHECK(plan->frames.size() == 19U);
    OL_CHECK(plan->frames[0U].actor_sprite == 248);
    OL_CHECK(plan->frames[0U].effect_frame == 46);
    OL_CHECK(plan->frames[0U].actor_sprite_updated);
    OL_CHECK(!plan->frames[0U].effect_visible);
    OL_CHECK(plan->frames[2U].actor_sprite == 252);
    OL_CHECK(plan->frames[2U].effect_frame == 48);
    OL_CHECK(plan->frames[2U].dispatch_effect_sample);
    OL_CHECK(plan->frames[4U].actor_sprite == 254);
    OL_CHECK(!plan->frames[4U].actor_sprite_updated);
    OL_CHECK(plan->frames[4U].dispatch_magic_sample);
    OL_CHECK(plan->frames.back().effect_frame == 80);
    OL_CHECK(std::ranges::count_if(plan->frames, [](const auto& frame) {
                 return frame.actor_sprite_updated;
             }) == 4);
    OL_CHECK(std::ranges::count_if(plan->frames, [](const auto& frame) {
                 return frame.effect_visible;
             }) == 17);
    OL_CHECK(std::ranges::count_if(plan->frames, [](const auto& frame) {
                 return frame.dispatch_magic_sample;
             }) == 1);
    OL_CHECK(std::ranges::count_if(plan->frames, [](const auto& frame) {
                 return frame.dispatch_effect_sample;
             }) == 1);
    std::vector<std::int16_t> magic_words;
    for (const auto& frame : plan->frames) {
        magic_words.insert(
            magic_words.end(),
            {frame.actor_sprite,
             frame.effect_frame,
             frame.wait_ticks,
             static_cast<std::int16_t>(frame.actor_sprite_updated),
             static_cast<std::int16_t>(frame.effect_visible),
             static_cast<std::int16_t>(frame.dispatch_magic_sample),
             static_cast<std::int16_t>(frame.dispatch_effect_sample)});
    }
    OL_CHECK(fnv1a_words(magic_words) == 0x5aaffbb1d5697a73ULL);

    const auto effect = BattleSetup::effect_animation_plan(2);
    OL_CHECK(effect.has_value());
    OL_CHECK(effect->magic_sample_id == 13);
    OL_CHECK(effect->effect_sample_id == 2);
    OL_CHECK(effect->prelude_wait_ticks == 100);
    OL_CHECK(effect->dispatch_magic_before_prelude);
    OL_CHECK(effect->dispatch_effect_after_prelude);
    OL_CHECK(effect->clear_effect_after_frames);
    OL_CHECK(effect->frames.size() == 17U);
    OL_CHECK(effect->frames.front().effect_frame == 48);
    OL_CHECK(effect->frames.back().effect_frame == 80);
    std::vector<std::int16_t> effect_words;
    for (const auto& frame : effect->frames) {
        effect_words.insert(
            effect_words.end(),
            {frame.effect_frame,
             frame.wait_ticks,
             static_cast<std::int16_t>(frame.effect_visible)});
    }
    OL_CHECK(fnv1a_words(effect_words) == 0x2b5c87d8e0c754d5ULL);
    const auto effect_zero = BattleSetup::effect_animation_plan(0);
    OL_CHECK(effect_zero.has_value());
    OL_CHECK(effect_zero->frames.size() == 10U);
    OL_CHECK(effect_zero->frames.front().effect_frame == 0);
    OL_CHECK(effect_zero->frames.back().effect_frame == 18);
    const auto effect_thirty = BattleSetup::effect_animation_plan(30);
    OL_CHECK(effect_thirty.has_value());
    OL_CHECK(effect_thirty->frames.size() == 11U);
    OL_CHECK(effect_thirty->frames.front().effect_frame == 772);
    OL_CHECK(effect_thirty->frames.back().effect_frame == 792);
    OL_CHECK(!BattleSetup::effect_animation_plan(-1).has_value());
    OL_CHECK(!BattleSetup::effect_animation_plan(53).has_value());

    const auto damage = BattleSetup::damage_animation_frames(false);
    std::vector<std::int16_t> damage_words;
    for (const auto& frame : damage) {
        damage_words.insert(
            damage_words.end(),
            {frame.phase, frame.wait_ticks, static_cast<std::int16_t>(frame.flash)});
    }
    OL_CHECK(fnv1a_words(damage_words) == 0x364953a2c8f42144ULL);
    OL_CHECK(damage[3U].flash);
    OL_CHECK(!damage[4U].flash);
    const auto suppressed = BattleSetup::damage_animation_frames(true);
    damage_words.clear();
    for (const auto& frame : suppressed) {
        damage_words.insert(
            damage_words.end(),
            {frame.phase, frame.wait_ticks, static_cast<std::int16_t>(frame.flash)});
    }
    OL_CHECK(fnv1a_words(damage_words) == 0xec7a73890ce825c4ULL);
    OL_CHECK(std::ranges::none_of(suppressed, [](const auto& frame) { return frame.flash; }));

    const auto fixed = setup.magic_animation_plan(
        0U, 2, 0, 30, kBattleFightPointerBase);
    OL_CHECK(fixed.has_value());
    OL_CHECK(fixed->fight_head_id == 9);
    OL_CHECK(fixed->magic_sample_id == 7);
    OL_CHECK(fixed->effect_sample_id == 30);
    OL_CHECK(!fixed->frames.empty());
    OL_CHECK(fixed->frames.front().actor_sprite >= 2 * kBattleFightPointerBase);
    OL_CHECK(fixed->frames.front().dispatch_magic_sample);
    OL_CHECK(fixed->frames.front().dispatch_effect_sample);
}

void run_poison_action_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    auto& actor = ranger.roles[1U];
    auto& target = ranger.roles[3U];
    actor.set_word(openlegend::model::role_word::use_poison, 80);
    actor.set_word(openlegend::model::role_word::physical_power, 1);
    target.set_word(openlegend::model::role_word::anti_poison, 20);
    target.set_word(openlegend::model::role_word::poison, 90);

    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    const std::array<std::pair<std::int64_t, std::int16_t>, 14> range_vectors{{
        {-32768, -2183},
        {-15, 0},
        {-14, 1},
        {-1, 1},
        {0, 1},
        {14, 1},
        {15, 2},
        {89, 6},
        {90, 7},
        {32767, 7},
        {100, 7},
        {101, 7},
        {5'000'000'000'000, 7},
        {std::numeric_limits<std::int64_t>::max(), 7},
    }};
    for (const auto [skill, expected] : range_vectors) {
        actor.set_word(openlegend::model::role_word::use_poison, skill);
        OL_CHECK(setup.poison_targeting_range(0U) == expected);
    }
    actor.set_word(openlegend::model::role_word::use_poison, 80);
    OL_CHECK(setup.poison_targeting_range(0U) == 6);
    OL_CHECK(!setup.poison_targeting_range(26U).has_value());
    const auto actor_role_id = setup.combatants()[0U].words[combatant_word::role_id];
    setup.combatants()[0U].words[combatant_word::role_id] = -1;
    OL_CHECK(!setup.poison_targeting_range(0U).has_value());
    setup.combatants()[0U].words[combatant_word::role_id] = actor_role_id;
    const auto result = setup.apply_poison_target(0U, BattlePathCoord{26, 26});
    OL_CHECK(result.has_value());
    OL_CHECK(result->hit_count == 1);
    OL_CHECK(result->effect_kind == 2);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 3);
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0xab559939923b4f74ULL);
    OL_CHECK(setup.combatants()[1U].damage_value == 0);
    OL_CHECK(setup.combatants()[1U].poison_overflow_damage == 1);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 90);
    OL_CHECK(setup.finish_poison_action(0U));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);
    OL_CHECK(setup.combatants()[0U].reward_experience == 1);
    OL_CHECK(actor.word(openlegend::model::role_word::physical_power) == 0);

    actor.set_word(openlegend::model::role_word::use_poison, 10);
    target.set_word(openlegend::model::role_word::anti_poison, 20);
    target.set_word(openlegend::model::role_word::poison, 0);
    OL_CHECK(setup.apply_poison_value(0U, 1U) == 0);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 0);
    actor.set_word(openlegend::model::role_word::use_poison, 500);
    target.set_word(openlegend::model::role_word::anti_poison, 0);
    OL_CHECK(setup.apply_poison_value(0U, 1U) == 99);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 99);

    const auto check_poison_value = [&](const std::int16_t use_poison,
                                        const std::int16_t anti_poison,
                                        const std::int16_t initial_poison,
                                        const std::int16_t expected_amount,
                                        const std::int16_t expected_poison) {
        actor.set_word(openlegend::model::role_word::use_poison, use_poison);
        target.set_word(openlegend::model::role_word::anti_poison, anti_poison);
        target.set_word(openlegend::model::role_word::poison, initial_poison);
        OL_CHECK(setup.apply_poison_value(0U, 1U) == expected_amount);
        OL_CHECK(target.word(openlegend::model::role_word::poison) == expected_poison);
    };
    check_poison_value(80, 20, 90, 0, 90);
    check_poison_value(0, 20, 10, 0, 10);
    check_poison_value(0, 3, 0, 0, 0);
    check_poison_value(396, 0, 0, 99, 99);
    check_poison_value(500, 0, 0, 99, 99);
    check_poison_value(36, 0, 90, 9, 99);
    check_poison_value(36, 0, 91, 8, 99);
    check_poison_value(40, 0, 99, 0, 99);
    check_poison_value(0, 0, 99, 0, 99);
    check_poison_value(-32768, 32767, 10, 0, 10);

    const auto target_role_id = setup.combatants()[1U].words[combatant_word::role_id];
    setup.combatants()[1U].words[combatant_word::role_id] = actor_role_id;
    actor.set_word(openlegend::model::role_word::use_poison, 100);
    actor.set_word(openlegend::model::role_word::anti_poison, 20);
    actor.set_word(openlegend::model::role_word::poison, 10);
    OL_CHECK(setup.apply_poison_value(0U, 1U) == 20);
    OL_CHECK(actor.word(openlegend::model::role_word::poison) == 30);
    setup.combatants()[1U].words[combatant_word::role_id] = target_role_id;

    data.occupancy()[26U * 64U + 26U] = -1;
    const auto empty = setup.apply_poison_target(0U, BattlePathCoord{25, 24});
    OL_CHECK(empty.has_value());
    OL_CHECK(empty->hit_count == 0);
    OL_CHECK(!empty->effect_kind.has_value());
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 2);
    OL_CHECK(std::ranges::count(setup.attack_effects(), 1) == 1);

    const auto friendly = setup.apply_poison_target(0U, BattlePathCoord{26, 24});
    OL_CHECK(friendly.has_value());
    OL_CHECK(friendly->hit_count == 0);
    OL_CHECK(!friendly->effect_kind.has_value());
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 2);
    OL_CHECK(std::ranges::none_of(setup.attack_effects(), [](const std::int16_t value) {
        return value != 0;
    }));

    const auto check_enemy_direction = [&](const BattlePathCoord coordinate,
                                           const std::int16_t expected) {
        std::ranges::fill(data.occupancy(), static_cast<std::int16_t>(-1));
        data.occupancy()[static_cast<std::size_t>(coordinate.y) * 64U +
                         static_cast<std::size_t>(coordinate.x)] = 1;
        setup.combatants()[0U].words[combatant_word::initial_mode] = 7;
        actor.set_word(openlegend::model::role_word::use_poison, 80);
        target.set_word(openlegend::model::role_word::anti_poison, 20);
        target.set_word(openlegend::model::role_word::poison, 0);
        const auto directed = setup.apply_poison_target(0U, coordinate);
        OL_CHECK(directed.has_value());
        OL_CHECK(directed->hit_count == 1);
        OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == expected);
    };
    check_enemy_direction(BattlePathCoord{27, 25}, 1);
    check_enemy_direction(BattlePathCoord{25, 23}, 2);
    check_enemy_direction(BattlePathCoord{26, 23}, 0);

    std::ranges::fill(data.occupancy(), static_cast<std::int16_t>(-1));
    data.occupancy()[24U * 64U + 26U] = 0;
    setup.combatants()[0U].words[combatant_word::initial_mode] = 7;
    const auto same_coordinate = setup.apply_poison_target(0U, BattlePathCoord{26, 24});
    OL_CHECK(same_coordinate.has_value());
    OL_CHECK(same_coordinate->hit_count == 0);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 7);
    OL_CHECK(std::ranges::none_of(setup.attack_effects(), [](const std::int16_t value) {
        return value != 0;
    }));

    for (const auto coordinate : std::array{
             BattlePathCoord{-1, 24},
             BattlePathCoord{64, 24},
             BattlePathCoord{26, -1},
             BattlePathCoord{26, 64},
         }) {
        const auto outside = setup.apply_poison_target(0U, coordinate);
        OL_CHECK(outside.has_value());
        OL_CHECK(outside->hit_count == 0);
        OL_CHECK(std::ranges::none_of(setup.attack_effects(), [](const std::int16_t value) {
            return value != 0;
        }));
    }

    std::ranges::fill(data.occupancy(), static_cast<std::int16_t>(-1));
    data.occupancy()[26U * 64U + 26U] = 1;
    actor.set_word(openlegend::model::role_word::use_poison, 0);
    target.set_word(openlegend::model::role_word::anti_poison, 0);
    target.set_word(openlegend::model::role_word::poison, 99);
    const auto zero_amount = setup.apply_poison_target(0U, BattlePathCoord{26, 26});
    OL_CHECK(zero_amount.has_value());
    OL_CHECK(zero_amount->hit_count == 1);
    OL_CHECK(setup.combatants()[1U].damage_value == 0);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 99);

    setup.combatants()[0U].words[combatant_word::initial_mode] = 3;
    setup.combatants()[1U].words[combatant_word::initial_mode] = 2;
    setup.combatants()[0U].words[combatant_word::sprite] = -1;
    setup.combatants()[1U].words[combatant_word::sprite] = -1;
    setup.combatants()[0U].words[combatant_word::action_done] = 0;
    setup.combatants()[0U].reward_experience = 32767;
    actor.set_word(openlegend::model::role_word::physical_power, -32768);
    OL_CHECK(setup.finish_poison_action(0U));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);
    OL_CHECK(setup.combatants()[0U].reward_experience == 32768);
    OL_CHECK(actor.word(openlegend::model::role_word::physical_power) == 0);
    for (std::size_t slot = 0U; slot < 2U; ++slot) {
        const auto role_id = setup.combatants()[slot].words[combatant_word::role_id];
        const auto head_id = ranger.roles[static_cast<std::size_t>(role_id)].word(
            openlegend::model::role_word::head_id);
        const auto expected_sprite = static_cast<std::int16_t>(
            8 * static_cast<std::int32_t>(head_id) + 5106 +
            2 * static_cast<std::int32_t>(
                setup.combatants()[slot].words[combatant_word::initial_mode]));
        OL_CHECK(setup.combatants()[slot].words[combatant_word::sprite] == expected_sprite);
    }
    OL_CHECK(!setup.apply_poison_target(26U, BattlePathCoord{26, 26}).has_value());

    {
        auto invalid_ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData invalid_data{data_root, 4};
        BattleSetup invalid_setup{invalid_data, invalid_ranger};
        OL_CHECK(invalid_setup.valid());
        OL_CHECK(!invalid_setup.apply_poison_value(0U, 26U).has_value());
    }
    {
        auto invalid_ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData invalid_data{data_root, 4};
        BattleSetup invalid_setup{invalid_data, invalid_ranger};
        OL_CHECK(invalid_setup.valid());
        invalid_setup.combatants()[1U].words[combatant_word::role_id] = -1;
        OL_CHECK(!invalid_setup.apply_poison_value(0U, 1U).has_value());
    }

    {
        auto wide_ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData wide_data{data_root, 4};
        BattleSetup wide_setup{wide_data, wide_ranger};
        auto& source = wide_ranger.roles[1U];
        auto& poisoned = wide_ranger.roles[3U];
        source.use_poison = 400;
        poisoned.anti_poison = 0;
        poisoned.poison = 99;
        poisoned.maximum_hp = 1000;
        poisoned.hp = 50;
        poisoned.hurt = 60;
        const auto applied = wide_setup.apply_poison_target(0U, BattlePathCoord{26, 26});
        OL_CHECK(applied.has_value());
        OL_CHECK(applied->hit_count == 1);
        OL_CHECK(wide_setup.combatants()[1U].damage_value == 0);
        OL_CHECK(wide_setup.combatants()[1U].poison_overflow_damage == 99);
        OL_CHECK(poisoned.hp == 0);
        OL_CHECK(poisoned.poison == 99);
        OL_CHECK(poisoned.hurt == 60);
        OL_CHECK(wide_setup.combatants()[0U].reward_experience == 0);
        source.use_poison = 80;
        poisoned.hp = 5'000'000'000'000;
        poisoned.maximum_hp = poisoned.hp;
        OL_CHECK(wide_setup.apply_poison_value(0U, 1U) == 0);
        OL_CHECK(poisoned.hp == 4'900'000'000'000);
        OL_CHECK(wide_setup.combatants()[1U].poison_overflow_damage == 100'000'000'000);
        source.use_poison = 5'000'000'000'000;
        poisoned.maximum_hp = 1000;
        poisoned.hp = 1000;
        poisoned.poison = 0;
        OL_CHECK(wide_setup.apply_poison_value(0U, 1U) == 99);
        OL_CHECK(poisoned.hp == 901);
        OL_CHECK(source.use_poison == 5'000'000'000'000);
        wide_setup.clear_attack_effects();
        OL_CHECK(wide_setup.combatants()[1U].poison_overflow_damage == 0);
    }
    for (const auto failure : {0, 1, 2, 3, 4}) {
        auto invalid_ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData invalid_data{data_root, 4};
        BattleSetup invalid_setup{invalid_data, invalid_ranger};
        auto& source = invalid_ranger.roles[1U];
        auto& poisoned = invalid_ranger.roles[3U];
        source.use_poison = 400;
        poisoned.maximum_hp = 1000;
        poisoned.hp = 1000;
        poisoned.poison = 99;
        poisoned.anti_poison = 0;
        if (failure == 0) source.use_poison = std::numeric_limits<std::int64_t>::max();
        if (failure == 1) poisoned.maximum_hp = std::numeric_limits<std::int64_t>::max();
        if (failure == 2) poisoned.poison = 100;
        if (failure == 3) poisoned.anti_poison = -1;
        if (failure == 4) poisoned.hp = std::numeric_limits<std::int64_t>::min();
        const auto before = invalid_ranger.roles;
        const std::vector<BattleCombatant> combatants_before{
            invalid_setup.combatants().begin(), invalid_setup.combatants().end()};
        OL_CHECK(!invalid_setup.apply_poison_value(0U, 1U).has_value());
        OL_CHECK(invalid_ranger.roles == before);
        OL_CHECK(std::ranges::equal(invalid_setup.combatants(), combatants_before));
    }
}

void run_detox_action_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    auto& actor = ranger.roles[1U];
    auto& target = ranger.roles[3U];
    actor.set_word(openlegend::model::role_word::detoxification, 80);
    actor.set_word(openlegend::model::role_word::physical_power, 1);
    target.set_word(openlegend::model::role_word::poison, 90);

    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    setup.combatants()[1U].words[combatant_word::side] =
        setup.combatants()[0U].words[combatant_word::side];
    constexpr std::array<std::pair<std::int64_t, std::int16_t>, 14>
        kDetoxTargetingRanges{{
            {-32768, -2183},
            {-15, 0},
            {-14, 1},
            {0, 1},
            {14, 1},
            {15, 2},
            {89, 6},
            {90, 7},
            {100, 7},
            {101, 7},
            {300, 7},
            {32767, 7},
            {5'000'000'000, 7},
            {std::numeric_limits<std::int64_t>::max(), 7},
        }};
    openlegend::model::NewGamePlusConfiguration configuration;
    configuration.enabled = true;
    for (const auto playthrough : {1, 2, 999}) {
        BattleSetup configured_setup{data, ranger, nullptr, configuration, playthrough};
        OL_CHECK(configured_setup.valid());
        for (const auto [detoxification, expected_range] : kDetoxTargetingRanges) {
            actor.detoxification = detoxification;
            OL_CHECK(configured_setup.detox_targeting_range(0U) == expected_range);
            OL_CHECK(actor.detoxification == detoxification);
        }
    }
    actor.detoxification = std::numeric_limits<std::int64_t>::min();
    OL_CHECK(!setup.detox_targeting_range(0U).has_value());
    actor.set_word(openlegend::model::role_word::detoxification, 80);
    OL_CHECK(setup.detox_targeting_range(0U) == 6);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::x] == 26);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::y] == 24);
    openlegend::random::LegacyRandom random{1U};
    const auto check_empty_direction =
        [&](const BattlePathCoord point,
            const std::int16_t direction_before,
            const std::int16_t direction_after) {
            data.occupancy()[static_cast<std::size_t>(point.y) * 64U +
                             static_cast<std::size_t>(point.x)] = -1;
            setup.combatants()[0U].words[combatant_word::initial_mode] = direction_before;
            random.seed(1U);
            const auto direction_result = setup.apply_detox_target(0U, point, random);
            OL_CHECK(direction_result.has_value());
            OL_CHECK(direction_result->hit_count == 0);
            OL_CHECK(!direction_result->effect_kind.has_value());
            OL_CHECK(random.state() == 1U);
            OL_CHECK(
                setup.combatants()[0U].words[combatant_word::initial_mode] ==
                direction_after);
            OL_CHECK(std::ranges::count(setup.attack_effects(), 1) == 1);
        };
    check_empty_direction(BattlePathCoord{26, 24}, 2, 2);
    check_empty_direction(BattlePathCoord{27, 25}, 0, 1);
    check_empty_direction(BattlePathCoord{25, 23}, 3, 2);
    check_empty_direction(BattlePathCoord{26, 21}, 3, 0);
    check_empty_direction(BattlePathCoord{26, 27}, 0, 3);
    data.occupancy()[24U * 64U + 26U] = 0;

    const auto result = setup.apply_detox_target(0U, BattlePathCoord{26, 26}, random);
    OL_CHECK(result.has_value());
    OL_CHECK(result->hit_count == 1);
    OL_CHECK(result->effect_kind == 3);
    OL_CHECK(random.state() == 2'524'885'223U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 3);
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0xab559939923b4f74ULL);
    OL_CHECK(setup.combatants()[1U].damage_value == 26);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 64);
    OL_CHECK(setup.finish_detox_action(0U));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);
    OL_CHECK(setup.combatants()[0U].reward_experience == 1);
    OL_CHECK(actor.word(openlegend::model::role_word::physical_power) == 0);

    for (std::size_t slot = 0U; slot < 2U; ++slot) {
        setup.combatants()[slot].words[combatant_word::sprite] = -1;
    }
    setup.combatants()[0U].words[combatant_word::action_done] = 0;
    setup.combatants()[0U].reward_experience = 32767;
    actor.set_word(openlegend::model::role_word::physical_power, -32768);
    OL_CHECK(setup.finish_detox_action(0U));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);
    OL_CHECK(setup.combatants()[0U].reward_experience == 32768);
    OL_CHECK(actor.word(openlegend::model::role_word::physical_power) == 0);
    for (std::size_t slot = 0U; slot < 2U; ++slot) {
        const auto role_id = setup.combatants()[slot].words[combatant_word::role_id];
        const auto head_id = ranger.roles[static_cast<std::size_t>(role_id)].word(
            openlegend::model::role_word::head_id);
        const auto expected_sprite = static_cast<std::int16_t>(
            8 * static_cast<std::int32_t>(head_id) + 5106 +
            2 * static_cast<std::int32_t>(
                setup.combatants()[slot].words[combatant_word::initial_mode]));
        OL_CHECK(setup.combatants()[slot].words[combatant_word::sprite] == expected_sprite);
    }

    const auto check_detox_value = [&](const std::int16_t detoxification,
                                        const std::int16_t initial_poison,
                                        const std::uint32_t seed,
                                        const std::int16_t expected_amount,
                                        const std::int16_t expected_poison,
                                        const std::uint32_t expected_state) {
        actor.set_word(openlegend::model::role_word::detoxification, detoxification);
        target.set_word(openlegend::model::role_word::poison, initial_poison);
        random.seed(seed);
        OL_CHECK(setup.apply_detox_value(0U, 1U, random) == expected_amount);
        OL_CHECK(target.word(openlegend::model::role_word::poison) == expected_poison);
        OL_CHECK(random.state() == expected_state);
    };
    check_detox_value(20, 40, 1U, 6, 34, 2'524'885'223U);
    check_detox_value(20, 41, 1U, 6, 35, 2'524'885'223U);
    check_detox_value(30, 2, 2U, 2, 0, 1'495'354'192U);
    check_detox_value(32767, 99, 1U, 98, 1, 2'524'885'223U);
    check_detox_value(-32768, 10, 1U, 0, 10, 2'524'885'223U);
    check_detox_value(0, 99, 1U, 0, 99, 2'524'885'223U);
    for (const auto ability : {300LL, 1000LL, 5'000'000'000'000LL}) {
        actor.detoxification = ability;
        target.poison = 99;
        random.seed(1U);
        const auto expected = ability == 300 ? 74 : ability == 1000 ? 90 : 98;
        OL_CHECK(apply_role_detox_value(ranger, 1, 3, random) == expected);
        OL_CHECK(target.poison == 99 - expected);
        OL_CHECK(actor.detoxification == ability);
        OL_CHECK(random.state() == 2'524'885'223U);
    }
    actor.detoxification = 22;
    actor.poison = 99;
    random.seed(1U);
    OL_CHECK(apply_role_detox_value(ranger, 1, 1, random) == 7);
    OL_CHECK(actor.poison == 92);
    actor.detoxification = std::numeric_limits<std::int64_t>::max();
    target.poison = 99;
    const auto before_overflow = ranger.roles;
    random.seed(1U);
    OL_CHECK(!apply_role_detox_value(ranger, 1, 3, random).has_value());
    OL_CHECK(ranger.roles == before_overflow);
    OL_CHECK(random.state() == 1U);
    for (const auto invalid_poison : {-32768, -1, 100, 101, 32767}) {
        target.poison = invalid_poison;
        const auto before = ranger.roles;
        random.seed(1U);
        OL_CHECK(!apply_role_detox_value(ranger, 1, 3, random).has_value());
        OL_CHECK(ranger.roles == before);
        OL_CHECK(random.state() == 1U);
    }

    const auto actor_role_id = setup.combatants()[0U].words[combatant_word::role_id];
    const auto target_role_id = setup.combatants()[1U].words[combatant_word::role_id];
    setup.combatants()[1U].words[combatant_word::role_id] = actor_role_id;
    actor.set_word(openlegend::model::role_word::detoxification, 80);
    actor.set_word(openlegend::model::role_word::poison, 90);
    random.seed(1U);
    OL_CHECK(setup.apply_detox_value(0U, 1U, random) == 26);
    OL_CHECK(actor.word(openlegend::model::role_word::poison) == 64);
    OL_CHECK(random.state() == 2'524'885'223U);
    setup.combatants()[1U].words[combatant_word::role_id] = target_role_id;

    data.occupancy()[26U * 64U + 26U] = -1;
    random.seed(1U);
    const auto empty = setup.apply_detox_target(0U, BattlePathCoord{25, 24}, random);
    OL_CHECK(empty.has_value());
    OL_CHECK(empty->hit_count == 0);
    OL_CHECK(!empty->effect_kind.has_value());
    OL_CHECK(random.state() == 1U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 2);
    OL_CHECK(std::ranges::count(setup.attack_effects(), 1) == 1);

    data.occupancy()[26U * 64U + 26U] = 1;
    setup.combatants()[1U].words[combatant_word::side] = 1;
    random.seed(1U);
    const auto enemy = setup.apply_detox_target(0U, BattlePathCoord{26, 26}, random);
    OL_CHECK(enemy.has_value());
    OL_CHECK(enemy->hit_count == 0);
    OL_CHECK(!enemy->effect_kind.has_value());
    OL_CHECK(random.state() == 1U);
    OL_CHECK(std::ranges::none_of(setup.attack_effects(), [](const std::int16_t value) {
        return value != 0;
    }));
    const auto check_out_of_bounds =
        [&](const BattlePathCoord point, const std::int16_t expected_direction) {
            random.seed(1U);
            const auto bounds = setup.apply_detox_target(0U, point, random);
            OL_CHECK(bounds.has_value());
            OL_CHECK(bounds->hit_count == 0);
            OL_CHECK(!bounds->effect_kind.has_value());
            OL_CHECK(random.state() == 1U);
            OL_CHECK(
                setup.combatants()[0U].words[combatant_word::initial_mode] ==
                expected_direction);
            OL_CHECK(std::ranges::none_of(
                setup.attack_effects(), [](const std::int16_t value) {
                    return value != 0;
                }));
        };
    check_out_of_bounds(BattlePathCoord{-1, 24}, 2);
    check_out_of_bounds(BattlePathCoord{64, 24}, 1);
    check_out_of_bounds(BattlePathCoord{26, -1}, 0);
    check_out_of_bounds(BattlePathCoord{26, 64}, 3);
    OL_CHECK(!setup.apply_detox_target(26U, BattlePathCoord{26, 26}, random).has_value());
    OL_CHECK(!setup.detox_targeting_range(26U).has_value());
    setup.combatants()[0U].words[combatant_word::role_id] = -1;
    OL_CHECK(!setup.detox_targeting_range(0U).has_value());
    random.seed(1U);
    OL_CHECK(!setup.apply_detox_value(0U, 1U, random).has_value());
    OL_CHECK(random.state() == 1U);
    random.seed(1U);
    OL_CHECK(!setup.apply_detox_value(26U, 1U, random).has_value());
    OL_CHECK(random.state() == 1U);

    {
        auto invalid_ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData invalid_data{data_root, 4};
        BattleSetup invalid_setup{invalid_data, invalid_ranger};
        OL_CHECK(invalid_setup.valid());
        invalid_data.occupancy()[26U * 64U + 26U] = 26;
        openlegend::random::LegacyRandom invalid_random{1U};
        OL_CHECK(!invalid_setup.apply_detox_target(
            0U, BattlePathCoord{26, 26}, invalid_random).has_value());
    }
}

void run_medicine_action_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    auto& actor = ranger.roles[1U];
    auto& target = ranger.roles[3U];
    actor.set_word(openlegend::model::role_word::medicine, 80);
    actor.set_word(openlegend::model::role_word::physical_power, 51);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::maximum_hp, 200);
    target.set_word(openlegend::model::role_word::hurt, 40);

    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    setup.combatants()[1U].words[combatant_word::side] =
        setup.combatants()[0U].words[combatant_word::side];
    const auto check_medicine_range = [&](const std::int16_t medicine,
                                           const std::int16_t expected) {
        actor.set_word(openlegend::model::role_word::medicine, medicine);
        OL_CHECK(setup.medicine_targeting_range(0U) == expected);
    };
    check_medicine_range(-32768, 1);
    check_medicine_range(-15, 1);
    check_medicine_range(-14, 1);
    check_medicine_range(0, 1);
    check_medicine_range(14, 1);
    check_medicine_range(15, 2);
    check_medicine_range(89, 6);
    check_medicine_range(90, 7);
    check_medicine_range(32767, 7);
    OL_CHECK(!setup.medicine_targeting_range(26U).has_value());
    const auto actor_role_id = setup.combatants()[0U].words[combatant_word::role_id];
    setup.combatants()[0U].words[combatant_word::role_id] = -1;
    OL_CHECK(!setup.medicine_targeting_range(0U).has_value());
    setup.combatants()[0U].words[combatant_word::role_id] = actor_role_id;
    check_medicine_range(80, 6);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::x] == 26);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::y] == 24);
    openlegend::random::LegacyRandom random{1U};
    const auto check_empty_direction =
        [&](const BattlePathCoord point,
            const std::int16_t direction_before,
            const std::int16_t direction_after) {
            data.occupancy()[static_cast<std::size_t>(point.y) * 64U +
                             static_cast<std::size_t>(point.x)] = -1;
            setup.combatants()[0U].words[combatant_word::initial_mode] = direction_before;
            random.seed(1U);
            const auto direction_result = setup.apply_medicine_target(0U, point, random);
            OL_CHECK(direction_result.has_value());
            OL_CHECK(direction_result->hit_count == 0);
            OL_CHECK(!direction_result->effect_kind.has_value());
            OL_CHECK(random.state() == 1U);
            OL_CHECK(
                setup.combatants()[0U].words[combatant_word::initial_mode] ==
                direction_after);
            OL_CHECK(std::ranges::count(setup.attack_effects(), 1) == 1);
        };
    check_empty_direction(BattlePathCoord{26, 24}, 2, 2);
    check_empty_direction(BattlePathCoord{27, 25}, 0, 1);
    check_empty_direction(BattlePathCoord{25, 23}, 3, 2);
    check_empty_direction(BattlePathCoord{26, 21}, 3, 0);
    check_empty_direction(BattlePathCoord{26, 27}, 0, 3);
    data.occupancy()[24U * 64U + 26U] = 0;

    const auto result = setup.apply_medicine_target(0U, BattlePathCoord{26, 26}, random);
    OL_CHECK(result.has_value());
    OL_CHECK(result->hit_count == 1);
    OL_CHECK(result->effect_kind == 4);
    OL_CHECK(random.state() == 1'103'527'590U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 3);
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0xab559939923b4f74ULL);
    OL_CHECK(setup.combatants()[1U].damage_value == 60);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 160);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 0);
    OL_CHECK(actor.word(openlegend::model::role_word::physical_power) == 49);
    OL_CHECK(setup.finish_medicine_action(0U));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);
    OL_CHECK(setup.combatants()[0U].reward_experience == 1);
    OL_CHECK(actor.word(openlegend::model::role_word::physical_power) == 47);

    for (std::size_t slot = 0U; slot < 2U; ++slot) {
        setup.combatants()[slot].words[combatant_word::sprite] = -1;
    }
    setup.combatants()[0U].words[combatant_word::action_done] = 0;
    setup.combatants()[0U].reward_experience = 32767;
    actor.set_word(openlegend::model::role_word::physical_power, -32768);
    OL_CHECK(setup.finish_medicine_action(0U));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);
    OL_CHECK(setup.combatants()[0U].reward_experience == 32768);
    OL_CHECK(actor.word(openlegend::model::role_word::physical_power) == 0);
    for (std::size_t slot = 0U; slot < 2U; ++slot) {
        const auto role_id = setup.combatants()[slot].words[combatant_word::role_id];
        const auto head_id = ranger.roles[static_cast<std::size_t>(role_id)].word(
            openlegend::model::role_word::head_id);
        const auto expected_sprite = static_cast<std::int16_t>(
            8 * static_cast<std::int32_t>(head_id) + 5106 +
            2 * static_cast<std::int32_t>(
                setup.combatants()[slot].words[combatant_word::initial_mode]));
        OL_CHECK(setup.combatants()[slot].words[combatant_word::sprite] == expected_sprite);
    }

    const auto check_medicine_value =
        [&](const std::int16_t medicine,
            const std::int16_t physical_power,
            const std::int16_t hp,
            const std::int16_t maximum_hp,
            const std::int16_t hurt,
            const std::int32_t expected_amount,
            const std::int16_t expected_hp,
            const std::int16_t expected_hurt,
            const std::int16_t expected_physical_power) {
            actor.set_word(openlegend::model::role_word::medicine, medicine);
            actor.set_word(openlegend::model::role_word::physical_power, physical_power);
            target.set_word(openlegend::model::role_word::hp, hp);
            target.set_word(openlegend::model::role_word::maximum_hp, maximum_hp);
            target.set_word(openlegend::model::role_word::hurt, hurt);
            random.seed(1U);
            const auto value = setup.apply_medicine_value(0U, 1U, random);
            OL_CHECK(value.has_value());
            OL_CHECK(*value == expected_amount);
            OL_CHECK(random.state() == 1'103'527'590U);
            OL_CHECK(target.word(openlegend::model::role_word::hp) == expected_hp);
            OL_CHECK(target.word(openlegend::model::role_word::hurt) == expected_hurt);
            OL_CHECK(
                actor.word(openlegend::model::role_word::physical_power) ==
                expected_physical_power);
        };

    check_medicine_value(80, 50, 100, 200, 40, 60, 160, 0, 48);
    constexpr std::array<std::array<std::int16_t, 3>, 6> kHurtBands{{
        {25, 64, 0},
        {26, 64, 0},
        {50, 56, 0},
        {51, 55, 0},
        {75, 38, 37},
        {76, 37, 39},
    }};
    for (const auto [hurt, expected, remaining_hurt] : kHurtBands) {
        check_medicine_value(
            80,
            60,
            0,
            1'000,
            hurt,
            expected,
            expected,
            remaining_hurt,
            58);
    }
    check_medicine_value(20, 60, 100, 200, 40, 17, 117, 23, 58);
    check_medicine_value(20, 60, 100, 200, 41, 0, 100, 41, 58);
    check_medicine_value(-1, 60, 100, 200, 19, 3, 103, 16, 58);
    check_medicine_value(-1, 60, 100, 200, 20, 3, 103, 17, 58);
    check_medicine_value(-32768, 60, 100, 200, 0, 3, 103, 0, 58);
    check_medicine_value(32767, 32767, 0, 32767, 99, 3279, 3279, 0, 32765);
    check_medicine_value(80, 60, 190, 200, 40, 10, 200, 0, 58);
    check_medicine_value(80, 60, 200, 100, 40, 0, 200, 0, 58);

    actor.set_word(openlegend::model::role_word::medicine, 80);
    actor.set_word(openlegend::model::role_word::physical_power, 49);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::maximum_hp, 200);
    target.set_word(openlegend::model::role_word::hurt, 40);
    random.seed(1U);
    OL_CHECK(setup.apply_medicine_value(0U, 1U, random) == 0);
    OL_CHECK(random.state() == 1U);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 100);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 40);
    OL_CHECK(actor.word(openlegend::model::role_word::physical_power) == 49);

    actor.set_word(openlegend::model::role_word::medicine, 80);
    actor.set_word(openlegend::model::role_word::physical_power, 51);
    actor.set_word(openlegend::model::role_word::hp, 100);
    actor.set_word(openlegend::model::role_word::maximum_hp, 200);
    actor.set_word(openlegend::model::role_word::hurt, 40);
    random.seed(1U);
    constexpr openlegend::model::PlaythroughLimits limits{99, 100, 100};
    OL_CHECK(apply_role_medicine_value(ranger, 1, 1, random, limits) == 60);
    OL_CHECK(random.state() == 1'103'527'590U);
    OL_CHECK(actor.word(openlegend::model::role_word::hp) == 160);
    OL_CHECK(actor.word(openlegend::model::role_word::hurt) == 0);
    OL_CHECK(actor.word(openlegend::model::role_word::physical_power) == 49);
    random.seed(1U);
    OL_CHECK(!apply_role_medicine_value(ranger, -1, 1, random, limits).has_value());
    OL_CHECK(random.state() == 1U);
    OL_CHECK(!apply_role_medicine_value(ranger, 1, 32767, random, limits).has_value());
    OL_CHECK(random.state() == 1U);

    data.occupancy()[26U * 64U + 26U] = -1;
    random.seed(1U);
    const auto empty = setup.apply_medicine_target(0U, BattlePathCoord{25, 24}, random);
    OL_CHECK(empty.has_value());
    OL_CHECK(empty->hit_count == 0);
    OL_CHECK(!empty->effect_kind.has_value());
    OL_CHECK(random.state() == 1U);
    OL_CHECK(std::ranges::count(setup.attack_effects(), 1) == 1);

    data.occupancy()[26U * 64U + 26U] = 1;
    setup.combatants()[1U].words[combatant_word::side] = 1;
    random.seed(1U);
    const auto enemy = setup.apply_medicine_target(0U, BattlePathCoord{26, 26}, random);
    OL_CHECK(enemy.has_value());
    OL_CHECK(enemy->hit_count == 0);
    OL_CHECK(!enemy->effect_kind.has_value());
    OL_CHECK(random.state() == 1U);
    OL_CHECK(std::ranges::none_of(setup.attack_effects(), [](const std::int16_t value) {
        return value != 0;
    }));
    const auto check_out_of_bounds =
        [&](const BattlePathCoord point, const std::int16_t expected_direction) {
            random.seed(1U);
            const auto bounds = setup.apply_medicine_target(0U, point, random);
            OL_CHECK(bounds.has_value());
            OL_CHECK(bounds->hit_count == 0);
            OL_CHECK(!bounds->effect_kind.has_value());
            OL_CHECK(random.state() == 1U);
            OL_CHECK(
                setup.combatants()[0U].words[combatant_word::initial_mode] ==
                expected_direction);
            OL_CHECK(std::ranges::none_of(
                setup.attack_effects(), [](const std::int16_t value) {
                    return value != 0;
                }));
        };
    check_out_of_bounds(BattlePathCoord{-1, 24}, 2);
    check_out_of_bounds(BattlePathCoord{64, 24}, 1);
    check_out_of_bounds(BattlePathCoord{26, -1}, 0);
    check_out_of_bounds(BattlePathCoord{26, 64}, 3);
    OL_CHECK(!setup.apply_medicine_target(26U, BattlePathCoord{26, 26}, random).has_value());
    setup.combatants()[0U].words[combatant_word::role_id] = -1;
    random.seed(1U);
    OL_CHECK(!setup.apply_medicine_value(0U, 1U, random).has_value());
    OL_CHECK(random.state() == 1U);
    random.seed(1U);
    OL_CHECK(!setup.apply_medicine_value(26U, 1U, random).has_value());
    OL_CHECK(random.state() == 1U);

    {
        auto invalid_ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData invalid_data{data_root, 4};
        BattleSetup invalid_setup{invalid_data, invalid_ranger};
        OL_CHECK(invalid_setup.valid());
        invalid_data.occupancy()[26U * 64U + 26U] = 26;
        openlegend::random::LegacyRandom invalid_random{1U};
        OL_CHECK(!invalid_setup.apply_medicine_target(
            0U, BattlePathCoord{26, 26}, invalid_random).has_value());
        OL_CHECK(invalid_random.state() == 1U);
    }
}

void run_throwing_weapon_action_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    for (std::size_t slot = 0U; slot < openlegend::model::kInventoryCount; ++slot) {
        ranger.header.set_inventory(slot, openlegend::model::ItemId{-1}, 0);
    }
    auto& actor = ranger.roles[1U];
    auto& target = ranger.roles[3U];
    actor.set_word(openlegend::model::role_word::hidden_weapon, 20);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::maximum_hp, 200);
    target.set_word(openlegend::model::role_word::hurt, 40);
    target.set_word(openlegend::model::role_word::poison, 10);
    target.set_word(openlegend::model::role_word::anti_poison, 5);

    auto& poisoned = ranger.items[102U];
    poisoned.set_word(openlegend::model::item_word::item_type, 4);
    poisoned.set_word(openlegend::model::item_word::hidden_weapon_effect_id, 30);
    poisoned.set_word(openlegend::model::item_word::add_hp, -40);
    poisoned.set_word(openlegend::model::item_word::add_poison, 40);
    ranger.items[97U].set_word(openlegend::model::item_word::item_type, 4);
    ranger.items[10U].set_word(openlegend::model::item_word::item_type, 3);
    ranger.items[11U].set_word(openlegend::model::item_word::item_type, 2);
    ranger.header.set_inventory(0U, openlegend::model::ItemId{102}, 1);
    ranger.header.set_inventory(1U, openlegend::model::ItemId{97}, 2);
    ranger.header.set_inventory(2U, openlegend::model::ItemId{10}, 0);
    ranger.header.set_inventory(3U, openlegend::model::ItemId{11}, 3);

    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    const auto selection = setup.begin_item_selection();
    OL_CHECK(selection.count == 3);
    OL_CHECK(selection.inventory_slots[0U] == 0);
    OL_CHECK(selection.inventory_slots[1U] == 1);
    OL_CHECK(selection.inventory_slots[2U] == 2);
    OL_CHECK(selection.inventory_slots[3U] == -1);

    ranger.header.set_inventory(1U, openlegend::model::ItemId{-1}, 0);
    ranger.header.set_inventory(2U, openlegend::model::ItemId{-1}, 0);
    ranger.header.set_inventory(5U, openlegend::model::ItemId{97}, 2);
    ranger.header.set_inventory(10U, openlegend::model::ItemId{10}, 0);
    ranger.header.set_inventory(199U, openlegend::model::ItemId{97}, -32768);
    const auto sparse_selection = setup.begin_item_selection();
    OL_CHECK(sparse_selection.count == 4);
    OL_CHECK(sparse_selection.inventory_slots[0U] == 0);
    OL_CHECK(sparse_selection.inventory_slots[1U] == 5);
    OL_CHECK(sparse_selection.inventory_slots[2U] == 10);
    OL_CHECK(sparse_selection.inventory_slots[3U] == 199);
    OL_CHECK(sparse_selection.inventory_slots[4U] == -1);
    ranger.header.set_inventory(1U, openlegend::model::ItemId{97}, 2);
    ranger.header.set_inventory(2U, openlegend::model::ItemId{10}, 0);
    ranger.header.set_inventory(5U, openlegend::model::ItemId{-1}, 0);
    ranger.header.set_inventory(10U, openlegend::model::ItemId{-1}, 0);
    ranger.header.set_inventory(199U, openlegend::model::ItemId{-1}, 0);

    OL_CHECK(setup.throwing_weapon_targeting_range(0U) == 2);

    openlegend::random::LegacyRandom random{1U};
    const auto result =
        setup.apply_throwing_weapon_target(0U, BattlePathCoord{26, 26}, 0U, random);
    OL_CHECK(result.has_value());
    OL_CHECK(result->hit_count == 1);
    OL_CHECK(result->effect_id == 30);
    OL_CHECK(result->damage == 100);
    OL_CHECK(!result->inventory_consumed);
    OL_CHECK(random.state() == 1U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 3);
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0xab559939923b4f74ULL);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 0);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 99);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 22);
    OL_CHECK(setup.combatants()[1U].damage_value == 100);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);
    OL_CHECK(setup.combatants()[0U].reward_experience == 0);
    OL_CHECK(ranger.header.inventory_item(0U).value == 102);
    OL_CHECK(ranger.header.inventory_count(0U) == 1);
    OL_CHECK(setup.finish_throwing_weapon_action(0U, 0U));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);
    OL_CHECK(ranger.header.inventory_item(0U).value == 97);
    OL_CHECK(ranger.header.inventory_count(0U) == 2);
    OL_CHECK(ranger.header.inventory_item(1U).value == 10);
    OL_CHECK(ranger.header.inventory_count(1U) == 0);

    auto& plain = ranger.items[96U];
    plain.set_word(openlegend::model::item_word::item_type, 4);
    plain.set_word(openlegend::model::item_word::hidden_weapon_effect_id, 23);
    plain.set_word(openlegend::model::item_word::add_hp, -30);
    plain.set_word(openlegend::model::item_word::add_poison, 0);
    ranger.header.set_inventory(0U, openlegend::model::ItemId{96}, 2);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::hurt, 0);
    target.set_word(openlegend::model::role_word::poison, 10);
    target.set_word(openlegend::model::role_word::anti_poison, 0);
    setup.combatants()[0U].words[combatant_word::action_done] = 0;
    random.seed(2U);
    const auto plain_result =
        setup.apply_throwing_weapon_target(0U, BattlePathCoord{26, 26}, 0U, random);
    OL_CHECK(plain_result.has_value());
    OL_CHECK(plain_result->damage == 42);
    OL_CHECK(random.state() == 1'495'354'192U);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 58);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 25);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 11);
    OL_CHECK(ranger.header.inventory_count(0U) == 2);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);
    OL_CHECK(setup.finish_throwing_weapon_action(0U, 0U));
    OL_CHECK(ranger.header.inventory_count(0U) == 1);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);

    setup.combatants()[0U].words[combatant_word::action_done] = 0;
    setup.combatants()[1U].words[combatant_word::side] =
        setup.combatants()[0U].words[combatant_word::side];
    random.seed(1U);
    const auto friendly =
        setup.apply_throwing_weapon_target(0U, BattlePathCoord{26, 26}, 0U, random);
    OL_CHECK(friendly.has_value());
    OL_CHECK(friendly->hit_count == 0);
    OL_CHECK(!friendly->effect_id.has_value());
    OL_CHECK(random.state() == 1U);
    OL_CHECK(ranger.header.inventory_count(0U) == 1);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);
    OL_CHECK(std::ranges::none_of(setup.attack_effects(), [](const std::int16_t value) {
        return value != 0;
    }));

    setup.combatants()[1U].words[combatant_word::side] = 1;
    data.occupancy()[26U * 64U + 26U] = -1;
    random.seed(1U);
    const auto empty =
        setup.apply_throwing_weapon_target(0U, BattlePathCoord{26, 26}, 0U, random);
    OL_CHECK(empty.has_value());
    OL_CHECK(empty->hit_count == 0);
    OL_CHECK(!empty->effect_id.has_value());
    OL_CHECK(random.state() == 1U);
    OL_CHECK(ranger.header.inventory_count(0U) == 1);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);
    OL_CHECK(std::ranges::count(setup.attack_effects(), 1) == 1);

    const BattlePathCoord actor_cell{
        setup.combatants()[0U].words[combatant_word::x],
        setup.combatants()[0U].words[combatant_word::y]};
    setup.combatants()[0U].words[combatant_word::initial_mode] = 1;
    random.seed(1U);
    const auto same_cell = setup.apply_throwing_weapon_target(0U, actor_cell, 0U, random);
    OL_CHECK(same_cell.has_value());
    OL_CHECK(same_cell->hit_count == 0);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 2);
    OL_CHECK(random.state() == 1U);

    auto& wrapped = ranger.items[150U];
    wrapped.set_word(openlegend::model::item_word::item_type, 4);
    wrapped.set_word(openlegend::model::item_word::hidden_weapon_effect_id, 30);
    wrapped.set_word(openlegend::model::item_word::add_hp, -32768);
    wrapped.set_word(openlegend::model::item_word::add_poison, 1);
    data.occupancy()[26U * 64U + 26U] = 1;
    setup.combatants()[0U].words[combatant_word::side] = 0;
    setup.combatants()[1U].words[combatant_word::side] = 1;
    actor.set_word(openlegend::model::role_word::hidden_weapon, 0);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::maximum_hp, 30000);
    target.set_word(openlegend::model::role_word::hurt, 67);
    target.set_word(openlegend::model::role_word::poison, 10);
    target.set_word(openlegend::model::role_word::anti_poison, 100);
    ranger.header.set_inventory(0U, openlegend::model::ItemId{150}, 1);
    random.seed(1U);
    const auto wrapped_result =
        setup.apply_throwing_weapon_target(0U, BattlePathCoord{26, 26}, 0U, random);
    OL_CHECK(wrapped_result.has_value());
    OL_CHECK(wrapped_result->damage == 100);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 0);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 99);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 10);
    OL_CHECK(random.state() == 1U);

    data.occupancy()[26U * 64U + 26U] = 1;
    setup.combatants()[0U].words[combatant_word::side] = 0;
    setup.combatants()[1U].words[combatant_word::side] = 1;
    setup.combatants()[0U].words[combatant_word::initial_mode] = 1;
    setup.combatants()[0U].words[combatant_word::action_done] = 0;
    actor.set_word(openlegend::model::role_word::hidden_weapon, 20);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::maximum_hp, 200);
    target.set_word(openlegend::model::role_word::hurt, 40);
    target.set_word(openlegend::model::role_word::poison, 10);
    target.set_word(openlegend::model::role_word::anti_poison, 5);
    ranger.header.set_inventory(0U, openlegend::model::ItemId{102}, 1);
    ranger.header.set_inventory(1U, openlegend::model::ItemId{97}, 2);
    const BattleAiChoice party_throwing_choice{
        .action = BattleAiAction::throwing_weapon,
        .item_source = BattleAiItemSource::inventory,
        .item_slot = 0,
        .action_code_written = true,
    };
    random.seed(1U);
    const auto ai_party_result = setup.apply_ai_throwing_weapon_target(
        0U, BattlePathCoord{26, 26}, party_throwing_choice, random, 0);
    OL_CHECK(ai_party_result.has_value());
    OL_CHECK(ai_party_result->hit_count == 1);
    OL_CHECK(ai_party_result->effect_id == 30);
    OL_CHECK(ai_party_result->damage == 100);
    OL_CHECK(random.state() == 1U);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 0);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 99);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 22);
    OL_CHECK(ranger.header.inventory_item(0U).value == 97);
    OL_CHECK(ranger.header.inventory_count(0U) == 2);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 1);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);

    ranger.header.set_inventory(0U, openlegend::model::ItemId{96}, 1);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::hurt, 0);
    target.set_word(openlegend::model::role_word::poison, 10);
    random.seed(2U);
    const auto ai_plain_result = setup.apply_ai_throwing_weapon_target(
        0U, BattlePathCoord{26, 26}, party_throwing_choice, random, 0);
    OL_CHECK(ai_plain_result.has_value());
    OL_CHECK(ai_plain_result->damage == 42);
    OL_CHECK(random.state() == 2U);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 58);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 25);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 10);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);

    ranger.header.set_inventory(0U, openlegend::model::ItemId{102}, 1);
    ranger.header.set_inventory(1U, openlegend::model::ItemId{96}, 2);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::maximum_hp, 200);
    target.set_word(openlegend::model::role_word::hurt, 40);
    target.set_word(openlegend::model::role_word::poison, 10);
    random.seed(1U);
    const auto stale_payload_result = setup.apply_ai_throwing_weapon_target(
        0U, BattlePathCoord{26, 26}, party_throwing_choice, random, 1, false);
    OL_CHECK(stale_payload_result.has_value());
    OL_CHECK(stale_payload_result->effect_id == 30);
    OL_CHECK(stale_payload_result->damage == 84);
    OL_CHECK(random.state() == 1U);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 16);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 91);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 10);
    OL_CHECK(ranger.header.inventory_item(0U).value == 102);
    OL_CHECK(ranger.header.inventory_count(0U) == 1);

    auto& wrapping_payload = ranger.items[150U];
    wrapping_payload.set_word(openlegend::model::item_word::add_hp, -32768);
    wrapping_payload.set_word(openlegend::model::item_word::add_poison, 0);
    ranger.header.set_inventory(1U, openlegend::model::ItemId{150}, 2);
    actor.set_word(openlegend::model::role_word::hidden_weapon, 0);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::maximum_hp, 30000);
    target.set_word(openlegend::model::role_word::hurt, 67);
    target.set_word(openlegend::model::role_word::poison, 10);
    random.seed(1U);
    const auto wrapping_payload_result = setup.apply_ai_throwing_weapon_target(
        0U, BattlePathCoord{26, 26}, party_throwing_choice, random, 1, false);
    OL_CHECK(wrapping_payload_result.has_value());
    OL_CHECK(wrapping_payload_result->effect_id == 30);
    OL_CHECK(wrapping_payload_result->damage == 100);
    OL_CHECK(random.state() == 1U);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 0);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 99);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 10);

    actor.set_word(openlegend::model::role_word::hidden_weapon, 20);
    setup.combatants()[0U].words[combatant_word::side] = 1;
    setup.combatants()[1U].words[combatant_word::side] = 0;
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::hurt, 40);
    target.set_word(openlegend::model::role_word::poison, 10);
    actor.set_word(openlegend::model::role_word::taking_item_begin, 102);
    actor.set_word(openlegend::model::role_word::taking_item_count_begin, 1);
    actor.set_word(openlegend::model::role_word::taking_item_begin + 1U, 97);
    actor.set_word(openlegend::model::role_word::taking_item_count_begin + 1U, 2);
    const BattleAiChoice carried_throwing_choice{
        .action = BattleAiAction::throwing_weapon,
        .item_source = BattleAiItemSource::carried,
        .item_slot = 0,
        .action_code_written = true,
    };
    random.seed(1U);
    const auto ai_carried_result = setup.apply_ai_throwing_weapon_target(
        0U, BattlePathCoord{26, 26}, carried_throwing_choice, random, -1);
    OL_CHECK(ai_carried_result.has_value());
    OL_CHECK(ai_carried_result->damage == 100);
    OL_CHECK(random.state() == 1U);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 22);
    OL_CHECK(actor.word(openlegend::model::role_word::taking_item_begin) == 97);
    OL_CHECK(actor.word(openlegend::model::role_word::taking_item_count_begin) == 2);
    OL_CHECK(actor.word(openlegend::model::role_word::taking_item_begin + 3U) == -1);
    OL_CHECK(actor.word(openlegend::model::role_word::taking_item_count_begin + 3U) == 0);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);
}

void run_ngplus_throwing_weapon_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    using namespace openlegend::battle;
    struct ThrowingCase {
        std::int64_t technique;
        std::int64_t hurt;
        std::int64_t poison;
        std::int64_t maximum_hp;
        std::int64_t hp;
        std::int64_t resistance;
        std::int16_t item_hp;
        std::int16_t item_poison;
        std::int64_t expected_hp;
        std::int64_t expected_hurt;
        std::int64_t player_poison;
        std::int64_t ai_poison;
        std::int64_t damage;
        std::int64_t overflow_damage;
    };
    const std::array cases{
        ThrowingCase{0, 0, 0, 1000, 1000, 0, -120, 1, 880, 14, 0, 0, 120, 0},
        ThrowingCase{0, 33, 0, 1000, 1000, 0, -120, 1, 840, 52, 0, 0, 160, 0},
        ThrowingCase{0, 34, 0, 1000, 1000, 0, -120, 1, 760, 63, 0, 0, 240, 0},
        ThrowingCase{0, 66, 0, 1000, 1000, 0, -120, 1, 760, 95, 0, 0, 240, 0},
        ThrowingCase{0, 67, 0, 1000, 1000, 0, -120, 1, 520, 99, 0, 0, 480, 0},
        ThrowingCase{0, 99, 0, 1000, 1000, 0, -120, 1, 520, 99, 0, 0, 480, 0},
        ThrowingCase{800, 60, 99, 1000, 600, 0, 0, 800, 0, 99, 99, 99, 534, 99},
        ThrowingCase{0, 60, 99, 1000, 1000, 0, 18, 800, 901, 60, 99, 99, 0, 99},
        ThrowingCase{220, 0, 0, 1000, 1000, 100, 0, 80, 853, 18, 25, 25, 147, 0},
        ThrowingCase{220, 0, 70, 1000, 1000, 100, 0, 80, 828, 18, 70, 70, 147, 25},
        ThrowingCase{5'000'000'000'000, 0, 0, 1000, 1000, 0, 0, 80,
                     0, 99, 99, 99, 1000, 99},
        ThrowingCase{20, 0, 0, 5'000'000'000'000, 5'000'000'000'000, 0, 0, 80,
                     4'999'999'999'986, 0, 25, 25, 14, 0},
        ThrowingCase{5'000'000'000'000, 0, 50, 5'000'000'000'000, 5'000'000'000'000, 0, 0, 0,
                     1'666'666'666'666, 82, 50, 50, 3'333'333'333'334, 0},
        ThrowingCase{20, 0, 50, 1000, 1000, 999, 0, -40, 986, 1, 30, 20, 14, 0},
        ThrowingCase{5'000'000'000'000, 0, 99, 5'000'000'000'000, 5'000'000'000'000, 999, 0, -40,
                     1'666'666'666'666, 82, 79, 0, 3'333'333'333'334, 0},
    };
    model::NewGamePlusConfiguration configuration{};
    configuration.enabled = true;
    for (const auto& example : cases) {
        for (const auto mode : {0, 1, 2}) {
            auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
            auto& actor = ranger.roles[1U];
            auto& target = ranger.roles[3U];
            actor.hidden_weapon = example.technique;
            actor.taking_items[0U] = model::ItemId{102};
            actor.taking_counts[0U] = 5'000'000'000'000;
            target.hp = example.hp;
            target.maximum_hp = example.maximum_hp;
            target.hurt = example.hurt;
            target.poison = example.poison;
            target.anti_poison = example.resistance;
            auto& item = ranger.items[102U];
            item.set_word(model::item_word::item_type, 4);
            item.set_word(model::item_word::hidden_weapon_effect_id, 30);
            item.set_word(model::item_word::add_hp, example.item_hp);
            item.set_word(model::item_word::add_poison, example.item_poison);
            ranger.header.set_inventory(0U, model::ItemId{102}, 5'000'000'000'000);
            BattleData data{data_root, 4};
            BattleSetup setup{data, ranger, nullptr, configuration, 2};
            OL_CHECK(setup.valid());
            setup.combatants()[0U].words[combatant_word::side] = mode == 2 ? 1 : 0;
            setup.combatants()[1U].words[combatant_word::side] = mode == 2 ? 0 : 1;
            const BattleAiChoice choice{
                .action = BattleAiAction::throwing_weapon,
                .item_source = mode == 2 ? BattleAiItemSource::carried : BattleAiItemSource::inventory,
                .item_slot = 0,
            };
            random::LegacyRandom random{1U};
            const auto result = mode == 0
                ? setup.apply_throwing_weapon_target(0U, {26, 26}, 0U, random)
                : setup.apply_ai_throwing_weapon_target(0U, {26, 26}, choice, random, 0, false);
            OL_CHECK(result.has_value());
            if (!result.has_value()) {
                continue;
            }
            OL_CHECK(result->damage == example.damage);
            OL_CHECK(result->poison_overflow_damage == example.overflow_damage);
            OL_CHECK(target.hp == example.expected_hp);
            OL_CHECK(target.hurt == example.expected_hurt);
            OL_CHECK(target.poison == (mode == 0 ? example.player_poison : example.ai_poison));
            OL_CHECK(actor.hidden_weapon == example.technique);
            const auto expected_random_state = example.item_hp < 0
                ? (mode == 0 && example.item_poison <= 0 ? 2'524'885'223U : 1U)
                : (mode == 0 && example.item_poison <= 0 ? 662'824'084U : 1'103'527'590U);
            OL_CHECK(random.state() == expected_random_state);
            OL_CHECK(setup.combatants()[1U].damage_value == example.damage);
            OL_CHECK(setup.combatants()[1U].poison_overflow_damage == example.overflow_damage);
            OL_CHECK(setup.combatants()[0U].reward_experience == 0);
            OL_CHECK(ranger.header.inventory_count(0U) == 5'000'000'000'000);
            OL_CHECK(actor.taking_counts[0U] == 5'000'000'000'000);
            if (example.overflow_damage > 0) {
                BattleRenderState render_state{};
                render_state.view_x = 26;
                render_state.view_y = 26;
                render_state.damage_kind = 1;
                const auto plan = setup.battle_render_plan(render_state, {});
                OL_CHECK(plan.has_value());
                OL_CHECK(std::ranges::any_of(plan->commands, [&](const auto& command) {
                    return command.kind == BattleRenderCommandKind::damage_text &&
                        command.value == example.overflow_damage && command.overlay_variant == -1;
                }));
            }
            if (example.technique == 5'000'000'000'000) {
                OL_CHECK(setup.throwing_weapon_targeting_range(0U) == 32'767);
                const auto selection = setup.begin_cursor_selection(
                    0U, *setup.throwing_weapon_targeting_range(0U), BattleCursorSelectionMode::targeting);
                OL_CHECK(selection.has_value());
                OL_CHECK(selection->path_limit == 32'767);
            }
            if (mode == 2) {
                OL_CHECK(setup.consume_ai_item(0U, choice));
                OL_CHECK(actor.taking_counts[0U] == 4'999'999'999'999);
            }
        }
    }
    for (const auto ai : {false, true}) {
        for (const auto failure : {0, 1, 2, 3, 4, 5, 6}) {
            auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
            auto& actor = ranger.roles[1U];
            auto& target = ranger.roles[3U];
            actor.hidden_weapon = 20;
            target.hp = 1000;
            target.maximum_hp = 1000;
            target.hurt = 40;
            target.poison = 10;
            target.anti_poison = 0;
            ranger.items[102U].set_word(model::item_word::add_hp, -40);
            ranger.items[102U].set_word(model::item_word::add_poison, 40);
            ranger.header.set_inventory(0U, model::ItemId{102}, 2);
            if (failure == 0) {
                actor.hidden_weapon = std::numeric_limits<std::int64_t>::max();
            } else if (failure == 1) {
                target.hurt = std::numeric_limits<std::int64_t>::max();
            } else if (failure == 2) {
                target.maximum_hp = std::numeric_limits<std::int64_t>::max();
            } else if (failure == 3) {
                target.hp = std::numeric_limits<std::int64_t>::min();
            } else if (failure == 4) {
                target.hp = std::numeric_limits<std::int64_t>::max();
                target.maximum_hp = target.hp;
                actor.hidden_weapon = 0;
                ranger.items[102U].set_word(model::item_word::add_hp, 120);
            } else if (failure == 5) {
                target.poison = 100;
            } else {
                target.anti_poison = -1;
            }
            BattleData data{data_root, 4};
            BattleSetup setup{data, ranger, nullptr, configuration, 2};
            setup.combatants()[0U].words[combatant_word::side] = 0;
            setup.combatants()[1U].damage_value = 71;
            setup.combatants()[1U].poison_overflow_damage = 81;
            const auto old_roles = ranger.roles;
            const auto old_header = ranger.header;
            const auto old_combatant = setup.combatants()[1U];
            const BattleAiChoice choice{
                .action = BattleAiAction::throwing_weapon,
                .item_source = BattleAiItemSource::inventory,
                .item_slot = 0,
            };
            random::LegacyRandom random{1U};
            const auto result = ai
                ? setup.apply_ai_throwing_weapon_target(0U, {26, 26}, choice, random, 0, true, true)
                : setup.apply_throwing_weapon_payload(0U, {26, 26}, 0U, random);
            OL_CHECK(!result.has_value());
            OL_CHECK(ranger.roles == old_roles);
            OL_CHECK(ranger.header == old_header);
            OL_CHECK(setup.combatants()[1U] == old_combatant);
            OL_CHECK(random.state() == 1U);
        }
    }
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    auto& actor = ranger.roles[1U];
    actor.hp = 1000;
    actor.maximum_hp = 1000;
    actor.hurt = 0;
    actor.poison = 50;
    actor.hidden_weapon = 20;
    actor.taking_items[0U] = model::ItemId{102};
    actor.taking_counts[0U] = 2;
    ranger.items[102U].set_word(model::item_word::add_hp, 0);
    ranger.items[102U].set_word(model::item_word::add_poison, -40);
    actor.maximum_mp = 1000;
    configuration.maximum_playthroughs = 2;
    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger, nullptr, configuration, 2};
    OL_CHECK(setup.valid());
    setup.combatants()[0U].words[combatant_word::side] = 1;
    setup.combatants()[1U].words[combatant_word::role_id] = 1;
    const BattleAiChoice choice{
        .action = BattleAiAction::throwing_weapon,
        .item_source = BattleAiItemSource::carried,
        .item_slot = 0,
    };
    random::LegacyRandom random{1U};
    const auto result = setup.apply_ai_throwing_weapon_target(0U, {26, 26}, choice, random, -1);
    OL_CHECK(result.has_value());
    OL_CHECK(actor.hp == 986);
    OL_CHECK(actor.hurt == 0);
    OL_CHECK(actor.poison == 20);
    OL_CHECK(actor.taking_counts[0U] == 1);
    OL_CHECK(random.state() == 1'103'527'590U);
    actor.hidden_weapon = std::numeric_limits<std::int64_t>::min();
    OL_CHECK(!setup.throwing_weapon_targeting_range(0U).has_value());
}

void run_shared_menu_item_helper_test() {
    using namespace openlegend;
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 1, -1, -1, -1, -1});
    ranger.roles[0U].set_word(model::role_word::id, 0);
    ranger.roles[1U].set_word(model::role_word::id, 1);
    auto& role = ranger.roles[0U];
    role.set_word(model::role_word::mp_type, 0);
    role.set_word(model::role_word::mp, 50);
    role.set_word(model::role_word::attack, 40);
    role.set_word(model::role_word::iq, 80);

    auto& equipment = ranger.items[5U];
    equipment.set_word(model::item_word::id, 5);
    equipment.set_word(model::item_word::item_type, 1);
    equipment.set_word(model::item_word::need_mp_type, 0);
    equipment.set_word(model::item_word::only_suitable_role, -1);
    equipment.set_word(model::item_word::need_mp, 50);
    equipment.set_word(model::item_word::need_attack, 40);
    equipment.set_word(model::item_word::need_iq, 80);
    OL_CHECK(role_meets_item_requirements(ranger, 0, 5));
    equipment.set_word(model::item_word::need_attack, 41);
    OL_CHECK(!role_meets_item_requirements(ranger, 0, 5));
    equipment.set_word(model::item_word::need_attack, 40);
    equipment.set_word(model::item_word::need_iq, -79);
    OL_CHECK(!role_meets_item_requirements(ranger, 0, 5));
    equipment.set_word(model::item_word::need_iq, -80);
    OL_CHECK(role_meets_item_requirements(ranger, 0, 5));
    equipment.set_word(model::item_word::id, 93);
    equipment.set_word(model::item_word::item_type, 2);
    equipment.set_word(model::item_word::need_attack, 41);
    equipment.set_word(model::item_word::magic_id, -1);
    role.set_word(model::role_word::sexual, 1);
    OL_CHECK(!role_meets_item_requirements(ranger, 0, 5));
    equipment.set_word(model::item_word::magic_id, 77);
    role.set_word(model::role_word::magic_id_begin, 77);
    OL_CHECK(role_meets_item_requirements(ranger, 0, 5));
    equipment.set_word(model::item_word::id, 5);
    equipment.set_word(model::item_word::item_type, 1);
    equipment.set_word(model::item_word::magic_id, -1);
    equipment.set_word(model::item_word::need_attack, 40);
    role.set_word(model::role_word::mp_type, 2);
    equipment.set_word(model::item_word::need_mp_type, 0);
    OL_CHECK(role_meets_item_requirements(ranger, 0, 5));

    equipment.set_word(model::item_word::equipment_type, 0);
    equipment.set_word(model::item_word::user, 1);
    ranger.roles[1U].set_word(model::role_word::equipment_begin, 5);
    auto& previous_equipment = ranger.items[6U];
    previous_equipment.set_word(model::item_word::id, 6);
    previous_equipment.set_word(model::item_word::user, 0);
    role.set_word(model::role_word::equipment_begin, 6);
    OL_CHECK(equip_role_item(ranger, 0, 5));
    OL_CHECK(ranger.roles[1U].word(model::role_word::equipment_begin) == -1);
    OL_CHECK(previous_equipment.word(model::item_word::user) == -1);
    OL_CHECK(role.word(model::role_word::equipment_begin) == 5);
    OL_CHECK(equipment.word(model::item_word::user) == 0);

    auto& practice = ranger.items[20U];
    practice.set_word(model::item_word::id, 20);
    practice.set_word(model::item_word::item_type, 2);
    practice.set_word(model::item_word::user, 1);
    ranger.roles[1U].set_word(model::role_word::practice_item, 20);
    ranger.roles[1U].set_word(model::role_word::item_experience, 7);
    auto& previous_practice = ranger.items[21U];
    previous_practice.set_word(model::item_word::id, 21);
    previous_practice.set_word(model::item_word::user, 0);
    role.set_word(model::role_word::practice_item, 21);
    role.set_word(model::role_word::item_experience, 8);
    role.set_word(model::role_word::make_item_experience, 9);
    OL_CHECK(assign_role_practice_item(ranger, 0, 20));
    OL_CHECK(ranger.roles[1U].word(model::role_word::practice_item) == -1);
    OL_CHECK(ranger.roles[1U].word(model::role_word::item_experience) == 0);
    OL_CHECK(previous_practice.word(model::item_word::user) == -1);
    OL_CHECK(practice.word(model::item_word::user) == 0);
    OL_CHECK(role.word(model::role_word::practice_item) == 20);
    OL_CHECK(role.word(model::role_word::item_experience) == 0);
    OL_CHECK(role.word(model::role_word::make_item_experience) == 0);

    ranger.header.set_inventory(0U, model::ItemId{5}, 1);
    ranger.header.set_inventory(1U, model::ItemId{20}, 3);
    ranger.header.set_inventory(2U, model::ItemId{-1}, 0);
    OL_CHECK(consume_inventory_item_slot(ranger, 0U));
    OL_CHECK(ranger.header.inventory_item(0U).value == 20);
    OL_CHECK(ranger.header.inventory_count(0U) == 3);
    OL_CHECK(ranger.header.inventory_item(1U).value == -1);
    OL_CHECK(consume_inventory_item_slot(ranger, 0U));
    OL_CHECK(ranger.header.inventory_item(0U).value == 20);
    OL_CHECK(ranger.header.inventory_count(0U) == 2);
}

void run_ai_item_effect_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    for (std::size_t slot = 0U; slot < openlegend::model::kInventoryCount; ++slot) {
        ranger.header.set_inventory(slot, openlegend::model::ItemId{-1}, 0);
    }
    auto& actor = ranger.roles[1U];
    actor.set_word(role_word::hp, 100);
    actor.set_word(role_word::maximum_hp, 200);
    actor.set_word(role_word::hurt, 40);
    actor.set_word(role_word::poison, 50);
    actor.set_word(role_word::anti_poison, 5);
    actor.set_word(role_word::physical_power, 30);
    actor.set_word(role_word::mp, 10);
    actor.set_word(role_word::maximum_mp, 100);
    actor.set_word(role_word::hidden_weapon, 20);
    for (std::size_t slot = 0U; slot < role_word::taking_item_count; ++slot) {
        actor.set_word(role_word::taking_item_begin + slot, -1);
        actor.set_word(role_word::taking_item_count_begin + slot, 0);
    }

    auto& item = ranger.items[19U];
    item.set_word(item_word::item_type, 3);
    item.set_word(item_word::add_hp, 5'000);
    item.set_word(item_word::add_poison, -100);
    item.set_word(item_word::add_physical_power, 100);
    item.set_word(item_word::add_mp, 5'000);
    ranger.header.set_inventory(0U, openlegend::model::ItemId{19}, 1);
    ranger.header.set_inventory(1U, openlegend::model::ItemId{2}, 3);

    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    setup.combatants()[0U].words[combatant_word::action_done] = 0;
    const BattleAiChoice party_choice{
        .action = BattleAiAction::item,
        .target_slot = 0,
        .item_source = BattleAiItemSource::inventory,
        .item_slot = 0,
        .action_code_written = true,
    };
    openlegend::random::LegacyRandom random{1U};
    const auto party_result = setup.apply_ai_item_effect(0U, party_choice, random);
    OL_CHECK(party_result.has_value());
    OL_CHECK(party_result->has_effect);
    OL_CHECK(party_result->effect_count == 4);
    OL_CHECK(party_result->panel_x == 70);
    OL_CHECK(party_result->panel_y == 18);
    OL_CHECK(party_result->panel_width == 148);
    OL_CHECK(party_result->panel_height == 110);
    OL_CHECK(party_result->post_effect_tick_changes == 9);
    OL_CHECK(party_result->battle_redraw_required);
    OL_CHECK(party_result->wait_for_input);
    OL_CHECK(party_result->deltas[0U] == 100);
    OL_CHECK(party_result->deltas[2U] == -50);
    OL_CHECK(party_result->deltas[3U] == 70);
    OL_CHECK(party_result->deltas[5U] == 90);
    OL_CHECK(party_result->item_consumed);
    OL_CHECK(random.state() == 662'824'084U);
    OL_CHECK(actor.word(role_word::hp) == 200);
    OL_CHECK(actor.word(role_word::hurt) == 0);
    OL_CHECK(actor.word(role_word::poison) == 0);
    OL_CHECK(actor.word(role_word::physical_power) == 100);
    OL_CHECK(actor.word(role_word::mp) == 100);
    OL_CHECK(ranger.header.inventory_item(0U).value == 2);
    OL_CHECK(ranger.header.inventory_count(0U) == 3);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);
    OL_CHECK(std::ranges::count(setup.attack_effects(), 1) == 1);

    actor.set_word(role_word::hp, 100);
    actor.set_word(role_word::hurt, 40);
    actor.set_word(role_word::poison, 50);
    actor.set_word(role_word::physical_power, 30);
    actor.set_word(role_word::mp, 10);
    actor.set_word(role_word::taking_item_begin, 19);
    actor.set_word(role_word::taking_item_count_begin, 1);
    actor.set_word(role_word::taking_item_begin + 1U, 2);
    actor.set_word(role_word::taking_item_count_begin + 1U, 3);
    setup.combatants()[0U].words[combatant_word::side] = 1;
    const BattleAiChoice carried_choice{
        .action = BattleAiAction::item,
        .target_slot = 0,
        .item_source = BattleAiItemSource::carried,
        .item_slot = 0,
        .action_code_written = true,
    };
    random.seed(1U);
    const auto carried_result = setup.apply_ai_item_effect(0U, carried_choice, random);
    OL_CHECK(carried_result.has_value());
    OL_CHECK(carried_result->effect_count == 4);
    OL_CHECK(actor.word(role_word::taking_item_begin) == 2);
    OL_CHECK(actor.word(role_word::taking_item_count_begin) == 3);
    OL_CHECK(actor.word(role_word::taking_item_begin + 3U) == -1);
    OL_CHECK(actor.word(role_word::taking_item_count_begin + 3U) == 0);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);

    auto& display_only = ranger.items[151U];
    display_only.set_word(item_word::item_type, 3);
    display_only.set_word(item_word::add_morality, 7);
    display_only.set_word(item_word::add_attack_twice, 1);
    actor.set_word(role_word::morality, 25);
    actor.set_word(role_word::attack_twice, 0);
    actor.set_word(role_word::taking_item_begin, 151);
    actor.set_word(role_word::taking_item_count_begin, 1);
    const auto display_result = setup.apply_ai_item_effect(0U, carried_choice, random);
    OL_CHECK(display_result.has_value());
    OL_CHECK(display_result->has_effect);
    OL_CHECK(display_result->effect_count == 2);
    OL_CHECK(display_result->deltas[20U] == 7);
    OL_CHECK(display_result->deltas[21U] == 1);
    OL_CHECK(actor.word(role_word::morality) == 25);
    OL_CHECK(actor.word(role_word::attack_twice) == 0);

    auto& empty_item = ranger.items[152U];
    empty_item.set_word(item_word::item_type, 3);
    actor.set_word(role_word::taking_item_begin, 152);
    actor.set_word(role_word::taking_item_count_begin, 1);
    const auto empty_result = setup.apply_ai_item_effect(0U, carried_choice, random);
    OL_CHECK(empty_result.has_value());
    OL_CHECK(!empty_result->has_effect);
    OL_CHECK(empty_result->effect_count == 0);
    OL_CHECK(empty_result->panel_height == 30);
    OL_CHECK(empty_result->post_effect_tick_changes == 9);
    OL_CHECK(!empty_result->battle_redraw_required);
    OL_CHECK(!empty_result->wait_for_input);
    OL_CHECK(empty_result->item_consumed);
    OL_CHECK(actor.word(role_word::taking_item_begin) == -1);
    OL_CHECK(actor.word(role_word::taking_item_count_begin) == 0);

    auto& restorative = ranger.items[2U];
    restorative.set_word(item_word::item_type, 3);
    restorative.set_word(item_word::add_hp, 20);
    actor.set_word(role_word::hp, 100);
    actor.set_word(role_word::hurt, 100);
    actor.set_word(role_word::taking_item_begin, 2);
    actor.set_word(role_word::taking_item_count_begin, 1);
    random.seed(1U);
    const auto restorative_result = setup.apply_ai_item_effect(0U, carried_choice, random);
    OL_CHECK(restorative_result.has_value());
    OL_CHECK(restorative_result->deltas[0U] == 1);
    OL_CHECK(random.state() == 2'524'885'223U);
    OL_CHECK(actor.word(role_word::hp) == 101);
    OL_CHECK(actor.word(role_word::hurt) == 95);

    auto& harmful = ranger.items[96U];
    harmful.set_word(item_word::item_type, 4);
    harmful.set_word(item_word::add_hp, -30);
    actor.set_word(role_word::hp, 100);
    actor.set_word(role_word::hurt, 0);
    actor.set_word(role_word::taking_item_begin, 96);
    actor.set_word(role_word::taking_item_count_begin, 1);
    random.seed(1U);
    const auto harmful_result = setup.apply_ai_item_effect(0U, carried_choice, random);
    OL_CHECK(harmful_result.has_value());
    OL_CHECK(harmful_result->deltas[0U] == -22);
    OL_CHECK(random.state() == 2'524'885'223U);
    OL_CHECK(actor.word(role_word::hp) == 78);
    OL_CHECK(actor.word(role_word::hurt) == 3);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);

    auto& all_fields = ranger.items[153U];
    all_fields.set_word(item_word::item_type, 3);
    all_fields.set_word(item_word::add_maximum_hp, 50);
    all_fields.set_word(item_word::change_mp_type, 2);
    all_fields.set_word(item_word::add_maximum_mp, 30);
    for (std::size_t index = 0U; index < 13U; ++index) {
        all_fields.set_word(
            item_word::add_attack + index, static_cast<std::int16_t>(index + 1U));
        actor.set_word(role_word::attack + index, 10);
    }
    all_fields.set_word(item_word::add_morality, 7);
    all_fields.set_word(item_word::add_attack_twice, 1);
    all_fields.set_word(item_word::add_attack_with_poison, 5);
    actor.set_word(role_word::hp, 100);
    actor.set_word(role_word::maximum_hp, 200);
    actor.set_word(role_word::mp_type, 0);
    actor.set_word(role_word::mp, 50);
    actor.set_word(role_word::maximum_mp, 100);
    actor.set_word(role_word::morality, 25);
    actor.set_word(role_word::attack_twice, 0);
    actor.set_word(role_word::attack_with_poison, 4);
    actor.set_word(role_word::taking_item_begin, 153);
    actor.set_word(role_word::taking_item_count_begin, 2);
    random.seed(1U);
    const auto all_fields_result = setup.apply_ai_item_effect(0U, carried_choice, random);
    OL_CHECK(all_fields_result.has_value());
    OL_CHECK(all_fields_result->effect_count == 19);
    OL_CHECK(all_fields_result->deltas[1U] == 50);
    OL_CHECK(all_fields_result->deltas[4U] == 2);
    OL_CHECK(all_fields_result->deltas[6U] == 30);
    OL_CHECK(all_fields_result->deltas[20U] == 7);
    OL_CHECK(all_fields_result->deltas[21U] == 1);
    OL_CHECK(all_fields_result->deltas[22U] == 5);
    OL_CHECK(all_fields_result->panel_height == 410);
    OL_CHECK(random.state() == 1U);
    OL_CHECK(actor.word(role_word::maximum_hp) == 250);
    OL_CHECK(actor.word(role_word::mp_type) == 2);
    OL_CHECK(actor.word(role_word::maximum_mp) == 130);
    for (std::size_t index = 0U; index < 13U; ++index) {
        OL_CHECK(actor.word(role_word::attack + index) == static_cast<std::int16_t>(11U + index));
    }
    OL_CHECK(actor.word(role_word::morality) == 25);
    OL_CHECK(actor.word(role_word::attack_twice) == 0);
    OL_CHECK(actor.word(role_word::attack_with_poison) == 9);
    OL_CHECK(actor.word(role_word::taking_item_count_begin) == 1);
}

void run_ai_request_handler_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    setup.combatants()[0U].round_value = 3;
    setup.combatants()[0U].words[combatant_word::action_done] = 0;
    const BattleAiChoice medicine_request{
        .action = BattleAiAction::request_medicine,
        .target_slot = 1,
        .action_code_written = true,
    };
    const auto medicine_plan = setup.begin_ai_request_plan(0U, medicine_request);
    OL_CHECK(medicine_plan.has_value());
    OL_CHECK(medicine_plan->request_action == BattleAiAction::request_medicine);
    OL_CHECK(medicine_plan->target_slot == 1);
    OL_CHECK(medicine_plan->target.x ==
             setup.combatants()[1U].words[combatant_word::x]);
    OL_CHECK(medicine_plan->target.y ==
             setup.combatants()[1U].words[combatant_word::y]);
    OL_CHECK(medicine_plan->movement_mode == 0);
    OL_CHECK(medicine_plan->movement_value == 0);
    OL_CHECK(medicine_plan->next_step == BattleAiRequestNextStep::move);
    OL_CHECK(medicine_plan->restore_request_target_before_attack);
    OL_CHECK(medicine_plan->outer_marks_action_done_after_handler);

    setup.combatants()[1U].words[combatant_word::x] = static_cast<std::int16_t>(
        setup.combatants()[1U].words[combatant_word::x] + 2);
    setup.combatants()[1U].words[combatant_word::y] = static_cast<std::int16_t>(
        setup.combatants()[1U].words[combatant_word::y] - 1);
    auto resumed = setup.resume_ai_request_after_move(0U, *medicine_plan);
    OL_CHECK(resumed.has_value());
    OL_CHECK(resumed->next_step == BattleAiRequestNextStep::automatic_attack);
    OL_CHECK(resumed->target_slot == 1);
    OL_CHECK(resumed->target.x == setup.combatants()[1U].words[combatant_word::x]);
    OL_CHECK(resumed->target.y == setup.combatants()[1U].words[combatant_word::y]);
    OL_CHECK(resumed->target.x != medicine_plan->target.x);
    OL_CHECK(resumed->target.y != medicine_plan->target.y);
    OL_CHECK(!setup.resume_ai_request_after_move(0U, *resumed).has_value());

    setup.combatants()[0U].round_value = 0;
    const auto zero_medicine_plan = setup.begin_ai_request_plan(0U, medicine_request);
    OL_CHECK(zero_medicine_plan.has_value());
    OL_CHECK(zero_medicine_plan->request_action == BattleAiAction::request_medicine);
    OL_CHECK(zero_medicine_plan->next_step == BattleAiRequestNextStep::automatic_attack);
    OL_CHECK(zero_medicine_plan->movement_mode == 0);
    OL_CHECK(zero_medicine_plan->movement_value == 0);

    setup.combatants()[0U].round_value = -1;
    const auto negative_medicine_plan = setup.begin_ai_request_plan(0U, medicine_request);
    OL_CHECK(negative_medicine_plan.has_value());
    OL_CHECK(negative_medicine_plan->request_action == BattleAiAction::request_medicine);
    OL_CHECK(negative_medicine_plan->next_step == BattleAiRequestNextStep::automatic_attack);
    OL_CHECK(negative_medicine_plan->movement_mode == 0);
    OL_CHECK(negative_medicine_plan->movement_value == 0);

    setup.combatants()[0U].round_value = 0;
    const BattleAiChoice detox_request{
        .action = BattleAiAction::request_detox,
        .target_slot = 1,
        .action_code_written = true,
    };
    const auto detox_plan = setup.begin_ai_request_plan(0U, detox_request);
    OL_CHECK(detox_plan.has_value());
    OL_CHECK(detox_plan->request_action == BattleAiAction::request_detox);
    OL_CHECK(detox_plan->next_step == BattleAiRequestNextStep::automatic_attack);
    OL_CHECK(detox_plan->movement_mode == 0);
    OL_CHECK(detox_plan->movement_value == 0);

    setup.combatants()[0U].round_value = 2;
    const auto moving_detox_plan = setup.begin_ai_request_plan(0U, detox_request);
    OL_CHECK(moving_detox_plan.has_value());
    OL_CHECK(moving_detox_plan->request_action == BattleAiAction::request_detox);
    OL_CHECK(moving_detox_plan->next_step == BattleAiRequestNextStep::move);
    OL_CHECK(moving_detox_plan->movement_mode == 0);
    OL_CHECK(moving_detox_plan->movement_value == 0);
    setup.combatants()[1U].words[combatant_word::x] = static_cast<std::int16_t>(
        setup.combatants()[1U].words[combatant_word::x] + 1);
    setup.combatants()[1U].words[combatant_word::y] = static_cast<std::int16_t>(
        setup.combatants()[1U].words[combatant_word::y] + 1);
    const auto resumed_detox =
        setup.resume_ai_request_after_move(0U, *moving_detox_plan);
    OL_CHECK(resumed_detox.has_value());
    OL_CHECK(resumed_detox->request_action == BattleAiAction::request_detox);
    OL_CHECK(resumed_detox->next_step == BattleAiRequestNextStep::automatic_attack);
    OL_CHECK(resumed_detox->target.x ==
             setup.combatants()[1U].words[combatant_word::x]);
    OL_CHECK(resumed_detox->target.y ==
             setup.combatants()[1U].words[combatant_word::y]);
    OL_CHECK(resumed_detox->target.x != moving_detox_plan->target.x);
    OL_CHECK(resumed_detox->target.y != moving_detox_plan->target.y);

    setup.combatants()[0U].round_value = -1;
    const auto negative_detox_plan = setup.begin_ai_request_plan(0U, detox_request);
    OL_CHECK(negative_detox_plan.has_value());
    OL_CHECK(negative_detox_plan->request_action == BattleAiAction::request_detox);
    OL_CHECK(negative_detox_plan->next_step == BattleAiRequestNextStep::automatic_attack);
    OL_CHECK(negative_detox_plan->movement_mode == 0);
    OL_CHECK(negative_detox_plan->movement_value == 0);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);

    BattleAiChoice invalid = medicine_request;
    invalid.action = BattleAiAction::medicine;
    OL_CHECK(!setup.begin_ai_request_plan(0U, invalid).has_value());
    invalid = medicine_request;
    invalid.target_slot = -1;
    OL_CHECK(!setup.begin_ai_request_plan(0U, invalid).has_value());
    OL_CHECK(!setup.begin_ai_request_plan(99U, medicine_request).has_value());
    invalid = detox_request;
    invalid.target_slot = -1;
    OL_CHECK(!setup.begin_ai_request_plan(0U, invalid).has_value());
    OL_CHECK(!setup.begin_ai_request_plan(99U, detox_request).has_value());
}

void run_ai_support_handler_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    using namespace openlegend::model;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    const auto actor_slot = std::size_t{0U};
    const auto target_slot = std::size_t{1U};
    auto& actor = setup.combatants()[actor_slot].words;
    auto& target = setup.combatants()[target_slot].words;
    target[combatant_word::side] = actor[combatant_word::side];
    const auto actor_role_id = static_cast<std::size_t>(actor[combatant_word::role_id]);
    const auto target_role_id = static_cast<std::size_t>(target[combatant_word::role_id]);

    BattlePathing pathing{data};
    pathing.build(
        BattlePathCoord{actor[combatant_word::x], actor[combatant_word::y]},
        BattlePathMode::targeting);
    std::optional<BattlePathCoord> adjacent;
    std::optional<BattlePathCoord> distant;
    for (std::int16_t y = 0; y < 64; ++y) {
        for (std::int16_t x = 0; x < 64; ++x) {
            const auto value = pathing.value(BattlePathCoord{x, y});
            if (value == 1 && !adjacent.has_value()) {
                adjacent = BattlePathCoord{x, y};
            }
            if (value >= 5 && !distant.has_value()) {
                distant = BattlePathCoord{x, y};
            }
        }
    }
    OL_CHECK(adjacent.has_value());
    OL_CHECK(distant.has_value());

    ranger.roles[actor_role_id].set_word(role_word::medicine, 0);
    ranger.roles[actor_role_id].set_word(role_word::detoxification, 0);
    target[combatant_word::x] = adjacent->x;
    target[combatant_word::y] = adjacent->y;
    setup.combatants()[actor_slot].round_value = 3;
    actor[combatant_word::action_done] = 0;
    const BattleAiChoice medicine_choice{
        .action = BattleAiAction::medicine,
        .target_slot = static_cast<std::int16_t>(target_slot),
        .action_code_written = true,
    };
    const auto begin_support_plan = [&](const BattleAiChoice& choice) {
        const auto prelude = setup.begin_ai_turn(actor_slot);
        OL_CHECK(prelude.has_value());
        return setup.begin_ai_support_plan(actor_slot, choice, *prelude);
    };
    auto plan = begin_support_plan(medicine_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->support_action == BattleAiAction::medicine);
    OL_CHECK(plan->target_slot == static_cast<std::int16_t>(target_slot));
    OL_CHECK(plan->target.x == adjacent->x);
    OL_CHECK(plan->target.y == adjacent->y);
    OL_CHECK(plan->targeting_range == 1);
    OL_CHECK(plan->target_distance == 1);
    OL_CHECK(plan->range_check_count == 1);
    OL_CHECK(plan->movement_mode == 1);
    OL_CHECK(plan->movement_value == 1);
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::apply_support);
    OL_CHECK(plan->restore_target_after_move);
    OL_CHECK(plan->outer_marks_action_done_after_handler);

    const BattleAiChoice detox_choice{
        .action = BattleAiAction::detox,
        .target_slot = static_cast<std::int16_t>(target_slot),
        .action_code_written = true,
    };
    plan = begin_support_plan(detox_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->support_action == BattleAiAction::detox);
    OL_CHECK(plan->targeting_range == 1);
    OL_CHECK(plan->target_distance == 1);
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::apply_support);

    for (const auto& combatant : setup.combatants().first(
             static_cast<std::size_t>(setup.combatant_count()))) {
        if (combatant.words[combatant_word::side] != actor[combatant_word::side]) {
            continue;
        }
        const auto role_id = static_cast<std::size_t>(combatant.words[combatant_word::role_id]);
        ranger.roles[role_id].set_word(role_word::attack, 0);
        ranger.roles[role_id].set_word(role_word::hp, 0);
    }
    ranger.roles[actor_role_id].set_word(role_word::attack, 300);
    target[combatant_word::x] = distant->x;
    target[combatant_word::y] = distant->y;
    setup.combatants()[actor_slot].round_value = 3;
    plan = begin_support_plan(medicine_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->target_distance >= 5);
    OL_CHECK(plan->range_check_count == 1);
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::move);
    OL_CHECK(plan->movement_mode == 1);
    OL_CHECK(plan->movement_value == plan->targeting_range);
    target[combatant_word::x] = adjacent->x;
    target[combatant_word::y] = adjacent->y;
    auto reloaded_target_plan = setup.resume_ai_support_after_move(actor_slot, *plan);
    OL_CHECK(reloaded_target_plan.has_value());
    OL_CHECK(reloaded_target_plan->range_check_count == 2);
    OL_CHECK(reloaded_target_plan->target.x == adjacent->x);
    OL_CHECK(reloaded_target_plan->target.y == adjacent->y);
    OL_CHECK(reloaded_target_plan->next_step == BattleAiSupportNextStep::apply_support);

    target[combatant_word::x] = distant->x;
    target[combatant_word::y] = distant->y;
    plan = begin_support_plan(medicine_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::move);
    const auto frozen_allied_total = plan->allied_total;
    const auto frozen_allied_count = plan->allied_count;
    ranger.roles[target_role_id].set_word(role_word::attack, 1'000);
    ranger.roles[target_role_id].set_word(role_word::hp, 1'000);

    plan = setup.resume_ai_support_after_move(actor_slot, *plan);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->range_check_count == 2);
    OL_CHECK(plan->allied_total == frozen_allied_total);
    OL_CHECK(plan->allied_count == frozen_allied_count);
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::automatic_attack);
    OL_CHECK(plan->doubled_actor_attack == 600);
    OL_CHECK(plan->doubled_actor_attack > plan->doubled_allied_average);
    OL_CHECK(!setup.resume_ai_support_after_move(actor_slot, *plan).has_value());

    ranger.roles[target_role_id].set_word(role_word::attack, 0);
    ranger.roles[target_role_id].set_word(role_word::hp, 0);
    ranger.roles[actor_role_id].set_word(role_word::attack, 0);
    setup.combatants()[actor_slot].round_value = 0;
    plan = begin_support_plan(medicine_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->range_check_count == 2);
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::rest);
    OL_CHECK(plan->doubled_actor_attack == 0);
    OL_CHECK(plan->doubled_allied_average == 0);
    OL_CHECK(actor[combatant_word::action_done] == 0);
    setup.combatants()[actor_slot].round_value = -1;
    plan = begin_support_plan(medicine_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->range_check_count == 2);
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::rest);

    OL_CHECK(actor_role_id != target_role_id);
    ranger.roles[actor_role_id].set_word(role_word::attack, 30'000);
    ranger.roles[actor_role_id].set_word(role_word::hp, 30'000);
    ranger.roles[target_role_id].set_word(role_word::attack, 10'000);
    ranger.roles[target_role_id].set_word(role_word::hp, 10'000);
    plan = begin_support_plan(medicine_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->allied_total == 80'000);
    OL_CHECK(plan->allied_count == 2);
    OL_CHECK(plan->doubled_actor_attack == 60'000);
    OL_CHECK(plan->doubled_allied_average == 80'000);
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::rest);

    ranger.roles[actor_role_id].set_word(role_word::medicine, -30);
    setup.combatants()[actor_slot].round_value = 0;
    plan = begin_support_plan(medicine_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->targeting_range == 1);
    OL_CHECK(plan->range_check_count == 2);
    ranger.roles[actor_role_id].set_word(role_word::medicine, 0);

    BattleAiChoice invalid = medicine_choice;
    invalid.action = BattleAiAction::attack;
    OL_CHECK(!begin_support_plan(invalid).has_value());
    const auto valid_prelude = setup.begin_ai_turn(actor_slot);
    OL_CHECK(valid_prelude.has_value());
    invalid = medicine_choice;
    invalid.target_slot = -1;
    OL_CHECK(!setup.begin_ai_support_plan(actor_slot, invalid, *valid_prelude).has_value());
    invalid.target_slot = setup.combatant_count();
    OL_CHECK(!setup.begin_ai_support_plan(actor_slot, invalid, *valid_prelude).has_value());
    OL_CHECK(!setup.begin_ai_support_plan(99U, medicine_choice, *valid_prelude).has_value());
    const auto saved_actor_role = actor[combatant_word::role_id];
    actor[combatant_word::role_id] = -1;
    OL_CHECK(!setup.begin_ai_support_plan(
                  actor_slot, medicine_choice, *valid_prelude).has_value());
    actor[combatant_word::role_id] = saved_actor_role;

    ranger.roles[actor_role_id].set_word(role_word::detoxification, 0);
    ranger.roles[actor_role_id].set_word(role_word::attack, 300);
    ranger.roles[actor_role_id].set_word(role_word::hp, 0);
    ranger.roles[target_role_id].set_word(role_word::attack, 0);
    ranger.roles[target_role_id].set_word(role_word::hp, 0);
    target[combatant_word::x] = distant->x;
    target[combatant_word::y] = distant->y;
    setup.combatants()[actor_slot].round_value = 3;
    plan = begin_support_plan(detox_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->support_action == BattleAiAction::detox);
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::move);
    OL_CHECK(plan->movement_mode == 1);
    OL_CHECK(plan->movement_value == plan->targeting_range);
    target[combatant_word::x] = adjacent->x;
    target[combatant_word::y] = adjacent->y;
    reloaded_target_plan = setup.resume_ai_support_after_move(actor_slot, *plan);
    OL_CHECK(reloaded_target_plan.has_value());
    OL_CHECK(reloaded_target_plan->range_check_count == 2);
    OL_CHECK(reloaded_target_plan->target.x == adjacent->x);
    OL_CHECK(reloaded_target_plan->target.y == adjacent->y);
    OL_CHECK(reloaded_target_plan->next_step == BattleAiSupportNextStep::apply_support);

    target[combatant_word::x] = distant->x;
    target[combatant_word::y] = distant->y;
    plan = begin_support_plan(detox_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::move);
    const auto frozen_detox_allied_total = plan->allied_total;
    const auto frozen_detox_allied_count = plan->allied_count;
    ranger.roles[target_role_id].set_word(role_word::attack, 1'000);
    ranger.roles[target_role_id].set_word(role_word::hp, 1'000);
    plan = setup.resume_ai_support_after_move(actor_slot, *plan);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->allied_total == frozen_detox_allied_total);
    OL_CHECK(plan->allied_count == frozen_detox_allied_count);
    OL_CHECK(plan->doubled_actor_attack == 600);
    OL_CHECK(plan->doubled_allied_average == 300);
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::automatic_attack);

    ranger.roles[target_role_id].set_word(role_word::attack, 0);
    ranger.roles[target_role_id].set_word(role_word::hp, 0);
    ranger.roles[actor_role_id].set_word(role_word::attack, 0);
    setup.combatants()[actor_slot].round_value = 0;
    plan = begin_support_plan(detox_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->range_check_count == 2);
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::rest);
    setup.combatants()[actor_slot].round_value = -1;
    plan = begin_support_plan(detox_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->range_check_count == 2);
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::rest);

    ranger.roles[actor_role_id].set_word(role_word::attack, 30'000);
    ranger.roles[actor_role_id].set_word(role_word::hp, 30'000);
    ranger.roles[target_role_id].set_word(role_word::attack, 10'000);
    ranger.roles[target_role_id].set_word(role_word::hp, 10'000);
    plan = begin_support_plan(detox_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->allied_total == 80'000);
    OL_CHECK(plan->allied_count == 2);
    OL_CHECK(plan->doubled_actor_attack == 60'000);
    OL_CHECK(plan->doubled_allied_average == 80'000);
    OL_CHECK(plan->next_step == BattleAiSupportNextStep::rest);

    ranger.roles[actor_role_id].set_word(role_word::detoxification, -30);
    setup.combatants()[actor_slot].round_value = 0;
    plan = begin_support_plan(detox_choice);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->targeting_range == -1);
    OL_CHECK(plan->range_check_count == 2);
    ranger.roles[actor_role_id].set_word(role_word::detoxification, 0);

    const auto detox_prelude = setup.begin_ai_turn(actor_slot);
    OL_CHECK(detox_prelude.has_value());
    invalid = detox_choice;
    invalid.target_slot = -1;
    OL_CHECK(!setup.begin_ai_support_plan(
                  actor_slot, invalid, *detox_prelude).has_value());
    invalid.target_slot = setup.combatant_count();
    OL_CHECK(!setup.begin_ai_support_plan(
                  actor_slot, invalid, *detox_prelude).has_value());
    OL_CHECK(!setup.begin_ai_support_plan(
                  99U, detox_choice, *detox_prelude).has_value());
    actor[combatant_word::role_id] = -1;
    OL_CHECK(!setup.begin_ai_support_plan(
                  actor_slot, detox_choice, *detox_prelude).has_value());
    actor[combatant_word::role_id] = saved_actor_role;
}

void run_scaled_experience_tests(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    using namespace openlegend::model;
    NewGamePlusConfiguration configuration;
    configuration.enabled = true;
    configuration.battle_experience_percent_ng2 = 175;
    configuration.battle_experience_percent_step = 25;
    constexpr std::array<std::pair<std::int64_t, std::int64_t>, 4> cases{{
        {1, 100}, {2, 175}, {3, 200}, {999, 25100}}};
    for (const auto& [playthrough, percent] : cases) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
        OL_CHECK(setup.valid());
        OL_CHECK(setup.combatant_count() == 2);
        for (std::size_t slot = 0U; slot < 2U; ++slot) {
            auto& combatant = setup.combatants()[slot];
            combatant.words[combatant_word::side] = 0;
            combatant.reward_experience = static_cast<std::int64_t>(slot) + 5;
            auto& role = ranger.roles[static_cast<std::size_t>(combatant.words[combatant_word::role_id])];
            role.hp = 100;
            role.maximum_hp = 5'000'000'000;
            role.experience = 7'000'000'000;
            role.item_experience = 8'000'000'000;
            role.make_item_experience = 9'000'000'000;
        }
        const auto prepared = setup.prepare_battle_settlement(BattleOutcome::victory);
        OL_CHECK(prepared.has_value());
        OL_CHECK(prepared->living_party_count == 2);
        for (std::size_t slot = 0U; slot < 2U; ++slot) {
            const auto base = data.definition()[7U] / 2 + static_cast<std::int64_t>(slot) + 5;
            const auto expected = base * percent / 100;
            const auto applied = setup.apply_post_battle_experience(slot, BattleOutcome::victory, false);
            OL_CHECK(applied.has_value());
            OL_CHECK(applied->experience_gained == expected);
            const auto& role = ranger.roles[static_cast<std::size_t>(applied->role_id)];
            OL_CHECK(role.experience == 7'000'000'000 + expected);
            OL_CHECK(role.item_experience == 8'000'000'000 + expected * 8 / 10);
            OL_CHECK(role.make_item_experience == 9'000'000'000 + expected * 8 / 10);
            OL_CHECK(role.hp == 1'000'000'000);
        }
    }
    for (const auto field : {&RoleState::experience, &RoleState::item_experience,
                             &RoleState::make_item_experience}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger, nullptr, configuration, 2};
        auto& combatant = setup.combatants()[0U];
        combatant.reward_experience = 10;
        auto& role = ranger.roles[static_cast<std::size_t>(combatant.words[combatant_word::role_id])];
        role.*field = std::numeric_limits<std::int64_t>::max();
        const auto before = role;
        OL_CHECK(!setup.apply_post_battle_experience(0U, BattleOutcome::victory, true).has_value());
        OL_CHECK(role == before);
        OL_CHECK(combatant.reward_experience == 10);
    }
    for (const auto counter : std::array<std::int64_t, 2>{
             -1, std::numeric_limits<std::int64_t>::max()}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger, nullptr, configuration, 2};
        setup.combatants()[0U].reward_experience = counter;
        const auto before = ranger.roles;
        OL_CHECK(!setup.apply_post_battle_experience(0U, BattleOutcome::victory, true).has_value());
        OL_CHECK(ranger.roles == before);
    }
    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        setup.combatants()[0U].reward_experience = std::numeric_limits<std::int64_t>::max();
        const auto before = setup.combatants()[0U];
        const auto before_roles = ranger.roles;
        OL_CHECK(!setup.finish_poison_action(0U));
        OL_CHECK(setup.combatants()[0U] == before);
        OL_CHECK(ranger.roles == before_roles);
    }
    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(data.definition()[7U] > 0);
        const auto role_id = static_cast<std::size_t>(setup.combatants()[0U].words[combatant_word::role_id]);
        ranger.roles[role_id].hp = 1;
        setup.combatants()[0U].reward_experience = std::numeric_limits<std::int64_t>::max();
        const auto before_roles = ranger.roles;
        const auto before = setup.combatants()[0U];
        OL_CHECK(!setup.prepare_battle_settlement(BattleOutcome::victory).has_value());
        OL_CHECK(ranger.roles == before_roles);
        OL_CHECK(setup.combatants()[0U] == before);
    }
}

void run_post_battle_progression_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    using namespace openlegend::model;
    run_scaled_experience_tests(data_root);

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        auto& role = ranger.roles[0U];
        role.set_word(role_word::level, 1);
        role.set_word(role_word::experience, 150);
        role.set_word(role_word::increased_life, 2);
        role.set_word(role_word::iq, 90);
        role.set_word(role_word::maximum_hp, 100);
        role.set_word(role_word::maximum_mp, 80);
        role.set_word(role_word::attack, 30);
        role.set_word(role_word::speed, 30);
        role.set_word(role_word::defence, 30);
        role.set_word(role_word::medicine, 21);
        role.set_word(role_word::use_poison, 20);
        role.set_word(role_word::detoxification, 22);
        role.set_word(role_word::fist, 23);
        role.set_word(role_word::sword, 24);
        role.set_word(role_word::knife, 25);
        role.set_word(role_word::hidden_weapon, 26);
        openlegend::random::LegacyRandom random{1U};
        const auto level_up = setup.apply_battle_level_up(0U, false, random);
        OL_CHECK(level_up.has_value());
        OL_CHECK(level_up->changed);
        OL_CHECK(level_up->old_level == 1);
        OL_CHECK(level_up->new_level == 3);
        OL_CHECK(level_up->levels_gained == 2);
        OL_CHECK(level_up->growth_roll == 3);
        OL_CHECK(level_up->maximum_hp == 118);
        OL_CHECK(level_up->maximum_mp == 128);
        OL_CHECK(level_up->message_required);
        OL_CHECK(level_up->present_required);
        OL_CHECK(level_up->wait_for_input);
        OL_CHECK(role.word(role_word::hp) == 118);
        OL_CHECK(role.word(role_word::mp) == 128);
        OL_CHECK(role.word(role_word::hurt) == 0);
        OL_CHECK(role.word(role_word::poison) == 0);
        OL_CHECK(role.word(role_word::physical_power) == 100);
        OL_CHECK(role.word(role_word::attack) == 36);
        OL_CHECK(role.word(role_word::speed) == 36);
        OL_CHECK(role.word(role_word::defence) == 36);
        OL_CHECK(role.word(role_word::medicine) == 21);
        OL_CHECK(role.word(role_word::use_poison) == 20);
        OL_CHECK(role.word(role_word::detoxification) == 23);
        OL_CHECK(role.word(role_word::fist) == 24);
        OL_CHECK(role.word(role_word::sword) == 26);
        OL_CHECK(role.word(role_word::knife) == 25);
        OL_CHECK(role.word(role_word::hidden_weapon) == 26);
        OL_CHECK(random.state() == 2'633'739'833U);

        auto& practice_item = ranger.items[5U];
        role.set_word(role_word::practice_item, 5);
        role.set_word(role_word::iq, 60);
        role.set_word(role_word::item_experience, 60);
        role.set_word(role_word::maximum_hp, 100);
        role.set_word(role_word::maximum_mp, 80);
        role.set_word(role_word::attack, 30);
        role.set_word(role_word::morality, 50);
        role.set_word(role_word::attack_twice, 0);
        role.set_word(role_word::attack_with_poison, 0);
        role.set_word(role_word::magic_id_begin, 2);
        role.set_word(role_word::magic_level_begin, 199);
        practice_item.set_word(item_word::magic_id, 2);
        practice_item.set_word(item_word::need_experience, 10);
        practice_item.set_word(item_word::add_maximum_hp, 10);
        practice_item.set_word(item_word::add_maximum_mp, 20);
        practice_item.set_word(item_word::add_attack, 80);
        practice_item.set_word(item_word::add_morality, -100);
        practice_item.set_word(item_word::add_attack_twice, 1);
        practice_item.set_word(item_word::add_attack_with_poison, 5);
        const auto practice = setup.apply_battle_practice(0U, false);
        OL_CHECK(practice.has_value());
        OL_CHECK(practice->practiced);
        OL_CHECK(practice->required_experience == 60);
        OL_CHECK(practice->magic_slot == 0);
        OL_CHECK(practice->increased_magic_level);
        OL_CHECK(practice->practice_message_required);
        OL_CHECK(practice->magic_message_required);
        OL_CHECK(role.word(role_word::item_experience) == 0);
        OL_CHECK(role.word(role_word::maximum_hp) == 110);
        OL_CHECK(role.word(role_word::maximum_mp) == 100);
        OL_CHECK(role.word(role_word::attack) == 110);
        OL_CHECK(role.word(role_word::morality) == 0);
        OL_CHECK(role.word(role_word::attack_twice) == 1);
        OL_CHECK(role.word(role_word::attack_with_poison) == 5);
        OL_CHECK(role.word(role_word::magic_level_begin) == 299);

        role.set_word(role_word::make_item_experience, 30);
        practice_item.set_word(item_word::need_make_item_experience, 10);
        practice_item.set_word(item_word::need_material, 10);
        practice_item.set_word(item_word::make_item_begin, 20);
        practice_item.set_word(item_word::make_item_count_begin, 2);
        for (std::size_t recipe = 1U; recipe < item_word::make_item_count; ++recipe) {
            practice_item.set_word(item_word::make_item_begin + recipe, -1);
        }
        ranger.header.set_inventory(0U, ItemId{10}, 3);
        ranger.header.set_inventory(1U, ItemId{20}, 4);
        ranger.header.set_inventory(2U, ItemId{-1}, 0);
        openlegend::random::LegacyRandom craft_random{1U};
        const auto craft = setup.apply_battle_crafting(0U, false, craft_random);
        OL_CHECK(craft.has_value());
        OL_CHECK(craft->recipe_available);
        OL_CHECK(craft->recipe_slot == 0);
        OL_CHECK(craft->product_item_id == 20);
        OL_CHECK(craft->product_count_added == 2);
        OL_CHECK(craft->material_count_removed == 2);
        OL_CHECK(craft->message_required);
        OL_CHECK(craft->crafted);
        OL_CHECK(!craft->created_inventory_slot);
        OL_CHECK(ranger.header.inventory_count(0U) == 1);
        OL_CHECK(ranger.header.inventory_count(1U) == 6);
        OL_CHECK(role.word(role_word::make_item_experience) == 0);
        OL_CHECK(craft_random.state() == 4'182'499'122U);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        auto& role = ranger.roles[0U];
        const auto reset_level_role = [&role](const std::int16_t iq) {
            role = decode_legacy_role(RoleRecord{}).value();
            role.set_word(role_word::level, 1);
            role.set_word(role_word::experience, 50);
            role.set_word(role_word::increased_life, 2);
            role.set_word(role_word::iq, iq);
            role.set_word(role_word::hp, 10);
            role.set_word(role_word::maximum_hp, 100);
            role.set_word(role_word::hurt, 9);
            role.set_word(role_word::poison, 8);
            role.set_word(role_word::physical_power, 7);
            role.set_word(role_word::mp, 6);
            role.set_word(role_word::maximum_mp, 80);
            role.set_word(role_word::attack, 30);
            role.set_word(role_word::speed, 30);
            role.set_word(role_word::defence, 30);
            role.set_word(role_word::medicine, 20);
            role.set_word(role_word::use_poison, 20);
            role.set_word(role_word::detoxification, 20);
            role.set_word(role_word::anti_poison, 77);
            role.set_word(role_word::fist, 20);
            role.set_word(role_word::sword, 20);
            role.set_word(role_word::knife, 20);
            role.set_word(role_word::unusual, 66);
            role.set_word(role_word::hidden_weapon, 20);
        };

        reset_level_role(90);
        role.set_word(role_word::experience, 49);
        openlegend::random::LegacyRandom no_upgrade_random{0x12345678U};
        const auto no_upgrade = setup.apply_battle_level_up(
            0U, false, no_upgrade_random);
        OL_CHECK(no_upgrade.has_value());
        OL_CHECK(!no_upgrade->changed);
        OL_CHECK(no_upgrade->old_level == 1);
        OL_CHECK(no_upgrade->new_level == 1);
        OL_CHECK(no_upgrade_random.state() == 0x12345678U);
        OL_CHECK(role.word(role_word::maximum_hp) == 100);
        OL_CHECK(role.word(role_word::hurt) == 9);

        reset_level_role(-32768);
        role.set_word(role_word::level, 0);
        role.set_word(role_word::experience, 0);
        openlegend::random::LegacyRandom zero_level_random{2U};
        const auto zero_level = setup.apply_battle_level_up(
            0U, false, zero_level_random);
        OL_CHECK(zero_level.has_value());
        OL_CHECK(zero_level->changed);
        OL_CHECK(zero_level->new_level == 1);
        OL_CHECK(zero_level->growth_roll == 1);
        OL_CHECK(role.word(role_word::maximum_hp) == 112);
        OL_CHECK(role.word(role_word::maximum_mp) == 112);
        OL_CHECK(zero_level_random.state() == 2'818'548'041U);

        reset_level_role(29);
        role.set_word(role_word::level, 29);
        role.set_word(role_word::experience, 52'000);
        openlegend::random::LegacyRandom maximum_level_random{3U};
        const auto maximum_level = setup.apply_battle_level_up(
            0U, false, maximum_level_random);
        OL_CHECK(maximum_level.has_value());
        OL_CHECK(maximum_level->new_level == 30);
        OL_CHECK(maximum_level->growth_roll == 2);
        OL_CHECK(role.word(role_word::maximum_hp) == 106);
        OL_CHECK(role.word(role_word::maximum_mp) == 108);
        OL_CHECK(maximum_level_random.state() == 679'304'702U);

        struct IqBoundary {
            std::int16_t iq{};
            std::int16_t growth_roll{};
        };
        for (const auto boundary : std::array<IqBoundary, 8>{
                 IqBoundary{29, 1}, IqBoundary{30, 3}, IqBoundary{49, 3},
                 IqBoundary{50, 3}, IqBoundary{69, 3}, IqBoundary{70, 4},
                 IqBoundary{89, 4}, IqBoundary{90, 3},
             }) {
            reset_level_role(boundary.iq);
            openlegend::random::LegacyRandom boundary_random{1U};
            const auto level_up = setup.apply_battle_level_up(
                0U, false, boundary_random);
            OL_CHECK(level_up.has_value());
            OL_CHECK(level_up->changed);
            OL_CHECK(level_up->growth_roll == boundary.growth_roll);
            OL_CHECK(boundary_random.state() == 662'824'084U);
        }

        reset_level_role(90);
        role.set_word(role_word::medicine, 21);
        role.set_word(role_word::use_poison, 21);
        role.set_word(role_word::detoxification, 21);
        role.set_word(role_word::fist, 21);
        role.set_word(role_word::sword, 21);
        role.set_word(role_word::knife, 21);
        openlegend::random::LegacyRandom skill_random{1U};
        const auto skill_growth = setup.apply_battle_level_up(
            0U, false, skill_random);
        OL_CHECK(skill_growth.has_value());
        OL_CHECK(role.word(role_word::medicine) == 21);
        OL_CHECK(role.word(role_word::use_poison) == 22);
        OL_CHECK(role.word(role_word::detoxification) == 22);
        OL_CHECK(role.word(role_word::fist) == 23);
        OL_CHECK(role.word(role_word::sword) == 21);
        OL_CHECK(role.word(role_word::knife) == 21);
        OL_CHECK(role.word(role_word::hidden_weapon) == 20);
        OL_CHECK(skill_random.state() == 3'210'001'534U);

        reset_level_role(90);
        role.set_word(role_word::increased_life, 10);
        role.set_word(role_word::maximum_hp, 32767);
        role.set_word(role_word::maximum_mp, 32767);
        role.set_word(role_word::attack, 100);
        role.set_word(role_word::speed, 32767);
        role.set_word(role_word::defence, 32768);
        role.set_word(role_word::use_poison, 21);
        role.set_word(role_word::detoxification, 100);
        role.set_word(role_word::fist, 32767);
        role.set_word(role_word::sword, 0);
        role.set_word(role_word::knife, 21);
        role.set_word(role_word::hidden_weapon, 100);
        openlegend::random::LegacyRandom wrapping_random{0xFFFFFFFFU};
        const auto wrapping = setup.apply_battle_level_up(
            0U, false, wrapping_random);
        OL_CHECK(wrapping.has_value());
        OL_CHECK(wrapping->growth_roll == 6);
        OL_CHECK(role.word(role_word::maximum_hp) == 32803);
        OL_CHECK(role.word(role_word::maximum_mp) == 32779);
        OL_CHECK(role.word(role_word::attack) == 106);
        OL_CHECK(role.word(role_word::speed) == 100);
        OL_CHECK(role.word(role_word::defence) == 32774);
        OL_CHECK(role.word(role_word::medicine) == 20);
        OL_CHECK(role.word(role_word::use_poison) == 22);
        OL_CHECK(role.word(role_word::detoxification) == 100);
        OL_CHECK(role.word(role_word::fist) == 100);
        OL_CHECK(role.word(role_word::sword) == 0);
        OL_CHECK(role.word(role_word::knife) == 23);
        OL_CHECK(role.word(role_word::hidden_weapon) == 102);
        OL_CHECK(role.word(role_word::anti_poison) == 77);
        OL_CHECK(role.word(role_word::unusual) == 66);
        OL_CHECK(wrapping_random.state() == 2'742'554'614U);

        for (const std::int64_t target_level : {31, 60, 120, 200}) {
            reset_level_role(90);
            role.level = 30;
            const auto required = level_experience_requirement(
                data.experience_thresholds(), target_level);
            OL_CHECK(required.has_value());
            if (!required.has_value()) {
                continue;
            }
            role.experience = *required;
            role.maximum_hp = 5'000'000'000;
            role.maximum_mp = 6'000'000'000;
            openlegend::random::LegacyRandom wide_random{1U};
            const auto result = setup.apply_battle_level_up(0U, false, wide_random);
            OL_CHECK(result.has_value());
            OL_CHECK(result->changed);
            OL_CHECK(result->new_level == target_level);
            OL_CHECK(role.level == target_level);
            OL_CHECK(role.maximum_hp == 5'000'000'000 + 9 * (target_level - 30));
            OL_CHECK(role.maximum_mp == 6'000'000'000 + 24 * (target_level - 30));
            OL_CHECK(role.hp == role.maximum_hp);
            OL_CHECK(role.mp == role.maximum_mp);
            OL_CHECK(wide_random.state() == 662'824'084U);
        }
        for (const auto field : {&RoleState::maximum_hp, &RoleState::attack}) {
            reset_level_role(90);
            role.*field = std::numeric_limits<std::int64_t>::max();
            BattleSetup overflow_setup{data, ranger};
            const auto before = role;
            openlegend::random::LegacyRandom overflow_random{1U};
            OL_CHECK(!overflow_setup.apply_battle_level_up(0U, false, overflow_random).has_value());
            OL_CHECK(role == before);
            OL_CHECK(overflow_random.state() == 1U);
        }

        reset_level_role(90);
        role.set_word(role_word::experience, 150);
        openlegend::random::LegacyRandom suppressed_random{7U};
        const auto suppressed = setup.apply_battle_level_up(
            0U, true, suppressed_random);
        OL_CHECK(suppressed.has_value());
        OL_CHECK(suppressed->changed);
        OL_CHECK(suppressed->new_level == 3);
        OL_CHECK(!suppressed->message_required);
        OL_CHECK(!suppressed->present_required);
        OL_CHECK(!suppressed->wait_for_input);
        OL_CHECK(suppressed_random.state() == 712'265'938U);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 2};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        for (std::size_t step = 0U; step < setup.party_prefix_length(); ++step) {
            OL_CHECK(setup.apply(PartySelectionAction::next) ==
                     PartySelectionResult::changed);
        }
        OL_CHECK(setup.apply(PartySelectionAction::activate) ==
                 PartySelectionResult::complete);
        OL_CHECK(setup.combatant_count() >= 3);
        std::optional<std::size_t> first_party;
        std::optional<std::size_t> dead_party;
        std::optional<std::size_t> first_enemy;
        for (std::size_t slot = 0U;
             slot < static_cast<std::size_t>(setup.combatant_count());
             ++slot) {
            auto& words = setup.combatants()[slot].words;
            auto& role = ranger.roles[static_cast<std::size_t>(words[combatant_word::role_id])];
            role.set_word(role_word::level, 30);
            role.set_word(role_word::practice_item, -1);
            role.set_word(role_word::maximum_hp, 100);
            role.set_word(role_word::maximum_mp, 80);
            role.set_word(role_word::experience, 0);
            role.set_word(role_word::item_experience, 0);
            role.set_word(role_word::make_item_experience, 0);
            setup.combatants()[slot].reward_experience = 0;
            if (words[combatant_word::side] == 0) {
                if (!first_party) {
                    first_party = slot;
                    role.set_word(role_word::hp, 100);
                    setup.combatants()[slot].reward_experience = 5;
                } else {
                    if (!dead_party) {
                        dead_party = slot;
                        setup.combatants()[slot].reward_experience = 7;
                    }
                    role.set_word(role_word::hp, 0);
                    role.set_word(role_word::physical_power, 0);
                }
            } else {
                if (!first_enemy) {
                    first_enemy = slot;
                }
                role.set_word(role_word::hp, 1);
                role.set_word(role_word::mp, 1);
                role.set_word(role_word::hurt, 50);
                role.set_word(role_word::poison, 50);
                role.set_word(role_word::physical_power, 1);
            }
        }
        OL_CHECK(first_party.has_value());
        OL_CHECK(dead_party.has_value());
        OL_CHECK(first_enemy.has_value());
        openlegend::random::LegacyRandom random{1U};
        const auto settled = setup.settle_battle(BattleOutcome::victory, false, random);
        OL_CHECK(settled.has_value());
        OL_CHECK(settled->total_experience == data.definition()[7U]);
        OL_CHECK(settled->living_party_count == 1);
        OL_CHECK(settled->shared_experience == data.definition()[7U]);
        OL_CHECK(settled->render_required);
        OL_CHECK(settled->present_required);
        OL_CHECK(settled->wait_for_input);
        OL_CHECK(settled->roles.size() == static_cast<std::size_t>(setup.combatant_count()));
        const auto first_party_role = static_cast<std::size_t>(
            setup.combatants()[*first_party].words[combatant_word::role_id]);
        const auto dead_party_role = static_cast<std::size_t>(
            setup.combatants()[*dead_party].words[combatant_word::role_id]);
        const auto enemy_role = static_cast<std::size_t>(
            setup.combatants()[*first_enemy].words[combatant_word::role_id]);
        OL_CHECK(ranger.roles[first_party_role].word(role_word::experience) ==
                 static_cast<std::int16_t>(data.definition()[7U] + 5));
        OL_CHECK(ranger.roles[dead_party_role].word(role_word::experience) == 7);
        OL_CHECK(ranger.roles[dead_party_role].word(role_word::hp) == 20);
        OL_CHECK(ranger.roles[dead_party_role].word(role_word::physical_power) == 10);
        OL_CHECK(ranger.roles[enemy_role].word(role_word::hp) == 100);
        OL_CHECK(ranger.roles[enemy_role].word(role_word::mp) == 80);
        OL_CHECK(ranger.roles[enemy_role].word(role_word::hurt) == 0);
        OL_CHECK(ranger.roles[enemy_role].word(role_word::poison) == 0);
        OL_CHECK(ranger.roles[enemy_role].word(role_word::physical_power) == 100);
        OL_CHECK(random.state() == 1U);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        OL_CHECK(setup.combatant_count() == 2);
        auto& party = setup.combatants()[0U].words;
        auto& non_enemy = setup.combatants()[1U].words;
        OL_CHECK(party[combatant_word::side] == 0);
        OL_CHECK(non_enemy[combatant_word::side] == 1);
        auto& party_role = ranger.roles[static_cast<std::size_t>(
            party[combatant_word::role_id])];
        auto& non_enemy_role = ranger.roles[static_cast<std::size_t>(
            non_enemy[combatant_word::role_id])];
        party_role.set_word(role_word::hp, 100);
        party_role.set_word(role_word::maximum_hp, 100);
        non_enemy[combatant_word::side] = -1;
        non_enemy_role.set_word(role_word::hp, 11);
        non_enemy_role.set_word(role_word::maximum_hp, 200);
        non_enemy_role.set_word(role_word::mp, 3);
        non_enemy_role.set_word(role_word::maximum_mp, 90);
        non_enemy_role.set_word(role_word::physical_power, 7);
        non_enemy_role.set_word(role_word::hurt, 8);
        non_enemy_role.set_word(role_word::poison, 9);
        setup.combatants()[0U].reward_experience = 5;
        setup.combatants()[1U].reward_experience = 7;
        const auto prepared = setup.prepare_battle_settlement(BattleOutcome::victory);
        OL_CHECK(prepared.has_value());
        OL_CHECK(prepared->living_party_count == 2);
        OL_CHECK(prepared->shared_experience ==
                 static_cast<std::int16_t>(data.definition()[7U] / 2));
        OL_CHECK(setup.combatants()[0U].reward_experience ==
                 static_cast<std::int16_t>(5 + prepared->shared_experience));
        OL_CHECK(setup.combatants()[1U].reward_experience == 7);
        const auto& settled_non_enemy_role = ranger.roles[static_cast<std::size_t>(
            non_enemy[combatant_word::role_id])];
        OL_CHECK(settled_non_enemy_role.word(role_word::hp) == 11);
        OL_CHECK(settled_non_enemy_role.word(role_word::mp) == 3);
        OL_CHECK(settled_non_enemy_role.word(role_word::physical_power) == 7);
        OL_CHECK(settled_non_enemy_role.word(role_word::hurt) == 8);
        OL_CHECK(settled_non_enemy_role.word(role_word::poison) == 9);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        auto& words = setup.combatants()[0U].words;
        auto& role = ranger.roles[static_cast<std::size_t>(
            words[combatant_word::role_id])];
        words[combatant_word::side] = 0;
        setup.combatants()[0U].reward_experience = 5'000'000'000;
        role.set_word(role_word::experience, 0);
        role.set_word(role_word::item_experience, 0);
        role.set_word(role_word::make_item_experience, 0);
        auto applied = setup.apply_post_battle_experience(
            0U, BattleOutcome::defeat, false);
        OL_CHECK(applied.has_value());
        OL_CHECK(applied->experience_gained == 5'000'000'000);
        OL_CHECK(!applied->experience_message_required);
        OL_CHECK(role.experience == 65'535);
        OL_CHECK(role.item_experience == 65'535);
        OL_CHECK(role.make_item_experience == 65'535);

        setup.combatants()[0U].reward_experience = 1'000;
        role.set_word(role_word::experience, 65'000);
        role.set_word(role_word::item_experience, 65'000);
        role.set_word(role_word::make_item_experience, 65'000);
        applied = setup.apply_post_battle_experience(
            0U, BattleOutcome::defeat, false);
        OL_CHECK(applied.has_value());
        OL_CHECK(role.experience == 65'535);
        OL_CHECK(role.item_experience == 65'535);
        OL_CHECK(role.make_item_experience == 65'535);

        setup.combatants()[0U].reward_experience = 2'000;
        role.set_word(role_word::experience, 59'000);
        role.set_word(role_word::item_experience, 59'000);
        role.set_word(role_word::make_item_experience, 59'000);
        applied = setup.apply_post_battle_experience(
            0U, BattleOutcome::defeat, true);
        OL_CHECK(applied.has_value());
        OL_CHECK(applied->experience_message_required);
        OL_CHECK(role.experience == 61'000);
        OL_CHECK(role.item_experience == 60'600);
        OL_CHECK(role.make_item_experience == 60'600);

        words[combatant_word::side] = 1;
        setup.combatants()[0U].reward_experience = 9;
        role.set_word(role_word::experience, 0);
        role.set_word(role_word::item_experience, 0);
        role.set_word(role_word::make_item_experience, 0);
        applied = setup.apply_post_battle_experience(
            0U, BattleOutcome::defeat, true);
        OL_CHECK(applied.has_value());
        OL_CHECK(!applied->experience_message_required);
        OL_CHECK(role.unsigned_word(role_word::experience) == 9U);
        OL_CHECK(role.unsigned_word(role_word::item_experience) == 7U);
        OL_CHECK(role.unsigned_word(role_word::make_item_experience) == 7U);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        OL_CHECK(setup.combatant_count() == 2);
        auto& first = setup.combatants()[0U].words;
        auto& second = setup.combatants()[1U].words;
        auto& first_role = ranger.roles[static_cast<std::size_t>(
            first[combatant_word::role_id])];
        auto& second_role = ranger.roles[static_cast<std::size_t>(
            second[combatant_word::role_id])];
        first_role.set_word(role_word::hp, 0);
        first_role.maximum_hp = 100;
        first_role.set_word(role_word::hurt, 20);
        first_role.set_word(role_word::poison, 0);
        first_role.set_word(role_word::physical_power, -1);
        first[combatant_word::occupancy_hidden] = 1;
        second_role.set_word(role_word::hp, 100);
        second_role.set_word(role_word::hurt, 0);
        second_role.set_word(role_word::poison, 20);
        second_role.set_word(role_word::physical_power, 100);
        second[combatant_word::occupancy_hidden] = 0;
        const auto status_damage = setup.apply_round_status_damage();
        OL_CHECK(status_damage.has_value());
        OL_CHECK(status_damage->entries.size() == 2U);
        OL_CHECK(status_damage->entries[0U].hurt_damage == 1);
        OL_CHECK(status_damage->entries[0U].poison_damage == 0);
        OL_CHECK(status_damage->entries[0U].physical_power_floored);
        OL_CHECK(status_damage->entries[0U].hp_floored);
        OL_CHECK(first_role.word(role_word::hp) == 0);
        OL_CHECK(first_role.word(role_word::physical_power) == 1);
        OL_CHECK(status_damage->entries[1U].hurt_damage == 0);
        OL_CHECK(status_damage->entries[1U].poison_damage == 2);
        OL_CHECK(second_role.word(role_word::hp) == 98);

        first[combatant_word::ai_target] = 1;
        first[combatant_word::ai_poison_target] = 1;
        second[combatant_word::occupancy_hidden] = 1;
        const auto cleanup = setup.clear_hidden_ai_targets();
        OL_CHECK(cleanup.has_value());
        OL_CHECK(cleanup->attack_targets_cleared == 1);
        OL_CHECK(cleanup->poison_targets_cleared == 1);
        OL_CHECK(first[combatant_word::ai_target] == -1);
        OL_CHECK(first[combatant_word::ai_poison_target] == -1);
        first[combatant_word::ai_target] = 1;
        second[combatant_word::occupancy_hidden] = 2;
        const auto exact_cleanup = setup.clear_hidden_ai_targets();
        OL_CHECK(exact_cleanup.has_value());
        OL_CHECK(exact_cleanup->attack_targets_cleared == 0);
        OL_CHECK(first[combatant_word::ai_target] == 1);
        first[combatant_word::ai_target] = setup.combatant_count();
        setup.combatants()[static_cast<std::size_t>(setup.combatant_count())]
            .words[combatant_word::occupancy_hidden] = 1;
        const auto inactive_cleanup = setup.clear_hidden_ai_targets();
        OL_CHECK(inactive_cleanup.has_value());
        OL_CHECK(inactive_cleanup->attack_targets_cleared == 1);
        OL_CHECK(first[combatant_word::ai_target] == -1);

        first_role.name = u8"AB";
        first_role.set_word(role_word::head_id, 123);
        first_role.set_word(role_word::physical_power, 77);
        first_role.set_word(role_word::hp, 55);
        first_role.set_word(role_word::maximum_hp, 100);
        first_role.set_word(role_word::hurt, 34);
        first_role.set_word(role_word::poison, 50);
        first_role.set_word(role_word::mp_type, 3);
        first_role.set_word(role_word::mp, 22);
        first_role.set_word(role_word::maximum_mp, 80);
        const auto party_panel = setup.status_panel_plan(0U);
        OL_CHECK(party_panel.has_value());
        OL_CHECK(party_panel->side_offset == 0);
        OL_CHECK(party_panel->panel_x == 220);
        OL_CHECK(party_panel->portrait_x == 242);
        OL_CHECK(party_panel->portrait_id == 123);
        OL_CHECK(party_panel->name_x == 262);
        OL_CHECK(party_panel->hurt_color.legacy_packed() == 3'600);
        OL_CHECK(party_panel->poison_color.legacy_packed() == 13'623);
        OL_CHECK(party_panel->mp_color.legacy_packed() == 13'623);
        OL_CHECK(party_panel->render_required);
        const auto enemy_panel = setup.status_panel_plan(1U);
        OL_CHECK(enemy_panel.has_value());
        OL_CHECK(enemy_panel->side_offset == 220);
        OL_CHECK(enemy_panel->panel_x == 0);
        OL_CHECK(enemy_panel->portrait_x == 22);
    }
}

void run_battle_status_panel_review_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    using namespace openlegend::model;

    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    OL_CHECK(setup.combatant_count() == 2);
    auto& party_words = setup.combatants()[0U].words;
    auto& enemy_words = setup.combatants()[1U].words;
    auto& party_role = ranger.roles[static_cast<std::size_t>(
        party_words[combatant_word::role_id])];
    auto& enemy_role = ranger.roles[static_cast<std::size_t>(
        enemy_words[combatant_word::role_id])];

    for (const auto [side, expected] : std::array<std::pair<std::int16_t, std::int16_t>, 5>{
             std::pair<std::int16_t, std::int16_t>{-32'768, 220},
             {-1, 220},
             {0, 0},
             {1, 220},
             {32'767, 220}}) {
        party_words[combatant_word::side] = side;
        const auto plan = setup.status_panel_plan(0U);
        OL_CHECK(plan.has_value());
        OL_CHECK(plan->side_offset == expected);
        OL_CHECK(plan->panel_x == 220 - expected);
        OL_CHECK(plan->portrait_x == 242 - expected);
    }
    party_words[combatant_word::side] = 0;

    const auto set_name = [](RoleState& role, const std::array<std::uint8_t, 10>& name) {
        const auto end = std::find(name.begin(), name.end(), 0U);
        role.name = openlegend::text::decode_big5(openlegend::text::Big5TextView{
            std::span<const std::uint8_t>{name.begin(), end}}).value();
    };
    for (std::size_t null_index = 1U; null_index <= 8U; ++null_index) {
        std::array<std::uint8_t, 10> name{
            'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'};
        name[null_index] = 0U;
        set_name(party_role, name);
        const auto plan = setup.status_panel_plan(0U);
        OL_CHECK(plan.has_value());
        OL_CHECK(plan->name_x == static_cast<std::int16_t>(270 - 4 * null_index));
    }
    set_name(party_role, {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'});
    auto plan = setup.status_panel_plan(0U);
    OL_CHECK(plan.has_value());
    OL_CHECK(!plan->name_x.has_value());

    party_role.hurt = -32'768;
    OL_CHECK(!setup.status_panel_plan(0U).has_value());
    for (const auto [hurt, expected] : std::array<std::pair<std::int16_t, std::int16_t>, 5>{
             std::pair<std::int16_t, std::int16_t>{33, 1'797},
             {34, 3'600},
             {66, 3'600},
             {67, 5'142},
             {32'767, 5'142}}) {
        party_role.set_word(role_word::hurt, hurt);
        plan = setup.status_panel_plan(0U);
        OL_CHECK(plan.has_value());
        OL_CHECK(plan->hurt_color.legacy_packed() == expected);
    }
    for (const auto [poison, expected] : std::array<std::pair<std::int16_t, std::int16_t>, 6>{
             std::pair<std::int16_t, std::int16_t>{-32'768, 12'338},
             {0, 8'993},
             {1, 12'338},
             {49, 12'338},
             {50, 13'623},
             {32'767, 13'623}}) {
        party_role.set_word(role_word::poison, poison);
        plan = setup.status_panel_plan(0U);
        OL_CHECK(plan.has_value());
        OL_CHECK(plan->poison_color.legacy_packed() == expected);
    }
    party_role.set_word(role_word::poison, -1);
    for (const auto [mp_type, expected] : std::array<std::pair<std::int16_t, std::int16_t>, 6>{
             std::pair<std::int16_t, std::int16_t>{-32'768, 12'338},
             {0, 20'558},
             {1, 1'797},
             {2, 26'211},
             {3, 12'338},
             {32'767, 12'338}}) {
        party_role.set_word(role_word::mp_type, mp_type);
        plan = setup.status_panel_plan(0U);
        OL_CHECK(plan.has_value());
        OL_CHECK(plan->mp_color.legacy_packed() == expected);
    }

    const auto original_party_role = party_words[combatant_word::role_id];
    party_words[combatant_word::role_id] = -1;
    OL_CHECK(!setup.status_panel_plan(0U).has_value());
    party_words[combatant_word::role_id] = 32'767;
    OL_CHECK(!setup.status_panel_plan(0U).has_value());
    party_words[combatant_word::role_id] = original_party_role;
    OL_CHECK(!setup.status_panel_plan(
        static_cast<std::size_t>(setup.combatant_count())).has_value());

    BattleRenderer renderer{data_root, data.battlefield_id()};
    OL_CHECK(renderer.load_battle_assets());
    const auto fill_pattern = [](openlegend::render::IndexedFramebuffer& framebuffer) {
        auto pixels = framebuffer.pixels();
        for (std::size_t index = 0U; index < pixels.size(); ++index) {
            pixels[index] = static_cast<std::uint8_t>(index % 251U);
        }
    };

    set_name(party_role, {'A', 'B', 0, 'X', 'X', 'X', 'X', 'X', 'X', 'X'});
    party_words[combatant_word::side] = 0;
    party_role.set_word(role_word::head_id, 1);
    party_role.set_word(role_word::physical_power, 77);
    party_role.set_word(role_word::hp, 55);
    party_role.set_word(role_word::maximum_hp, 100);
    party_role.set_word(role_word::hurt, 34);
    party_role.set_word(role_word::poison, 50);
    party_role.set_word(role_word::mp_type, 3);
    party_role.set_word(role_word::mp, 22);
    party_role.set_word(role_word::maximum_mp, 80);
    plan = setup.status_panel_plan(0U);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->name_x == 262);
    OL_CHECK(plan->mp_color == plan->poison_color);
    openlegend::render::IndexedFramebuffer party_framebuffer;
    fill_pattern(party_framebuffer);
    OL_CHECK(renderer.render_status_panel(*plan, party_framebuffer));
    OL_CHECK(fnv1a_bytes(party_framebuffer.pixels()) == 0xcf0f77700cd1e7a1ULL);

    set_name(enemy_role, {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 0, 'X'});
    enemy_words[combatant_word::side] = -1;
    enemy_role.set_word(role_word::head_id, 2);
    enemy_role.set_word(role_word::physical_power, -32'768);
    enemy_role.set_word(role_word::hp, 32'767);
    enemy_role.set_word(role_word::maximum_hp, -1);
    enemy_role.set_word(role_word::hurt, 67);
    enemy_role.set_word(role_word::poison, -1);
    enemy_role.set_word(role_word::mp_type, -1);
    enemy_role.set_word(role_word::mp, -1'234);
    enemy_role.set_word(role_word::maximum_mp, 32'767);
    const auto enemy_plan = setup.status_panel_plan(1U);
    OL_CHECK(enemy_plan.has_value());
    OL_CHECK(enemy_plan->name_x == 18);
    OL_CHECK(enemy_plan->hurt_color.legacy_packed() == 5'142);
    OL_CHECK(enemy_plan->poison_color.legacy_packed() == 12'338);
    OL_CHECK(enemy_plan->mp_color.legacy_packed() == 12'338);
    OL_CHECK(enemy_plan->physical_power == -32'768);
    OL_CHECK(enemy_plan->hp == 32'767);
    OL_CHECK(enemy_plan->maximum_hp == -1);
    OL_CHECK(enemy_plan->mp == -1'234);
    OL_CHECK(enemy_plan->maximum_mp == 32'767);
    openlegend::render::IndexedFramebuffer enemy_framebuffer;
    enemy_framebuffer.clear(0);
    OL_CHECK(renderer.render_status_panel(*enemy_plan, enemy_framebuffer));
    const auto ascii = data_root.read("FONT3.E16");
    const auto big5 = data_root.read("FONT3.C16");
    OL_CHECK(ascii);
    OL_CHECK(big5);
    openlegend::render::Big5GlyphCache glyph_cache{big5.bytes};
    const auto check_number = [&](const openlegend::render::IndexedFramebuffer& actual,
                                  const int panel_x, const int value_x, const int value_y,
                                  const std::u8string_view value,
                                  const openlegend::render::TextColors colors,
                                  const std::optional<openlegend::render::TextColors> slash) {
        openlegend::render::IndexedFramebuffer expected;
        expected.clear(actual.pixels()[static_cast<std::size_t>(value_y * 320 + panel_x + 3)]);
        if (slash.has_value()) {
            OL_CHECK(openlegend::render::draw_text_utf8(
                expected, value_x - 8, value_y, u8"/", ascii.bytes, glyph_cache, *slash));
        }
        OL_CHECK(openlegend::render::draw_text_utf8(
            expected, value_x, value_y, value, ascii.bytes, glyph_cache, colors));
        if (value_y == 101) {
            OL_CHECK(openlegend::render::draw_text_utf8(
                expected, value_x + 8 * static_cast<int>(value.size()), value_y,
                u8"/", ascii.bytes, glyph_cache, openlegend::render::legacy_color::text::selected));
        }
        const auto start_x = slash.has_value() ? value_x - 8 : value_x;
        const auto end_x = value_x + 8 * static_cast<int>(value.size()) + 1;
        for (int pixel_y = value_y; pixel_y < value_y + 16; ++pixel_y) {
            for (int pixel_x = start_x; pixel_x < end_x; ++pixel_x) {
                const auto index = static_cast<std::size_t>(pixel_y * 320 + pixel_x);
                OL_CHECK(actual.pixels()[index] == expected.pixels()[index]);
            }
        }
    };
    namespace text_colors = openlegend::render::legacy_color::text;
    check_number(enemy_framebuffer, 0, 42, 101, u8"-32768", text_colors::notice, std::nullopt);
    check_number(enemy_framebuffer, 0, 42, 118, u8"32767", enemy_plan->hurt_color, std::nullopt);
    check_number(enemy_framebuffer, 0, 42, 135, u8" -1", enemy_plan->poison_color, text_colors::selected);
    check_number(enemy_framebuffer, 0, 42, 152, u8"-1234", enemy_plan->mp_color, std::nullopt);
    check_number(enemy_framebuffer, 0, 42, 169, u8"32767", enemy_plan->mp_color, enemy_plan->mp_color);
    struct WidePanelCase {
        std::int64_t current;
        std::int64_t maximum;
        std::u8string_view current_text;
        std::u8string_view maximum_text;
        int width;
    };
    for (const auto& example : std::array{
             WidePanelCase{1000, 1001, u8"1000", u8"1001", 103},
             WidePanelCase{4'000'000'000'000, 5'000'000'000'000,
                           u8"4000000000000", u8"5000000000000", 151},
             WidePanelCase{std::numeric_limits<std::int64_t>::max() - 1,
                           std::numeric_limits<std::int64_t>::max(),
                           u8"9223372036854775806", u8"9223372036854775807", 199},
             WidePanelCase{std::numeric_limits<std::int64_t>::min(),
                           std::numeric_limits<std::int64_t>::max(),
                           u8"-9223372036854775808", u8"9223372036854775807", 207}}) {
        for (const auto side : {0, 1}) {
            party_words[combatant_word::side] = static_cast<std::int16_t>(side);
            party_role.physical_power = 77;
            party_role.hp = example.current;
            party_role.maximum_hp = example.maximum;
            party_role.mp = example.current;
            party_role.maximum_mp = example.maximum;
            const auto wide_plan = setup.status_panel_plan(0U);
            OL_CHECK(wide_plan.has_value());
            openlegend::render::IndexedFramebuffer wide_framebuffer;
            wide_framebuffer.clear(0);
            OL_CHECK(renderer.render_status_panel(*wide_plan, wide_framebuffer));
            const auto panel_x = side == 0 ? 320 - example.width : 0;
            const auto value_x = panel_x + 42;
            check_number(wide_framebuffer, panel_x, value_x, 118, example.current_text,
                         wide_plan->hurt_color, std::nullopt);
            check_number(wide_framebuffer, panel_x, value_x, 135, example.maximum_text,
                         wide_plan->poison_color, text_colors::selected);
            check_number(wide_framebuffer, panel_x, value_x, 152, example.current_text,
                         wide_plan->mp_color, std::nullopt);
            check_number(wide_framebuffer, panel_x, value_x, 169, example.maximum_text,
                         wide_plan->mp_color, wide_plan->mp_color);
        }
    }
}

void run_battle_practice_review_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    using namespace openlegend::model;

    BattleData data{data_root, 4};
    OL_CHECK(data.valid());
    const auto configure = [](openlegend::model::RuntimeRangerState& ranger) {
        auto& role = ranger.roles[0U];
        auto& item = ranger.items[5U];
        role.set_word(role_word::practice_item, 5);
        role.set_word(role_word::iq, 60);
        role.set_word(role_word::item_experience, 60);
        role.set_word(role_word::maximum_hp, 100);
        role.set_word(role_word::mp_type, 0);
        role.set_word(role_word::maximum_mp, 80);
        for (std::size_t offset = 0U;
             offset <= item_word::add_morality - item_word::add_attack;
             ++offset) {
            role.set_word(role_word::attack + offset, 50);
            item.set_word(item_word::add_attack + offset, 0);
        }
        role.set_word(role_word::attack, 30);
        role.set_word(role_word::morality, 50);
        role.set_word(role_word::attack_twice, 0);
        role.set_word(role_word::attack_with_poison, 0);
        for (std::size_t slot = 0U; slot < role_word::magic_count; ++slot) {
            role.set_word(role_word::magic_id_begin + slot, -1);
            role.set_word(role_word::magic_level_begin + slot, 0);
        }
        role.set_word(role_word::magic_id_begin, 2);
        role.set_word(role_word::magic_level_begin, 199);
        item.set_word(item_word::magic_id, 2);
        item.set_word(item_word::need_experience, 10);
        item.set_word(item_word::add_maximum_hp, 10);
        item.set_word(item_word::change_mp_type, 0);
        item.set_word(item_word::add_maximum_mp, 20);
        item.set_word(item_word::add_attack, 80);
        item.set_word(item_word::add_morality, -100);
        item.set_word(item_word::add_attack_twice, 1);
        item.set_word(item_word::add_attack_with_poison, 5);
    };

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        auto& role = ranger.roles[0U];
        ranger.items[5U].set_word(item_word::magic_id, -1);
        OL_CHECK(encode_legacy_role(role).has_value());
        for (std::size_t completion = 0U; completion < 2U; ++completion) {
            role.item_experience = 600;
            const auto result = setup.apply_battle_practice(0U, true);
            OL_CHECK(result && result->practiced && result->required_experience == 60);
            OL_CHECK(!role.no_magic_count.contains(5));
            OL_CHECK(role.item_experience == 0);
            OL_CHECK(encode_legacy_role(role).has_value());
        }
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        auto& role = ranger.roles[0U];
        role.set_word(role_word::magic_id_begin + 1U, 2);
        role.set_word(role_word::magic_level_begin + 1U, 899);
        role.set_word(role_word::magic_id_begin + 2U, 2);
        role.set_word(role_word::magic_level_begin + 2U, 898);
        const auto result = setup.apply_battle_practice(0U, false);
        OL_CHECK(result.has_value());
        OL_CHECK(result->practiced);
        OL_CHECK(result->required_experience == 60);
        OL_CHECK(result->magic_slot == 0);
        OL_CHECK(result->increased_magic_slot_count == 3U);
        OL_CHECK(result->increased_magic_slots[0U] == 0);
        OL_CHECK(result->increased_magic_slots[1U] == 1);
        OL_CHECK(result->increased_magic_slots[2U] == 2);
        OL_CHECK(result->increased_magic_level);
        OL_CHECK(result->magic_message_required);
        OL_CHECK(role.word(role_word::magic_level_begin) == 299);
        OL_CHECK(role.word(role_word::magic_level_begin + 1U) == 999);
        OL_CHECK(role.word(role_word::magic_level_begin + 2U) == 998);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        auto& role = ranger.roles[0U];
        auto& item = ranger.items[5U];
        role.set_word(role_word::iq, -32768);
        role.set_word(role_word::item_experience, 65'535);
        role.set_word(role_word::magic_level_begin, 65'535);
        item.set_word(item_word::need_experience, 32767);
        const auto before = role;
        const auto result = setup.apply_battle_practice(0U, false);
        OL_CHECK(!result.has_value());
        OL_CHECK(role == before);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        auto& role = ranger.roles[0U];
        role.set_word(role_word::item_experience, 270);
        role.set_word(role_word::magic_level_begin, 899);
        role.set_word(role_word::magic_id_begin + 1U, -1);
        role.set_word(role_word::magic_level_begin + 1U, 777);
        const auto result = setup.apply_battle_practice(0U, false);
        OL_CHECK(result.has_value());
        OL_CHECK(result->practiced);
        OL_CHECK(result->required_experience == 270);
        OL_CHECK(result->increased_magic_slot_count == 1U);
        OL_CHECK(role.magic_levels[0U] == 999);
        OL_CHECK(!result->learned_magic);
        OL_CHECK(role.word(role_word::magic_id_begin + 1U) == -1);
        OL_CHECK(role.word(role_word::magic_level_begin + 1U) == 777);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        auto& role = ranger.roles[0U];
        role.set_word(role_word::item_experience, 30);
        const std::array<std::int16_t, role_word::magic_count> ids{
            3, -2, 4, 5, 6, 7, 8, 9, 10, 11};
        for (std::size_t slot = 0U; slot < ids.size(); ++slot) {
            role.set_word(role_word::magic_id_begin + slot, ids[slot]);
        }
        role.set_word(role_word::magic_level_begin + 1U, 777);
        const auto result = setup.apply_battle_practice(0U, false);
        OL_CHECK(result.has_value());
        OL_CHECK(result->practiced);
        OL_CHECK(result->required_experience == 30);
        OL_CHECK(result->learned_magic);
        OL_CHECK(result->magic_slot == 1);
        OL_CHECK(role.word(role_word::magic_id_begin + 1U) == 2);
        OL_CHECK(role.word(role_word::magic_level_begin + 1U) == 777);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        auto& role = ranger.roles[0U];
        auto& item = ranger.items[5U];
        role.set_word(role_word::item_experience, 90);
        role.set_word(role_word::magic_id_begin, 0);
        role.set_word(role_word::magic_level_begin, 299);
        item.set_word(item_word::magic_id, 0);
        const auto result = setup.apply_battle_practice(0U, false);
        OL_CHECK(result.has_value());
        OL_CHECK(result->practiced);
        OL_CHECK(result->required_experience == 90);
        OL_CHECK(result->magic_slot == 0);
        OL_CHECK(result->increased_magic_slot_count == 0U);
        OL_CHECK(role.word(role_word::magic_level_begin) == 299);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        auto& role = ranger.roles[0U];
        auto& item = ranger.items[5U];
        role.set_word(role_word::maximum_hp, 32760);
        role.set_word(role_word::maximum_mp, 32760);
        role.set_word(role_word::attack, 32760);
        role.set_word(role_word::speed, 50);
        role.set_word(role_word::defence, 50);
        role.set_word(role_word::attack_twice, 1);
        role.set_word(role_word::attack_with_poison, 99);
        item.set_word(item_word::magic_id, -1);
        item.set_word(item_word::add_maximum_hp, 100);
        item.set_word(item_word::add_maximum_mp, -100);
        item.set_word(item_word::add_attack, 100);
        item.set_word(item_word::add_speed, 50);
        item.set_word(item_word::add_defence, -100);
        item.set_word(item_word::add_attack_twice, 9);
        item.set_word(item_word::add_attack_with_poison, 2);
        const auto result = setup.apply_battle_practice(0U, false);
        OL_CHECK(result.has_value());
        OL_CHECK(result->practiced);
        OL_CHECK(role.word(role_word::maximum_hp) == 32860);
        OL_CHECK(role.word(role_word::maximum_mp) == 32660);
        OL_CHECK(role.word(role_word::attack) == 32860);
        OL_CHECK(role.word(role_word::speed) == 100);
        OL_CHECK(role.word(role_word::defence) == 0);
        OL_CHECK(role.word(role_word::attack_twice) == 1);
        OL_CHECK(role.word(role_word::attack_with_poison) == 101);
        OL_CHECK(!role.no_magic_count.contains(5));
        OL_CHECK(role.word(role_word::item_experience) == 0);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        const auto result = setup.apply_battle_practice(0U, true);
        OL_CHECK(result.has_value());
        OL_CHECK(result->practiced);
        OL_CHECK(!result->practice_message_required);
        OL_CHECK(result->magic_message_required);
        OL_CHECK(result->present_required);
        OL_CHECK(result->wait_for_input);
    }
}

void run_battle_crafting_review_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    using namespace openlegend::model;

    BattleData data{data_root, 4};
    OL_CHECK(data.valid());
    const auto configure = [](openlegend::model::RuntimeRangerState& ranger) {
        auto& role = ranger.roles[0U];
        auto& item = ranger.items[5U];
        role.set_word(role_word::practice_item, 5);
        role.set_word(role_word::iq, 60);
        role.set_word(role_word::make_item_experience, 30);
        item.set_word(item_word::need_make_item_experience, 10);
        item.set_word(item_word::need_material, 10);
        for (std::size_t recipe = 0U; recipe < item_word::make_item_count; ++recipe) {
            item.set_word(item_word::make_item_begin + recipe, -1);
            item.set_word(item_word::make_item_count_begin + recipe, 0);
        }
        item.set_word(item_word::make_item_begin, 20);
        item.set_word(item_word::make_item_count_begin, 2);
        for (std::size_t slot = 0U; slot < kInventoryCount; ++slot) {
            ranger.header.set_inventory(slot, ItemId{-1}, 0);
        }
    };

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        ranger.header.set_inventory(0U, ItemId{10}, 3);
        ranger.header.set_inventory(1U, ItemId{20}, 4);
        openlegend::random::LegacyRandom random{1U};
        const auto prepared = setup.apply_battle_crafting(0U, true, random);
        OL_CHECK(prepared.has_value());
        OL_CHECK(prepared->recipe_available);
        OL_CHECK(prepared->recipe_slot == 0);
        OL_CHECK(!prepared->message_required);
        OL_CHECK(!prepared->crafted);
        OL_CHECK(random.state() == 3'295'386'429U);
        OL_CHECK(ranger.header.inventory_count(0U) == 3);
        OL_CHECK(ranger.header.inventory_count(1U) == 4);
        OL_CHECK(ranger.roles[0U].word(role_word::make_item_experience) == 30);
        const auto committed = setup.commit_battle_crafting(*prepared, random);
        OL_CHECK(committed.has_value());
        OL_CHECK(committed->crafted);
        OL_CHECK(committed->product_count_added == 2);
        OL_CHECK(ranger.header.inventory_count(0U) == 1);
        OL_CHECK(ranger.header.inventory_count(1U) == 6);
        OL_CHECK(ranger.roles[0U].word(role_word::make_item_experience) == 0);
        OL_CHECK(random.state() == 4'182'499'122U);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        ranger.header.set_inventory(0U, ItemId{10}, 1);
        ranger.header.set_inventory(1U, ItemId{10}, 5);
        ranger.header.set_inventory(2U, ItemId{20}, 4);
        openlegend::random::LegacyRandom random{1U};
        const auto result = setup.apply_battle_crafting(0U, false, random);
        OL_CHECK(result.has_value());
        OL_CHECK(!result->recipe_available);
        OL_CHECK(!result->crafted);
        OL_CHECK(random.state() == 1U);
        OL_CHECK(ranger.header.inventory_count(0U) == 1);
        OL_CHECK(ranger.header.inventory_count(1U) == 5);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        ranger.header.set_inventory(0U, ItemId{10}, 3);
        ranger.header.set_inventory(1U, ItemId{-1}, 7);
        openlegend::random::LegacyRandom random{1U};
        const auto result = setup.apply_battle_crafting(0U, false, random);
        OL_CHECK(result.has_value());
        OL_CHECK(result->crafted);
        OL_CHECK(result->created_inventory_slot);
        OL_CHECK(result->product_count_added == 1);
        OL_CHECK(ranger.header.inventory_item(1U).value == 20);
        OL_CHECK(ranger.header.inventory_count(1U) == 8);
        OL_CHECK(ranger.header.inventory_count(0U) == 1);
        OL_CHECK(random.state() == 3'295'386'429U);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        ranger.header.set_inventory(0U, ItemId{10}, 3);
        for (std::size_t slot = 1U; slot < kInventoryCount; ++slot) {
            ranger.header.set_inventory(
                slot,
                ItemId{static_cast<std::int16_t>(1'000 + slot)},
                1);
        }
        openlegend::random::LegacyRandom random{1U};
        const auto result = setup.apply_battle_crafting(0U, false, random);
        OL_CHECK(result.has_value());
        OL_CHECK(result->recipe_available);
        OL_CHECK(result->message_required);
        OL_CHECK(result->inventory_full);
        OL_CHECK(!result->crafted);
        OL_CHECK(ranger.header.inventory_count(0U) == 3);
        OL_CHECK(ranger.roles[0U].word(role_word::make_item_experience) == 30);
        OL_CHECK(random.state() == 3'295'386'429U);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        ranger.header.set_inventory(0U, ItemId{10}, 2);
        ranger.header.set_inventory(1U, ItemId{-1}, 0);
        openlegend::random::LegacyRandom random{1U};
        const auto result = setup.apply_battle_crafting(0U, false, random);
        OL_CHECK(result.has_value());
        OL_CHECK(result->crafted);
        OL_CHECK(result->created_inventory_slot);
        OL_CHECK(ranger.header.inventory_item(0U).value == 20);
        OL_CHECK(ranger.header.inventory_count(0U) == 1);
        OL_CHECK(ranger.header.inventory_item(1U).value == -1);
        OL_CHECK(ranger.roles[0U].word(role_word::make_item_experience) == 0);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        auto& role = ranger.roles[0U];
        auto& item = ranger.items[5U];
        role.set_word(role_word::iq, 32767);
        role.set_word(role_word::make_item_experience, 0);
        item.set_word(item_word::make_item_count_begin, -2);
        ranger.header.set_inventory(0U, ItemId{10}, -1);
        ranger.header.set_inventory(1U, ItemId{20}, 32767);
        openlegend::random::LegacyRandom random{1U};
        const auto before_role = role;
        const auto before_header = ranger.header;
        OL_CHECK(!setup.apply_battle_crafting(0U, false, random).has_value());
        OL_CHECK(role == before_role);
        OL_CHECK(ranger.header == before_header);
        OL_CHECK(random.state() == 1U);
        role.iq = 60;
        role.make_item_experience = 30;
        BattleSetup valid_iq_setup{data, ranger};
        const auto result = valid_iq_setup.apply_battle_crafting(0U, false, random);
        OL_CHECK(result.has_value());
        OL_CHECK(result->required_experience == 30);
        OL_CHECK(result->crafted);
        OL_CHECK(result->material_count_removed == -2);
        OL_CHECK(result->product_count_added == 2);
        OL_CHECK(ranger.header.inventory_count(0U) == 1);
        OL_CHECK(ranger.header.inventory_count(1U) == 32769);
        OL_CHECK(role.word(role_word::make_item_experience) == 0);
        OL_CHECK(random.state() == 4'182'499'122U);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        auto& role = ranger.roles[0U];
        auto& item = ranger.items[5U];
        role.set_word(role_word::make_item_experience, -1);
        item.set_word(item_word::need_make_item_experience, 0);
        ranger.header.set_inventory(0U, ItemId{10}, 3);
        openlegend::random::LegacyRandom random{1U};
        const auto result = setup.apply_battle_crafting(0U, false, random);
        OL_CHECK(result.has_value());
        OL_CHECK(result->required_experience == 0);
        OL_CHECK(!result->recipe_available);
        OL_CHECK(!result->crafted);
        OL_CHECK(role.word(role_word::make_item_experience) == -1);
        OL_CHECK(random.state() == 1U);
    }

    for (const auto product_count : std::array<std::int64_t, 2>{
             5'000'000'000, std::numeric_limits<std::int64_t>::max()}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        configure(ranger);
        ranger.header.set_inventory(0U, ItemId{10}, 6'000'000'000);
        ranger.header.set_inventory(1U, ItemId{20}, product_count);
        openlegend::random::LegacyRandom random{1U};
        const auto before = ranger;
        const auto result = setup.apply_battle_crafting(0U, false, random);
        if (product_count == std::numeric_limits<std::int64_t>::max()) {
            OL_CHECK(!result.has_value());
            OL_CHECK(ranger == before);
            OL_CHECK(random.state() == 1U);
        } else {
            OL_CHECK(result.has_value());
            OL_CHECK(result->crafted);
            OL_CHECK(ranger.header.inventory_count(0U) == 5'999'999'998);
            OL_CHECK(ranger.header.inventory_count(1U) == 5'000'000'002);
            OL_CHECK(random.state() == 4'182'499'122U);
        }
    }
    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        ranger.header.set_inventory(0U, ItemId{10}, 5'000'000'000);
        OL_CHECK(consume_inventory_item_slot(ranger, 0U));
        OL_CHECK(ranger.header.inventory_count(0U) == 4'999'999'999);
        ranger.header.set_inventory(0U, ItemId{10}, std::numeric_limits<std::int64_t>::min());
        const auto before = ranger;
        OL_CHECK(!consume_inventory_item_slot(ranger, 0U));
        OL_CHECK(ranger == before);
    }
}

void run_battle_round_status_damage_review_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    using namespace openlegend::model;

    BattleData data{data_root, 4};
    OL_CHECK(data.valid());

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        auto& first = setup.combatants()[0U].words;
        auto& second = setup.combatants()[1U].words;
        auto& first_role = ranger.roles[static_cast<std::size_t>(
            first[combatant_word::role_id])];
        auto& second_role = ranger.roles[static_cast<std::size_t>(
            second[combatant_word::role_id])];
        first_role.set_word(role_word::hp, 1);
        first_role.maximum_hp = 100;
        first_role.set_word(role_word::hurt, 20);
        first_role.set_word(role_word::poison, 0);
        first_role.set_word(role_word::physical_power, 0);
        first[combatant_word::occupancy_hidden] = -7;
        second_role.set_word(role_word::hp, 100);
        second_role.set_word(role_word::hurt, 0);
        second_role.set_word(role_word::poison, 20);
        second_role.set_word(role_word::physical_power, 100);
        second[combatant_word::occupancy_hidden] = -1;

        const auto result = setup.apply_round_status_damage();
        OL_CHECK(result.has_value());
        OL_CHECK(result->entries.size() == 1U);
        OL_CHECK(result->entries[0U].combatant_slot == 0U);
        OL_CHECK(result->entries[0U].hp_before == 1);
        OL_CHECK(result->entries[0U].hurt_damage == 1);
        OL_CHECK(result->entries[0U].poison_damage == 0);
        OL_CHECK(!result->entries[0U].physical_power_floored);
        OL_CHECK(!result->entries[0U].hp_floored);
        OL_CHECK(result->entries[0U].hp_after == 0);
        OL_CHECK(first_role.word(role_word::hp) == 0);
        OL_CHECK(first_role.word(role_word::physical_power) == 0);
        OL_CHECK(second_role.word(role_word::hp) == 100);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        auto& first = setup.combatants()[0U].words;
        auto& second = setup.combatants()[1U].words;
        auto& first_role = ranger.roles[static_cast<std::size_t>(
            first[combatant_word::role_id])];
        auto& second_role = ranger.roles[static_cast<std::size_t>(
            second[combatant_word::role_id])];
        first_role.set_word(role_word::hp, 0);
        first_role.set_word(role_word::hurt, 0);
        first_role.set_word(role_word::poison, 20);
        first_role.set_word(role_word::physical_power, 100);
        first[combatant_word::occupancy_hidden] = 0;
        second_role.set_word(role_word::hp, 100);
        second_role.set_word(role_word::hurt, 0);
        second_role.set_word(role_word::poison, 20);
        second_role.set_word(role_word::physical_power, 0);
        second[combatant_word::occupancy_hidden] = 0;

        const auto result = setup.apply_round_status_damage();
        OL_CHECK(result.has_value());
        OL_CHECK(result->entries.empty());
        OL_CHECK(first_role.word(role_word::hp) == 0);
        OL_CHECK(second_role.word(role_word::hp) == 100);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        auto& first = setup.combatants()[0U].words;
        auto& second = setup.combatants()[1U].words;
        auto& first_role = ranger.roles[static_cast<std::size_t>(
            first[combatant_word::role_id])];
        auto& second_role = ranger.roles[static_cast<std::size_t>(
            second[combatant_word::role_id])];
        first_role.set_word(role_word::hp, 100);
        first_role.maximum_hp = 100;
        first_role.set_word(role_word::hurt, -20);
        first_role.set_word(role_word::poison, 10);
        first_role.set_word(role_word::physical_power, 1);
        first[combatant_word::occupancy_hidden] = 0;
        second_role.set_word(role_word::hp, 100);
        second_role.maximum_hp = 100;
        second_role.set_word(role_word::hurt, 20);
        second_role.set_word(role_word::poison, 0);
        second_role.set_word(role_word::physical_power, -1);
        second[combatant_word::occupancy_hidden] = 9;

        const auto result = setup.apply_round_status_damage();
        OL_CHECK(result.has_value());
        OL_CHECK(result->entries.size() == 2U);
        OL_CHECK(result->entries[0U].hurt_damage == -1);
        OL_CHECK(result->entries[0U].poison_damage == 1);
        OL_CHECK(result->entries[0U].hp_after == 100);
        OL_CHECK(result->entries[1U].hurt_damage == 1);
        OL_CHECK(result->entries[1U].poison_damage == 0);
        OL_CHECK(result->entries[1U].hp_after == 99);
        OL_CHECK(result->entries[1U].physical_power_floored);
        OL_CHECK(second_role.word(role_word::physical_power) == 1);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        auto& first = setup.combatants()[0U].words;
        auto& second = setup.combatants()[1U].words;
        auto& first_role = ranger.roles[static_cast<std::size_t>(
            first[combatant_word::role_id])];
        auto& second_role = ranger.roles[static_cast<std::size_t>(
            second[combatant_word::role_id])];
        first_role.set_word(role_word::hp, 32768);
        first_role.maximum_hp = 32768;
        first_role.set_word(role_word::hurt, 20);
        first_role.set_word(role_word::poison, 0);
        first_role.set_word(role_word::physical_power, 1);
        first[combatant_word::occupancy_hidden] = -1;
        second_role.set_word(role_word::hp, 1);
        second_role.maximum_hp = 100;
        second_role.set_word(role_word::hurt, 20);
        second_role.set_word(role_word::poison, 10);
        second_role.set_word(role_word::physical_power, 1);
        second[combatant_word::occupancy_hidden] = -1;
        const auto result = setup.apply_round_status_damage();
        OL_CHECK(result.has_value());
        OL_CHECK(result->entries.size() == 2U);
        OL_CHECK(result->entries[0U].hp_before == 32768);
        OL_CHECK(result->entries[0U].hp_after == 32441);
        OL_CHECK(!result->entries[0U].hp_floored);
        OL_CHECK(first_role.word(role_word::hp) == 32441);
        OL_CHECK(result->entries[1U].hp_before == 1);
        OL_CHECK(result->entries[1U].hurt_damage == 1);
        OL_CHECK(result->entries[1U].poison_damage == 1);
        OL_CHECK(result->entries[1U].hp_after == 0);
        OL_CHECK(result->entries[1U].hp_floored);
        OL_CHECK(second_role.word(role_word::hp) == 0);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        auto& first = setup.combatants()[0U].words;
        auto& second = setup.combatants()[1U].words;
        second[combatant_word::role_id] = first[combatant_word::role_id];
        first[combatant_word::occupancy_hidden] = 0;
        second[combatant_word::occupancy_hidden] = 0;
        auto& shared_role = ranger.roles[static_cast<std::size_t>(
            first[combatant_word::role_id])];
        shared_role.set_word(role_word::hp, 2);
        shared_role.maximum_hp = 100;
        shared_role.set_word(role_word::hurt, 20);
        shared_role.set_word(role_word::poison, 0);
        shared_role.set_word(role_word::physical_power, 1);

        const auto result = setup.apply_round_status_damage();
        OL_CHECK(result.has_value());
        OL_CHECK(result->entries.size() == 2U);
        OL_CHECK(result->entries[0U].hp_before == 2);
        OL_CHECK(result->entries[0U].hp_after == 1);
        OL_CHECK(result->entries[1U].hp_before == 1);
        OL_CHECK(result->entries[1U].hp_after == 0);
        OL_CHECK(!result->entries[1U].hp_floored);
        OL_CHECK(shared_role.word(role_word::hp) == 0);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        setup.combatants()[0U].words[combatant_word::role_id] = -1;
        OL_CHECK(!setup.apply_round_status_damage().has_value());
        OL_CHECK(setup.error() == "round-status combatant role is outside ranger records");
    }
    for (const auto maximum_hp : {32LL, 716LL, 5'000'000'000'000LL}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        NewGamePlusConfiguration configuration;
        configuration.enabled = true;
        BattleSetup setup{data, ranger, nullptr, configuration, 2};
        OL_CHECK(setup.valid());
        auto& role = ranger.roles[1U];
        role.maximum_hp = maximum_hp;
        role.hp = maximum_hp == 716 ? 70 : maximum_hp;
        role.poison = 99;
        role.hurt = maximum_hp > 716 ? 99 : 0;
        role.physical_power = 100;
        setup.combatants()[0U].words[combatant_word::occupancy_hidden] = 0;
        ranger.roles[3U].hurt = 0;
        ranger.roles[3U].poison = 0;
        const auto result = setup.apply_round_status_damage();
        OL_CHECK(result.has_value());
        OL_CHECK(result->entries.size() == 1U);
        const auto expected_damage = maximum_hp == 32 ? 9LL
            : maximum_hp == 716 ? 70LL : 495'000'000'000LL;
        const auto expected_hp = maximum_hp == 32 ? 23LL
            : maximum_hp == 716 ? 0LL : 4'257'500'000'000LL;
        OL_CHECK(result->entries[0U].poison_damage == expected_damage);
        OL_CHECK(role.hp == expected_hp);
        OL_CHECK(role.poison == 99);
    }
    for (const auto failure : {0, 1, 2}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        ranger.roles[1U].hp = 100;
        ranger.roles[1U].hurt = 20;
        ranger.roles[1U].poison = 0;
        ranger.roles[1U].physical_power = -1;
        auto& failing_role = ranger.roles[3U];
        failing_role.hp = 100;
        failing_role.hurt = 20;
        failing_role.poison = 99;
        failing_role.maximum_hp = std::numeric_limits<std::int64_t>::max();
        if (failure == 1) failing_role.poison = -1;
        if (failure == 2) {
            failing_role.poison = 0;
            failing_role.hp = std::numeric_limits<std::int64_t>::min();
        }
        const auto before = ranger.roles;
        OL_CHECK(!setup.apply_round_status_damage().has_value());
        OL_CHECK(ranger.roles == before);
    }
}

void run_battle_hidden_target_cleanup_review_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;

    BattleData data{data_root, 4};
    OL_CHECK(data.valid());

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        OL_CHECK(setup.combatant_count() == 2);
        auto& first = setup.combatants()[0U].words;
        auto& second = setup.combatants()[1U].words;
        auto& inactive_source = setup.combatants()[2U].words;
        first[combatant_word::role_id] = -1;
        second[combatant_word::role_id] = -1;
        setup.combatants()[1U].words[combatant_word::occupancy_hidden] = 1;
        setup.combatants()[3U].words[combatant_word::occupancy_hidden] = 2;
        setup.combatants()[4U].words[combatant_word::occupancy_hidden] = -1;
        setup.combatants()[25U].words[combatant_word::occupancy_hidden] = 1;
        first[combatant_word::ai_target] = 1;
        first[combatant_word::ai_poison_target] = 3;
        second[combatant_word::ai_target] = 4;
        second[combatant_word::ai_poison_target] = 25;
        inactive_source[combatant_word::ai_target] = 1;
        inactive_source[combatant_word::ai_poison_target] = 1;

        const auto cleanup = setup.clear_hidden_ai_targets();
        OL_CHECK(cleanup.has_value());
        OL_CHECK(cleanup->attack_targets_cleared == 1);
        OL_CHECK(cleanup->poison_targets_cleared == 1);
        OL_CHECK(first[combatant_word::ai_target] == -1);
        OL_CHECK(first[combatant_word::ai_poison_target] == 3);
        OL_CHECK(second[combatant_word::ai_target] == 4);
        OL_CHECK(second[combatant_word::ai_poison_target] == -1);
        OL_CHECK(inactive_source[combatant_word::ai_target] == 1);
        OL_CHECK(inactive_source[combatant_word::ai_poison_target] == 1);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        auto& first = setup.combatants()[0U].words;
        auto& second = setup.combatants()[1U].words;
        second[combatant_word::occupancy_hidden] = 1;
        first[combatant_word::ai_target] = 1;
        first[combatant_word::ai_poison_target] = 1;
        second[combatant_word::ai_target] = 1;
        second[combatant_word::ai_poison_target] = 1;

        auto cleanup = setup.clear_hidden_ai_targets();
        OL_CHECK(cleanup.has_value());
        OL_CHECK(cleanup->attack_targets_cleared == 2);
        OL_CHECK(cleanup->poison_targets_cleared == 2);
        OL_CHECK(first[combatant_word::ai_target] == -1);
        OL_CHECK(first[combatant_word::ai_poison_target] == -1);
        OL_CHECK(second[combatant_word::ai_target] == -1);
        OL_CHECK(second[combatant_word::ai_poison_target] == -1);

        first[combatant_word::occupancy_hidden] = 1;
        first[combatant_word::ai_target] = 0;
        first[combatant_word::ai_poison_target] = 0;
        cleanup = setup.clear_hidden_ai_targets();
        OL_CHECK(cleanup.has_value());
        OL_CHECK(cleanup->attack_targets_cleared == 1);
        OL_CHECK(cleanup->poison_targets_cleared == 1);
        OL_CHECK(first[combatant_word::ai_target] == -1);
        OL_CHECK(first[combatant_word::ai_poison_target] == -1);

        setup.combatants()[1U].words[combatant_word::occupancy_hidden] = 0;
        setup.combatants()[2U].words[combatant_word::occupancy_hidden] = 2;
        setup.combatants()[3U].words[combatant_word::occupancy_hidden] = -1;
        setup.combatants()[4U].words[combatant_word::occupancy_hidden] = 32'767;
        first[combatant_word::ai_target] = 1;
        first[combatant_word::ai_poison_target] = 2;
        second[combatant_word::ai_target] = 3;
        second[combatant_word::ai_poison_target] = 4;
        cleanup = setup.clear_hidden_ai_targets();
        OL_CHECK(cleanup.has_value());
        OL_CHECK(cleanup->attack_targets_cleared == 0);
        OL_CHECK(cleanup->poison_targets_cleared == 0);
        OL_CHECK(first[combatant_word::ai_target] == 1);
        OL_CHECK(first[combatant_word::ai_poison_target] == 2);
        OL_CHECK(second[combatant_word::ai_target] == 3);
        OL_CHECK(second[combatant_word::ai_poison_target] == 4);

        first[combatant_word::ai_target] = -1;
        first[combatant_word::ai_poison_target] = -2;
        second[combatant_word::ai_target] = 26;
        second[combatant_word::ai_poison_target] = 32'767;
        cleanup = setup.clear_hidden_ai_targets();
        OL_CHECK(cleanup.has_value());
        OL_CHECK(cleanup->attack_targets_cleared == 0);
        OL_CHECK(cleanup->poison_targets_cleared == 0);
        OL_CHECK(first[combatant_word::ai_target] == -1);
        OL_CHECK(first[combatant_word::ai_poison_target] == -2);
        OL_CHECK(second[combatant_word::ai_target] == 26);
        OL_CHECK(second[combatant_word::ai_poison_target] == 32'767);
    }
}

void run_player_movement_selection_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    using namespace openlegend::model;

    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    auto& actor = setup.combatants()[0U].words;
    const auto& occupied_target = setup.combatants()[1U].words;
    const auto role_id = static_cast<std::size_t>(actor[combatant_word::role_id]);
    setup.combatants()[0U].round_value = 2;
    ranger.roles[role_id].set_word(role_word::speed, 20);
    ranger.roles[role_id].set_word(role_word::physical_power, 10);

    auto selection = setup.begin_player_movement_selection(0U);
    OL_CHECK(selection.has_value());
    OL_CHECK((selection->source == BattlePathCoord{26, 24}));
    OL_CHECK(selection->cursor == selection->source);
    OL_CHECK(selection->path_limit == 2);
    OL_CHECK(selection->mode == BattleCursorSelectionMode::movement);
    OL_CHECK(selection->render_required);
    OL_CHECK(selection->present_required);
    OL_CHECK(
        setup.apply_cursor_selection(*selection, BattleCursorSelectionAction::activate) ==
        BattleCursorSelectionResult::unchanged);
    OL_CHECK(setup.apply_cursor_selection(*selection, BattleCursorSelectionAction::down) ==
             BattleCursorSelectionResult::moved);
    OL_CHECK((selection->cursor == BattlePathCoord{26, 25}));
    OL_CHECK(setup.apply_cursor_selection(*selection, BattleCursorSelectionAction::down) ==
             BattleCursorSelectionResult::moved);
    OL_CHECK((selection->cursor == BattlePathCoord{
                                       occupied_target[combatant_word::x],
                                       occupied_target[combatant_word::y]}));
    OL_CHECK(selection->pathing.value(selection->cursor) == kBattlePathBlocked);
    OL_CHECK(
        setup.apply_cursor_selection(*selection, BattleCursorSelectionAction::activate) ==
        BattleCursorSelectionResult::unchanged);
    OL_CHECK(setup.apply_cursor_selection(*selection, BattleCursorSelectionAction::up) ==
             BattleCursorSelectionResult::moved);
    OL_CHECK(
        setup.apply_cursor_selection(*selection, BattleCursorSelectionAction::activate) ==
        BattleCursorSelectionResult::selected);
    OL_CHECK(selection->selected);
    OL_CHECK(selection->complete);

    auto movement = setup.finish_player_movement_selection(*selection);
    OL_CHECK(movement.has_value());
    OL_CHECK(movement->path_marked);
    OL_CHECK((movement->destination == BattlePathCoord{26, 25}));
    const auto step = setup.advance_player_movement(*movement);
    OL_CHECK(step.has_value());
    OL_CHECK((step->from == BattlePathCoord{26, 24}));
    OL_CHECK((step->to == BattlePathCoord{26, 25}));
    OL_CHECK(step->remaining_round_value == 1);
    OL_CHECK(step->physical_power == 9);
    OL_CHECK(step->wait_ticks == 40);
    OL_CHECK(step->render_required);
    OL_CHECK(step->present_required);
    OL_CHECK(step->complete);
    OL_CHECK(movement->complete);

    auto cancelled = setup.begin_player_movement_selection(0U);
    OL_CHECK(cancelled.has_value());
    OL_CHECK(
        setup.apply_cursor_selection(*cancelled, BattleCursorSelectionAction::cancel) ==
        BattleCursorSelectionResult::cancelled);
    OL_CHECK(cancelled->path_limit == 0);
    OL_CHECK(cancelled->cancelled);
    OL_CHECK(!setup.finish_player_movement_selection(*cancelled).has_value());

    auto targeting = setup.begin_cursor_selection(
        0U, 1, BattleCursorSelectionMode::targeting);
    OL_CHECK(targeting.has_value());
    OL_CHECK(setup.apply_cursor_selection(*targeting, BattleCursorSelectionAction::down) ==
             BattleCursorSelectionResult::moved);
    OL_CHECK((targeting->cursor == BattlePathCoord{26, 26}));
    OL_CHECK(targeting->pathing.value(targeting->cursor) == 1);
    OL_CHECK(
        setup.apply_cursor_selection(*targeting, BattleCursorSelectionAction::activate) ==
        BattleCursorSelectionResult::selected);
}

void run_ai_movement_continuation_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    using namespace openlegend::model;
    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        auto& actor = setup.combatants()[0U].words;
        const auto& target = setup.combatants()[1U].words;
        const auto role_id = static_cast<std::size_t>(actor[combatant_word::role_id]);
        setup.combatants()[0U].round_value = 8;
        ranger.roles[role_id].set_word(role_word::speed, 80);
        ranger.roles[role_id].set_word(role_word::physical_power, 10);
        const BattlePathCoord requested_target{
            target[combatant_word::x],
            target[combatant_word::y],
        };
        auto plan = setup.begin_ai_movement_plan(0U, 1, requested_target, 1, 1);
        OL_CHECK(plan.has_value());
        OL_CHECK(plan->selection == BattleAiMovementSelection::generic_reachable_neighbor);
        OL_CHECK(plan->requested_target == requested_target);
        OL_CHECK((plan->source == BattlePathCoord{26, 24}));
        OL_CHECK((plan->destination == BattlePathCoord{26, 25}));
        OL_CHECK(plan->preliminary_target_distance == 2);
        OL_CHECK(plan->preliminary_within_turn_range);
        OL_CHECK(plan->movement_map_build_count == 3);
        OL_CHECK(plan->first_reachability_passed);
        OL_CHECK(plan->second_reachability_passed);
        OL_CHECK(plan->path_marked);
        OL_CHECK(!plan->complete);

        const auto source = plan->source;
        const auto source_index = static_cast<std::size_t>(source.y) * kBattleExtent +
            static_cast<std::size_t>(source.x);
        const auto first_step = setup.advance_ai_movement(*plan);
        OL_CHECK(first_step.has_value());
        OL_CHECK(first_step->moved);
        OL_CHECK(first_step->from == source);
        OL_CHECK((first_step->to == BattlePathCoord{26, 25}));
        OL_CHECK(first_step->remaining_round_value == 7);
        OL_CHECK(first_step->physical_power == 9);
        OL_CHECK(first_step->view_center_x == first_step->to.x);
        OL_CHECK(first_step->view_center_y == first_step->to.y);
        OL_CHECK(first_step->view_x == std::clamp<std::int16_t>(
            static_cast<std::int16_t>(first_step->to.x - 11), 0, 32));
        OL_CHECK(first_step->view_y == std::clamp<std::int16_t>(
            static_cast<std::int16_t>(first_step->to.y - 11), 0, 32));
        OL_CHECK(first_step->wait_ticks == 40);
        OL_CHECK(first_step->render_required);
        OL_CHECK(first_step->present_required);
        OL_CHECK(plan->pathing.value(source) == kBattlePathConsumed);
        OL_CHECK(data.occupancy()[source_index] == -1);
        const auto first_index = static_cast<std::size_t>(first_step->to.y) * kBattleExtent +
            static_cast<std::size_t>(first_step->to.x);
        OL_CHECK(data.occupancy()[first_index] == 0);

        for (std::size_t step = 0U; step < 16U && !plan->complete; ++step) {
            OL_CHECK(setup.advance_ai_movement(*plan).has_value());
        }
        OL_CHECK(plan->complete);
        OL_CHECK(!setup.advance_ai_movement(*plan).has_value());
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        const auto& target = setup.combatants()[1U].words;
        setup.combatants()[0U].round_value = 20;
        const BattlePathCoord requested_target{
            target[combatant_word::x],
            target[combatant_word::y],
        };
        const auto aligned = setup.begin_ai_movement_plan(0U, 1, requested_target, 2, 3);
        OL_CHECK(aligned.has_value());
        OL_CHECK(aligned->preliminary_within_turn_range);
        OL_CHECK(aligned->selection == BattleAiMovementSelection::aligned_range_layer);
        OL_CHECK(aligned->selected_distance_layer == 3);
        OL_CHECK((aligned->destination == BattlePathCoord{23, 26}));
        OL_CHECK(aligned->movement_map_build_count == 2);
        OL_CHECK(aligned->first_reachability_passed);
        OL_CHECK(aligned->second_reachability_passed);
        OL_CHECK(aligned->path_marked);

        const auto radial = setup.begin_ai_movement_plan(0U, 1, requested_target, 3, 3);
        OL_CHECK(radial.has_value());
        OL_CHECK(radial->selection == BattleAiMovementSelection::range_layer);
        OL_CHECK(radial->selected_distance_layer == 3);
        OL_CHECK((radial->destination == BattlePathCoord{25, 24}));
        OL_CHECK(radial->movement_map_build_count == 2);
        OL_CHECK(radial->first_reachability_passed);
        OL_CHECK(radial->second_reachability_passed);
        OL_CHECK(radial->path_marked);

        setup.combatants()[0U].round_value = 1;
        const auto outside_turn =
            setup.begin_ai_movement_plan(0U, 1, requested_target, 2, 0);
        OL_CHECK(outside_turn.has_value());
        OL_CHECK(!outside_turn->preliminary_within_turn_range);
        OL_CHECK(
            outside_turn->selection ==
            BattleAiMovementSelection::generic_reachable_neighbor);
        OL_CHECK((outside_turn->destination == BattlePathCoord{26, 25}));
        OL_CHECK(outside_turn->selected_distance_layer == -1);
        OL_CHECK(outside_turn->movement_map_build_count == 3);
        OL_CHECK(outside_turn->first_reachability_passed);
        OL_CHECK(outside_turn->second_reachability_passed);
        OL_CHECK(outside_turn->path_marked);

        setup.combatants()[0U].round_value = 8;
        const auto second_pass = setup.begin_ai_movement_plan(
            0U, -1, BattlePathCoord{28, 26}, 0, 0);
        OL_CHECK(second_pass.has_value());
        OL_CHECK(
            second_pass->selection ==
            BattleAiMovementSelection::generic_reachable_neighbor);
        OL_CHECK((second_pass->destination == BattlePathCoord{28, 25}));
        OL_CHECK(second_pass->movement_map_build_count == 7);
        OL_CHECK(second_pass->first_reachability_passed);
        OL_CHECK(second_pass->second_reachability_passed);
        OL_CHECK(second_pass->path_marked);
        OL_CHECK((
            second_pass->pathing.next_marked_step(second_pass->source) ==
            BattlePathCoord{27, 24}));
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        const auto& actor = setup.combatants()[0U].words;
        const auto& target = setup.combatants()[1U].words;
        const BattlePathCoord source{
            actor[combatant_word::x],
            actor[combatant_word::y],
        };
        const BattlePathCoord requested_target{
            target[combatant_word::x],
            target[combatant_word::y],
        };
        std::fill(data.occupancy().begin(), data.occupancy().end(), 0);

        const auto retreated =
            setup.begin_ai_movement_plan(0U, -1, requested_target, 0, 0);
        OL_CHECK(retreated.has_value());
        OL_CHECK(
            retreated->selection ==
            BattleAiMovementSelection::generic_reachable_neighbor);
        OL_CHECK(retreated->destination == source);
        OL_CHECK(retreated->movement_map_build_count == 10);
        OL_CHECK(!retreated->first_reachability_passed);
        OL_CHECK(!retreated->second_reachability_passed);
        OL_CHECK(!retreated->path_marked);
        OL_CHECK(retreated->complete);

        const auto no_layer =
            setup.begin_ai_movement_plan(0U, -1, requested_target, 3, 2);
        OL_CHECK(no_layer.has_value());
        OL_CHECK(no_layer->selection == BattleAiMovementSelection::range_layer);
        OL_CHECK(no_layer->selected_distance_layer == -1);
        OL_CHECK(no_layer->destination == requested_target);
        OL_CHECK(no_layer->movement_map_build_count == 2);
        OL_CHECK(no_layer->first_reachability_passed);
        OL_CHECK(!no_layer->second_reachability_passed);
        OL_CHECK(!no_layer->path_marked);
        OL_CHECK(no_layer->complete);
    }

    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        const auto& target = setup.combatants()[1U].words;
        setup.combatants()[0U].round_value = 1;
        const BattlePathCoord requested_target{
            target[combatant_word::x],
            target[combatant_word::y],
        };
        auto plan = setup.begin_ai_movement_plan(0U, -1, requested_target, 0, 0);
        OL_CHECK(plan.has_value());
        OL_CHECK(plan->path_marked);
        OL_CHECK((plan->destination == BattlePathCoord{26, 25}));
        OL_CHECK(plan->movement_map_build_count == 3);
        const auto step = setup.advance_ai_movement(*plan);
        OL_CHECK(step.has_value());
        OL_CHECK(step->remaining_round_value == 0);
        OL_CHECK(step->complete);
        OL_CHECK(plan->complete);
    }
}

void run_rest_action_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    auto& actor = ranger.roles[1U];
    actor.set_word(openlegend::model::role_word::speed, 60);
    actor.set_word(openlegend::model::role_word::physical_power, 50);
    actor.set_word(openlegend::model::role_word::hp, 95);
    actor.set_word(openlegend::model::role_word::maximum_hp, 100);
    actor.set_word(openlegend::model::role_word::mp, 48);
    actor.set_word(openlegend::model::role_word::maximum_mp, 50);

    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    setup.combatants()[0U].round_value = 6;
    openlegend::random::LegacyRandom random{1U};
    const auto rested = setup.rest_actor(0U, random);
    OL_CHECK(rested.has_value());
    OL_CHECK(rested->physical_power == 55);
    OL_CHECK(rested->hp == 99);
    OL_CHECK(rested->mp == 50);
    OL_CHECK(random.state() == 662'824'084U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);

    actor.set_word(openlegend::model::role_word::physical_power, 25);
    actor.set_word(openlegend::model::role_word::hp, 95);
    actor.set_word(openlegend::model::role_word::mp, 48);
    setup.combatants()[0U].round_value = 5;
    setup.combatants()[0U].words[combatant_word::action_done] = 0;
    random.seed(1U);
    const auto tired = setup.rest_actor(0U, random);
    OL_CHECK(tired.has_value());
    OL_CHECK(tired->physical_power == 29);
    OL_CHECK(tired->hp == 95);
    OL_CHECK(tired->mp == 48);
    OL_CHECK(random.state() == 1'103'527'590U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);

    actor.set_word(openlegend::model::role_word::speed, -19);
    actor.set_word(openlegend::model::role_word::physical_power, 25);
    actor.set_word(openlegend::model::role_word::hp, 10);
    actor.set_word(openlegend::model::role_word::maximum_hp, 100);
    actor.set_word(openlegend::model::role_word::mp, 20);
    actor.set_word(openlegend::model::role_word::maximum_mp, 100);
    setup.combatants()[0U].round_value = -1;
    setup.combatants()[0U].words[combatant_word::action_done] = 0;
    random.seed(1U);
    const auto threshold = setup.rest_actor(0U, random);
    OL_CHECK(threshold.has_value());
    OL_CHECK(threshold->physical_power == 30);
    OL_CHECK(threshold->hp == 13);
    OL_CHECK(threshold->mp == 23);
    OL_CHECK(random.state() == 1'103'527'590U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);

    actor.set_word(openlegend::model::role_word::speed, 60);
    actor.set_word(openlegend::model::role_word::physical_power, 32'767);
    actor.set_word(openlegend::model::role_word::hp, 10);
    actor.set_word(openlegend::model::role_word::maximum_hp, 100);
    actor.set_word(openlegend::model::role_word::mp, 20);
    actor.set_word(openlegend::model::role_word::maximum_mp, 100);
    setup.combatants()[0U].round_value = 5;
    setup.combatants()[0U].words[combatant_word::action_done] = 0;
    random.seed(1U);
    const auto capped_physical_power = setup.rest_actor(0U, random);
    OL_CHECK(capped_physical_power.has_value());
    OL_CHECK(capped_physical_power->physical_power == 100);
    OL_CHECK(capped_physical_power->hp == 19);
    OL_CHECK(capped_physical_power->mp == 24);
    OL_CHECK(random.state() == 662'824'084U);

    actor.set_word(openlegend::model::role_word::physical_power, 100);
    actor.set_word(openlegend::model::role_word::hp, 32'767);
    actor.set_word(openlegend::model::role_word::maximum_hp, 100);
    actor.set_word(openlegend::model::role_word::mp, 32'766);
    actor.set_word(openlegend::model::role_word::maximum_mp, 100);
    setup.combatants()[0U].round_value = 6;
    random.seed(1U);
    const auto capped_recovery = setup.rest_actor(0U, random);
    OL_CHECK(capped_recovery.has_value());
    OL_CHECK(capped_recovery->physical_power == 100);
    OL_CHECK(capped_recovery->hp == 100);
    OL_CHECK(capped_recovery->mp == 100);
    OL_CHECK(random.state() == 662'824'084U);

    actor.set_word(openlegend::model::role_word::physical_power, 25);
    actor.set_word(openlegend::model::role_word::hp, 10);
    actor.set_word(openlegend::model::role_word::mp, 20);
    setup.combatants()[0U].words[combatant_word::action_done] = 0;
    setup.combatants()[1U].words[combatant_word::role_id] = 1;
    setup.combatants()[1U].round_value = 5;
    setup.combatants()[1U].words[combatant_word::action_done] = 0;
    random.seed(1U);
    const auto shared_role = setup.rest_actor(1U, random);
    OL_CHECK(shared_role.has_value());
    OL_CHECK(shared_role->physical_power == 29);
    OL_CHECK(actor.word(openlegend::model::role_word::physical_power) == 29);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);
    OL_CHECK(setup.combatants()[1U].words[combatant_word::action_done] == 1);

    constexpr auto kMaximum = std::numeric_limits<std::int64_t>::max();
    for (const auto playthrough : {1, 2, 999}) {
        for (const auto initial_hp : std::array<std::int64_t, 3>{
                 32'767, 5'000'000'000'000, kMaximum - 9}) {
            auto wide_ranger = make_ranger({0, 2, 3, -1, -1, -1});
            auto& wide_actor = wide_ranger.roles[1U];
            wide_actor.speed = 5'000'000'000'000;
            wide_actor.physical_power = 100;
            wide_actor.hp = initial_hp;
            wide_actor.maximum_hp = kMaximum;
            wide_actor.mp = initial_hp + 5;
            wide_actor.maximum_mp = kMaximum;
            openlegend::model::NewGamePlusConfiguration configuration;
            configuration.enabled = true;
            BattleData wide_data{data_root, 4};
            BattleSetup wide_setup{wide_data, wide_ranger, nullptr, configuration, playthrough};
            OL_CHECK(wide_setup.valid());
            wide_setup.combatants()[0U].round_value = wide_actor.speed / 10;
            openlegend::random::LegacyRandom wide_random{1U};
            const auto result = wide_setup.rest_actor(0U, wide_random);
            OL_CHECK(result.has_value());
            OL_CHECK(result->physical_power == 100);
            OL_CHECK(result->hp == initial_hp + 9);
            OL_CHECK(result->mp == initial_hp + 9);
            OL_CHECK(wide_actor.hp == result->hp);
            OL_CHECK(wide_actor.mp == result->mp);
            OL_CHECK(wide_setup.combatants()[0U].words[combatant_word::action_done] == 1);
            OL_CHECK(wide_random.state() == 662'824'084U);
        }
    }

    using RoleState = openlegend::model::RoleState;
    constexpr std::array<std::int64_t RoleState::*, 8> kRejectedFields{
        &RoleState::physical_power, &RoleState::hp, &RoleState::mp,
        &RoleState::physical_power, &RoleState::hp, &RoleState::maximum_hp,
        &RoleState::mp, &RoleState::maximum_mp};
    constexpr std::array<std::int64_t, 8> kRejectedValues{
        kMaximum, kMaximum, kMaximum, -1, -1, -1, -1, -1};
    for (std::size_t case_index = 0U; case_index < kRejectedFields.size(); ++case_index) {
        auto rejected_ranger = make_ranger({0, 2, 3, -1, -1, -1});
        auto& rejected_actor = rejected_ranger.roles[1U];
        rejected_actor.physical_power = 50;
        rejected_actor.hp = 95;
        rejected_actor.maximum_hp = kMaximum;
        rejected_actor.mp = 48;
        rejected_actor.maximum_mp = kMaximum;
        rejected_actor.*kRejectedFields[case_index] = kRejectedValues[case_index];
        BattleData rejected_data{data_root, 4};
        BattleSetup rejected_setup{rejected_data, rejected_ranger};
        OL_CHECK(rejected_setup.valid());
        rejected_setup.combatants()[0U].words[combatant_word::action_done] = 0;
        const auto roles_before = rejected_ranger.roles;
        const std::vector<BattleCombatant> combatants_before{
            rejected_setup.combatants().begin(), rejected_setup.combatants().end()};
        openlegend::random::LegacyRandom rejected_random{1U};
        OL_CHECK(!rejected_setup.rest_actor(0U, rejected_random).has_value());
        OL_CHECK(!rejected_setup.error().empty());
        OL_CHECK(rejected_ranger.roles == roles_before);
        OL_CHECK(std::ranges::equal(rejected_setup.combatants(), combatants_before));
        OL_CHECK(rejected_random.state() == 1U);
    }

    random.seed(1U);
    const auto invalid_actor = setup.rest_actor(
        static_cast<std::size_t>(setup.combatant_count()), random);
    OL_CHECK(!invalid_actor.has_value());
    OL_CHECK(random.state() == 1U);

    auto invalid_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    BattleData invalid_data{data_root, 4};
    BattleSetup invalid_setup{invalid_data, invalid_ranger};
    OL_CHECK(invalid_setup.valid());
    invalid_setup.combatants()[1U].words[combatant_word::role_id] = 32'767;
    invalid_setup.combatants()[1U].words[combatant_word::action_done] = 0;
    random.seed(1U);
    const auto invalid_role = invalid_setup.rest_actor(1U, random);
    OL_CHECK(!invalid_role.has_value());
    OL_CHECK(random.state() == 1U);
    OL_CHECK(invalid_setup.combatants()[1U].words[combatant_word::action_done] == 0);
}

void run_wait_auto_render_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto wait_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    BattleData wait_data{data_root, 3};
    BattleSetup wait_setup{wait_data, wait_ranger};
    OL_CHECK(wait_setup.valid());
    OL_CHECK(wait_setup.apply(PartySelectionAction::previous) == PartySelectionResult::changed);
    OL_CHECK(wait_setup.apply(PartySelectionAction::activate) == PartySelectionResult::complete);
    OL_CHECK(wait_setup.combatant_count() == 5);
    constexpr std::array<std::int16_t, 5> kBefore{0, 101, 102, 103, 104};
    for (std::size_t slot = 0U; slot < kBefore.size(); ++slot) {
        OL_CHECK(wait_setup.combatants()[slot].words[combatant_word::role_id] == kBefore[slot]);
    }
    OL_CHECK(wait_setup.defer_turn_to_end(1U) == 4U);
    constexpr std::array<std::int16_t, 5> kAfter{0, 102, 103, 104, 101};
    for (std::size_t slot = 0U; slot < kAfter.size(); ++slot) {
        OL_CHECK(wait_setup.combatants()[slot].words[combatant_word::role_id] == kAfter[slot]);
    }
    OL_CHECK(wait_setup.combatants()[4U].words[combatant_word::action_done] == 0);

    std::array<std::array<std::int16_t, kBattleCombatantWords>, 5> no_op_words{};
    for (std::size_t slot = 0U; slot < no_op_words.size(); ++slot) {
        no_op_words[slot] = wait_setup.combatants()[slot].words;
    }
    const std::vector<std::int16_t> no_op_occupancy(
        wait_data.occupancy().begin(), wait_data.occupancy().end());
    OL_CHECK(wait_setup.defer_turn_to_end(4U) == 4U);
    for (std::size_t slot = 0U; slot < no_op_words.size(); ++slot) {
        OL_CHECK(wait_setup.combatants()[slot].words == no_op_words[slot]);
    }
    OL_CHECK(std::ranges::equal(wait_data.occupancy(), no_op_occupancy));
    OL_CHECK(!wait_setup.defer_turn_to_end(5U).has_value());
    for (std::size_t slot = 0U; slot < no_op_words.size(); ++slot) {
        OL_CHECK(wait_setup.combatants()[slot].words == no_op_words[slot]);
    }
    OL_CHECK(std::ranges::equal(wait_data.occupancy(), no_op_occupancy));

    OL_CHECK(!wait_setup.automatic_enabled());
    wait_setup.enable_automatic_mode();
    OL_CHECK(wait_setup.automatic_enabled());

    auto render_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    render_ranger.roles[1U].set_word(openlegend::model::role_word::use_poison, 80);
    render_ranger.roles[3U].set_word(openlegend::model::role_word::anti_poison, 0);
    render_ranger.roles[3U].set_word(openlegend::model::role_word::poison, 0);
    BattleData render_data{data_root, 4};
    BattleSetup render_setup{render_data, render_ranger};
    OL_CHECK(render_setup.valid());
    const auto marked = render_setup.apply_poison_target(0U, BattlePathCoord{26, 26});
    OL_CHECK(marked.has_value());
    OL_CHECK(marked->hit_count == 1);
    render_setup.combatants()[1U].damage_value = 17;

    std::array<std::int16_t, kBattleOccupancyCells> path_values{};
    path_values[25U * 64U + 25U] = 10;
    path_values[24U * 64U + 24U] = kBattlePathBlocked;
    const BattleRenderState state{
        .view_x = 15,
        .view_y = 17,
        .path_limit = 5,
        .primary_cursor = {27, 26},
        .primary_cursor_alternate = false,
        .secondary_cursor_visible = true,
        .secondary_cursor = {25, 27},
        .highlight_enabled = true,
        .highlight_mode = 2,
        .effect_visible = true,
        .effect_id = 2,
        .effect_frame_offset = 4,
        .damage_kind = 3,
        .damage_text_offset = 2,
        .area_preview = {},
    };
    const auto plan = render_setup.battle_render_plan(state, path_values);
    OL_CHECK(plan.has_value());
    OL_CHECK(plan->commands.size() == 1'157U);
    OL_CHECK(fnv1a_render_plan(*plan) == 0xb9f8a428699b3712ULL);
    OL_CHECK(std::ranges::count_if(plan->commands, [](const BattleRenderCommand& command) {
        return command.kind == BattleRenderCommandKind::legacy_sprite;
    }) == 1'152);
    OL_CHECK(std::ranges::count_if(plan->commands, [](const BattleRenderCommand& command) {
        return command.kind == BattleRenderCommandKind::cursor_overlay;
    }) == 3);
    OL_CHECK(std::ranges::count_if(plan->commands, [](const BattleRenderCommand& command) {
        return command.kind == BattleRenderCommandKind::highlighted_sprite;
    }) == 1);
    OL_CHECK(std::ranges::count_if(plan->commands, [](const BattleRenderCommand& command) {
        return command.kind == BattleRenderCommandKind::damage_text;
    }) == 1);

    const auto expanded_plan = render_setup.battle_render_plan(
        state, path_values, 640, 360);
    OL_CHECK(expanded_plan.has_value());
    OL_CHECK(expanded_plan->commands.size() > plan->commands.size());
    OL_CHECK(static_cast<std::size_t>(std::ranges::count_if(
        expanded_plan->commands,
        [](const BattleRenderCommand& command) {
            return command.kind == BattleRenderCommandKind::legacy_sprite;
        })) >= kBattleOccupancyCells);
    const auto expanded_target = std::ranges::find_if(
        expanded_plan->commands,
        [](const BattleRenderCommand& command) {
            return command.map_x == 26 && command.map_y == 26 &&
                command.kind == BattleRenderCommandKind::highlighted_sprite;
        });
    OL_CHECK(expanded_target != expanded_plan->commands.end());
    if (expanded_target != expanded_plan->commands.end()) {
        OL_CHECK(expanded_target->screen_x == 341);
        OL_CHECK(expanded_target->screen_y == 179);
    }
    OL_CHECK(!render_setup.battle_render_plan(
        state, path_values, 319, 200).has_value());
    OL_CHECK(!render_setup.battle_render_plan(
        state, path_values, 320, 199).has_value());

    std::vector<BattleRenderCommand> cursor_commands;
    std::ranges::copy_if(
        plan->commands,
        std::back_inserter(cursor_commands),
        [](const BattleRenderCommand& command) {
            return command.kind == BattleRenderCommandKind::cursor_overlay;
        });
    OL_CHECK(cursor_commands.size() == 3U);
    OL_CHECK(cursor_commands[0U].map_x == 25 && cursor_commands[0U].map_y == 25);
    OL_CHECK(cursor_commands[0U].screen_x == 163 && cursor_commands[0U].screen_y == 81);
    OL_CHECK(cursor_commands[0U].overlay_variant == 0 && cursor_commands[0U].style == 3);
    OL_CHECK(cursor_commands[1U].map_x == 25 && cursor_commands[1U].map_y == 27);
    OL_CHECK(cursor_commands[1U].screen_x == 127 && cursor_commands[1U].screen_y == 99);
    OL_CHECK(cursor_commands[1U].overlay_variant == 1 && cursor_commands[1U].style == 3);
    OL_CHECK(cursor_commands[2U].map_x == 27 && cursor_commands[2U].map_y == 26);
    OL_CHECK(cursor_commands[2U].screen_x == 181 && cursor_commands[2U].screen_y == 108);
    OL_CHECK(cursor_commands[2U].overlay_variant == 0 && cursor_commands[2U].style == 2);

    std::vector<BattleRenderCommand> target_commands;
    std::ranges::copy_if(
        plan->commands,
        std::back_inserter(target_commands),
        [](const BattleRenderCommand& command) {
            return command.map_x == 26 && command.map_y == 26;
        });
    OL_CHECK(target_commands.size() == 4U);
    OL_CHECK(target_commands[0U].kind == BattleRenderCommandKind::legacy_sprite);
    OL_CHECK(target_commands[0U].sprite_id == 8);
    OL_CHECK(target_commands[1U].kind == BattleRenderCommandKind::highlighted_sprite);
    OL_CHECK(target_commands[1U].sprite_id == 5'132);
    OL_CHECK(target_commands[1U].style == 47);
    OL_CHECK(target_commands[2U].kind == BattleRenderCommandKind::legacy_sprite);
    OL_CHECK(target_commands[2U].sprite_id == 8);
    OL_CHECK(target_commands[3U].kind == BattleRenderCommandKind::damage_text);
    OL_CHECK(target_commands[3U].screen_x == 163);
    OL_CHECK(target_commands[3U].screen_y == 35);
    OL_CHECK(target_commands[3U].overlay_variant == 1);
    OL_CHECK(target_commands[3U].style == static_cast<std::int16_t>(0x9193U));
    OL_CHECK(target_commands[3U].value == 17);

    auto alternate_cursor_state = state;
    alternate_cursor_state.primary_cursor_alternate = true;
    const auto alternate_cursor_plan =
        render_setup.battle_render_plan(alternate_cursor_state, path_values);
    OL_CHECK(alternate_cursor_plan.has_value());
    const auto alternate_cursor = std::ranges::find_if(
        alternate_cursor_plan->commands,
        [](const BattleRenderCommand& command) {
            return command.kind == BattleRenderCommandKind::cursor_overlay &&
                command.map_x == 27 && command.map_y == 26;
        });
    OL_CHECK(alternate_cursor != alternate_cursor_plan->commands.end());
    if (alternate_cursor != alternate_cursor_plan->commands.end()) {
        OL_CHECK(alternate_cursor->overlay_variant == 1 && alternate_cursor->style == 3);
    }

    auto branch_state = state;
    branch_state.highlight_enabled = false;
    branch_state.effect_visible = false;
    static constexpr std::array<std::int16_t, 6> kExpectedDamageSigns{
        0, -1, -1, 1, 1, -1};
    static constexpr std::array<std::int16_t, 6> kExpectedDamageColors{
        0,
        static_cast<std::int16_t>(0x1014U),
        static_cast<std::int16_t>(0x3032U),
        static_cast<std::int16_t>(0x9193U),
        static_cast<std::int16_t>(0x0705U),
        static_cast<std::int16_t>(0x5053U)};
    for (std::int16_t kind = 1; kind <= 6; ++kind) {
        branch_state.damage_kind = kind;
        const auto branch_plan = render_setup.battle_render_plan(branch_state, path_values);
        OL_CHECK(branch_plan.has_value());
        std::vector<BattleRenderCommand> branch_target_commands;
        std::ranges::copy_if(
            branch_plan->commands,
            std::back_inserter(branch_target_commands),
            [](const BattleRenderCommand& command) {
                return command.map_x == 26 && command.map_y == 26;
            });
        OL_CHECK(branch_target_commands.size() >= 2U);
        if (branch_target_commands.size() < 2U) {
            continue;
        }
        OL_CHECK(branch_target_commands[0U].sprite_id == 8);
        OL_CHECK(branch_target_commands[1U].kind == BattleRenderCommandKind::legacy_sprite);
        OL_CHECK(branch_target_commands[1U].sprite_id == 5'132);
        if (kind <= 5) {
            const std::size_t expected_commands = kind == 4 ? 4U : 3U;
            OL_CHECK(branch_target_commands.size() == expected_commands);
            if (branch_target_commands.size() == expected_commands) {
                OL_CHECK(branch_target_commands[2U].kind == BattleRenderCommandKind::damage_text);
                OL_CHECK(branch_target_commands[2U].overlay_variant ==
                    kExpectedDamageSigns[static_cast<std::size_t>(kind)]);
                OL_CHECK(branch_target_commands[2U].style ==
                    kExpectedDamageColors[static_cast<std::size_t>(kind)]);
                if (kind == 4) {
                    OL_CHECK(branch_target_commands[3U].kind == BattleRenderCommandKind::damage_text);
                    OL_CHECK(branch_target_commands[3U].overlay_variant == -1);
                    OL_CHECK(branch_target_commands[3U].style ==
                        kExpectedDamageColors[static_cast<std::size_t>(kind)]);
                }
            }
        } else {
            OL_CHECK(branch_target_commands.size() == 2U);
        }
    }

    branch_state.damage_kind = 0;
    branch_state.highlight_enabled = true;
    branch_state.highlight_mode = 4;
    const auto invalid_highlight_plan =
        render_setup.battle_render_plan(branch_state, path_values);
    OL_CHECK(invalid_highlight_plan.has_value());
    OL_CHECK(std::ranges::count_if(
        invalid_highlight_plan->commands,
        [](const BattleRenderCommand& command) {
            return command.map_x == 26 && command.map_y == 26;
        }) == 1);
    render_ranger.roles[3U].set_word(openlegend::model::role_word::hp, -1);
    branch_state.highlight_mode = 2;
    const auto negative_hp_plan = render_setup.battle_render_plan(branch_state, path_values);
    OL_CHECK(negative_hp_plan.has_value());
    const auto negative_hp_combatant = std::ranges::find_if(
        negative_hp_plan->commands,
        [](const BattleRenderCommand& command) {
            return command.map_x == 26 && command.map_y == 26 &&
                command.sprite_id == 5'132;
        });
    OL_CHECK(negative_hp_combatant != negative_hp_plan->commands.end());
    if (negative_hp_combatant != negative_hp_plan->commands.end()) {
        OL_CHECK(negative_hp_combatant->kind == BattleRenderCommandKind::legacy_sprite);
    }
    render_ranger.roles[3U].set_word(openlegend::model::role_word::hp, 0);

    BattleRenderer renderer{data_root, render_data.battlefield_id()};
    openlegend::render::IndexedFramebuffer framebuffer;
    OL_CHECK(renderer.valid());
    OL_CHECK(!renderer.render(*plan, framebuffer));
    OL_CHECK(renderer.load_battlefield_assets());
    OL_CHECK(!renderer.render(*plan, framebuffer));
    OL_CHECK(renderer.load_effect_assets());
    OL_CHECK(renderer.load_battle_assets());

    BattleRenderPlan even_sprite_plan;
    even_sprite_plan.commands.push_back(target_commands[0U]);
    auto odd_sprite_plan = even_sprite_plan;
    odd_sprite_plan.commands[0U].sprite_id += 1;
    openlegend::render::IndexedFramebuffer even_sprite_framebuffer;
    openlegend::render::IndexedFramebuffer odd_sprite_framebuffer;
    OL_CHECK(renderer.render(even_sprite_plan, even_sprite_framebuffer));
    OL_CHECK(renderer.render(odd_sprite_plan, odd_sprite_framebuffer));
    OL_CHECK(fnv1a_bytes(even_sprite_framebuffer.pixels()) ==
        fnv1a_bytes(odd_sprite_framebuffer.pixels()));
    OL_CHECK(fnv1a_bytes(even_sprite_framebuffer.pixels()) !=
        fnv1a_bytes(openlegend::render::IndexedFramebuffer{}.pixels()));

    BattleRenderPlan even_highlight_plan;
    even_highlight_plan.commands.push_back(target_commands[1U]);
    auto odd_highlight_plan = even_highlight_plan;
    odd_highlight_plan.commands[0U].sprite_id += 1;
    openlegend::render::IndexedFramebuffer even_highlight_framebuffer;
    openlegend::render::IndexedFramebuffer odd_highlight_framebuffer;
    OL_CHECK(renderer.render(even_highlight_plan, even_highlight_framebuffer));
    OL_CHECK(renderer.render(odd_highlight_plan, odd_highlight_framebuffer));
    OL_CHECK(fnv1a_bytes(even_highlight_framebuffer.pixels()) ==
        fnv1a_bytes(odd_highlight_framebuffer.pixels()));

    openlegend::render::IndexedFramebuffer expanded_framebuffer{640, 360};
    OL_CHECK(renderer.render(*expanded_plan, expanded_framebuffer));
    std::size_t expanded_only_pixels = 0U;
    for (int y = 0; y < expanded_framebuffer.pixel_height(); ++y) {
        for (int x = 0; x < expanded_framebuffer.pixel_width(); ++x) {
            const bool inside_legacy_view =
                x >= 160 && x < 480 && y >= 80 && y < 280;
            if (!inside_legacy_view && expanded_framebuffer.row(y)[x] != 0U) {
                ++expanded_only_pixels;
            }
        }
    }
    OL_CHECK(expanded_only_pixels > 0U);

    OL_CHECK(renderer.render(*plan, framebuffer));
    const auto rendered_plan_hash = fnv1a_bytes(framebuffer.pixels());
    OL_CHECK(rendered_plan_hash != fnv1a_bytes(openlegend::render::IndexedFramebuffer{}.pixels()));
    const auto status_panel = render_setup.status_panel_plan(0U);
    OL_CHECK(status_panel.has_value());
    OL_CHECK(renderer.render_status_panel(*status_panel, framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) != rendered_plan_hash);

    struct DamageExample {
        std::int64_t value;
        std::u8string_view text;
    };
    constexpr std::array damage_examples{
        DamageExample{5'000'000'000, u8"+5000000000"},
        DamageExample{std::numeric_limits<std::int64_t>::max(), u8"+9223372036854775807"},
        DamageExample{std::numeric_limits<std::int64_t>::min(), u8"+-9223372036854775808"},
    };
    std::array<std::uint64_t, 3> example_hashes{};
    for (std::size_t example_index = 0U; example_index < damage_examples.size(); ++example_index) {
        const auto& example = damage_examples[example_index];
        render_setup.combatants()[1U].damage_value = example.value;
        const auto wide_plan = render_setup.battle_render_plan(state, path_values);
        OL_CHECK(wide_plan.has_value());
        const auto damage = std::ranges::find_if(wide_plan->commands, [](const auto& command) {
            return command.kind == BattleRenderCommandKind::damage_text;
        });
        OL_CHECK(damage != wide_plan->commands.end());
        if (damage == wide_plan->commands.end()) {
            continue;
        }
        OL_CHECK(damage->value == example.value);
        auto command = *damage;
        command.screen_x = 8;
        command.screen_y = 8;
        BattleRenderPlan text_plan;
        text_plan.commands.push_back(command);
        openlegend::render::IndexedFramebuffer actual;
        actual.clear(0);
        OL_CHECK(renderer.render(text_plan, actual));
        const auto colors = openlegend::render::TextColors::from_legacy_packed(
            std::bit_cast<std::uint16_t>(command.style));
        OL_CHECK(std::ranges::any_of(actual.pixels(), [colors](const std::uint8_t pixel) {
            return pixel == colors.foreground;
        }));
        OL_CHECK(std::ranges::all_of(actual.pixels(), [colors](const std::uint8_t pixel) {
            return pixel == 0U || pixel == colors.foreground || pixel == colors.right_shadow;
        }));
        example_hashes[example_index] = fnv1a_bytes(actual.pixels());
    }
    OL_CHECK(example_hashes[0U] != example_hashes[1U]);
    OL_CHECK(example_hashes[1U] != example_hashes[2U]);
    OL_CHECK(example_hashes[0U] != example_hashes[2U]);
    render_setup.combatants()[1U].damage_value = 17;

    auto no_range_state = state;
    no_range_state.path_limit = 0;
    no_range_state.secondary_cursor_visible = false;
    const auto no_range_plan = render_setup.battle_render_plan(no_range_state, {});
    OL_CHECK(no_range_plan.has_value());
    OL_CHECK(no_range_plan->commands.size() == 1'154U);
    OL_CHECK(std::ranges::none_of(no_range_plan->commands, [](const BattleRenderCommand& command) {
        return command.kind == BattleRenderCommandKind::cursor_overlay;
    }));

    auto retention_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    BattleData retention_data{data_root, 89};
    BattleSetup retention_setup{retention_data, retention_ranger};
    OL_CHECK(retention_setup.valid());
    std::ranges::fill(retention_data.occupancy(), static_cast<std::int16_t>(-1));
    const BattleRenderState retention_source_state{.view_x = 15, .view_y = 16, .area_preview = {}};
    const BattleRenderState retention_target_state{.view_x = 16, .view_y = 16, .area_preview = {}};
    const auto retention_source_plan =
        retention_setup.battle_render_plan(retention_source_state, {});
    const auto retention_target_plan =
        retention_setup.battle_render_plan(retention_target_state, {});
    OL_CHECK(retention_source_plan.has_value());
    OL_CHECK(retention_target_plan.has_value());
    BattleRenderer retention_renderer{data_root, retention_data.battlefield_id()};
    OL_CHECK(retention_renderer.load_battle_assets());
    openlegend::render::IndexedFramebuffer retention_framebuffer;
    OL_CHECK(retention_renderer.render(*retention_source_plan, retention_framebuffer));
    OL_CHECK(fnv1a_bytes(retention_framebuffer.pixels()) == 0xbfe0bae5a6318a74ULL);
    OL_CHECK(retention_renderer.render(*retention_target_plan, retention_framebuffer));
    OL_CHECK(fnv1a_bytes(retention_framebuffer.pixels()) == 0x93fe58505f03d134ULL);
    for (const auto index : std::array<std::size_t, 4>{
             8U * 320U + 240U,
             44U * 320U + 168U,
             89U * 320U + 78U,
             107U * 320U + 42U}) {
        OL_CHECK(retention_framebuffer.pixels()[index] == 181U);
    }
    openlegend::render::IndexedFramebuffer clean_target_framebuffer;
    OL_CHECK(retention_renderer.render(*retention_target_plan, clean_target_framebuffer));
    OL_CHECK(fnv1a_bytes(clean_target_framebuffer.pixels()) == 0x19901317cdab6f40ULL);
    OL_CHECK(fnv1a_bytes(retention_framebuffer.pixels()) !=
        fnv1a_bytes(clean_target_framebuffer.pixels()));
}

void run_player_action_availability_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    auto& role = ranger.roles[1U];
    role.set_word(role_word::magic_id_begin, 5);
    ranger.magics[5U].set_word(magic_word::need_mp, 25);
    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());

    role.set_word(role_word::physical_power, 5);
    setup.combatants()[0U].round_value = 0;
    auto availability = setup.player_action_availability(0U);
    OL_CHECK(availability.has_value());
    OL_CHECK((availability->available ==
              std::array<std::int16_t, 10>{0, 0, 0, 0, 0, 1, 1, 1, 1, 1}));
    OL_CHECK(availability->available_count == 5);

    role.set_word(role_word::physical_power, 6);
    setup.combatants()[0U].round_value = 1;
    availability = setup.player_action_availability(0U);
    OL_CHECK(availability.has_value());
    OL_CHECK(availability->available[0U] == 1);
    OL_CHECK(availability->available_count == 6);

    role.set_word(role_word::physical_power, 11);
    role.set_word(role_word::mp, 24);
    role.set_word(role_word::use_poison, 19);
    availability = setup.player_action_availability(0U);
    OL_CHECK(availability.has_value());
    OL_CHECK(availability->available[1U] == 0);
    OL_CHECK(availability->available[2U] == 0);
    role.set_word(role_word::mp, 25);
    role.set_word(role_word::use_poison, 20);
    availability = setup.player_action_availability(0U);
    OL_CHECK(availability.has_value());
    OL_CHECK(availability->available[1U] == 1);
    OL_CHECK(availability->available[2U] == 1);

    role.set_word(role_word::physical_power, 50);
    role.set_word(role_word::detoxification, 20);
    role.set_word(role_word::medicine, 20);
    availability = setup.player_action_availability(0U);
    OL_CHECK(availability.has_value());
    OL_CHECK(availability->available[3U] == 0);
    OL_CHECK(availability->available[4U] == 0);
    role.set_word(role_word::physical_power, 51);
    availability = setup.player_action_availability(0U);
    OL_CHECK(availability.has_value());
    OL_CHECK((availability->available ==
              std::array<std::int16_t, 10>{1, 1, 1, 1, 1, 1, 1, 1, 1, 1}));
    OL_CHECK(availability->available_count == 10);

    role.set_word(role_word::magic_id_begin, 0);
    role.set_word(role_word::mp, 999);
    availability = setup.player_action_availability(0U);
    OL_CHECK(availability.has_value());
    OL_CHECK(availability->available[1U] == 0);
    role.set_word(role_word::mp, 1'000);
    availability = setup.player_action_availability(0U);
    OL_CHECK(availability.has_value());
    OL_CHECK(availability->available[1U] == 1);

    openlegend::model::NewGamePlusConfiguration configuration;
    configuration.enabled = true;
    for (const auto playthrough : std::array<std::int64_t, 3>{1, 2, 999}) {
        for (const auto empty_id : std::array<std::int16_t, 2>{0, -1}) {
            for (const auto mp : std::array<std::int64_t, 3>{
                     1'000, 5'000'000'000'000, std::numeric_limits<std::int64_t>::max()}) {
                auto empty_ranger = make_ranger({1, -1, -1, -1, -1, -1});
                auto& empty_role = empty_ranger.roles[1U];
                empty_role.id = openlegend::model::CharacterId{1};
                empty_role.increased_life = 3;
                empty_role.level = 1;
                empty_role.hp = empty_role.maximum_hp = 500;
                empty_role.mp = empty_role.maximum_mp = mp;
                empty_role.physical_power = 100;
                empty_role.practice_item = openlegend::model::ItemId{-1};
                empty_role.magic_ids.fill(openlegend::model::MagicId{empty_id});
                empty_role.magic_levels.fill(0);
                empty_ranger.roles[3U].hp = empty_ranger.roles[3U].maximum_hp = 500;
                const auto role_before = empty_role;
                BattleSetup empty_setup{data, empty_ranger, nullptr, configuration, playthrough};
                OL_CHECK(empty_setup.valid());
                const auto empty_availability = empty_setup.player_action_availability(0U);
                OL_CHECK(empty_availability.has_value());
                if (empty_availability) {
                    OL_CHECK(empty_availability->available[1U] == 0);
                }
                openlegend::random::LegacyRandom random{1U};
                const auto choice = empty_setup.choose_ai_offensive_action(0U, random);
                OL_CHECK(choice.has_value());
                if (choice) {
                    OL_CHECK(choice->action != BattleAiAction::attack);
                }
                OL_CHECK(empty_role == role_before);
            }
        }
    }
}

void run_player_support_session_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    const auto log_path =
        openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-player-effects.log";
    std::error_code log_error;
    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);

    auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
    initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
    auto framebuffer = std::make_unique<openlegend::render::IndexedFramebuffer>();
    auto& actor = ranger->roles[1U];
    auto& enemy = ranger->roles[3U];
    actor.set_word(role_word::magic_id_begin, 0);
    actor.set_word(role_word::magic_id_begin + 2U, 1);
    actor.set_word(role_word::frame_begin, 2);
    actor.set_word(role_word::frame_begin + 5U, 1);
    actor.set_word(role_word::frame_begin + 10U, 1);
    ranger->magics[0U].set_word(magic_word::sound_id, 7);
    ranger->magics[1U].set_word(magic_word::sound_id, 8);
    ranger->magics[1U].set_word(magic_word::need_mp, 1);
    std::int16_t legacy_magic_slot = 2;

    const auto reach_player_action = [&](BattleSession& session) {
        OL_CHECK(session.valid());
        finish_battle_entry_fade(session);
        OL_CHECK(session.render(*framebuffer));
        session.finish_presented_tick(400U);
        for (std::size_t frame = 0U; frame < session.fade_frame_count(); ++frame) {
            OL_CHECK(session.render(*framebuffer));
            session.finish_presented_tick(400U);
        }
        OL_CHECK(session.phase() == BattleSessionPhase::round_start);
        session.advance(400U);
        OL_CHECK(session.phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session.render(*framebuffer));
        session.finish_presented_tick(400U);
        finish_player_menu_redraw(session);
        OL_CHECK(session.phase() == BattleSessionPhase::player_action);
    };

    const auto run_effect = [&](const BattlePlayerAction action,
                                const std::size_t ordinal,
                                const std::size_t target_down_steps,
                                const std::int16_t effect_id,
                                const std::size_t expected_magic_frames,
                                const std::uint32_t initial_tick) {
        openlegend::random::LegacyRandom action_random{1U};
        auto session = std::make_unique<BattleSession>(
            data_root,
            *ranger,
            action_random,
            4,
            false,
            BattleRenderState{},
            nullptr,
            nullptr,
            &legacy_magic_slot);
        reach_player_action(*session);
        static_cast<void>(ordinal);
        move_player_action_cursor(*session, action);
        OL_CHECK(session->handle_key(0x20U) ==
                 BattleSessionInputResult::action_selected);
        OL_CHECK(session->phase() == BattleSessionPhase::player_targeting_select);
        finish_cursor_presentations(*session);
        for (std::size_t step = 0U; step < target_down_steps; ++step) {
            OL_CHECK(session->handle_key(0x98U) ==
                     BattleSessionInputResult::cursor_changed);
            finish_cursor_presentations(*session);
        }
        OL_CHECK(session->handle_key(0x0DU) ==
                 BattleSessionInputResult::cursor_selected);
        OL_CHECK(session->phase() == BattleSessionPhase::player_magic_frame_present);
        OL_CHECK(session->player_action_menu().selected_action ==
                 static_cast<std::int16_t>(action));
        if (action == BattlePlayerAction::use_poison) {
            OL_CHECK(enemy.word(role_word::poison) == 7);
            OL_CHECK(actor.word(role_word::physical_power) == 100);
        } else if (action == BattlePlayerAction::detoxification) {
            OL_CHECK(actor.word(role_word::poison) == 10);
            OL_CHECK(actor.word(role_word::physical_power) == 100);
        } else {
            OL_CHECK(actor.word(role_word::hp) == 76);
            OL_CHECK(actor.word(role_word::hurt) == 0);
            OL_CHECK(actor.word(role_word::physical_power) == 98);
        }
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::sprite] >=
                 2 * kBattleFightPointerBase);
        OL_CHECK(session->take_audio_commands() ==
                 immediate_effect_audio_commands(effect_id));
        OL_CHECK(legacy_magic_slot == 2);

        const auto effect_plan = BattleSetup::effect_animation_plan(effect_id);
        OL_CHECK(effect_plan.has_value());
        std::uint32_t tick = initial_tick;
        std::size_t magic_frames = 0U;
        while (session->phase() == BattleSessionPhase::player_magic_frame_present &&
               magic_frames < 100U) {
            OL_CHECK(session->render(*framebuffer));
            session->finish_presented_tick(tick);
            OL_CHECK(session->phase() == BattleSessionPhase::player_magic_wait);
            session->advance(tick);
            OL_CHECK(session->phase() == BattleSessionPhase::player_magic_wait);
            session->advance(++tick);
            ++magic_frames;
        }
        OL_CHECK(effect_plan->frames.size() == expected_magic_frames);
        OL_CHECK(magic_frames == expected_magic_frames);
        OL_CHECK(session->phase() == BattleSessionPhase::player_damage_frame_present);
        OL_CHECK(session->take_audio_commands().empty());

        const auto expected_damage_kind = static_cast<std::int16_t>(
            action == BattlePlayerAction::use_poison
                ? 2
                : (action == BattlePlayerAction::detoxification ? 3 : 4));
        const auto suppress_damage_flash = action != BattlePlayerAction::use_poison;
        std::size_t damage_frames = 0U;
        while (session->phase() == BattleSessionPhase::player_damage_frame_present &&
               damage_frames < 20U) {
            check_damage_present_state(
                *session, damage_frames, expected_damage_kind, suppress_damage_flash);
            OL_CHECK(session->render(*framebuffer));
            session->finish_presented_tick(tick);
            OL_CHECK(session->phase() == BattleSessionPhase::player_damage_wait);
            check_damage_wait_state(
                *session, damage_frames, expected_damage_kind, suppress_damage_flash);
            session->advance(tick);
            OL_CHECK(session->phase() == BattleSessionPhase::player_damage_wait);
            check_damage_wait_state(
                *session, damage_frames, expected_damage_kind, suppress_damage_flash);
            session->advance(++tick);
            ++damage_frames;
        }
        OL_CHECK(damage_frames == 10U);
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        check_damage_complete_state(*session);
        OL_CHECK(session->current_actor_slot() == 1U);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 1);
        OL_CHECK(session->setup().combatants()[0U].reward_experience == 1);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::sprite] <
                 2 * kBattleEffectPointerBase);
    };

    actor.set_word(role_word::hp, 100);
    actor.set_word(role_word::maximum_hp, 100);
    actor.set_word(role_word::physical_power, 100);
    actor.set_word(role_word::use_poison, 30);
    actor.set_word(role_word::detoxification, 30);
    actor.set_word(role_word::medicine, 30);
    enemy.set_word(role_word::hp, 100);
    enemy.set_word(role_word::maximum_hp, 100);
    enemy.set_word(role_word::anti_poison, 0);
    enemy.set_word(role_word::poison, 0);
    run_effect(BattlePlayerAction::use_poison, 0U, 2U, 30, 11U, 500U);
    OL_CHECK(enemy.word(role_word::poison) == 7);
    OL_CHECK(actor.word(role_word::physical_power) == 98);

    actor.set_word(role_word::hp, 100);
    actor.set_word(role_word::maximum_hp, 100);
    actor.set_word(role_word::poison, 20);
    actor.set_word(role_word::physical_power, 100);
    run_effect(BattlePlayerAction::detoxification, 1U, 0U, 36, 9U, 600U);
    OL_CHECK(actor.word(role_word::poison) == 10);
    OL_CHECK(actor.word(role_word::physical_power) == 98);

    actor.set_word(role_word::hp, 50);
    actor.set_word(role_word::maximum_hp, 100);
    actor.set_word(role_word::hurt, 20);
    actor.set_word(role_word::physical_power, 100);
    run_effect(BattlePlayerAction::medicine, 2U, 0U, 0, 10U, 700U);
    OL_CHECK(actor.word(role_word::hp) == 76);
    OL_CHECK(actor.word(role_word::hurt) == 0);
    OL_CHECK(actor.word(role_word::physical_power) == 96);

    openlegend::diagnostics::shutdown_logging();
    std::ifstream log_file{log_path, std::ios::binary};
    const std::string log_text{
        std::istreambuf_iterator<char>{log_file}, std::istreambuf_iterator<char>{}};
    OL_CHECK(log_text.find(
                 "battle player target effect ready id=4 slot=0 action=2 target=26,26 effect=30 damage_kind=2 hits=1") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle player target effect ready id=4 slot=0 action=3 target=26,24 effect=36 damage_kind=3 hits=1") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle player target effect ready id=4 slot=0 action=4 target=26,24 effect=0 damage_kind=4 hits=1") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player magic frame presented id=4") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player damage frame presented id=4") !=
             std::string::npos);
    const auto count_occurrences = [&](const std::string_view needle) {
        std::size_t count = 0U;
        for (std::size_t offset = 0U;
             (offset = log_text.find(needle, offset)) != std::string::npos;
             offset += needle.size()) {
            ++count;
        }
        return count;
    };
    OL_CHECK(count_occurrences("battle player magic frame presented id=4") == 30U);
    OL_CHECK(count_occurrences("battle player damage frame presented id=4") == 30U);
    OL_CHECK(count_occurrences(" flash=true") == 4U);
    OL_CHECK(count_occurrences(" flash=false") == 26U);
    OL_CHECK(log_text.find("battle player target effect complete id=4 slot=0 action=2") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player target effect complete id=4 slot=0 action=3") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player target effect complete id=4 slot=0 action=4") !=
             std::string::npos);
}

void run_player_item_session_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    const auto log_path =
        openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-player-items.log";
    std::error_code log_error;
    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);

    auto framebuffer = std::make_unique<openlegend::render::IndexedFramebuffer>();
    const auto reach_player_action = [&](BattleSession& session) {
        OL_CHECK(session.valid());
        finish_battle_entry_fade(session);
        OL_CHECK(session.render(*framebuffer));
        session.finish_presented_tick(800U);
        for (std::size_t frame = 0U; frame < session.fade_frame_count(); ++frame) {
            OL_CHECK(session.render(*framebuffer));
            session.finish_presented_tick(800U);
        }
        OL_CHECK(session.phase() == BattleSessionPhase::round_start);
        session.advance(800U);
        OL_CHECK(session.phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session.render(*framebuffer));
        session.finish_presented_tick(800U);
        finish_player_menu_redraw(session);
        OL_CHECK(session.phase() == BattleSessionPhase::player_action);
    };
    const auto clear_inventory = [](openlegend::model::RuntimeRangerState& ranger) {
        for (std::size_t slot = 0U; slot < openlegend::model::kInventoryCount; ++slot) {
            ranger.header.set_inventory(slot, openlegend::model::ItemId{-1}, 0);
        }
    };
    const auto set_item_text = [](
                                   openlegend::model::ItemRecord& item,
                                   const std::span<const std::uint8_t> name,
                                   const std::span<const std::uint8_t> introduction) {
        std::copy(name.begin(), name.end(), item.bytes.begin() + 2);
        std::copy(name.begin(), name.end(), item.bytes.begin() + 22);
        std::copy(introduction.begin(), introduction.end(), item.bytes.begin() + 42);
    };

    std::uint64_t item_menu_hash = 0U;
    std::uint64_t item_menu_single_hash = 0U;
    std::uint64_t filtered_item_menu_hash = 0U;
    std::uint64_t item_effect_hash = 0U;
    std::uint64_t throwing_prelude_hash = 0U;
    std::uint64_t throwing_effect_hash = 0U;
    std::uint64_t throwing_damage_hash = 0U;
    {
        auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
        initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
        clear_inventory(*ranger);
        auto& actor = ranger->roles[1U];
        actor.set_word(role_word::hp, 50);
        actor.set_word(role_word::maximum_hp, 100);
        actor.set_word(role_word::hurt, 0);
        actor.set_word(role_word::physical_power, 5);
        ranger->roles[3U].set_word(role_word::hp, 100);
        ranger->roles[3U].set_word(role_word::maximum_hp, 100);
        auto& item = ranger->items[10U];
        item.set_word(item_word::show_introduction, 1);
        item.set_word(item_word::item_type, 3);
        item.set_word(item_word::add_hp, 20);
        constexpr std::array<std::uint8_t, 8> kName{
            0xA5U, 0xD5U, 0xB4U, 0x50U, 0xA4U, 0xF3U, 0xC2U, 0xFBU};
        constexpr std::array<std::uint8_t, 8> kIntroduction{
            0xA5U, 0xCDU, 0xA9U, 0x52U, 0xB5U, 0xEAU, 0xAEU, 0x7AU};
        set_item_text(item, kName, kIntroduction);
        ranger->header.set_inventory(0U, openlegend::model::ItemId{10}, 2);
        for (std::size_t slot = 1U; slot < 16U; ++slot) {
            const auto item_id = static_cast<std::size_t>(10U + slot);
            ranger->items[item_id].set_word(item_word::show_introduction, 1);
            ranger->items[item_id].set_word(item_word::item_type, 3);
            ranger->header.set_inventory(
                slot,
                openlegend::model::ItemId{static_cast<std::int16_t>(item_id)},
                1);
        }

        openlegend::random::LegacyRandom random{1U};
        auto session = std::make_unique<BattleSession>(
            data_root, *ranger, random, 4, false);
        reach_player_action(*session);
        OL_CHECK(session->handle_key(0x0DU) ==
                 BattleSessionInputResult::action_selected);
        OL_CHECK(session->phase() == BattleSessionPhase::player_item_selection);
        OL_CHECK(session->player_item_selection() != nullptr);
        OL_CHECK(session->player_item_selection()->count == 16);
        OL_CHECK(session->player_item_cursor() == 0U);
        OL_CHECK(session->player_item_tab() == 0U);
        OL_CHECK(session->player_item_presentations_before_input() == 1U);
        OL_CHECK(session->handle_key(0x9CU) == BattleSessionInputResult::ignored);
        OL_CHECK(session->player_item_tab() == 0U);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x1BU) == BattleSessionInputResult::item_cancelled);
        OL_CHECK(session->phase() == BattleSessionPhase::player_item_context_present);
        OL_CHECK(session->player_item_selection() != nullptr);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 0);
        finish_player_item_context_presentation(*session);
        OL_CHECK(session->player_item_selection() == nullptr);
        OL_CHECK(session->phase() == BattleSessionPhase::player_action);
        OL_CHECK(session->handle_key(0x0DU) == BattleSessionInputResult::action_selected);
        OL_CHECK(session->player_item_presentations_before_input() == 1U);
        finish_player_item_presentation(*session);

        OL_CHECK(session->handle_key(0x9CU) == BattleSessionInputResult::item_changed);
        OL_CHECK(session->player_item_tab() == 1U);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x9AU) == BattleSessionInputResult::item_changed);
        OL_CHECK(session->player_item_tab() == 0U);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x99U) == BattleSessionInputResult::item_changed);
        OL_CHECK(session->player_item_cursor() == 11U);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x9FU) == BattleSessionInputResult::item_changed);
        OL_CHECK(session->player_item_cursor() == 0U);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x98U) == BattleSessionInputResult::item_changed);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x98U) == BattleSessionInputResult::item_changed);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x98U) == BattleSessionInputResult::item_changed);
        OL_CHECK(session->player_item_cursor() == 3U);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x9EU) == BattleSessionInputResult::item_changed);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x9EU) == BattleSessionInputResult::item_changed);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x9EU) == BattleSessionInputResult::item_changed);
        OL_CHECK(session->player_item_cursor() == 0U);
        finish_player_item_presentation(*session);
        OL_CHECK(session->render(*framebuffer));
        item_menu_hash = fnv1a_bytes(framebuffer->pixels());
        ranger->header.set_inventory(0U, openlegend::model::ItemId{10}, 1);
        OL_CHECK(session->render(*framebuffer));
        item_menu_single_hash = fnv1a_bytes(framebuffer->pixels());
        for (const auto count : {std::int64_t{10000}, std::numeric_limits<std::int64_t>::max()}) {
            ranger->header.set_inventory(0U, openlegend::model::ItemId{10}, count);
            const auto before = *ranger;
            const auto random_before = random.state();
            OL_CHECK(session->render(*framebuffer));
            OL_CHECK(*ranger == before && random.state() == random_before);
        }
        ranger->header.set_inventory(0U, openlegend::model::ItemId{10}, 2);
        session->finish_presented_tick(800U);

        OL_CHECK(session->handle_key(0x96U) == BattleSessionInputResult::ignored);
        OL_CHECK(session->phase() == BattleSessionPhase::player_item_selection);
        OL_CHECK(session->player_item_selection() != nullptr);
        OL_CHECK(session->player_item_cursor() == 0U);
        OL_CHECK(actor.word(role_word::hp) == 50);
        OL_CHECK(ranger->header.inventory_count(0U) == 2);
        OL_CHECK(session->handle_key(0x20U) == BattleSessionInputResult::item_selected);
        OL_CHECK(session->phase() == BattleSessionPhase::player_item_context_present);
        OL_CHECK(std::ranges::count(session->setup().attack_effects(), 1) == 0);
        OL_CHECK(actor.word(role_word::hp) == 50);
        OL_CHECK(ranger->header.inventory_item(0U).value == 10);
        OL_CHECK(ranger->header.inventory_count(0U) == 2);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 0);
        finish_player_item_context_presentation(*session);
        OL_CHECK(session->phase() == BattleSessionPhase::player_item_effect_present);
        OL_CHECK(actor.word(role_word::hp) == 52);
        OL_CHECK(session->render(*framebuffer));
        check_item_effect_number(data_root, *framebuffer, 187, 45, u8"  2", false, false);
        item_effect_hash = fnv1a_bytes(framebuffer->pixels());
        session->finish_presented_tick(801U);
        OL_CHECK(session->phase() == BattleSessionPhase::player_item_effect_wait);
        OL_CHECK(ranger->header.inventory_item(0U).value == 10);
        OL_CHECK(ranger->header.inventory_count(0U) == 1);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 0);
        OL_CHECK(session->handle_key(0x98U) ==
                 BattleSessionInputResult::item_effect_acknowledged);
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session->current_actor_slot() == 1U);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 1);
    }

    {
        auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
        initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
        clear_inventory(*ranger);
        auto& actor = ranger->roles[1U];
        actor.set_word(role_word::hp, 100);
        actor.set_word(role_word::maximum_hp, 100);
        actor.set_word(role_word::physical_power, 5);
        ranger->roles[3U].set_word(role_word::hp, 100);
        ranger->roles[3U].set_word(role_word::maximum_hp, 100);
        for (std::size_t slot = 0U; slot < 15U; ++slot) {
            const auto item_id = 10U + slot;
            auto& item = ranger->items[item_id];
            item.set_word(item_word::id, static_cast<std::int16_t>(item_id));
            item.set_word(item_word::user, -1);
            item.set_word(item_word::show_introduction, 1);
            item.set_word(item_word::item_type, slot == 0U ? 3 : 2);
            ranger->header.set_inventory(
                slot,
                openlegend::model::ItemId{static_cast<std::int16_t>(item_id)},
                1);
        }

        openlegend::random::LegacyRandom random{1U};
        auto session = std::make_unique<BattleSession>(
            data_root, *ranger, random, 4, false);
        reach_player_action(*session);
        OL_CHECK(session->handle_key(0x0DU) ==
                 BattleSessionInputResult::action_selected);
        OL_CHECK(session->phase() == BattleSessionPhase::player_item_selection);
        OL_CHECK(session->player_item_selection() != nullptr);
        OL_CHECK(session->player_item_selection()->count == 1);
        OL_CHECK(session->render(*framebuffer));
        filtered_item_menu_hash = fnv1a_bytes(framebuffer->pixels());
        OL_CHECK(filtered_item_menu_hash != 0U);
    }

    {
        auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
        initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
        clear_inventory(*ranger);
        auto& actor = ranger->roles[1U];
        actor.set_word(role_word::hp, 100);
        actor.set_word(role_word::maximum_hp, 100);
        actor.set_word(role_word::physical_power, 5);
        ranger->roles[3U].set_word(role_word::hp, 100);
        ranger->roles[3U].set_word(role_word::maximum_hp, 100);
        auto& item = ranger->items[11U];
        item.set_word(item_word::show_introduction, 1);
        item.set_word(item_word::item_type, 3);
        ranger->header.set_inventory(0U, openlegend::model::ItemId{11}, 1);

        openlegend::random::LegacyRandom random{1U};
        auto session = std::make_unique<BattleSession>(
            data_root, *ranger, random, 4, false);
        reach_player_action(*session);
        OL_CHECK(session->handle_key(0x0DU) ==
                 BattleSessionInputResult::action_selected);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x20U) == BattleSessionInputResult::item_selected);
        OL_CHECK(session->phase() == BattleSessionPhase::player_item_context_present);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 0);
        OL_CHECK(std::ranges::count(session->setup().attack_effects(), 1) == 0);
        OL_CHECK(ranger->header.inventory_item(0U).value == 11);
        OL_CHECK(ranger->header.inventory_count(0U) == 1);
        OL_CHECK(random.state() == 1U);
        finish_player_item_context_presentation(*session);
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session->current_actor_slot() == 1U);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 1);
    }

    {
        auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
        initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
        clear_inventory(*ranger);
        auto& actor = ranger->roles[1U];
        auto& target = ranger->roles[3U];
        actor.set_word(role_word::hp, 100);
        actor.set_word(role_word::maximum_hp, 100);
        actor.set_word(role_word::physical_power, 5);
        actor.set_word(role_word::hidden_weapon, 20);
        target.set_word(role_word::hp, 200);
        target.set_word(role_word::maximum_hp, 200);
        target.set_word(role_word::hurt, 40);
        target.set_word(role_word::poison, 10);
        target.set_word(role_word::anti_poison, 5);
        auto& item = ranger->items[102U];
        item.set_word(item_word::show_introduction, 1);
        item.set_word(item_word::item_type, 4);
        item.set_word(item_word::hidden_weapon_effect_id, 30);
        item.set_word(item_word::add_hp, -40);
        item.set_word(item_word::add_poison, 40);
        constexpr std::array<std::uint8_t, 8> kName{
            0xACU, 0x72U, 0xE3U, 0xB0U, 0xBEU, 0xA4U, 0x00U, 0x00U};
        constexpr std::array<std::uint8_t, 8> kIntroduction{
            0xA7U, 0x74U, 0xACU, 0x72U, 0xA4U, 0xA7U, 0x00U, 0x00U};
        set_item_text(item, kName, kIntroduction);
        ranger->header.set_inventory(0U, openlegend::model::ItemId{102}, 1);

        openlegend::random::LegacyRandom random{1U};
        auto session = std::make_unique<BattleSession>(
            data_root, *ranger, random, 4, false);
        reach_player_action(*session);
        OL_CHECK(session->handle_key(0x0DU) ==
                 BattleSessionInputResult::action_selected);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x0DU) == BattleSessionInputResult::item_selected);
        OL_CHECK(session->phase() == BattleSessionPhase::player_item_context_present);
        finish_player_item_context_presentation(*session);
        OL_CHECK(session->phase() == BattleSessionPhase::player_targeting_select);
        finish_cursor_presentations(*session);
        OL_CHECK(session->handle_key(0x98U) == BattleSessionInputResult::cursor_changed);
        OL_CHECK((session->active_cursor() == BattlePathCoord{26, 25}));
        finish_cursor_presentations(*session);
        OL_CHECK(session->handle_key(0x20U) == BattleSessionInputResult::cursor_selected);
        finish_player_menu_redraw(*session);
        OL_CHECK(session->phase() == BattleSessionPhase::player_action);
        OL_CHECK(session->player_item_selection() == nullptr);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 0);
        OL_CHECK(ranger->header.inventory_count(0U) == 1);

        OL_CHECK(session->handle_key(0x0DU) ==
                 BattleSessionInputResult::action_selected);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x0DU) == BattleSessionInputResult::item_selected);
        OL_CHECK(session->phase() == BattleSessionPhase::player_item_context_present);
        finish_player_item_context_presentation(*session);
        OL_CHECK(session->phase() == BattleSessionPhase::player_targeting_select);
        finish_cursor_presentations(*session);
        OL_CHECK(session->handle_key(0x1BU) == BattleSessionInputResult::cursor_cancelled);
        finish_player_menu_redraw(*session);
        OL_CHECK(session->phase() == BattleSessionPhase::player_action);
        OL_CHECK(session->player_item_selection() == nullptr);
        OL_CHECK(ranger->header.inventory_count(0U) == 1);

        OL_CHECK(session->handle_key(0x0DU) ==
                 BattleSessionInputResult::action_selected);
        finish_player_item_presentation(*session);
        OL_CHECK(session->handle_key(0x0DU) == BattleSessionInputResult::item_selected);
        OL_CHECK(session->phase() == BattleSessionPhase::player_item_context_present);
        finish_player_item_context_presentation(*session);
        OL_CHECK(session->phase() == BattleSessionPhase::player_targeting_select);
        finish_cursor_presentations(*session);
        OL_CHECK(session->handle_key(0x98U) == BattleSessionInputResult::cursor_changed);
        finish_cursor_presentations(*session);
        OL_CHECK(session->handle_key(0x98U) == BattleSessionInputResult::cursor_changed);
        OL_CHECK((session->active_cursor() == BattlePathCoord{26, 26}));
        finish_cursor_presentations(*session);
        const auto throwing_caller_frame_hash = fnv1a_bytes(framebuffer->pixels());
        OL_CHECK(session->handle_key(0x20U) == BattleSessionInputResult::cursor_selected);
        OL_CHECK(session->phase() == BattleSessionPhase::player_effect_prelude_present);
        OL_CHECK(target.word(role_word::hp) == 200);
        OL_CHECK(target.word(role_word::hurt) == 40);
        OL_CHECK(target.word(role_word::poison) == 10);
        OL_CHECK(random.state() == 1U);
        OL_CHECK(ranger->header.inventory_count(0U) == 1);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 0);
        OL_CHECK(session->take_audio_commands() ==
                 throwing_prelude_audio_commands(30));

        std::uint32_t tick = 900U;
        OL_CHECK(session->render(*framebuffer));
        throwing_prelude_hash = fnv1a_bytes(framebuffer->pixels());
        OL_CHECK(throwing_prelude_hash == throwing_caller_frame_hash);
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::player_effect_prelude_wait);
        session->advance(tick);
        std::size_t prelude_tick_changes = 0U;
        while (session->phase() == BattleSessionPhase::player_effect_prelude_wait &&
               prelude_tick_changes < 20U) {
            session->advance(++tick);
            ++prelude_tick_changes;
        }
        OL_CHECK(prelude_tick_changes == 3U);
        OL_CHECK(session->phase() == BattleSessionPhase::player_magic_frame_present);
        OL_CHECK((session->take_audio_commands() ==
                  std::vector<BattleAudioCommand>{{
                      BattleAudioBank::effect,
                      30,
                      BattleAudioAction::start_loaded}}));

        std::size_t effect_frames = 0U;
        while (session->phase() == BattleSessionPhase::player_magic_frame_present &&
               effect_frames < 100U) {
            OL_CHECK(session->render(*framebuffer));
            if (effect_frames == 0U) {
                throwing_effect_hash = fnv1a_bytes(framebuffer->pixels());
            }
            session->finish_presented_tick(tick);
            OL_CHECK(session->phase() == BattleSessionPhase::player_magic_wait);
            session->advance(tick);
            session->advance(++tick);
            ++effect_frames;
        }
        OL_CHECK(effect_frames == 11U);
        OL_CHECK(session->phase() == BattleSessionPhase::player_damage_frame_present);
        OL_CHECK(target.word(role_word::hp) == 88);
        OL_CHECK(target.word(role_word::hurt) == 99);
        OL_CHECK(target.word(role_word::poison) == 22);
        OL_CHECK(random.state() == 1U);
        OL_CHECK(session->setup().combatants()[1U].damage_value == 112);

        std::size_t damage_frames = 0U;
        while (session->phase() == BattleSessionPhase::player_damage_frame_present &&
               damage_frames < 20U) {
            check_damage_present_state(*session, damage_frames, 1, false);
            OL_CHECK(session->render(*framebuffer));
            if (damage_frames == 0U) {
                throwing_damage_hash = fnv1a_bytes(framebuffer->pixels());
            }
            session->finish_presented_tick(tick);
            OL_CHECK(session->phase() == BattleSessionPhase::player_damage_wait);
            check_damage_wait_state(*session, damage_frames, 1, false);
            session->advance(tick);
            check_damage_wait_state(*session, damage_frames, 1, false);
            session->advance(++tick);
            ++damage_frames;
        }
        OL_CHECK(damage_frames == 10U);
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        check_damage_complete_state(*session);
        OL_CHECK(session->current_actor_slot() == 1U);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 1);
        OL_CHECK(ranger->header.inventory_item(0U).value == -1);
        OL_CHECK(ranger->header.inventory_count(0U) == 0);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::sprite] <
                 2 * kBattleEffectPointerBase);
    }

    const auto hash_path = log_path.parent_path() / "b8-battle-player-items.hash";
    std::ofstream hash_file{hash_path, std::ios::binary | std::ios::trunc};
    hash_file << std::hex << item_menu_hash << '\n' << item_menu_single_hash << '\n'
              << filtered_item_menu_hash << '\n' << item_effect_hash << '\n'
              << throwing_prelude_hash << '\n'
              << throwing_effect_hash << '\n' << throwing_damage_hash << '\n';
    hash_file.close();
    OL_CHECK(item_menu_hash != 0U);
    OL_CHECK(item_menu_single_hash != 0U);
    OL_CHECK(filtered_item_menu_hash != 0U);
    OL_CHECK(throwing_prelude_hash != 0U);
    OL_CHECK(throwing_effect_hash != 0U);
    OL_CHECK(throwing_damage_hash != 0U);
    OL_CHECK(throwing_effect_hash != throwing_prelude_hash);
    OL_CHECK(throwing_damage_hash != throwing_effect_hash);

    openlegend::diagnostics::shutdown_logging();
    std::ifstream log_file{log_path, std::ios::binary};
    const std::string log_text{
        std::istreambuf_iterator<char>{log_file}, std::istreambuf_iterator<char>{}};
    OL_CHECK(log_text.find("battle player item selection ready id=4 slot=0 items=16") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player item effect presented id=4 slot=0 item=10 effects=1") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player item effect acknowledged id=4 slot=0 item=10 effects=1") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player item had no visible effect id=4 slot=0 item=11 consumed=false action_complete=true") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player throwing-weapon target rejected id=4 slot=0 target=26,25") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player throwing-weapon effect ready id=4 slot=0 inventory_slot=0 target=26,26 effect=30 frames=11 state=pending consumed=false") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player throwing-weapon state committed id=4 slot=0 inventory_slot=0 target=26,26 damage=112 consumed=false") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player effect prelude presented id=4 slot=0 wait_tick_changes=3") !=
             std::string::npos);
}

void run_player_status_session_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    const auto log_path =
        openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-player-status.log";
    std::error_code log_error;
    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);

    auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
    initialize_ranger(*ranger, {1, 2, -1, -1, -1, -1});
    auto& actor = ranger->roles[1U];
    auto& status_role = ranger->roles[2U];
    constexpr std::array<std::uint8_t, 5U> kActorName{0xA4U, 0x40U, 0xA4U, 0x42U, 0U};
    constexpr std::array<std::uint8_t, 7U> kStatusName{
        0xA4U, 0x44U, 0xA4U, 0x46U, 0xA4U, 0x48U, 0U};
    actor.name = openlegend::text::decode_big5(openlegend::text::Big5TextView{
        std::span<const std::uint8_t>{kActorName}.first(kActorName.size() - 1U)}).value();
    status_role.name = openlegend::text::decode_big5(openlegend::text::Big5TextView{
        std::span<const std::uint8_t>{kStatusName}.first(kStatusName.size() - 1U)}).value();
    actor.set_word(role_word::physical_power, 0);
    actor.set_word(role_word::mp, 0);
    actor.set_word(role_word::use_poison, 0);
    actor.set_word(role_word::detoxification, 0);
    actor.set_word(role_word::medicine, 0);
    for (std::size_t slot = 0U; slot < role_word::magic_count; ++slot) {
        actor.set_word(role_word::magic_id_begin + slot, 0);
    }

    status_role.set_word(role_word::level, 5);
    status_role.set_word(role_word::experience, 1'234);
    status_role.set_word(role_word::hp, 87);
    status_role.set_word(role_word::maximum_hp, 123);
    status_role.set_word(role_word::hurt, 67);
    status_role.set_word(role_word::poison, 50);
    status_role.set_word(role_word::physical_power, 88);
    status_role.set_word(role_word::mp_type, 3);
    status_role.set_word(role_word::mp, 66);
    status_role.set_word(role_word::maximum_mp, 99);
    status_role.set_word(role_word::attack, 101);
    status_role.set_word(role_word::defence, 102);
    status_role.set_word(role_word::speed, 103);
    status_role.set_word(role_word::medicine, 104);
    status_role.set_word(role_word::use_poison, 105);
    status_role.set_word(role_word::detoxification, 106);
    status_role.set_word(role_word::fist, 107);
    status_role.set_word(role_word::sword, 108);
    status_role.set_word(role_word::knife, 109);
    status_role.set_word(role_word::unusual, 110);
    status_role.set_word(role_word::hidden_weapon, 111);
    status_role.set_word(role_word::iq, 75);
    status_role.set_word(role_word::equipment_begin, 10);
    status_role.set_word(role_word::equipment_begin + 1U, 11);
    status_role.set_word(role_word::practice_item, 12);
    status_role.set_word(role_word::item_experience, 15);
    status_role.set_word(role_word::magic_id_begin, 5);
    status_role.set_word(role_word::magic_level_begin, 800);
    ranger->items[10U].set_word(item_word::add_attack, 7);
    ranger->items[10U].set_word(item_word::add_defence, 5);
    ranger->items[10U].set_word(item_word::add_speed, 3);
    ranger->items[11U].set_word(item_word::add_attack, 11);
    ranger->items[11U].set_word(item_word::add_defence, 13);
    ranger->items[11U].set_word(item_word::add_speed, 17);
    ranger->items[12U].set_word(item_word::magic_id, 5);
    ranger->items[12U].set_word(item_word::need_experience, 30);
    constexpr std::array<std::uint8_t, 5U> kEquipmentName0{
        0xA4U, 0x4AU, 0xA4U, 0x4CU, 0U};
    constexpr std::array<std::uint8_t, 5U> kEquipmentName1{
        0xA4U, 0x4EU, 0xA4U, 0x50U, 0U};
    constexpr std::array<std::uint8_t, 5U> kPracticeName{
        0xA4U, 0x52U, 0xA4U, 0x54U, 0U};
    constexpr std::array<std::uint8_t, 5U> kMagicName{
        0xA4U, 0x56U, 0xA4U, 0x58U, 0U};
    std::ranges::copy(
        kEquipmentName0,
        ranger->items[10U].bytes.begin() + 2U * item_word::secondary_name_begin);
    std::ranges::copy(
        kEquipmentName1,
        ranger->items[11U].bytes.begin() + 2U * item_word::secondary_name_begin);
    std::ranges::copy(
        kPracticeName,
        ranger->items[12U].bytes.begin() + 2U * item_word::secondary_name_begin);
    std::ranges::copy(
        kMagicName,
        ranger->magics[5U].bytes.begin() + magic_word::name_byte);

    status_role.set_word(role_word::experience, 32'769);
    status_role.set_word(role_word::item_experience, 65'535);
    BattleRenderer unsigned_status_renderer{data_root, 0};
    openlegend::render::IndexedFramebuffer unsigned_status_page_0;
    openlegend::render::IndexedFramebuffer unsigned_status_page_1;
    OL_CHECK(unsigned_status_renderer.valid());
    OL_CHECK(unsigned_status_renderer.render_character_status(
        *ranger, 2, 0U, unsigned_status_page_0,
        *openlegend::model::calculate_playthrough_limits({}, 1)));
    OL_CHECK(unsigned_status_renderer.render_character_status(
        *ranger, 2, 1U, unsigned_status_page_1,
        *openlegend::model::calculate_playthrough_limits({}, 1)));
    const auto unsigned_status_page_0_hash = fnv1a_bytes(unsigned_status_page_0.pixels());
    const auto unsigned_status_page_1_hash = fnv1a_bytes(unsigned_status_page_1.pixels());
    if (unsigned_status_page_0_hash != 0xCD9EA20E60D4413EULL) {
        std::cerr << "unsigned_status_page_0_hash=0x" << std::hex
                  << unsigned_status_page_0_hash << std::dec << '\n';
    }
    if (unsigned_status_page_1_hash != 0x7DB20CE65A040D95ULL) {
        std::cerr << "unsigned_status_page_1_hash=0x" << std::hex
                  << unsigned_status_page_1_hash << std::dec << '\n';
    }
    OL_CHECK(unsigned_status_page_0_hash == 0xCD9EA20E60D4413EULL);
    OL_CHECK(unsigned_status_page_1_hash == 0x7DB20CE65A040D95ULL);
    status_role.set_word(role_word::experience, 1'234);
    status_role.set_word(role_word::item_experience, 15);
    const auto status_role_before = status_role;

    auto framebuffer = std::make_unique<openlegend::render::IndexedFramebuffer>();
    openlegend::random::LegacyRandom random{1U};
    auto session = std::make_unique<BattleSession>(
        data_root, *ranger, random, 4, false);
    OL_CHECK(session->valid());
    finish_battle_entry_fade(*session);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(900U);
    for (std::size_t frame = 0U; frame < session->fade_frame_count(); ++frame) {
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(900U);
    }
    session->advance(900U);
    OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(900U);
    finish_player_menu_redraw(*session);
    OL_CHECK(session->phase() == BattleSessionPhase::player_action);
    OL_CHECK(session->player_action_menu().available_count == 5U);
    move_player_action_cursor(*session, BattlePlayerAction::status);
    const auto status_action_cursor = session->player_action_menu().cursor;
    OL_CHECK(session->handle_key(0x20U) == BattleSessionInputResult::action_selected);
    OL_CHECK(session->phase() == BattleSessionPhase::player_status_selection);
    OL_CHECK(session->player_status_count() == 2U);
    OL_CHECK(session->player_status_cursor() == 0U);
    OL_CHECK(session->handle_key(0x9EU) == BattleSessionInputResult::status_changed);
    OL_CHECK(session->player_status_cursor() == 1U);
    OL_CHECK(session->render(*framebuffer));
    const auto status_selection_hash = fnv1a_bytes(framebuffer->pixels());
    OL_CHECK(status_selection_hash != 0U);
    OL_CHECK(session->handle_key(0x1BU) == BattleSessionInputResult::status_cancelled);
    finish_player_menu_redraw(*session);
    OL_CHECK(session->phase() == BattleSessionPhase::player_action);
    OL_CHECK(session->player_action_menu().cursor == status_action_cursor);
    OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 0);

    OL_CHECK(session->handle_key(0x20U) == BattleSessionInputResult::action_selected);
    OL_CHECK(session->handle_key(0x96U) == BattleSessionInputResult::status_selected);
    OL_CHECK(session->phase() == BattleSessionPhase::player_status_page_present);
    OL_CHECK(session->player_status_role_id() == 1);
    OL_CHECK(session->player_status_party_count() == 2U);
    OL_CHECK(session->player_status_page() == 0U);
    OL_CHECK(session->render(*framebuffer));
    const auto status_page_0_hash = fnv1a_bytes(framebuffer->pixels());
    session->finish_presented_tick(901U);
    OL_CHECK(session->phase() == BattleSessionPhase::player_status_page_wait);
    OL_CHECK(session->handle_key(0U) == BattleSessionInputResult::ignored);
    OL_CHECK(session->handle_key('A') == BattleSessionInputResult::ignored);
    OL_CHECK(session->handle_key(0x9CU) == BattleSessionInputResult::status_page_advanced);
    OL_CHECK(session->phase() == BattleSessionPhase::player_status_page_present);
    OL_CHECK(session->player_status_page() == 1U);
    OL_CHECK(session->render(*framebuffer));
    const auto status_page_1_hash = fnv1a_bytes(framebuffer->pixels());
    OL_CHECK(status_page_0_hash != 0U && status_page_1_hash != 0U);
    session->finish_presented_tick(902U);
    OL_CHECK(session->phase() == BattleSessionPhase::player_status_page_wait);
    OL_CHECK(session->handle_key(0x9CU) == BattleSessionInputResult::status_page_advanced);
    OL_CHECK(session->player_status_page() == 2U);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(903U);
    OL_CHECK(session->handle_key(0x98U) == BattleSessionInputResult::status_page_advanced);
    OL_CHECK(session->player_status_role_id() == 2);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(904U);
    OL_CHECK(session->handle_key(0x1BU) == BattleSessionInputResult::status_closed);
    finish_player_menu_redraw(*session);
    OL_CHECK(session->phase() == BattleSessionPhase::player_action);
    OL_CHECK(session->player_action_menu().cursor == status_action_cursor);
    OL_CHECK(session->player_action_menu().selected_action == -1);
    OL_CHECK(session->current_actor_slot() == 0U);
    OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 0);

    constexpr std::array<std::uint8_t, 2U> kAdditionalStatusConfirmKeys{0x0DU, 0x20U};
    std::uint32_t status_tick = 905U;
    for (const auto confirm_key : kAdditionalStatusConfirmKeys) {
        OL_CHECK(session->handle_key(0x20U) == BattleSessionInputResult::action_selected);
        OL_CHECK(session->handle_key(confirm_key) == BattleSessionInputResult::status_selected);
        OL_CHECK(session->player_status_role_id() == 1);
        OL_CHECK(session->player_status_party_count() == 2U);
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(status_tick++);
        OL_CHECK(session->handle_key(0x9CU) ==
                 BattleSessionInputResult::status_page_advanced);
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(status_tick++);
        OL_CHECK(session->handle_key(confirm_key) == BattleSessionInputResult::status_closed);
        finish_player_menu_redraw(*session);
        OL_CHECK(session->phase() == BattleSessionPhase::player_action);
        OL_CHECK(session->player_action_menu().cursor == status_action_cursor);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::action_done] == 0);
    }
    OL_CHECK(status_role == status_role_before);
    OL_CHECK(random.state() == 1U);
    status_role.hp = status_role.maximum_hp = 5'000'000'000'000;
    const auto wide_status_before = status_role;
    OL_CHECK(session->handle_key(0x20U) == BattleSessionInputResult::action_selected);
    OL_CHECK(session->handle_key(0x0DU) == BattleSessionInputResult::status_selected);
    for (std::uint8_t page = 0U; page < 3U; ++page) {
        OL_CHECK(session->player_status_page() == page);
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(status_tick++);
        OL_CHECK(session->handle_key(page < 2U ? 0x9CU : 0x1BU) == (page < 2U
            ? BattleSessionInputResult::status_page_advanced : BattleSessionInputResult::status_closed));
    }
    finish_player_menu_redraw(*session);
    OL_CHECK(session->phase() == BattleSessionPhase::player_action);
    OL_CHECK(status_role == wide_status_before);
    OL_CHECK(random.state() == 1U);

    const auto hash_path =
        openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-player-status.hash";
    std::ofstream hash_file{hash_path, std::ios::binary | std::ios::trunc};
    OL_CHECK(hash_file.good());
    hash_file << "status_selection=0x" << std::hex << status_selection_hash << '\n';
    hash_file << "status_page_0=0x" << std::hex << status_page_0_hash << '\n';
    hash_file << "status_page_1=0x" << std::hex << status_page_1_hash << '\n';
    hash_file.close();
    OL_CHECK(hash_file.good());

    openlegend::diagnostics::shutdown_logging();
    std::ifstream log_file{log_path, std::ios::binary};
    const std::string log_text{
        std::istreambuf_iterator<char>{log_file}, std::istreambuf_iterator<char>{}};
    OL_CHECK(log_text.find("battle player status selection ready id=4 slot=0 party=2") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player status cursor id=4 slot=0 cursor=1") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player status selection cancelled id=4 slot=0") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player status selected id=4 slot=0 side=0 role=1") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player status page presented id=4 slot=0 role=1 page=0") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player status page presented id=4 slot=0 role=1 page=1") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player status closed id=4 slot=0 role=2") !=
             std::string::npos);
}

void run_player_attack_session_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    const auto log_path =
        openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-player-attacks.log";
    std::error_code log_error;
    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);

    auto framebuffer = std::make_unique<openlegend::render::IndexedFramebuffer>();
    const auto run_case = [&](const std::int16_t area_type,
                              const std::uint32_t initial_tick,
                              const bool attack_twice,
                              const std::int16_t initial_experience,
                              const std::array<bool, 5>& direction_states,
                              const std::int16_t expected_direction,
                              const std::uint8_t expected_clear_key,
                              const bool finish_attack,
                              const std::size_t magic_slot = 0U,
                              const std::int16_t first_empty_id = -1) {
        auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
        initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
        auto& actor = ranger->roles[1U];
        auto& enemy = ranger->roles[3U];
        actor.set_word(role_word::hp, 500);
        actor.set_word(role_word::maximum_hp, 500);
        actor.set_word(role_word::mp, 20);
        actor.set_word(role_word::maximum_mp, 20);
        actor.set_word(role_word::physical_power, 100);
        actor.set_word(role_word::attack, 50);
        actor.set_word(role_word::speed, 0);
        if (magic_slot != 0U) {
            actor.magic_ids[0U] = openlegend::model::MagicId{first_empty_id};
        }
        actor.set_word(role_word::magic_id_begin + magic_slot, 5);
        actor.set_word(role_word::magic_level_begin + magic_slot, initial_experience);
        actor.set_word(role_word::attack_twice, attack_twice ? 1 : 0);
        actor.set_word(role_word::frame_begin, 2);
        actor.set_word(role_word::frame_begin + 5U, 1);
        actor.set_word(role_word::frame_begin + 10U, 1);
        enemy.set_word(role_word::hp, 5'000);
        enemy.set_word(role_word::maximum_hp, 5'000);
        enemy.set_word(role_word::defence, 0);
        enemy.set_word(role_word::anti_poison, 100);
        auto& magic = ranger->magics[5U];
        magic.set_word(magic_word::sound_id, 7);
        magic.set_word(magic_word::magic_type, 0);
        magic.set_word(magic_word::effect_id, 0);
        magic.set_word(magic_word::hurt_type, 0);
        magic.set_word(magic_word::attack_area_type, area_type);
        magic.set_word(magic_word::need_mp, 5);
        magic.set_word(magic_word::attack_begin + 2U, 20);
        magic.set_word(magic_word::attack_begin + 3U, 20);
        magic.set_word(magic_word::select_distance_begin + 2U, 2);
        magic.set_word(magic_word::attack_distance_begin + 2U, 0);

        const openlegend::model::NewGamePlusConfiguration configuration{
            .enabled = magic_slot != 0U};
        openlegend::random::LegacyRandom random{1U};
        auto session = std::make_unique<BattleSession>(
            data_root, *ranger, random, 4, false, BattleRenderState{},
            nullptr, nullptr, nullptr, configuration);
        OL_CHECK(session->valid());
        finish_battle_entry_fade(*session);
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(initial_tick);
        for (std::size_t frame = 0U; frame < session->fade_frame_count(); ++frame) {
            OL_CHECK(session->render(*framebuffer));
            session->finish_presented_tick(initial_tick);
        }
        session->advance(initial_tick);
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(initial_tick);
        finish_player_menu_redraw(*session);
        OL_CHECK(session->phase() == BattleSessionPhase::player_action);
        OL_CHECK(session->player_action_menu().available[0U] == 0);
        OL_CHECK(session->player_action_menu().available[1U] == 1);
        OL_CHECK(session->player_action_menu().cursor == 0U);
        OL_CHECK(session->handle_key(0x0DU) ==
                 BattleSessionInputResult::action_selected);

        if (magic_slot != 0U) {
            OL_CHECK(session->phase() == BattleSessionPhase::player_magic_selection);
            if (!session->valid() ||
                session->phase() != BattleSessionPhase::player_magic_selection) {
                return;
            }
            const auto selection_random_state = random.state();
            OL_CHECK(session->render(*framebuffer));
            session->finish_presented_tick(initial_tick);
            OL_CHECK(session->handle_key(0x0DU) == BattleSessionInputResult::magic_selected);
            OL_CHECK(session->selected_magic_slot() == static_cast<std::int16_t>(magic_slot));
            OL_CHECK(random.state() == selection_random_state);
        }

        if (area_type == 0 || area_type == 3) {
            OL_CHECK(session->phase() == BattleSessionPhase::player_targeting_select);
            finish_cursor_presentations(*session);
            if (area_type == 0 && magic_slot == 0U) {
                OL_CHECK(session->handle_key(0x1BU) ==
                         BattleSessionInputResult::cursor_cancelled);
                finish_player_menu_redraw(*session);
                OL_CHECK(session->phase() == BattleSessionPhase::player_action);
                OL_CHECK(session->player_action_menu().cursor == 0U);
                OL_CHECK(session->handle_key(0x0DU) ==
                         BattleSessionInputResult::action_selected);
                OL_CHECK(session->phase() ==
                         BattleSessionPhase::player_targeting_select);
                finish_cursor_presentations(*session);
            }
            OL_CHECK(session->handle_key(0x98U) ==
                     BattleSessionInputResult::cursor_changed);
            finish_cursor_presentations(*session);
            OL_CHECK(session->handle_key(0x98U) ==
                     BattleSessionInputResult::cursor_changed);
            OL_CHECK((session->active_cursor() == BattlePathCoord{26, 26}));
            finish_cursor_presentations(*session);
            OL_CHECK(session->handle_key(0x20U) ==
                     BattleSessionInputResult::cursor_selected);
            OL_CHECK((session->selected_player_target() == BattlePathCoord{26, 26}));
        } else if (area_type == 1) {
            OL_CHECK(session->phase() == BattleSessionPhase::player_attack_direction);
            OL_CHECK(session->cursor_selection_uses_key_states());
            OL_CHECK(expected_direction >= 0 && expected_clear_key != 0U);
            OL_CHECK(session->handle_key(expected_clear_key) ==
                     BattleSessionInputResult::ignored);
            OL_CHECK(session->handle_key(0x1BU) == BattleSessionInputResult::ignored);
            if (finish_attack) {
                session->set_cursor_selection_input_states(
                    direction_states[0U],
                    direction_states[1U],
                    direction_states[2U],
                    direction_states[3U],
                    direction_states[4U]);
            }
            OL_CHECK(session->render(*framebuffer));
            OL_CHECK(fnv1a_bytes(framebuffer->pixels()) !=
                     fnv1a_bytes(openlegend::render::IndexedFramebuffer{}.pixels()));
            session->finish_presented_tick(initial_tick);
            if (!finish_attack) {
                OL_CHECK(session->phase() ==
                         BattleSessionPhase::player_attack_direction);
                OL_CHECK(session->take_clear_cursor_selection_key_request() == 0U);
                session->set_cursor_selection_input_states(
                    direction_states[0U],
                    direction_states[1U],
                    direction_states[2U],
                    direction_states[3U],
                    direction_states[4U]);
                session->advance(initial_tick);
            }
            OL_CHECK(session->take_clear_cursor_selection_key_request() ==
                     expected_clear_key);
            OL_CHECK(session->take_clear_cursor_selection_key_request() == 0U);
            OL_CHECK(session->setup().combatants()[0U]
                         .words[combatant_word::initial_mode] == expected_direction);
            if (!finish_attack) {
                return;
            }
        } else {
            OL_CHECK(area_type == 2);
        }

        OL_CHECK(session->phase() == BattleSessionPhase::player_magic_frame_present);
        OL_CHECK(enemy.word(role_word::hp) < 5'000);
        std::uint32_t tick = initial_tick;
        std::size_t iterations = 0U;
        std::size_t level_wait_tick_changes = 0U;
        while (session->phase() != BattleSessionPhase::actor_present &&
               iterations < 3U) {
            OL_CHECK(session->phase() == BattleSessionPhase::player_magic_frame_present);
            OL_CHECK(session->take_audio_commands() ==
                     immediate_magic_audio_commands(7, 0));
            std::size_t magic_frames = 0U;
            while (session->phase() ==
                       BattleSessionPhase::player_magic_frame_present &&
                   magic_frames < 20U) {
                OL_CHECK(session->render(*framebuffer));
                session->finish_presented_tick(tick);
                OL_CHECK(session->phase() == BattleSessionPhase::player_magic_wait);
                session->advance(tick);
                session->advance(++tick);
                ++magic_frames;
            }
            OL_CHECK(magic_frames == 10U);
            OL_CHECK(session->phase() ==
                     BattleSessionPhase::player_damage_frame_present);
            std::size_t damage_frames = 0U;
            while (session->phase() ==
                       BattleSessionPhase::player_damage_frame_present &&
                   damage_frames < 20U) {
                OL_CHECK(session->render(*framebuffer));
                session->finish_presented_tick(tick);
                OL_CHECK(session->phase() == BattleSessionPhase::player_damage_wait);
                session->advance(tick);
                session->advance(++tick);
                ++damage_frames;
            }
            OL_CHECK(damage_frames == 10U);
            OL_CHECK(session->phase() ==
                     BattleSessionPhase::player_attack_commit_present);
            OL_CHECK(session->render(*framebuffer));
            session->finish_presented_tick(tick);
            OL_CHECK(session->phase() ==
                     BattleSessionPhase::player_attack_commit_wait);
            session->advance(tick);
            OL_CHECK(session->phase() ==
                     BattleSessionPhase::player_attack_commit_wait);
            session->advance(++tick);
            ++iterations;
            if (session->phase() == BattleSessionPhase::player_attack_level_present) {
                OL_CHECK(actor.word(role_word::mp) == 20);
                OL_CHECK(session->render(*framebuffer));
                OL_CHECK(fnv1a_bytes(framebuffer->pixels()) ==
                         0xab3664f66fe0ad56ULL);
                session->finish_presented_tick(tick);
                OL_CHECK(session->phase() ==
                         BattleSessionPhase::player_attack_level_wait);
                OL_CHECK(actor.word(role_word::mp) == 20);
                session->advance(tick);
                while (session->phase() ==
                           BattleSessionPhase::player_attack_level_wait &&
                       level_wait_tick_changes < 20U) {
                    session->advance(++tick);
                    if (session->phase() ==
                        BattleSessionPhase::player_attack_level_wait) {
                        OL_CHECK(actor.word(role_word::mp) == 20);
                    }
                    ++level_wait_tick_changes;
                }
                OL_CHECK(actor.word(role_word::mp) == 15);
            }
        }
        const auto expected_iterations = attack_twice ? 2U : 1U;
        OL_CHECK(iterations == expected_iterations);
        OL_CHECK(level_wait_tick_changes ==
                 (initial_experience == 299 ? 13U : 0U));
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session->current_actor_slot() == 1U);
        const auto expected_mp = attack_twice
            ? static_cast<std::int16_t>(initial_experience == 299 ? 5 : 10)
            : static_cast<std::int16_t>(15);
        OL_CHECK(actor.word(role_word::mp) == expected_mp);
        OL_CHECK(actor.word(role_word::physical_power) == 97);
        OL_CHECK(actor.word(role_word::magic_level_begin + magic_slot) >=
                 initial_experience + static_cast<std::int16_t>(expected_iterations));
        OL_CHECK(actor.word(role_word::magic_level_begin + magic_slot) <=
                 initial_experience +
                     static_cast<std::int16_t>(2U * expected_iterations));
        if (magic_slot != 0U) {
            OL_CHECK(actor.magic_ids[0U].value == first_empty_id);
            OL_CHECK(actor.magic_levels[0U] == 0);
        }
        OL_CHECK(session->setup().combatants()[0U]
                     .words[combatant_word::action_done] == 1);
        OL_CHECK(session->setup().combatants()[0U]
                     .reward_experience >=
                 static_cast<std::int16_t>(2U * expected_iterations));
    };

    run_case(0, 800U, false, 250, {}, -1, 0U, true);
    run_case(1, 900U, true, 250, {true, true, true, true, true}, 3, 0x98U, true);
    run_case(1, 925U, false, 250, {false, true, true, true, true}, 1, 0x9CU, false);
    run_case(1, 950U, false, 250, {false, false, true, true, true}, 2, 0x9AU, false);
    run_case(1, 975U, false, 250, {false, false, false, true, true}, 0, 0x9EU, false);
    run_case(2, 1'000U, true, 299, {}, -1, 0U, true);
    run_case(3, 1'100U, false, 250, {}, -1, 0U, true);
    run_case(0, 1'200U, false, 250, {}, -1, 0U, true, 2U);
    run_case(0, 1'300U, false, 250, {}, -1, 0U, true, 9U);
    run_case(0, 1'400U, false, 250, {}, -1, 0U, true, 2U, 0);
    run_case(0, 1'500U, false, 250, {}, -1, 0U, true, 9U, 0);

    auto delayed_ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
    initialize_ranger(*delayed_ranger, {0, 2, 3, -1, -1, -1});
    auto& delayed_actor = delayed_ranger->roles[1U];
    auto& delayed_enemy = delayed_ranger->roles[3U];
    delayed_actor.set_word(role_word::hp, 500);
    delayed_actor.set_word(role_word::maximum_hp, 500);
    delayed_actor.set_word(role_word::mp, 20);
    delayed_actor.set_word(role_word::maximum_mp, 20);
    delayed_actor.set_word(role_word::physical_power, 100);
    delayed_actor.set_word(role_word::attack, 50);
    delayed_actor.set_word(role_word::magic_id_begin, 5);
    delayed_actor.set_word(role_word::magic_level_begin, 200);
    delayed_actor.set_word(role_word::frame_begin, 2);
    delayed_actor.set_word(role_word::frame_begin + 1U, 3);
    delayed_actor.set_word(role_word::frame_begin + 2U, 4);
    delayed_actor.set_word(role_word::frame_begin + 7U, 3);
    delayed_actor.set_word(role_word::frame_begin + 12U, 5);
    delayed_enemy.set_word(role_word::hp, 5'000);
    delayed_enemy.set_word(role_word::maximum_hp, 5'000);
    delayed_enemy.set_word(role_word::defence, 0);
    auto& delayed_magic = delayed_ranger->magics[5U];
    delayed_magic.set_word(magic_word::sound_id, 7);
    delayed_magic.set_word(magic_word::magic_type, 2);
    delayed_magic.set_word(magic_word::effect_id, 2);
    delayed_magic.set_word(magic_word::hurt_type, 0);
    delayed_magic.set_word(magic_word::attack_area_type, 2);
    delayed_magic.set_word(magic_word::need_mp, 5);
    delayed_magic.set_word(magic_word::attack_begin + 2U, 20);
    delayed_magic.set_word(magic_word::select_distance_begin + 2U, 2);
    delayed_magic.set_word(magic_word::attack_distance_begin + 2U, 2);

    openlegend::random::LegacyRandom delayed_random{1U};
    BattleSession delayed_session{
        data_root, *delayed_ranger, delayed_random, 4, false};
    OL_CHECK(delayed_session.valid());
    finish_battle_entry_fade(delayed_session);
    OL_CHECK(delayed_session.render(*framebuffer));
    delayed_session.finish_presented_tick(1'150U);
    for (std::size_t frame = 0U;
         frame < delayed_session.fade_frame_count();
         ++frame) {
        OL_CHECK(delayed_session.render(*framebuffer));
        delayed_session.finish_presented_tick(1'150U);
    }
    delayed_session.advance(1'150U);
    OL_CHECK(delayed_session.render(*framebuffer));
    delayed_session.finish_presented_tick(1'150U);
    finish_player_menu_redraw(delayed_session);
    OL_CHECK(delayed_session.phase() == BattleSessionPhase::player_action);
    OL_CHECK(delayed_session.handle_key(0x0DU) ==
             BattleSessionInputResult::action_selected);
    OL_CHECK(delayed_session.phase() ==
             BattleSessionPhase::player_magic_frame_present);
    OL_CHECK((delayed_session.take_audio_commands() ==
              std::vector<BattleAudioCommand>{
                  {BattleAudioBank::attack, 7, BattleAudioAction::load},
                  {BattleAudioBank::effect, 2, BattleAudioAction::load}}));

    std::uint32_t delayed_tick = 1'150U;
    const auto finish_delayed_frame = [&] {
        OL_CHECK(delayed_session.render(*framebuffer));
        delayed_session.finish_presented_tick(delayed_tick);
        OL_CHECK(delayed_session.phase() == BattleSessionPhase::player_magic_wait);
        delayed_session.advance(delayed_tick);
        delayed_session.advance(++delayed_tick);
        OL_CHECK(delayed_session.phase() ==
                 BattleSessionPhase::player_magic_frame_present);
    };
    finish_delayed_frame();
    OL_CHECK(delayed_session.take_audio_commands().empty());
    finish_delayed_frame();
    OL_CHECK((delayed_session.take_audio_commands() ==
              std::vector<BattleAudioCommand>{{
                  BattleAudioBank::effect,
                  2,
                  BattleAudioAction::start_loaded}}));
    finish_delayed_frame();
    OL_CHECK(delayed_session.take_audio_commands().empty());
    finish_delayed_frame();
    OL_CHECK((delayed_session.take_audio_commands() ==
              std::vector<BattleAudioCommand>{{
                  BattleAudioBank::attack,
                  7,
                  BattleAudioAction::start_loaded}}));

    auto cancel_ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
    initialize_ranger(*cancel_ranger, {0, 2, 3, -1, -1, -1});
    auto& cancel_actor = cancel_ranger->roles[1U];
    cancel_actor.set_word(role_word::hp, 100);
    cancel_actor.set_word(role_word::maximum_hp, 100);
    cancel_actor.set_word(role_word::mp, 100);
    cancel_actor.set_word(role_word::maximum_mp, 100);
    cancel_actor.set_word(role_word::physical_power, 100);
    cancel_actor.set_word(role_word::magic_id_begin, 5);
    cancel_actor.set_word(role_word::magic_id_begin + 1U, 6);
    cancel_actor.set_word(role_word::magic_level_begin, 100);
    cancel_actor.set_word(role_word::magic_level_begin + 1U, 100);
    std::int16_t cancelled_legacy_magic_slot = 2;
    openlegend::random::LegacyRandom cancel_random{1U};
    BattleSession cancel_session{
        data_root,
        *cancel_ranger,
        cancel_random,
        4,
        false,
        BattleRenderState{},
        nullptr,
        nullptr,
        &cancelled_legacy_magic_slot};
    OL_CHECK(cancel_session.valid());
    finish_battle_entry_fade(cancel_session);
    OL_CHECK(cancel_session.render(*framebuffer));
    cancel_session.finish_presented_tick(1'175U);
    for (std::size_t frame = 0U;
         frame < cancel_session.fade_frame_count();
         ++frame) {
        OL_CHECK(cancel_session.render(*framebuffer));
        cancel_session.finish_presented_tick(1'175U);
    }
    cancel_session.advance(1'175U);
    OL_CHECK(cancel_session.render(*framebuffer));
    cancel_session.finish_presented_tick(1'175U);
    finish_player_menu_redraw(cancel_session);
    OL_CHECK(cancel_session.handle_key(0x0DU) ==
             BattleSessionInputResult::action_selected);
    OL_CHECK(cancel_session.phase() == BattleSessionPhase::player_magic_selection);
    OL_CHECK(cancelled_legacy_magic_slot == 0);
    OL_CHECK(cancel_session.handle_key(0x1BU) == BattleSessionInputResult::ignored);
    OL_CHECK(cancel_session.render(*framebuffer));
    cancel_session.finish_presented_tick(1'175U);
    OL_CHECK(cancel_session.handle_key(0x1BU) ==
             BattleSessionInputResult::magic_cancelled);
    OL_CHECK(cancelled_legacy_magic_slot == 0);

    openlegend::diagnostics::shutdown_logging();
    std::ifstream log_file{log_path, std::ios::binary};
    const std::string log_text{
        std::istreambuf_iterator<char>{log_file}, std::istreambuf_iterator<char>{}};
    OL_CHECK(log_text.find("battle player attack ready id=4") != std::string::npos);
    OL_CHECK(log_text.find("battle player attack direction selected id=4") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player attack iteration ready id=4") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player attack commit frame presented id=4") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "iteration=1 area_type=2 hits=1 damage_kind=1 frames=10") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "iteration=1 cost_scale=4 level_up=false") != std::string::npos);
    OL_CHECK(log_text.find("battle player attack iteration committed id=4") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player attack complete id=4") != std::string::npos);
}

void run_ai_attack_session_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    const auto log_path =
        openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-ai-attack.log";
    std::error_code log_error;
    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);

    auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
    initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
    auto& actor = ranger->roles[1U];
    auto& enemy = ranger->roles[3U];
    actor.set_word(role_word::hp, 500);
    actor.set_word(role_word::maximum_hp, 500);
    actor.set_word(role_word::mp, 20);
    actor.set_word(role_word::maximum_mp, 20);
    actor.set_word(role_word::physical_power, 100);
    actor.set_word(role_word::attack, 50);
    actor.set_word(role_word::speed, 0);
    actor.set_word(role_word::magic_id_begin, 5);
    actor.set_word(role_word::magic_level_begin, 299);
    actor.set_word(role_word::frame_begin, 2);
    actor.set_word(role_word::frame_begin + 5U, 1);
    actor.set_word(role_word::frame_begin + 10U, 1);
    enemy.set_word(role_word::hp, 5'000);
    enemy.set_word(role_word::maximum_hp, 5'000);
    enemy.set_word(role_word::defence, 0);
    enemy.set_word(role_word::anti_poison, 100);
    auto& magic = ranger->magics[5U];
    magic.set_word(magic_word::sound_id, 7);
    magic.set_word(magic_word::magic_type, 0);
    magic.set_word(magic_word::effect_id, 0);
    magic.set_word(magic_word::hurt_type, 0);
    magic.set_word(magic_word::attack_area_type, 1);
    magic.set_word(magic_word::need_mp, 5);
    magic.set_word(magic_word::attack_begin + 2U, 20);
    magic.set_word(magic_word::attack_begin + 3U, 20);
    magic.set_word(magic_word::select_distance_begin + 2U, 2);
    magic.set_word(magic_word::attack_distance_begin + 2U, 0);

    openlegend::random::LegacyRandom random{1U};
    auto session = std::make_unique<BattleSession>(
        data_root, *ranger, random, 4, false);
    auto framebuffer = std::make_unique<openlegend::render::IndexedFramebuffer>();
    OL_CHECK(session->valid());
    finish_battle_entry_fade(*session);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(1'200U);
    for (std::size_t frame = 0U; frame < session->fade_frame_count(); ++frame) {
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(1'200U);
    }
    session->setup().enable_automatic_mode();
    session->advance(1'200U);
    OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
    OL_CHECK(session->setup().combatants()[0U].words[combatant_word::role_id] == 1);
    const auto initial_attack_counter = session->setup().combatants()[0U]
                                            .reward_experience;
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(1'200U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_action);
    // 0x329B9 present -> 0x329F9 AI: no intervening BIOS wait.
    OL_CHECK(session->needs_immediate_frame(1'200U));
    session->advance(1'200U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_prelude_present);
    OL_CHECK(session->needs_immediate_frame(1'200U));
    OL_CHECK(session->render(*framebuffer));
    const auto ai_prelude_hash = fnv1a_bytes(framebuffer->pixels());
    session->finish_presented_tick(1'200U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_wait);
    OL_CHECK(!session->needs_immediate_frame(1'200U));
    session->advance(1'200U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_wait);
    const auto actor_hp_before_ai_wait = actor.word(role_word::hp);
    actor.set_word(role_word::hp, 1);
    OL_CHECK(session->render(*framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer->pixels()) == ai_prelude_hash);
    actor.set_word(role_word::hp, actor_hp_before_ai_wait);
    for (std::uint32_t tick = 1'201U; tick < 1'208U; ++tick) {
        session->advance(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_wait);
        OL_CHECK(!session->needs_immediate_frame(tick));
    }
    session->advance(1'208U);
    OL_CHECK(session->valid());
    OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_frame_present);
    OL_CHECK(session->setup().combatants()[0U].words[combatant_word::initial_mode] == 3);
    OL_CHECK(enemy.word(role_word::hp) < 5'000);
    OL_CHECK(session->take_audio_commands() ==
             immediate_magic_audio_commands(7, 0));

    std::uint32_t tick = 1'208U;
    std::size_t magic_frames = 0U;
    std::uint64_t first_magic_hash = 0U;
    while (session->phase() == BattleSessionPhase::ai_magic_frame_present &&
           magic_frames < 20U) {
        OL_CHECK(session->render(*framebuffer));
        if (magic_frames == 0U) {
            first_magic_hash = fnv1a_bytes(framebuffer->pixels());
        }
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_wait);
        session->advance(tick);
        session->advance(++tick);
        ++magic_frames;
    }
    OL_CHECK(magic_frames == 10U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_frame_present);

    std::size_t damage_frames = 0U;
    std::uint64_t first_damage_hash = 0U;
    while (session->phase() == BattleSessionPhase::ai_damage_frame_present &&
           damage_frames < 20U) {
        OL_CHECK(session->render(*framebuffer));
        if (damage_frames == 0U) {
            first_damage_hash = fnv1a_bytes(framebuffer->pixels());
        }
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_wait);
        session->advance(tick);
        session->advance(++tick);
        ++damage_frames;
    }
    OL_CHECK(damage_frames == 10U);
    const auto attack_counter_after_damage = session->setup().combatants()[0U]
                                                 .reward_experience;
    OL_CHECK(attack_counter_after_damage > initial_attack_counter);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_attack_commit_present);
    OL_CHECK(session->render(*framebuffer));
    const auto commit_hash = fnv1a_bytes(framebuffer->pixels());
    session->finish_presented_tick(tick);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_attack_commit_wait);
    session->advance(tick);
    session->advance(++tick);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_attack_level_present);
    OL_CHECK(actor.word(role_word::mp) == 20);
    magic.set_word(magic_word::need_mp, 30);
    OL_CHECK(session->render(*framebuffer));
    const auto level_hash = fnv1a_bytes(framebuffer->pixels());
    session->finish_presented_tick(tick);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_attack_level_wait);
    OL_CHECK(actor.word(role_word::mp) == 20);
    session->advance(tick);
    std::size_t level_wait_tick_changes = 0U;
    while (session->phase() == BattleSessionPhase::ai_attack_level_wait &&
           level_wait_tick_changes < 20U) {
        session->advance(++tick);
        if (session->phase() == BattleSessionPhase::ai_attack_level_wait) {
            OL_CHECK(actor.word(role_word::mp) == 20);
        }
        ++level_wait_tick_changes;
    }
    OL_CHECK(level_wait_tick_changes == 13U);
    OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
    OL_CHECK(session->current_actor_slot() == 1U);
    OL_CHECK(actor.word(role_word::mp) == 0);
    OL_CHECK(actor.word(role_word::physical_power) == 97);
    OL_CHECK(actor.word(role_word::magic_level_begin) >= 300);
    OL_CHECK(actor.word(role_word::magic_level_begin) <= 301);
    OL_CHECK(session->setup().combatants()[0U]
                 .words[combatant_word::action_done] == 1);
    const auto final_attack_counter = session->setup().combatants()[0U]
                                          .reward_experience;
    OL_CHECK(final_attack_counter == attack_counter_after_damage + 2);
    OL_CHECK(random.state() == 3'655'513'600U);
    OL_CHECK(ai_prelude_hash != 0U);
    OL_CHECK(first_magic_hash == 0xe1d1b3cff84bc0c4ULL);
    OL_CHECK(first_damage_hash != 0U && first_damage_hash != first_magic_hash);
    OL_CHECK(commit_hash == 0xdbee20f394fd7219ULL);
    OL_CHECK(level_hash == 0xe40df81b7c10678cULL);

    auto movement_ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
    initialize_ranger(*movement_ranger, {0, 2, 3, -1, -1, -1});
    auto& movement_actor = movement_ranger->roles[1U];
    auto& movement_enemy = movement_ranger->roles[3U];
    movement_actor.set_word(role_word::hp, 500);
    movement_actor.set_word(role_word::maximum_hp, 500);
    movement_actor.set_word(role_word::mp, 20);
    movement_actor.set_word(role_word::maximum_mp, 20);
    movement_actor.set_word(role_word::physical_power, 100);
    movement_actor.set_word(role_word::attack, 50);
    movement_actor.set_word(role_word::speed, 30);
    movement_actor.set_word(role_word::magic_id_begin, 5);
    movement_actor.set_word(role_word::magic_level_begin, 250);
    movement_actor.set_word(role_word::frame_begin, 2);
    movement_actor.set_word(role_word::frame_begin + 5U, 1);
    movement_actor.set_word(role_word::frame_begin + 10U, 1);
    movement_enemy.set_word(role_word::hp, 5'000);
    movement_enemy.set_word(role_word::maximum_hp, 5'000);
    movement_enemy.set_word(role_word::defence, 0);
    movement_enemy.set_word(role_word::anti_poison, 100);
    auto& movement_magic = movement_ranger->magics[5U];
    movement_magic.set_word(magic_word::sound_id, 7);
    movement_magic.set_word(magic_word::magic_type, 0);
    movement_magic.set_word(magic_word::effect_id, 0);
    movement_magic.set_word(magic_word::hurt_type, 0);
    movement_magic.set_word(magic_word::attack_area_type, 0);
    movement_magic.set_word(magic_word::need_mp, 5);
    movement_magic.set_word(magic_word::attack_begin + 2U, 20);
    movement_magic.set_word(magic_word::attack_begin + 3U, 20);
    movement_magic.set_word(magic_word::select_distance_begin + 2U, 1);
    movement_magic.set_word(magic_word::attack_distance_begin + 2U, 0);

    openlegend::random::LegacyRandom movement_random{1U};
    std::int16_t movement_legacy_magic_slot = 9;
    auto movement_session = std::make_unique<BattleSession>(
        data_root,
        *movement_ranger,
        movement_random,
        4,
        false,
        BattleRenderState{},
        nullptr,
        nullptr,
        &movement_legacy_magic_slot);
    OL_CHECK(movement_session->valid());
    finish_battle_entry_fade(*movement_session);
    OL_CHECK(movement_session->render(*framebuffer));
    movement_session->finish_presented_tick(1'300U);
    for (std::size_t frame = 0U;
         frame < movement_session->fade_frame_count();
         ++frame) {
        OL_CHECK(movement_session->render(*framebuffer));
        movement_session->finish_presented_tick(1'300U);
    }
    movement_session->setup().enable_automatic_mode();
    movement_session->advance(1'300U);
    OL_CHECK(movement_session->phase() == BattleSessionPhase::actor_present);
    OL_CHECK(movement_session->setup().combatants()[0U]
                 .round_value == 2);
    OL_CHECK(movement_session->render(*framebuffer));
    movement_session->finish_presented_tick(1'300U);
    movement_session->advance(1'300U);
    OL_CHECK(movement_session->phase() == BattleSessionPhase::ai_prelude_present);
    OL_CHECK(movement_session->render(*framebuffer));
    movement_session->finish_presented_tick(1'300U);
    for (std::uint32_t movement_tick = 1'301U;
         movement_tick < 1'308U;
         ++movement_tick) {
        movement_session->advance(movement_tick);
        OL_CHECK(movement_session->phase() == BattleSessionPhase::ai_wait);
    }
    movement_session->advance(1'308U);
    OL_CHECK(movement_session->phase() ==
             BattleSessionPhase::ai_movement_step_present);
    OL_CHECK(movement_legacy_magic_slot == 0);
    OL_CHECK(movement_session->selected_magic_slot() == 0);
    OL_CHECK((BattlePathCoord{
                  movement_session->setup().combatants()[0U]
                      .words[combatant_word::x],
                  movement_session->setup().combatants()[0U]
                      .words[combatant_word::y]} ==
              BattlePathCoord{26, 25}));
    OL_CHECK(movement_enemy.word(role_word::hp) == 5'000);
    OL_CHECK(movement_session->render(*framebuffer));
    movement_session->finish_presented_tick(1'308U);
    OL_CHECK(movement_session->phase() == BattleSessionPhase::ai_movement_wait);
    OL_CHECK(!movement_session->needs_immediate_frame(1'308U));
    movement_session->advance(1'308U);
    OL_CHECK(movement_session->phase() == BattleSessionPhase::ai_movement_wait);
    movement_session->advance(1'309U);
    OL_CHECK(movement_session->phase() == BattleSessionPhase::ai_movement_wait);
    OL_CHECK(!movement_session->needs_immediate_frame(1'309U));
    movement_session->advance(1'310U);
    OL_CHECK(movement_session->phase() == BattleSessionPhase::ai_magic_frame_present);
    OL_CHECK(movement_session->setup().combatants()[0U]
                 .words[combatant_word::initial_mode] == 3);
    OL_CHECK(movement_session->setup().combatants()[0U]
                 .round_value == 1);
    OL_CHECK(movement_actor.word(role_word::physical_power) == 100);
    OL_CHECK(movement_enemy.word(role_word::hp) < 5'000);
    OL_CHECK(movement_session->take_audio_commands() ==
             immediate_magic_audio_commands(7, 0));
    OL_CHECK(movement_session->render(*framebuffer));
    const auto moved_magic_hash = fnv1a_bytes(framebuffer->pixels());
    OL_CHECK(moved_magic_hash == 0xacc58834b066ca07ULL);

    const auto hash_path = log_path.parent_path() / "b8-battle-ai-attack.hash";
    std::ofstream hash_file{hash_path, std::ios::binary | std::ios::trunc};
    OL_CHECK(hash_file.good());
    hash_file << "prelude=0x" << std::hex << ai_prelude_hash << '\n';
    hash_file << "first_magic=0x" << std::hex << first_magic_hash << '\n';
    hash_file << "first_damage=0x" << std::hex << first_damage_hash << '\n';
    hash_file << "commit=0x" << std::hex << commit_hash << '\n';
    hash_file << "level=0x" << std::hex << level_hash << '\n';
    hash_file << "moved_magic=0x" << std::hex << moved_magic_hash << '\n';
    hash_file << "random_state=" << std::dec << random.state() << '\n';
    hash_file << "enemy_hp=" << enemy.word(role_word::hp) << '\n';
    hash_file << "attack_counter_initial=" << initial_attack_counter << '\n';
    hash_file << "attack_counter_after_damage=" << attack_counter_after_damage << '\n';
    hash_file << "attack_counter_final=" << final_attack_counter << '\n';
    hash_file.close();
    OL_CHECK(hash_file.good());

    openlegend::diagnostics::shutdown_logging();
    std::ifstream log_file{log_path, std::ios::binary};
    const std::string log_text{
        std::istreambuf_iterator<char>{log_file}, std::istreambuf_iterator<char>{}};
    OL_CHECK(log_text.find("battle AI action selected id=4 slot=0 action=2") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI attack ready id=4 slot=0 magic_slot=0 target=1 ") !=
             std::string::npos);
    OL_CHECK(log_text.find("area_type=1 direction=3 attack_count=1") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle AI magic frame ready id=4 slot=0 frame=0") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle AI damage frame ready id=4 slot=0 frame=0") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI attack commit frame presented id=4 slot=0 iteration=0") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle AI attack iteration committed id=4 slot=0") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle AI attack complete id=4 slot=0 iterations=1") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI movement continuation ready id=4 slot=0 continuation=2") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "target_coordinate=26,26 area_type=0 direction=3 attack_count=1") !=
             std::string::npos);
}

void run_ai_poison_session_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    const auto log_path =
        openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-ai-poison.log";
    std::error_code log_error;
    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);

    auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
    initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
    auto& actor = ranger->roles[1U];
    auto& enemy = ranger->roles[3U];
    actor.set_word(role_word::hp, 500);
    actor.set_word(role_word::maximum_hp, 500);
    actor.set_word(role_word::mp, 0);
    actor.set_word(role_word::maximum_mp, 0);
    actor.set_word(role_word::physical_power, 100);
    actor.set_word(role_word::attack, 0);
    actor.set_word(role_word::speed, 0);
    actor.set_word(role_word::use_poison, 100);
    actor.set_word(role_word::medicine, 0);
    actor.set_word(role_word::detoxification, 0);
    actor.set_word(role_word::magic_id_begin, 5);
    actor.set_word(role_word::magic_id_begin + 2U, 6);
    actor.set_word(role_word::frame_begin, 2);
    actor.set_word(role_word::frame_begin + 5U, 1);
    actor.set_word(role_word::frame_begin + 10U, 1);
    enemy.set_word(role_word::hp, 5'000);
    enemy.set_word(role_word::maximum_hp, 5'000);
    enemy.set_word(role_word::poison, 0);
    enemy.set_word(role_word::anti_poison, 0);
    auto& magic = ranger->magics[5U];
    magic.set_word(magic_word::sound_id, 7);
    ranger->magics[6U].set_word(magic_word::sound_id, 8);

    openlegend::random::LegacyRandom random{2U};
    std::int16_t legacy_magic_slot = 2;
    auto session = std::make_unique<BattleSession>(
        data_root,
        *ranger,
        random,
        4,
        false,
        BattleRenderState{},
        nullptr,
        nullptr,
        &legacy_magic_slot);
    auto framebuffer = std::make_unique<openlegend::render::IndexedFramebuffer>();
    OL_CHECK(session->valid());
    finish_battle_entry_fade(*session);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(1'400U);
    for (std::size_t frame = 0U; frame < session->fade_frame_count(); ++frame) {
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(1'400U);
    }
    session->setup().combatants()[0U]
        .words[combatant_word::ai_poison_target] = 99;
    session->setup().enable_automatic_mode();
    session->advance(1'400U);
    OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
    OL_CHECK(session->setup().combatants()[0U].words[combatant_word::role_id] == 1);
    const auto initial_attack_counter = session->setup().combatants()[0U]
                                            .reward_experience;
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(1'400U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_action);
    session->advance(1'400U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_prelude_present);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(1'400U);
    for (std::uint32_t tick = 1'401U; tick < 1'408U; ++tick) {
        session->advance(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_wait);
    }
    session->advance(1'408U);
    OL_CHECK(session->valid());
    OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_frame_present);
    OL_CHECK(session->setup().combatants()[0U].words[combatant_word::ai_action] ==
             static_cast<std::int16_t>(BattleAiAction::use_poison));
    OL_CHECK(session->setup().combatants()[0U]
                 .words[combatant_word::ai_poison_target] == 1);
    OL_CHECK(session->setup().combatants()[0U].words[combatant_word::initial_mode] == 3);
    OL_CHECK(enemy.word(role_word::poison) == 25);
    OL_CHECK(session->take_audio_commands() ==
             immediate_effect_audio_commands(30));
    OL_CHECK(legacy_magic_slot == 2);

    std::uint32_t tick = 1'408U;
    std::size_t magic_frames = 0U;
    std::uint64_t first_magic_hash = 0U;
    while (session->phase() == BattleSessionPhase::ai_magic_frame_present &&
           magic_frames < 20U) {
        OL_CHECK(session->render(*framebuffer));
        if (magic_frames == 0U) {
            first_magic_hash = fnv1a_bytes(framebuffer->pixels());
        }
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_wait);
        session->advance(tick);
        session->advance(++tick);
        ++magic_frames;
    }
    OL_CHECK(magic_frames == 11U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_frame_present);

    std::size_t damage_frames = 0U;
    std::uint64_t first_damage_hash = 0U;
    while (session->phase() == BattleSessionPhase::ai_damage_frame_present &&
           damage_frames < 20U) {
        OL_CHECK(session->render(*framebuffer));
        if (damage_frames == 0U) {
            first_damage_hash = fnv1a_bytes(framebuffer->pixels());
        }
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_wait);
        session->advance(tick);
        session->advance(++tick);
        ++damage_frames;
    }
    OL_CHECK(damage_frames == 10U);
    OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
    OL_CHECK(session->current_actor_slot() == 1U);
    OL_CHECK(actor.word(role_word::physical_power) == 98);
    OL_CHECK(session->setup().combatants()[0U]
                 .words[combatant_word::action_done] == 1);
    OL_CHECK(session->setup().combatants()[0U]
                 .reward_experience ==
             initial_attack_counter + 1);
    OL_CHECK(first_magic_hash == 0x47286fa4af30fce4ULL);
    OL_CHECK(first_damage_hash != 0U && first_damage_hash != first_magic_hash);
    OL_CHECK(random.state() == 2'993'822'286U);

    auto fallback_ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
    initialize_ranger(*fallback_ranger, {0, 2, 3, -1, -1, -1});
    auto& fallback_actor = fallback_ranger->roles[1U];
    auto& fallback_enemy = fallback_ranger->roles[3U];
    fallback_actor.set_word(role_word::hp, 500);
    fallback_actor.set_word(role_word::maximum_hp, 500);
    fallback_actor.set_word(role_word::mp, 20);
    fallback_actor.set_word(role_word::maximum_mp, 20);
    fallback_actor.set_word(role_word::physical_power, 100);
    fallback_actor.set_word(role_word::attack, 0);
    fallback_actor.set_word(role_word::speed, 0);
    fallback_actor.set_word(role_word::use_poison, 100);
    fallback_actor.set_word(role_word::medicine, 0);
    fallback_actor.set_word(role_word::detoxification, 0);
    fallback_actor.set_word(role_word::magic_id_begin, 5);
    fallback_actor.set_word(role_word::magic_level_begin, 200);
    fallback_actor.set_word(role_word::frame_begin, 2);
    fallback_actor.set_word(role_word::frame_begin + 5U, 1);
    fallback_actor.set_word(role_word::frame_begin + 10U, 1);
    fallback_enemy.set_word(role_word::hp, 5'000);
    fallback_enemy.set_word(role_word::maximum_hp, 5'000);
    fallback_enemy.set_word(role_word::poison, 95);
    fallback_enemy.set_word(role_word::anti_poison, 100);
    auto& fallback_magic = fallback_ranger->magics[5U];
    fallback_magic.set_word(magic_word::sound_id, 7);
    fallback_magic.set_word(magic_word::magic_type, 0);
    fallback_magic.set_word(magic_word::effect_id, 0);
    fallback_magic.set_word(magic_word::hurt_type, 0);
    fallback_magic.set_word(magic_word::attack_area_type, 1);
    fallback_magic.set_word(magic_word::need_mp, 5);
    fallback_magic.set_word(magic_word::attack_begin + 2U, 20);
    fallback_magic.set_word(magic_word::select_distance_begin + 2U, 2);
    fallback_magic.set_word(magic_word::attack_distance_begin + 2U, 0);
    openlegend::random::LegacyRandom fallback_random{2U};
    auto fallback_session = std::make_unique<BattleSession>(
        data_root, *fallback_ranger, fallback_random, 4, false);
    OL_CHECK(fallback_session->valid());
    finish_battle_entry_fade(*fallback_session);
    OL_CHECK(fallback_session->render(*framebuffer));
    fallback_session->finish_presented_tick(1'500U);
    for (std::size_t frame = 0U;
         frame < fallback_session->fade_frame_count();
         ++frame) {
        OL_CHECK(fallback_session->render(*framebuffer));
        fallback_session->finish_presented_tick(1'500U);
    }
    fallback_session->setup().combatants()[0U]
        .words[combatant_word::ai_poison_target] = 1;
    fallback_session->setup().enable_automatic_mode();
    fallback_session->advance(1'500U);
    OL_CHECK(fallback_session->render(*framebuffer));
    fallback_session->finish_presented_tick(1'500U);
    fallback_session->advance(1'500U);
    OL_CHECK(fallback_session->phase() == BattleSessionPhase::ai_prelude_present);
    OL_CHECK(fallback_session->render(*framebuffer));
    fallback_session->finish_presented_tick(1'500U);
    for (std::uint32_t fallback_tick = 1'501U;
         fallback_tick < 1'508U;
         ++fallback_tick) {
        fallback_session->advance(fallback_tick);
        OL_CHECK(fallback_session->phase() == BattleSessionPhase::ai_wait);
    }
    fallback_session->advance(1'508U);
    OL_CHECK(fallback_session->valid());
    OL_CHECK(fallback_session->phase() == BattleSessionPhase::ai_magic_frame_present);
    OL_CHECK(fallback_session->setup().combatants()[0U]
                 .words[combatant_word::ai_action] ==
             static_cast<std::int16_t>(BattleAiAction::use_poison));
    OL_CHECK(fallback_session->setup().combatants()[0U]
                 .words[combatant_word::ai_poison_target] == 1);
    OL_CHECK(fallback_session->take_audio_commands() ==
             immediate_magic_audio_commands(7, 0));

    const auto hash_path = log_path.parent_path() / "b8-battle-ai-poison.hash";
    std::ofstream hash_file{hash_path, std::ios::binary | std::ios::trunc};
    OL_CHECK(hash_file.good());
    hash_file << "first_magic=0x" << std::hex << first_magic_hash << '\n';
    hash_file << "first_damage=0x" << std::hex << first_damage_hash << '\n';
    hash_file << "random_state=" << std::dec << random.state() << '\n';
    hash_file << "enemy_poison=" << enemy.word(role_word::poison) << '\n';
    hash_file << "actor_physical_power=" << actor.word(role_word::physical_power) << '\n';
    hash_file.close();
    OL_CHECK(hash_file.good());

    openlegend::diagnostics::shutdown_logging();
    std::ifstream log_file{log_path, std::ios::binary};
    const std::string log_text{
        std::istreambuf_iterator<char>{log_file}, std::istreambuf_iterator<char>{}};
    OL_CHECK(log_text.find("battle AI action selected id=4 slot=0 action=3") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI poison effect ready id=4 slot=0 target=1 ") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "target_coordinate=26,26 hits=1 frames=11") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle AI magic frame ready id=4 slot=0 frame=0") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle AI damage frame ready id=4 slot=0 frame=0") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI target effect complete id=4 slot=0 action=2 magic_frames=11 damage_frames=10") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI poison fallback attack id=4 slot=0 target=-1") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI attack ready id=4 slot=0 magic_slot=0 target=1") !=
             std::string::npos);
}

void run_ai_item_session_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    const auto log_path =
        openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-ai-items.log";
    std::error_code log_error;
    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);

    auto framebuffer = std::make_unique<openlegend::render::IndexedFramebuffer>();
    const auto clear_inventory = [](openlegend::model::RuntimeRangerState& ranger) {
        for (std::size_t slot = 0U; slot < openlegend::model::kInventoryCount; ++slot) {
            ranger.header.set_inventory(slot, openlegend::model::ItemId{-1}, 0);
        }
    };
    const auto prepare_actor = [](openlegend::model::RuntimeRangerState& ranger) {
        auto& actor = ranger.roles[1U];
        actor.set_word(role_word::hp, 500);
        actor.set_word(role_word::maximum_hp, 500);
        actor.set_word(role_word::hurt, 0);
        actor.set_word(role_word::poison, 0);
        actor.set_word(role_word::physical_power, 100);
        actor.set_word(role_word::speed, 0);
        actor.set_word(role_word::attack, 0);
        actor.set_word(role_word::medicine, 0);
        actor.set_word(role_word::use_poison, 0);
        actor.set_word(role_word::detoxification, 0);
        for (std::size_t slot = 0U; slot < role_word::magic_count; ++slot) {
            actor.set_word(role_word::magic_id_begin + slot, 0);
            actor.set_word(role_word::magic_level_begin + slot, 0);
        }
        for (std::size_t slot = 0U; slot < role_word::taking_item_count; ++slot) {
            actor.set_word(role_word::taking_item_begin + slot, -1);
            actor.set_word(role_word::taking_item_count_begin + slot, 0);
        }
    };
    const auto reach_ai_action = [&](BattleSession& session, const std::uint32_t tick) {
        OL_CHECK(session.valid());
        finish_battle_entry_fade(session);
        OL_CHECK(session.render(*framebuffer));
        session.finish_presented_tick(tick);
        for (std::size_t frame = 0U; frame < session.fade_frame_count(); ++frame) {
            OL_CHECK(session.render(*framebuffer));
            session.finish_presented_tick(tick);
        }
        session.setup().enable_automatic_mode();
        session.advance(tick);
        OL_CHECK(session.phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session.setup().combatants()[0U].words[combatant_word::role_id] == 1);
        OL_CHECK(session.render(*framebuffer));
        session.finish_presented_tick(tick);
        OL_CHECK(session.phase() == BattleSessionPhase::ai_action);
        session.advance(tick);
        OL_CHECK(session.phase() == BattleSessionPhase::ai_prelude_present);
        OL_CHECK(session.render(*framebuffer));
        session.finish_presented_tick(tick);
        OL_CHECK(session.phase() == BattleSessionPhase::ai_wait);
        for (std::uint32_t change = 1U; change < 8U; ++change) {
            session.advance(tick + change);
            OL_CHECK(session.phase() == BattleSessionPhase::ai_wait);
        }
        session.advance(tick + 8U);
        OL_CHECK(session.valid());
        return tick + 8U;
    };
    const auto move_combatant_away = [](BattleSession& session,
                                         const std::size_t actor_slot,
                                         const std::size_t opponent_slot,
                                         const std::size_t steps) {
        auto& setup = session.setup();
        for (std::size_t step = 0U; step < steps; ++step) {
            const auto& opponent_words = setup.combatants()[opponent_slot].words;
            setup.combatants()[actor_slot].round_value = 1;
            auto selection = setup.begin_player_movement_selection(actor_slot);
            if (!selection) {
                return false;
            }
            auto best = selection->cursor;
            auto best_distance = std::abs(best.x - opponent_words[combatant_word::x]) +
                std::abs(best.y - opponent_words[combatant_word::y]);
            for (std::int16_t y = 0; y < 64; ++y) {
                for (std::int16_t x = 0; x < 64; ++x) {
                    const BattlePathCoord candidate{x, y};
                    if (selection->pathing.value(candidate) != 1) {
                        continue;
                    }
                    const auto distance =
                        std::abs(x - opponent_words[combatant_word::x]) +
                        std::abs(y - opponent_words[combatant_word::y]);
                    if (distance > best_distance) {
                        best = candidate;
                        best_distance = distance;
                    }
                }
            }
            if (best == selection->cursor) {
                return false;
            }
            selection->cursor = best;
            if (setup.apply_cursor_selection(
                    *selection, BattleCursorSelectionAction::activate) !=
                BattleCursorSelectionResult::selected) {
                return false;
            }
            auto plan = setup.finish_player_movement_selection(*selection);
            if (!plan) {
                return false;
            }
            const auto movement = setup.advance_player_movement(*plan);
            if (!movement || !movement->moved || !plan->complete) {
                return false;
            }
        }
        return true;
    };

    std::uint64_t item_effect_hash = 0U;
    std::uint32_t item_random_state = 0U;
    {
        auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
        initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
        clear_inventory(*ranger);
        prepare_actor(*ranger);
        auto& actor = ranger->roles[1U];
        auto& enemy = ranger->roles[3U];
        actor.set_word(role_word::mp, 0);
        actor.set_word(role_word::maximum_mp, 100);
        enemy.set_word(role_word::hp, 100);
        enemy.set_word(role_word::maximum_hp, 100);
        auto& item = ranger->items[10U];
        item.set_word(item_word::item_type, 3);
        item.set_word(item_word::add_mp, 20);
        constexpr std::array<std::uint8_t, 7U> kItemName{
            0xA4U, 0xA4U, 0xA4U, 0x46U, 0xA4U, 0x48U, 0U};
        std::ranges::copy(
            kItemName,
            item.bytes.begin() + 2U * item_word::secondary_name_begin);
        ranger->header.set_inventory(0U, openlegend::model::ItemId{10}, 1);
        ranger->header.set_inventory(1U, openlegend::model::ItemId{2}, 3);

        openlegend::random::LegacyRandom random{1U};
        auto session = std::make_unique<BattleSession>(
            data_root, *ranger, random, 4, false);
        auto tick = reach_ai_action(*session, 1'600U);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_step_present);
        OL_CHECK((BattlePathCoord{
                      session->setup().combatants()[0U].words[combatant_word::x],
                      session->setup().combatants()[0U].words[combatant_word::y]} ==
                  BattlePathCoord{26, 23}));
        OL_CHECK(session->setup().combatants()[0U]
                     .round_value == -1);
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_wait);
        session->advance(++tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_wait);
        session->advance(++tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_item_effect_present);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::ai_action] ==
                 static_cast<std::int16_t>(BattleAiAction::item));
        OL_CHECK(actor.word(role_word::mp) > 0);
        OL_CHECK(ranger->header.inventory_item(0U).value == 10);
        OL_CHECK(ranger->header.inventory_count(0U) == 1);
        OL_CHECK(session->setup().combatants()[0U]
                     .words[combatant_word::action_done] == 0);
        OL_CHECK(session->take_audio_commands().empty());
        OL_CHECK(session->render(*framebuffer));
        item_effect_hash = fnv1a_bytes(framebuffer->pixels());
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_item_post_effect_wait);
        OL_CHECK(ranger->header.inventory_item(0U).value == 10);
        OL_CHECK(ranger->header.inventory_count(0U) == 1);
        OL_CHECK(session->handle_key(0x98U, tick) ==
                 BattleSessionInputResult::ignored);
        session->advance(tick);
        for (std::uint32_t change = 1U; change < 9U; ++change) {
            session->advance(tick + change);
            OL_CHECK(session->phase() ==
                     BattleSessionPhase::ai_item_post_effect_wait);
            OL_CHECK(ranger->header.inventory_item(0U).value == 10);
            OL_CHECK(ranger->header.inventory_count(0U) == 1);
        }
        session->advance(tick + 9U);
        OL_CHECK(session->valid());
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session->current_actor_slot() == 1U);
        OL_CHECK(actor.word(role_word::mp) == 2);
        OL_CHECK(ranger->header.inventory_item(0U).value == 2);
        OL_CHECK(ranger->header.inventory_count(0U) == 3);
        OL_CHECK(session->setup().combatants()[0U]
                     .words[combatant_word::action_done] == 1);
        item_random_state = random.state();
    }

    std::uint64_t throwing_prelude_hash = 0U;
    std::uint64_t throwing_effect_hash = 0U;
    std::uint64_t throwing_damage_hash = 0U;
    std::uint32_t throwing_random_state = 0U;
    {
        auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
        initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
        clear_inventory(*ranger);
        prepare_actor(*ranger);
        auto& actor = ranger->roles[1U];
        auto& target = ranger->roles[3U];
        actor.set_word(role_word::mp, 0);
        actor.set_word(role_word::maximum_mp, 0);
        actor.set_word(role_word::hidden_weapon, 20);
        actor.set_word(role_word::taking_item_begin, 102);
        actor.set_word(role_word::taking_item_count_begin, 1);
        actor.set_word(role_word::taking_item_begin + 1U, 97);
        actor.set_word(role_word::taking_item_count_begin + 1U, 2);
        target.set_word(role_word::hp, 200);
        target.set_word(role_word::maximum_hp, 200);
        target.set_word(role_word::hurt, 40);
        target.set_word(role_word::poison, 10);
        target.set_word(role_word::anti_poison, 5);
        auto& item = ranger->items[102U];
        item.set_word(item_word::item_type, 4);
        item.set_word(item_word::hidden_weapon_effect_id, 30);
        item.set_word(item_word::add_hp, -40);
        item.set_word(item_word::add_poison, 40);

        openlegend::random::LegacyRandom random{1U};
        auto session = std::make_unique<BattleSession>(
            data_root, *ranger, random, 4, false);
        session->setup().combatants()[0U].words[combatant_word::side] = 1;
        session->setup().combatants()[1U].words[combatant_word::side] = 0;
        const auto tick_after_selection = reach_ai_action(*session, 1'700U);
        const auto throwing_caller_frame_hash = fnv1a_bytes(framebuffer->pixels());
        OL_CHECK(session->phase() == BattleSessionPhase::ai_effect_prelude_present);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::ai_action] ==
                 static_cast<std::int16_t>(BattleAiAction::throwing_weapon));
        const auto random_before_throwing = random.state();
        OL_CHECK(target.word(role_word::hp) == 200);
        OL_CHECK(target.word(role_word::hurt) == 40);
        OL_CHECK(target.word(role_word::poison) == 10);
        OL_CHECK(actor.word(role_word::taking_item_begin) == 102);
        OL_CHECK(actor.word(role_word::taking_item_count_begin) == 1);
        OL_CHECK(session->take_audio_commands() ==
                 throwing_prelude_audio_commands(30));

        std::uint32_t tick = tick_after_selection;
        OL_CHECK(session->render(*framebuffer));
        throwing_prelude_hash = fnv1a_bytes(framebuffer->pixels());
        OL_CHECK(throwing_prelude_hash == throwing_caller_frame_hash);
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_effect_prelude_wait);
        session->advance(tick);
        std::size_t prelude_tick_changes = 0U;
        while (session->phase() == BattleSessionPhase::ai_effect_prelude_wait &&
               prelude_tick_changes < 20U) {
            session->advance(++tick);
            ++prelude_tick_changes;
        }
        OL_CHECK(prelude_tick_changes == 3U);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_frame_present);
        OL_CHECK((session->take_audio_commands() ==
                  std::vector<BattleAudioCommand>{{
                      BattleAudioBank::effect,
                      30,
                      BattleAudioAction::start_loaded}}));

        std::size_t effect_frames = 0U;
        while (session->phase() == BattleSessionPhase::ai_magic_frame_present &&
               effect_frames < 100U) {
            OL_CHECK(session->render(*framebuffer));
            if (effect_frames == 0U) {
                throwing_effect_hash = fnv1a_bytes(framebuffer->pixels());
            }
            session->finish_presented_tick(tick);
            OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_wait);
            session->advance(tick);
            session->advance(++tick);
            ++effect_frames;
        }
        OL_CHECK(effect_frames == 11U);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_frame_present);
        OL_CHECK(target.word(role_word::hp) == 88);
        OL_CHECK(target.word(role_word::hurt) == 99);
        OL_CHECK(target.word(role_word::poison) == 22);
        OL_CHECK(actor.word(role_word::taking_item_begin) == 102);
        OL_CHECK(actor.word(role_word::taking_item_count_begin) == 1);

        std::size_t damage_frames = 0U;
        while (session->phase() == BattleSessionPhase::ai_damage_frame_present &&
               damage_frames < 20U) {
            check_damage_present_state(*session, damage_frames, 1, false);
            OL_CHECK(session->render(*framebuffer));
            if (damage_frames == 0U) {
                throwing_damage_hash = fnv1a_bytes(framebuffer->pixels());
            }
            session->finish_presented_tick(tick);
            OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_wait);
            check_damage_wait_state(*session, damage_frames, 1, false);
            session->advance(tick);
            check_damage_wait_state(*session, damage_frames, 1, false);
            session->advance(++tick);
            ++damage_frames;
        }
        OL_CHECK(damage_frames == 10U);
        OL_CHECK(session->valid());
        check_damage_complete_state(*session);
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session->current_actor_slot() == 1U);
        OL_CHECK(actor.word(role_word::taking_item_begin) == 97);
        OL_CHECK(actor.word(role_word::taking_item_count_begin) == 2);
        OL_CHECK(actor.word(role_word::taking_item_begin + 3U) == -1);
        OL_CHECK(actor.word(role_word::taking_item_count_begin + 3U) == 0);
        OL_CHECK(session->setup().combatants()[0U]
                     .words[combatant_word::action_done] == 1);
        OL_CHECK(random.state() == random_before_throwing);
        throwing_random_state = random.state();
    }

    std::uint64_t moved_throwing_effect_hash = 0U;
    {
        auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
        initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
        clear_inventory(*ranger);
        prepare_actor(*ranger);
        auto& actor = ranger->roles[1U];
        auto& target = ranger->roles[3U];
        actor.set_word(role_word::mp, 0);
        actor.set_word(role_word::maximum_mp, 0);
        actor.set_word(role_word::speed, 15);
        actor.set_word(role_word::hidden_weapon, 20);
        actor.set_word(role_word::taking_item_begin, 102);
        actor.set_word(role_word::taking_item_count_begin, 1);
        target.set_word(role_word::hp, 200);
        target.set_word(role_word::maximum_hp, 200);
        target.set_word(role_word::hurt, 40);
        target.set_word(role_word::poison, 10);
        target.set_word(role_word::anti_poison, 5);
        target.set_word(role_word::physical_power, 100);
        auto& item = ranger->items[102U];
        item.set_word(item_word::item_type, 4);
        item.set_word(item_word::hidden_weapon_effect_id, 30);
        item.set_word(item_word::add_hp, -40);
        item.set_word(item_word::add_poison, 40);

        openlegend::random::LegacyRandom random{1U};
        auto session = std::make_unique<BattleSession>(
            data_root, *ranger, random, 4, false);
        session->setup().combatants()[0U].words[combatant_word::side] = 1;
        auto& target_words = session->setup().combatants()[1U].words;
        target_words[combatant_word::side] = 0;
        OL_CHECK(move_combatant_away(*session, 1U, 0U, 1U));
        OL_CHECK(std::abs(target_words[combatant_word::x] - 26) +
                     std::abs(target_words[combatant_word::y] - 24) ==
                 3);

        std::uint32_t tick = reach_ai_action(*session, 1'800U);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_step_present);
        OL_CHECK(std::abs(
                     session->setup().combatants()[0U].words[combatant_word::x] -
                     target_words[combatant_word::x]) +
                     std::abs(
                         session->setup().combatants()[0U].words[combatant_word::y] -
                         target_words[combatant_word::y]) ==
                 2);
        OL_CHECK(session->setup().combatants()[0U]
                     .round_value == 0);
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_wait);
        session->advance(++tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_wait);
        session->advance(++tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_effect_prelude_present);
        const auto random_before_moved_throwing = random.state();
        OL_CHECK(target.word(role_word::hp) == 200);
        OL_CHECK(target.word(role_word::hurt) == 40);
        OL_CHECK(target.word(role_word::poison) == 10);
        OL_CHECK(actor.word(role_word::taking_item_begin) == 102);
        OL_CHECK(actor.word(role_word::taking_item_count_begin) == 1);
        OL_CHECK(session->take_audio_commands() ==
                 throwing_prelude_audio_commands(30));
        const auto moved_throwing_caller_frame_hash = fnv1a_bytes(framebuffer->pixels());
        OL_CHECK(session->render(*framebuffer));
        OL_CHECK(fnv1a_bytes(framebuffer->pixels()) == moved_throwing_caller_frame_hash);
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_effect_prelude_wait);
        session->advance(tick);
        for (std::size_t change = 0U;
             session->phase() == BattleSessionPhase::ai_effect_prelude_wait &&
             change < 20U;
             ++change) {
            session->advance(++tick);
        }
        OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_frame_present);
        OL_CHECK((session->take_audio_commands() ==
                  std::vector<BattleAudioCommand>{{
                      BattleAudioBank::effect,
                      30,
                      BattleAudioAction::start_loaded}}));
        std::size_t effect_frames = 0U;
        while (session->phase() == BattleSessionPhase::ai_magic_frame_present &&
               effect_frames < 100U) {
            OL_CHECK(session->render(*framebuffer));
            if (effect_frames == 0U) {
                moved_throwing_effect_hash = fnv1a_bytes(framebuffer->pixels());
            }
            session->finish_presented_tick(tick);
            session->advance(tick);
            session->advance(++tick);
            ++effect_frames;
        }
        OL_CHECK(effect_frames == 11U);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_frame_present);
        OL_CHECK(target.word(role_word::hp) == 88);
        OL_CHECK(target.word(role_word::hurt) == 99);
        OL_CHECK(target.word(role_word::poison) == 22);
        std::size_t damage_frames = 0U;
        while (session->phase() == BattleSessionPhase::ai_damage_frame_present &&
               damage_frames < 20U) {
            check_damage_present_state(*session, damage_frames, 1, false);
            OL_CHECK(session->render(*framebuffer));
            session->finish_presented_tick(tick);
            OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_wait);
            check_damage_wait_state(*session, damage_frames, 1, false);
            session->advance(tick);
            check_damage_wait_state(*session, damage_frames, 1, false);
            session->advance(++tick);
            ++damage_frames;
        }
        OL_CHECK(damage_frames == 10U);
        OL_CHECK(session->valid());
        check_damage_complete_state(*session);
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session->current_actor_slot() == 1U);
        OL_CHECK(actor.word(role_word::taking_item_begin) == -1);
        OL_CHECK(actor.word(role_word::taking_item_count_begin) == 0);
        OL_CHECK(session->setup().combatants()[0U]
                     .words[combatant_word::action_done] == 1);
        OL_CHECK(random.state() == random_before_moved_throwing);
        OL_CHECK(random.state() == throwing_random_state);
    }

    {
        auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
        initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
        clear_inventory(*ranger);
        prepare_actor(*ranger);
        auto& actor = ranger->roles[1U];
        auto& target = ranger->roles[3U];
        actor.set_word(role_word::mp, 20);
        actor.set_word(role_word::maximum_mp, 20);
        actor.set_word(role_word::speed, 15);
        actor.set_word(role_word::hidden_weapon, 20);
        actor.set_word(role_word::magic_id_begin, 5);
        actor.set_word(role_word::magic_level_begin, 250);
        actor.set_word(role_word::frame_begin, 2);
        actor.set_word(role_word::frame_begin + 5U, 1);
        actor.set_word(role_word::frame_begin + 10U, 1);
        actor.set_word(role_word::taking_item_begin, 102);
        actor.set_word(role_word::taking_item_count_begin, 1);
        target.set_word(role_word::hp, 5'000);
        target.set_word(role_word::maximum_hp, 5'000);
        target.set_word(role_word::hurt, 0);
        target.set_word(role_word::poison, 0);
        target.set_word(role_word::defence, 0);
        target.set_word(role_word::anti_poison, 100);
        target.set_word(role_word::physical_power, 100);
        auto& item = ranger->items[102U];
        item.set_word(item_word::item_type, 4);
        item.set_word(item_word::hidden_weapon_effect_id, 30);
        item.set_word(item_word::add_hp, -40);
        item.set_word(item_word::add_poison, 40);
        auto& magic = ranger->magics[5U];
        magic.set_word(magic_word::sound_id, 7);
        magic.set_word(magic_word::magic_type, 0);
        magic.set_word(magic_word::effect_id, 0);
        magic.set_word(magic_word::hurt_type, 0);
        magic.set_word(magic_word::attack_area_type, 1);
        magic.set_word(magic_word::need_mp, 5);
        magic.set_word(magic_word::attack_begin + 2U, 20);
        magic.set_word(magic_word::select_distance_begin + 2U, 10);
        magic.set_word(magic_word::attack_distance_begin + 2U, 0);

        openlegend::random::LegacyRandom random{1U};
        auto session = std::make_unique<BattleSession>(
            data_root, *ranger, random, 4, false);
        session->setup().combatants()[0U].words[combatant_word::side] = 1;
        auto& target_words = session->setup().combatants()[1U].words;
        target_words[combatant_word::side] = 0;
        OL_CHECK(move_combatant_away(*session, 1U, 0U, 4U));
        OL_CHECK(std::abs(target_words[combatant_word::x] - 26) +
                     std::abs(target_words[combatant_word::y] - 24) ==
                 6);

        std::uint32_t tick = reach_ai_action(*session, 1'900U);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_step_present);
        OL_CHECK((BattlePathCoord{
                      session->setup().combatants()[0U].words[combatant_word::x],
                      session->setup().combatants()[0U].words[combatant_word::y]} !=
                  BattlePathCoord{26, 24}));
        OL_CHECK(session->setup().combatants()[0U]
                     .round_value == 0);
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(tick);
        session->advance(++tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_wait);
        session->advance(++tick);
        OL_CHECK(session->valid());
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        OL_CHECK(actor.word(role_word::taking_item_begin) == 102);
        OL_CHECK(actor.word(role_word::taking_item_count_begin) == 1);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::ai_action] ==
                 static_cast<std::int16_t>(BattleAiAction::throwing_weapon));
        OL_CHECK(session->setup().combatants()[0U]
                     .words[combatant_word::action_done] == 1);
        OL_CHECK(session->take_audio_commands().empty());
    }

    const auto hash_path = log_path.parent_path() / "b8-battle-ai-items.hash";
    std::ofstream hash_file{hash_path, std::ios::binary | std::ios::trunc};
    OL_CHECK(hash_file.good());
    hash_file << "item_effect=0x" << std::hex << item_effect_hash << '\n';
    hash_file << "throwing_prelude=0x" << std::hex << throwing_prelude_hash << '\n';
    hash_file << "throwing_effect=0x" << std::hex << throwing_effect_hash << '\n';
    hash_file << "throwing_damage=0x" << std::hex << throwing_damage_hash << '\n';
    hash_file << "moved_throwing_effect=0x" << std::hex
              << moved_throwing_effect_hash << '\n';
    hash_file << "item_random_state=" << std::dec << item_random_state << '\n';
    hash_file << "throwing_random_state=" << throwing_random_state << '\n';
    hash_file.close();
    OL_CHECK(hash_file.good());
    OL_CHECK(item_effect_hash != 0U);
    OL_CHECK(throwing_prelude_hash != 0U);
    OL_CHECK(throwing_effect_hash == 0xc65b523bd75389e2ULL);
    OL_CHECK(throwing_damage_hash != 0U && throwing_damage_hash != throwing_effect_hash);
    OL_CHECK(moved_throwing_effect_hash == 0x16a8f10ce319622bULL);
    OL_CHECK(item_random_state == 662'824'084U);
    OL_CHECK(throwing_random_state != 0U);

    openlegend::diagnostics::shutdown_logging();
    std::ifstream log_file{log_path, std::ios::binary};
    const std::string log_text{
        std::istreambuf_iterator<char>{log_file}, std::istreambuf_iterator<char>{}};
    OL_CHECK(log_text.find(
                 "battle AI item effect ready id=4 slot=0 target=0 item=10") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI item effect presented id=4 slot=0 item=10 effects=1 wait_tick_changes=9") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI item consumed id=4 slot=0 item=10 use_mode=0") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI throwing-weapon effect ready id=4 slot=0 target=1") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "effect=30 frames=11 state=pending consumed=false") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI throwing-weapon state committed id=4 slot=0 target=1 item=102 payload_slot=-1 damage=112 consumed=false") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI effect prelude presented id=4 slot=0 wait_tick_changes=3") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI target effect complete id=4 slot=0 action=5 magic_frames=11 damage_frames=10") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI action selected id=4 slot=0 action=10 handler=9") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI movement continuation ready id=4 slot=0 continuation=7") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI throwing-weapon fallback attack id=4 slot=0 target=1 range_checks=2") !=
             std::string::npos);
}

void run_ai_support_session_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    const auto log_path =
        openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-ai-support.log";
    std::error_code log_error;
    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);

    struct SupportResult {
        std::uint64_t first_magic_hash{};
        std::uint64_t first_damage_hash{};
        std::uint32_t random_state{};
        std::int64_t hp{};
        std::int64_t poison{};
        std::int64_t physical_power{};
        std::size_t magic_frames{};
        std::size_t damage_frames{};
    };
    constexpr std::int64_t wide_hp = 5'000'000'000'000;
    auto run_case = [&](
        const bool medicine,
        const std::uint32_t initial_tick,
        const bool wide_values = false) {
        const auto hp_offset = wide_values ? wide_hp : 0;
        auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
        initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
        auto& actor = ranger->roles[1U];
        auto& enemy = ranger->roles[3U];
        actor.set_word(role_word::hp, hp_offset + (medicine ? 10 : 500));
        actor.set_word(role_word::maximum_hp, (medicine ? hp_offset * 50 : hp_offset) + 500);
        actor.set_word(role_word::hurt, 0);
        actor.set_word(role_word::poison, medicine ? 0 : 99);
        actor.set_word(role_word::mp, 0);
        actor.set_word(role_word::maximum_mp, 0);
        actor.set_word(role_word::physical_power, 100);
        actor.set_word(role_word::attack, 0);
        actor.set_word(role_word::speed, 0);
        actor.set_word(role_word::use_poison, 0);
        actor.set_word(role_word::medicine, medicine ? 100 : 0);
        actor.set_word(role_word::detoxification, medicine ? 0 : 100);
        actor.set_word(role_word::magic_id_begin, 5);
        actor.set_word(role_word::magic_id_begin + 2U, 6);
        actor.set_word(role_word::frame_begin, 2);
        actor.set_word(role_word::frame_begin + 5U, 1);
        actor.set_word(role_word::frame_begin + 10U, 1);
        const auto enemy_hp = hp_offset * (medicine ? 500 : 10) + 5'000;
        enemy.set_word(role_word::hp, enemy_hp);
        enemy.set_word(role_word::maximum_hp, enemy_hp);
        auto& magic = ranger->magics[5U];
        magic.set_word(magic_word::sound_id, 7);
        ranger->magics[6U].set_word(magic_word::sound_id, 8);

        openlegend::random::LegacyRandom random{1U};
        std::int16_t legacy_magic_slot = 2;
        auto session = std::make_unique<BattleSession>(
            data_root,
            *ranger,
            random,
            4,
            false,
            BattleRenderState{},
            nullptr,
            nullptr,
            &legacy_magic_slot);
        auto framebuffer =
            std::make_unique<openlegend::render::IndexedFramebuffer>();
        OL_CHECK(session->valid());
        finish_battle_entry_fade(*session);
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(initial_tick);
        for (std::size_t frame = 0U;
             frame < session->fade_frame_count();
             ++frame) {
            OL_CHECK(session->render(*framebuffer));
            session->finish_presented_tick(initial_tick);
        }
        session->setup().enable_automatic_mode();
        session->advance(initial_tick);
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session->setup().combatants()[0U]
                     .words[combatant_word::role_id] == 1);
        const auto initial_attack_counter = session->setup().combatants()[0U]
                                                .reward_experience;
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(initial_tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_action);
        session->advance(initial_tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_prelude_present);
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(initial_tick);
        for (std::uint32_t tick = initial_tick + 1U;
             tick < initial_tick + 8U;
             ++tick) {
            session->advance(tick);
            OL_CHECK(session->phase() == BattleSessionPhase::ai_wait);
        }
        session->advance(initial_tick + 8U);
        OL_CHECK(session->valid());
        OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_frame_present);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::ai_action] ==
                 static_cast<std::int16_t>(
                     medicine ? BattleAiAction::medicine : BattleAiAction::detox));
        OL_CHECK(session->take_audio_commands() ==
                 immediate_effect_audio_commands(
                     static_cast<std::int16_t>(medicine ? 0 : 36)));
        OL_CHECK(legacy_magic_slot == 2);
        if (medicine) {
            OL_CHECK(actor.word(role_word::hp) == hp_offset + (wide_values ? 90 : 93));
            OL_CHECK(actor.word(role_word::physical_power) == 98);
        } else {
            OL_CHECK(actor.word(role_word::poison) == 61);
            OL_CHECK(actor.word(role_word::physical_power) == 100);
        }

        std::uint32_t tick = initial_tick + 8U;
        SupportResult result{};
        while (session->phase() == BattleSessionPhase::ai_magic_frame_present &&
               result.magic_frames < 20U) {
            OL_CHECK(session->render(*framebuffer));
            if (result.magic_frames == 0U) {
                result.first_magic_hash = fnv1a_bytes(framebuffer->pixels());
            }
            session->finish_presented_tick(tick);
            OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_wait);
            session->advance(tick);
            session->advance(++tick);
            ++result.magic_frames;
        }
        OL_CHECK(result.magic_frames == (medicine ? 10U : 9U));
        OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_frame_present);
        while (session->phase() == BattleSessionPhase::ai_damage_frame_present &&
               result.damage_frames < 20U) {
            OL_CHECK(session->render(*framebuffer));
            if (result.damage_frames == 0U) {
                result.first_damage_hash = fnv1a_bytes(framebuffer->pixels());
            }
            session->finish_presented_tick(tick);
            OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_wait);
            session->advance(tick);
            session->advance(++tick);
            ++result.damage_frames;
        }
        OL_CHECK(result.damage_frames == 10U);
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session->current_actor_slot() == 1U);
        OL_CHECK(session->setup().combatants()[0U]
                     .words[combatant_word::action_done] == 1);
        OL_CHECK(session->setup().combatants()[0U]
                     .reward_experience ==
                 initial_attack_counter + 1);
        result.random_state = random.state();
        result.hp = actor.word(role_word::hp);
        result.poison = actor.word(role_word::poison);
        result.physical_power = actor.word(role_word::physical_power);
        const auto expected_random_state = medicine
            ? (wide_values ? 3'295'386'429U : 1'103'527'590U)
            : 662'824'084U;
        OL_CHECK(result.random_state == expected_random_state);
        OL_CHECK(result.physical_power == (medicine ? 96 : 98));
        return result;
    };

    const auto medicine = run_case(true, 1'600U);
    const auto detox = run_case(false, 1'700U);
    OL_CHECK(medicine.hp == 93);
    OL_CHECK(medicine.poison == 0);
    OL_CHECK(detox.hp == 500);
    OL_CHECK(detox.poison == 61);
    OL_CHECK(medicine.first_magic_hash == 0xbec9ef2738ca79b4ULL);
    OL_CHECK(medicine.first_damage_hash != 0U && medicine.first_damage_hash != medicine.first_magic_hash);
    OL_CHECK(detox.first_magic_hash == 0xae0f13fbbc4c8083ULL);
    OL_CHECK(detox.first_damage_hash != 0U && detox.first_damage_hash != detox.first_magic_hash);
    const auto wide_medicine = run_case(true, 1'800U, true);
    const auto wide_detox = run_case(false, 1'900U, true);
    OL_CHECK(wide_medicine.hp == wide_hp + 90);
    OL_CHECK(wide_medicine.poison == 0);
    OL_CHECK(wide_detox.hp == wide_hp + 500);
    OL_CHECK(wide_detox.poison == 61);

    const auto hash_path = log_path.parent_path() / "b8-battle-ai-support.hash";
    std::ofstream hash_file{hash_path, std::ios::binary | std::ios::trunc};
    OL_CHECK(hash_file.good());
    hash_file << "medicine_magic=0x" << std::hex << medicine.first_magic_hash << '\n';
    hash_file << "medicine_damage=0x" << std::hex << medicine.first_damage_hash << '\n';
    hash_file << "detox_magic=0x" << std::hex << detox.first_magic_hash << '\n';
    hash_file << "detox_damage=0x" << std::hex << detox.first_damage_hash << '\n';
    hash_file << "medicine_random_state=" << std::dec << medicine.random_state << '\n';
    hash_file << "detox_random_state=" << std::dec << detox.random_state << '\n';
    hash_file << "medicine_hp=" << medicine.hp << '\n';
    hash_file << "detox_poison=" << detox.poison << '\n';
    hash_file.close();
    OL_CHECK(hash_file.good());

    openlegend::diagnostics::shutdown_logging();
    std::ifstream log_file{log_path, std::ios::binary};
    const std::string log_text{
        std::istreambuf_iterator<char>{log_file}, std::istreambuf_iterator<char>{}};
    OL_CHECK(log_text.find("battle AI action selected id=4 slot=0 action=5") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle AI action selected id=4 slot=0 action=4") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI support effect ready id=4 slot=0 action=4 target=0") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI support effect ready id=4 slot=0 action=3 target=0") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI target effect complete id=4 slot=0 action=4 magic_frames=10 damage_frames=10") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI target effect complete id=4 slot=0 action=3 magic_frames=9 damage_frames=10") !=
             std::string::npos);
}

void run_ai_support_movement_session_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    const auto log_path =
        openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-ai-support-movement.log";
    std::error_code log_error;
    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);

    auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
    initialize_ranger(*ranger, {0, 2, -1, -1, -1, -1});
    openlegend::random::LegacyRandom random{12U};
    auto session = std::make_unique<BattleSession>(
        data_root, *ranger, random, 2, false);
    auto framebuffer =
        std::make_unique<openlegend::render::IndexedFramebuffer>();
    OL_CHECK(session->valid());
    OL_CHECK(session->phase() == BattleSessionPhase::party_selection);
    for (std::size_t index = 0U;
         index < session->setup().party_prefix_length();
         ++index) {
        if (session->setup().selection_states()[index] == 0) {
            static_cast<void>(session->handle_key(0x0DU));
        }
        OL_CHECK(session->handle_key(0x98U) == BattleSessionInputResult::changed);
    }
    OL_CHECK(session->handle_key(0x0DU) ==
             BattleSessionInputResult::selection_complete);
    finish_battle_entry_fade(*session);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(1'900U);
    for (std::size_t frame = 0U;
         frame < session->fade_frame_count();
         ++frame) {
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(1'900U);
    }
    OL_CHECK(session->phase() == BattleSessionPhase::round_start);

    auto combatants = session->setup().combatants();
    OL_CHECK(combatants.size() >= 4U);
    const BattlePathCoord source{
        combatants[0U].words[combatant_word::x],
        combatants[0U].words[combatant_word::y]};
    BattlePathing pathing{session->data()};
    pathing.build(source, BattlePathMode::targeting);
    std::size_t helper_slot = 0U;
    std::int16_t helper_distance = std::numeric_limits<std::int16_t>::max();
    for (std::size_t slot = 1U; slot < 4U; ++slot) {
        const BattlePathCoord candidate{
            combatants[slot].words[combatant_word::x],
            combatants[slot].words[combatant_word::y]};
        const auto distance = pathing.value(candidate);
        if (distance > 2 && distance < helper_distance) {
            helper_slot = slot;
            helper_distance = distance;
        }
    }
    OL_CHECK(helper_slot != 0U);
    OL_CHECK(helper_distance > 2);
    for (std::size_t slot = 0U; slot < 4U; ++slot) {
        combatants[slot].words[combatant_word::side] = slot == 0U || slot == helper_slot
            ? 0
            : 1;
    }

    const auto actor_role_id = static_cast<std::size_t>(
        combatants[0U].words[combatant_word::role_id]);
    const auto helper_role_id = static_cast<std::size_t>(
        combatants[helper_slot].words[combatant_word::role_id]);
    auto& actor = ranger->roles[actor_role_id];
    auto& helper = ranger->roles[helper_role_id];
    actor.set_word(role_word::hp, 500);
    actor.set_word(role_word::maximum_hp, 500);
    actor.set_word(role_word::hurt, 0);
    actor.set_word(role_word::poison, 0);
    actor.set_word(role_word::mp, 0);
    actor.set_word(role_word::maximum_mp, 0);
    actor.set_word(role_word::physical_power, 100);
    actor.set_word(role_word::attack, 0);
    actor.set_word(role_word::speed, 300);
    actor.set_word(role_word::use_poison, 0);
    actor.set_word(role_word::medicine, 20);
    actor.set_word(role_word::detoxification, 0);
    actor.set_word(role_word::magic_id_begin, 5);
    actor.set_word(role_word::frame_begin, 2);
    actor.set_word(role_word::frame_begin + 5U, 1);
    actor.set_word(role_word::frame_begin + 10U, 1);
    helper.set_word(role_word::hp, 10);
    helper.set_word(role_word::maximum_hp, 500);
    helper.set_word(role_word::hurt, 0);
    helper.set_word(role_word::speed, 0);
    for (std::size_t slot = 1U; slot < 4U; ++slot) {
        if (slot == helper_slot) {
            continue;
        }
        auto& enemy = ranger->roles[static_cast<std::size_t>(
            combatants[slot].words[combatant_word::role_id])];
        enemy.set_word(role_word::hp, 5'000);
        enemy.set_word(role_word::maximum_hp, 5'000);
        enemy.set_word(role_word::speed, 0);
    }
    auto& magic = ranger->magics[5U];
    magic.set_word(magic_word::sound_id, 7);

    session->setup().enable_automatic_mode();
    session->advance(1'900U);
    OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
    OL_CHECK(session->current_actor_slot() == 0U);
    OL_CHECK(combatants[0U].round_value > 0);
    const auto initial_attack_counter =
        combatants[0U].reward_experience;
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(1'900U);
    session->advance(1'900U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_prelude_present);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(1'900U);
    for (std::uint32_t wait_tick = 1'901U; wait_tick < 1'908U; ++wait_tick) {
        session->advance(wait_tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_wait);
    }
    session->advance(1'908U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_step_present);
    OL_CHECK(combatants[0U].words[combatant_word::ai_action] ==
             static_cast<std::int16_t>(BattleAiAction::medicine));

    std::uint32_t tick = 1'908U;
    std::size_t movement_steps = 0U;
    while (session->phase() == BattleSessionPhase::ai_movement_step_present &&
           movement_steps < 8U) {
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_wait);
        session->advance(++tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_wait);
        session->advance(++tick);
        ++movement_steps;
    }
    OL_CHECK(movement_steps > 0U);
    OL_CHECK(session->valid());
    OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_frame_present);
    OL_CHECK(helper.word(role_word::hp) == 28);
    OL_CHECK(actor.word(role_word::physical_power) == 98);
    OL_CHECK(session->take_audio_commands() ==
             immediate_effect_audio_commands(0));

    std::size_t magic_frames = 0U;
    std::uint64_t first_magic_hash = 0U;
    while (session->phase() == BattleSessionPhase::ai_magic_frame_present &&
           magic_frames < 20U) {
        OL_CHECK(session->render(*framebuffer));
        if (magic_frames == 0U) {
            first_magic_hash = fnv1a_bytes(framebuffer->pixels());
        }
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_wait);
        session->advance(tick);
        session->advance(++tick);
        ++magic_frames;
    }
    OL_CHECK(magic_frames == 10U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_frame_present);
    std::size_t damage_frames = 0U;
    while (session->phase() == BattleSessionPhase::ai_damage_frame_present &&
           damage_frames < 20U) {
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_wait);
        session->advance(tick);
        session->advance(++tick);
        ++damage_frames;
    }
    OL_CHECK(damage_frames == 10U);
    OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
    OL_CHECK(session->current_actor_slot() == 1U);
    OL_CHECK(actor.word(role_word::physical_power) == 96);
    OL_CHECK(combatants[0U].words[combatant_word::action_done] == 1);
    OL_CHECK(combatants[0U].reward_experience ==
             initial_attack_counter + 1);
    OL_CHECK(helper_distance == 6);
    OL_CHECK(movement_steps == 4U);
    OL_CHECK(first_magic_hash == 0x2138cfdf8041c6bbULL);
    OL_CHECK(random.state() == 2'900'951'131U);

    const auto hash_path =
        log_path.parent_path() / "b8-battle-ai-support-movement.hash";
    std::ofstream hash_file{hash_path, std::ios::binary | std::ios::trunc};
    OL_CHECK(hash_file.good());
    hash_file << "first_magic=0x" << std::hex << first_magic_hash << '\n';
    hash_file << "movement_steps=" << std::dec << movement_steps << '\n';
    hash_file << "target_distance=" << helper_distance << '\n';
    hash_file << "random_state=" << random.state() << '\n';
    hash_file << "helper_hp=" << helper.word(role_word::hp) << '\n';
    hash_file.close();
    OL_CHECK(hash_file.good());

    openlegend::diagnostics::shutdown_logging();
    std::ifstream log_file{log_path, std::ios::binary};
    const std::string log_text{
        std::istreambuf_iterator<char>{log_file}, std::istreambuf_iterator<char>{}};
    OL_CHECK(log_text.find("battle AI action selected id=2 slot=0 action=5") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle AI movement ready id=2 slot=0 mode=1") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI movement continuation ready id=2 slot=0 continuation=6") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI support effect ready id=2 slot=0 action=4") !=
             std::string::npos);
}

void run_ai_request_session_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    const auto log_path =
        openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-ai-request.log";
    std::error_code log_error;
    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);

    auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
    initialize_ranger(*ranger, {0, 2, -1, -1, -1, -1});
    openlegend::random::LegacyRandom random{1U};
    auto session = std::make_unique<BattleSession>(
        data_root, *ranger, random, 2, false);
    auto framebuffer =
        std::make_unique<openlegend::render::IndexedFramebuffer>();
    OL_CHECK(session->valid());
    OL_CHECK(session->phase() == BattleSessionPhase::party_selection);
    for (std::size_t index = 0U;
         index < session->setup().party_prefix_length();
         ++index) {
        if (session->setup().selection_states()[index] == 0) {
            static_cast<void>(session->handle_key(0x0DU));
        }
        OL_CHECK(session->handle_key(0x98U) == BattleSessionInputResult::changed);
    }
    OL_CHECK(session->handle_key(0x0DU) ==
             BattleSessionInputResult::selection_complete);
    finish_battle_entry_fade(*session);
    OL_CHECK(session->setup().combatant_count() == 4);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(1'800U);
    for (std::size_t frame = 0U;
         frame < session->fade_frame_count();
         ++frame) {
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(1'800U);
    }
    OL_CHECK(session->phase() == BattleSessionPhase::round_start);

    auto combatants = session->setup().combatants();
    OL_CHECK(combatants.size() >= 4U);
    combatants[0U].words[combatant_word::side] = 0;
    combatants[1U].words[combatant_word::side] = 0;
    combatants[2U].words[combatant_word::side] = 1;
    combatants[3U].words[combatant_word::side] = 1;
    const auto actor_role_id = static_cast<std::size_t>(
        combatants[0U].words[combatant_word::role_id]);
    const auto helper_role_id = static_cast<std::size_t>(
        combatants[1U].words[combatant_word::role_id]);
    auto& actor = ranger->roles[actor_role_id];
    auto& helper = ranger->roles[helper_role_id];
    actor.set_word(role_word::hp, 10);
    actor.set_word(role_word::maximum_hp, 500);
    actor.set_word(role_word::hurt, 0);
    actor.set_word(role_word::poison, 0);
    actor.set_word(role_word::mp, 20);
    actor.set_word(role_word::maximum_mp, 20);
    actor.set_word(role_word::physical_power, 100);
    actor.set_word(role_word::attack, 50);
    actor.set_word(role_word::speed, 15);
    actor.set_word(role_word::use_poison, 0);
    actor.set_word(role_word::medicine, 0);
    actor.set_word(role_word::detoxification, 0);
    actor.set_word(role_word::magic_id_begin, 5);
    actor.set_word(role_word::magic_level_begin, 200);
    actor.set_word(role_word::frame_begin, 2);
    actor.set_word(role_word::frame_begin + 5U, 1);
    actor.set_word(role_word::frame_begin + 10U, 1);
    helper.set_word(role_word::hp, 500);
    helper.set_word(role_word::maximum_hp, 500);
    helper.set_word(role_word::physical_power, 100);
    helper.set_word(role_word::speed, 0);
    helper.set_word(role_word::medicine, 100);
    for (std::size_t slot = 2U; slot < 4U; ++slot) {
        auto& enemy = ranger->roles[static_cast<std::size_t>(
            combatants[slot].words[combatant_word::role_id])];
        enemy.set_word(role_word::hp, 5'000);
        enemy.set_word(role_word::maximum_hp, 5'000);
        enemy.set_word(role_word::defence, 0);
        enemy.set_word(role_word::anti_poison, 100);
        enemy.set_word(role_word::speed, 0);
    }
    auto& magic = ranger->magics[5U];
    magic.set_word(magic_word::sound_id, 7);
    magic.set_word(magic_word::magic_type, 0);
    magic.set_word(magic_word::effect_id, 0);
    magic.set_word(magic_word::hurt_type, 0);
    magic.set_word(magic_word::attack_area_type, 1);
    magic.set_word(magic_word::need_mp, 5);
    magic.set_word(magic_word::attack_begin + 2U, 20);
    magic.set_word(magic_word::select_distance_begin + 2U, 20);
    magic.set_word(magic_word::attack_distance_begin + 2U, 0);

    session->setup().enable_automatic_mode();
    session->advance(1'800U);
    OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
    OL_CHECK(session->current_actor_slot() == 0U);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(1'800U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_action);
    session->advance(1'800U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_prelude_present);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(1'800U);
    for (std::uint32_t tick = 1'801U; tick < 1'808U; ++tick) {
        session->advance(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_wait);
    }
    session->advance(1'808U);
    OL_CHECK(session->valid());
    OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_step_present);
    OL_CHECK(combatants[0U].words[combatant_word::ai_action] ==
             static_cast<std::int16_t>(BattleAiAction::request_medicine));
    OL_CHECK(combatants[0U].round_value == 0);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(1'808U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_wait);
    session->advance(1'809U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_movement_wait);
    session->advance(1'810U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_frame_present);
    OL_CHECK(actor.word(role_word::physical_power) == 99);
    OL_CHECK(session->take_audio_commands() ==
             immediate_magic_audio_commands(7, 0));

    std::uint32_t tick = 1'810U;
    std::size_t magic_frames = 0U;
    std::uint64_t first_magic_hash = 0U;
    while (session->phase() == BattleSessionPhase::ai_magic_frame_present &&
           magic_frames < 20U) {
        OL_CHECK(session->render(*framebuffer));
        if (magic_frames == 0U) {
            first_magic_hash = fnv1a_bytes(framebuffer->pixels());
        }
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_wait);
        session->advance(tick);
        session->advance(++tick);
        ++magic_frames;
    }
    OL_CHECK(magic_frames == 10U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_frame_present);
    std::size_t damage_frames = 0U;
    while (session->phase() == BattleSessionPhase::ai_damage_frame_present &&
           damage_frames < 20U) {
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(tick);
        OL_CHECK(session->phase() == BattleSessionPhase::ai_damage_wait);
        session->advance(tick);
        session->advance(++tick);
        ++damage_frames;
    }
    OL_CHECK(damage_frames == 10U);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_attack_commit_present);
    OL_CHECK(session->render(*framebuffer));
    session->finish_presented_tick(tick);
    OL_CHECK(session->phase() == BattleSessionPhase::ai_attack_commit_wait);
    session->advance(tick);
    session->advance(++tick);
    OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
    OL_CHECK(session->current_actor_slot() == 1U);
    OL_CHECK(combatants[0U].words[combatant_word::action_done] == 1);
    OL_CHECK(combatants[0U].words[combatant_word::ai_action] ==
             static_cast<std::int16_t>(BattleAiAction::request_medicine));
    OL_CHECK(actor.word(role_word::mp) == 15);
    OL_CHECK(actor.word(role_word::physical_power) == 96);
    OL_CHECK(first_magic_hash == 0xcc6a249ebb919a23ULL);
    OL_CHECK(random.state() == 3'295'386'429U);

    const auto hash_path = log_path.parent_path() / "b8-battle-ai-request.hash";
    std::ofstream hash_file{hash_path, std::ios::binary | std::ios::trunc};
    OL_CHECK(hash_file.good());
    hash_file << "first_magic=0x" << std::hex << first_magic_hash << '\n';
    hash_file << "random_state=" << std::dec << random.state() << '\n';
    hash_file.close();
    OL_CHECK(hash_file.good());

    openlegend::diagnostics::shutdown_logging();
    std::ifstream log_file{log_path, std::ios::binary};
    const std::string log_text{
        std::istreambuf_iterator<char>{log_file}, std::istreambuf_iterator<char>{}};
    OL_CHECK(log_text.find("battle AI action selected id=2 slot=0 action=8") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI movement ready id=2 slot=0 mode=0") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI movement continuation ready id=2 slot=0 continuation=5") !=
             std::string::npos);
    OL_CHECK(log_text.find(
                 "battle AI request attack ready id=2 slot=0 action=8 target=1") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle AI attack ready id=2 slot=0 magic_slot=0") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle AI attack complete id=2 slot=0 iterations=1") !=
             std::string::npos);
}

void run_battle_session_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    const auto log_path =
        openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-session.log";
    std::error_code log_error;
    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);

    auto ranger = make_ranger({0, 2, -1, -1, -1, -1});
    for (const auto role_id : {0U, 2U}) {
        auto& role = ranger.roles[role_id];
        role.name = std::u8string{static_cast<char8_t>('A' + role_id)};
    }
    openlegend::random::LegacyRandom random{1U};
    BattleSession session{data_root, ranger, random, 2, true};
    OL_CHECK(session.valid());
    OL_CHECK(session.grants_experience());
    OL_CHECK(session.phase() == BattleSessionPhase::party_selection);
    OL_CHECK(session.setup().party_prefix_length() == 2U);

    openlegend::render::IndexedFramebuffer framebuffer;
    for (std::size_t index = 0U; index < framebuffer.pixels().size(); ++index) {
        framebuffer.pixels()[index] = static_cast<std::uint8_t>(index % 251U);
    }
    OL_CHECK(session.render(framebuffer));
    const auto selection_hash = fnv1a_bytes(framebuffer.pixels());
    OL_CHECK(selection_hash == 0xa208e017148c08d7ULL);
    OL_CHECK(session.render(framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) == selection_hash);
    framebuffer.pixels()[0U] = 123U;
    OL_CHECK(session.render(framebuffer));
    OL_CHECK(framebuffer.pixels()[0U] == 0U);
    framebuffer.pixels()[0U] = 123U;
    OL_CHECK(session.render(framebuffer, true));
    OL_CHECK(framebuffer.pixels()[0U] == 123U);

    for (std::size_t index = 0U; index < session.setup().party_prefix_length(); ++index) {
        if (session.setup().selection_states()[index] == 0) {
            static_cast<void>(session.handle_key(0x0DU));
        }
        OL_CHECK(session.handle_key(0x98U) == BattleSessionInputResult::changed);
    }
    OL_CHECK(session.setup().cursor() == session.setup().party_prefix_length());
    OL_CHECK(session.handle_key(0x0DU) == BattleSessionInputResult::selection_complete);
    finish_battle_entry_fade(session);
    OL_CHECK(session.setup().combatant_count() == 4);
    constexpr std::array<std::int16_t, 4> kExpectedRoles{0, 1, 2, 4};
    for (std::size_t slot = 0U; slot < kExpectedRoles.size(); ++slot) {
        OL_CHECK(session.setup().combatants()[slot].words[combatant_word::role_id] ==
                 kExpectedRoles[slot]);
    }
    OL_CHECK(session.view_x() == 19 && session.view_y() == 13);
    OL_CHECK(session.render(framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) == 0x03446a8a41ef2ec6ULL);

    session.finish_presented_tick();
    OL_CHECK(session.phase() == BattleSessionPhase::initial_fade);
    OL_CHECK(session.fade_frame_count() > 0U);
    for (std::size_t frame = 0U; frame < session.fade_frame_count(); ++frame) {
        OL_CHECK(session.fade_frame() == frame);
        OL_CHECK(session.render(framebuffer));
        session.finish_presented_tick();
    }
    OL_CHECK(session.phase() == BattleSessionPhase::round_start);
    ranger.roles[0U].set_word(role_word::speed, 100);
    ranger.roles[0U].set_word(role_word::physical_power, 60);
    ranger.roles[0U].set_word(role_word::mp, 25);
    ranger.roles[0U].set_word(role_word::use_poison, 20);
    ranger.roles[0U].set_word(role_word::detoxification, 20);
    ranger.roles[0U].set_word(role_word::medicine, 20);
    ranger.roles[0U].set_word(role_word::magic_id_begin, 5);
    ranger.roles[0U].set_word(role_word::magic_id_begin + 2U, 6);
    ranger.magics[5U].set_word(magic_word::need_mp, 25);
    ranger.magics[6U].set_word(magic_word::need_mp, 20);
    auto magic5_name = std::span<std::uint8_t>{ranger.magics[5U].bytes}.subspan(
        magic_word::name_byte, magic_word::name_bytes);
    auto magic6_name = std::span<std::uint8_t>{ranger.magics[6U].bytes}.subspan(
        magic_word::name_byte, magic_word::name_bytes);
    std::ranges::fill(magic5_name, std::uint8_t{0U});
    std::ranges::fill(magic6_name, std::uint8_t{0U});
    std::ranges::copy(std::array<std::uint8_t, 4>{0xA7U, 0xF0U, 0xC0U, 0xBBU},
                      magic5_name.begin());
    std::ranges::copy(std::array<std::uint8_t, 6>{
                          0xADU, 0xB0U, 0xC0U, 0x59U, 0xAFU, 0xABU},
                      magic6_name.begin());
    session.advance();
    OL_CHECK(session.phase() == BattleSessionPhase::actor_present);
    OL_CHECK(session.render(framebuffer));
    session.finish_presented_tick();
    finish_player_menu_redraw(session);
    OL_CHECK(session.phase() == BattleSessionPhase::player_action);
    OL_CHECK((session.player_action_menu().available ==
              std::array<std::int16_t, 10>{1, 1, 1, 1, 1, 1, 1, 1, 1, 1}));
    OL_CHECK(session.player_action_menu().available_count == 10U);
    OL_CHECK(session.render_state().secondary_cursor_visible);
    const auto& menu_actor = session.setup().combatants()[session.current_actor_slot()].words;
    OL_CHECK((session.render_state().secondary_cursor == BattlePathCoord{
        menu_actor[combatant_word::x], menu_actor[combatant_word::y]}));
    OL_CHECK(session.player_action_menu().cursor == 0U);
    OL_CHECK(session.player_action_menu().selected_action == -1);
    OL_CHECK(session.render(framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) != 0U);
    OL_CHECK(session.handle_key(0x9EU) == BattleSessionInputResult::action_changed);
    OL_CHECK(session.player_action_menu().cursor == 9U);
    OL_CHECK(session.handle_key(0x98U) == BattleSessionInputResult::action_changed);
    OL_CHECK(session.player_action_menu().cursor == 0U);
    OL_CHECK(session.handle_key(0x9CU) == BattleSessionInputResult::action_changed);
    OL_CHECK(session.player_action_menu().cursor == 1U);
    OL_CHECK(session.handle_key(0x20U) == BattleSessionInputResult::action_selected);
    OL_CHECK(session.phase() == BattleSessionPhase::player_magic_selection);
    OL_CHECK(session.player_menu_uses_key_states());
    OL_CHECK(session.player_action_menu().selected_action ==
             static_cast<std::int16_t>(BattlePlayerAction::attack));
    OL_CHECK(!session.render_state().secondary_cursor_visible);
    OL_CHECK(session.player_magic_selection().has_value());
    OL_CHECK(session.player_magic_selection()->learned_count == 2);
    OL_CHECK(session.player_magic_selection()->available_count == 2);
    OL_CHECK(session.player_magic_selection()->available_slots[0U] == 0);
    OL_CHECK(session.player_magic_selection()->available_slots[1U] == 2);
    OL_CHECK(session.handle_key(0x98U) == BattleSessionInputResult::ignored);
    OL_CHECK(session.player_magic_selection()->cursor == 0);
    OL_CHECK(session.render(framebuffer));
    const auto magic_cursor_0_hash = fnv1a_bytes(framebuffer.pixels());
    OL_CHECK(magic_cursor_0_hash != 0U);
    session.finish_presented_tick();
    OL_CHECK(session.handle_key(0x9CU) == BattleSessionInputResult::ignored);
    OL_CHECK(session.handle_key(0x9AU) == BattleSessionInputResult::ignored);
    OL_CHECK(session.handle_key(0x98U) == BattleSessionInputResult::magic_changed);
    OL_CHECK(session.player_magic_selection()->cursor == 1);
    OL_CHECK(session.handle_key(0x98U) == BattleSessionInputResult::ignored);
    OL_CHECK(session.render(framebuffer));
    const auto magic_cursor_1_hash = fnv1a_bytes(framebuffer.pixels());
    OL_CHECK(magic_cursor_1_hash != 0U);
    session.finish_presented_tick();
    OL_CHECK(session.handle_key(0x98U) == BattleSessionInputResult::magic_changed);
    OL_CHECK(session.player_magic_selection()->cursor == 0);
    OL_CHECK(session.handle_key(0x9EU) == BattleSessionInputResult::ignored);
    OL_CHECK(session.render(framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) == magic_cursor_0_hash);
    session.finish_presented_tick();
    OL_CHECK(session.handle_key(0x9EU) == BattleSessionInputResult::magic_changed);
    OL_CHECK(session.player_magic_selection()->cursor == 1);
    OL_CHECK(session.handle_key(0x1BU) == BattleSessionInputResult::ignored);
    session.set_cursor_selection_input_states(false, false, false, false, true);
    OL_CHECK(session.render(framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) == magic_cursor_1_hash);
    session.finish_presented_tick();
    OL_CHECK(session.phase() == BattleSessionPhase::player_action_return_present);
    OL_CHECK(session.take_clear_cursor_selection_key_request() == 0x1BU);
    session.set_cursor_selection_input_states(false, false, false, false, false);
    finish_player_menu_redraw(session);
    OL_CHECK(session.phase() == BattleSessionPhase::player_action);
    OL_CHECK(!session.render_state().secondary_cursor_visible);
    OL_CHECK(session.player_action_menu().cursor == 1U);
    OL_CHECK(session.player_action_menu().selected_action == -1);
    OL_CHECK(session.handle_key(0x20U) == BattleSessionInputResult::action_selected);
    OL_CHECK(session.phase() == BattleSessionPhase::player_magic_selection);
    static_cast<void>(session.take_clear_confirmation_states_request());

    session.set_player_menu_direction_states(true, true);
    session.set_cursor_selection_input_states(false, false, false, false, true);
    OL_CHECK(session.render(framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) == magic_cursor_0_hash);
    session.finish_presented_tick();
    OL_CHECK(session.player_magic_selection()->cursor == 1);
    OL_CHECK(session.needs_immediate_frame(0U));
    OL_CHECK(session.take_clear_player_menu_direction_request() == 0x98U);
    OL_CHECK(session.take_clear_cursor_selection_key_request() == 0U);
    OL_CHECK(!session.take_clear_confirmation_states_request());

    session.set_player_menu_direction_states(false, true);
    OL_CHECK(session.render(framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) == magic_cursor_1_hash);
    session.finish_presented_tick();
    OL_CHECK(session.player_magic_selection()->cursor == 0);
    OL_CHECK(session.take_clear_player_menu_direction_request() == 0x9EU);
    OL_CHECK(session.take_clear_cursor_selection_key_request() == 0U);

    session.set_player_menu_direction_states(true, false);
    OL_CHECK(session.render(framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) == magic_cursor_0_hash);
    session.finish_presented_tick();
    OL_CHECK(session.player_magic_selection()->cursor == 1);
    OL_CHECK(session.take_clear_player_menu_direction_request() == 0x98U);

    session.set_player_menu_direction_states(false, false);
    session.set_confirmation_state(true);
    OL_CHECK(session.render(framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) == magic_cursor_1_hash);
    session.finish_presented_tick();
    OL_CHECK(session.phase() == BattleSessionPhase::player_targeting_select);
    OL_CHECK(session.selected_magic_slot() == 2);
    OL_CHECK(!session.player_magic_selection().has_value());
    OL_CHECK(session.take_clear_confirmation_states_request());
    OL_CHECK(session.take_clear_cursor_selection_key_request() == 0U);

    openlegend::diagnostics::shutdown_logging();
    std::ifstream log_file{log_path, std::ios::binary};
    const std::string log_text{
        std::istreambuf_iterator<char>{log_file}, std::istreambuf_iterator<char>{}};
    OL_CHECK(log_text.find("battle session initialized id=2") != std::string::npos);
    OL_CHECK(log_text.find("battle party selection complete id=2") != std::string::npos);
    OL_CHECK(log_text.find("battle initial frame presented id=2") != std::string::npos);
    OL_CHECK(log_text.find("battle initial fade complete id=2") != std::string::npos);
    OL_CHECK(log_text.find("battle round actor ready id=2") != std::string::npos);
    OL_CHECK(log_text.find("battle actor dispatch id=2") != std::string::npos);
    OL_CHECK(log_text.find("battle player action menu ready id=2") != std::string::npos);
    OL_CHECK(log_text.find("battle player action selected id=2") != std::string::npos);
    OL_CHECK(log_text.find("battle player magic selection ready id=2") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player magic cursor id=2") != std::string::npos);
    OL_CHECK(log_text.find("battle player magic selection cancelled id=2") !=
             std::string::npos);
    OL_CHECK(log_text.find("battle player magic selected id=2") != std::string::npos);

    const auto reach_player_menu_initial = [&](BattleSession& target) {
        OL_CHECK(target.valid());
        finish_battle_entry_fade(target);
        OL_CHECK(target.render(framebuffer));
        target.finish_presented_tick();
        for (std::size_t frame = 0U; frame < target.fade_frame_count(); ++frame) {
            OL_CHECK(target.render(framebuffer));
            target.finish_presented_tick();
        }
        OL_CHECK(target.phase() == BattleSessionPhase::round_start);
        target.advance();
        OL_CHECK(target.phase() == BattleSessionPhase::actor_present);
        OL_CHECK(target.render(framebuffer));
        target.finish_presented_tick();
        OL_CHECK(target.phase() == BattleSessionPhase::player_action_initial_present);
    };
    const auto reach_player_action = [&](BattleSession& target) {
        reach_player_menu_initial(target);
        finish_player_menu_redraw(target);
        OL_CHECK(target.phase() == BattleSessionPhase::player_action);
    };

    auto state_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    state_ranger.roles[1U].set_word(role_word::hp, 100);
    state_ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    state_ranger.roles[1U].set_word(role_word::physical_power, 100);
    state_ranger.roles[1U].set_word(role_word::speed, 30);
    state_ranger.roles[3U].set_word(role_word::hp, 100);
    state_ranger.roles[3U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom state_random{1U};
    BattleSession state_session{data_root, state_ranger, state_random, 4, false};
    reach_player_menu_initial(state_session);
    state_session.set_player_menu_direction_states(true, true);
    state_session.set_confirmation_state(true);
    OL_CHECK(state_session.render(framebuffer));
    const auto state_initial_menu_hash = fnv1a_bytes(framebuffer.pixels());
    state_session.finish_presented_tick();
    OL_CHECK(state_session.phase() == BattleSessionPhase::player_action);
    OL_CHECK(state_session.player_action_menu().cursor == 0U);
    OL_CHECK(state_session.player_action_menu().selected_action == -1);
    OL_CHECK(state_session.take_clear_player_menu_direction_request() == 0U);
    OL_CHECK(!state_session.take_clear_confirmation_states_request());
    OL_CHECK(state_session.render(framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) == state_initial_menu_hash);
    state_session.finish_presented_tick();
    OL_CHECK(state_session.player_action_menu().cursor == 2U);
    OL_CHECK(state_session.take_clear_player_menu_direction_request() == 0x98U);
    OL_CHECK(!state_session.take_clear_confirmation_states_request());
    state_session.set_player_menu_direction_states(false, true);
    OL_CHECK(state_session.render(framebuffer));
    state_session.finish_presented_tick();
    OL_CHECK(state_session.player_action_menu().cursor == 0U);
    OL_CHECK(state_session.take_clear_player_menu_direction_request() == 0x9EU);
    OL_CHECK(!state_session.take_clear_confirmation_states_request());
    state_session.set_player_menu_direction_states(false, false);
    OL_CHECK(state_session.render(framebuffer));
    state_session.finish_presented_tick();
    OL_CHECK(state_session.phase() == BattleSessionPhase::player_movement_select);
    OL_CHECK(state_session.take_clear_confirmation_states_request());
    OL_CHECK(!state_session.render_state().secondary_cursor_visible);

    auto released_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    released_ranger.roles[1U].set_word(role_word::hp, 100);
    released_ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    released_ranger.roles[1U].set_word(role_word::physical_power, 100);
    released_ranger.roles[1U].set_word(role_word::speed, 30);
    released_ranger.roles[3U].set_word(role_word::hp, 100);
    released_ranger.roles[3U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom released_random{1U};
    BattleSession released_session{
        data_root, released_ranger, released_random, 4, false};
    reach_player_menu_initial(released_session);
    released_session.set_player_menu_direction_states(true, false);
    released_session.set_player_menu_direction_states(false, false);
    OL_CHECK(released_session.render(framebuffer));
    released_session.finish_presented_tick();
    OL_CHECK(released_session.render(framebuffer));
    released_session.finish_presented_tick();
    OL_CHECK(released_session.phase() == BattleSessionPhase::player_action);
    OL_CHECK(released_session.player_action_menu().cursor == 0U);
    OL_CHECK(released_session.take_clear_player_menu_direction_request() == 0U);
    OL_CHECK(released_session.handle_key(0x1BU) == BattleSessionInputResult::ignored);
    OL_CHECK(released_session.phase() == BattleSessionPhase::player_action);

    auto non_one_done_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    non_one_done_ranger.roles[1U].set_word(role_word::hp, 100);
    non_one_done_ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    non_one_done_ranger.roles[3U].set_word(role_word::hp, 100);
    non_one_done_ranger.roles[3U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom non_one_done_random{1U};
    BattleSession non_one_done_session{
        data_root, non_one_done_ranger, non_one_done_random, 4, false};
    reach_player_action(non_one_done_session);
    const std::vector<std::uint8_t> non_one_menu_frame{
        framebuffer.pixels().begin(), framebuffer.pixels().end()};
    non_one_done_session.setup().combatants()[0U]
        .words[combatant_word::action_done] = 2;
    move_player_action_cursor(non_one_done_session, BattlePlayerAction::status);
    OL_CHECK(non_one_done_session.handle_key(0x20U) ==
             BattleSessionInputResult::action_selected);
    OL_CHECK(non_one_done_session.phase() == BattleSessionPhase::player_status_selection);
    OL_CHECK(non_one_done_session.render(framebuffer));
    non_one_done_session.finish_presented_tick();
    const std::vector<std::uint8_t> non_one_callee_frame{
        framebuffer.pixels().begin(), framebuffer.pixels().end()};
    const auto menu_height =
        17U * non_one_done_session.player_action_menu().available_count + 10U;
    std::size_t retained_pixel = non_one_callee_frame.size();
    for (std::size_t index = 0U; index < non_one_callee_frame.size(); ++index) {
        const auto x = index % 320U;
        const auto y = index / 320U;
        const auto outside_menu = x < 20U || x >= 62U ||
            y < 19U || y >= 19U + menu_height;
        if (outside_menu && non_one_callee_frame[index] != non_one_menu_frame[index]) {
            retained_pixel = index;
            break;
        }
    }
    OL_CHECK(retained_pixel < non_one_callee_frame.size());
    OL_CHECK(non_one_done_session.handle_key(0x1BU) ==
             BattleSessionInputResult::status_cancelled);
    OL_CHECK(non_one_done_session.phase() == BattleSessionPhase::player_action);
    OL_CHECK(non_one_done_session.player_action_menu().selected_action == -1);
    OL_CHECK(!non_one_done_session.render_state().secondary_cursor_visible);
    OL_CHECK(non_one_done_session.render(framebuffer));
    OL_CHECK(framebuffer.pixels()[retained_pixel] == non_one_callee_frame[retained_pixel]);
    OL_CHECK(framebuffer.pixels()[retained_pixel] != non_one_menu_frame[retained_pixel]);
    non_one_done_session.finish_presented_tick();

    auto filtered_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    openlegend::random::LegacyRandom filtered_random{1U};
    BattleSession filtered_session{
        data_root, filtered_ranger, filtered_random, 4, false};
    reach_player_action(filtered_session);
    OL_CHECK((filtered_session.player_action_menu().available ==
              std::array<std::int16_t, 10>{0, 0, 0, 0, 0, 1, 1, 1, 1, 1}));
    OL_CHECK(filtered_session.player_action_menu().available_count == 5U);
    OL_CHECK(filtered_session.handle_key(0x0DU) == BattleSessionInputResult::action_selected);
    OL_CHECK(filtered_session.player_action_menu().selected_action ==
             static_cast<std::int16_t>(BattlePlayerAction::item));

    auto wait_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    wait_ranger.roles[1U].set_word(role_word::hp, 100);
    wait_ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    wait_ranger.roles[3U].set_word(role_word::hp, 100);
    wait_ranger.roles[3U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom wait_random{1U};
    BattleSession wait_session{data_root, wait_ranger, wait_random, 4, false};
    reach_player_action(wait_session);
    move_player_action_cursor(wait_session, BattlePlayerAction::wait);
    OL_CHECK(wait_session.handle_key(0x0DU) == BattleSessionInputResult::action_selected);
    OL_CHECK(wait_random.state() == 1U);
    OL_CHECK(wait_session.phase() == BattleSessionPhase::player_action_return_present);
    finish_player_menu_redraw(wait_session);
    OL_CHECK(wait_session.phase() == BattleSessionPhase::actor_present);
    OL_CHECK(wait_session.current_actor_slot() == 0U);
    OL_CHECK(wait_session.setup().combatants()[0U].words[combatant_word::role_id] == 3);
    OL_CHECK(wait_session.setup().combatants()[1U].words[combatant_word::role_id] == 1);
    OL_CHECK(wait_session.setup().combatants()[1U].words[combatant_word::action_done] == 0);
    OL_CHECK(wait_random.state() == 1U);

    auto rest_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    rest_ranger.roles[1U].set_word(role_word::hp, 100);
    rest_ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    rest_ranger.roles[3U].set_word(role_word::hp, 100);
    rest_ranger.roles[3U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom rest_random{1U};
    BattleSession rest_session{data_root, rest_ranger, rest_random, 4, false};
    reach_player_action(rest_session);
    move_player_action_cursor(rest_session, BattlePlayerAction::rest);
    OL_CHECK(rest_session.handle_key(0x20U) == BattleSessionInputResult::action_selected);
    OL_CHECK(rest_session.phase() == BattleSessionPhase::actor_present);
    OL_CHECK(rest_session.current_actor_slot() == 1U);
    OL_CHECK(rest_session.setup().combatants()[0U].words[combatant_word::action_done] == 1);
    OL_CHECK(rest_ranger.roles[1U].word(role_word::physical_power) == 5);

    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);
    auto movement_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    movement_ranger.roles[1U].set_word(role_word::hp, 100);
    movement_ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    movement_ranger.roles[1U].set_word(role_word::physical_power, 10);
    movement_ranger.roles[1U].set_word(role_word::speed, 30);
    movement_ranger.roles[3U].set_word(role_word::hp, 100);
    movement_ranger.roles[3U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom movement_random{1U};
    BattleSession movement_session{
        data_root, movement_ranger, movement_random, 4, false};
    reach_player_action(movement_session);
    OL_CHECK(
        movement_session.setup().combatants()[0U].round_value == 2);
    OL_CHECK(movement_session.handle_key(0x0DU) == BattleSessionInputResult::action_selected);
    OL_CHECK(movement_session.phase() == BattleSessionPhase::player_movement_select);
    OL_CHECK((movement_session.active_cursor() == BattlePathCoord{26, 24}));
    OL_CHECK(movement_session.cursor_presentations_before_input() == 2U);
    OL_CHECK(movement_session.handle_key(0x1BU) == BattleSessionInputResult::ignored);
    OL_CHECK(movement_session.render(framebuffer));
    movement_session.finish_presented_tick(200U);
    OL_CHECK(movement_session.cursor_presentations_before_input() == 1U);
    OL_CHECK(movement_session.handle_key(0x1BU) == BattleSessionInputResult::ignored);
    OL_CHECK(movement_session.render(framebuffer));
    movement_session.finish_presented_tick(200U);
    OL_CHECK(movement_session.cursor_presentations_before_input() == 0U);
    OL_CHECK(movement_session.handle_key(0x1BU) ==
             BattleSessionInputResult::cursor_cancelled);
    OL_CHECK((BattlePathCoord{
                  movement_session.setup().combatants()[0U].words[combatant_word::x],
                  movement_session.setup().combatants()[0U].words[combatant_word::y]} ==
              BattlePathCoord{26, 24}));
    OL_CHECK(
        movement_session.setup().combatants()[0U].round_value == 2);
    OL_CHECK(movement_ranger.roles[1U].word(role_word::physical_power) == 10);
    finish_player_menu_redraw(movement_session);
    OL_CHECK(movement_session.phase() == BattleSessionPhase::player_action);
    OL_CHECK(movement_session.player_action_menu().available[0U] == 1);

    OL_CHECK(movement_session.handle_key(0x20U) == BattleSessionInputResult::action_selected);
    finish_cursor_presentations(movement_session);
    OL_CHECK(movement_session.handle_key(0x0DU) == BattleSessionInputResult::ignored);
    OL_CHECK(movement_session.cursor_presentations_before_input() == 1U);
    OL_CHECK(movement_session.handle_key(0x98U) == BattleSessionInputResult::ignored);
    OL_CHECK((movement_session.active_cursor() == BattlePathCoord{26, 24}));
    finish_cursor_presentations(movement_session);
    OL_CHECK(movement_session.handle_key(0x98U) ==
             BattleSessionInputResult::cursor_changed);
    OL_CHECK((movement_session.active_cursor() == BattlePathCoord{26, 25}));
    finish_cursor_presentations(movement_session);
    OL_CHECK(movement_session.handle_key(0x0DU) ==
             BattleSessionInputResult::cursor_selected);
    OL_CHECK(movement_session.phase() ==
             BattleSessionPhase::player_movement_step_present);
    OL_CHECK(movement_session.setup().combatants()[0U].words[combatant_word::x] == 26);
    OL_CHECK(movement_session.setup().combatants()[0U].words[combatant_word::y] == 25);
    OL_CHECK(
        movement_session.setup().combatants()[0U].round_value == 1);
    OL_CHECK(movement_session.render(framebuffer));
    movement_session.finish_presented_tick(200U);
    OL_CHECK(movement_session.phase() == BattleSessionPhase::player_movement_wait);
    movement_session.advance(200U);
    OL_CHECK(movement_session.phase() == BattleSessionPhase::player_movement_wait);
    movement_session.advance(201U);
    OL_CHECK(movement_session.phase() == BattleSessionPhase::player_movement_wait);
    movement_session.advance(202U);
    finish_player_menu_redraw(movement_session);
    OL_CHECK(movement_session.phase() == BattleSessionPhase::player_action);
    OL_CHECK(movement_session.player_action_menu().available[0U] == 1);

    OL_CHECK(movement_session.handle_key(0x96U) == BattleSessionInputResult::action_selected);
    finish_cursor_presentations(movement_session);
    OL_CHECK(movement_session.handle_key(0x9AU) ==
             BattleSessionInputResult::cursor_changed);
    OL_CHECK((movement_session.active_cursor() == BattlePathCoord{25, 25}));
    finish_cursor_presentations(movement_session);
    OL_CHECK(movement_session.handle_key(0x20U) ==
             BattleSessionInputResult::cursor_selected);
    OL_CHECK(movement_session.setup().combatants()[0U].words[combatant_word::x] == 25);
    OL_CHECK(movement_session.setup().combatants()[0U].words[combatant_word::y] == 25);
    OL_CHECK(
        movement_session.setup().combatants()[0U].round_value == 0);
    OL_CHECK(movement_ranger.roles[1U].word(role_word::physical_power) == 10);
    OL_CHECK(movement_session.render(framebuffer));
    movement_session.finish_presented_tick(202U);
    movement_session.advance(203U);
    OL_CHECK(movement_session.phase() == BattleSessionPhase::player_movement_wait);
    movement_session.advance(204U);
    finish_player_menu_redraw(movement_session);
    OL_CHECK(movement_session.phase() == BattleSessionPhase::player_action);
    OL_CHECK(movement_session.player_action_menu().available[0U] == 0);
    OL_CHECK(movement_session.player_action_menu().available_count == 5U);
    openlegend::diagnostics::shutdown_logging();
    std::ifstream movement_log_file{log_path, std::ios::binary};
    const std::string movement_log_text{
        std::istreambuf_iterator<char>{movement_log_file},
        std::istreambuf_iterator<char>{}};
    OL_CHECK(movement_log_text.find("battle player movement selection ready id=4") !=
             std::string::npos);
    OL_CHECK(movement_log_text.find("battle player movement cursor id=4") !=
             std::string::npos);
    OL_CHECK(movement_log_text.find("battle player movement step id=4") !=
             std::string::npos);
    OL_CHECK(movement_log_text.find("battle player movement step presented id=4") !=
             std::string::npos);
    OL_CHECK(movement_log_text.find(
                 "battle player action menu rebuilt after movement id=4") !=
             std::string::npos);

    auto cursor_input_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    cursor_input_ranger.roles[1U].set_word(role_word::hp, 100);
    cursor_input_ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    cursor_input_ranger.roles[1U].set_word(role_word::physical_power, 10);
    cursor_input_ranger.roles[1U].set_word(role_word::speed, 30);
    cursor_input_ranger.roles[3U].set_word(role_word::hp, 100);
    cursor_input_ranger.roles[3U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom cursor_input_random{1U};
    BattleSession cursor_input_session{
        data_root, cursor_input_ranger, cursor_input_random, 4, false};
    reach_player_action(cursor_input_session);
    OL_CHECK(cursor_input_session.handle_key(0x0DU) ==
             BattleSessionInputResult::action_selected);
    OL_CHECK(cursor_input_session.phase() == BattleSessionPhase::player_movement_select);
    OL_CHECK(cursor_input_session.cursor_selection_uses_key_states());
    OL_CHECK(cursor_input_session.take_clear_confirmation_states_request());
    OL_CHECK(!cursor_input_session.take_clear_confirmation_states_request());
    cursor_input_session.set_cursor_selection_input_states(
        true, true, true, true, true);
    cursor_input_session.set_confirmation_state(true);
    OL_CHECK(cursor_input_session.render(framebuffer));
    cursor_input_session.finish_presented_tick(300U);
    OL_CHECK(cursor_input_session.cursor_presentations_before_input() == 1U);
    OL_CHECK(cursor_input_session.take_clear_cursor_selection_key_request() == 0U);
    OL_CHECK((cursor_input_session.active_cursor() == BattlePathCoord{26, 24}));
    OL_CHECK(cursor_input_session.render(framebuffer));
    cursor_input_session.finish_presented_tick(300U);
    OL_CHECK(cursor_input_session.take_clear_cursor_selection_key_request() == 0x98U);
    OL_CHECK((cursor_input_session.active_cursor() == BattlePathCoord{26, 25}));
    for (const auto expected_key : std::array<std::uint8_t, 3>{0x9CU, 0x9AU, 0x9EU}) {
        OL_CHECK(cursor_input_session.render(framebuffer));
        cursor_input_session.finish_presented_tick(300U);
        OL_CHECK(cursor_input_session.take_clear_cursor_selection_key_request() ==
                 expected_key);
        OL_CHECK(cursor_input_session.phase() == BattleSessionPhase::player_movement_select);
    }
    OL_CHECK(cursor_input_session.render(framebuffer));
    cursor_input_session.finish_presented_tick(300U);
    OL_CHECK(cursor_input_session.take_clear_cursor_selection_key_request() == 0x1BU);
    OL_CHECK(cursor_input_session.phase() ==
             BattleSessionPhase::player_action_return_present);
    OL_CHECK(!cursor_input_session.take_clear_confirmation_states_request());

    auto rejected_confirmation_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    rejected_confirmation_ranger.roles[1U].set_word(role_word::hp, 100);
    rejected_confirmation_ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    rejected_confirmation_ranger.roles[1U].set_word(role_word::physical_power, 10);
    rejected_confirmation_ranger.roles[1U].set_word(role_word::speed, 30);
    rejected_confirmation_ranger.roles[3U].set_word(role_word::hp, 100);
    rejected_confirmation_ranger.roles[3U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom rejected_confirmation_random{1U};
    BattleSession rejected_confirmation_session{
        data_root,
        rejected_confirmation_ranger,
        rejected_confirmation_random,
        4,
        false};
    reach_player_action(rejected_confirmation_session);
    OL_CHECK(rejected_confirmation_session.handle_key(0x0DU) ==
             BattleSessionInputResult::action_selected);
    OL_CHECK(rejected_confirmation_session.take_clear_confirmation_states_request());
    rejected_confirmation_session.set_confirmation_state(true);
    OL_CHECK(rejected_confirmation_session.render(framebuffer));
    rejected_confirmation_session.finish_presented_tick(301U);
    OL_CHECK(rejected_confirmation_session.cursor_presentations_before_input() == 1U);
    OL_CHECK(!rejected_confirmation_session.take_clear_confirmation_states_request());
    OL_CHECK(rejected_confirmation_session.render(framebuffer));
    rejected_confirmation_session.finish_presented_tick(301U);
    OL_CHECK(rejected_confirmation_session.take_clear_confirmation_states_request());
    OL_CHECK(rejected_confirmation_session.cursor_presentations_before_input() == 1U);
    OL_CHECK((rejected_confirmation_session.active_cursor() == BattlePathCoord{26, 24}));

    const auto targeting_log_path = log_path.parent_path() / "b8-battle-targeting.log";
    std::filesystem::remove(targeting_log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 targeting_log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);
    auto& targeting_actor = filtered_ranger.roles[1U];
    targeting_actor.set_word(role_word::hp, 100);
    targeting_actor.set_word(role_word::maximum_hp, 100);
    targeting_actor.set_word(role_word::physical_power, 100);
    targeting_actor.set_word(role_word::use_poison, 30);
    targeting_actor.set_word(role_word::detoxification, 30);
    targeting_actor.set_word(role_word::medicine, 30);
    filtered_ranger.roles[3U].set_word(role_word::hp, 100);
    filtered_ranger.roles[3U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom targeting_random{1U};
    auto targeting_session = std::make_unique<BattleSession>(
        data_root, filtered_ranger, targeting_random, 4, false);
    reach_player_action(*targeting_session);
    OL_CHECK((targeting_session->player_action_menu().available ==
              std::array<std::int16_t, 10>{0, 0, 1, 1, 1, 1, 1, 1, 1, 1}));
    OL_CHECK(targeting_session->player_action_menu().available_count == 8U);
    OL_CHECK(targeting_session->handle_key(0x0DU) ==
             BattleSessionInputResult::action_selected);
    OL_CHECK(targeting_session->phase() == BattleSessionPhase::player_targeting_select);
    OL_CHECK((targeting_session->active_cursor() == BattlePathCoord{26, 24}));
    finish_cursor_presentations(*targeting_session);
    OL_CHECK(targeting_session->handle_key(0x1BU) ==
             BattleSessionInputResult::cursor_cancelled);
    finish_player_menu_redraw(*targeting_session);
    OL_CHECK(targeting_session->phase() == BattleSessionPhase::player_action);
    OL_CHECK(targeting_session->player_action_menu().cursor == 0U);
    OL_CHECK(targeting_session->player_action_menu().selected_action == -1);
    OL_CHECK(targeting_session->render(framebuffer));
    targeting_session->finish_presented_tick(250U);
    move_player_action_cursor(*targeting_session, BattlePlayerAction::detoxification);
    OL_CHECK(targeting_session->player_action_menu().cursor == 1U);
    OL_CHECK(targeting_session->handle_key(0x20U) ==
             BattleSessionInputResult::action_selected);
    OL_CHECK(targeting_session->phase() == BattleSessionPhase::player_targeting_select);
    OL_CHECK(targeting_session->player_action_menu().selected_action ==
             static_cast<std::int16_t>(BattlePlayerAction::detoxification));
    finish_cursor_presentations(*targeting_session);
    OL_CHECK(targeting_session->handle_key(0x1BU) ==
             BattleSessionInputResult::cursor_cancelled);
    OL_CHECK(targeting_session->player_action_menu().cursor == 1U);
    OL_CHECK(targeting_session->render(framebuffer));
    targeting_session->finish_presented_tick(250U);
    move_player_action_cursor(*targeting_session, BattlePlayerAction::medicine);
    OL_CHECK(targeting_session->player_action_menu().cursor == 2U);
    OL_CHECK(targeting_session->handle_key(0x20U) ==
             BattleSessionInputResult::action_selected);
    OL_CHECK(targeting_session->phase() == BattleSessionPhase::player_targeting_select);
    OL_CHECK(targeting_session->player_action_menu().selected_action ==
             static_cast<std::int16_t>(BattlePlayerAction::medicine));
    finish_cursor_presentations(*targeting_session);
    OL_CHECK(targeting_session->handle_key(0x1BU) ==
             BattleSessionInputResult::cursor_cancelled);
    OL_CHECK(targeting_session->player_action_menu().cursor == 2U);
    OL_CHECK(targeting_session->render(framebuffer));
    targeting_session->finish_presented_tick(250U);
    move_player_action_cursor(*targeting_session, BattlePlayerAction::use_poison);
    OL_CHECK(targeting_session->player_action_menu().cursor == 0U);
    OL_CHECK(targeting_session->handle_key(0x20U) ==
             BattleSessionInputResult::action_selected);
    finish_cursor_presentations(*targeting_session);
    OL_CHECK(targeting_session->handle_key(0x98U) ==
             BattleSessionInputResult::cursor_changed);
    OL_CHECK((targeting_session->active_cursor() == BattlePathCoord{26, 25}));
    finish_cursor_presentations(*targeting_session);
    OL_CHECK(targeting_session->handle_key(0x98U) ==
             BattleSessionInputResult::cursor_changed);
    OL_CHECK((targeting_session->active_cursor() == BattlePathCoord{26, 26}));
    finish_cursor_presentations(*targeting_session);
    OL_CHECK(targeting_session->handle_key(0x20U) ==
             BattleSessionInputResult::cursor_selected);
    OL_CHECK(targeting_session->phase() ==
             BattleSessionPhase::player_magic_frame_present);
    OL_CHECK((targeting_session->selected_player_target() == BattlePathCoord{26, 26}));
    OL_CHECK(targeting_session->player_action_menu().selected_action ==
             static_cast<std::int16_t>(BattlePlayerAction::use_poison));
    openlegend::diagnostics::shutdown_logging();
    std::ifstream targeting_log_file{targeting_log_path, std::ios::binary};
    const std::string targeting_log_text{
        std::istreambuf_iterator<char>{targeting_log_file},
        std::istreambuf_iterator<char>{}};
    OL_CHECK(targeting_log_text.find(
                 "battle player targeting ready id=4 slot=0 action=2 source=26,24 path_limit=3") !=
             std::string::npos);
    OL_CHECK(targeting_log_text.find(
                 "battle player targeting ready id=4 slot=0 action=3 source=26,24 path_limit=3") !=
             std::string::npos);
    OL_CHECK(targeting_log_text.find(
                 "battle player targeting ready id=4 slot=0 action=4 source=26,24 path_limit=3") !=
             std::string::npos);
    OL_CHECK(targeting_log_text.find(
                 "battle player targeting cursor id=4 slot=0 cursor=26,26") !=
             std::string::npos);
    OL_CHECK(targeting_log_text.find("battle player targeting cancelled id=4 slot=0") !=
             std::string::npos);
    OL_CHECK(targeting_log_text.find(
                 "battle player target selected id=4 slot=0 action=2 target=26,26") !=
             std::string::npos);

    auto automatic_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    automatic_ranger.roles[1U].set_word(role_word::hp, 100);
    automatic_ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    automatic_ranger.roles[3U].set_word(role_word::hp, 100);
    automatic_ranger.roles[3U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom automatic_random{1U};
    auto automatic_session_storage = std::make_unique<BattleSession>(
        data_root, automatic_ranger, automatic_random, 4, false);
    auto& automatic_session = *automatic_session_storage;
    reach_player_action(automatic_session);
    move_player_action_cursor(automatic_session, BattlePlayerAction::automatic);
    OL_CHECK(
        automatic_session.handle_key(0x0DU) == BattleSessionInputResult::action_selected);
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::automatic_present);
    OL_CHECK(!automatic_session.setup().automatic_enabled());
    OL_CHECK(automatic_random.state() == 1U);
    OL_CHECK(
        automatic_session.setup().combatants()[0U].words[combatant_word::action_done] == 0);
    automatic_session.advance(100U);
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::automatic_present);
    OL_CHECK(!automatic_session.setup().automatic_enabled());
    OL_CHECK(automatic_random.state() == 1U);
    OL_CHECK(automatic_session.render(framebuffer));
    const auto automatic_present_hash = fnv1a_bytes(framebuffer.pixels());
    OL_CHECK(!automatic_session.setup().automatic_enabled());
    OL_CHECK(automatic_random.state() == 1U);
    automatic_session.finish_presented_tick(100U);
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) == automatic_present_hash);
    OL_CHECK(automatic_session.setup().automatic_enabled());
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::ai_action);
    OL_CHECK(automatic_random.state() == 1U);
    OL_CHECK(
        automatic_session.setup().combatants()[0U].words[combatant_word::action_done] == 0);
    automatic_session.advance(100U);
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::ai_prelude_present);
    OL_CHECK(automatic_session.render(framebuffer));
    automatic_session.finish_presented_tick(100U);
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::ai_wait);
    automatic_session.advance(100U);
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::ai_wait);
    for (std::uint32_t tick = 101U; tick < 108U; ++tick) {
        automatic_session.advance(tick);
        OL_CHECK(automatic_session.phase() == BattleSessionPhase::ai_wait);
    }
    automatic_session.advance(108U);
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::actor_present);
    OL_CHECK(automatic_session.current_actor_slot() == 1U);
    OL_CHECK(automatic_ranger.roles[1U].word(role_word::physical_power) == 5);
    OL_CHECK(
        automatic_session.setup().combatants()[0U].words[combatant_word::action_done] == 1);

    automatic_session.set_confirmation_state(true);
    OL_CHECK(!automatic_session.setup().automatic_enabled());
    OL_CHECK(automatic_session.take_clear_confirmation_states_request());
    automatic_session.set_confirmation_state(false);
    automatic_session.setup().enable_automatic_mode();
    OL_CHECK(automatic_session.render(framebuffer));
    automatic_session.finish_presented_tick(108U);
    OL_CHECK(automatic_session.setup().automatic_enabled());
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::ai_action);
    automatic_session.advance(108U);
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::ai_prelude_present);
    OL_CHECK(automatic_session.render(framebuffer));
    automatic_session.finish_presented_tick(108U);
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::ai_wait);
    for (std::uint32_t tick = 109U; tick < 116U; ++tick) {
        automatic_session.advance(tick);
        OL_CHECK(automatic_session.phase() == BattleSessionPhase::ai_wait);
    }
    const auto automatic_status_role_id = static_cast<std::size_t>(
        automatic_session.setup().combatants()[1U].words[combatant_word::role_id]);
    auto& automatic_status_role = automatic_ranger.roles[automatic_status_role_id];
    automatic_status_role.set_word(role_word::hp, 100);
    automatic_status_role.set_word(role_word::maximum_hp, 100);
    automatic_status_role.set_word(role_word::hurt, 20);
    automatic_status_role.set_word(role_word::poison, 0);
    automatic_session.advance(116U);
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::round_wait);
    OL_CHECK(automatic_status_role.word(role_word::hp) == 99);
    OL_CHECK(automatic_ranger.roles[3U].word(role_word::physical_power) == 4);
    OL_CHECK(
        automatic_session.setup().combatants()[1U].words[combatant_word::action_done] == 1);
    automatic_session.set_confirmation_state(true);
    automatic_session.advance(0U);
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::round_wait);
    OL_CHECK(automatic_status_role.word(role_word::hp) == 99);
    OL_CHECK(!automatic_session.setup().automatic_enabled());
    OL_CHECK(automatic_session.take_clear_confirmation_states_request());
    OL_CHECK(!automatic_session.take_clear_confirmation_states_request());
    automatic_session.advance(1U);
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::actor_present);
    OL_CHECK(automatic_status_role.word(role_word::hp) == 99);
    OL_CHECK(automatic_session.current_actor_slot() == 0U);
    OL_CHECK(
        automatic_session.setup().combatants()[0U].words[combatant_word::action_done] == 1);
    OL_CHECK(!automatic_session.setup().automatic_enabled());
    OL_CHECK(automatic_session.render(framebuffer));
    automatic_session.finish_presented_tick(1U);
    OL_CHECK(!automatic_session.setup().automatic_enabled());
    finish_player_menu_redraw(automatic_session);
    OL_CHECK(automatic_session.phase() == BattleSessionPhase::player_action);
    OL_CHECK(
        automatic_session.setup().combatants()[0U].words[combatant_word::action_done] == 0);
    OL_CHECK(automatic_session.setup().combatants()[0U].words[combatant_word::ai_action] == 0);

    for (const auto poisoned_role_id : {1U, 3U}) {
        auto poisoned_ranger = make_ranger({0, 2, 3, -1, -1, -1});
        for (const auto role_id : {1U, 3U}) {
            poisoned_ranger.roles[role_id].hp = 100;
            poisoned_ranger.roles[role_id].maximum_hp = 1000;
            poisoned_ranger.roles[role_id].physical_power = 0;
        }
        auto& poisoned_role = poisoned_ranger.roles[poisoned_role_id];
        poisoned_role.hp = 1;
        poisoned_role.poison = 99;
        openlegend::random::LegacyRandom poisoned_random{1U};
        auto poisoned_session = std::make_unique<BattleSession>(
            data_root, poisoned_ranger, poisoned_random, 4, false);
        OL_CHECK(poisoned_session->valid());
        finish_battle_entry_fade(*poisoned_session);
        OL_CHECK(poisoned_session->render(framebuffer));
        poisoned_session->finish_presented_tick(0U);
        for (std::size_t frame = 0U; frame < poisoned_session->fade_frame_count(); ++frame) {
            OL_CHECK(poisoned_session->render(framebuffer));
            poisoned_session->finish_presented_tick(0U);
        }
        poisoned_session->setup().enable_automatic_mode();
        poisoned_session->advance(0U);
        for (std::uint32_t tick = 1U; tick < 100U &&
             poisoned_session->phase() != BattleSessionPhase::round_wait; ++tick) {
            const auto rendered = poisoned_session->render(framebuffer);
            OL_CHECK(rendered);
            if (!rendered || !poisoned_session->valid()) {
                break;
            }
            poisoned_session->finish_presented_tick(tick);
            poisoned_session->advance(tick);
        }
        OL_CHECK(poisoned_session->valid());
        OL_CHECK(poisoned_session->phase() == BattleSessionPhase::round_wait);
        OL_CHECK(poisoned_role.hp == 0);
        const auto random_after_round = poisoned_random.state();
        poisoned_session->advance(0U);
        OL_CHECK(poisoned_session->phase() == BattleSessionPhase::round_wait);
        OL_CHECK(poisoned_role.hp == 0);
        poisoned_session->advance(100U);
        OL_CHECK(poisoned_session->phase() == BattleSessionPhase::battle_outcome);
        OL_CHECK(poisoned_session->outcome() ==
            (poisoned_role_id == 1U ? BattleOutcome::defeat : BattleOutcome::victory));
        OL_CHECK(poisoned_random.state() == random_after_round);
    }

    std::filesystem::remove(log_path, log_error);
    OL_CHECK(openlegend::diagnostics::initialize_logging(
                 log_path, openlegend::diagnostics::LogLevel::debug) ==
             openlegend::diagnostics::LoggingInitializationStatus::initialized);
    auto escape_ranger = make_ranger({0, 2, -1, -1, -1, -1});
    for (std::size_t slot = 0U; slot < openlegend::model::kInventoryCount; ++slot) {
        escape_ranger.header.set_inventory(slot, openlegend::model::ItemId{-1}, 0);
    }
    for (const auto role_id : {0U, 1U, 2U, 4U}) {
        auto& role = escape_ranger.roles[role_id];
        role.set_word(role_word::hp, 100);
        role.set_word(role_word::maximum_hp, 100);
        role.set_word(role_word::hurt, 0);
        role.set_word(role_word::poison, 0);
        role.set_word(role_word::physical_power, 100);
        role.set_word(role_word::mp, 0);
        role.set_word(role_word::maximum_mp, 0);
        role.set_word(role_word::attack, 10);
        role.set_word(role_word::medicine, 0);
        role.set_word(role_word::detoxification, 0);
        role.set_word(role_word::use_poison, 0);
        role.set_word(role_word::speed, 0);
        for (std::size_t magic_slot = 0U; magic_slot < role_word::magic_count; ++magic_slot) {
            role.set_word(role_word::magic_id_begin + magic_slot, 0);
        }
    }
    escape_ranger.roles[0U].set_word(role_word::hp, 19);
    escape_ranger.roles[0U].set_word(role_word::speed, 45);
    openlegend::random::LegacyRandom escape_session_random{10U};
    BattleSession escape_session{
        data_root, escape_ranger, escape_session_random, 2, false};
    OL_CHECK(escape_session.valid());
    for (std::size_t index = 0U;
         index < escape_session.setup().party_prefix_length();
         ++index) {
        if (escape_session.setup().selection_states()[index] == 0) {
            static_cast<void>(escape_session.handle_key(0x0DU));
        }
        OL_CHECK(escape_session.handle_key(0x98U) == BattleSessionInputResult::changed);
    }
    OL_CHECK(escape_session.handle_key(0x0DU) ==
             BattleSessionInputResult::selection_complete);
    finish_battle_entry_fade(escape_session);
    OL_CHECK(escape_session.render(framebuffer));
    escape_session.finish_presented_tick(300U);
    for (std::size_t frame = 0U; frame < escape_session.fade_frame_count(); ++frame) {
        OL_CHECK(escape_session.render(framebuffer));
        escape_session.finish_presented_tick(300U);
    }
    escape_session.setup().enable_automatic_mode();
    escape_session.advance(300U);
    OL_CHECK(escape_session.phase() == BattleSessionPhase::actor_present);
    OL_CHECK(escape_session.current_actor_slot() == 0U);
    OL_CHECK(escape_session.setup().combatants()[0U].words[combatant_word::role_id] == 0);
    OL_CHECK(
        escape_session.setup().combatants()[0U].round_value == 3);
    const BattlePathCoord escape_source{
        escape_session.setup().combatants()[0U].words[combatant_word::x],
        escape_session.setup().combatants()[0U].words[combatant_word::y]};
    OL_CHECK(escape_session.render(framebuffer));
    escape_session.finish_presented_tick(300U);
    OL_CHECK(escape_session.phase() == BattleSessionPhase::ai_action);
    escape_session.advance(300U);
    OL_CHECK(escape_session.phase() == BattleSessionPhase::ai_prelude_present);
    OL_CHECK(escape_session.render(framebuffer));
    escape_session.finish_presented_tick(300U);
    for (std::uint32_t tick = 301U; tick < 308U; ++tick) {
        escape_session.advance(tick);
        OL_CHECK(escape_session.phase() == BattleSessionPhase::ai_wait);
    }
    escape_session.advance(308U);
    OL_CHECK(escape_session.phase() == BattleSessionPhase::ai_movement_step_present);
    OL_CHECK(escape_session.setup().combatants()[0U].words[combatant_word::ai_action] == 0);
    OL_CHECK((BattlePathCoord{
                  escape_session.setup().combatants()[0U].words[combatant_word::x],
                  escape_session.setup().combatants()[0U].words[combatant_word::y]} !=
              escape_source));
    OL_CHECK(
        escape_session.setup().combatants()[0U].round_value == 2);
    std::uint32_t movement_tick = 308U;
    std::size_t movement_steps = 0U;
    while (escape_session.phase() == BattleSessionPhase::ai_movement_step_present &&
           movement_steps < 4U) {
        OL_CHECK(escape_session.render(framebuffer));
        escape_session.finish_presented_tick(movement_tick);
        OL_CHECK(escape_session.phase() == BattleSessionPhase::ai_movement_wait);
        escape_session.advance(++movement_tick);
        OL_CHECK(escape_session.phase() == BattleSessionPhase::ai_movement_wait);
        escape_session.advance(++movement_tick);
        ++movement_steps;
    }
    OL_CHECK(movement_steps == 3U);
    OL_CHECK(escape_session.phase() == BattleSessionPhase::actor_present);
    OL_CHECK(escape_session.current_actor_slot() == 1U);
    const auto& escaped_actor = escape_session.setup().combatants()[0U].words;
    OL_CHECK((BattlePathCoord{
                  escaped_actor[combatant_word::x], escaped_actor[combatant_word::y]} ==
              BattlePathCoord{31, 22}));
    OL_CHECK(escape_session.setup().combatants()[0U].round_value == 0);
    OL_CHECK(escape_ranger.roles[0U].word(role_word::physical_power) == 100);
    OL_CHECK(escaped_actor[combatant_word::ai_action] == 0);
    OL_CHECK(escaped_actor[combatant_word::action_done] == 1);
    openlegend::diagnostics::shutdown_logging();
    std::ifstream escape_log_file{log_path, std::ios::binary};
    const std::string escape_log_text{
        std::istreambuf_iterator<char>{escape_log_file},
        std::istreambuf_iterator<char>{}};
    OL_CHECK(
        escape_log_text.find("source=30,24 destination=31,21 continuation=1") !=
        std::string::npos);
    OL_CHECK(escape_log_text.find(
                 "from=30,24 to=30,23 round_value=2 physical_power=100") !=
             std::string::npos);
    OL_CHECK(escape_log_text.find(
                 "from=30,23 to=31,23 round_value=1 physical_power=100") !=
             std::string::npos);
    OL_CHECK(escape_log_text.find(
                 "from=31,23 to=31,22 round_value=0 physical_power=100") !=
             std::string::npos);
    const std::string movement_presented{"battle AI movement step presented id=2"};
    std::size_t presented_count = 0U;
    for (std::size_t offset = 0U;
         (offset = escape_log_text.find(movement_presented, offset)) != std::string::npos;
         offset += movement_presented.size()) {
        ++presented_count;
    }
    OL_CHECK(presented_count == 3U);
}

void run_ngplus_ai_arithmetic_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    using namespace openlegend::battle;
    constexpr auto kMaximum = std::numeric_limits<std::int64_t>::max();
    constexpr auto kMinimum = std::numeric_limits<std::int64_t>::min();
    constexpr std::int64_t kWide = 5'000'000'000'000;
    struct Fixture {
        model::RuntimeRangerState ranger;
        model::NewGamePlusConfiguration configuration{.enabled = true};
        BattleData data;
        BattleSetup setup;

        explicit Fixture(const resource::DataRoot& root, const std::int64_t playthrough = 1)
            : ranger(make_ranger({0, 2, 3, -1, -1, -1})),
              data(root, 3),
              setup(data, ranger, nullptr, configuration, playthrough) {
            OL_CHECK(setup.valid());
            OL_CHECK(setup.apply(PartySelectionAction::previous) == PartySelectionResult::changed);
            OL_CHECK(setup.apply(PartySelectionAction::activate) == PartySelectionResult::complete);
            OL_CHECK(setup.combatant_count() == 5);
            for (std::size_t slot = 0U; slot < model::kInventoryCount; ++slot) {
                ranger.header.set_inventory(slot, model::ItemId{-1}, 0);
            }
            for (std::size_t slot = 0U; slot < 5U; ++slot) {
                auto& role = ranger.roles[slot];
                role.hp = role.maximum_hp = 100;
                role.mp = role.maximum_mp = 1000;
                role.physical_power = 100;
                role.attack = 10;
                role.hurt = role.poison = 0;
                role.medicine = role.detoxification = role.use_poison = 0;
                role.magic_ids.fill(model::MagicId{0});
                role.taking_items.fill(model::ItemId{-1});
                auto& combatant = setup.combatants()[slot];
                combatant.words[combatant_word::role_id] = static_cast<std::int16_t>(slot);
                combatant.words[combatant_word::side] = slot < 3U ? 0 : 1;
                combatant.words[combatant_word::occupancy_hidden] = 0;
                combatant.words[combatant_word::x] = static_cast<std::int16_t>(10 + slot);
                combatant.words[combatant_word::y] = static_cast<std::int16_t>(20 + slot);
                combatant.words[combatant_word::ai_action] = 77;
                combatant.words[combatant_word::ai_target] = -1;
                combatant.round_value = 0;
            }
        }
    };

    for (const auto playthrough : {1, 2, 999}) {
        Fixture fixture{data_root, playthrough};
        for (std::size_t slot = 0U; slot < 5U; ++slot) {
            fixture.ranger.roles[slot].attack = kWide;
            fixture.ranger.roles[slot].hp = kWide;
        }
        fixture.ranger.roles[2U].hp = 0;
        fixture.setup.combatants()[2U].words[combatant_word::occupancy_hidden] = 1;
        fixture.setup.combatants()[4U].words[combatant_word::occupancy_hidden] = 1;
        const auto prelude = fixture.setup.begin_ai_turn(0U);
        OL_CHECK(prelude.has_value());
        OL_CHECK(prelude->allied_total == 5 * kWide);
        OL_CHECK(prelude->opponent_total == 4 * kWide);
        OL_CHECK(prelude->allied_count == 3 && prelude->opponent_count == 2);
    }
    for (const auto base : {kMinimum, kMaximum}) {
        for (const bool overflow : {false, true}) {
            Fixture fixture{data_root};
            for (std::size_t slot = 0U; slot < 5U; ++slot) {
                fixture.ranger.roles[slot].attack = fixture.ranger.roles[slot].hp = 0;
            }
            fixture.ranger.roles[0U].attack = base;
            fixture.ranger.roles[1U].attack = overflow ? (base < 0 ? -1 : 1) : 0;
            const auto before = fixture.ranger;
            const auto prelude = fixture.setup.begin_ai_turn(0U);
            OL_CHECK(prelude.has_value() == !overflow);
            if (prelude) {
                OL_CHECK(prelude->allied_total == base);
            }
            OL_CHECK(fixture.ranger == before);
        }
    }
    {
        Fixture fixture{data_root};
        fixture.ranger.roles[0U].attack = kMaximum;
        OL_CHECK(!fixture.setup.begin_ai_turn(0U).has_value());
    }
    for (const auto best : {std::int64_t{50'000}, kWide, kMaximum}) {
        Fixture fixture{data_root};
        fixture.ranger.roles[0U].morality = 80;
        fixture.ranger.roles[3U].attack = best;
        fixture.ranger.roles[4U].attack = best - 1;
        random::LegacyRandom random{10U};
        const auto target = fixture.setup.choose_ai_attack_target(0U, random);
        OL_CHECK(target.has_value());
        OL_CHECK(target->strategy == BattleAiTargetStrategy::strongest_attack);
        OL_CHECK(target->target_slot == 3);
    }
    {
        Fixture fixture{data_root};
        fixture.ranger.roles[0U].morality = 0;
        fixture.ranger.roles[3U].attack = 1000;
        fixture.ranger.roles[4U].attack = kWide;
        fixture.setup.combatants()[0U].words[combatant_word::ai_target] = 4;
        random::LegacyRandom random{10U};
        const auto target = fixture.setup.choose_ai_attack_target(0U, random);
        OL_CHECK(target.has_value());
        OL_CHECK(target->strategy == BattleAiTargetStrategy::weakest_attack);
        OL_CHECK(!target->target_written && target->target_slot == 4);
    }
    {
        Fixture fixture{data_root};
        auto& roles = fixture.ranger.roles;
        roles[0U].attack = roles[0U].hp = 1;
        roles[0U].medicine = 20;
        roles[1U].attack = roles[2U].attack = 0;
        roles[1U].hp = roles[2U].hp = kWide;
        roles[1U].maximum_hp = 2 * kWide;
        roles[2U].maximum_hp = kWide + 1;
        random::LegacyRandom random{1U};
        const auto choice = fixture.setup.choose_ai_offensive_action(0U, random);
        OL_CHECK(choice.has_value());
        OL_CHECK(choice->action == BattleAiAction::medicine && choice->target_slot == 1);
        OL_CHECK(random.state() == 1U);
    }
    for (const auto advantage : {38, 39}) {
        Fixture fixture{data_root};
        fixture.ranger.roles[0U].magic_ids[0U] = model::MagicId{1};
        fixture.ranger.magics[1U].set_word(model::magic_word::need_mp, 1000);
        fixture.ranger.roles[0U].attack = kWide;
        fixture.ranger.roles[0U].use_poison = kWide + advantage;
        random::LegacyRandom random{1U};
        const auto choice = fixture.setup.choose_ai_offensive_action(0U, random);
        OL_CHECK(choice.has_value());
        OL_CHECK(choice->action == (advantage == 38 ? BattleAiAction::attack : BattleAiAction::use_poison));
        OL_CHECK(random.state() == (advantage == 38 ? 1'103'527'590U : 2'524'885'223U));
    }
    for (std::size_t case_index = 0U; case_index < 5U; ++case_index) {
        Fixture fixture{data_root};
        auto& roles = fixture.ranger.roles;
        std::size_t actor_slot = 0U;
        if (case_index == 0U) {
            for (std::size_t slot = 0U; slot < 5U; ++slot) {
                roles[slot].attack = roles[slot].hp = 0;
            }
            roles[0U].attack = -1;
            roles[1U].attack = kMaximum;
            roles[1U].hp = 1;
            actor_slot = 1U;
        } else if (case_index == 1U) {
            roles[3U].attack = kMaximum;
            roles[3U].hp = roles[4U].attack = roles[4U].hp = 0;
        } else if (case_index == 2U) {
            roles[0U].hp = roles[0U].attack = 1;
            roles[0U].medicine = 20;
            roles[1U].hp = -1;
            roles[1U].maximum_hp = kMaximum;
            roles[1U].attack = roles[2U].attack = 0;
            roles[2U].hp = roles[2U].maximum_hp = 1000;
        } else if (case_index == 3U) {
            roles[0U].attack = -1;
            roles[0U].use_poison = kMaximum;
        } else {
            roles[0U].attack = kMaximum / 3 + 1;
            fixture.ranger.header.set_inventory(0U, model::ItemId{0}, 1);
            fixture.ranger.items[0U].set_word(model::item_word::add_hp, -1);
        }
        OL_CHECK(fixture.setup.begin_ai_turn(actor_slot).has_value());
        const auto before = fixture.ranger;
        const std::vector<BattleCombatant> combatants_before{
            fixture.setup.combatants().begin(), fixture.setup.combatants().end()};
        random::LegacyRandom random{1U};
        OL_CHECK(!fixture.setup.choose_ai_offensive_action(actor_slot, random).has_value());
        OL_CHECK(!fixture.setup.error().empty());
        OL_CHECK(fixture.ranger == before);
        OL_CHECK(std::ranges::equal(fixture.setup.combatants(), combatants_before));
        OL_CHECK(random.state() == 1U);
    }
    for (const bool carried : {false, true}) {
        Fixture fixture{data_root};
        fixture.ranger.roles[0U].magic_ids[0U] = model::MagicId{1};
        fixture.ranger.magics[1U].set_word(model::magic_word::need_mp, 1000);
        fixture.ranger.roles[0U].attack = kMaximum / 3 + 1;
        if (carried) {
            fixture.setup.combatants()[0U].words[combatant_word::side] = 1;
            fixture.ranger.roles[0U].taking_items[0U] = model::ItemId{0};
            fixture.ranger.items[0U].set_word(model::item_word::add_hp, -1);
        }
        random::LegacyRandom random{1U};
        const auto choice = fixture.setup.choose_ai_offensive_action(0U, random);
        OL_CHECK(choice.has_value());
        OL_CHECK(choice->action == BattleAiAction::attack);
        OL_CHECK(random.state() == 1'103'527'590U);
    }
    for (const auto action : {BattleAiAction::use_poison, BattleAiAction::medicine, BattleAiAction::detox}) {
        for (std::size_t case_index = 0U; case_index < 6U; ++case_index) {
            Fixture fixture{data_root};
            auto& actor = fixture.ranger.roles[0U];
            actor.attack = case_index == 1U ? kWide : 2 * kWide;
            auto total = 3 * kWide;
            std::int16_t count = 3;
            if (case_index == 2U) {
                actor.attack = kMaximum;
            } else if (case_index == 3U) {
                total = kMaximum;
            } else if (case_index >= 4U) {
                count = case_index == 4U ? 0 : -1;
            }
            const auto before = fixture.ranger;
            const std::vector<BattleCombatant> combatants_before{
                fixture.setup.combatants().begin(), fixture.setup.combatants().end()};
            if (action == BattleAiAction::use_poison) {
                BattleAiPoisonPlan plan;
                plan.target_slot = 1;
                plan.targeting_range = 0;
                plan.allied_total = total;
                plan.allied_count = count;
                plan.next_step = BattleAiPoisonNextStep::move;
                const auto result = fixture.setup.resume_ai_poison_after_move(0U, plan);
                OL_CHECK(result.has_value() == (case_index < 2U));
                if (result) {
                    OL_CHECK(result->allied_total == total);
                    OL_CHECK(result->doubled_actor_attack == 2 * actor.attack);
                    OL_CHECK(result->doubled_allied_average == 2 * kWide);
                    OL_CHECK(result->next_step == (case_index == 0U
                        ? BattleAiPoisonNextStep::attack_fallback : BattleAiPoisonNextStep::rest));
                }
            } else {
                BattleAiSupportPlan plan;
                plan.support_action = action;
                plan.target_slot = 1;
                plan.targeting_range = 0;
                plan.allied_total = total;
                plan.allied_count = count;
                plan.next_step = BattleAiSupportNextStep::move;
                const auto result = fixture.setup.resume_ai_support_after_move(0U, plan);
                OL_CHECK(result.has_value() == (case_index < 2U));
                if (result) {
                    OL_CHECK(result->allied_total == total);
                    OL_CHECK(result->doubled_actor_attack == 2 * actor.attack);
                    OL_CHECK(result->doubled_allied_average == 2 * kWide);
                    OL_CHECK(result->next_step == (case_index == 0U
                        ? BattleAiSupportNextStep::automatic_attack : BattleAiSupportNextStep::rest));
                }
            }
            OL_CHECK(fixture.ranger == before);
            OL_CHECK(std::ranges::equal(fixture.setup.combatants(), combatants_before));
        }
    }
    struct DetoxChoiceCase {
        std::int64_t poison;
        std::int64_t ability;
        BattleAiAction expected;
    };
    for (const auto playthrough : {1, 2, 999}) {
        for (const auto example : std::array{
                 DetoxChoiceCase{50, 21, BattleAiAction::detox},
                 DetoxChoiceCase{51, 21, BattleAiAction::none},
                 DetoxChoiceCase{99, 69, BattleAiAction::none},
                 DetoxChoiceCase{99, 70, BattleAiAction::detox},
                 DetoxChoiceCase{kMaximum, 70, BattleAiAction::none}}) {
            Fixture fixture{data_root, playthrough};
            fixture.ranger.roles[0U].poison = example.poison;
            fixture.ranger.roles[0U].detoxification = example.ability;
            const auto before = fixture.ranger;
            const auto choice = fixture.setup.choose_ai_poisoned_action(0U);
            OL_CHECK(choice.has_value());
            if (choice) {
                OL_CHECK(choice->action == example.expected);
                OL_CHECK(choice->target_slot ==
                         (example.expected == BattleAiAction::detox ? 0 : -1));
            }
            OL_CHECK(fixture.ranger == before);
        }
        {
            Fixture fixture{data_root, playthrough};
            fixture.ranger.roles[0U].poison = kMaximum;
            fixture.ranger.roles[0U].detoxification = kMaximum;
            const auto before = fixture.ranger;
            random::LegacyRandom random{1U};
            const auto prelude = fixture.setup.begin_ai_turn(0U);
            OL_CHECK(prelude.has_value());
            const auto decision = prelude.has_value()
                ? fixture.setup.choose_ai_turn_action(0U, *prelude, random)
                : std::nullopt;
            OL_CHECK(decision.has_value());
            if (decision) {
                OL_CHECK(decision->choice.action == BattleAiAction::detox);
                OL_CHECK(decision->choice.target_slot == 0);
                OL_CHECK(decision->handler == BattleAiHandler::detox);
            }
            OL_CHECK(random.state() == 1'103'527'590U);
            OL_CHECK(fixture.ranger == before);
        }
        for (const auto ability : {69, 70}) {
            Fixture fixture{data_root, playthrough};
            fixture.ranger.roles[0U].detoxification = ability;
            fixture.ranger.roles[1U].poison = 99;
            const auto before = fixture.ranger;
            random::LegacyRandom random{1U};
            const auto choice = fixture.setup.choose_ai_detox_target(0U, random);
            OL_CHECK(choice.has_value());
            if (choice) {
                OL_CHECK(choice->action ==
                         (ability == 70 ? BattleAiAction::detox : BattleAiAction::none));
                OL_CHECK(choice->target_slot == (ability == 70 ? 1 : -1));
            }
            OL_CHECK(random.state() == (ability == 70 ? 662'824'084U : 1U));
            OL_CHECK(fixture.ranger == before);
        }
        for (const bool peer : {false, true}) {
            Fixture fixture{data_root, playthrough};
            fixture.ranger.roles[0U].detoxification = 80;
            if (peer) {
                fixture.ranger.roles[1U].poison = 20;
                fixture.ranger.roles[2U].poison = kMinimum;
            } else {
                fixture.ranger.roles[0U].poison = kMinimum;
            }
            const auto before = fixture.ranger;
            const std::vector<BattleCombatant> combatants_before{
                fixture.setup.combatants().begin(), fixture.setup.combatants().end()};
            random::LegacyRandom random{1U};
            const auto choice = peer
                ? fixture.setup.choose_ai_detox_target(0U, random)
                : fixture.setup.choose_ai_poisoned_action(0U);
            OL_CHECK(!choice.has_value());
            OL_CHECK(!fixture.setup.error().empty());
            OL_CHECK(fixture.ranger == before);
            OL_CHECK(std::ranges::equal(fixture.setup.combatants(), combatants_before));
            OL_CHECK(random.state() == 1U);
        }
    }
}

void run_ai_selector_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;

    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    BattleData data{data_root, 3};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    OL_CHECK(setup.apply(PartySelectionAction::previous) == PartySelectionResult::changed);
    OL_CHECK(setup.apply(PartySelectionAction::activate) == PartySelectionResult::complete);
    OL_CHECK(setup.combatant_count() == 5);

    const auto reset = [&]() {
        for (std::size_t slot = 0U; slot < openlegend::model::kInventoryCount; ++slot) {
            ranger.header.set_inventory(
                slot, openlegend::model::ItemId{-1}, static_cast<std::int16_t>(0));
        }
        for (std::size_t item = 0U; item < 8U; ++item) {
            ranger.items[item].set_word(item_word::add_hp, 0);
            ranger.items[item].set_word(item_word::add_poison, 0);
            ranger.items[item].set_word(item_word::add_mp, 0);
            ranger.items[item].set_word(item_word::add_use_poison, 0);
        }
        for (std::size_t role = 0U; role < 5U; ++role) {
            auto& record = ranger.roles[role];
            record.set_word(role_word::hp, 100);
            record.set_word(role_word::maximum_hp, 100);
            record.set_word(role_word::hurt, 0);
            record.set_word(role_word::poison, 0);
            record.set_word(role_word::physical_power, 100);
            record.set_word(role_word::equipment_begin, -1);
            record.set_word(role_word::mp, 0);
            record.set_word(role_word::maximum_mp, 0);
            record.set_word(role_word::attack, 10);
            record.set_word(role_word::medicine, 0);
            record.set_word(role_word::use_poison, 0);
            record.set_word(role_word::detoxification, 0);
            record.set_word(role_word::anti_poison, 0);
            record.set_word(role_word::hidden_weapon, 0);
            record.set_word(role_word::id, static_cast<std::int16_t>(role));
            record.set_word(role_word::morality, 50);
            record.set_word(role_word::iq, 0);
            for (std::size_t slot = 0U; slot < role_word::magic_count; ++slot) {
                record.set_word(role_word::magic_id_begin + slot, 0);
                record.set_word(role_word::magic_level_begin + slot, 0);
            }
            for (std::size_t slot = 0U; slot < role_word::taking_item_count; ++slot) {
                record.set_word(role_word::taking_item_begin + slot, -1);
            }
            auto& combatant = setup.combatants()[role].words;
            combatant[combatant_word::role_id] = static_cast<std::int16_t>(role);
            combatant[combatant_word::side] = role < 3U ? 0 : 1;
            combatant[combatant_word::x] = static_cast<std::int16_t>(10 + role);
            combatant[combatant_word::y] = static_cast<std::int16_t>(20 + role);
            combatant[combatant_word::occupancy_hidden] = 0;
            setup.combatants()[role].round_value = 0;
            combatant[combatant_word::action_done] = 0;
            combatant[combatant_word::ai_action] = -1;
            combatant[combatant_word::ai_target] = -1;
            combatant[combatant_word::ai_poison_target] = -1;
        }
    };

    reset();
    ranger.roles[0U].set_word(role_word::medicine, 21);
    ranger.roles[0U].set_word(role_word::hurt, 41);
    ranger.roles[0U].set_word(role_word::physical_power, 50);
    auto choice = setup.choose_ai_low_hp_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::medicine);
    OL_CHECK(choice->target_slot == 0);
    OL_CHECK((choice->target == BattlePathCoord{10, 20}));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 5);

    reset();
    ranger.roles[0U].set_word(role_word::medicine, 20);
    ranger.roles[0U].set_word(role_word::hurt, 40);
    ranger.roles[0U].set_word(role_word::physical_power, 50);
    choice = setup.choose_ai_low_hp_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::medicine);
    OL_CHECK(choice->target_slot == 0);

    reset();
    ranger.roles[0U].set_word(role_word::medicine, 20);
    ranger.roles[0U].set_word(role_word::hurt, 41);
    ranger.roles[0U].set_word(role_word::physical_power, 50);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    choice = setup.choose_ai_low_hp_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::medicine, 100);
    ranger.roles[0U].set_word(role_word::hurt, 50);
    ranger.roles[0U].set_word(role_word::physical_power, 49);
    choice = setup.choose_ai_low_hp_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);

    reset();
    ranger.items[5U].set_word(item_word::add_hp, 1);
    ranger.header.set_inventory(2U, openlegend::model::ItemId{5}, 0);
    choice = setup.choose_ai_low_hp_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::item);
    OL_CHECK(choice->item_source == BattleAiItemSource::inventory);
    OL_CHECK(choice->item_slot == 2);
    OL_CHECK(choice->target_slot == 0);

    reset();
    setup.combatants()[0U].words[combatant_word::side] = 1;
    ranger.roles[0U].set_word(role_word::taking_item_begin + 2U, 5);
    ranger.roles[0U].set_word(role_word::taking_item_count_begin + 2U, 0);
    ranger.items[5U].set_word(item_word::add_hp, 1);
    choice = setup.choose_ai_low_hp_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::item);
    OL_CHECK(choice->item_source == BattleAiItemSource::carried);
    OL_CHECK(choice->item_slot == 2);
    OL_CHECK(choice->target_slot == 0);

    reset();
    ranger.roles[0U].set_word(role_word::hurt, 71);
    ranger.roles[1U].set_word(role_word::medicine, 51);
    choice = setup.choose_ai_low_hp_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::request_medicine);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK((choice->target == BattlePathCoord{11, 21}));

    reset();
    ranger.roles[0U].set_word(role_word::hurt, 71);
    ranger.roles[1U].set_word(role_word::medicine, 51);
    ranger.roles[2U].set_word(role_word::medicine, 51);
    setup.combatants()[1U].words[combatant_word::occupancy_hidden] = 1;
    choice = setup.choose_ai_low_hp_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::request_medicine);
    OL_CHECK(choice->target_slot == 2);
    OL_CHECK((choice->target == BattlePathCoord{12, 22}));

    reset();
    ranger.roles[0U].set_word(role_word::detoxification, 22);
    ranger.roles[0U].set_word(role_word::poison, 51);
    ranger.roles[0U].set_word(role_word::physical_power, 51);
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::detox);
    OL_CHECK(choice->target_slot == 0);
    OL_CHECK((choice->target == BattlePathCoord{10, 20}));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 4);

    reset();
    ranger.roles[0U].set_word(role_word::detoxification, 21);
    ranger.roles[0U].set_word(role_word::poison, 50);
    ranger.roles[0U].set_word(role_word::physical_power, 51);
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::detox);
    OL_CHECK(choice->target_slot == 0);

    reset();
    ranger.roles[0U].set_word(role_word::detoxification, 20);
    ranger.roles[0U].set_word(role_word::poison, 49);
    ranger.roles[0U].set_word(role_word::physical_power, 51);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::detoxification, 21);
    ranger.roles[0U].set_word(role_word::poison, 51);
    ranger.roles[0U].set_word(role_word::physical_power, 51);
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);

    reset();
    ranger.roles[0U].set_word(role_word::detoxification, 100);
    ranger.roles[0U].set_word(role_word::poison, 50);
    ranger.roles[0U].set_word(role_word::physical_power, 50);
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);

    reset();
    ranger.items[6U].set_word(item_word::add_poison, -1);
    ranger.header.set_inventory(1U, openlegend::model::ItemId{6}, 0);
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    ranger.items[6U].set_word(item_word::add_use_poison, -1);
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::item);
    OL_CHECK(choice->item_source == BattleAiItemSource::inventory);
    OL_CHECK(choice->item_slot == 1);
    OL_CHECK(choice->target_slot == 0);
    OL_CHECK((choice->target == BattlePathCoord{10, 20}));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 6);

    reset();
    setup.combatants()[0U].words[combatant_word::side] = -1;
    ranger.roles[0U].set_word(role_word::taking_item_begin + 2U, 6);
    ranger.roles[0U].set_word(role_word::taking_item_count_begin + 2U, 0);
    ranger.items[6U].set_word(item_word::add_use_poison, -1);
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    ranger.items[6U].set_word(item_word::add_poison, -1);
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::item);
    OL_CHECK(choice->item_source == BattleAiItemSource::carried);
    OL_CHECK(choice->item_slot == 2);
    OL_CHECK(choice->target_slot == 0);

    reset();
    ranger.roles[0U].set_word(role_word::poison, 80);
    ranger.roles[1U].set_word(role_word::detoxification, 51);
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::request_detox);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK((choice->target == BattlePathCoord{11, 21}));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 9);

    reset();
    ranger.roles[0U].set_word(role_word::poison, 80);
    ranger.roles[1U].set_word(role_word::detoxification, 51);
    ranger.roles[2U].set_word(role_word::detoxification, 51);
    setup.combatants()[1U].words[combatant_word::occupancy_hidden] = 1;
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::request_detox);
    OL_CHECK(choice->target_slot == 2);
    OL_CHECK((choice->target == BattlePathCoord{12, 22}));

    reset();
    ranger.roles[0U].set_word(role_word::poison, 80);
    ranger.roles[1U].set_word(role_word::detoxification, 51);
    ranger.roles[2U].set_word(role_word::detoxification, 51);
    setup.combatants()[1U].words[combatant_word::side] = 1;
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::request_detox);
    OL_CHECK(choice->target_slot == 2);

    reset();
    ranger.roles[0U].set_word(role_word::poison, 49);
    ranger.roles[1U].set_word(role_word::detoxification, 20);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::poison, 51);
    ranger.roles[1U].set_word(role_word::detoxification, 21);
    choice = setup.choose_ai_poisoned_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);

    reset();
    constexpr std::array<std::array<std::int16_t, 4U>, 4U> kCarriedIdsAfter{{
        {{6, 7, 8, -1}},
        {{5, 7, 8, -1}},
        {{5, 6, 8, -1}},
        {{5, 6, 7, -1}},
    }};
    constexpr std::array<std::array<std::int16_t, 4U>, 4U> kCarriedCountsAfter{{
        {{2, 3, 4, 0}},
        {{1, 3, 4, 0}},
        {{1, 2, 4, 0}},
        {{1, 2, 3, 0}},
    }};
    const auto reset_carried_items = [&ranger]() {
        for (std::size_t slot = 0U; slot < role_word::taking_item_count; ++slot) {
            ranger.roles[3U].set_word(
                role_word::taking_item_begin + slot,
                static_cast<std::int16_t>(5 + slot));
            ranger.roles[3U].set_word(
                role_word::taking_item_count_begin + slot,
                static_cast<std::int16_t>(1 + slot));
        }
    };
    for (std::size_t deletion_slot = 0U;
         deletion_slot < role_word::taking_item_count;
         ++deletion_slot) {
        reset_carried_items();
        OL_CHECK(setup.remove_carried_item_slot(3U, deletion_slot));
        for (std::size_t slot = 0U; slot < role_word::taking_item_count; ++slot) {
            OL_CHECK(ranger.roles[3U].word(role_word::taking_item_begin + slot) ==
                     kCarriedIdsAfter[deletion_slot][slot]);
            OL_CHECK(ranger.roles[3U].word(
                         role_word::taking_item_count_begin + slot) ==
                     kCarriedCountsAfter[deletion_slot][slot]);
        }
    }
    reset_carried_items();
    OL_CHECK(!setup.remove_carried_item_slot(3U, role_word::taking_item_count));
    OL_CHECK(ranger.roles[3U].word(role_word::taking_item_begin + 3U) == 8);
    OL_CHECK(ranger.roles[3U].word(role_word::taking_item_count_begin + 3U) == 4);
    OL_CHECK(!setup.remove_carried_item_slot(99U, 0U));
    const auto carried_role = setup.combatants()[3U].words[combatant_word::role_id];
    setup.combatants()[3U].words[combatant_word::role_id] = -1;
    OL_CHECK(!setup.remove_carried_item_slot(3U, 0U));
    setup.combatants()[3U].words[combatant_word::role_id] = carried_role;

    reset();
    ranger.items[5U].set_word(item_word::add_mp, 0);
    ranger.header.set_inventory(1U, openlegend::model::ItemId{5}, 0);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    choice = setup.choose_ai_low_mp_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::mp, 100);
    ranger.roles[0U].set_word(role_word::maximum_mp, 100);
    ranger.items[5U].set_word(item_word::add_mp, -1);
    ranger.items[7U].set_word(item_word::add_mp, 1);
    ranger.header.set_inventory(1U, openlegend::model::ItemId{5}, 0);
    ranger.header.set_inventory(3U, openlegend::model::ItemId{7}, 0);
    choice = setup.choose_ai_low_mp_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::item);
    OL_CHECK(choice->item_source == BattleAiItemSource::inventory);
    OL_CHECK(choice->item_slot == 3);
    OL_CHECK(choice->target_slot == 0);
    OL_CHECK((choice->target == BattlePathCoord{10, 20}));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 6);

    reset();
    ranger.items[5U].set_word(item_word::add_mp, 1);
    ranger.items[7U].set_word(item_word::add_mp, 2);
    ranger.header.set_inventory(1U, openlegend::model::ItemId{5}, 0);
    ranger.header.set_inventory(3U, openlegend::model::ItemId{7}, 0);
    choice = setup.choose_ai_low_mp_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::item);
    OL_CHECK(choice->item_source == BattleAiItemSource::inventory);
    OL_CHECK(choice->item_slot == 1);

    reset();
    setup.combatants()[0U].words[combatant_word::side] = -1;
    ranger.roles[0U].set_word(role_word::taking_item_begin + 2U, 7);
    ranger.roles[0U].set_word(role_word::taking_item_count_begin + 2U, 0);
    ranger.items[7U].set_word(item_word::add_mp, 1);
    choice = setup.choose_ai_low_mp_action(0U);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::item);
    OL_CHECK(choice->item_source == BattleAiItemSource::carried);
    OL_CHECK(choice->item_slot == 2);
    OL_CHECK(choice->target_slot == 0);

    reset();
    ranger.roles[0U].set_word(role_word::hp, 1);
    ranger.roles[1U].set_word(role_word::hp, 1);
    ranger.roles[2U].set_word(role_word::hp, 1);
    setup.combatants()[1U].words[combatant_word::occupancy_hidden] = 1;
    setup.combatants()[2U].words[combatant_word::side] = 1;
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom medicine_filter_random{1U};
    choice = setup.choose_ai_medicine_target(0U, medicine_filter_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(medicine_filter_random.state() == 1U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::medicine, 20);
    ranger.roles[1U].set_word(role_word::hp, 1);
    ranger.roles[1U].set_word(role_word::hurt, 50);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom medicine_gate_random{1U};
    choice = setup.choose_ai_medicine_target(0U, medicine_gate_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(medicine_gate_random.state() == 1U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    setup.combatants()[1U].words[combatant_word::ai_action] =
        static_cast<std::int16_t>(BattleAiAction::request_medicine);
    openlegend::random::LegacyRandom medicine_request_random{1U};
    choice = setup.choose_ai_medicine_target(0U, medicine_request_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::medicine);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK((choice->target == BattlePathCoord{11, 21}));
    OL_CHECK(medicine_request_random.state() == 1U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 5);

    reset();
    ranger.roles[1U].set_word(role_word::hp, 19);
    ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom medicine_hp_random{1U};
    choice = setup.choose_ai_medicine_target(0U, medicine_hp_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::medicine);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK(medicine_hp_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::medicine, 20);
    ranger.roles[1U].set_word(role_word::hp, 20);
    ranger.roles[1U].set_word(role_word::maximum_hp, 20);
    ranger.roles[1U].set_word(role_word::hurt, 40);
    openlegend::random::LegacyRandom medicine_direct_boundary_random{1U};
    choice = setup.choose_ai_medicine_target(0U, medicine_direct_boundary_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(medicine_direct_boundary_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::medicine, 21);
    ranger.roles[1U].set_word(role_word::hurt, 41);
    openlegend::random::LegacyRandom medicine_hurt_random{1U};
    choice = setup.choose_ai_medicine_target(0U, medicine_hurt_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::medicine);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK(medicine_hurt_random.state() == 1U);

    reset();
    ranger.roles[1U].set_word(role_word::hp, 49);
    ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom medicine_half_accept_random{5U};
    choice = setup.choose_ai_medicine_target(0U, medicine_half_accept_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::medicine);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK(medicine_half_accept_random.state() == 1'222'621'274U);

    reset();
    ranger.roles[1U].set_word(role_word::hp, 49);
    ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom medicine_half_reject_random{1U};
    choice = setup.choose_ai_medicine_target(0U, medicine_half_reject_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(medicine_half_reject_random.state() == 1'103'527'590U);

    reset();
    ranger.roles[1U].set_word(role_word::hp, 32);
    ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom medicine_third_reject_random{1U};
    choice = setup.choose_ai_medicine_target(0U, medicine_third_reject_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(medicine_third_reject_random.state() == 2'524'885'223U);

    reset();
    ranger.roles[0U].set_word(role_word::medicine, 80);
    ranger.roles[1U].set_word(role_word::hp, 24);
    ranger.roles[1U].set_word(role_word::maximum_hp, 100);
    openlegend::random::LegacyRandom medicine_random{1U};
    choice = setup.choose_ai_medicine_target(0U, medicine_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::medicine);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK(medicine_random.state() == 662'824'084U);

    reset();
    ranger.roles[1U].set_word(role_word::hp, 20);
    ranger.roles[1U].set_word(role_word::maximum_hp, 105);
    openlegend::random::LegacyRandom medicine_fifth_random{331U};
    choice = setup.choose_ai_medicine_target(0U, medicine_fifth_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::medicine);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK(medicine_fifth_random.state() == 3'382'126'054U);

    reset();
    ranger.roles[0U].set_word(role_word::detoxification, 80);
    ranger.roles[0U].set_word(role_word::poison, 50);
    ranger.roles[1U].set_word(role_word::poison, 50);
    ranger.roles[2U].set_word(role_word::poison, 50);
    setup.combatants()[1U].words[combatant_word::occupancy_hidden] = 1;
    setup.combatants()[2U].words[combatant_word::side] = 1;
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom detox_filter_random{1U};
    choice = setup.choose_ai_detox_target(0U, detox_filter_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(detox_filter_random.state() == 1U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::detoxification, 20);
    ranger.roles[1U].set_word(role_word::poison, 50);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom detox_gate_random{1U};
    choice = setup.choose_ai_detox_target(0U, detox_gate_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(detox_gate_random.state() == 1U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    setup.combatants()[1U].words[combatant_word::ai_action] =
        static_cast<std::int16_t>(BattleAiAction::request_detox);
    openlegend::random::LegacyRandom detox_request_random{1U};
    choice = setup.choose_ai_detox_target(0U, detox_request_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::detox);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK((choice->target == BattlePathCoord{11, 21}));
    OL_CHECK(detox_request_random.state() == 1U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 4);

    reset();
    ranger.roles[1U].set_word(role_word::poison, 10);
    openlegend::random::LegacyRandom detox_first_boundary_random{1U};
    choice = setup.choose_ai_detox_target(0U, detox_first_boundary_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(detox_first_boundary_random.state() == 1U);

    reset();
    ranger.roles[1U].set_word(role_word::poison, 11);
    openlegend::random::LegacyRandom detox_first_accept_random{9U};
    choice = setup.choose_ai_detox_target(0U, detox_first_accept_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::detox);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK(detox_first_accept_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[1U].set_word(role_word::poison, 20);
    openlegend::random::LegacyRandom detox_second_boundary_random{1U};
    choice = setup.choose_ai_detox_target(0U, detox_second_boundary_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(detox_second_boundary_random.state() == 1'103'527'590U);

    reset();
    ranger.roles[1U].set_word(role_word::poison, 21);
    openlegend::random::LegacyRandom detox_second_accept_random{6U};
    choice = setup.choose_ai_detox_target(0U, detox_second_accept_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::detox);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK(detox_second_accept_random.state() == 1'672'197'364U);

    reset();
    ranger.roles[0U].set_word(role_word::detoxification, 1);
    ranger.roles[1U].set_word(role_word::poison, 30);
    openlegend::random::LegacyRandom detox_third_boundary_random{1U};
    choice = setup.choose_ai_detox_target(0U, detox_third_boundary_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(detox_third_boundary_random.state() == 2'524'885'223U);

    reset();
    ranger.roles[0U].set_word(role_word::detoxification, 80);
    ranger.roles[1U].set_word(role_word::poison, 35);
    openlegend::random::LegacyRandom detox_random{1U};
    choice = setup.choose_ai_detox_target(0U, detox_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::detox);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK(detox_random.state() == 662'824'084U);

    reset();
    ranger.roles[0U].set_word(role_word::detoxification, 80);
    ranger.roles[1U].set_word(role_word::poison, 40);
    openlegend::random::LegacyRandom detox_fallback_boundary_random{331U};
    choice = setup.choose_ai_detox_target(0U, detox_fallback_boundary_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(detox_fallback_boundary_random.state() == 3'382'126'054U);

    reset();
    ranger.roles[0U].set_word(role_word::detoxification, 80);
    ranger.roles[1U].set_word(role_word::poison, 41);
    openlegend::random::LegacyRandom detox_fallback_random{331U};
    choice = setup.choose_ai_detox_target(0U, detox_fallback_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::detox);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK(detox_fallback_random.state() == 3'382'126'054U);

    reset();
    ranger.roles[0U].set_word(role_word::hp, 1);
    ranger.roles[0U].set_word(role_word::attack, 1);
    ranger.roles[0U].set_word(role_word::medicine, 20);
    ranger.roles[0U].set_word(role_word::physical_power, 50);
    ranger.roles[1U].set_word(role_word::hp, 500);
    ranger.roles[1U].set_word(role_word::maximum_hp, 600);
    ranger.roles[1U].set_word(role_word::attack, 0);
    ranger.roles[2U].set_word(role_word::hp, 500);
    ranger.roles[2U].set_word(role_word::maximum_hp, 800);
    ranger.roles[2U].set_word(role_word::attack, 0);
    ranger.roles[3U].set_word(role_word::hp, 100);
    ranger.roles[3U].set_word(role_word::attack, 100);
    ranger.roles[4U].set_word(role_word::hp, 100);
    ranger.roles[4U].set_word(role_word::attack, 100);
    openlegend::random::LegacyRandom aid_random{1U};
    choice = setup.choose_ai_offensive_action(0U, aid_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::medicine);
    OL_CHECK(choice->target_slot == 2);
    OL_CHECK(aid_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::hp, 1);
    ranger.roles[0U].set_word(role_word::attack, 1);
    ranger.roles[0U].set_word(role_word::medicine, 20);
    ranger.roles[0U].set_word(role_word::physical_power, 50);
    ranger.roles[1U].set_word(role_word::hp, -1);
    ranger.roles[1U].set_word(role_word::maximum_hp, 32'767);
    ranger.roles[1U].set_word(role_word::attack, 0);
    ranger.roles[2U].set_word(role_word::hp, 1'000);
    ranger.roles[2U].set_word(role_word::maximum_hp, 1'000);
    ranger.roles[2U].set_word(role_word::attack, 0);
    setup.combatants()[2U].words[combatant_word::occupancy_hidden] = 1;
    ranger.roles[3U].set_word(role_word::hp, 100);
    ranger.roles[3U].set_word(role_word::attack, 100);
    ranger.roles[4U].set_word(role_word::hp, 100);
    ranger.roles[4U].set_word(role_word::attack, 100);
    openlegend::random::LegacyRandom aid_missing_wrap_random{1U};
    choice = setup.choose_ai_offensive_action(0U, aid_missing_wrap_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::medicine);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK(aid_missing_wrap_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::hp, 1);
    ranger.roles[0U].set_word(role_word::attack, 1);
    ranger.roles[0U].set_word(role_word::medicine, 20);
    ranger.roles[0U].set_word(role_word::physical_power, 50);
    ranger.roles[1U].set_word(role_word::hp, -1);
    ranger.roles[1U].set_word(role_word::maximum_hp, 32'767);
    ranger.roles[1U].set_word(role_word::attack, 0);
    ranger.roles[2U].set_word(role_word::hp, 999);
    ranger.roles[2U].set_word(role_word::maximum_hp, 1'000);
    ranger.roles[2U].set_word(role_word::attack, 0);
    ranger.roles[3U].set_word(role_word::hp, 100);
    ranger.roles[3U].set_word(role_word::attack, 100);
    ranger.roles[4U].set_word(role_word::hp, 100);
    ranger.roles[4U].set_word(role_word::attack, 100);
    openlegend::random::LegacyRandom aid_missing_wrap_replace_random{1U};
    choice = setup.choose_ai_offensive_action(0U, aid_missing_wrap_replace_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::medicine);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK(aid_missing_wrap_replace_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::hp, 1);
    ranger.roles[0U].set_word(role_word::attack, 1);
    ranger.roles[0U].set_word(role_word::medicine, 19);
    ranger.roles[0U].set_word(role_word::detoxification, 20);
    ranger.roles[0U].set_word(role_word::physical_power, 50);
    ranger.roles[1U].set_word(role_word::hp, 500);
    ranger.roles[1U].set_word(role_word::maximum_hp, 500);
    ranger.roles[1U].set_word(role_word::attack, 0);
    ranger.roles[1U].set_word(role_word::poison, 40);
    ranger.roles[2U].set_word(role_word::hp, 500);
    ranger.roles[2U].set_word(role_word::maximum_hp, 500);
    ranger.roles[2U].set_word(role_word::attack, 0);
    ranger.roles[2U].set_word(role_word::poison, 40);
    ranger.roles[3U].set_word(role_word::hp, 100);
    ranger.roles[3U].set_word(role_word::attack, 100);
    ranger.roles[4U].set_word(role_word::hp, 100);
    ranger.roles[4U].set_word(role_word::attack, 100);
    openlegend::random::LegacyRandom aid_detox_tie_random{1U};
    choice = setup.choose_ai_offensive_action(0U, aid_detox_tie_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::detox);
    OL_CHECK(choice->target_slot == 1);
    OL_CHECK(aid_detox_tie_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::hp, 1);
    ranger.roles[0U].set_word(role_word::attack, 1);
    ranger.roles[0U].set_word(role_word::medicine, 20);
    ranger.roles[0U].set_word(role_word::detoxification, 100);
    ranger.roles[0U].set_word(role_word::physical_power, 50);
    ranger.roles[1U].set_word(role_word::hp, 500);
    ranger.roles[1U].set_word(role_word::maximum_hp, 500);
    ranger.roles[1U].set_word(role_word::attack, 0);
    ranger.roles[1U].set_word(role_word::poison, 100);
    ranger.roles[2U].set_word(role_word::hp, 500);
    ranger.roles[2U].set_word(role_word::maximum_hp, 500);
    ranger.roles[2U].set_word(role_word::attack, 0);
    ranger.roles[2U].set_word(role_word::poison, 100);
    ranger.roles[3U].set_word(role_word::hp, 100);
    ranger.roles[3U].set_word(role_word::attack, 100);
    ranger.roles[4U].set_word(role_word::hp, 100);
    ranger.roles[4U].set_word(role_word::attack, 100);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom aid_medicine_precedence_random{1U};
    choice = setup.choose_ai_offensive_action(0U, aid_medicine_precedence_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(aid_medicine_precedence_random.state() == 1'103'527'590U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::hp, 99);
    ranger.roles[0U].set_word(role_word::attack, 1);
    ranger.roles[0U].set_word(role_word::medicine, 20);
    ranger.roles[0U].set_word(role_word::physical_power, 50);
    ranger.roles[1U].set_word(role_word::hp, 400);
    ranger.roles[1U].set_word(role_word::maximum_hp, 500);
    ranger.roles[1U].set_word(role_word::attack, 1);
    ranger.roles[2U].set_word(role_word::hp, 400);
    ranger.roles[2U].set_word(role_word::maximum_hp, 500);
    ranger.roles[2U].set_word(role_word::attack, 1);
    ranger.roles[3U].set_word(role_word::hp, 100);
    ranger.roles[3U].set_word(role_word::attack, 100);
    ranger.roles[4U].set_word(role_word::hp, 100);
    ranger.roles[4U].set_word(role_word::attack, 100);
    openlegend::random::LegacyRandom aid_actor_power_boundary_random{1U};
    choice = setup.choose_ai_offensive_action(0U, aid_actor_power_boundary_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(aid_actor_power_boundary_random.state() == 1'103'527'590U);

    reset();
    ranger.roles[0U].set_word(role_word::hp, 1);
    ranger.roles[0U].set_word(role_word::attack, 1);
    ranger.roles[0U].set_word(role_word::medicine, 20);
    ranger.roles[0U].set_word(role_word::physical_power, 50);
    ranger.roles[1U].set_word(role_word::hp, 199);
    ranger.roles[1U].set_word(role_word::maximum_hp, 300);
    ranger.roles[1U].set_word(role_word::attack, 0);
    ranger.roles[2U].set_word(role_word::hp, 199);
    ranger.roles[2U].set_word(role_word::maximum_hp, 300);
    ranger.roles[2U].set_word(role_word::attack, 0);
    ranger.roles[3U].set_word(role_word::hp, 50);
    ranger.roles[3U].set_word(role_word::attack, 50);
    ranger.roles[4U].set_word(role_word::hp, 50);
    ranger.roles[4U].set_word(role_word::attack, 50);
    openlegend::random::LegacyRandom aid_total_boundary_random{1U};
    choice = setup.choose_ai_offensive_action(0U, aid_total_boundary_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(aid_total_boundary_random.state() == 1'103'527'590U);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 100);
    openlegend::random::LegacyRandom poison_random{1U};
    choice = setup.choose_ai_offensive_action(0U, poison_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::use_poison);
    OL_CHECK(choice->action_code_written);
    OL_CHECK(poison_random.state() == 2'524'885'223U);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 48);
    ranger.roles[0U].set_word(role_word::physical_power, 10);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom poison_advantage_boundary_random{1U};
    choice = setup.choose_ai_offensive_action(0U, poison_advantage_boundary_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(poison_advantage_boundary_random.state() == 1'103'527'590U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::attack, 0);
    ranger.roles[0U].set_word(role_word::use_poison, 58);
    ranger.roles[0U].set_word(role_word::physical_power, 10);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom poison_roll_boundary_random{1U};
    choice = setup.choose_ai_offensive_action(0U, poison_roll_boundary_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(poison_roll_boundary_random.state() == 2'524'885'223U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::hidden_weapon, 100);
    ranger.items[5U].set_word(item_word::add_hp, -100);
    ranger.header.set_inventory(4U, openlegend::model::ItemId{5}, 0);
    openlegend::random::LegacyRandom throwing_random{1U};
    choice = setup.choose_ai_offensive_action(0U, throwing_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::throwing_weapon);
    OL_CHECK(choice->item_source == BattleAiItemSource::inventory);
    OL_CHECK(choice->item_slot == 4);
    OL_CHECK(throwing_random.state() == 2'524'885'223U);

    reset();
    ranger.roles[0U].set_word(role_word::physical_power, 10);
    ranger.items[5U].set_word(item_word::add_hp, -15);
    ranger.header.set_inventory(0U, openlegend::model::ItemId{5}, 0);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom party_throwing_threshold_random{1U};
    choice = setup.choose_ai_offensive_action(0U, party_throwing_threshold_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(party_throwing_threshold_random.state() == 1'103'527'590U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::physical_power, 10);
    ranger.roles[0U].set_word(role_word::hidden_weapon, 100);
    ranger.items[5U].set_word(item_word::add_hp, -100);
    ranger.header.set_inventory(0U, openlegend::model::ItemId{5}, 0);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom party_throwing_roll_boundary_random{51U};
    choice = setup.choose_ai_offensive_action(0U, party_throwing_roll_boundary_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(party_throwing_roll_boundary_random.state() == 2'587'941'225U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::hidden_weapon, 100);
    ranger.items[5U].set_word(item_word::add_hp, -100);
    ranger.items[5U].set_word(item_word::add_poison, 100);
    ranger.header.set_inventory(0U, openlegend::model::ItemId{5}, 0);
    openlegend::random::LegacyRandom party_throwing_poison_fallback_random{6U};
    choice = setup.choose_ai_offensive_action(0U, party_throwing_poison_fallback_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::throwing_weapon);
    OL_CHECK(choice->item_source == BattleAiItemSource::inventory);
    OL_CHECK(choice->item_slot == 0);
    OL_CHECK(party_throwing_poison_fallback_random.state() == 2'851'509'277U);

    reset();
    setup.combatants()[0U].words[combatant_word::side] = -1;
    ranger.roles[0U].set_word(role_word::taking_item_begin + 2U, 0);
    ranger.roles[0U].set_word(role_word::taking_item_count_begin + 2U, 0);
    ranger.items[0U].set_word(item_word::add_hp, -11);
    openlegend::random::LegacyRandom carried_throwing_random{6U};
    choice = setup.choose_ai_offensive_action(0U, carried_throwing_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::throwing_weapon);
    OL_CHECK(choice->item_source == BattleAiItemSource::carried);
    OL_CHECK(choice->item_slot == 2);
    OL_CHECK(carried_throwing_random.state() == 1'672'197'364U);

    reset();
    setup.combatants()[0U].words[combatant_word::side] = -1;
    ranger.roles[0U].set_word(role_word::physical_power, 10);
    ranger.roles[0U].set_word(role_word::taking_item_begin, 0);
    ranger.items[0U].set_word(item_word::add_hp, -10);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom carried_throwing_threshold_random{1U};
    choice = setup.choose_ai_offensive_action(0U, carried_throwing_threshold_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(carried_throwing_threshold_random.state() == 1'103'527'590U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    setup.combatants()[0U].words[combatant_word::side] = 1;
    ranger.roles[0U].set_word(role_word::taking_item_begin + 1U, 0);
    ranger.roles[0U].set_word(role_word::taking_item_count_begin + 1U, 0);
    ranger.items[0U].set_word(item_word::add_poison, 11);
    openlegend::random::LegacyRandom carried_throwing_poison_random{14U};
    choice = setup.choose_ai_offensive_action(0U, carried_throwing_poison_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::throwing_weapon);
    OL_CHECK(choice->item_source == BattleAiItemSource::carried);
    OL_CHECK(choice->item_slot == 1);
    OL_CHECK(carried_throwing_poison_random.state() == 2'025'883'708U);

    reset();
    ranger.roles[0U].set_word(role_word::physical_power, 100);
    ranger.roles[0U].set_word(role_word::mp, 5);
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.magics[1U].set_word(magic_word::need_mp, 5);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom attack_random{1U};
    choice = setup.choose_ai_offensive_action(0U, attack_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::attack);
    OL_CHECK(!choice->action_code_written);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);
    OL_CHECK(attack_random.state() == 1'103'527'590U);

    reset();
    ranger.roles[0U].set_word(role_word::physical_power, 10);
    ranger.roles[0U].set_word(role_word::mp, 1'000);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom attack_power_boundary_random{1U};
    choice = setup.choose_ai_offensive_action(0U, attack_power_boundary_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(attack_power_boundary_random.state() == 1'103'527'590U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::physical_power, 11);
    ranger.roles[0U].set_word(role_word::mp, 999);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom attack_no_magic_reject_random{1U};
    choice = setup.choose_ai_offensive_action(0U, attack_no_magic_reject_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::none);
    OL_CHECK(attack_no_magic_reject_random.state() == 1'103'527'590U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    ranger.roles[0U].set_word(role_word::physical_power, 11);
    ranger.roles[0U].set_word(role_word::mp, 1'000);
    setup.combatants()[0U].words[combatant_word::ai_action] = 77;
    openlegend::random::LegacyRandom attack_no_magic_accept_random{1U};
    choice = setup.choose_ai_offensive_action(0U, attack_no_magic_accept_random);
    OL_CHECK(choice.has_value());
    OL_CHECK(choice->action == BattleAiAction::attack);
    OL_CHECK(!choice->action_code_written);
    OL_CHECK(attack_no_magic_accept_random.state() == 1'103'527'590U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_action] == 77);

    reset();
    const auto prelude = setup.begin_ai_turn(0U);
    OL_CHECK(prelude.has_value());
    OL_CHECK(prelude->allied_total == 330);
    OL_CHECK(prelude->opponent_total == 220);
    OL_CHECK(prelude->allied_count == 3);
    OL_CHECK(prelude->opponent_count == 2);
    OL_CHECK(prelude->render_required);
    OL_CHECK(prelude->present_required);
    OL_CHECK(prelude->wait_ticks == 300);
    const auto choose_turn = [&setup](openlegend::random::LegacyRandom& turn_random)
        -> std::optional<BattleAiTurnDecision> {
        const auto turn_prelude = setup.begin_ai_turn(0U);
        if (!turn_prelude.has_value()) {
            return std::nullopt;
        }
        return setup.choose_ai_turn_action(0U, *turn_prelude, turn_random);
    };

    ranger.roles[0U].set_word(role_word::physical_power, 9);
    openlegend::random::LegacyRandom wait_random{1U};
    auto decision = choose_turn(wait_random);
    OL_CHECK(decision.has_value());
    OL_CHECK(decision->choice.action == BattleAiAction::wait);
    OL_CHECK(decision->handler == BattleAiHandler::rest);
    OL_CHECK(wait_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::physical_power, 9);
    ranger.roles[0U].set_word(role_word::hp, 10);
    openlegend::random::LegacyRandom cleared_wait_random{1U};
    decision = choose_turn(cleared_wait_random);
    OL_CHECK(decision.has_value());
    OL_CHECK(decision->choice.action == BattleAiAction::none);
    OL_CHECK(decision->handler == BattleAiHandler::rest);
    OL_CHECK(cleared_wait_random.state() == 662'824'084U);

    reset();
    ranger.roles[0U].set_word(role_word::poison, 100);
    ranger.roles[0U].set_word(role_word::detoxification, 100);
    openlegend::random::LegacyRandom poisoned_entry_random{1U};
    decision = choose_turn(poisoned_entry_random);
    OL_CHECK(decision.has_value());
    OL_CHECK(decision->choice.action == BattleAiAction::detox);
    OL_CHECK(decision->handler == BattleAiHandler::detox);
    OL_CHECK(poisoned_entry_random.state() == 1'103'527'590U);

    reset();
    ranger.roles[0U].set_word(role_word::mp, 0);
    ranger.roles[0U].set_word(role_word::maximum_mp, 100);
    ranger.items[7U].set_word(item_word::add_mp, 1);
    ranger.header.set_inventory(3U, openlegend::model::ItemId{7}, 0);
    openlegend::random::LegacyRandom low_mp_entry_random{1U};
    decision = choose_turn(low_mp_entry_random);
    OL_CHECK(decision.has_value());
    OL_CHECK(decision->choice.action == BattleAiAction::item);
    OL_CHECK(decision->choice.item_slot == 3);
    OL_CHECK(decision->handler == BattleAiHandler::item);
    OL_CHECK(low_mp_entry_random.state() == 662'824'084U);

    reset();
    ranger.roles[0U].set_word(role_word::medicine, 80);
    setup.combatants()[1U].words[combatant_word::ai_action] =
        static_cast<std::int16_t>(BattleAiAction::request_medicine);
    openlegend::random::LegacyRandom medicine_entry_random{1U};
    decision = choose_turn(medicine_entry_random);
    OL_CHECK(decision.has_value());
    OL_CHECK(decision->choice.action == BattleAiAction::medicine);
    OL_CHECK(decision->choice.target_slot == 1);
    OL_CHECK(decision->handler == BattleAiHandler::medicine);
    OL_CHECK(medicine_entry_random.state() == 662'824'084U);

    reset();
    ranger.roles[0U].set_word(role_word::detoxification, 80);
    setup.combatants()[1U].words[combatant_word::ai_action] =
        static_cast<std::int16_t>(BattleAiAction::request_detox);
    openlegend::random::LegacyRandom detox_entry_random{1U};
    decision = choose_turn(detox_entry_random);
    OL_CHECK(decision.has_value());
    OL_CHECK(decision->choice.action == BattleAiAction::detox);
    OL_CHECK(decision->choice.target_slot == 1);
    OL_CHECK(decision->handler == BattleAiHandler::detox);
    OL_CHECK(detox_entry_random.state() == 662'824'084U);

    reset();
    ranger.roles[0U].set_word(role_word::hp, 19);
    openlegend::random::LegacyRandom escape_random{10U};
    decision = choose_turn(escape_random);
    OL_CHECK(decision.has_value());
    OL_CHECK(decision->choice.action == BattleAiAction::escape);
    OL_CHECK(decision->handler == BattleAiHandler::escape);
    OL_CHECK(escape_random.state() == 1'849'040'536U);

    reset();
    ranger.roles[0U].set_word(role_word::mp, 5);
    ranger.roles[0U].set_word(role_word::maximum_mp, 5);
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.magics[1U].set_word(magic_word::need_mp, 5);
    openlegend::random::LegacyRandom entry_attack_random{1U};
    decision = choose_turn(entry_attack_random);
    OL_CHECK(decision.has_value());
    OL_CHECK(decision->choice.action == BattleAiAction::attack);
    OL_CHECK(decision->handler == BattleAiHandler::attack);
    OL_CHECK(!decision->choice.action_code_written);
    OL_CHECK(entry_attack_random.state() == 662'824'084U);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 0);
    OL_CHECK(setup.finish_ai_turn(0U));
    OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);

    reset();
    ranger.roles[0U].set_word(role_word::medicine, 20);
    ranger.roles[0U].set_word(role_word::mp, 5);
    ranger.roles[0U].set_word(role_word::maximum_mp, 5);
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.magics[1U].set_word(magic_word::need_mp, 5);
    const auto frozen_prelude = setup.begin_ai_turn(0U);
    OL_CHECK(frozen_prelude.has_value());
    ranger.roles[1U].set_word(role_word::hp, 700);
    ranger.roles[1U].set_word(role_word::maximum_hp, 1'000);
    ranger.roles[2U].set_word(role_word::hp, 700);
    ranger.roles[2U].set_word(role_word::maximum_hp, 1'000);
    ranger.roles[3U].set_word(role_word::hp, 300);
    ranger.roles[3U].set_word(role_word::maximum_hp, 300);
    ranger.roles[4U].set_word(role_word::hp, 300);
    ranger.roles[4U].set_word(role_word::maximum_hp, 300);
    openlegend::random::LegacyRandom frozen_prelude_random{1U};
    decision = setup.choose_ai_turn_action(
        0U, *frozen_prelude, frozen_prelude_random);
    OL_CHECK(decision.has_value());
    OL_CHECK(decision->choice.action == BattleAiAction::attack);
    OL_CHECK(decision->handler == BattleAiHandler::attack);
    OL_CHECK(frozen_prelude_random.state() == 3'295'386'429U);

    reset();
    std::ranges::fill(data.occupancy(), static_cast<std::int16_t>(-1));
    for (std::size_t slot = 0U; slot < 5U; ++slot) {
        const auto& combatant = setup.combatants()[slot].words;
        const auto index = static_cast<std::size_t>(combatant[combatant_word::y]) * 64U +
            static_cast<std::size_t>(combatant[combatant_word::x]);
        data.occupancy()[index] = static_cast<std::int16_t>(slot);
    }
    setup.combatants()[0U].round_value = 3;
    const auto escape_plan = setup.ai_escape_plan(0U, true);
    OL_CHECK(escape_plan.has_value());
    OL_CHECK(escape_plan->destination.has_value());
    OL_CHECK((*escape_plan->destination == BattlePathCoord{7, 20}));
    OL_CHECK(escape_plan->maximum_enemy_distance_sum == 20);
    OL_CHECK(escape_plan->rest_after_move);
    const auto reposition_plan = setup.ai_escape_plan(0U, false);
    OL_CHECK(reposition_plan.has_value());
    OL_CHECK(reposition_plan->destination == escape_plan->destination);
    OL_CHECK(!reposition_plan->rest_after_move);

    reset();
    std::ranges::fill(data.occupancy(), static_cast<std::int16_t>(-1));
    auto& tie_actor = setup.combatants()[0U].words;
    const auto tie_source_index = static_cast<std::size_t>(tie_actor[combatant_word::y]) * 64U +
        static_cast<std::size_t>(tie_actor[combatant_word::x]);
    data.occupancy()[tie_source_index] = 0;
    setup.combatants()[0U].round_value = 1;
    setup.combatants()[1U].words[combatant_word::side] = 0;
    setup.combatants()[2U].words[combatant_word::side] = 0;
    setup.combatants()[3U].words[combatant_word::side] = 1;
    setup.combatants()[3U].words[combatant_word::x] = tie_actor[combatant_word::x];
    setup.combatants()[3U].words[combatant_word::y] = tie_actor[combatant_word::y];
    setup.combatants()[3U].words[combatant_word::occupancy_hidden] = 1;
    ranger.roles[3U].set_word(role_word::hp, 0);
    setup.combatants()[4U].words[combatant_word::side] = 0;
    const auto hidden_dead_tie_plan = setup.ai_escape_plan(0U, true);
    OL_CHECK(hidden_dead_tie_plan.has_value());
    OL_CHECK((hidden_dead_tie_plan->destination == BattlePathCoord{9, 20}));
    OL_CHECK(hidden_dead_tie_plan->maximum_enemy_distance_sum == 1);
    OL_CHECK(hidden_dead_tie_plan->rest_after_move);

    setup.combatants()[3U].words[combatant_word::side] = 0;
    const auto no_opponent_plan = setup.ai_escape_plan(0U, true);
    OL_CHECK(no_opponent_plan.has_value());
    OL_CHECK(!no_opponent_plan->destination.has_value());
    OL_CHECK(no_opponent_plan->maximum_enemy_distance_sum == 0);

    reset();
    std::ranges::fill(data.occupancy(), static_cast<std::int16_t>(-1));
    auto& zero_round_actor = setup.combatants()[0U].words;
    const auto zero_round_source_index =
        static_cast<std::size_t>(zero_round_actor[combatant_word::y]) * 64U +
        static_cast<std::size_t>(zero_round_actor[combatant_word::x]);
    data.occupancy()[zero_round_source_index] = 0;
    setup.combatants()[0U].round_value = 0;
    const auto zero_round_plan = setup.ai_escape_plan(0U, false);
    OL_CHECK(zero_round_plan.has_value());
    OL_CHECK((zero_round_plan->destination == BattlePathCoord{10, 20}));
    OL_CHECK(zero_round_plan->maximum_enemy_distance_sum == 14);
    OL_CHECK(!zero_round_plan->rest_after_move);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    openlegend::random::LegacyRandom strongest_random{9U};
    auto target = setup.choose_ai_attack_target(0U, strongest_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::strongest_attack);
    OL_CHECK(target->target_slot == 4);
    OL_CHECK(target->target_written);
    OL_CHECK(strongest_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 25);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    openlegend::random::LegacyRandom weakest_random{9U};
    target = setup.choose_ai_attack_target(0U, weakest_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::weakest_attack);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(weakest_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::iq, 70);
    ranger.roles[3U].set_word(role_word::medicine, 30);
    ranger.roles[4U].set_word(role_word::medicine, 10);
    openlegend::random::LegacyRandom specialist_random{9U};
    target = setup.choose_ai_attack_target(0U, specialist_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::specialist);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(specialist_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::iq, 70);
    ranger.roles[1U].set_word(role_word::use_poison, 21);
    ranger.roles[1U].set_word(role_word::hp, 0);
    setup.combatants()[1U].words[combatant_word::occupancy_hidden] = -1;
    ranger.roles[3U].set_word(role_word::detoxification, 20);
    ranger.roles[4U].set_word(role_word::medicine, 100);
    ranger.roles[3U].set_word(role_word::attack, 50);
    ranger.roles[4U].set_word(role_word::attack, 10);
    openlegend::random::LegacyRandom specialist_bug_random{9U};
    target = setup.choose_ai_attack_target(0U, specialist_bug_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::specialist);
    OL_CHECK(target->target_slot == 4);
    OL_CHECK(target->target_written);
    OL_CHECK(specialist_bug_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::iq, 70);
    ranger.roles[1U].set_word(role_word::use_poison, 21);
    ranger.roles[3U].set_word(role_word::detoxification, 15);
    ranger.roles[3U].set_word(role_word::medicine, 14);
    ranger.roles[4U].set_word(role_word::medicine, 12);
    ranger.roles[3U].set_word(role_word::attack, 50);
    ranger.roles[4U].set_word(role_word::attack, 10);
    openlegend::random::LegacyRandom specialist_shared_best_random{9U};
    target = setup.choose_ai_attack_target(0U, specialist_shared_best_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::specialist);
    OL_CHECK(target->target_slot == 4);
    OL_CHECK(target->target_written);
    OL_CHECK(specialist_shared_best_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::iq, 70);
    ranger.roles[1U].set_word(role_word::use_poison, 21);
    ranger.roles[3U].set_word(role_word::detoxification, 10);
    ranger.roles[4U].set_word(role_word::medicine, 20);
    openlegend::random::LegacyRandom specialist_medicine_after_detox_random{9U};
    target = setup.choose_ai_attack_target(0U, specialist_medicine_after_detox_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::specialist);
    OL_CHECK(target->target_slot == 4);
    OL_CHECK(target->target_written);
    OL_CHECK(specialist_medicine_after_detox_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::iq, 70);
    ranger.roles[3U].set_word(role_word::medicine, 20);
    ranger.roles[3U].set_word(role_word::hp, 0);
    ranger.roles[4U].set_word(role_word::medicine, 20);
    openlegend::random::LegacyRandom specialist_tie_random{9U};
    target = setup.choose_ai_attack_target(0U, specialist_tie_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::specialist);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(target->target_written);
    OL_CHECK(specialist_tie_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].iq = 70;
    ranger.roles[3U].medicine = 5'000'000'000'000;
    ranger.roles[4U].medicine = 4'000'000'000'000;
    openlegend::random::LegacyRandom specialist_wide_random{9U};
    target = setup.choose_ai_attack_target(0U, specialist_wide_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::specialist);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(specialist_wide_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::iq, 70);
    ranger.roles[3U].set_word(role_word::medicine, 20);
    ranger.roles[4U].set_word(role_word::medicine, 100);
    setup.combatants()[4U].words[combatant_word::occupancy_hidden] = -1;
    openlegend::random::LegacyRandom specialist_hidden_enemy_random{9U};
    target = setup.choose_ai_attack_target(0U, specialist_hidden_enemy_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::specialist);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(target->target_written);
    OL_CHECK(specialist_hidden_enemy_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::iq, 70);
    setup.combatants()[1U].words[combatant_word::role_id] = -1;
    openlegend::random::LegacyRandom specialist_invalid_ally_random{9U};
    target = setup.choose_ai_attack_target(0U, specialist_invalid_ally_random);
    OL_CHECK(!target.has_value());
    OL_CHECK(specialist_invalid_ally_random.state() == 1'341'714'958U);

    reset();
    openlegend::random::LegacyRandom nearest_random{1U};
    target = setup.choose_ai_attack_target(0U, nearest_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::nearest);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(target->target_written);
    OL_CHECK(nearest_random.state() == 1U);

    reset();
    setup.combatants()[4U].words[combatant_word::x] =
        setup.combatants()[3U].words[combatant_word::x];
    setup.combatants()[4U].words[combatant_word::y] =
        setup.combatants()[3U].words[combatant_word::y];
    ranger.roles[3U].set_word(role_word::hp, 0);
    openlegend::random::LegacyRandom nearest_tie_random{1U};
    target = setup.choose_ai_attack_target(0U, nearest_tie_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::nearest);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(target->target_written);
    OL_CHECK(nearest_tie_random.state() == 1U);

    reset();
    setup.combatants()[3U].words[combatant_word::occupancy_hidden] = -1;
    openlegend::random::LegacyRandom nearest_hidden_random{1U};
    target = setup.choose_ai_attack_target(0U, nearest_hidden_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::nearest);
    OL_CHECK(target->target_slot == 4);
    OL_CHECK(target->target_written);
    OL_CHECK(nearest_hidden_random.state() == 1U);

    reset();
    setup.combatants()[3U].words[combatant_word::occupancy_hidden] = 1;
    setup.combatants()[4U].words[combatant_word::occupancy_hidden] = -1;
    setup.combatants()[0U].words[combatant_word::ai_target] = 4;
    openlegend::random::LegacyRandom nearest_stale_random{1U};
    target = setup.choose_ai_attack_target(0U, nearest_stale_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::nearest);
    OL_CHECK(target->target_slot == 4);
    OL_CHECK(!target->target_written);
    OL_CHECK(nearest_stale_random.state() == 1U);

    reset();
    setup.combatants()[3U].words[combatant_word::x] = 23;
    setup.combatants()[3U].words[combatant_word::y] = 9;
    setup.combatants()[4U].words[combatant_word::occupancy_hidden] = -1;
    openlegend::random::LegacyRandom nearest_blocked_random{1U};
    target = setup.choose_ai_attack_target(0U, nearest_blocked_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::nearest);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(target->target_written);
    OL_CHECK(nearest_blocked_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[0U].set_word(role_word::iq, 70);
    openlegend::random::LegacyRandom cascade_random{1U};
    target = setup.choose_ai_attack_target(0U, cascade_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::nearest);
    OL_CHECK(cascade_random.state() == 2'524'885'223U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[3U].set_word(role_word::attack, 0);
    ranger.roles[4U].set_word(role_word::attack, 0);
    openlegend::random::LegacyRandom no_strongest_random{9U};
    target = setup.choose_ai_attack_target(0U, no_strongest_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::strongest_attack);
    OL_CHECK(target->target_slot == -1);
    OL_CHECK(!target->target_written);
    OL_CHECK(no_strongest_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[3U].set_word(role_word::attack, 50);
    ranger.roles[3U].set_word(role_word::hp, 0);
    ranger.roles[4U].set_word(role_word::attack, 50);
    openlegend::random::LegacyRandom strongest_tie_random{6U};
    target = setup.choose_ai_attack_target(0U, strongest_tie_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::strongest_attack);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(target->target_written);
    OL_CHECK(strongest_tie_random.state() == 2'326'136'519U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 100);
    setup.combatants()[4U].words[combatant_word::occupancy_hidden] = -1;
    openlegend::random::LegacyRandom strongest_hidden_random{6U};
    target = setup.choose_ai_attack_target(0U, strongest_hidden_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::strongest_attack);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(target->target_written);
    OL_CHECK(strongest_hidden_random.state() == 2'326'136'519U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[3U].set_word(role_word::attack, 0);
    ranger.roles[4U].set_word(role_word::attack, -1);
    setup.combatants()[0U].words[combatant_word::ai_target] = 4;
    openlegend::random::LegacyRandom strongest_stale_random{6U};
    target = setup.choose_ai_attack_target(0U, strongest_stale_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::strongest_attack);
    OL_CHECK(target->target_slot == 4);
    OL_CHECK(!target->target_written);
    OL_CHECK(strongest_stale_random.state() == 2'326'136'519U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    setup.combatants()[3U].words[combatant_word::role_id] = -1;
    openlegend::random::LegacyRandom strongest_invalid_role_random{6U};
    target = setup.choose_ai_attack_target(0U, strongest_invalid_role_random);
    OL_CHECK(!target.has_value());
    OL_CHECK(strongest_invalid_role_random.state() == 2'326'136'519U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 25);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[3U].set_word(role_word::hp, 0);
    ranger.roles[4U].set_word(role_word::attack, 30);
    openlegend::random::LegacyRandom weakest_tie_random{6U};
    target = setup.choose_ai_attack_target(0U, weakest_tie_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::weakest_attack);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(target->target_written);
    OL_CHECK(weakest_tie_random.state() == 2'326'136'519U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 25);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, -100);
    setup.combatants()[4U].words[combatant_word::occupancy_hidden] = -1;
    openlegend::random::LegacyRandom weakest_hidden_random{6U};
    target = setup.choose_ai_attack_target(0U, weakest_hidden_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::weakest_attack);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(target->target_written);
    OL_CHECK(weakest_hidden_random.state() == 2'326'136'519U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 25);
    ranger.roles[3U].set_word(role_word::attack, -1);
    ranger.roles[4U].set_word(role_word::attack, -2);
    openlegend::random::LegacyRandom weakest_signed_random{6U};
    target = setup.choose_ai_attack_target(0U, weakest_signed_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::weakest_attack);
    OL_CHECK(target->target_slot == 4);
    OL_CHECK(target->target_written);
    OL_CHECK(weakest_signed_random.state() == 2'326'136'519U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 25);
    ranger.roles[3U].set_word(role_word::attack, 1'000);
    ranger.roles[4U].set_word(role_word::attack, 1'001);
    setup.combatants()[0U].words[combatant_word::ai_target] = 4;
    openlegend::random::LegacyRandom weakest_stale_random{6U};
    target = setup.choose_ai_attack_target(0U, weakest_stale_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::weakest_attack);
    OL_CHECK(target->target_slot == 4);
    OL_CHECK(!target->target_written);
    OL_CHECK(weakest_stale_random.state() == 2'326'136'519U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 25);
    setup.combatants()[3U].words[combatant_word::role_id] = -1;
    openlegend::random::LegacyRandom weakest_invalid_role_random{6U};
    target = setup.choose_ai_attack_target(0U, weakest_invalid_role_random);
    OL_CHECK(!target.has_value());
    OL_CHECK(weakest_invalid_role_random.state() == 2'326'136'519U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    openlegend::random::LegacyRandom cutoff_failure_random{3U};
    target = setup.choose_ai_attack_target(0U, cutoff_failure_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::nearest);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(cutoff_failure_random.state() == 3'310'558'080U);

    reset();
    ranger.roles[0U].set_word(
        role_word::morality, std::numeric_limits<std::int16_t>::min());
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    openlegend::random::LegacyRandom signed_morality_random{6U};
    target = setup.choose_ai_attack_target(0U, signed_morality_random);
    OL_CHECK(target.has_value());
    OL_CHECK(target->strategy == BattleAiTargetStrategy::weakest_attack);
    OL_CHECK(target->target_slot == 3);
    OL_CHECK(signed_morality_random.state() == 2'326'136'519U);

    reset();
    ranger.magics[0U].set_word(magic_word::select_distance_begin, 0);
    ranger.magics[0U].set_word(magic_word::attack_area_type, 0);
    openlegend::random::LegacyRandom zero_magic_random{1U};
    const auto zero_magic_plan = setup.begin_ai_attack_plan(0U, zero_magic_random);
    OL_CHECK(zero_magic_plan.has_value());
    OL_CHECK(zero_magic_plan->magic_slot == 0);
    OL_CHECK(zero_magic_plan->magic_id == 0);
    OL_CHECK(zero_magic_plan->next_step == BattleAiAttackNextStep::finish);
    OL_CHECK(zero_magic_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.roles[3U].set_word(role_word::attack, 0);
    ranger.roles[4U].set_word(role_word::attack, 0);
    ranger.magics[1U].set_word(magic_word::select_distance_begin, 6);
    ranger.magics[1U].set_word(magic_word::attack_area_type, 0);
    setup.combatants()[0U].words[combatant_word::ai_target] = 3;
    openlegend::random::LegacyRandom stale_target_random{9U};
    const auto stale_target_plan =
        setup.begin_ai_attack_plan(0U, stale_target_random);
    OL_CHECK(stale_target_plan.has_value());
    OL_CHECK(stale_target_plan->target_strategy ==
             BattleAiTargetStrategy::strongest_attack);
    OL_CHECK(stale_target_plan->target_slot == 3);
    OL_CHECK(stale_target_plan->target_distance == 6);
    OL_CHECK(stale_target_plan->next_step == BattleAiAttackNextStep::attack);
    OL_CHECK(stale_target_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.roles[0U].set_word(role_word::magic_id_begin + 1U, 2);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    ranger.magics[1U].set_word(magic_word::select_distance_begin, 8);
    ranger.magics[1U].set_word(magic_word::attack_area_type, 0);
    setup.combatants()[0U].round_value = 3;
    openlegend::random::LegacyRandom ordered_attack_random{9U};
    auto attack_plan = setup.begin_ai_attack_plan(0U, ordered_attack_random);
    OL_CHECK(attack_plan.has_value());
    OL_CHECK(attack_plan->magic_slot == 0);
    OL_CHECK(attack_plan->magic_id == 1);
    OL_CHECK(attack_plan->target_strategy == BattleAiTargetStrategy::strongest_attack);
    OL_CHECK(attack_plan->target_slot == 4);
    OL_CHECK(attack_plan->target_distance == 8);
    OL_CHECK(attack_plan->movement_mode == 1);
    OL_CHECK(attack_plan->next_step == BattleAiAttackNextStep::attack);
    OL_CHECK(attack_plan->automatic_attack);
    OL_CHECK(attack_plan->mark_action_done_after_step);
    OL_CHECK(ordered_attack_random.state() == 2'878'571'567U);

    reset();
    ranger.roles[0U].set_word(role_word::equipment_begin, 106);
    ranger.roles[0U].set_word(role_word::magic_id_begin, 57);
    ranger.magics[57U].set_word(magic_word::select_distance_begin, 6);
    ranger.magics[57U].set_word(magic_word::attack_area_type, 0);
    setup.combatants()[0U].round_value = 3;
    openlegend::random::LegacyRandom bonus_random{1U};
    attack_plan = setup.begin_ai_attack_plan(0U, bonus_random);
    OL_CHECK(attack_plan.has_value());
    OL_CHECK(attack_plan->magic_slot == 0);
    OL_CHECK(attack_plan->magic_id == 57);
    OL_CHECK(attack_plan->special_attack_bonus == 100);
    OL_CHECK(attack_plan->target_slot == 3);
    OL_CHECK(attack_plan->target_distance == 6);
    OL_CHECK(attack_plan->next_step == BattleAiAttackNextStep::attack);
    OL_CHECK(bonus_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.magics[1U].set_word(magic_word::select_distance_begin, 6);
    ranger.magics[1U].set_word(magic_word::attack_area_type, 1);
    setup.combatants()[0U].round_value = 3;
    openlegend::random::LegacyRandom aligned_random{1U};
    attack_plan = setup.begin_ai_attack_plan(0U, aligned_random);
    OL_CHECK(attack_plan.has_value());
    OL_CHECK(attack_plan->target_slot == 3);
    OL_CHECK(attack_plan->target_distance == 6);
    OL_CHECK(attack_plan->movement_mode == 2);
    OL_CHECK(attack_plan->next_step == BattleAiAttackNextStep::move);
    setup.combatants()[0U].words[combatant_word::x] = 12;
    setup.combatants()[0U].words[combatant_word::y] = 23;
    auto resumed_attack_plan = setup.resume_ai_attack_after_move(0U, *attack_plan);
    OL_CHECK(resumed_attack_plan.has_value());
    OL_CHECK(resumed_attack_plan->target_slot == 3);
    OL_CHECK(resumed_attack_plan->target_distance == 1);
    OL_CHECK(!resumed_attack_plan->target_reselected);
    OL_CHECK(resumed_attack_plan->next_step == BattleAiAttackNextStep::attack);

    reset();
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.magics[1U].set_word(magic_word::select_distance_begin, 6);
    ranger.magics[1U].set_word(magic_word::attack_area_type, 2);
    setup.combatants()[0U].round_value = 3;
    openlegend::random::LegacyRandom cross_random{1U};
    attack_plan = setup.begin_ai_attack_plan(0U, cross_random);
    OL_CHECK(attack_plan.has_value());
    OL_CHECK(attack_plan->movement_mode == 2);
    OL_CHECK(attack_plan->next_step == BattleAiAttackNextStep::move);

    reset();
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.magics[1U].set_word(magic_word::select_distance_begin, 6);
    ranger.magics[1U].set_word(magic_word::attack_area_type, 3);
    setup.combatants()[0U].round_value = 3;
    openlegend::random::LegacyRandom square_random{1U};
    attack_plan = setup.begin_ai_attack_plan(0U, square_random);
    OL_CHECK(attack_plan.has_value());
    OL_CHECK(attack_plan->movement_mode == 1);
    OL_CHECK(attack_plan->next_step == BattleAiAttackNextStep::attack);

    reset();
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.magics[1U].set_word(magic_word::select_distance_begin, 100);
    ranger.magics[1U].set_word(magic_word::attack_area_type, 4);
    setup.combatants()[0U].round_value = 3;
    openlegend::random::LegacyRandom unsupported_random{1U};
    attack_plan = setup.begin_ai_attack_plan(0U, unsupported_random);
    OL_CHECK(attack_plan.has_value());
    OL_CHECK(attack_plan->movement_mode == 0);
    OL_CHECK(attack_plan->next_step == BattleAiAttackNextStep::move);

    reset();
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.magics[1U].set_word(magic_word::select_distance_begin, 1);
    ranger.magics[1U].set_word(magic_word::attack_area_type, 0);
    openlegend::random::LegacyRandom no_move_random{1U};
    attack_plan = setup.begin_ai_attack_plan(0U, no_move_random);
    OL_CHECK(attack_plan.has_value());
    OL_CHECK(attack_plan->target_distance == 6);
    OL_CHECK(attack_plan->next_step == BattleAiAttackNextStep::finish);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    ranger.magics[1U].set_word(magic_word::select_distance_begin, 1);
    ranger.magics[1U].set_word(magic_word::attack_area_type, 0);
    setup.combatants()[0U].round_value = 3;
    setup.combatants()[3U].words[combatant_word::x] = 11;
    setup.combatants()[3U].words[combatant_word::y] = 20;
    openlegend::random::LegacyRandom reselect_random{9U};
    attack_plan = setup.begin_ai_attack_plan(0U, reselect_random);
    OL_CHECK(attack_plan.has_value());
    OL_CHECK(attack_plan->target_slot == 4);
    OL_CHECK(attack_plan->next_step == BattleAiAttackNextStep::move);
    resumed_attack_plan = setup.resume_ai_attack_after_move(0U, *attack_plan);
    OL_CHECK(resumed_attack_plan.has_value());
    OL_CHECK(resumed_attack_plan->target_strategy == BattleAiTargetStrategy::nearest);
    OL_CHECK(resumed_attack_plan->target_slot == 3);
    OL_CHECK(resumed_attack_plan->target_distance == 1);
    OL_CHECK(resumed_attack_plan->target_reselected);
    OL_CHECK(resumed_attack_plan->next_step == BattleAiAttackNextStep::attack);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    ranger.magics[1U].set_word(magic_word::select_distance_begin, 1);
    ranger.magics[1U].set_word(magic_word::attack_area_type, 0);
    setup.combatants()[0U].round_value = 3;
    openlegend::random::LegacyRandom rest_random{9U};
    attack_plan = setup.begin_ai_attack_plan(0U, rest_random);
    OL_CHECK(attack_plan.has_value());
    resumed_attack_plan = setup.resume_ai_attack_after_move(0U, *attack_plan);
    OL_CHECK(resumed_attack_plan.has_value());
    OL_CHECK(resumed_attack_plan->target_slot == 3);
    OL_CHECK(resumed_attack_plan->target_distance == 6);
    OL_CHECK(resumed_attack_plan->target_reselected);
    OL_CHECK(resumed_attack_plan->next_step == BattleAiAttackNextStep::rest);

    reset();
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.magics[1U].set_word(magic_word::select_distance_begin, 1);
    ranger.magics[1U].set_word(magic_word::attack_area_type, 0);
    setup.combatants()[0U].round_value = 3;
    openlegend::random::LegacyRandom stale_after_move_random{1U};
    attack_plan = setup.begin_ai_attack_plan(0U, stale_after_move_random);
    OL_CHECK(attack_plan.has_value());
    OL_CHECK(attack_plan->target_slot == 3);
    OL_CHECK(attack_plan->next_step == BattleAiAttackNextStep::move);
    setup.combatants()[3U].words[combatant_word::occupancy_hidden] = 1;
    setup.combatants()[4U].words[combatant_word::occupancy_hidden] = 1;
    resumed_attack_plan = setup.resume_ai_attack_after_move(0U, *attack_plan);
    OL_CHECK(resumed_attack_plan.has_value());
    OL_CHECK(resumed_attack_plan->target_slot == 3);
    OL_CHECK(!resumed_attack_plan->target_reselected);
    OL_CHECK(resumed_attack_plan->next_step == BattleAiAttackNextStep::rest);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    ranger.roles[0U].set_word(role_word::iq, 61);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    openlegend::random::LegacyRandom poison_strongest_random{9U};
    auto poison_target = setup.choose_ai_poison_target(0U, 3U, poison_strongest_random);
    OL_CHECK(poison_target.has_value());
    OL_CHECK(poison_target->strategy == BattleAiPoisonTargetStrategy::strongest_attack);
    OL_CHECK(poison_target->target_slot == 4);
    OL_CHECK(poison_target->target_written);
    OL_CHECK(poison_strongest_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    ranger.roles[0U].set_word(role_word::iq, 61);
    ranger.roles[3U].set_word(role_word::hp, 0);
    ranger.roles[3U].set_word(role_word::attack, 50);
    ranger.roles[4U].set_word(role_word::attack, 50);
    openlegend::random::LegacyRandom poison_dead_tie_random{9U};
    poison_target = setup.choose_ai_poison_target(0U, 4U, poison_dead_tie_random);
    OL_CHECK(poison_target.has_value());
    OL_CHECK(poison_target->strategy == BattleAiPoisonTargetStrategy::strongest_attack);
    OL_CHECK(poison_target->target_slot == 3);
    OL_CHECK(poison_target->target_written);
    OL_CHECK(poison_dead_tie_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    ranger.roles[0U].set_word(role_word::iq, 61);
    ranger.roles[3U].set_word(role_word::attack, 100);
    ranger.roles[4U].set_word(role_word::attack, 50);
    setup.combatants()[3U].words[combatant_word::occupancy_hidden] = -1;
    openlegend::random::LegacyRandom poison_negative_hidden_random{9U};
    poison_target = setup.choose_ai_poison_target(0U, 3U, poison_negative_hidden_random);
    OL_CHECK(poison_target.has_value());
    OL_CHECK(poison_target->strategy == BattleAiPoisonTargetStrategy::strongest_attack);
    OL_CHECK(poison_target->target_slot == 4);
    OL_CHECK(poison_negative_hidden_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, -10);
    ranger.roles[0U].set_word(role_word::iq, 61);
    ranger.roles[3U].set_word(role_word::poison, -1);
    ranger.roles[3U].set_word(role_word::anti_poison, -20);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::poison, -1);
    ranger.roles[4U].set_word(role_word::anti_poison, -10);
    ranger.roles[4U].set_word(role_word::attack, 50);
    openlegend::random::LegacyRandom poison_signed_eligibility_random{9U};
    poison_target = setup.choose_ai_poison_target(0U, 4U, poison_signed_eligibility_random);
    OL_CHECK(poison_target.has_value());
    OL_CHECK(poison_target->strategy == BattleAiPoisonTargetStrategy::strongest_attack);
    OL_CHECK(poison_target->target_slot == 3);
    OL_CHECK(poison_signed_eligibility_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    ranger.roles[0U].set_word(role_word::iq, 61);
    openlegend::random::LegacyRandom poison_target_roll_boundary_random{3U};
    poison_target = setup.choose_ai_poison_target(0U, 4U, poison_target_roll_boundary_random);
    OL_CHECK(poison_target.has_value());
    OL_CHECK(
        poison_target->strategy == BattleAiPoisonTargetStrategy::first_eligible_stale_distance);
    OL_CHECK(poison_target->target_slot == 3);
    OL_CHECK(poison_target->target_written);
    OL_CHECK(poison_target_roll_boundary_random.state() == 3'310'558'080U);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    ranger.roles[0U].set_word(role_word::iq, 61);
    ranger.roles[3U].set_word(role_word::attack, 0);
    ranger.roles[4U].set_word(role_word::attack, 0);
    openlegend::random::LegacyRandom poison_stale_random{9U};
    poison_target = setup.choose_ai_poison_target(0U, 4U, poison_stale_random);
    OL_CHECK(poison_target.has_value());
    OL_CHECK(
        poison_target->strategy == BattleAiPoisonTargetStrategy::first_eligible_stale_distance);
    OL_CHECK(poison_target->target_slot == 3);
    OL_CHECK(poison_target->stale_target_distance == 8);
    OL_CHECK(poison_stale_random.state() == 1'341'714'958U);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    ranger.roles[0U].set_word(role_word::iq, 60);
    openlegend::random::LegacyRandom poison_first_random{1U};
    poison_target = setup.choose_ai_poison_target(0U, 4U, poison_first_random);
    OL_CHECK(poison_target.has_value());
    OL_CHECK(poison_target->target_slot == 3);
    OL_CHECK(poison_target->stale_target_distance == 8);
    OL_CHECK(poison_first_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    ranger.roles[0U].set_word(role_word::iq, 60);
    ranger.roles[3U].set_word(role_word::attack, 100);
    ranger.roles[4U].set_word(role_word::hp, 0);
    setup.combatants()[3U].words[combatant_word::occupancy_hidden] = -1;
    openlegend::random::LegacyRandom poison_first_hidden_dead_random{1U};
    poison_target = setup.choose_ai_poison_target(0U, 4U, poison_first_hidden_dead_random);
    OL_CHECK(poison_target.has_value());
    OL_CHECK(
        poison_target->strategy == BattleAiPoisonTargetStrategy::first_eligible_stale_distance);
    OL_CHECK(poison_target->target_slot == 4);
    OL_CHECK(poison_target->stale_target_distance == 8);
    OL_CHECK(poison_first_hidden_dead_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, -10);
    ranger.roles[0U].set_word(role_word::iq, 60);
    ranger.roles[3U].set_word(role_word::poison, -1);
    ranger.roles[3U].set_word(role_word::anti_poison, -20);
    ranger.roles[4U].set_word(role_word::poison, -1);
    ranger.roles[4U].set_word(role_word::anti_poison, -10);
    openlegend::random::LegacyRandom poison_first_signed_random{1U};
    poison_target = setup.choose_ai_poison_target(0U, 4U, poison_first_signed_random);
    OL_CHECK(poison_target.has_value());
    OL_CHECK(
        poison_target->strategy == BattleAiPoisonTargetStrategy::first_eligible_stale_distance);
    OL_CHECK(poison_target->target_slot == 3);
    OL_CHECK(poison_target->stale_target_distance == 8);
    OL_CHECK(poison_first_signed_random.state() == 1U);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    ranger.roles[3U].set_word(role_word::poison, 95);
    ranger.roles[3U].set_word(role_word::anti_poison, 80);
    ranger.roles[4U].set_word(role_word::anti_poison, 80);
    setup.combatants()[0U].words[combatant_word::ai_poison_target] = 99;
    openlegend::random::LegacyRandom no_poison_target_random{1U};
    auto poison_plan = setup.begin_ai_poison_plan(
        0U, 99U, *prelude, no_poison_target_random);
    OL_CHECK(poison_plan.has_value());
    OL_CHECK(poison_plan->target_slot == -1);
    OL_CHECK(poison_plan->target_strategy == BattleAiPoisonTargetStrategy::none);
    OL_CHECK(poison_plan->next_step == BattleAiPoisonNextStep::attack_fallback);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::ai_poison_target] == 99);

    for (const auto aptitude : {60, 61}) {
        reset();
        ranger.roles[0U].use_poison = 5'000'000'000'000;
        ranger.roles[0U].iq = aptitude;
        ranger.roles[3U].poison = 99;
        ranger.roles[3U].attack = 5'000'000'000'000;
        ranger.roles[4U].poison = 99;
        ranger.roles[4U].attack = 4'900'000'000'000;
        openlegend::random::LegacyRandom saturated_poison_random{9U};
        const auto saturated = setup.begin_ai_poison_plan(
            0U, 4U, *prelude, saturated_poison_random);
        OL_CHECK(saturated.has_value());
        OL_CHECK(saturated->target_slot == 3);
        OL_CHECK(saturated->targeting_range == 7);
        OL_CHECK(saturated->next_step == BattleAiPoisonNextStep::poison);
        OL_CHECK(saturated_poison_random.state() == (aptitude == 60 ? 9U : 1'341'714'958U));
    }

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    openlegend::random::LegacyRandom immediate_poison_random{1U};
    poison_plan = setup.begin_ai_poison_plan(
        0U, 4U, *prelude, immediate_poison_random);
    OL_CHECK(poison_plan.has_value());
    OL_CHECK(poison_plan->target_slot == 3);
    OL_CHECK(poison_plan->targeting_range == 6);
    OL_CHECK(poison_plan->target_distance == 6);
    OL_CHECK(poison_plan->range_check_count == 1);
    OL_CHECK(poison_plan->movement_mode == 3);
    OL_CHECK(poison_plan->next_step == BattleAiPoisonNextStep::poison);
    OL_CHECK(poison_plan->outer_marks_action_done_after_handler);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, -16);
    ranger.roles[3U].set_word(role_word::anti_poison, -20);
    ranger.roles[4U].set_word(role_word::anti_poison, -20);
    openlegend::random::LegacyRandom signed_poison_range_random{1U};
    poison_plan = setup.begin_ai_poison_plan(
        0U, 4U, *prelude, signed_poison_range_random);
    OL_CHECK(poison_plan.has_value());
    OL_CHECK(poison_plan->target_slot == 3);
    OL_CHECK(poison_plan->targeting_range == 0);
    OL_CHECK(poison_plan->target_distance == 6);
    OL_CHECK(poison_plan->range_check_count == 2);
    OL_CHECK(poison_plan->next_step == BattleAiPoisonNextStep::rest);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    setup.combatants()[0U].round_value = -1;
    openlegend::random::LegacyRandom negative_round_poison_random{1U};
    poison_plan = setup.begin_ai_poison_plan(
        0U, 4U, *prelude, negative_round_poison_random);
    OL_CHECK(poison_plan.has_value());
    OL_CHECK(poison_plan->target_distance == 6);
    OL_CHECK(poison_plan->range_check_count == 2);
    OL_CHECK(poison_plan->next_step == BattleAiPoisonNextStep::poison);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    ranger.roles[0U].set_word(role_word::iq, 61);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    openlegend::random::LegacyRandom zero_round_fallback_random{9U};
    poison_plan = setup.begin_ai_poison_plan(
        0U, 3U, *prelude, zero_round_fallback_random);
    OL_CHECK(poison_plan.has_value());
    OL_CHECK(poison_plan->target_slot == 4);
    OL_CHECK(poison_plan->target_distance == 8);
    OL_CHECK(poison_plan->range_check_count == 2);
    OL_CHECK(poison_plan->doubled_actor_attack == 20);
    OL_CHECK(poison_plan->doubled_allied_average == 220);
    OL_CHECK(poison_plan->next_step == BattleAiPoisonNextStep::rest);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    setup.combatants()[0U].round_value = 3;
    openlegend::random::LegacyRandom poison_move_random{1U};
    poison_plan = setup.begin_ai_poison_plan(
        0U, 4U, *prelude, poison_move_random);
    OL_CHECK(poison_plan.has_value());
    OL_CHECK(poison_plan->target_distance == 6);
    OL_CHECK(poison_plan->range_check_count == 1);
    OL_CHECK(poison_plan->next_step == BattleAiPoisonNextStep::move);
    auto resumed_poison_plan = setup.resume_ai_poison_after_move(0U, *poison_plan);
    OL_CHECK(resumed_poison_plan.has_value());
    OL_CHECK(resumed_poison_plan->range_check_count == 2);
    OL_CHECK(resumed_poison_plan->next_step == BattleAiPoisonNextStep::poison);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    ranger.roles[0U].set_word(role_word::iq, 61);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    setup.combatants()[0U].round_value = 3;
    openlegend::random::LegacyRandom poison_rest_random{9U};
    poison_plan = setup.begin_ai_poison_plan(
        0U, 3U, *prelude, poison_rest_random);
    OL_CHECK(poison_plan.has_value());
    OL_CHECK(poison_plan->target_slot == 4);
    OL_CHECK(poison_plan->target_distance == 8);
    OL_CHECK(poison_plan->next_step == BattleAiPoisonNextStep::move);
    ranger.roles[1U].set_word(role_word::hp, 1'000);
    resumed_poison_plan = setup.resume_ai_poison_after_move(0U, *poison_plan);
    OL_CHECK(resumed_poison_plan.has_value());
    OL_CHECK(resumed_poison_plan->allied_total == 330);
    OL_CHECK(resumed_poison_plan->allied_count == 3);
    OL_CHECK(resumed_poison_plan->doubled_actor_attack == 20);
    OL_CHECK(resumed_poison_plan->doubled_allied_average == 220);
    OL_CHECK(resumed_poison_plan->next_step == BattleAiPoisonNextStep::rest);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    ranger.roles[0U].set_word(role_word::iq, 61);
    ranger.roles[0U].set_word(role_word::attack, 160);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    setup.combatants()[0U].round_value = 3;
    const auto poison_equal_prelude = setup.begin_ai_turn(0U);
    OL_CHECK(poison_equal_prelude.has_value());
    openlegend::random::LegacyRandom poison_equal_random{9U};
    poison_plan = setup.begin_ai_poison_plan(
        0U, 3U, *poison_equal_prelude, poison_equal_random);
    OL_CHECK(poison_plan.has_value());
    resumed_poison_plan = setup.resume_ai_poison_after_move(0U, *poison_plan);
    OL_CHECK(resumed_poison_plan.has_value());
    OL_CHECK(resumed_poison_plan->allied_total == 480);
    OL_CHECK(resumed_poison_plan->allied_count == 3);
    OL_CHECK(resumed_poison_plan->doubled_actor_attack == 320);
    OL_CHECK(resumed_poison_plan->doubled_allied_average == 320);
    OL_CHECK(resumed_poison_plan->next_step == BattleAiPoisonNextStep::rest);

    reset();
    ranger.roles[0U].set_word(role_word::use_poison, 80);
    ranger.roles[0U].set_word(role_word::iq, 61);
    ranger.roles[0U].set_word(role_word::attack, 200);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    setup.combatants()[0U].round_value = 3;
    const auto poison_attack_prelude = setup.begin_ai_turn(0U);
    OL_CHECK(poison_attack_prelude.has_value());
    openlegend::random::LegacyRandom poison_attack_random{9U};
    poison_plan = setup.begin_ai_poison_plan(
        0U, 3U, *poison_attack_prelude, poison_attack_random);
    OL_CHECK(poison_plan.has_value());
    resumed_poison_plan = setup.resume_ai_poison_after_move(0U, *poison_plan);
    OL_CHECK(resumed_poison_plan.has_value());
    OL_CHECK(resumed_poison_plan->allied_total == 520);
    OL_CHECK(resumed_poison_plan->allied_count == 3);
    OL_CHECK(resumed_poison_plan->doubled_actor_attack == 400);
    OL_CHECK(resumed_poison_plan->doubled_allied_average == 346);
    OL_CHECK(resumed_poison_plan->next_step == BattleAiPoisonNextStep::attack_fallback);

    reset();
    std::ranges::fill(data.occupancy(), static_cast<std::int16_t>(-1));
    for (std::size_t slot = 0U; slot < 5U; ++slot) {
        const auto& combatant = setup.combatants()[slot].words;
        const auto index = static_cast<std::size_t>(combatant[combatant_word::y]) * 64U +
            static_cast<std::size_t>(combatant[combatant_word::x]);
        data.occupancy()[index] = static_cast<std::int16_t>(slot);
    }
    setup.combatants()[0U].round_value = 3;
    ranger.header.set_inventory(2U, openlegend::model::ItemId{5}, 0);
    const BattleAiChoice item_choice{
        .action = BattleAiAction::item,
        .target_slot = 0,
        .item_source = BattleAiItemSource::inventory,
        .item_slot = 2,
        .action_code_written = true,
    };
    const auto item_plan = setup.begin_ai_item_plan(0U, item_choice);
    OL_CHECK(item_plan.has_value());
    OL_CHECK(item_plan->item_source == BattleAiItemSource::inventory);
    OL_CHECK(item_plan->item_slot == 2);
    OL_CHECK(item_plan->item_id == 5);
    OL_CHECK(item_plan->use_mode == 0);
    OL_CHECK(item_plan->relocation_destination.has_value());
    OL_CHECK((*item_plan->relocation_destination == BattlePathCoord{7, 20}));
    OL_CHECK(item_plan->maximum_enemy_distance_sum == 20);
    OL_CHECK(item_plan->movement_mode == 0);
    OL_CHECK(item_plan->next_step == BattleAiItemNextStep::move);
    OL_CHECK(item_plan->outer_marks_action_done_after_handler);
    const auto resumed_item_plan = setup.resume_ai_item_after_relocation(0U, *item_plan);
    OL_CHECK(resumed_item_plan.has_value());
    OL_CHECK(resumed_item_plan->next_step == BattleAiItemNextStep::use_item);

    reset();
    for (std::size_t slot = 0U; slot < static_cast<std::size_t>(setup.combatant_count()); ++slot) {
        setup.combatants()[slot].words[combatant_word::side] = 0;
    }
    ranger.header.set_inventory(2U, openlegend::model::ItemId{5}, 0);
    const auto immediate_item_plan = setup.begin_ai_item_plan(0U, item_choice);
    OL_CHECK(immediate_item_plan.has_value());
    OL_CHECK(!immediate_item_plan->relocation_destination.has_value());
    OL_CHECK(immediate_item_plan->maximum_enemy_distance_sum == 0);
    OL_CHECK(immediate_item_plan->use_mode == 0);
    OL_CHECK(immediate_item_plan->next_step == BattleAiItemNextStep::use_item);
    OL_CHECK(immediate_item_plan->outer_marks_action_done_after_handler);

    reset();
    ranger.header.set_inventory(4U, openlegend::model::ItemId{5}, 0);
    ranger.roles[0U].set_word(role_word::hidden_weapon, 80);
    const BattleAiChoice throwing_choice{
        .action = BattleAiAction::throwing_weapon,
        .item_source = BattleAiItemSource::inventory,
        .item_slot = 4,
        .action_code_written = true,
    };
    openlegend::random::LegacyRandom immediate_throwing_random{1U};
    auto throwing_plan = setup.begin_ai_throwing_weapon_plan(
        0U, throwing_choice, immediate_throwing_random);
    OL_CHECK(throwing_plan.has_value());
    OL_CHECK(throwing_plan->item_id == 5);
    OL_CHECK(throwing_plan->use_mode == 1);
    OL_CHECK(throwing_plan->target_slot == 3);
    OL_CHECK(throwing_plan->target_strategy == BattleAiTargetStrategy::nearest);
    OL_CHECK(throwing_plan->target_written);
    OL_CHECK(throwing_plan->targeting_range == 6);
    OL_CHECK(throwing_plan->target_distance == 6);
    OL_CHECK(throwing_plan->range_check_count == 1);
    OL_CHECK(throwing_plan->movement_mode == 1);
    OL_CHECK(throwing_plan->next_step == BattleAiItemNextStep::use_item);
    OL_CHECK(immediate_throwing_random.state() == 1U);

    reset();
    ranger.header.set_inventory(4U, openlegend::model::ItemId{5}, 0);
    ranger.roles[0U].set_word(role_word::hidden_weapon, 80);
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    setup.combatants()[0U].round_value = 3;
    openlegend::random::LegacyRandom moving_throwing_random{9U};
    throwing_plan = setup.begin_ai_throwing_weapon_plan(
        0U, throwing_choice, moving_throwing_random);
    OL_CHECK(throwing_plan.has_value());
    OL_CHECK(throwing_plan->target_slot == 4);
    OL_CHECK(throwing_plan->target_strategy == BattleAiTargetStrategy::strongest_attack);
    OL_CHECK(throwing_plan->target_distance == 8);
    OL_CHECK(throwing_plan->range_check_count == 1);
    OL_CHECK(throwing_plan->next_step == BattleAiItemNextStep::move);
    auto resumed_throwing_plan = setup.resume_ai_throwing_weapon_after_move(0U, *throwing_plan);
    OL_CHECK(resumed_throwing_plan.has_value());
    OL_CHECK(resumed_throwing_plan->target_slot == 4);
    OL_CHECK(resumed_throwing_plan->target_distance == 8);
    OL_CHECK(resumed_throwing_plan->range_check_count == 2);
    OL_CHECK(resumed_throwing_plan->next_step == BattleAiItemNextStep::attack_fallback);
    OL_CHECK(moving_throwing_random.state() == 1'341'714'958U);

    setup.combatants()[0U].words[combatant_word::x] = 13;
    setup.combatants()[0U].words[combatant_word::y] = 23;
    resumed_throwing_plan = setup.resume_ai_throwing_weapon_after_move(0U, *throwing_plan);
    OL_CHECK(resumed_throwing_plan.has_value());
    OL_CHECK(resumed_throwing_plan->target_distance == 2);
    OL_CHECK(resumed_throwing_plan->range_check_count == 2);
    OL_CHECK(resumed_throwing_plan->next_step == BattleAiItemNextStep::use_item);

    reset();
    ranger.header.set_inventory(4U, openlegend::model::ItemId{5}, 0);
    ranger.roles[0U].set_word(role_word::hidden_weapon, 80);
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[3U].set_word(role_word::attack, 30);
    ranger.roles[4U].set_word(role_word::attack, 50);
    openlegend::random::LegacyRandom zero_round_throwing_random{9U};
    throwing_plan = setup.begin_ai_throwing_weapon_plan(
        0U, throwing_choice, zero_round_throwing_random);
    OL_CHECK(throwing_plan.has_value());
    OL_CHECK(throwing_plan->target_slot == 4);
    OL_CHECK(throwing_plan->target_distance == 8);
    OL_CHECK(throwing_plan->range_check_count == 2);
    OL_CHECK(throwing_plan->next_step == BattleAiItemNextStep::attack_fallback);

    reset();
    ranger.header.set_inventory(4U, openlegend::model::ItemId{5}, 0);
    ranger.roles[0U].set_word(role_word::hidden_weapon, -16);
    setup.combatants()[0U].round_value = -1;
    openlegend::random::LegacyRandom negative_range_throwing_random{1U};
    throwing_plan = setup.begin_ai_throwing_weapon_plan(
        0U, throwing_choice, negative_range_throwing_random);
    OL_CHECK(throwing_plan.has_value());
    OL_CHECK(throwing_plan->target_slot == 3);
    OL_CHECK(throwing_plan->target_strategy == BattleAiTargetStrategy::nearest);
    OL_CHECK(throwing_plan->targeting_range == 0);
    OL_CHECK(throwing_plan->target_distance == 6);
    OL_CHECK(throwing_plan->range_check_count == 2);
    OL_CHECK(throwing_plan->next_step == BattleAiItemNextStep::attack_fallback);
    OL_CHECK(negative_range_throwing_random.state() == 1U);

    reset();
    ranger.header.set_inventory(4U, openlegend::model::ItemId{5}, 0);
    ranger.roles[0U].set_word(role_word::hidden_weapon, 80);
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[3U].set_word(role_word::attack, 0);
    ranger.roles[4U].set_word(role_word::attack, 0);
    setup.combatants()[0U].words[combatant_word::ai_target] = 4;
    openlegend::random::LegacyRandom stale_throwing_random{9U};
    throwing_plan = setup.begin_ai_throwing_weapon_plan(
        0U, throwing_choice, stale_throwing_random);
    OL_CHECK(throwing_plan.has_value());
    OL_CHECK(!throwing_plan->target_written);
    OL_CHECK(throwing_plan->target_slot == 4);
    OL_CHECK(throwing_plan->target_distance == 8);
    OL_CHECK(throwing_plan->range_check_count == 2);
    OL_CHECK(throwing_plan->next_step == BattleAiItemNextStep::attack_fallback);

    reset();
    ranger.roles[0U].set_word(role_word::morality, 75);
    ranger.roles[0U].set_word(role_word::magic_id_begin, 1);
    ranger.roles[3U].set_word(role_word::attack, 0);
    ranger.roles[4U].set_word(role_word::attack, 0);
    ranger.magics[1U].set_word(magic_word::select_distance_begin, 6);
    ranger.magics[1U].set_word(magic_word::attack_area_type, 0);
    openlegend::random::LegacyRandom invalid_stale_target_random{9U};
    OL_CHECK(!setup.begin_ai_attack_plan(0U, invalid_stale_target_random).has_value());
    OL_CHECK(invalid_stale_target_random.state() == 1'341'714'958U);
}

void run_ngplus_equipment_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    using namespace openlegend::battle;
    model::NewGamePlusConfiguration configuration;
    configuration.enabled = true;
    constexpr std::array<std::array<std::int16_t, 3>, 7> combinations{{
        {106, 57, 100}, {107, 49, 50}, {108, 49, 50}, {110, 54, 80},
        {115, 63, 50}, {116, 67, 70}, {119, 68, 100},
    }};
    for (const auto playthrough : {1, 2, 999}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
        OL_CHECK(setup.valid());
        auto& actor = ranger.roles[1U];
        for (const auto& combination : combinations) {
            actor.equipment[0U] = model::ItemId{combination[0U]};
            actor.magic_ids[0U] = model::MagicId{combination[1U]};
            const auto bonus = setup.attack_special_bonus(0U, 0);
            OL_CHECK(bonus == static_cast<std::int64_t>(playthrough) * combination[2U]);
        }
        actor.equipment[0U] = model::ItemId{-1};
        actor.equipment[1U] = model::ItemId{106};
        actor.magic_ids[0U] = model::MagicId{57};
        OL_CHECK(setup.attack_special_bonus(0U, 0) == 0);
        actor.equipment[0U] = model::ItemId{106};
        actor.magic_ids[0U] = model::MagicId{58};
        OL_CHECK(setup.attack_special_bonus(0U, 0) == 0);
    }
    const auto make_equipment_ranger = [] {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        auto& actor = ranger.roles[1U];
        actor.hp = actor.maximum_hp = 10'000'000;
        actor.mp = actor.maximum_mp = 100;
        actor.attack = 1000;
        actor.speed = 60;
        actor.equipment = {model::ItemId{106}, model::ItemId{120}};
        actor.magic_ids[0U] = model::MagicId{57};
        auto& target = ranger.roles[3U];
        target.hp = target.maximum_hp = 10'000'000;
        target.defence = 100;
        target.equipment = {model::ItemId{106}, model::ItemId{120}};
        auto& weapon = ranger.items[106U];
        weapon.set_word(model::item_word::add_attack, 15);
        weapon.set_word(model::item_word::add_defence, 15);
        weapon.set_word(model::item_word::add_speed, -20);
        auto& armour = ranger.items[120U];
        armour.set_word(model::item_word::add_attack, 8);
        armour.set_word(model::item_word::add_defence, -5);
        armour.set_word(model::item_word::add_speed, 10);
        ranger.magics[57U].set_word(model::magic_word::select_distance_begin, 2);
        return ranger;
    };
    struct DamageCase {
        std::int64_t playthrough;
        std::int16_t armour_attack;
        bool equipped;
        std::int64_t damage;
    };
    constexpr std::array cases{
        DamageCase{1, 8, true, 862},
        DamageCase{2, 8, true, 924},
        DamageCase{999, 8, true, 62'738},
        DamageCase{1, -5, true, 853},
        DamageCase{2, -5, true, 906},
        DamageCase{999, -5, true, 54'080},
        DamageCase{1, 8, false, 800},
        DamageCase{999, 8, false, 800},
    };
    for (const auto& fixture : cases) {
        auto ranger = make_equipment_ranger();
        ranger.items[120U].set_word(model::item_word::add_attack, fixture.armour_attack);
        if (!fixture.equipped) {
            ranger.roles[1U].equipment = {model::ItemId{-1}, model::ItemId{-1}};
            ranger.roles[3U].equipment = {model::ItemId{-1}, model::ItemId{-1}};
        }
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger, nullptr, configuration, fixture.playthrough};
        const auto items_before = ranger.items;
        const auto actor_before = ranger.roles[1U];
        const auto bonus = setup.attack_special_bonus(0U, 0);
        OL_CHECK(bonus.has_value());
        if (!bonus) {
            continue;
        }
        random::LegacyRandom random{1U};
        const auto damage = setup.apply_hp_damage(0U, 1U, 0, 1, *bonus, random);
        OL_CHECK(damage.has_value());
        if (damage) {
            OL_CHECK(damage->damage == fixture.damage);
            OL_CHECK(damage->cost_scale == 1);
            OL_CHECK(damage->poison_overflow_damage == 0);
        }
        OL_CHECK(ranger.roles[3U].hp == 10'000'000 - fixture.damage);
        OL_CHECK(setup.combatants()[0U].reward_experience == fixture.damage / 5);
        OL_CHECK(random.state() == 2'524'885'223U);
        OL_CHECK(ranger.items == items_before);
        OL_CHECK(ranger.roles[1U] == actor_before);
        OL_CHECK(setup.prepare_round());
        OL_CHECK(setup.valid());
        OL_CHECK(setup.combatants()[0U].round_value == (fixture.equipped ? 3 : 4));
    }
    for (std::int16_t shape = 0; shape < 4; ++shape) {
        auto ranger = make_equipment_ranger();
        ranger.magics[57U].set_word(model::magic_word::attack_area_type, shape);
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger, nullptr, configuration, 999};
        random::LegacyRandom planning_random{1U};
        const auto plan = setup.begin_ai_attack_plan(0U, planning_random);
        OL_CHECK(plan.has_value());
        if (!plan) {
            continue;
        }
        OL_CHECK(plan->special_attack_bonus == 99'900);
        OL_CHECK(plan->next_step == BattleAiAttackNextStep::attack);
        random::LegacyRandom random{1U};
        const auto result = shape == 1
            ? setup.apply_line_attack_area(0U, 0, 3, plan->special_attack_bonus, random)
            : setup.apply_attack_area(0U, 0, {26, 26}, plan->special_attack_bonus, random);
        OL_CHECK(result.has_value());
        if (result) {
            OL_CHECK(result->hit_count == 1);
            OL_CHECK(result->effect_kind == 1);
        }
        OL_CHECK(setup.combatants()[1U].damage_value == 60'855);
        OL_CHECK(ranger.roles[3U].hp == 9'939'145);
        OL_CHECK(random.state() == 2'524'885'223U);
    }
    for (const auto automatic : {false, true}) {
        auto ranger = make_equipment_ranger();
        auto& actor = ranger.roles[1U];
        actor.speed = 0;
        actor.physical_power = 100;
        actor.set_word(model::role_word::frame_begin, 2);
        actor.set_word(model::role_word::frame_begin + 5U, 1);
        actor.set_word(model::role_word::frame_begin + 10U, 1);
        random::LegacyRandom random{1U};
        auto session = std::make_unique<BattleSession>(
            data_root, ranger, random, 4, false, BattleRenderState{},
            nullptr, nullptr, nullptr, configuration, 999);
        auto framebuffer = std::make_unique<render::IndexedFramebuffer>();
        OL_CHECK(session->valid());
        finish_battle_entry_fade(*session);
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(1200U);
        for (std::size_t frame = 0U; frame < session->fade_frame_count(); ++frame) {
            OL_CHECK(session->render(*framebuffer));
            session->finish_presented_tick(1200U);
        }
        if (automatic) {
            session->setup().enable_automatic_mode();
        }
        session->advance(1200U);
        OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session->setup().combatants()[0U].words[combatant_word::role_id] == 1);
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(1200U);
        if (automatic) {
            OL_CHECK(session->phase() == BattleSessionPhase::ai_action);
            session->advance(1200U);
            OL_CHECK(session->phase() == BattleSessionPhase::ai_prelude_present);
            OL_CHECK(session->render(*framebuffer));
            session->finish_presented_tick(1200U);
            for (std::uint32_t tick = 1201U; tick <= 1208U; ++tick) {
                session->advance(tick);
            }
            OL_CHECK(session->phase() == BattleSessionPhase::ai_magic_frame_present);
        } else {
            finish_player_menu_redraw(*session);
            OL_CHECK(session->phase() == BattleSessionPhase::player_action);
            OL_CHECK(session->handle_key(0x0DU) == BattleSessionInputResult::action_selected);
            OL_CHECK(session->phase() == BattleSessionPhase::player_targeting_select);
            finish_cursor_presentations(*session);
            OL_CHECK(session->handle_key(0x98U) == BattleSessionInputResult::cursor_changed);
            finish_cursor_presentations(*session);
            OL_CHECK(session->handle_key(0x98U) == BattleSessionInputResult::cursor_changed);
            finish_cursor_presentations(*session);
            OL_CHECK(session->handle_key(0x20U) == BattleSessionInputResult::cursor_selected);
            OL_CHECK(session->phase() == BattleSessionPhase::player_magic_frame_present);
        }
        OL_CHECK(session->valid());
        const auto damage = session->setup().combatants()[1U].damage_value;
        OL_CHECK(damage >= 60'843 && damage <= 60'880);
        if (!automatic) {
            OL_CHECK(damage == 60'861);
        }
        OL_CHECK(ranger.roles[3U].hp == 10'000'000 - damage);
    }
    for (const auto invalid_equipment : {false, true}) {
        auto ranger = make_equipment_ranger();
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger, nullptr, configuration, 999};
        OL_CHECK(setup.valid());
        if (invalid_equipment) {
            ranger.roles[3U].equipment[1U] = model::ItemId{200};
        }
        const auto roles_before = ranger.roles;
        const auto actors_before = std::vector<BattleCombatant>(
            setup.combatants().begin(), setup.combatants().end());
        random::LegacyRandom random{1U};
        OL_CHECK(!setup.apply_hp_damage(
            0U, 1U, 0, 1,
            invalid_equipment ? 99'900 : std::numeric_limits<std::int64_t>::max(), random));
        OL_CHECK(setup.error() == (invalid_equipment
            ? "battle HP damage equipment is invalid or overflows"
            : "battle HP attack or defence arithmetic overflow"));
        OL_CHECK(ranger.roles == roles_before);
        OL_CHECK(std::ranges::equal(setup.combatants(), actors_before));
        OL_CHECK(random.state() == 1U);
        OL_CHECK(setup.last_hp_cost_scale() == 0);
    }
}

void run_ngplus_damage_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    using namespace openlegend::battle;
    const auto make_damage_ranger = [] {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        auto& actor = ranger.roles[1U];
        actor.magic_ids[2U] = model::MagicId{5};
        actor.magic_levels[2U] = 1900;
        actor.hp = actor.maximum_hp = 10'000;
        actor.mp = actor.maximum_mp = 1000;
        actor.attack = 30;
        auto& target = ranger.roles[3U];
        target.hp = target.maximum_hp = 10'000;
        target.mp = target.maximum_mp = 50;
        target.defence = 5;
        target.anti_poison = 100;
        auto& magic = ranger.magics[5U];
        magic.set_word(model::magic_word::need_mp, 4);
        for (std::size_t index = 0U; index < model::magic_word::level_value_count; ++index) {
            magic.set_word(model::magic_word::attack_begin + index, 100);
            magic.set_word(model::magic_word::select_distance_begin + index, static_cast<std::int16_t>(index + 1U));
            magic.set_word(model::magic_word::attack_distance_begin + index, static_cast<std::int16_t>(index / 3U));
        }
        return ranger;
    };
    struct GrowthCase {
        std::int64_t level;
        std::int64_t damage;
    };
    constexpr std::array growth_cases{GrowthCase{10, 53}, GrowthCase{11, 54}, GrowthCase{20, 97}};
    for (std::int16_t shape = 0; shape < 4; ++shape) {
        for (const auto& growth : growth_cases) {
            auto ranger = make_damage_ranger();
            ranger.roles[1U].magic_levels[2U] = (growth.level - 1) * 100;
            ranger.magics[5U].set_word(model::magic_word::attack_area_type, shape);
            BattleData data{data_root, 4};
            BattleSetup setup{data, ranger};
            const auto profile = setup.attack_profile(0U, 2);
            OL_CHECK(profile.has_value());
            if (!profile) {
                continue;
            }
            OL_CHECK(profile->level_index == growth.level - 1);
            OL_CHECK(profile->select_distance == 10 && profile->attack_distance == 3);
            OL_CHECK(profile->area_type == shape);
            random::LegacyRandom random{1U};
            const auto damage = setup.apply_hp_damage(0U, 1U, 2, 1, 0, random);
            OL_CHECK(damage.has_value());
            if (damage) {
                OL_CHECK(damage->damage == growth.damage);
                OL_CHECK(damage->cost_scale == growth.level);
                OL_CHECK(ranger.roles[3U].hp == 10'000 - growth.damage);
            }
            OL_CHECK(random.state() == 2'524'885'223U);
        }
    }
    {
        auto ranger = make_damage_ranger();
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        random::LegacyRandom random{1U};
        const auto original = setup.apply_hp_damage(0U, 1U, 2, 1, 0, random);
        OL_CHECK(original.has_value() && original->damage == 97);
        for (std::size_t index = 0U; index < model::magic_word::level_value_count; ++index) {
            ranger.magics[5U].set_word(model::magic_word::attack_begin + index, 400);
        }
        ranger.roles[3U].hurt = 0;
        random.seed(1U);
        const auto changed = setup.apply_hp_damage(0U, 1U, 2, 1, 0, random);
        OL_CHECK(changed.has_value() && changed->damage == 330);
    }
    {
        auto ranger = make_damage_ranger();
        ranger.roles[1U].mp = 0;
        ranger.magics[5U].set_word(model::magic_word::with_poison, 15);
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        const auto profile = setup.attack_profile(0U, 2);
        OL_CHECK(profile.has_value());
        if (!profile) {
            return;
        }
        random::LegacyRandom random{1U};
        const auto area = setup.apply_attack_area(0U, 2, {26, 26}, 0, random, &*profile);
        OL_CHECK(area.has_value() && area->hit_count == 1);
        OL_CHECK(std::ranges::count(setup.attack_effects(), static_cast<std::int16_t>(1)) == 48);
        OL_CHECK(setup.combatants()[1U].damage_value == 51);
        OL_CHECK(setup.last_hp_cost_scale() == 1);
        OL_CHECK(ranger.roles[1U].magic_levels[2U] == 1900);
        OL_CHECK(ranger.roles[3U].poison == 13);
    }
    {
        auto ranger = make_damage_ranger();
        ranger.roles[1U].magic_levels[2U] = 200;
        ranger.roles[1U].attack_with_poison = 1500;
        auto& target = ranger.roles[3U];
        target.hp = 100;
        target.maximum_hp = 1000;
        target.poison = 99;
        target.anti_poison = 0;
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        random::LegacyRandom random{1U};
        const auto area = setup.apply_attack_area(0U, 2, {26, 26}, 0, random);
        OL_CHECK(area.has_value() && area->effect_kind == 1);
        OL_CHECK(setup.combatants()[1U].damage_value == 51);
        OL_CHECK(setup.combatants()[1U].poison_overflow_damage == 99);
        OL_CHECK(target.hp == 0 && target.hurt == 2 && target.poison == 99);
        OL_CHECK(setup.combatants()[0U].reward_experience == 10);
        BattleRenderState state;
        state.view_x = 26;
        state.view_y = 26;
        state.damage_kind = 1;
        state.damage_text_offset = 7;
        const auto plan = setup.battle_render_plan(state, {});
        OL_CHECK(plan.has_value());
        std::vector<BattleRenderCommand> text_commands;
        if (plan) {
            for (const auto& command : plan->commands) {
                if (command.kind == BattleRenderCommandKind::damage_text) {
                    text_commands.push_back(command);
                }
            }
        }
        OL_CHECK(text_commands.size() == 2U);
        if (text_commands.size() == 2U) {
            OL_CHECK(text_commands[0U].value == 51 && text_commands[1U].value == 99);
            OL_CHECK(text_commands[1U].screen_y == text_commands[0U].screen_y + 20);
            OL_CHECK(text_commands[1U].overlay_variant == -1);
            OL_CHECK(text_commands[1U].style == text_commands[0U].style);
        }
        setup.clear_attack_effects();
        OL_CHECK(setup.combatants()[1U].poison_overflow_damage == 0);
    }
    {
        auto ranger = make_damage_ranger();
        ranger.roles[1U].attack = 5'000'000'000'000;
        ranger.roles[1U].magic_levels[2U] = 200;
        ranger.roles[3U].hp = ranger.roles[3U].maximum_hp = 50'000'000'000'000;
        BattleData data{data_root, 4};
        model::NewGamePlusConfiguration configuration;
        configuration.enabled = true;
        BattleSetup setup{data, ranger, nullptr, configuration, 2};
        OL_CHECK(setup.valid());
        random::LegacyRandom random{1U};
        const auto damage = setup.apply_hp_damage(0U, 1U, 2, 1, 0, random);
        OL_CHECK(damage.has_value() && damage->damage == 5'000'000'000'023);
        OL_CHECK(ranger.roles[3U].hp == 44'999'999'999'977);
        OL_CHECK(ranger.roles[3U].hurt == 4);
        OL_CHECK(setup.combatants()[0U].reward_experience == 1'000'000'000'004);
    }
    {
        auto ranger = make_damage_ranger();
        auto& actor = ranger.roles[1U];
        auto& target = ranger.roles[3U];
        actor.mp = 10;
        auto& magic = ranger.magics[5U];
        magic.set_word(model::magic_word::hurt_type, 1);
        for (std::size_t index = 0U; index < model::magic_word::level_value_count; ++index) {
            magic.set_word(model::magic_word::add_mp_begin + index, 20);
            magic.set_word(model::magic_word::hurt_mp_begin + index, 15);
        }
        BattleData data{data_root, 4};
        std::int64_t retained_scale = 77;
        BattleSetup setup{data, ranger, &retained_scale};
        random::LegacyRandom random{1U};
        OL_CHECK(setup.apply_mp_damage(0U, 1U, 2, random) == 34);
        OL_CHECK(actor.mp == 57 && actor.maximum_mp == 1016 && target.mp == 16);
        OL_CHECK(random.state() == 4'182'499'122U);
        OL_CHECK(retained_scale == 77 && setup.last_hp_cost_scale() == 77);
        actor.magic_levels[2U] = 5'000'000'000'000;
        actor.mp = 10;
        actor.maximum_mp = target.mp = target.maximum_mp = 5'000'000'000'000;
        const model::MagicProgression reference{ranger.magics};
        const auto effects = reference.effects(5U, 50'000'000'001);
        OL_CHECK(effects.has_value());
        if (!effects) {
            return;
        }
        OL_CHECK(effects->add_mp / 2 > std::numeric_limits<std::int32_t>::max());
        random.seed(1U);
        OL_CHECK(setup.apply_mp_damage(0U, 1U, 2, random) == effects->hurt_mp - 1);
        OL_CHECK(actor.mp == effects->add_mp + 11);
        OL_CHECK(actor.maximum_mp == 5'000'000'000'000);
        OL_CHECK(random.state() == 3'295'386'429U);
        OL_CHECK(retained_scale == 77 && setup.last_hp_cost_scale() == 77);
    }
    for (int failure_case = 0; failure_case < 7; ++failure_case) {
        auto ranger = make_damage_ranger();
        ranger.roles[1U].magic_levels[2U] = 200;
        constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
        switch (failure_case) {
        case 0: ranger.roles[1U].attack = maximum; break;
        case 1: ranger.roles[1U].knowledge = maximum; break;
        case 2: ranger.roles[3U].defence = maximum; break;
        case 3: ranger.roles[3U].hurt = maximum; break;
        case 4:
            ranger.roles[1U].attack_with_poison = maximum;
            ranger.magics[5U].set_word(model::magic_word::with_poison, 1);
            break;
        case 5:
            ranger.roles[1U].attack_with_poison = 1500;
            ranger.roles[3U].maximum_hp = maximum;
            ranger.roles[3U].poison = 99;
            ranger.roles[3U].anti_poison = 0;
            break;
        }
        BattleData data{data_root, 4};
        std::int64_t retained_scale = 77;
        BattleSetup setup{data, ranger, &retained_scale};
        setup.combatants()[0U].reward_experience = failure_case == 6 ? maximum : 3;
        const auto roles_before = ranger.roles;
        const auto combatant_before = setup.combatants()[0U];
        random::LegacyRandom random{1U};
        OL_CHECK(!setup.apply_hp_damage(0U, 1U, 2, 1, 0, random).has_value());
        OL_CHECK(ranger.roles == roles_before);
        OL_CHECK(setup.combatants()[0U] == combatant_before);
        OL_CHECK(retained_scale == 77 && setup.last_hp_cost_scale() == 77);
        OL_CHECK(random.state() == 1U);
    }
    {
        auto ranger = make_damage_ranger();
        auto& actor = ranger.roles[1U];
        actor.magic_levels[2U] = 5'000'000'000'099;
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        random::LegacyRandom random{1U};
        OL_CHECK(setup.commit_attack_iteration(0U, 2, random));
        OL_CHECK(actor.magic_levels[2U] == 5'000'000'000'100);
        actor.magic_levels[2U] = std::numeric_limits<std::int64_t>::max();
        const auto actor_before = actor;
        const auto combatant_before = setup.combatants()[0U];
        const auto random_before = random.state();
        OL_CHECK(!setup.commit_attack_iteration(0U, 2, random));
        OL_CHECK(actor == actor_before);
        OL_CHECK(setup.combatants()[0U] == combatant_before);
        OL_CHECK(random.state() == random_before);
    }
    for (const bool maximum_mp_failure : {false, true}) {
        auto ranger = make_damage_ranger();
        auto& actor = ranger.roles[1U];
        actor.magic_levels[2U] = 200;
        actor.maximum_mp = std::numeric_limits<std::int64_t>::max();
        actor.mp = maximum_mp_failure ? 10 : actor.maximum_mp;
        ranger.magics[5U].set_word(model::magic_word::add_mp_begin + 2U, 20);
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        const auto roles_before = ranger.roles;
        random::LegacyRandom random{1U};
        OL_CHECK(!setup.apply_mp_damage(0U, 1U, 2, random).has_value());
        OL_CHECK(ranger.roles == roles_before && random.state() == 1U);
    }
}

void run_damage_formula_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    auto& actor = ranger.roles[1U];
    auto& target = ranger.roles[3U];
    actor.set_word(openlegend::model::role_word::magic_id_begin + 2U, 5);
    actor.set_word(openlegend::model::role_word::magic_level_begin + 2U, 200);
    actor.set_word(openlegend::model::role_word::mp, 10);
    actor.set_word(openlegend::model::role_word::maximum_mp, 20);
    actor.set_word(openlegend::model::role_word::attack, 30);
    actor.set_word(openlegend::model::role_word::physical_power, 10);
    actor.set_word(openlegend::model::role_word::attack_with_poison, 30);
    target.set_word(openlegend::model::role_word::level, 4);
    target.set_word(openlegend::model::role_word::hp, 30);
    target.maximum_hp = 1000;
    target.maximum_mp = 50;
    target.set_word(openlegend::model::role_word::defence, 5);
    target.set_word(openlegend::model::role_word::hurt, 0);
    target.set_word(openlegend::model::role_word::poison, 0);
    target.set_word(openlegend::model::role_word::anti_poison, 0);
    auto& magic = ranger.magics[5U];
    magic.set_word(openlegend::model::magic_word::need_mp, 4);
    magic.set_word(openlegend::model::magic_word::with_poison, 7);
    magic.set_word(openlegend::model::magic_word::attack_begin + 2U, 30);
    magic.set_word(openlegend::model::magic_word::add_mp_begin + 2U, 20);
    magic.set_word(openlegend::model::magic_word::hurt_mp_begin + 2U, 15);

    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    openlegend::random::LegacyRandom hp_random{1U};
    const auto exact = setup.apply_hp_damage(0U, 1U, 2, 1, 0, hp_random);
    OL_CHECK(exact.has_value());
    OL_CHECK(exact->damage == 30);
    OL_CHECK(exact->cost_scale == 3);
    OL_CHECK(hp_random.state() == 2'524'885'223U);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 0);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 1);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 3);
    OL_CHECK(setup.combatants()[0U].reward_experience == 6);

    target.set_word(openlegend::model::role_word::hp, 29);
    target.set_word(openlegend::model::role_word::hurt, 0);
    target.set_word(openlegend::model::role_word::poison, 0);
    setup.combatants()[0U].reward_experience = 0;
    hp_random.seed(1U);
    const auto underkill = setup.apply_hp_damage(0U, 1U, 2, 1, 0, hp_random);
    OL_CHECK(underkill.has_value());
    OL_CHECK(underkill->damage == 30);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 0);
    OL_CHECK(setup.combatants()[0U].reward_experience == 46);

    actor.set_word(openlegend::model::role_word::knowledge, 81);
    actor.set_word(openlegend::model::role_word::hp, 1);
    target.set_word(openlegend::model::role_word::knowledge, 82);
    actor.set_word(openlegend::model::role_word::physical_power, 0);
    actor.set_word(openlegend::model::role_word::equipment_begin, 10);
    target.set_word(openlegend::model::role_word::equipment_begin, 11);
    ranger.items[10U].set_word(openlegend::model::item_word::add_attack, 6);
    ranger.items[11U].set_word(openlegend::model::item_word::add_defence, 2);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::hurt, 0);
    target.set_word(openlegend::model::role_word::poison, 0);
    target.set_word(openlegend::model::role_word::anti_poison, 100);
    setup.combatants()[0U].reward_experience = 0;
    hp_random.seed(1U);
    const auto fallback = setup.apply_hp_damage(0U, 1U, 2, 11, 3, hp_random);
    OL_CHECK(fallback.has_value());
    OL_CHECK(fallback->damage == 14);
    OL_CHECK(hp_random.state() == 3'295'386'429U);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 86);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 0);
    OL_CHECK(setup.combatants()[0U].reward_experience == 2);

    const auto reset_hp_edge_case = [&] {
        actor.set_word(openlegend::model::role_word::magic_level_begin + 2U, 999);
        actor.set_word(openlegend::model::role_word::mp, 49);
        actor.set_word(openlegend::model::role_word::hp, 100);
        actor.set_word(openlegend::model::role_word::attack, 30);
        actor.set_word(openlegend::model::role_word::physical_power, 0);
        actor.set_word(openlegend::model::role_word::knowledge, 0);
        actor.set_word(openlegend::model::role_word::attack_with_poison, 0);
        actor.set_word(openlegend::model::role_word::equipment_begin, -1);
        actor.set_word(openlegend::model::role_word::equipment_begin + 1U, -1);
        target.set_word(openlegend::model::role_word::level, 4);
        target.set_word(openlegend::model::role_word::hp, 100);
        target.set_word(openlegend::model::role_word::defence, 5);
        target.set_word(openlegend::model::role_word::hurt, 0);
        target.set_word(openlegend::model::role_word::poison, 0);
        target.set_word(openlegend::model::role_word::anti_poison, 100);
        target.set_word(openlegend::model::role_word::knowledge, 0);
        target.set_word(openlegend::model::role_word::equipment_begin, -1);
        target.set_word(openlegend::model::role_word::equipment_begin + 1U, -1);
        magic.set_word(openlegend::model::magic_word::need_mp, 10);
        magic.set_word(openlegend::model::magic_word::with_poison, 4);
        for (std::size_t level = 0U;
             level < openlegend::model::magic_word::level_value_count;
             ++level) {
            magic.set_word(openlegend::model::magic_word::attack_begin + level, 30);
        }
        setup.combatants()[0U].words[combatant_word::occupancy_hidden] = 0;
        setup.combatants()[0U].reward_experience = 0;
    };

    reset_hp_edge_case();
    hp_random.seed(1U);
    const auto affordable_level = setup.apply_hp_damage(0U, 1U, 2, 1, 0, hp_random);
    OL_CHECK(affordable_level.has_value());
    OL_CHECK(affordable_level->damage == 30);
    OL_CHECK(affordable_level->cost_scale == 9);
    OL_CHECK(setup.last_hp_cost_scale() == 9);

    reset_hp_edge_case();
    actor.set_word(openlegend::model::role_word::mp, 0);
    actor.set_word(openlegend::model::role_word::attack_with_poison, 5);
    target.set_word(openlegend::model::role_word::anti_poison, 0);
    hp_random.seed(1U);
    const auto zero_mp_level = setup.apply_hp_damage(0U, 1U, 2, 1, 0, hp_random);
    OL_CHECK(zero_mp_level.has_value());
    OL_CHECK(zero_mp_level->damage == 30);
    OL_CHECK(zero_mp_level->cost_scale == 1);
    OL_CHECK(setup.last_hp_cost_scale() == 1);
    OL_CHECK(target.word(openlegend::model::role_word::poison) == 3);

    reset_hp_edge_case();
    actor.set_word(openlegend::model::role_word::knowledge, 81);
    actor.set_word(openlegend::model::role_word::hp, 0);
    target.set_word(openlegend::model::role_word::knowledge, 80);
    hp_random.seed(1U);
    const auto inactive_knowledge = setup.apply_hp_damage(0U, 1U, 2, 1, 0, hp_random);
    OL_CHECK(inactive_knowledge.has_value());
    OL_CHECK(inactive_knowledge->damage == 30);

    reset_hp_edge_case();
    actor.set_word(openlegend::model::role_word::knowledge, 81);
    setup.combatants()[0U].words[combatant_word::occupancy_hidden] = 1;
    hp_random.seed(1U);
    const auto hidden_knowledge = setup.apply_hp_damage(0U, 1U, 2, 1, 0, hp_random);
    OL_CHECK(hidden_knowledge.has_value());
    OL_CHECK(hidden_knowledge->damage == 30);

    reset_hp_edge_case();
    actor.set_word(openlegend::model::role_word::knowledge, 81);
    target.set_word(openlegend::model::role_word::knowledge, 82);
    hp_random.seed(1U);
    const auto active_knowledge = setup.apply_hp_damage(0U, 1U, 2, 1, 0, hp_random);
    OL_CHECK(active_knowledge.has_value());
    OL_CHECK(active_knowledge->damage == 20);
    OL_CHECK(hp_random.state() == 3'295'386'429U);

    reset_hp_edge_case();
    actor.set_word(openlegend::model::role_word::magic_level_begin + 2U, 200);
    actor.set_word(openlegend::model::role_word::attack, 0);
    actor.set_word(openlegend::model::role_word::physical_power, 300);
    target.set_word(openlegend::model::role_word::defence, 20);
    target.set_word(openlegend::model::role_word::hurt, 80);
    for (std::size_t level = 0U;
         level < openlegend::model::magic_word::level_value_count;
         ++level) {
        magic.set_word(openlegend::model::magic_word::attack_begin + level, 0);
    }
    hp_random.seed(1U);
    const auto negative_fallback = setup.apply_hp_damage(0U, 1U, 2, 1, 0, hp_random);
    OL_CHECK(negative_fallback.has_value());
    OL_CHECK(negative_fallback->damage == 1);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 80);
    OL_CHECK(hp_random.state() == 3'295'386'429U);

    reset_hp_edge_case();
    target.set_word(openlegend::model::role_word::hurt, 98);
    hp_random.seed(1U);
    const auto capped_hurt = setup.apply_hp_damage(0U, 1U, 2, 1, 0, hp_random);
    OL_CHECK(capped_hurt.has_value());
    OL_CHECK(capped_hurt->damage == 79);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 99);

    reset_hp_edge_case();
    actor.set_word(openlegend::model::role_word::attack_with_poison, 1460);
    target.set_word(openlegend::model::role_word::anti_poison, 0);
    hp_random.seed(1U);
    const auto exact_poison_cap = setup.apply_hp_damage(0U, 1U, 2, 1, 0, hp_random);
    OL_CHECK(exact_poison_cap.has_value());
    OL_CHECK(target.poison == 99);
    OL_CHECK(exact_poison_cap->poison_overflow_damage == 1);
    OL_CHECK(target.hp == 69);
    OL_CHECK(target.hurt == 1);

    reset_hp_edge_case();
    actor.set_word(openlegend::model::role_word::attack_with_poison, 1475);
    target.set_word(openlegend::model::role_word::anti_poison, 0);
    hp_random.seed(1U);
    const auto exceeded_poison_cap = setup.apply_hp_damage(0U, 1U, 2, 1, 0, hp_random);
    OL_CHECK(exceeded_poison_cap.has_value());
    OL_CHECK(target.poison == 99);
    OL_CHECK(exceeded_poison_cap->poison_overflow_damage == 2);
    OL_CHECK(target.hp == 68);
    OL_CHECK(target.hurt == 1);

    reset_hp_edge_case();
    setup.combatants()[0U].reward_experience =
        std::numeric_limits<std::int16_t>::max();
    hp_random.seed(1U);
    const auto wrapped_counter = setup.apply_hp_damage(0U, 1U, 2, 1, 0, hp_random);
    OL_CHECK(wrapped_counter.has_value());
    OL_CHECK(setup.combatants()[0U].reward_experience == 32773);

    actor.set_word(openlegend::model::role_word::magic_level_begin + 2U, 200);
    actor.set_word(openlegend::model::role_word::mp, 10);
    actor.set_word(openlegend::model::role_word::maximum_mp, 20);
    target.set_word(openlegend::model::role_word::mp, 50);
    openlegend::random::LegacyRandom mp_random{1U};
    const auto drained = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(drained == 15);
    OL_CHECK(mp_random.state() == 4'182'499'122U);
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 23);
    OL_CHECK(actor.word(openlegend::model::role_word::maximum_mp) == 23);
    OL_CHECK(target.word(openlegend::model::role_word::mp) == 35);

    const auto reset_mp_case = [&] {
        actor.set_word(openlegend::model::role_word::magic_id_begin + 2U, 5);
        actor.set_word(openlegend::model::role_word::magic_level_begin + 2U, 200);
        actor.set_word(openlegend::model::role_word::mp, 10);
        actor.set_word(openlegend::model::role_word::maximum_mp, 20);
        target.set_word(openlegend::model::role_word::mp, 50);
        target.maximum_mp = 50;
        magic.set_word(openlegend::model::magic_word::add_mp_begin + 2U, 20);
        magic.set_word(openlegend::model::magic_word::hurt_mp_begin + 2U, 15);
        mp_random.seed(1U);
    };

    reset_mp_case();
    magic.set_word(openlegend::model::magic_word::add_mp_begin + 2U, 0);
    const auto zero_add_mp = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(zero_add_mp == 14);
    OL_CHECK(mp_random.state() == 3'295'386'429U);
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 11);
    OL_CHECK(actor.word(openlegend::model::role_word::maximum_mp) == 20);
    OL_CHECK(target.word(openlegend::model::role_word::mp) == 36);

    reset_mp_case();
    magic.set_word(openlegend::model::magic_word::add_mp_begin + 2U, 3);
    const auto bound_one_add_mp = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(bound_one_add_mp == 14);
    OL_CHECK(mp_random.state() == 3'295'386'429U);
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 14);
    OL_CHECK(actor.word(openlegend::model::role_word::maximum_mp) == 20);

    reset_mp_case();
    magic.set_word(openlegend::model::magic_word::add_mp_begin + 2U, 4);
    const auto bound_two_add_mp = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(bound_two_add_mp == 15);
    OL_CHECK(mp_random.state() == 4'182'499'122U);
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 15);
    OL_CHECK(actor.word(openlegend::model::role_word::maximum_mp) == 21);
    OL_CHECK(target.word(openlegend::model::role_word::mp) == 35);

    reset_mp_case();
    magic.set_word(openlegend::model::magic_word::add_mp_begin + 2U, -3);
    const auto negative_add_mp = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(negative_add_mp == 14);
    OL_CHECK(mp_random.state() == 3'295'386'429U);
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 8);
    OL_CHECK(actor.word(openlegend::model::role_word::maximum_mp) == 20);

    reset_mp_case();
    actor.set_word(openlegend::model::role_word::maximum_mp, 998);
    const auto maximum_mp_cap = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(maximum_mp_cap == 15);
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 31);
    OL_CHECK(actor.word(openlegend::model::role_word::maximum_mp) == 1001);

    reset_mp_case();
    actor.set_word(openlegend::model::role_word::mp, std::numeric_limits<std::int16_t>::max());
    actor.set_word(openlegend::model::role_word::maximum_mp, 998);
    magic.set_word(openlegend::model::magic_word::add_mp_begin + 2U, 1);
    const auto current_mp_wrap = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(current_mp_wrap == 14);
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 998);
    OL_CHECK(actor.word(openlegend::model::role_word::maximum_mp) == 998);

    reset_mp_case();
    actor.set_word(
        openlegend::model::role_word::maximum_mp,
        std::numeric_limits<std::int16_t>::max());
    const auto maximum_mp_wrap = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(maximum_mp_wrap == 15);
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 31);
    OL_CHECK(actor.word(openlegend::model::role_word::maximum_mp) == 32770);

    reset_mp_case();
    target.set_word(openlegend::model::role_word::mp, 15);
    const auto exact_zero_mp = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(exact_zero_mp == 15);
    OL_CHECK(target.word(openlegend::model::role_word::mp) == 0);

    reset_mp_case();
    target.set_word(openlegend::model::role_word::mp, 14);
    const auto under_zero_mp = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(under_zero_mp == 14);
    OL_CHECK(target.word(openlegend::model::role_word::mp) == 0);

    reset_mp_case();
    mp_random.seed(2U);
    const auto target_variance = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(target_variance == 16);
    OL_CHECK(mp_random.state() == 3'840'747'375U);
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 29);
    OL_CHECK(actor.word(openlegend::model::role_word::maximum_mp) == 29);
    OL_CHECK(target.word(openlegend::model::role_word::mp) == 34);

    reset_mp_case();
    magic.set_word(openlegend::model::magic_word::add_mp_begin + 2U, 0);
    magic.set_word(openlegend::model::magic_word::hurt_mp_begin + 2U, -1);
    target.set_word(
        openlegend::model::role_word::mp,
        std::numeric_limits<std::int16_t>::max());
    target.maximum_mp = 40'000;
    const auto positive_target_wrap = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(positive_target_wrap == -2);
    OL_CHECK(target.word(openlegend::model::role_word::mp) == 32769);

    reset_mp_case();
    magic.set_word(openlegend::model::magic_word::add_mp_begin + 2U, 0);
    magic.set_word(openlegend::model::magic_word::hurt_mp_begin + 2U, 1);
    target.set_word(
        openlegend::model::role_word::mp,
        std::numeric_limits<std::int16_t>::min());
    const auto negative_target_wrap = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(negative_target_wrap == std::numeric_limits<std::int16_t>::min());
    OL_CHECK(target.word(openlegend::model::role_word::mp) == 0);

    reset_mp_case();
    const auto target_role_before = setup.combatants()[1U].words[combatant_word::role_id];
    setup.combatants()[1U].words[combatant_word::role_id] =
        setup.combatants()[0U].words[combatant_word::role_id];
    const auto aliased_role = setup.apply_mp_damage(0U, 1U, 2, mp_random);
    OL_CHECK(aliased_role == 2);
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 8);
    OL_CHECK(actor.word(openlegend::model::role_word::maximum_mp) == 23);
    setup.combatants()[1U].words[combatant_word::role_id] = target_role_before;

    reset_mp_case();
    const auto invalid_mp_state = mp_random.state();
    OL_CHECK(!setup.apply_mp_damage(99U, 1U, 2, mp_random).has_value());
    OL_CHECK(!setup.apply_mp_damage(0U, 99U, 2, mp_random).has_value());
    OL_CHECK(!setup.apply_mp_damage(0U, 1U, 10, mp_random).has_value());
    OL_CHECK(mp_random.state() == invalid_mp_state);

    const auto invalid_state = hp_random.state();
    OL_CHECK(!setup.apply_hp_damage(99U, 1U, 2, 1, 0, hp_random).has_value());
    OL_CHECK(!setup.apply_hp_damage(0U, 99U, 2, 1, 0, hp_random).has_value());
    OL_CHECK(!setup.apply_hp_damage(0U, 1U, 10, 1, 0, hp_random).has_value());
    OL_CHECK(hp_random.state() == invalid_state);
}

void run_attack_area_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    auto& actor = ranger.roles[1U];
    auto& target = ranger.roles[3U];
    actor.set_word(openlegend::model::role_word::magic_id_begin + 2U, 5);
    actor.set_word(openlegend::model::role_word::magic_level_begin + 2U, 200);
    actor.set_word(openlegend::model::role_word::mp, 10);
    actor.set_word(openlegend::model::role_word::maximum_mp, 20);
    actor.set_word(openlegend::model::role_word::attack, 30);
    actor.set_word(openlegend::model::role_word::physical_power, 10);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::mp, 50);
    target.maximum_hp = 100;
    target.maximum_mp = 50;
    target.set_word(openlegend::model::role_word::defence, 5);
    target.set_word(openlegend::model::role_word::hurt, 0);
    target.set_word(openlegend::model::role_word::anti_poison, 100);
    auto& magic = ranger.magics[5U];
    magic.set_word(openlegend::model::magic_word::need_mp, 4);
    magic.set_word(openlegend::model::magic_word::attack_begin + 2U, 30);
    magic.set_word(openlegend::model::magic_word::select_distance_begin + 2U, 2);
    magic.set_word(openlegend::model::magic_word::attack_distance_begin + 2U, 1);
    magic.set_word(openlegend::model::magic_word::hurt_type, 0);
    magic.set_word(openlegend::model::magic_word::attack_area_type, 0);
    magic.set_word(openlegend::model::magic_word::add_mp_begin + 2U, 20);
    magic.set_word(openlegend::model::magic_word::hurt_mp_begin + 2U, 15);

    BattleData data{data_root, 4};
    std::int64_t legacy_hp_cost_scale = 0;
    BattleSetup setup{data, ranger, &legacy_hp_cost_scale};
    OL_CHECK(setup.valid());
    data.occupancy()[25U * 64U + 25U] = 0;
    setup.clear_attack_effects();
    openlegend::random::LegacyRandom random{1U};
    const auto square = setup.apply_attack_area(0U, 2, BattlePathCoord{26, 26}, 0, random);
    OL_CHECK(square.has_value());
    OL_CHECK(square->hit_count == 1);
    OL_CHECK(square->effect_kind == 1);
    OL_CHECK(std::ranges::count(setup.attack_effects(), static_cast<std::int16_t>(1)) == 8);
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0xe5f47b0a810ce2bdULL);
    OL_CHECK(setup.attack_effects()[25U * 64U + 25U] == 0);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 3);
    OL_CHECK(setup.combatants()[1U].damage_value == 29);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 71);
    OL_CHECK(target.word(openlegend::model::role_word::hurt) == 9);
    OL_CHECK(setup.last_hp_cost_scale() == 3);
    OL_CHECK(legacy_hp_cost_scale == 3);
    OL_CHECK(random.state() == 2'524'885'223U);

    magic.set_word(openlegend::model::magic_word::attack_area_type, 2);
    magic.set_word(openlegend::model::magic_word::hurt_type, 1);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::hurt, 0);
    setup.combatants()[0U].words[combatant_word::initial_mode] = 2;
    setup.combatants()[0U].reward_experience = 0;
    data.occupancy()[25U * 64U + 26U] = 0;
    setup.clear_attack_effects();
    random.seed(1U);
    const auto cross = setup.apply_attack_area(0U, 2, BattlePathCoord{0, 0}, 0, random);
    OL_CHECK(cross.has_value());
    OL_CHECK(cross->hit_count == 1);
    OL_CHECK(cross->effect_kind == 1);
    OL_CHECK(std::ranges::count(setup.attack_effects(), static_cast<std::int16_t>(1)) == 7);
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0x3144c415023d9464ULL);
    OL_CHECK(setup.attack_effects()[25U * 64U + 26U] == 0);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 2);
    OL_CHECK(setup.combatants()[1U].damage_value == 29);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 71);
    OL_CHECK(target.word(openlegend::model::role_word::mp) == 50);
    OL_CHECK(random.state() == 2'524'885'223U);

    magic.set_word(openlegend::model::magic_word::attack_area_type, 3);
    magic.set_word(openlegend::model::magic_word::attack_distance_begin + 2U, 0);
    actor.set_word(openlegend::model::role_word::mp, 10);
    actor.set_word(openlegend::model::role_word::maximum_mp, 20);
    target.set_word(openlegend::model::role_word::mp, 50);
    setup.clear_attack_effects();
    random.seed(1U);
    const auto mp_square = setup.apply_attack_area(0U, 2, BattlePathCoord{26, 26}, 0, random);
    OL_CHECK(mp_square.has_value());
    OL_CHECK(mp_square->hit_count == 1);
    OL_CHECK(mp_square->effect_kind == 3);
    OL_CHECK(std::ranges::count(setup.attack_effects(), static_cast<std::int16_t>(1)) == 1);
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0xab559939923b4f74ULL);
    OL_CHECK(setup.combatants()[1U].damage_value == 15);
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 23);
    OL_CHECK(actor.word(openlegend::model::role_word::maximum_mp) == 23);
    OL_CHECK(target.word(openlegend::model::role_word::mp) == 35);
    OL_CHECK(setup.last_hp_cost_scale() == 3);
    OL_CHECK(legacy_hp_cost_scale == 3);
    OL_CHECK(random.state() == 4'182'499'122U);

    magic.set_word(openlegend::model::magic_word::attack_area_type, 1);
    magic.set_word(openlegend::model::magic_word::select_distance_begin + 2U, 2);
    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::hurt, 0);
    setup.combatants()[0U].words[combatant_word::initial_mode] = 1;
    setup.combatants()[0U].reward_experience = 0;
    data.occupancy()[25U * 64U + 26U] = -1;
    setup.clear_attack_effects();
    random.seed(1U);
    const auto line = setup.apply_line_attack_area(0U, 2, 3, 0, random);
    OL_CHECK(line.has_value());
    OL_CHECK(line->hit_count == 1);
    OL_CHECK(line->effect_kind == 1);
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0xae7c1e4e161ac125ULL);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 1);
    OL_CHECK(setup.combatants()[1U].damage_value == 29);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 71);
    OL_CHECK(target.word(openlegend::model::role_word::mp) == 35);
    OL_CHECK(random.state() == 2'524'885'223U);

    target.set_word(openlegend::model::role_word::hp, 100);
    target.set_word(openlegend::model::role_word::hurt, 0);
    setup.combatants()[0U].reward_experience = 0;
    data.occupancy()[25U * 64U + 26U] = 0;
    setup.clear_attack_effects();
    random.seed(1U);
    const auto friend_skipped = setup.apply_line_attack_area(0U, 2, 3, 0, random);
    OL_CHECK(friend_skipped.has_value());
    OL_CHECK(friend_skipped->hit_count == 1);
    OL_CHECK(friend_skipped->effect_kind == 1);
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0xab559939923b4f74ULL);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == 71);
    OL_CHECK(random.state() == 2'524'885'223U);

    setup.clear_attack_effects();
    random.seed(1U);
    const auto invalid_direction = setup.apply_line_attack_area(0U, 2, 4, 0, random);
    OL_CHECK(invalid_direction.has_value());
    OL_CHECK(invalid_direction->hit_count == 0);
    OL_CHECK(!invalid_direction->effect_kind.has_value());
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0xb9d103fd6854a325ULL);
    OL_CHECK(random.state() == 1U);

    const auto hp_before_invalid_range = target.word(openlegend::model::role_word::hp);
    magic.set_word(
        openlegend::model::magic_word::select_distance_begin + 2U,
        std::numeric_limits<std::int16_t>::max());
    setup.clear_attack_effects();
    random.seed(1U);
    const auto nonterminating_range =
        setup.apply_line_attack_area(0U, 2, 3, 0, random);
    OL_CHECK(nonterminating_range.has_value());
    OL_CHECK(nonterminating_range->hit_count == 0);
    OL_CHECK(!nonterminating_range->effect_kind.has_value());
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0xb9d103fd6854a325ULL);
    OL_CHECK(target.word(openlegend::model::role_word::hp) == hp_before_invalid_range);
    OL_CHECK(random.state() == 1U);

    magic.set_word(openlegend::model::magic_word::select_distance_begin + 2U, 0);
    const auto zero_range = setup.apply_line_attack_area(0U, 2, 3, 0, random);
    OL_CHECK(zero_range.has_value());
    OL_CHECK(zero_range->hit_count == 0);
    OL_CHECK(!zero_range->effect_kind.has_value());
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0xb9d103fd6854a325ULL);
    OL_CHECK(random.state() == 1U);

    constexpr std::array<BattlePathCoord, 4> line_directions{{
        {0, -1},
        {1, 0},
        {-1, 0},
        {0, 1},
    }};
    constexpr std::array<std::uint64_t, 4> line_effect_hashes{
        0x0c51a09fb032df25ULL,
        0x80f86a7090dd8f15ULL,
        0x53328f08db3e6d15ULL,
        0xdd9b44614652df25ULL,
    };
    setup.combatants()[0U].words[combatant_word::x] = 10;
    setup.combatants()[0U].words[combatant_word::y] = 10;
    setup.combatants()[0U].words[combatant_word::initial_mode] = 7;
    magic.set_word(openlegend::model::magic_word::select_distance_begin + 2U, 3);
    for (std::size_t direction = 0U; direction < line_directions.size(); ++direction) {
        const auto delta = line_directions[direction];
        for (std::int32_t distance = 1; distance <= 3; ++distance) {
            const auto x = 10 + distance * delta.x;
            const auto y = 10 + distance * delta.y;
            data.occupancy()[static_cast<std::size_t>(y) * 64U +
                             static_cast<std::size_t>(x)] =
                distance == 1 ? -1 : (distance == 2 ? 0 : 1);
        }
        target.set_word(openlegend::model::role_word::hp, 100);
        target.set_word(openlegend::model::role_word::hurt, 0);
        setup.combatants()[0U].reward_experience = 0;
        setup.clear_attack_effects();
        random.seed(1U);
        const auto directional = setup.apply_line_attack_area(
            0U, 2, static_cast<std::int16_t>(direction), 0, random);
        OL_CHECK(directional.has_value());
        OL_CHECK(directional->hit_count == 1);
        OL_CHECK(directional->effect_kind == 1);
        OL_CHECK(std::ranges::count(
                     setup.attack_effects(), static_cast<std::int16_t>(1)) == 2);
        OL_CHECK(fnv1a_words(setup.attack_effects()) == line_effect_hashes[direction]);
        OL_CHECK(setup.combatants()[0U].words[combatant_word::initial_mode] == 7);
        OL_CHECK(setup.combatants()[1U].damage_value > 0);
        OL_CHECK(random.state() != 1U);
    }

    setup.combatants()[0U].words[combatant_word::x] = -2;
    setup.combatants()[0U].words[combatant_word::y] = 10;
    data.occupancy()[10U * 64U] = -1;
    data.occupancy()[10U * 64U + 1U] = -1;
    setup.clear_attack_effects();
    random.seed(1U);
    const auto continues_after_out_of_bounds =
        setup.apply_line_attack_area(0U, 2, 1, 0, random);
    OL_CHECK(continues_after_out_of_bounds.has_value());
    OL_CHECK(continues_after_out_of_bounds->hit_count == 0);
    OL_CHECK(!continues_after_out_of_bounds->effect_kind.has_value());
    OL_CHECK(fnv1a_words(setup.attack_effects()) == 0x32329c4e241f2c3dULL);
    OL_CHECK(random.state() == 1U);

    setup.combatants()[0U].words[combatant_word::x] = 10;
    data.occupancy()[10U * 64U + 11U] = 1;
    setup.combatants()[1U].words[combatant_word::occupancy_hidden] = 1;
    target.set_word(openlegend::model::role_word::hp, 0);
    target.set_word(openlegend::model::role_word::hurt, 0);
    magic.set_word(openlegend::model::magic_word::select_distance_begin + 2U, 1);
    setup.clear_attack_effects();
    random.seed(1U);
    const auto hidden_dead = setup.apply_line_attack_area(0U, 2, 1, 0, random);
    OL_CHECK(hidden_dead.has_value());
    OL_CHECK(hidden_dead->hit_count == 1);
    OL_CHECK(hidden_dead->effect_kind == 1);
    OL_CHECK(setup.attack_effects()[10U * 64U + 11U] == 1);
    OL_CHECK(setup.combatants()[1U].damage_value > 0);
    OL_CHECK(random.state() != 1U);

    setup.combatants()[1U].words[combatant_word::occupancy_hidden] = 0;
    target.set_word(openlegend::model::role_word::hp, 1'000);
    target.set_word(openlegend::model::role_word::hurt, 0);
    data.occupancy()[10U * 64U + 11U] = 1;
    data.occupancy()[10U * 64U + 12U] = -1;
    data.occupancy()[10U * 64U + 13U] = 1;
    magic.set_word(openlegend::model::magic_word::select_distance_begin + 2U, 3);
    setup.clear_attack_effects();
    random.seed(1U);
    const auto enemies_do_not_stop =
        setup.apply_line_attack_area(0U, 2, 1, 0, random);
    OL_CHECK(enemies_do_not_stop.has_value());
    OL_CHECK(enemies_do_not_stop->hit_count == 2);
    OL_CHECK(enemies_do_not_stop->effect_kind == 1);
    OL_CHECK(std::ranges::count(
                 setup.attack_effects(), static_cast<std::int16_t>(1)) == 3);
    OL_CHECK(target.word(openlegend::model::role_word::hp) < 1'000);
    OL_CHECK(random.state() != 1U);

    setup.combatants()[0U].words[combatant_word::x] = 26;
    setup.combatants()[0U].words[combatant_word::y] = 24;
    magic.set_word(openlegend::model::magic_word::select_distance_begin + 2U, 2);
    actor.set_word(openlegend::model::role_word::mp, 20);
    BattleData continued_data{data_root, 4};
    BattleSetup continued{continued_data, ranger, &legacy_hp_cost_scale};
    OL_CHECK(continued.valid());
    OL_CHECK(continued.last_hp_cost_scale() == 3);
    OL_CHECK(!continued.commit_attack_iteration(0U, 2, random));
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 20);
    OL_CHECK(continued.commit_attack_mp_cost(
        0U, 2, continued.last_hp_cost_scale()));
    OL_CHECK(actor.word(openlegend::model::role_word::mp) == 16);
    OL_CHECK(legacy_hp_cost_scale == 3);
}

void run_party_selection_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    ranger.header.set_inventory(155U, openlegend::model::ItemId{0}, 0);
    BattleData data{data_root, 0};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    OL_CHECK(setup.waiting_for_party_selection());
    OL_CHECK(setup.party_prefix_length() == 3U);
    OL_CHECK(setup.combatant_count() == 1);
    OL_CHECK(setup.selection_states()[0U] == 2);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::role_id] == 0);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::sprite] == 5110);
    OL_CHECK(setup.combatants()[1U].words[combatant_word::sprite] == 5106);
    OL_CHECK(setup.apply(PartySelectionAction::activate) == PartySelectionResult::changed);
    OL_CHECK(setup.selection_states()[0U] == 2);

    OL_CHECK(setup.apply(PartySelectionAction::previous) == PartySelectionResult::changed);
    OL_CHECK(setup.cursor() == 3U);
    OL_CHECK(setup.apply(PartySelectionAction::next) == PartySelectionResult::changed);
    OL_CHECK(setup.cursor() == 0U);
    OL_CHECK(setup.apply(PartySelectionAction::next) == PartySelectionResult::changed);
    OL_CHECK(setup.apply(PartySelectionAction::activate) == PartySelectionResult::changed);
    OL_CHECK(setup.selection_states()[1U] == 1);
    OL_CHECK(setup.apply(PartySelectionAction::next) == PartySelectionResult::changed);
    OL_CHECK(setup.apply(PartySelectionAction::activate) == PartySelectionResult::changed);
    OL_CHECK(setup.selection_states()[2U] == 1);
    OL_CHECK(setup.apply(PartySelectionAction::next) == PartySelectionResult::changed);
    OL_CHECK(setup.apply(PartySelectionAction::activate) == PartySelectionResult::complete);

    OL_CHECK(!setup.waiting_for_party_selection());
    OL_CHECK(setup.combatant_count() == 4);
    OL_CHECK(setup.combatants()[1U].words[combatant_word::role_id] == 2);
    OL_CHECK(setup.combatants()[1U].words[combatant_word::x] == 36);
    OL_CHECK(setup.combatants()[1U].words[combatant_word::y] == 17);
    OL_CHECK(setup.combatants()[1U].words[combatant_word::sprite] == 5126);
    OL_CHECK(setup.combatants()[2U].words[combatant_word::role_id] == 3);
    OL_CHECK(setup.combatants()[2U].words[combatant_word::x] == 35);
    OL_CHECK(setup.combatants()[2U].words[combatant_word::y] == 20);
    OL_CHECK(setup.combatants()[3U].words[combatant_word::role_id] == 1);
    OL_CHECK(setup.combatants()[3U].words[combatant_word::sprite] == 5116);
    OL_CHECK(data.occupancy()[20U * 64U + 32U] == 0);
    OL_CHECK(data.occupancy()[17U * 64U + 36U] == 1);
    OL_CHECK(data.occupancy()[20U * 64U + 35U] == 2);
    OL_CHECK(data.occupancy()[23U * 64U + 21U] == 3);

    auto aliased_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    aliased_ranger.header.set_inventory(
        155U, openlegend::model::ItemId{7}, static_cast<std::int16_t>(1));
    BattleData aliased_data{data_root, 0};
    BattleSetup aliased_setup{aliased_data, aliased_ranger};
    OL_CHECK(aliased_setup.valid());
    OL_CHECK(aliased_setup.combatant_count() == 1);
    OL_CHECK(aliased_setup.combatants()[1U].words[combatant_word::role_id] == -1);
    OL_CHECK(aliased_setup.combatants()[1U].words[combatant_word::initial_mode] == 0);
    OL_CHECK(aliased_setup.combatants()[1U].words[combatant_word::sprite] == 5162);

    auto stock_alias_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    stock_alias_ranger.header.set_inventory(
        155U, openlegend::model::ItemId{-1}, static_cast<std::int16_t>(0));
    BattleData stock_alias_data{data_root, 0};
    BattleSetup stock_alias_setup{stock_alias_data, stock_alias_ranger};
    OL_CHECK(stock_alias_setup.valid());
    OL_CHECK(stock_alias_setup.combatants()[1U].words[combatant_word::sprite] == 5098);

    auto boundary_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    boundary_ranger.roles[1U].set_word(
        openlegend::model::role_word::head_id,
        std::numeric_limits<std::int16_t>::max());
    boundary_ranger.roles[3U].set_word(
        openlegend::model::role_word::head_id,
        std::numeric_limits<std::int16_t>::min());
    BattleData boundary_data{data_root, 4};
    BattleSetup boundary_setup{boundary_data, boundary_ranger};
    OL_CHECK(boundary_setup.valid());
    OL_CHECK(boundary_setup.combatants()[0U].words[combatant_word::sprite] == 5102);
    OL_CHECK(boundary_setup.combatants()[1U].words[combatant_word::sprite] == 5108);
}

void run_fixed_and_duplicate_tests(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    BattleData fixed_data{data_root, 4};
    BattleSetup fixed{fixed_data, ranger};
    OL_CHECK(fixed.valid());
    OL_CHECK(!fixed.waiting_for_party_selection());
    OL_CHECK(fixed.combatant_count() == 2);
    OL_CHECK(fixed.combatants()[0U].words[combatant_word::role_id] == 1);
    OL_CHECK(fixed.combatants()[0U].words[combatant_word::side] == 0);
    OL_CHECK(fixed.combatants()[0U].words[combatant_word::initial_mode] == 2);
    OL_CHECK(fixed.combatants()[1U].words[combatant_word::role_id] == 3);
    OL_CHECK(fixed.combatants()[1U].words[combatant_word::side] == 1);
    OL_CHECK(fixed_data.occupancy()[24U * 64U + 26U] == 0);
    OL_CHECK(fixed_data.occupancy()[26U * 64U + 26U] == 1);

    BattleData duplicate_data{data_root, 93};
    auto single_ranger = make_ranger({0, -1, -1, -1, -1, -1});
    BattleSetup duplicate{duplicate_data, single_ranger};
    OL_CHECK(duplicate.valid());
    OL_CHECK(duplicate.waiting_for_party_selection());
    OL_CHECK(duplicate.apply(PartySelectionAction::next) == PartySelectionResult::changed);
    OL_CHECK(duplicate.apply(PartySelectionAction::activate) == PartySelectionResult::complete);
    OL_CHECK(duplicate.combatant_count() == 17);
    OL_CHECK(duplicate.combatants()[9U].words[combatant_word::role_id] == 286);
    OL_CHECK(duplicate.combatants()[11U].words[combatant_word::role_id] == 288);
    OL_CHECK(duplicate_data.occupancy()[34U * 64U + 13U] == 11);
}

void run_initial_presentation_order_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = std::make_unique<openlegend::model::RuntimeRangerState>();
    initialize_ranger(*ranger, {0, 2, 3, -1, -1, -1});
    ranger->roles[1U].set_word(openlegend::model::role_word::speed, 1);
    ranger->roles[3U].set_word(openlegend::model::role_word::speed, 30'000);
    for (const auto role_id : {1U, 3U}) {
        for (std::size_t equipment = 0U;
             equipment < openlegend::model::role_word::equipment_count;
             ++equipment) {
            ranger->roles[role_id].set_word(
                openlegend::model::role_word::equipment_begin + equipment, -1);
        }
    }
    openlegend::random::LegacyRandom random{1U};
    BattleRenderState inherited_state{};
    inherited_state.view_x = 17;
    inherited_state.view_y = 19;
    inherited_state.primary_cursor = {7, 8};
    inherited_state.secondary_cursor = {-1, -2};
    inherited_state.path_limit = -5; // Disabled range; no path-map fixture is needed.
    inherited_state.effect_frame_offset = 6;
    inherited_state.effect_id = kBattleEffectPointerBase;
    inherited_state.effect_visible = true;
    inherited_state.highlight_mode = 3;
    auto session = std::make_unique<BattleSession>(
        data_root, *ranger, random, 4, false, inherited_state);
    OL_CHECK(session->valid());
    OL_CHECK(session->view_x() == 17);
    OL_CHECK(session->view_y() == 19);
    OL_CHECK(session->setup().combatant_count() == 2);
    OL_CHECK(session->setup().combatants()[0U].words[combatant_word::role_id] == 1);

    finish_battle_entry_fade(*session);
    OL_CHECK(session->setup().combatants()[0U].words[combatant_word::role_id] == 3);
    const auto& first = session->setup().combatants()[0U].words;
    OL_CHECK(session->view_x() ==
             std::clamp(static_cast<int>(first[combatant_word::x]) - 11, 0, 32));
    OL_CHECK(session->view_y() ==
             std::clamp(static_cast<int>(first[combatant_word::y]) - 11, 0, 32));
    OL_CHECK((session->render_state().secondary_cursor == BattlePathCoord{
        first[combatant_word::x], first[combatant_word::y]}));

    auto framebuffer = std::make_unique<openlegend::render::IndexedFramebuffer>();
    OL_CHECK(session->render(*framebuffer));
    OL_CHECK(session->rgba_fade_alpha() == std::uint8_t{255U});
    OL_CHECK(session->setup().combatants()[0U].words[combatant_word::role_id] == 3);
    session->finish_presented_tick(10U);
    OL_CHECK(session->phase() == BattleSessionPhase::initial_fade);
    for (std::size_t frame = 0U; frame < session->fade_frame_count(); ++frame) {
        OL_CHECK(session->render(*framebuffer));
        session->finish_presented_tick(10U);
    }
    OL_CHECK(session->phase() == BattleSessionPhase::round_start);
    session->advance(11U);
    OL_CHECK(session->phase() == BattleSessionPhase::actor_present);
    OL_CHECK(session->render_state().path_limit == -5);
    OL_CHECK(session->render_state().effect_frame_offset == 0);
    OL_CHECK(!session->render_state().effect_visible);
    OL_CHECK(session->render_state().highlight_mode == 0);
    OL_CHECK((session->render_state().primary_cursor == BattlePathCoord{7, 8}));
    OL_CHECK((session->render_state().secondary_cursor == BattlePathCoord{
        first[combatant_word::x], first[combatant_word::y]}));
}

void run_turn_order_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    ranger.roles[1U].set_word(openlegend::model::role_word::speed, 10);
    ranger.roles[1U].set_word(openlegend::model::role_word::equipment_begin, 5);
    ranger.items[5U].set_word(openlegend::model::item_word::add_speed, 30);
    ranger.roles[3U].set_word(openlegend::model::role_word::speed, 40);
    BattleData data{data_root, 4};
    BattleSetup setup{data, ranger};
    OL_CHECK(setup.valid());
    OL_CHECK(setup.sort_by_effective_speed());
    OL_CHECK(setup.combatants()[0U].words[combatant_word::role_id] == 1);
    OL_CHECK(setup.combatants()[1U].words[combatant_word::role_id] == 3);

    ranger.roles[3U].set_word(openlegend::model::role_word::speed, 41);
    OL_CHECK(setup.sort_by_effective_speed());
    OL_CHECK(setup.combatants()[0U].words[combatant_word::role_id] == 3);
    OL_CHECK(setup.combatants()[1U].words[combatant_word::role_id] == 1);
    OL_CHECK(data.occupancy()[26U * 64U + 26U] == 0);
    OL_CHECK(data.occupancy()[24U * 64U + 26U] == 1);

    setup.combatants()[0U].words[combatant_word::occupancy_hidden] = 1;
    ranger.roles[1U].set_word(openlegend::model::role_word::speed, 20);
    ranger.roles[1U].set_word(openlegend::model::role_word::hurt, 40);
    ranger.roles[3U].set_word(openlegend::model::role_word::hurt, 200);
    OL_CHECK(setup.sort_by_effective_speed());
    OL_CHECK(setup.prepare_round());
    OL_CHECK(setup.combatants()[0U].words[combatant_word::role_id] == 1);
    OL_CHECK(setup.combatants()[0U].round_value == 2);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::sprite] == 5118);
    OL_CHECK(setup.combatants()[1U].words[combatant_word::role_id] == 3);
    OL_CHECK(setup.combatants()[1U].round_value == 0);
    OL_CHECK(setup.combatants()[1U].words[combatant_word::sprite] == 5132);
    OL_CHECK(data.occupancy()[24U * 64U + 26U] == 0);
    OL_CHECK(data.occupancy()[26U * 64U + 26U] == -1);

    ranger.roles[3U].set_word(openlegend::model::role_word::speed, 100);
    OL_CHECK(setup.prepare_round());
    OL_CHECK(setup.combatants()[0U].words[combatant_word::role_id] == 1);
    OL_CHECK(setup.combatants()[1U].round_value == 1);
    setup.combatants()[1U].words[combatant_word::y] = 24;
    for (const auto word : {combatant_word::action_done, combatant_word::ai_action,
                            combatant_word::ai_target, combatant_word::ai_poison_target}) {
        setup.combatants()[0U].words[word] = static_cast<std::int16_t>(100U + word);
        setup.combatants()[1U].words[word] = static_cast<std::int16_t>(200U + word);
    }
    setup.combatants()[0U].round_value = 5'000'000'001;
    setup.combatants()[1U].round_value = 6'000'000'002;
    setup.combatants()[0U].reward_experience = 5'000'000'113;
    setup.combatants()[1U].reward_experience = 6'000'000'213;
    setup.combatants()[0U].damage_value = 5'000'000'109;
    setup.combatants()[1U].damage_value = -6'000'000'209;
    setup.combatants()[0U].words[combatant_word::sprite] = -123;
    setup.combatants()[1U].words[combatant_word::sprite] = -456;
    const auto before_first = setup.combatants()[0U].words;
    const auto before_second = setup.combatants()[1U].words;
    OL_CHECK(setup.sort_by_effective_speed());
    for (std::size_t word = 0U; word < kBattleCombatantWords; ++word) {
        if (word != combatant_word::sprite) {
            OL_CHECK(setup.combatants()[0U].words[word] == before_second[word]);
            OL_CHECK(setup.combatants()[1U].words[word] == before_first[word]);
        }
    }
    OL_CHECK(setup.combatants()[0U].round_value == 6'000'000'002);
    OL_CHECK(setup.combatants()[1U].round_value == 5'000'000'001);
    OL_CHECK(setup.combatants()[0U].reward_experience == 6'000'000'213);
    OL_CHECK(setup.combatants()[1U].reward_experience == 5'000'000'113);
    OL_CHECK(setup.combatants()[0U].damage_value == -6'000'000'209);
    OL_CHECK(setup.combatants()[1U].damage_value == 5'000'000'109);
    OL_CHECK(setup.combatants()[0U].words[combatant_word::sprite] == 5132);
    OL_CHECK(setup.combatants()[1U].words[combatant_word::sprite] == 5118);
    OL_CHECK(data.occupancy()[24U * 64U + 26U] == 1);
    ranger.roles[1U].set_word(openlegend::model::role_word::speed, 200);
    OL_CHECK(setup.sort_by_effective_speed());
    OL_CHECK(data.occupancy()[24U * 64U + 26U] == -1);
    ranger.roles[1U].set_word(openlegend::model::role_word::speed, 100);
    ranger.items[5U].set_word(openlegend::model::item_word::add_speed, 32760);
    OL_CHECK(setup.sort_by_effective_speed());
    OL_CHECK(setup.combatants()[0U].words[combatant_word::role_id] == 1);
    OL_CHECK(setup.prepare_round());
    OL_CHECK(setup.combatants()[0U].round_value == 2189);
    OL_CHECK(setup.combatants()[1U].round_value == 1);

    auto hidden_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    openlegend::random::LegacyRandom hidden_random{1U};
    BattleSession hidden_session{data_root, hidden_ranger, hidden_random, 51, false};
    OL_CHECK(hidden_session.valid());
    OL_CHECK(hidden_session.setup().combatant_count() >= 3);
    for (const auto& combatant : hidden_session.setup().combatants().first(
             static_cast<std::size_t>(hidden_session.setup().combatant_count()))) {
        const auto role_id = static_cast<std::size_t>(
            combatant.words[combatant_word::role_id]);
        auto& role = hidden_ranger.roles[role_id];
        role.set_word(openlegend::model::role_word::hp, 100);
        role.set_word(openlegend::model::role_word::speed, 0);
        for (std::size_t equipment = 0U;
             equipment < openlegend::model::role_word::equipment_count;
             ++equipment) {
            role.set_word(
                openlegend::model::role_word::equipment_begin + equipment, -1);
        }
    }
    const std::array stable_role_ids{
        hidden_session.setup().combatants()[0U].words[combatant_word::role_id],
        hidden_session.setup().combatants()[1U].words[combatant_word::role_id],
        hidden_session.setup().combatants()[2U].words[combatant_word::role_id],
    };
    hidden_ranger.roles[static_cast<std::size_t>(stable_role_ids[0U])].set_word(
        openlegend::model::role_word::speed, 10);
    hidden_ranger.roles[static_cast<std::size_t>(stable_role_ids[1U])].set_word(
        openlegend::model::role_word::speed, 10);
    hidden_ranger.roles[static_cast<std::size_t>(stable_role_ids[2U])].set_word(
        openlegend::model::role_word::speed, 20);
    OL_CHECK(hidden_session.setup().sort_by_effective_speed());
    OL_CHECK(hidden_session.setup().combatants()[0U].words[combatant_word::role_id] ==
             stable_role_ids[2U]);
    // Equal speeds are not swapped directly, but a faster later slot exchanges
    // with the first slot, reversing these equal-speed actors indirectly.
    OL_CHECK(hidden_session.setup().combatants()[1U].words[combatant_word::role_id] ==
             stable_role_ids[1U]);
    OL_CHECK(hidden_session.setup().combatants()[2U].words[combatant_word::role_id] ==
             stable_role_ids[0U]);
    const auto hidden_role_id = static_cast<std::size_t>(
        hidden_session.setup().combatants()[1U].words[combatant_word::role_id]);
    hidden_ranger.roles[hidden_role_id].set_word(
        openlegend::model::role_word::speed, 30'000);
    hidden_session.setup().combatants()[1U]
        .words[combatant_word::occupancy_hidden] = 1;
    const auto reach_round_start = [](BattleSession& session) {
        finish_battle_entry_fade(session);
        openlegend::render::IndexedFramebuffer framebuffer;
        OL_CHECK(session.render(framebuffer));
        session.finish_presented_tick();
        for (std::size_t frame = 0U; frame < session.fade_frame_count(); ++frame) {
            OL_CHECK(session.render(framebuffer));
            session.finish_presented_tick();
        }
        OL_CHECK(session.phase() == BattleSessionPhase::round_start);
    };
    reach_round_start(hidden_session);
    hidden_session.setup().enable_automatic_mode();
    hidden_session.set_confirmation_state(true);
    hidden_session.set_confirmation_state(false);
    for (auto& combatant : hidden_session.setup().combatants().first(
             static_cast<std::size_t>(hidden_session.setup().combatant_count()))) {
        combatant.words[combatant_word::ai_target] = 0;
    }
    hidden_session.advance(7U);
    OL_CHECK(!hidden_session.setup().automatic_enabled());
    OL_CHECK(hidden_session.take_clear_confirmation_states_request());
    OL_CHECK(hidden_session.phase() == BattleSessionPhase::actor_present);
    OL_CHECK(hidden_session.setup().combatants()[0U]
                 .words[combatant_word::occupancy_hidden] == 1);
    OL_CHECK(hidden_session.current_actor_slot() == 1U);
    OL_CHECK(hidden_session.setup().combatants()[hidden_session.current_actor_slot()]
                 .words[combatant_word::occupancy_hidden] == 0);
    for (const auto& combatant : hidden_session.setup().combatants().first(
             static_cast<std::size_t>(hidden_session.setup().combatant_count()))) {
        OL_CHECK(combatant.words[combatant_word::ai_target] == -1);
    }

    auto hidden_outcome = std::make_unique<BattleSession>(
        data_root, hidden_ranger, hidden_random, 51, false);
    OL_CHECK(hidden_outcome->valid());
    const auto outcome_role = static_cast<std::size_t>(
        hidden_outcome->setup().combatants()[0U].words[combatant_word::role_id]);
    for (auto& combatant : hidden_outcome->setup().combatants().first(
             static_cast<std::size_t>(hidden_outcome->setup().combatant_count()))) {
        combatant.words[combatant_word::occupancy_hidden] = 1;
        auto& role = hidden_ranger.roles[static_cast<std::size_t>(
            combatant.words[combatant_word::role_id])];
        role.set_word(openlegend::model::role_word::hp, 100);
        role.maximum_hp = 100;
        role.set_word(openlegend::model::role_word::hurt, 20);
        role.set_word(openlegend::model::role_word::poison, 0);
        role.set_word(openlegend::model::role_word::level, 30);
        role.set_word(openlegend::model::role_word::practice_item, -1);
        combatant.words[combatant_word::ai_target] = 0;
    }
    reach_round_start(*hidden_outcome);
    hidden_outcome->setup().enable_automatic_mode();
    hidden_outcome->set_confirmation_state(true);
    hidden_outcome->advance(0x1800AFU);
    OL_CHECK(!hidden_outcome->setup().automatic_enabled());
    OL_CHECK(hidden_outcome->take_clear_confirmation_states_request());
    OL_CHECK(hidden_outcome->phase() == BattleSessionPhase::battle_outcome);
    OL_CHECK(hidden_outcome->outcome() == BattleOutcome::victory);
    OL_CHECK(hidden_ranger.roles[outcome_role].word(openlegend::model::role_word::hp) == 100);
    OL_CHECK(hidden_outcome->setup().combatants()[0U].words[combatant_word::ai_target] == 0);
    openlegend::render::IndexedFramebuffer outcome_frame;
    OL_CHECK(hidden_outcome->render(outcome_frame));
    hidden_outcome->finish_presented_tick(0x1800AFU);
    OL_CHECK(hidden_outcome->handle_key(0x20U) ==
             BattleSessionInputResult::outcome_acknowledged);
    for (std::size_t guard = 0U;
         hidden_outcome->phase() == BattleSessionPhase::post_battle_message_present &&
             guard < 128U;
         ++guard) {
        OL_CHECK(hidden_ranger.roles[outcome_role].word(openlegend::model::role_word::hp) == 100);
        OL_CHECK(hidden_outcome->render(outcome_frame));
        hidden_outcome->finish_presented_tick(0x1800AFU);
        OL_CHECK(hidden_outcome->handle_key(0x20U) ==
                 BattleSessionInputResult::post_battle_message_acknowledged);
    }
    OL_CHECK(hidden_outcome->phase() == BattleSessionPhase::round_wait);
    for (const auto& combatant : hidden_outcome->setup().combatants().first(
             static_cast<std::size_t>(hidden_outcome->setup().combatant_count()))) {
        OL_CHECK(combatant.words[combatant_word::ai_target] == -1);
    }
    OL_CHECK(hidden_ranger.roles[outcome_role].word(openlegend::model::role_word::hp) == 99);
    hidden_outcome->advance(0x1800AFU);
    OL_CHECK(hidden_outcome->phase() == BattleSessionPhase::round_wait);
    OL_CHECK(hidden_ranger.roles[outcome_role].word(openlegend::model::role_word::hp) == 99);
    hidden_outcome->advance(0U); // BIOS day rollover is still a tick change.
    OL_CHECK(hidden_outcome->phase() == BattleSessionPhase::complete);
    OL_CHECK(hidden_outcome->result() == BattleStepResult::victory);
    OL_CHECK(hidden_ranger.roles[outcome_role].word(openlegend::model::role_word::hp) == 99);
}

void run_outcome_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        ranger.roles[1U].set_word(openlegend::model::role_word::hp, 1);
        ranger.roles[3U].set_word(openlegend::model::role_word::hp, 1);
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.evaluate_outcome() == BattleOutcome::ongoing);
        setup.combatants()[1U].words[combatant_word::side] = -1;
        OL_CHECK(setup.evaluate_outcome() == BattleOutcome::ongoing);
        ranger.roles[3U].set_word(openlegend::model::role_word::hp, -1);
        OL_CHECK(setup.evaluate_outcome() == BattleOutcome::victory);
        OL_CHECK(setup.combatants()[1U].words[combatant_word::occupancy_hidden] == 1);
        OL_CHECK(data.occupancy()[26U * 64U + 26U] == -1);
    }
    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        ranger.roles[1U].set_word(openlegend::model::role_word::hp, 0);
        ranger.roles[3U].set_word(openlegend::model::role_word::hp, 1);
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.evaluate_outcome() == BattleOutcome::defeat);
    }
    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        ranger.roles[1U].set_word(openlegend::model::role_word::hp, 0);
        ranger.roles[3U].set_word(openlegend::model::role_word::hp, 0);
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.evaluate_outcome() == BattleOutcome::victory);
    }
    {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        ranger.roles[1U].set_word(openlegend::model::role_word::hp, 1);
        ranger.roles[3U].set_word(openlegend::model::role_word::hp, -1);
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        auto& hidden_enemy = setup.combatants()[1U].words;
        hidden_enemy[combatant_word::occupancy_hidden] = 2;
        const auto occupancy_index =
            static_cast<std::size_t>(hidden_enemy[combatant_word::y]) * 64U +
            static_cast<std::size_t>(hidden_enemy[combatant_word::x]);
        data.occupancy()[occupancy_index] = 17;
        OL_CHECK(setup.evaluate_outcome() == BattleOutcome::victory);
        OL_CHECK(hidden_enemy[combatant_word::occupancy_hidden] == 2);
        OL_CHECK(data.occupancy()[occupancy_index] == 17);
    }
}

void run_battle_outcome_session_test(
    const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    using namespace openlegend::model;

    openlegend::render::IndexedFramebuffer framebuffer;
    const auto prepare_player_action = [&](BattleSession& session) {
        OL_CHECK(session.valid());
        finish_battle_entry_fade(session);
        OL_CHECK(session.render(framebuffer));
        session.finish_presented_tick();
        for (std::size_t frame = 0U; frame < session.fade_frame_count(); ++frame) {
            OL_CHECK(session.render(framebuffer));
            session.finish_presented_tick();
        }
        OL_CHECK(session.phase() == BattleSessionPhase::round_start);
        session.advance();
        OL_CHECK(session.phase() == BattleSessionPhase::actor_present);
        OL_CHECK(session.render(framebuffer));
        session.finish_presented_tick();
        finish_player_menu_redraw(session);
        OL_CHECK(session.phase() == BattleSessionPhase::player_action);
    };
    const auto select_wait = [](BattleSession& session) {
        const auto visible_count = [&session]() {
            return std::ranges::count_if(
                session.setup().combatants().first(
                    static_cast<std::size_t>(session.setup().combatant_count())),
                [](const BattleCombatant& combatant) {
                    return combatant.words[combatant_word::occupancy_hidden] == 0;
                });
        };
        const auto visible_before_wait = visible_count();
        OL_CHECK(visible_before_wait > 0);
        OL_CHECK(session.player_action_menu().available[
                     static_cast<std::size_t>(BattlePlayerAction::wait)] == 1);
        move_player_action_cursor(session, BattlePlayerAction::wait);
        OL_CHECK(session.handle_key(0x0DU) ==
                 BattleSessionInputResult::action_selected);
        OL_CHECK(session.phase() == BattleSessionPhase::player_action_return_present);
        OL_CHECK(visible_count() == visible_before_wait);
        finish_player_menu_redraw(session);
    };
    const auto set_names = [](openlegend::model::RuntimeRangerState& ranger) {
        for (std::size_t role_id = 0U; role_id < ranger.roles.size(); ++role_id) {
            ranger.roles[role_id].name = std::u8string{
                static_cast<char8_t>('A' + role_id % 26U)};
        }
    };

    auto victory_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    set_names(victory_ranger);
    openlegend::random::LegacyRandom victory_random{1U};
    BattleSession victory{data_root, victory_ranger, victory_random, 4, false};
    prepare_player_action(victory);
    auto& practice_item = victory_ranger.items[5U];
    practice_item.set_word(item_word::magic_id, 2);
    practice_item.set_word(item_word::need_experience, 10);
    practice_item.set_word(item_word::need_make_item_experience, 10);
    practice_item.set_word(item_word::need_material, 10);
    practice_item.set_word(item_word::make_item_begin, 20);
    practice_item.set_word(item_word::make_item_count_begin, 2);
    for (std::size_t recipe = 1U; recipe < item_word::make_item_count; ++recipe) {
        practice_item.set_word(item_word::make_item_begin + recipe, -1);
    }
    auto practice_name = std::span<std::uint8_t>{practice_item.bytes}.subspan(
        2U * item_word::secondary_name_begin,
        2U * item_word::secondary_name_count);
    std::ranges::fill(practice_name, std::uint8_t{0U});
    std::ranges::copy(std::array<std::uint8_t, 4>{'B', 'O', 'O', 'K'},
                      practice_name.begin());
    auto product_name = std::span<std::uint8_t>{victory_ranger.items[20U].bytes}.subspan(
        2U * item_word::secondary_name_begin,
        2U * item_word::secondary_name_count);
    std::ranges::fill(product_name, std::uint8_t{0U});
    std::ranges::copy(std::array<std::uint8_t, 4>{'P', 'I', 'L', 'L'},
                      product_name.begin());
    auto magic_name = std::span<std::uint8_t>{victory_ranger.magics[2U].bytes}.subspan(
        magic_word::name_byte, magic_word::name_bytes);
    std::ranges::fill(magic_name, std::uint8_t{0U});
    std::ranges::copy(std::array<std::uint8_t, 5>{'M', 'A', 'G', 'I', 'C'},
                      magic_name.begin());
    victory_ranger.header.set_inventory(0U, ItemId{10}, 3);
    victory_ranger.header.set_inventory(1U, ItemId{20}, 4);
    victory_ranger.header.set_inventory(2U, ItemId{-1}, 0);
    for (const auto& combatant : victory.setup().combatants().first(
             static_cast<std::size_t>(victory.setup().combatant_count()))) {
        const auto role_id = combatant.words[combatant_word::role_id];
        auto& role = victory_ranger.roles[static_cast<std::size_t>(role_id)];
        if (combatant.words[combatant_word::side] == 0) {
            role.set_word(role_word::level, 1);
            role.set_word(role_word::experience, 150);
            role.set_word(role_word::increased_life, 2);
            role.set_word(role_word::iq, 60);
            role.set_word(role_word::practice_item, 5);
            role.set_word(role_word::item_experience, 60);
            role.set_word(role_word::make_item_experience, 30);
            role.set_word(role_word::magic_id_begin, 2);
            role.set_word(role_word::magic_level_begin, 199);
        } else {
            role.set_word(role_word::hp, 0);
        }
    }
    select_wait(victory);
    OL_CHECK(victory.phase() == BattleSessionPhase::battle_outcome);
    OL_CHECK(victory.outcome() == BattleOutcome::victory);
    OL_CHECK(victory.handle_key(0x20U) == BattleSessionInputResult::ignored);
    OL_CHECK(!victory.post_battle_result().has_value());
    OL_CHECK(victory.render(framebuffer));
    const auto victory_outcome_hash = fnv1a_bytes(framebuffer.pixels());
    victory.finish_presented_tick();
    OL_CHECK(victory.phase() == BattleSessionPhase::battle_outcome_wait);
    OL_CHECK(victory.handle_key(0U) == BattleSessionInputResult::ignored);
    OL_CHECK(!victory.post_battle_result().has_value());
    OL_CHECK(victory.handle_key(0x20U) ==
             BattleSessionInputResult::outcome_acknowledged);
    OL_CHECK(victory.post_battle_result().has_value());
    OL_CHECK(victory.post_battle_message_count() == 1U);
    const auto role_result = std::ranges::find_if(
        victory.post_battle_result()->roles,
        [](const BattlePostBattleRoleResult& role) {
            return role.experience_message_required;
        });
    OL_CHECK(role_result != victory.post_battle_result()->roles.end());
    const auto progress_role_id = static_cast<std::size_t>(role_result->role_id);
    OL_CHECK(!role_result->level_up.message_required);
    OL_CHECK(!role_result->practice.practice_message_required);
    OL_CHECK(!role_result->practice.magic_message_required);
    OL_CHECK(!role_result->craft.message_required);
    OL_CHECK(victory_ranger.roles[progress_role_id].word(role_word::level) == 1);
    OL_CHECK(victory_random.state() == 1U);
    OL_CHECK(victory_ranger.header.inventory_count(1U) == 4);
    OL_CHECK(victory.phase() == BattleSessionPhase::post_battle_message_present);
    std::vector<std::uint64_t> post_battle_hashes;
    for (std::size_t message = 0U; message < 5U; ++message) {
        OL_CHECK(victory.post_battle_message_count() == message + 1U);
        OL_CHECK(victory.phase() == BattleSessionPhase::post_battle_message_present);
        OL_CHECK(victory.post_battle_message_index() == message);
        if (message <= 1U) {
            OL_CHECK(victory_ranger.roles[progress_role_id].word(role_word::level) == 1);
            OL_CHECK(victory_random.state() == 1U);
        }
        if (message == 2U) {
            OL_CHECK(victory_ranger.roles[progress_role_id].word(
                         role_word::magic_level_begin) == 199);
        }
        if (message >= 2U) {
            OL_CHECK(victory_ranger.header.inventory_count(1U) == 4);
        }
        if (message == 4U) {
            OL_CHECK(victory_random.state() == 3'295'386'429U);
            OL_CHECK(victory_ranger.roles[progress_role_id].word(
                         role_word::make_item_experience) == 30);
        }
        OL_CHECK(victory.render(framebuffer));
        post_battle_hashes.push_back(fnv1a_bytes(framebuffer.pixels()));
        if (message == 3U) {
            const auto original_level = victory_ranger.roles[progress_role_id].magic_levels[0U];
            const auto original_name = std::vector<std::uint8_t>{magic_name.begin(), magic_name.end()};
            victory_ranger.roles[progress_role_id].magic_levels[0U] = std::numeric_limits<std::int64_t>::max();
            constexpr std::array<std::uint8_t, 10> wide_name{'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'};
            std::ranges::copy(wide_name, magic_name.begin());
            const auto before = victory_ranger;
            const auto random_before = victory_random.state();
            OL_CHECK(victory.render(framebuffer));
            const auto ascii = data_root.read("FONT3.E16");
            const auto big5 = data_root.read("FONT3.C16");
            OL_CHECK(ascii && big5);
            openlegend::render::Big5GlyphCache glyphs{big5.bytes};
            openlegend::render::IndexedFramebuffer expected;
            expected.clear(255U);
            OL_CHECK(openlegend::render::draw_text_utf8(expected, 144, 102, u8"92233720368547759 級",
                ascii.bytes, glyphs, openlegend::render::legacy_color::text::notice));
            bool matches = true;
            for (int row = 102; row < 119; ++row) {
                for (int column = 144; column < 305; ++column) {
                    if (expected.row(row)[column] != 255U) {
                        matches = matches && framebuffer.row(row)[column] == expected.row(row)[column];
                    }
                }
            }
            OL_CHECK(matches);
            OL_CHECK(victory_ranger == before && victory_random.state() == random_before);
            victory_ranger.roles[progress_role_id].magic_levels[0U] = original_level;
            std::ranges::copy(original_name, magic_name.begin());
            OL_CHECK(victory.render(framebuffer));
        }
        victory.finish_presented_tick();
        OL_CHECK(victory.phase() == BattleSessionPhase::post_battle_message_wait);
        if (message == 1U) {
            OL_CHECK(victory.handle_key(0U) == BattleSessionInputResult::ignored);
            OL_CHECK(victory.phase() == BattleSessionPhase::post_battle_message_wait);
            OL_CHECK(victory_ranger.roles[progress_role_id].word(role_word::level) == 1);
            OL_CHECK(victory_random.state() == 1U);
        }
        OL_CHECK(victory.handle_key(0x0DU) ==
                 BattleSessionInputResult::post_battle_message_acknowledged);
        if (message == 1U) {
            OL_CHECK(victory_ranger.roles[progress_role_id].word(role_word::level) == 3);
            OL_CHECK(victory_random.state() == 662'824'084U);
        }
        if (message == 2U) {
            OL_CHECK(victory_ranger.roles[progress_role_id].word(
                         role_word::magic_level_begin) == 299);
        }
        if (message == 3U) {
            OL_CHECK(victory_ranger.header.inventory_count(1U) == 4);
        }
    }
    OL_CHECK(victory.post_battle_message_count() == 5U);
    OL_CHECK(victory_ranger.header.inventory_count(0U) == 1);
    OL_CHECK(victory_ranger.header.inventory_count(1U) == 6);
    OL_CHECK(victory_ranger.roles[progress_role_id].word(
                 role_word::make_item_experience) == 0);
    OL_CHECK(victory_random.state() == 4'182'499'122U);
    OL_CHECK(role_result->level_up.message_required);
    OL_CHECK(role_result->practice.practice_message_required);
    OL_CHECK(role_result->practice.magic_message_required);
    OL_CHECK(role_result->craft.message_required);
    OL_CHECK(victory.phase() == BattleSessionPhase::round_wait);
    OL_CHECK(!victory.finished());
    victory.advance();
    OL_CHECK(victory.phase() == BattleSessionPhase::round_wait);
    OL_CHECK(victory.render(framebuffer));
    OL_CHECK(fnv1a_bytes(framebuffer.pixels()) == post_battle_hashes.back());
    victory.advance(1U);
    OL_CHECK(victory.phase() == BattleSessionPhase::complete);
    OL_CHECK(victory.finished());
    OL_CHECK(victory.result() == BattleStepResult::victory);
    for (const auto& combatant : victory.setup().combatants().first(
             static_cast<std::size_t>(victory.setup().combatant_count()))) {
        if (combatant.words[combatant_word::side] != 1) {
            continue;
        }
        const auto& role = victory_ranger.roles[static_cast<std::size_t>(
            combatant.words[combatant_word::role_id])];
        OL_CHECK(role.word(role_word::hp) == role.word(role_word::maximum_hp));
        OL_CHECK(role.word(role_word::mp) == role.word(role_word::maximum_mp));
        OL_CHECK(role.word(role_word::physical_power) == 100);
        OL_CHECK(role.word(role_word::hurt) == 0);
        OL_CHECK(role.word(role_word::poison) == 0);
    }

    auto defeat_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    set_names(defeat_ranger);
    openlegend::random::LegacyRandom defeat_random{1U};
    BattleSession defeat{data_root, defeat_ranger, defeat_random, 4, false};
    prepare_player_action(defeat);
    for (const auto& combatant : defeat.setup().combatants().first(
             static_cast<std::size_t>(defeat.setup().combatant_count()))) {
        const auto role_id = combatant.words[combatant_word::role_id];
        auto& role = defeat_ranger.roles[static_cast<std::size_t>(role_id)];
        if (combatant.words[combatant_word::side] == 0) {
            role.set_word(role_word::hp, 0);
        } else {
            role.set_word(role_word::maximum_hp, 100);
            role.set_word(role_word::hp, 100);
        }
    }
    select_wait(defeat);
    OL_CHECK(defeat.phase() == BattleSessionPhase::battle_outcome);
    OL_CHECK(defeat.outcome() == BattleOutcome::defeat);
    OL_CHECK(defeat.render(framebuffer));
    const auto defeat_outcome_hash = fnv1a_bytes(framebuffer.pixels());
    defeat.finish_presented_tick();
    OL_CHECK(defeat.phase() == BattleSessionPhase::battle_outcome_wait);
    OL_CHECK(defeat.handle_key(0x20U) ==
             BattleSessionInputResult::outcome_acknowledged);
    OL_CHECK(defeat.post_battle_result().has_value());
    OL_CHECK(defeat.post_battle_message_count() == 0U);
    OL_CHECK(defeat.phase() == BattleSessionPhase::round_wait);
    OL_CHECK(!defeat.finished());
    defeat.advance();
    OL_CHECK(defeat.phase() == BattleSessionPhase::round_wait);
    defeat.advance(1U);
    OL_CHECK(defeat.phase() == BattleSessionPhase::complete);
    OL_CHECK(defeat.finished());
    OL_CHECK(defeat.result() == BattleStepResult::defeat);

    OL_CHECK(victory_outcome_hash == 0x52bc7b717bebdba9ULL);
    OL_CHECK(defeat_outcome_hash == 0xf3c79c485413dfe5ULL);
    OL_CHECK(post_battle_hashes.size() == 5U);
    OL_CHECK(std::ranges::all_of(post_battle_hashes, [](const std::uint64_t hash) {
        return hash != 0U;
    }));
    const auto hash_path = openlegend::test::utf8_path(OPENLEGEND_TEST_OUTPUT_ROOT) /
        "b8-battle-outcome.hash";
    std::ofstream hash_file{hash_path, std::ios::binary | std::ios::trunc};
    OL_CHECK(hash_file.good());
    hash_file << "victory=0x" << std::hex << victory_outcome_hash << '\n';
    hash_file << "defeat=0x" << std::hex << defeat_outcome_hash << '\n';
    hash_file << "experience=0x" << std::hex << post_battle_hashes[0U] << '\n';
    hash_file << "level=0x" << std::hex << post_battle_hashes[1U] << '\n';
    hash_file << "practice=0x" << std::hex << post_battle_hashes[2U] << '\n';
    hash_file << "magic=0x" << std::hex << post_battle_hashes[3U] << '\n';
    hash_file << "craft=0x" << std::hex << post_battle_hashes[4U] << '\n';
    hash_file.close();
    OL_CHECK(hash_file.good());

    auto duplicate_ranger = make_ranger({0, 2, 3, -1, -1, -1});
    set_names(duplicate_ranger);
    openlegend::random::LegacyRandom duplicate_random{1U};
    BattleSession duplicate{data_root, duplicate_ranger, duplicate_random, 4, false};
    prepare_player_action(duplicate);
    auto& duplicate_item = duplicate_ranger.items[5U];
    duplicate_item.set_word(item_word::magic_id, 2);
    duplicate_item.set_word(item_word::need_experience, 10);
    duplicate_item.set_word(item_word::need_make_item_experience, 32767);
    for (std::size_t recipe = 0U; recipe < item_word::make_item_count; ++recipe) {
        duplicate_item.set_word(item_word::make_item_begin + recipe, -1);
        duplicate_item.set_word(item_word::make_item_count_begin + recipe, 0);
    }
    std::optional<std::size_t> duplicate_role_id;
    for (const auto& combatant : duplicate.setup().combatants().first(
             static_cast<std::size_t>(duplicate.setup().combatant_count()))) {
        const auto role_id = static_cast<std::size_t>(
            combatant.words[combatant_word::role_id]);
        auto& role = duplicate_ranger.roles[role_id];
        if (combatant.words[combatant_word::side] == 0) {
            if (!duplicate_role_id.has_value()) {
                duplicate_role_id = role_id;
                role.set_word(role_word::level, 30);
                role.set_word(role_word::iq, 60);
                role.set_word(role_word::practice_item, 5);
                role.set_word(role_word::item_experience, 60);
                role.set_word(role_word::make_item_experience, 0);
                role.set_word(role_word::magic_id_begin, 2);
                role.set_word(role_word::magic_level_begin, 199);
                role.set_word(role_word::magic_id_begin + 1U, 2);
                role.set_word(role_word::magic_level_begin + 1U, 5'000'000'000'399);
            } else {
                role.set_word(role_word::level, 30);
                role.set_word(role_word::practice_item, -1);
            }
        } else {
            role.set_word(role_word::hp, 0);
        }
    }
    OL_CHECK(duplicate_role_id.has_value());
    select_wait(duplicate);
    OL_CHECK(duplicate.phase() == BattleSessionPhase::battle_outcome);
    OL_CHECK(duplicate.outcome() == BattleOutcome::victory);
    OL_CHECK(duplicate.render(framebuffer));
    duplicate.finish_presented_tick();
    OL_CHECK(duplicate.phase() == BattleSessionPhase::battle_outcome_wait);
    OL_CHECK(duplicate.handle_key(0x20U) ==
             BattleSessionInputResult::outcome_acknowledged);
    OL_CHECK(duplicate.post_battle_message_count() == 1U);
    const auto duplicate_id = *duplicate_role_id;
    auto& duplicate_role = duplicate_ranger.roles[duplicate_id];
    OL_CHECK(duplicate_role.word(role_word::magic_level_begin) == 199);
    OL_CHECK(duplicate_role.word(role_word::magic_level_begin + 1U) == 5'000'000'000'399);

    OL_CHECK(duplicate.render(framebuffer));
    duplicate.finish_presented_tick();
    OL_CHECK(duplicate.handle_key(0x0DU) ==
             BattleSessionInputResult::post_battle_message_acknowledged);
    OL_CHECK(duplicate.post_battle_message_count() == 2U);
    OL_CHECK(duplicate_role.word(role_word::magic_level_begin) == 199);
    OL_CHECK(duplicate_role.word(role_word::magic_level_begin + 1U) == 5'000'000'000'399);

    OL_CHECK(duplicate.render(framebuffer));
    duplicate.finish_presented_tick();
    OL_CHECK(duplicate.handle_key(0x0DU) ==
             BattleSessionInputResult::post_battle_message_acknowledged);
    OL_CHECK(duplicate.post_battle_message_count() == 3U);
    OL_CHECK(duplicate_role.word(role_word::magic_level_begin) == 299);
    OL_CHECK(duplicate_role.word(role_word::magic_level_begin + 1U) == 5'000'000'000'399);
    const auto duplicate_result = std::ranges::find_if(
        duplicate.post_battle_result()->roles,
        [duplicate_id](const BattlePostBattleRoleResult& role) {
            return static_cast<std::size_t>(role.role_id) == duplicate_id;
        });
    OL_CHECK(duplicate_result != duplicate.post_battle_result()->roles.end());
    OL_CHECK(duplicate_result->practice.increased_magic_slot_count == 2U);
    OL_CHECK(duplicate_result->practice.increased_magic_slots[0U] == 0);
    OL_CHECK(duplicate_result->practice.increased_magic_slots[1U] == 1);

    OL_CHECK(duplicate.render(framebuffer));
    duplicate.finish_presented_tick();
    OL_CHECK(duplicate.handle_key(0x0DU) ==
             BattleSessionInputResult::post_battle_message_acknowledged);
    OL_CHECK(duplicate.post_battle_message_count() == 4U);
    OL_CHECK(duplicate_role.word(role_word::magic_level_begin) == 299);
    OL_CHECK(duplicate_role.word(role_word::magic_level_begin + 1U) == 5'000'000'000'499);

    OL_CHECK(duplicate.render(framebuffer));
    duplicate.finish_presented_tick();
    OL_CHECK(duplicate.handle_key(0x0DU) ==
             BattleSessionInputResult::post_battle_message_acknowledged);
    OL_CHECK(duplicate.phase() == BattleSessionPhase::round_wait);
}

void run_ngplus_item_effect_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    using namespace openlegend::battle;
    struct ItemCase {
        std::int64_t maximum_hp;
        std::int64_t hp;
        std::int64_t hurt;
        std::int64_t technique;
        std::int64_t resistance;
        std::int64_t poison;
        std::int16_t item_hp;
        std::int16_t item_poison;
        std::int64_t expected_hp;
        std::int64_t expected_hurt;
        std::int64_t expected_poison;
        std::int64_t hp_delta;
        std::int64_t overflow_damage;
        std::uint32_t random_state;
    };
    const std::array cases{
        ItemCase{999, 100, 0, 20, 0, 0, 100, 0, 208, 0, 0, 108, 0, 1'103'527'590U},
        ItemCase{1998, 100, 0, 20, 0, 0, 100, 0, 316, 0, 0, 216, 0, 1'103'527'590U},
        ItemCase{200, 100, 0, 20, 0, 0, 100, 0, 121, 0, 0, 21, 0, 1'103'527'590U},
        ItemCase{1998, 1990, 0, 20, 0, 0, 100, 0, 1998, 0, 0, 8, 0, 1'103'527'590U},
        ItemCase{1998, 100, 99, 20, 0, 0, 100, 0, 218, 74, 0, 118, 0, 1'103'527'590U},
        ItemCase{1998, 100, 40, 20, 0, 0, 12, 0, 100, 37, 0, 0, 0, 1'103'527'590U},
        ItemCase{1998, 100, 42, 20, 0, 0, 12, 0, 116, 39, 0, 16, 0, 2'524'885'223U},
        ItemCase{5'000'000'000'000, 0, 0, 20, 0, 0, 100, 0,
                 540'540'540'540, 0, 0, 540'540'540'540, 0, 1'103'527'590U},
        ItemCase{10'000'000'000'000, 9'000'000'000'000, 0, 5'000'000'000'000, 0, 0, -30, 0,
                 3'999'999'999'998, 24, 0, -5'000'000'000'002, 0, 2'524'885'223U},
        ItemCase{1000, 1000, 50, 20, 0, 0, -100, 0, 953, 52, 0, -47, 0, 1'103'527'590U},
        ItemCase{1000, 1000, 0, 20, 0, 0, -42, 0, 980, 0, 0, -20, 0, 1'103'527'590U},
        ItemCase{1000, 1000, 0, 220, 100, 0, 0, 80, 1000, 0, 25, 0, 0, 1U},
        ItemCase{1000, 1000, 0, 220, 100, 70, 0, 80, 975, 0, 70, 0, 25, 1U},
        ItemCase{1000, 1, 60, 800, 0, 99, 0, 800, 0, 60, 99, 0, 99, 1U},
        ItemCase{1000, 1000, 0, std::numeric_limits<std::int64_t>::max(), 1000, 50,
                 0, -40, 1000, 0, 30, 0, 0, 2'524'885'223U},
        ItemCase{0, 0, 0, 20, 0, 0, 100, 0, 0, 0, 0, 0, 0, 1'103'527'590U},
    };
    model::NewGamePlusConfiguration configuration{};
    configuration.enabled = true;
    const auto limits = model::calculate_playthrough_limits(configuration, 2).value();
    BattleData data{data_root, 4};
    OL_CHECK(data.valid());
    OL_CHECK(data.original_maximum_hp() == 999);
    for (const auto& example : cases) {
        for (const auto mode : {0, 1, 2, 3}) {
            auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
            auto& role = ranger.roles[1U];
            role.hp = example.hp;
            role.maximum_hp = example.maximum_hp;
            role.hurt = example.hurt;
            role.hidden_weapon = example.technique;
            role.anti_poison = example.resistance;
            role.poison = example.poison;
            role.taking_items[0U] = model::ItemId{19};
            role.taking_counts[0U] = 5'000'000'000'000;
            ranger.items[19U] = {};
            ranger.items[19U].set_word(model::item_word::item_type, 3);
            ranger.items[19U].set_word(model::item_word::add_hp, example.item_hp);
            ranger.items[19U].set_word(model::item_word::add_poison, example.item_poison);
            ranger.header.set_inventory(0U, model::ItemId{19}, 5'000'000'000'000);
            BattleSetup setup{data, ranger, nullptr, configuration, 2};
            OL_CHECK(setup.valid());
            setup.combatants()[0U].words[combatant_word::side] = mode == 2 ? 1 : 0;
            const BattleAiChoice choice{
                .action = BattleAiAction::item,
                .target_slot = 0,
                .item_source = mode == 2 ? BattleAiItemSource::carried : BattleAiItemSource::inventory,
                .item_slot = 0,
            };
            random::LegacyRandom random{1U};
            const auto result = mode == 0 ? setup.apply_player_item_effect(0U, 0U, random)
                : mode == 3 ? apply_role_item_effect(
                    ranger, 1, 1, 19, random, limits, data.original_maximum_hp(), true)
                : setup.apply_ai_item_effect(0U, choice, random);
            OL_CHECK(result.has_value());
            if (!result.has_value()) {
                continue;
            }
            OL_CHECK(role.hp == example.expected_hp);
            OL_CHECK(role.hurt == example.expected_hurt);
            OL_CHECK(role.poison == example.expected_poison);
            OL_CHECK(result->deltas[0U] == example.hp_delta);
            OL_CHECK(result->deltas[2U] == example.expected_poison - example.poison);
            OL_CHECK(result->poison_overflow_damage == example.overflow_damage);
            OL_CHECK(result->has_effect == (example.hp_delta != 0 ||
                example.expected_poison != example.poison || example.overflow_damage != 0));
            OL_CHECK(random.state() == example.random_state);
            OL_CHECK(result->item_consumed == (mode == 1 || mode == 2));
            OL_CHECK(ranger.header.inventory_count(0U) == (mode == 1
                ? 4'999'999'999'999 : 5'000'000'000'000));
            OL_CHECK(role.taking_counts[0U] == (mode == 2
                ? 4'999'999'999'999 : 5'000'000'000'000));
        }
    }
    for (const auto mode : {0, 1, 2}) {
        for (int failure = 0; failure < 12; ++failure) {
            auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
            auto& role = ranger.roles[1U];
            role.hp = 100;
            role.maximum_hp = 1998;
            role.hurt = 10;
            role.poison = 10;
            role.anti_poison = 0;
            role.hidden_weapon = 20;
            role.taking_items[0U] = model::ItemId{19};
            role.taking_counts[0U] = 2;
            auto& item = ranger.items[19U];
            item = {};
            item.set_word(model::item_word::item_type, 3);
            item.set_word(model::item_word::add_hp, 100);
            item.set_word(model::item_word::add_poison, 80);
            ranger.header.set_inventory(0U, model::ItemId{19}, 2);
            const auto maximum = std::numeric_limits<std::int64_t>::max();
            if (failure == 0) {
                role.hurt = maximum;
            } else if (failure == 1) {
                role.maximum_hp = maximum;
            } else if (failure == 2) {
                role.hp = maximum;
            } else if (failure == 3) {
                role.poison = 100;
            } else if (failure == 4) {
                role.anti_poison = -1;
            } else if (failure == 5) {
                role.hidden_weapon = maximum;
            } else if (failure == 6) {
                role.hidden_weapon = maximum;
                item.set_word(model::item_word::add_hp, -30);
            } else if (failure == 7) {
                role.maximum_mp = maximum;
                item.set_word(model::item_word::add_maximum_mp, 1);
            } else if (failure == 8) {
                role.mp = maximum;
                role.maximum_mp = maximum;
                item.set_word(model::item_word::add_mp, 1);
            } else if (failure == 9) {
                role.knowledge = maximum;
                item.set_word(model::item_word::add_knowledge, 1);
            } else if (failure == 10) {
                role.attack_with_poison = maximum;
                item.set_word(model::item_word::add_attack_with_poison, 1);
            } else {
                role.maximum_hp = maximum;
                item.set_word(model::item_word::add_hp, 0);
                item.set_word(model::item_word::add_maximum_hp, 1);
            }
            BattleSetup setup{data, ranger, nullptr, configuration, 2};
            OL_CHECK(setup.valid());
            setup.combatants()[0U].words[combatant_word::side] = mode == 2 ? 1 : 0;
            setup.combatants()[0U].poison_overflow_damage = 77;
            const auto previous_roles = ranger.roles;
            const auto previous_header = ranger.header;
            const auto previous_combatant = setup.combatants()[0U];
            const BattleAiChoice choice{
                .action = BattleAiAction::item,
                .target_slot = 0,
                .item_source = mode == 2 ? BattleAiItemSource::carried : BattleAiItemSource::inventory,
                .item_slot = 0,
            };
            random::LegacyRandom random{1U};
            const auto result = mode == 0 ? setup.apply_player_item_effect(0U, 0U, random)
                : setup.apply_ai_item_effect(0U, choice, random);
            OL_CHECK(!result.has_value());
            OL_CHECK(ranger.roles == previous_roles);
            OL_CHECK(ranger.header == previous_header);
            OL_CHECK(setup.combatants()[0U] == previous_combatant);
            OL_CHECK(random.state() == 1U);
        }
    }
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    auto& role = ranger.roles[1U];
    auto& item = ranger.items[19U];
    item = {};
    role.hp = 100;
    role.maximum_hp = 999;
    role.hurt = 0;
    item.set_word(model::item_word::add_hp, 100);
    random::LegacyRandom random{1U};
    const auto alternative = apply_role_item_effect(ranger, 1, 1, 19, random, limits, 333, true);
    OL_CHECK(alternative.has_value());
    OL_CHECK(role.hp == 424);
    const auto old_role = role;
    const auto old_random = random.state();
    OL_CHECK(!apply_role_item_effect(ranger, 1, 1, 19, random, limits, 0, true).has_value());
    OL_CHECK(role == old_role);
    OL_CHECK(random.state() == old_random);
    role.hurt = 0;
    random.seed(1U);
    const auto zero_hurt = apply_role_item_effect(
        ranger, 1, 1, 19, random, model::PlaythroughLimits{0, 0, 100}, 999, true);
    OL_CHECK(zero_hurt.has_value());
    OL_CHECK(role.hp == 532);
    OL_CHECK(role.hurt == 0);
    role.maximum_hp = 5'000'000'000'000;
    role.maximum_mp = 5'000'000'000'000;
    role.mp = 4'000'000'000'000;
    role.physical_power = 90;
    item = {};
    item.set_word(model::item_word::add_maximum_hp, 50);
    item.set_word(model::item_word::add_mp, 200);
    item.set_word(model::item_word::add_maximum_mp, 50);
    item.set_word(model::item_word::add_physical_power, 50);
    for (std::size_t index = 0; index < 13U; ++index) {
        role.set_word(model::role_word::attack + index, 5'000'000'000'000);
        item.set_word(model::item_word::add_attack + index, 20);
    }
    role.speed = 80;
    const auto growth = apply_role_item_effect(ranger, 1, 1, 19, random, limits, 999, true);
    OL_CHECK(growth.has_value());
    OL_CHECK(role.maximum_hp == 5'000'000'000'050);
    OL_CHECK(role.maximum_mp == 5'000'000'000'050);
    OL_CHECK(role.mp == 4'000'000'000'200);
    OL_CHECK(role.physical_power == 100);
    for (std::size_t index = 0; index < 13U; ++index) {
        const auto field = model::role_word::attack + index;
        OL_CHECK(role.word(field) == (field == model::role_word::speed ? 100 : 5'000'000'000'020));
    }
    for (const auto source : {BattleAiItemSource::inventory, BattleAiItemSource::carried}) {
        role.hp = 100;
        role.maximum_hp = 999;
        role.hurt = 0;
        item = {};
        item.set_word(model::item_word::add_hp, 100);
        ranger.header.set_inventory(0U, model::ItemId{19}, std::numeric_limits<std::int64_t>::min());
        role.taking_items[0U] = model::ItemId{19};
        role.taking_counts[0U] = std::numeric_limits<std::int64_t>::min();
        BattleSetup setup{data, ranger, nullptr, configuration, 2};
        setup.combatants()[0U].words[combatant_word::side] = source == BattleAiItemSource::carried ? 1 : 0;
        const auto previous_roles = ranger.roles;
        const auto previous_header = ranger.header;
        random.seed(1U);
        const BattleAiChoice choice{
            .action = BattleAiAction::item, .target_slot = 0, .item_source = source, .item_slot = 0};
        OL_CHECK(!setup.apply_ai_item_effect(0U, choice, random).has_value());
        OL_CHECK(setup.error() == "battle item consumption failed");
        OL_CHECK(ranger.roles == previous_roles);
        OL_CHECK(ranger.header == previous_header);
        OL_CHECK(random.state() == 1U);
    }
    struct DisplayCase {
        std::int64_t value;
        int value_x;
        std::u8string_view text;
    };
    BattleRenderer renderer{data_root, data.battlefield_id()};
    OL_CHECK(renderer.valid());
    for (const auto example : std::array{
             DisplayCase{1000, 183, u8"1000"},
             DisplayCase{540'540'540'540, 151, u8"540540540540"},
             DisplayCase{-5'000'000'000'002, 147, u8"5000000000002"},
             DisplayCase{std::numeric_limits<std::int64_t>::max(), 123, u8"9223372036854775807"},
             DisplayCase{std::numeric_limits<std::int64_t>::min(), 123, u8"9223372036854775808"}}) {
        BattleItemEffectResult effect{};
        effect.deltas[0U] = example.value;
        effect.poison_overflow_damage = 99;
        effect.panel_height = 70;
        render::IndexedFramebuffer framebuffer;
        framebuffer.clear(0);
        OL_CHECK(renderer.render_item_effect(ranger, 19, effect, framebuffer));
        check_item_effect_number(data_root, framebuffer, example.value_x, 45,
                                 example.text, example.value < 0);
        check_item_effect_number(data_root, framebuffer, example.value_x, 63, u8" 99", true);
    }
}

void run_ngplus_medicine_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    using namespace openlegend::battle;
    struct Case {
        std::int64_t playthrough;
        std::int64_t ability;
        std::int64_t hurt;
        std::int64_t hp;
        std::int64_t maximum_hp;
        std::int64_t amount;
        std::int64_t final_hp;
        std::int64_t final_hurt;
    };
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    constexpr std::array cases{
        Case{1, 80, 40, 100, 200, 60, 160, 0},
        Case{1, 100, 99, 200, 200, 0, 200, 86},
        Case{1, 80, 40, 190, 200, 10, 200, 0},
        Case{2, 100, 50, 100, 1000, 69, 169, 0},
        Case{2, 75, 95, 100, 1000, 15, 115, 80},
        Case{2, 75, 96, 100, 1000, 0, 100, 96},
        Case{2, 200, 99, 100, 1000, 23, 123, 76},
        Case{3, 300, 99, 100, 1000, 33, 133, 66},
        Case{2, 5'000'000'000'000, 99, 0, 10'000'000'000'000,
             500'000'000'003, 500'000'000'003, 0},
        Case{2, 5'000'000'000'000, 99, 100, 100, 0, 100, 0},
        Case{2, 5'000'000'000'000, 99, maximum - 7, maximum, 7, maximum, 0},
    };
    model::NewGamePlusConfiguration configuration;
    configuration.enabled = true;
    BattleData data{data_root, 4};
    for (const auto& entry : cases) {
        for (const auto path : {0, 1, 2}) {
            auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
            auto& actor = ranger.roles[1U];
            auto& target = ranger.roles[3U];
            actor.medicine = entry.ability;
            actor.physical_power = 60;
            target.hp = entry.hp;
            target.maximum_hp = entry.maximum_hp;
            target.hurt = entry.hurt;
            target.poison = 40;
            BattleSetup setup{data, ranger, nullptr, configuration, entry.playthrough};
            OL_CHECK(setup.valid());
            setup.combatants()[0U].words[combatant_word::side] = path == 2 ? 1 : 0;
            setup.combatants()[1U].words[combatant_word::side] = path == 2 ? 1 : 0;
            random::LegacyRandom random{1U};
            if (path == 0) {
                const auto limits = model::calculate_playthrough_limits(configuration, entry.playthrough);
                OL_CHECK(limits.has_value());
                OL_CHECK(apply_role_medicine_value(ranger, 1, 3, random, *limits) == entry.amount);
            } else {
                const auto& words = setup.combatants()[1U].words;
                const auto result = setup.apply_medicine_target(0U,
                    BattlePathCoord{words[combatant_word::x], words[combatant_word::y]}, random);
                OL_CHECK(result.has_value());
                OL_CHECK(result->hit_count == 1);
                OL_CHECK(result->effect_kind == 4);
                OL_CHECK(setup.combatants()[1U].damage_value == entry.amount);
                OL_CHECK(setup.finish_medicine_action(0U));
                OL_CHECK(setup.combatants()[0U].reward_experience == 1);
                OL_CHECK(setup.combatants()[0U].words[combatant_word::action_done] == 1);
            }
            OL_CHECK(target.hp == entry.final_hp);
            OL_CHECK(target.maximum_hp == entry.maximum_hp);
            OL_CHECK(target.hurt == entry.final_hurt);
            OL_CHECK(target.poison == 40);
            OL_CHECK(actor.physical_power == (path == 0 ? 58 : 56));
            OL_CHECK(random.state() == 1'103'527'590U);
            OL_CHECK(setup.medicine_targeting_range(0U) == (entry.ability >= 90 ? 7 : 6));
        }
    }
    for (const auto invalid : {0, 1, 2, 3, 4}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        auto& actor = ranger.roles[1U];
        auto& target = ranger.roles[3U];
        actor.medicine = invalid == 0 ? maximum : 100;
        actor.physical_power = 60;
        target.hp = invalid == 1 ? -1 : 100;
        target.maximum_hp = invalid == 2 ? -1 : 1000;
        target.hurt = invalid == 3 ? -1 : invalid == 4 ? 200 : 99;
        BattleSetup setup{data, ranger, nullptr, configuration, 2};
        setup.combatants()[1U].words[combatant_word::side] =
            setup.combatants()[0U].words[combatant_word::side];
        setup.combatants()[1U].damage_value = 123;
        random::LegacyRandom random{1U};
        OL_CHECK(setup.apply_medicine_target(0U, BattlePathCoord{25, 24}, random).has_value());
        const auto previous_roles = ranger.roles;
        const auto previous_header = ranger.header;
        const std::vector<BattleCombatant> previous_combatants{
            setup.combatants().begin(), setup.combatants().end()};
        const std::vector<std::int16_t> previous_effects{
            setup.attack_effects().begin(), setup.attack_effects().end()};
        OL_CHECK(!setup.apply_medicine_target(0U, BattlePathCoord{26, 26}, random).has_value());
        OL_CHECK(setup.error() == "battle medicine amount is invalid or overflows");
        OL_CHECK(ranger.roles == previous_roles);
        OL_CHECK(ranger.header == previous_header);
        OL_CHECK(std::ranges::equal(setup.combatants(), previous_combatants));
        OL_CHECK(std::ranges::equal(setup.attack_effects(), previous_effects));
        OL_CHECK(random.state() == 1U);
    }
    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
    auto& actor = ranger.roles[1U];
    actor.medicine = 500;
    actor.physical_power = 60;
    actor.hp = 0;
    actor.maximum_hp = 1000;
    random::LegacyRandom random{1U};
    OL_CHECK(apply_role_medicine_value(ranger, 1, 1, random, {0, 0, 100}) == 403);
    OL_CHECK(actor.hp == 403);
    OL_CHECK(actor.hurt == 0);
    OL_CHECK(actor.physical_power == 58);
    actor.physical_power = 49;
    random.seed(1U);
    OL_CHECK(apply_role_medicine_value(ranger, 1, 1, random, {0, 0, 100}) == 0);
    OL_CHECK(random.state() == 1U);
    OL_CHECK(actor.physical_power == 49);
    actor.medicine = 100;
    actor.physical_power = 60;
    actor.hurt = 120;
    BattleSetup setup{data, ranger, nullptr, configuration, 2};
    OL_CHECK(setup.choose_ai_low_hp_action(0U)->action == BattleAiAction::medicine);
    actor.hurt = 121;
    OL_CHECK(setup.choose_ai_low_hp_action(0U)->action == BattleAiAction::none);
    auto& target = ranger.roles[3U];
    target.hp = 19;
    target.maximum_hp = 1000;
    target.hurt = 120;
    setup.combatants()[1U].words[combatant_word::side] =
        setup.combatants()[0U].words[combatant_word::side];
    OL_CHECK(setup.choose_ai_medicine_target(0U, random)->action == BattleAiAction::medicine);
    target.hurt = 121;
    OL_CHECK(setup.choose_ai_medicine_target(0U, random)->action == BattleAiAction::none);
    actor.medicine = 0;
    target.medicine = 100;
    actor.hurt = 120;
    OL_CHECK(setup.choose_ai_low_hp_action(0U)->action == BattleAiAction::request_medicine);
    actor.hurt = 121;
    OL_CHECK(setup.choose_ai_low_hp_action(0U)->action == BattleAiAction::none);
    OL_CHECK(random.state() == 1U);

    BattleRenderer renderer{data_root, data.battlefield_id()};
    const auto ascii = data_root.read("FONT3.E16");
    const auto big5 = data_root.read("FONT3.C16");
    OL_CHECK(ascii && big5);
    render::Big5GlyphCache glyph_cache{big5.bytes};
    struct DisplayCase {
        std::int64_t value;
        int value_x;
        std::u8string_view text;
    };
    for (const auto entry : std::array{
             DisplayCase{60, 181, u8" 60"},
             DisplayCase{1000, 177, u8"1000"},
             DisplayCase{3'336'027'629'374, 141, u8"3336027629374"},
             DisplayCase{maximum, 117, u8"9223372036854775807"},
             DisplayCase{std::numeric_limits<std::int64_t>::min(), 113, u8"-9223372036854775808"}}) {
        render::IndexedFramebuffer actual;
        actual.clear(0);
        OL_CHECK(renderer.render_party_action_notice(
            PartyAbilityKind::medicine, entry.value, std::nullopt, actual));
        render::IndexedFramebuffer expected;
        const auto background = actual.row(53)[entry.value_x - 66];
        expected.clear(background);
        namespace colors = render::legacy_color::text;
        OL_CHECK(render::draw_text_utf8(expected, entry.value_x - 64, 51, u8"恢復生命",
                                       ascii.bytes, glyph_cache, colors::selected));
        OL_CHECK(render::draw_text_utf8(expected, entry.value_x, 51, entry.text,
                                       ascii.bytes, glyph_cache, colors::notice));
        for (int pixel_y = 51; pixel_y < 67; ++pixel_y) {
            for (int pixel_x = entry.value_x;
                 pixel_x < entry.value_x + static_cast<int>(entry.text.size()) * 8 + 1; ++pixel_x) {
                const auto expected_pixel = expected.row(pixel_y)[pixel_x];
                const auto on_corner = pixel_y == 51 && expected_pixel == background &&
                    pixel_x >= entry.value_x + static_cast<int>(entry.text.size()) * 8 - 1;
                if (!on_corner) {
                    OL_CHECK(actual.row(pixel_y)[pixel_x] == expected_pixel);
                }
            }
        }
        ranger.roles[0U].medicine = entry.value;
        actual.clear(0);
        OL_CHECK(renderer.render_party_ability_selection(
            ranger, std::array<std::uint8_t, 1>{0}, 0U, PartyAbilityKind::medicine, actual));
        expected.clear(actual.row(72)[73]);
        const auto ability_text = entry.value == 60 ? u8"60" : entry.text;
        OL_CHECK(render::draw_text_utf8(expected, 130, 72, ability_text,
                                       ascii.bytes, glyph_cache, colors::selected));
        for (int pixel_y = 72; pixel_y < 88; ++pixel_y) {
            for (int pixel_x = 130; pixel_x < 131 + static_cast<int>(ability_text.size()) * 8; ++pixel_x) {
                OL_CHECK(actual.row(pixel_y)[pixel_x] == expected.row(pixel_y)[pixel_x]);
            }
        }
    }
}

void run_ngplus_hurt_threshold_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    using namespace openlegend::battle;
    namespace colors = render::legacy_color::text;
    struct ColorCase {
        std::int64_t playthrough;
        std::int64_t hurt;
        render::TextColors color;
    };
    BattleData data{data_root, 4};
    BattleRenderer renderer{data_root, data.battlefield_id()};
    const auto ascii = data_root.read("FONT3.E16");
    const auto big5 = data_root.read("FONT3.C16");
    OL_CHECK(ascii && big5);
    render::Big5GlyphCache glyph_cache{big5.bytes};
    for (const auto& entry : std::array{
             ColorCase{1, 33, colors::notice},
             ColorCase{1, 34, colors::moderate_injury},
             ColorCase{1, 66, colors::moderate_injury},
             ColorCase{1, 67, colors::severe_injury},
             ColorCase{2, 33, colors::notice},
             ColorCase{2, 34, colors::moderate_injury},
             ColorCase{2, 66, colors::moderate_injury},
             ColorCase{2, 67, colors::severe_injury},
             ColorCase{3, 0, colors::notice},
             ColorCase{3, 99, colors::severe_injury}}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        model::NewGamePlusConfiguration configuration;
        configuration.enabled = true;
        configuration.maximum_playthroughs = 3;
        BattleSetup setup{data, ranger, nullptr, configuration, entry.playthrough};
        OL_CHECK(setup.valid());
        const auto role_id = setup.combatants()[0U].words[combatant_word::role_id];
        auto& role = ranger.roles[static_cast<std::size_t>(role_id)];
        role.hurt = entry.hurt;
        role.hp = 111;
        role.maximum_hp = 200;
        ranger.header.set_team_member(0U, model::CharacterId{role_id});
        ranger.header.set_team_member(1U, model::CharacterId{3});
        ranger.header.set_team_member(2U, model::CharacterId{-1});
        const auto panel = setup.status_panel_plan(0U);
        OL_CHECK(panel.has_value());
        if (panel.has_value()) {
            OL_CHECK(panel->hurt_color == entry.color);
        }
        for (const auto page : {false, true}) {
            render::IndexedFramebuffer actual;
            actual.clear(0);
            const auto& limits = setup.playthrough_limits();
            OL_CHECK(page ? renderer.render_character_status(ranger, role_id, 0U, actual, limits)
                : renderer.render_character_selection(
                    ranger, 1U, PartySelectionKind::medicine_target, actual, limits));
            if (page) {
                constexpr int value_x = 97;
                constexpr int value_y = 107;
                render::IndexedFramebuffer expected;
                expected.clear(actual.row(value_y)[value_x - 1]);
                OL_CHECK(render::draw_text_utf8(
                    expected, value_x, value_y, u8"111", ascii.bytes, glyph_cache, entry.color));
                for (int pixel_y = value_y; pixel_y < value_y + 17; ++pixel_y) {
                    for (int pixel_x = value_x; pixel_x < value_x + 22; ++pixel_x) {
                        OL_CHECK(actual.row(pixel_y)[pixel_x] == expected.row(pixel_y)[pixel_x]);
                    }
                }
            } else {
                const auto name_bytes = [](const model::RoleState& member) {
                    const auto raw = member.legacy_name();
                    const auto end = std::ranges::find(raw, std::uint8_t{0U});
                    return static_cast<int>(end - raw.begin());
                };
                const auto name_width = 8 * std::max(
                    name_bytes(role), name_bytes(ranger.roles[3U]));
                const auto life_other = std::to_string(ranger.roles[3U].hp) + "/" +
                    std::to_string(ranger.roles[3U].maximum_hp);
                const auto life_width = 8 * static_cast<int>(std::max<std::size_t>(7U, life_other.size()));
                const auto hurt_width = 40 + 8 * static_cast<int>(std::max(
                    std::to_string(role.hurt).size(), std::to_string(ranger.roles[3U].hurt).size()));
                const auto list_width = 12 + name_width + 12 + life_width + 12 + hurt_width + 2;
                const auto left = std::max(0, std::min(70, actual.coordinate_width() - list_width));
                const auto value_x = left + 6 + name_width + 12 + life_width - 8 * 7;
                constexpr int value_y = 52;
                render::IndexedFramebuffer expected;
                expected.clear(actual.row(value_y)[value_x - 1]);
                OL_CHECK(render::draw_text_utf8(
                    expected, value_x, value_y, u8"111/200", ascii.bytes, glyph_cache, entry.color));
                for (int pixel_y = value_y; pixel_y < value_y + 16; ++pixel_y) {
                    for (int pixel_x = value_x; pixel_x < value_x + 56; ++pixel_x) {
                        OL_CHECK(actual.row(pixel_y)[pixel_x] == expected.row(pixel_y)[pixel_x]);
                    }
                }
            }
        }
    }
    struct AiCase {
        std::int64_t playthrough;
        std::int64_t hurt;
        bool chooses_medicine;
    };
    for (const auto& entry : std::array{
             AiCase{1, 40, false}, AiCase{1, 41, true},
             AiCase{2, 40, false}, AiCase{2, 41, true},
             AiCase{3, 0, false}, AiCase{3, 99, true}}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        model::NewGamePlusConfiguration configuration;
        configuration.enabled = true;
        configuration.maximum_playthroughs = 3;
        BattleSetup setup{data, ranger, nullptr, configuration, entry.playthrough};
        const auto actor_id = setup.combatants()[0U].words[combatant_word::role_id];
        const auto target_id = setup.combatants()[1U].words[combatant_word::role_id];
        ranger.roles[static_cast<std::size_t>(actor_id)].medicine = 5'000'000'000'000;
        auto& target = ranger.roles[static_cast<std::size_t>(target_id)];
        target.hurt = entry.hurt;
        target.hp = 200;
        target.maximum_hp = 200;
        setup.combatants()[1U].words[combatant_word::side] =
            setup.combatants()[0U].words[combatant_word::side];
        random::LegacyRandom random{1U};
        const auto choice = setup.choose_ai_medicine_target(0U, random);
        OL_CHECK(choice.has_value());
        if (choice.has_value()) {
            OL_CHECK(choice->action == (entry.chooses_medicine
                ? BattleAiAction::medicine : BattleAiAction::none));
        }
        OL_CHECK(random.state() == 1U);
    }
    for (const auto hurt : {50, 51}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        model::NewGamePlusConfiguration configuration;
        configuration.enabled = true;
        BattleSetup setup{data, ranger, nullptr, configuration, 2};
        const auto actor_id = setup.combatants()[0U].words[combatant_word::role_id];
        auto& actor = ranger.roles[static_cast<std::size_t>(actor_id)];
        actor.hp = actor.maximum_hp = actor.mp = actor.maximum_mp = 200;
        actor.hurt = hurt;
        actor.poison = 0;
        actor.physical_power = 60;
        actor.medicine = 200;
        for (std::size_t slot = 1U; slot < static_cast<std::size_t>(setup.combatant_count()); ++slot) {
            setup.combatants()[slot].words[combatant_word::occupancy_hidden] = 1;
        }
        random::LegacyRandom random{1U};
        const auto prelude = setup.begin_ai_turn(0U);
        OL_CHECK(prelude.has_value());
        if (prelude.has_value()) {
            const auto decision = setup.choose_ai_turn_action(0U, *prelude, random);
            OL_CHECK(decision.has_value());
            if (decision.has_value()) {
                OL_CHECK((decision->choice.action == BattleAiAction::medicine) == (hurt == 51));
                OL_CHECK((random.state() == 1U) == (hurt == 51));
            }
        }
    }
    for (const auto invalid_hurt : std::array<std::int64_t, 2>{
             -1, std::numeric_limits<std::int64_t>::max()}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleSetup setup{data, ranger};
        const auto actor_id = setup.combatants()[0U].words[combatant_word::role_id];
        auto& actor = ranger.roles[static_cast<std::size_t>(actor_id)];
        actor.hp = actor.maximum_hp = 200;
        actor.hurt = invalid_hurt;
        const auto before = ranger.roles;
        const auto words_before = std::vector(setup.combatants().begin(), setup.combatants().end());
        OL_CHECK(!setup.status_panel_plan(0U).has_value());
        render::IndexedFramebuffer actual;
        OL_CHECK(!renderer.render_character_status(
            ranger, actor_id, 0U, actual, setup.playthrough_limits()));
        random::LegacyRandom random{1U};
        const auto prelude = setup.begin_ai_turn(0U);
        OL_CHECK(prelude.has_value());
        if (prelude.has_value()) {
            OL_CHECK(!setup.choose_ai_turn_action(0U, *prelude, random).has_value());
            OL_CHECK(setup.error() == "battle AI low HP hurt ratio is invalid or overflows");
        }
        OL_CHECK(ranger.roles == before);
        OL_CHECK(std::ranges::equal(setup.combatants(), words_before));
        OL_CHECK(random.state() == 1U);
    }
}

void run_ngplus_round_value_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    using namespace openlegend::battle;
    using namespace openlegend::model;
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
    struct Case {
        std::int64_t playthrough;
        std::int64_t hurt;
        std::int16_t first_speed;
        std::int16_t second_speed;
        std::int64_t expected;
    };
    constexpr std::array cases{
        Case{1, 39, 0, 0, 4}, Case{1, 40, 0, 0, 3},
        Case{1, 79, 0, 0, 3}, Case{1, 80, 0, 0, 2},
        Case{2, 39, 0, 0, 4}, Case{2, 40, 0, 0, 3},
        Case{2, 99, 0, 0, 2}, Case{3, 99, 0, 0, 2},
        Case{1, 0, 30, 30, 8}, Case{2, 99, 30, 30, 6},
        Case{2, 99, 32767, 32767, 4370},
        Case{2, 99, -32768, -32768, 0},
    };
    for (const auto& entry : cases) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        NewGamePlusConfiguration configuration;
        configuration.enabled = true;
        configuration.maximum_playthroughs = std::max<std::int64_t>(entry.playthrough, 2);
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger, nullptr, configuration, entry.playthrough};
        OL_CHECK(setup.valid());
        auto& actor = ranger.roles[1U];
        actor.speed = 60;
        actor.hurt = entry.hurt;
        actor.set_word(role_word::equipment_begin, 5);
        actor.set_word(role_word::equipment_begin + 1U, 6);
        ranger.items[5U].set_word(item_word::add_speed, entry.first_speed);
        ranger.items[6U].set_word(item_word::add_speed, entry.second_speed);
        setup.combatants()[0U].words[combatant_word::occupancy_hidden] = 1;
        const auto roles_before = ranger.roles;
        OL_CHECK(setup.prepare_round());
        OL_CHECK(setup.combatants()[0U].round_value == entry.expected);
        OL_CHECK(setup.combatants()[0U].words[combatant_word::role_id] == 1);
        OL_CHECK(ranger.roles == roles_before);
    }
    for (const auto invalid_hurt : {std::int64_t{-1}, maximum}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        setup.combatants()[0U].round_value = 5'000'000'000'000;
        setup.combatants()[1U].round_value = 6'000'000'000'000;
        ranger.roles[3U].hurt = invalid_hurt;
        const auto before = std::vector(setup.combatants().begin(), setup.combatants().end());
        const auto roles_before = ranger.roles;
        OL_CHECK(!setup.prepare_round());
        OL_CHECK(setup.error() == "battle round hurt penalty is invalid or overflows");
        OL_CHECK(std::ranges::equal(setup.combatants(), before));
        OL_CHECK(ranger.roles == roles_before);
    }
    for (const auto failure : {0, 1, 2}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 51};
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.combatant_count() >= 3);
        const auto count = static_cast<std::size_t>(setup.combatant_count());
        for (std::size_t slot = 0; slot < count; ++slot) {
            auto& combatant = setup.combatants()[slot];
            combatant.words[combatant_word::role_id] = static_cast<std::int16_t>(slot);
            combatant.round_value = 5'000'000'000'000 + static_cast<std::int64_t>(slot);
            auto& role = ranger.roles[slot];
            role.speed = static_cast<std::int64_t>(slot % 4U) * 10;
            role.set_word(role_word::equipment_begin, -1);
            role.set_word(role_word::equipment_begin + 1U, -1);
        }
        auto& last_role = ranger.roles[count - 1U];
        last_role.set_word(role_word::equipment_begin, failure == 0 ? 200 : 5);
        if (failure != 0) {
            last_role.speed = failure == 1 ? maximum : minimum;
            ranger.items[5U].set_word(item_word::add_speed, failure == 1 ? 1 : -1);
        }
        const auto before = std::vector(setup.combatants().begin(), setup.combatants().end());
        const auto occupancy_before = std::vector(data.occupancy().begin(), data.occupancy().end());
        const auto roles_before = ranger.roles;
        OL_CHECK(!setup.sort_by_effective_speed());
        OL_CHECK(setup.error() == (failure == 0
            ? "battle equipment id is outside ranger item records"
            : "battle effective speed overflows"));
        OL_CHECK(std::ranges::equal(setup.combatants(), before));
        OL_CHECK(std::ranges::equal(data.occupancy(), occupancy_before));
        OL_CHECK(ranger.roles == roles_before);
    }
    for (const auto value : std::array<std::int64_t, 4>{6, 65536, 5'000'000'000'000, maximum}) {
        for (const auto player : {true, false}) {
            auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
            BattleData data{data_root, 4};
            BattleSetup setup{data, ranger};
            ranger.roles[1U].speed = 60;
            ranger.roles[1U].physical_power = 77;
            setup.combatants()[0U].round_value = value;
            const auto availability = setup.player_action_availability(0U);
            OL_CHECK(availability.has_value());
            OL_CHECK(availability->available[0U] == 1);
            auto selection = setup.begin_player_movement_selection(0U);
            OL_CHECK(selection.has_value());
            OL_CHECK(selection->path_limit == value);
            std::optional<BattlePathCoord> adjacent;
            for (std::int16_t y = 0; y < 64 && !adjacent.has_value(); ++y) {
                for (std::int16_t x = 0; x < 64; ++x) {
                    if (selection->pathing.value({x, y}) == 1) {
                        adjacent = BattlePathCoord{x, y};
                        break;
                    }
                }
            }
            OL_CHECK(adjacent.has_value());
            if (!adjacent.has_value()) {
                continue;
            }
            if (value > 1000) {
                BattleRenderState state;
                state.path_limit = value;
                const auto plan = setup.battle_render_plan(state, selection->pathing.values());
                state.path_limit = 1000;
                const auto reference = setup.battle_render_plan(state, selection->pathing.values());
                OL_CHECK(plan.has_value());
                OL_CHECK(reference.has_value());
                OL_CHECK(fnv1a_render_plan(*plan) == fnv1a_render_plan(*reference));
            }
            std::optional<BattleAiMovementStep> step;
            if (player) {
                selection->cursor = *adjacent;
                OL_CHECK(setup.apply_cursor_selection(*selection, BattleCursorSelectionAction::activate) ==
                         BattleCursorSelectionResult::selected);
                auto plan = setup.finish_player_movement_selection(*selection);
                OL_CHECK(plan.has_value());
                step = setup.advance_player_movement(*plan);
            } else {
                auto plan = setup.begin_ai_movement_plan(0U, -1, *adjacent, 3, 0);
                OL_CHECK(plan.has_value());
                OL_CHECK(plan->preliminary_within_turn_range);
                step = setup.advance_ai_movement(*plan);
            }
            OL_CHECK(step.has_value());
            OL_CHECK(step->remaining_round_value == value - 1);
            OL_CHECK(setup.combatants()[0U].round_value == value - 1);
            OL_CHECK(step->physical_power == (value == 6 ? 76 : 77));
            OL_CHECK(setup.combatants()[0U].words[combatant_word::x] == adjacent->x);
            OL_CHECK(setup.combatants()[0U].words[combatant_word::y] == adjacent->y);
        }
    }
    for (const auto physical_failure : {false, true}) {
        auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
        BattleData data{data_root, 4};
        BattleSetup setup{data, ranger};
        auto& actor = setup.combatants()[0U];
        actor.round_value = physical_failure ? 6 : minimum;
        ranger.roles[1U].speed = 60;
        ranger.roles[1U].physical_power = physical_failure ? minimum : 77;
        const BattlePathCoord source{actor.words[combatant_word::x], actor.words[combatant_word::y]};
        BattlePathing pathing{data};
        pathing.build(source, BattlePathMode::movement);
        std::optional<BattlePathCoord> adjacent;
        for (std::int16_t y = 0; y < 64 && !adjacent.has_value(); ++y) {
            for (std::int16_t x = 0; x < 64; ++x) {
                if (pathing.value({x, y}) == 1) {
                    adjacent = BattlePathCoord{x, y};
                    break;
                }
            }
        }
        OL_CHECK(adjacent.has_value());
        if (!adjacent.has_value()) {
            continue;
        }
        if (!physical_failure) {
            OL_CHECK(!setup.begin_ai_movement_plan(0U, -1, *adjacent, 0, 0).has_value());
        }
        OL_CHECK(pathing.mark_shortest_path(source, *adjacent));
        const auto before = std::vector(setup.combatants().begin(), setup.combatants().end());
        const auto occupancy_before = std::vector(data.occupancy().begin(), data.occupancy().end());
        const auto path_before = std::vector(pathing.values().begin(), pathing.values().end());
        const auto roles_before = ranger.roles;
        OL_CHECK(!setup.move_one_marked_step(pathing, 0U).has_value());
        OL_CHECK(setup.error() == (physical_failure
            ? "battle movement physical power overflows"
            : "battle movement round value overflows"));
        OL_CHECK(std::ranges::equal(setup.combatants(), before));
        OL_CHECK(std::ranges::equal(data.occupancy(), occupancy_before));
        OL_CHECK(std::ranges::equal(pathing.values(), path_before));
        OL_CHECK(ranger.roles == roles_before);
    }
}

void run_all_definition_tests(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    auto ranger = make_ranger({0, 1, 2, 3, 4, 5});
    for (std::int16_t battle_id = 0; battle_id < 140; ++battle_id) {
        BattleData data{data_root, battle_id};
        OL_CHECK(data.valid());
        OL_CHECK(data.definition().size() == kBattleDefinitionWords);
        OL_CHECK(data.battlefield().size() == kBattlefieldWords);
        OL_CHECK(data.occupancy().size() == kBattleOccupancyCells);
        OL_CHECK(data.music_id() >= 0 && data.music_id() < 24);
        BattleSetup setup{data, ranger};
        OL_CHECK(setup.valid());
        if (setup.waiting_for_party_selection()) {
            for (std::size_t step = 0U; step < setup.party_prefix_length(); ++step) {
                OL_CHECK(setup.apply(PartySelectionAction::next) == PartySelectionResult::changed);
            }
            OL_CHECK(setup.apply(PartySelectionAction::activate) == PartySelectionResult::complete);
        }
        OL_CHECK(setup.valid());
        OL_CHECK(!setup.waiting_for_party_selection());
        OL_CHECK(setup.combatant_count() > 0);
        OL_CHECK(setup.combatant_count() <= static_cast<std::int16_t>(kBattleCombatantCount));
    }

    const BattleData negative{data_root, -1};
    const BattleData past_end{data_root, 140};
    OL_CHECK(!negative.valid());
    OL_CHECK(!past_end.valid());
}

void run_shared_menu_item_helper_check(const openlegend::resource::DataRoot&) {
    run_shared_menu_item_helper_test();
}

void run_ngplus_speed_domain_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    using namespace openlegend::battle;
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
    constexpr std::int64_t wide = 5'000'000'000'000;
    struct SpeedCase {
        std::int64_t before;
        std::int16_t delta;
        std::optional<std::int64_t> after;
    };
    constexpr std::array<SpeedCase, 8> cases{{
        {95, 5, 100}, {100, 1, 101}, {0, -1, -1}, {0, 0, 0},
        {wide, 1, wide + 1}, {maximum - 1, 1, maximum},
        {maximum, 1, std::nullopt}, {minimum, -1, std::nullopt},
    }};
    BattleData data{data_root, 4};
    OL_CHECK(data.valid());
    for (const auto enabled : {false, true}) {
        model::NewGamePlusConfiguration configuration;
        configuration.enabled = enabled;
        for (const auto playthrough : std::array<std::int64_t, 3>{1, 2, 999}) {
            if (!enabled && playthrough != 1) {
                continue;
            }
            const auto limits = model::calculate_playthrough_limits(configuration, playthrough).value();
            for (const auto& test : cases) {
                for (const auto mode : {0, 1, 2, 3}) {
                    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
                    auto& role = ranger.roles[1U];
                    role.speed = test.before;
                    role.hp = 100;
                    role.maximum_hp = 999;
                    role.hurt = 0;
                    role.attack = 300;
                    role.taking_items[0U] = model::ItemId{19};
                    role.taking_counts[0U] = 2;
                    ranger.header.set_inventory(0U, model::ItemId{19}, 2);
                    auto& item = ranger.items[19U];
                    item = {};
                    item.set_word(model::item_word::item_type, 3);
                    item.set_word(model::item_word::add_hp, 100);
                    item.set_word(model::item_word::add_attack, 10);
                    item.set_word(model::item_word::add_speed, test.delta);
                    BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
                    OL_CHECK(setup.valid());
                    setup.combatants()[0U].words[combatant_word::side] = mode == 2 ? 1 : 0;
                    const auto roles_before = ranger.roles;
                    const auto header_before = ranger.header;
                    const auto combatant_before = setup.combatants()[0U];
                    const BattleAiChoice choice{
                        .action = BattleAiAction::item, .target_slot = 0,
                        .item_source = mode == 2 ? BattleAiItemSource::carried : BattleAiItemSource::inventory,
                        .item_slot = 0};
                    random::LegacyRandom random{1U};
                    const auto result = mode == 0 ? setup.apply_player_item_effect(0U, 0U, random)
                        : mode == 3 ? apply_role_item_effect(
                            ranger, 1, 1, 19, random, limits, data.original_maximum_hp(), enabled)
                        : setup.apply_ai_item_effect(0U, choice, random);
                    const auto accepted = test.after.has_value() &&
                        (!enabled || (*test.after >= 0 && *test.after <= 100));
                    OL_CHECK(result.has_value() == accepted);
                    if (!accepted) {
                        OL_CHECK(ranger.roles == roles_before);
                        OL_CHECK(ranger.header == header_before);
                        OL_CHECK(setup.combatants()[0U] == combatant_before);
                        OL_CHECK(random.state() == 1U);
                    } else {
                        OL_CHECK(role.speed == *test.after);
                        OL_CHECK(role.hp == 208);
                        OL_CHECK(role.attack == 310);
                        OL_CHECK(random.state() == 1'103'527'590U);
                        OL_CHECK(ranger.header.inventory_count(0U) == (mode == 1 ? 1 : 2));
                        OL_CHECK(role.taking_counts[0U] == (mode == 2 ? 1 : 2));
                    }
                }
                auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
                auto& role = ranger.roles[1U];
                role.iq = 0;
                role.speed = test.before;
                role.attack = 100;
                role.practice_item = model::ItemId{0};
                role.item_experience = 14;
                auto& item = ranger.items[0U];
                item = {};
                item.set_word(model::item_word::item_type, 2);
                item.set_word(model::item_word::magic_id, -1);
                item.set_word(model::item_word::need_experience, 1);
                item.set_word(model::item_word::add_attack, 5);
                item.set_word(model::item_word::add_speed, test.delta);
                BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
                OL_CHECK(setup.valid());
                const auto before = ranger.roles;
                const auto result = setup.apply_battle_practice(1U, true);
                OL_CHECK(result.has_value() == test.after.has_value());
                if (test.after.has_value() && result.has_value()) {
                    OL_CHECK(result->practiced);
                    OL_CHECK(role.speed == std::clamp(*test.after, std::int64_t{0}, std::int64_t{100}));
                    OL_CHECK(role.attack == 105);
                    OL_CHECK(role.item_experience == 0);
                    OL_CHECK((configuration.enabled ? role.no_magic_count.at(0) == 1
                                                    : !role.no_magic_count.contains(0)));
                } else {
                    OL_CHECK(ranger.roles == before);
                }
            }
            for (const auto speed : std::array<std::int64_t, 5>{0, 99, 100, maximum - 1, maximum}) {
                auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
                auto& role = ranger.roles[1U];
                role.iq = 0;
                role.level = 1;
                role.experience = 50;
                role.speed = speed;
                role.attack = 100;
                role.defence = 100;
                role.medicine = 0;
                role.use_poison = 0;
                role.detoxification = 0;
                role.fist = 0;
                role.sword = 0;
                role.knife = 0;
                role.hidden_weapon = 0;
                BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
                OL_CHECK(setup.valid());
                const auto before = ranger.roles;
                random::LegacyRandom random{1U};
                const auto result = setup.apply_battle_level_up(1U, true, random);
                OL_CHECK(result.has_value() == (speed != maximum));
                if (speed == maximum) {
                    OL_CHECK(ranger.roles == before);
                    OL_CHECK(random.state() == 1U);
                } else if (result.has_value()) {
                    OL_CHECK(result->changed);
                    OL_CHECK(result->growth_roll == 1);
                    OL_CHECK(role.level == 2);
                    OL_CHECK(role.speed == (speed == 0 ? 1 : 100));
                    OL_CHECK(role.attack == 101 && role.defence == 101);
                    OL_CHECK(random.state() == 662'824'084U);
                }
            }
        }
    }
}

void run_ngplus_attack_finish_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    using namespace openlegend::battle;
    constexpr std::int64_t wide = 5'000'000'000'000;
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
    struct FinishCase {
        std::int64_t before;
        std::optional<std::int64_t> after;
    };
    constexpr std::array<FinishCase, 15> cases{{
        {0, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 1}, {100, 97},
        {32768, 32765}, {65536, 65533}, {wide, wide - 3}, {maximum, maximum - 3},
        {-32768, 0}, {std::numeric_limits<std::int32_t>::min(), 0}, {minimum + 3, 0},
        {minimum + 2, std::nullopt}, {minimum, std::nullopt},
    }};
    BattleData data{data_root, 4};
    OL_CHECK(data.valid());
    for (const auto enabled : {false, true}) {
        model::NewGamePlusConfiguration configuration;
        configuration.enabled = enabled;
        for (const auto playthrough : std::array<std::int64_t, 3>{1, 2, 999}) {
            if (!enabled && playthrough != 1) {
                continue;
            }
            for (const auto& test : cases) {
                auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
                BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
                OL_CHECK(setup.valid());
                const auto role_id = static_cast<std::size_t>(
                    setup.combatants()[0U].words[combatant_word::role_id]);
                auto& role = ranger.roles[role_id];
                role.physical_power = test.before;
                const auto before = ranger.roles;
                const auto actor_before = setup.combatants()[0U];
                OL_CHECK(setup.finish_attack(0U) == test.after.has_value());
                if (test.after) {
                    auto expected = before;
                    expected[role_id].physical_power = *test.after;
                    OL_CHECK(ranger.roles == expected);
                } else {
                    OL_CHECK(ranger.roles == before);
                }
                OL_CHECK(setup.combatants()[0U] == actor_before);
            }
            auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
            BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
            OL_CHECK(setup.valid());
            const auto before = ranger.roles;
            const auto actor_before = setup.combatants()[0U];
            for (const auto slot : {setup.combatants().size(), std::numeric_limits<std::size_t>::max()}) {
                OL_CHECK(!setup.finish_attack(slot));
                OL_CHECK(ranger.roles == before);
                OL_CHECK(setup.combatants()[0U] == actor_before);
            }
            for (const auto invalid_id : std::array<std::int16_t, 2>{
                     -1, static_cast<std::int16_t>(ranger.roles.size())}) {
                setup.combatants()[0U].words[combatant_word::role_id] = invalid_id;
                const auto invalid_actor = setup.combatants()[0U];
                OL_CHECK(!setup.finish_attack(0U));
                OL_CHECK(ranger.roles == before);
                OL_CHECK(setup.combatants()[0U] == invalid_actor);
            }
        }
    }
}

void run_ngplus_fixed_technique_writes_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    using namespace openlegend::battle;
    constexpr std::int64_t wide = 5'000'000'000'000;
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
    struct LevelCase {
        std::int64_t before;
        std::array<std::int64_t, 3> after;
        std::uint32_t random_state;
    };
    constexpr std::array<LevelCase, 6> level_cases{{
        {0, {0, 0, 0}, 662'824'084U},
        {20, {20, 20, 20}, 662'824'084U},
        {21, {21, 22, 22}, 2'516'284'547U},
        {99, {99, 100, 100}, 2'516'284'547U},
        {100, {100, 100, 100}, 2'516'284'547U},
        {wide, {100, 100, 100}, 2'516'284'547U},
    }};
    struct PracticeCase {
        std::int64_t before;
        std::int16_t delta;
        std::optional<std::int64_t> after;
    };
    constexpr std::array<PracticeCase, 12> practice_cases{{
        {0, -1, 0}, {0, 0, 0}, {20, 1, 21}, {99, 1, 100},
        {99, 2, 100}, {100, 1, 100}, {101, -1, 100}, {101, 0, 100},
        {wide, 0, 100}, {maximum, 0, 100},
        {maximum, 1, std::nullopt}, {minimum, -1, std::nullopt},
    }};
    BattleData data{data_root, 4};
    OL_CHECK(data.valid());
    for (const auto enabled : {false, true}) {
        model::NewGamePlusConfiguration configuration;
        configuration.enabled = enabled;
        for (const auto playthrough : std::array<std::int64_t, 3>{1, 2, 999}) {
            if (!enabled && playthrough != 1) {
                continue;
            }
            {
                auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
                auto& role = ranger.roles[1U];
                role.iq = 0;
                role.level = 1;
                role.experience = 49;
                role.fist = wide;
                role.sword = wide;
                role.knife = wide;
                role.unusual = maximum;
                role.practice_item = model::ItemId{0};
                role.item_experience = 13;
                auto& item = ranger.items[0U];
                item = {};
                item.set_word(item_word::item_type, 2);
                item.set_word(item_word::magic_id, -1);
                item.set_word(item_word::need_experience, 1);
                BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
                OL_CHECK(setup.valid());
                const auto before = ranger.roles;
                random::LegacyRandom random{1U};
                const auto level = setup.apply_battle_level_up(1U, true, random);
                OL_CHECK(level && !level->changed);
                OL_CHECK(ranger.roles == before);
                OL_CHECK(random.state() == 1U);
                const auto practice = setup.apply_battle_practice(1U, true);
                OL_CHECK(practice && !practice->practiced);
                OL_CHECK(ranger.roles == before);
            }
            for (const auto target_level : std::array<std::int64_t, 2>{2, 60}) {
                for (const auto& test : level_cases) {
                    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
                    auto& role = ranger.roles[1U];
                    role.iq = 0;
                    role.level = 1;
                    role.experience = model::level_experience_requirement(
                        data.experience_thresholds(), target_level).value();
                    role.medicine = 0;
                    role.use_poison = 0;
                    role.detoxification = 0;
                    role.fist = test.before;
                    role.sword = test.before;
                    role.knife = test.before;
                    role.unusual = maximum;
                    role.hidden_weapon = wide;
                    role.attack = wide;
                    role.defence = wide;
                    BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
                    OL_CHECK(setup.valid());
                    const auto role_before = role;
                    random::LegacyRandom random{1U};
                    const auto result = setup.apply_battle_level_up(1U, true, random);
                    OL_CHECK(result && result->changed && result->new_level == target_level);
                    OL_CHECK(role.fist == test.after[0U]);
                    OL_CHECK(role.sword == test.after[1U]);
                    OL_CHECK(role.knife == test.after[2U]);
                    OL_CHECK(role.unusual == maximum);
                    OL_CHECK(role.attack == wide + target_level - 1);
                    OL_CHECK(role.defence == wide + target_level - 1);
                    OL_CHECK(role.hidden_weapon == wide + (test.before > 20 ? 2 : 0));
                    OL_CHECK(random.state() == test.random_state);
                    const auto after = role;
                    const auto no_change = setup.apply_battle_level_up(1U, true, random);
                    OL_CHECK(no_change && !no_change->changed);
                    OL_CHECK(role == after);
                    OL_CHECK(random.state() == test.random_state);
                    OL_CHECK(role.unusual == role_before.unusual);
                }
            }
            for (const auto field : {&model::RoleState::fist,
                     &model::RoleState::sword, &model::RoleState::knife}) {
                auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
                auto& role = ranger.roles[1U];
                role.iq = 0;
                role.level = 1;
                role.experience = 50;
                role.medicine = 0;
                role.use_poison = 0;
                role.detoxification = 0;
                role.fist = 0;
                role.sword = 0;
                role.knife = 0;
                role.*field = maximum;
                BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
                OL_CHECK(setup.valid());
                const auto before = ranger.roles;
                random::LegacyRandom random{0xFFFFFFFFU};
                OL_CHECK(!setup.apply_battle_level_up(1U, true, random));
                OL_CHECK(ranger.roles == before);
                OL_CHECK(random.state() == 0xFFFFFFFFU);
            }
            for (const auto word : {role_word::fist, role_word::sword, role_word::knife, role_word::unusual}) {
                auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
                auto& role = ranger.roles[1U];
                role.iq = 0;
                role.practice_item = model::ItemId{0};
                role.item_experience = 14;
                role.fist = 99;
                role.sword = 99;
                role.knife = 99;
                role.unusual = 99;
                role.set_word(word, maximum);
                auto& item = ranger.items[0U];
                item = {};
                item.set_word(item_word::item_type, 2);
                item.set_word(item_word::magic_id, -1);
                item.set_word(item_word::need_experience, 1);
                item.set_word(item_word::add_fist, 1);
                item.set_word(item_word::add_sword, 1);
                item.set_word(item_word::add_knife, 1);
                item.set_word(item_word::add_unusual, 1);
                BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
                OL_CHECK(setup.valid());
                const auto before = ranger.roles;
                OL_CHECK(!setup.apply_battle_practice(1U, true));
                OL_CHECK(ranger.roles == before);
            }
            for (const auto& test : practice_cases) {
                auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
                auto& role = ranger.roles[1U];
                role.iq = 0;
                role.practice_item = model::ItemId{0};
                role.item_experience = 14;
                role.fist = test.before;
                role.sword = test.before;
                role.knife = test.before;
                role.unusual = test.before;
                role.attack = wide;
                role.hidden_weapon = wide;
                role.attack_with_poison = wide;
                auto& item = ranger.items[0U];
                item = {};
                item.set_word(item_word::item_type, 2);
                item.set_word(item_word::magic_id, -1);
                item.set_word(item_word::need_experience, 1);
                item.set_word(item_word::add_fist, test.delta);
                item.set_word(item_word::add_sword, test.delta);
                item.set_word(item_word::add_knife, test.delta);
                item.set_word(item_word::add_unusual, test.delta);
                item.set_word(item_word::add_attack, 5);
                item.set_word(item_word::add_hidden_weapon, 7);
                item.set_word(item_word::add_attack_with_poison, 9);
                BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
                OL_CHECK(setup.valid());
                const auto before = ranger.roles;
                const auto result = setup.apply_battle_practice(1U, true);
                OL_CHECK(result.has_value() == test.after.has_value());
                if (result && test.after) {
                    OL_CHECK(result->practiced);
                    OL_CHECK(role.fist == *test.after);
                    OL_CHECK(role.sword == *test.after);
                    OL_CHECK(role.knife == *test.after);
                    OL_CHECK(role.unusual == *test.after);
                    OL_CHECK(role.attack == wide + 5);
                    OL_CHECK(role.hidden_weapon == wide + 7);
                    OL_CHECK(role.attack_with_poison == wide + 9);
                    OL_CHECK(role.item_experience == 0);
                    OL_CHECK((enabled ? role.no_magic_count.at(0) == 1
                              : !role.no_magic_count.contains(0)));
                } else {
                    OL_CHECK(ranger.roles == before);
                }
            }
        }
    }
}

void run_ngplus_support_finish_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend::battle;
    constexpr auto wide = std::int64_t{5'000'000'000'000};
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
    struct FinishCase {
        std::int64_t physical_power;
        std::int64_t reward;
        std::optional<std::int64_t> expected_power;
        std::int16_t invalid_role_slot{-1};
        bool invalid_actor_slot{};
    };
    const std::array cases{
        FinishCase{0, wide, 0},
        FinishCase{1, wide, 0},
        FinishCase{2, wide, 0},
        FinishCase{3, wide, 1},
        FinishCase{100, wide, 98},
        FinishCase{32767, wide, 32765},
        FinishCase{32768, wide, 32766},
        FinishCase{wide, wide, wide - 2},
        FinishCase{maximum, maximum - 1, maximum - 2},
        FinishCase{-32768, wide, 0},
        FinishCase{minimum + 2, wide, 0},
        FinishCase{minimum, wide, std::nullopt},
        FinishCase{minimum + 1, wide, std::nullopt},
        FinishCase{100, maximum, std::nullopt},
        FinishCase{100, wide, std::nullopt, 0},
        FinishCase{100, wide, std::nullopt, 1},
        FinishCase{100, wide, std::nullopt, -1, true},
    };
    const std::array finish_actions{
        &BattleSetup::finish_poison_action,
        &BattleSetup::finish_detox_action,
        &BattleSetup::finish_medicine_action,
    };
    for (const bool enabled : {false, true}) {
        openlegend::model::NewGamePlusConfiguration configuration;
        configuration.enabled = enabled;
        for (const std::int64_t playthrough : {1, 2, 999}) {
            if (!enabled && playthrough != 1) {
                continue;
            }
            for (const auto finish_action : finish_actions) {
                for (const auto& test_case : cases) {
                    auto ranger = make_ranger({0, 2, 3, -1, -1, -1});
                    BattleData data{data_root, 4};
                    BattleSetup setup{data, ranger, nullptr, configuration, playthrough};
                    OL_CHECK(setup.valid());
                    OL_CHECK(setup.combatant_count() == 2);
                    if (!setup.valid() || setup.combatant_count() != 2) {
                        return;
                    }
                    const auto actor_role = static_cast<std::size_t>(
                        setup.combatants()[0U].words[combatant_word::role_id]);
                    ranger.roles[actor_role].physical_power = test_case.physical_power;
                    setup.combatants()[0U].reward_experience = test_case.reward;
                    if (test_case.invalid_role_slot >= 0) {
                        setup.combatants()[static_cast<std::size_t>(test_case.invalid_role_slot)]
                            .words[combatant_word::role_id] = -1;
                    }
                    auto expected_roles = ranger.roles;
                    std::vector<BattleCombatant> expected_combatants{
                        setup.combatants().begin(), setup.combatants().end()};
                    for (std::size_t slot = 0U; slot < 2U; ++slot) {
                        setup.combatants()[slot].words[combatant_word::sprite] = -123;
                    }
                    if (test_case.expected_power.has_value()) {
                        expected_roles[actor_role].physical_power = *test_case.expected_power;
                        expected_combatants[0U].words[combatant_word::action_done] = 1;
                        expected_combatants[0U].reward_experience = test_case.reward + 1;
                    } else {
                        std::ranges::copy(setup.combatants(), expected_combatants.begin());
                    }
                    const auto actor_slot = test_case.invalid_actor_slot ? 2U : 0U;
                    OL_CHECK((setup.*finish_action)(actor_slot) ==
                        test_case.expected_power.has_value());
                    OL_CHECK(ranger.roles == expected_roles);
                    OL_CHECK(std::ranges::equal(setup.combatants(), expected_combatants));
                    if (!test_case.expected_power.has_value() && !test_case.invalid_actor_slot) {
                        OL_CHECK(!setup.valid());
                        OL_CHECK(!setup.error().empty());
                    }
                }
            }
        }
    }
}

void run_wide_character_status_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    namespace colors = render::legacy_color::text;
    auto ranger = make_ranger({0, -1, -1, -1, -1, -1});
    auto& role = ranger.roles[0U];
    role = model::RoleState{};
    role.level = 1;
    role.hp = role.maximum_hp = 100;
    role.mp = role.maximum_mp = 100;
    role.physical_power = 100;
    role.equipment.fill(model::ItemId{-1});
    role.practice_item = model::ItemId{-1};
    const auto ordinary = role;
    battle::BattleRenderer renderer{data_root, 0};
    OL_CHECK(renderer.valid());
    OL_CHECK(renderer.character_status_page_count(ranger, 0) == 3U);
    role.medicine = 999;
    OL_CHECK(renderer.character_status_page_count(ranger, 0) == 3U);
    role.medicine = 1000;
    OL_CHECK(renderer.character_status_page_count(ranger, 0) == 3U);
    role = ordinary;
    role.attack = 999;
    role.equipment[0U] = model::ItemId{1};
    ranger.items[1U].set_word(model::item_word::add_attack, 1);
    OL_CHECK(renderer.character_status_page_count(ranger, 0) == 3U);
    role = ordinary;
    role.magic_ids[0U] = model::MagicId{1};
    role.magic_levels[0U] = 9900;
    OL_CHECK(renderer.character_status_page_count(ranger, 0) == 3U);
    role = ordinary;
    role.practice_item = model::ItemId{5};
    auto& manual = ranger.items[5U];
    manual.set_word(model::item_word::magic_id, -1);
    manual.set_word(model::item_word::need_experience, 10000);
    OL_CHECK(renderer.character_status_page_count(ranger, 0) == 3U);
    const auto before = role;
    const auto limits = *model::calculate_playthrough_limits({}, 1);
    render::IndexedFramebuffer actual;
    for (std::uint8_t page = 0U; page < 3U; ++page) {
        actual.clear(0);
        OL_CHECK(renderer.render_character_status(ranger, 0, page, actual, limits));
        OL_CHECK(fnv1a_bytes(actual.pixels()) !=
                 fnv1a_bytes(render::IndexedFramebuffer{}.pixels()));
    }
    OL_CHECK(!renderer.render_character_status(ranger, 0, 3U, actual, limits));
    OL_CHECK(role == before);
}

void run_wide_medicine_selection_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    namespace colors = render::legacy_color::text;
    auto ranger = make_ranger({0, 1, 2, 3, 4, 5});
    constexpr std::array<std::int64_t, 6> health{9223372036854775807LL, 5000000000000LL, 1000, 1, 999, 4000000000000LL};
    constexpr std::array<std::u8string_view, 6> health_text{
        u8"9223372036854775807", u8"5000000000000", u8"1000", u8"1", u8"999", u8"4000000000000"};
    for (std::size_t slot = 0U; slot < health.size(); ++slot) {
        ranger.roles[slot].hp = health[slot];
        ranger.roles[slot].maximum_hp = std::numeric_limits<std::int64_t>::max();
        ranger.roles[slot].hurt = 0;
    }
    const auto limits = *model::calculate_playthrough_limits({}, 1);
    ranger.roles[1U].hurt = limits.hurt_ratio_denominator;
    const auto before = ranger.roles;
    battle::BattleRenderer renderer{data_root, 0};
    OL_CHECK(renderer.valid());
    render::IndexedFramebuffer actual;
    const auto matches_number = [&](const int row, const std::u8string_view text, const render::TextColors color) {
        render::IndexedFramebuffer expected;
        OL_CHECK(renderer.draw_box(expected, 0, 27, 320U, 173U));
        OL_CHECK(renderer.draw_text_utf8(expected, 152, row, text, color));
        for (int offset = 0; offset < 16; ++offset) {
            if (!std::equal(actual.row(row + offset) + 152, actual.row(row + offset) + 305,
                    expected.row(row + offset) + 152)) {
                return false;
            }
        }
        return true;
    };
    for (std::size_t count = 1U; count <= health.size(); ++count) {
        for (std::size_t slot = 0U; slot < health.size(); ++slot) {
            ranger.header.set_team_member(slot, model::CharacterId{
                static_cast<std::int16_t>(slot < count ? static_cast<int>(slot) : -1)});
        }
        for (std::size_t cursor = 0U; cursor < count; ++cursor) {
            actual.clear(0);
            OL_CHECK(renderer.render_character_selection(
                ranger, cursor, battle::PartySelectionKind::medicine_target, actual, limits));
            const auto begin = cursor / 3U * 3U;
            for (std::size_t slot = begin; slot < std::min(begin + 3U, count); ++slot) {
                const auto row = 34 + 51 * static_cast<int>(slot - begin);
                OL_CHECK(matches_number(row + 17, health_text[slot],
                    slot == cursor ? colors::selected
                        : slot == 1U ? colors::severe_injury : colors::notice));
                OL_CHECK(matches_number(row + 34, u8"9223372036854775807",
                    slot == cursor ? colors::selected : colors::menu_normal));
            }
        }
    }
    OL_CHECK(!renderer.render_character_selection(
        ranger, 6U, battle::PartySelectionKind::medicine_target, actual, limits));
    OL_CHECK(ranger.roles == before);
}

void run_wide_damage_text_test(const openlegend::resource::DataRoot& data_root) {
    using namespace openlegend;
    battle::BattleRenderer renderer{data_root, 0};
    OL_CHECK(renderer.valid());
    OL_CHECK(renderer.load_battle_assets());
    struct PositionCase {
        int width;
        int source;
        bool expect_visible;
    };
    constexpr std::array positions{
        PositionCase{320, 0, true}, PositionCase{320, 127, true}, PositionCase{320, 200, true},
        PositionCase{320, 280, true}, PositionCase{640, 480, true}, PositionCase{640, 600, true},
        PositionCase{320, -16, true}, PositionCase{320, 312, false}, PositionCase{320, 320, false}};
    for (const auto& position : positions) {
        for (const auto sign : {std::int16_t{-1}, std::int16_t{1}}) {
            render::IndexedFramebuffer actual{position.width, 200};
            const auto actual_coordinates = actual.use_native_coordinates();
            const auto colors = render::legacy_color::text::battle_damage_numbers[sign < 0 ? 1U : 4U];
            battle::BattleRenderPlan plan;
            plan.commands.push_back({.kind = battle::BattleRenderCommandKind::damage_text,
                .screen_x = position.source, .screen_y = 50, .overlay_variant = sign,
                .style = std::bit_cast<std::int16_t>(colors.legacy_packed()),
                .value = std::numeric_limits<std::int64_t>::max()});
            OL_CHECK(renderer.render(plan, actual));
            const auto has_fg = std::ranges::any_of(actual.pixels(), [colors](const std::uint8_t pixel) {
                return pixel == colors.foreground;
            });
            OL_CHECK(has_fg == position.expect_visible);
            OL_CHECK(std::ranges::all_of(actual.pixels(), [colors](const std::uint8_t pixel) {
                return pixel == 0U || pixel == colors.foreground || pixel == colors.right_shadow;
            }));
            const auto wide_hash = fnv1a_bytes(actual.pixels());
            actual.clear(0);
            plan.commands[0U].value = 123;
            OL_CHECK(renderer.render(plan, actual));
            if (position.expect_visible) {
                OL_CHECK(fnv1a_bytes(actual.pixels()) != wide_hash);
            }
        }
    }
    for (const auto [width, left_x, right_x] : std::array{
             std::tuple{320, 220, 280}, std::tuple{640, 540, 600}}) {
        render::IndexedFramebuffer first{width, 200};
        render::IndexedFramebuffer second{width, 200};
        const auto first_coords = first.use_native_coordinates();
        const auto second_coords = second.use_native_coordinates();
        const auto colors = render::legacy_color::text::battle_damage_numbers[4U];
        battle::BattleRenderPlan plan;
        plan.commands.push_back({.kind = battle::BattleRenderCommandKind::damage_text,
            .screen_x = left_x, .screen_y = 50, .overlay_variant = 1,
            .style = std::bit_cast<std::int16_t>(colors.legacy_packed()),
            .value = std::numeric_limits<std::int64_t>::max()});
        OL_CHECK(renderer.render(plan, first));
        plan.commands[0U].screen_x = right_x;
        OL_CHECK(renderer.render(plan, second));
        OL_CHECK(std::ranges::equal(first.pixels(), second.pixels()));
    }
}

using BattleCheck = void (*)(const openlegend::resource::DataRoot&);

[[gnu::noinline]] void run_battle_check(
    const BattleCheck check,
    const openlegend::resource::DataRoot& data_root) {
    check(data_root);
}

}  // namespace

int main(const int argc, char* argv[]) {
    const auto shard = openlegend::test::test_shard(argc, argv);
    const auto root = openlegend::test::game_data_root();
    OL_CHECK(std::filesystem::is_directory(root));
    const openlegend::resource::DataRoot data_root{root};
    const std::array<BattleCheck, 60> checks{
        run_real_asset_fixtures,
        run_pathing_tests,
        run_movement_step_test,
        run_attack_profile_test,
        run_attack_animation_test,
        run_poison_action_test,
        run_detox_action_test,
        run_medicine_action_test,
        run_throwing_weapon_action_test,
        run_shared_menu_item_helper_check,
        run_ai_item_effect_test,
        run_ai_request_handler_test,
        run_ai_support_handler_test,
        run_post_battle_progression_test,
        run_battle_practice_review_test,
        run_battle_crafting_review_test,
        run_battle_round_status_damage_review_test,
        run_battle_hidden_target_cleanup_review_test,
        run_battle_status_panel_review_test,
        run_player_movement_selection_test,
        run_ai_movement_continuation_test,
        run_rest_action_test,
        run_wait_auto_render_test,
        run_player_action_availability_test,
        run_player_support_session_test,
        run_player_item_session_test,
        run_player_status_session_test,
        run_player_attack_session_test,
        run_ai_attack_session_test,
        run_ai_poison_session_test,
        run_ai_item_session_test,
        run_ai_support_session_test,
        run_ai_support_movement_session_test,
        run_ai_request_session_test,
        run_battle_session_test,
        run_ai_selector_test,
        run_damage_formula_test,
        run_attack_area_test,
        run_party_selection_test,
        run_fixed_and_duplicate_tests,
        run_initial_presentation_order_test,
        run_turn_order_test,
        run_outcome_test,
        run_battle_outcome_session_test,
        run_all_definition_tests,
        run_ngplus_damage_test,
        run_ngplus_throwing_weapon_test,
        run_ngplus_item_effect_test,
        run_ngplus_medicine_test,
        run_ngplus_hurt_threshold_test,
        run_ngplus_round_value_test,
        run_ngplus_equipment_test,
        run_ngplus_ai_arithmetic_test,
        run_ngplus_speed_domain_test,
        run_ngplus_support_finish_test,
        run_wide_character_status_test,
        run_wide_medicine_selection_test,
        run_wide_damage_text_test,
        run_ngplus_fixed_technique_writes_test,
        run_ngplus_attack_finish_test,
    };
    for (std::size_t index = 0U; index < checks.size(); ++index) {
        if (shard.includes(index)) {
            run_battle_check(checks[index], data_root);
        }
    }
    return openlegend::test::failures == 0 ? 0 : 1;
}
