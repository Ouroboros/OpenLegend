#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>

#include "openlegend/battle/battle_data.hpp"
#include "openlegend/battle/battle_renderer.hpp"
#include "openlegend/model/experience.hpp"
#include "test_support.hpp"

namespace {

void check_original_table_and_extension() {
    using namespace openlegend;
    const battle::BattleData data{resource::DataRoot{test::game_data_root()}, 4};
    OL_CHECK(data.valid());
    if (!data.valid()) {
        return;
    }
    const auto thresholds = data.experience_thresholds();
    constexpr std::array<std::uint16_t, 30> expected{
        0, 50, 150, 300, 500, 750, 1050, 1400, 1800, 2250,
        2750, 3850, 5050, 6350, 7750, 9250, 10850, 12550, 14350, 16750,
        18250, 21400, 24700, 28150, 31750, 35500, 39400, 43450, 47650, 52000};
    for (std::size_t index = 0U; index < expected.size(); ++index) {
        const auto level = static_cast<std::int64_t>(index + 1U);
        OL_CHECK(thresholds[index] == expected[index]);
        OL_CHECK(model::level_experience_requirement(thresholds, level) == expected[index]);
        OL_CHECK(model::level_for_experience(thresholds, 1, expected[index]) == level);
        if (index > 0U) {
            OL_CHECK(model::level_for_experience(thresholds, 1, expected[index] - 1) == level - 1);
        }
    }
    OL_CHECK(model::level_experience_requirement(thresholds, 31) == 57'013);
    OL_CHECK(model::level_experience_requirement(thresholds, 60) == 2'339'895);
    OL_CHECK(model::level_experience_requirement(thresholds, 90) == 163'806'364);
    const auto count = thresholds.size() - 1U;
    double sum_x = 0.0;
    double sum_y = 0.0;
    for (std::size_t index = 1U; index <= count; ++index) {
        sum_x += static_cast<double>(index);
        sum_y += std::log(static_cast<double>(thresholds[index] - thresholds[index - 1U]));
    }
    const auto mean_x = sum_x / static_cast<double>(count);
    const auto mean_y = sum_y / static_cast<double>(count);
    double covariance = 0.0;
    double variance = 0.0;
    for (std::size_t index = 1U; index <= count; ++index) {
        const auto dx = static_cast<double>(index) - mean_x;
        const auto cost = static_cast<double>(thresholds[index] - thresholds[index - 1U]);
        covariance += dx * (std::log(cost) - mean_y);
        variance += dx * dx;
    }
    const auto ratio = std::exp(covariance / variance);
    const auto last_cost = static_cast<double>(thresholds.back() - thresholds[thresholds.size() - 2U]);
    std::int64_t checked_level = 30;
    std::int64_t checked_requirement = thresholds.back();
    for (std::int64_t level = 31; level <= 200; ++level) {
        const auto extra = static_cast<double>(level - static_cast<std::int64_t>(thresholds.size()));
        const auto expected_value = static_cast<std::int64_t>(std::round(
            static_cast<double>(thresholds.back()) +
            last_cost * ratio * (std::pow(ratio, extra) - 1.0) / (ratio - 1.0)));
        OL_CHECK(model::level_experience_requirement(thresholds, level) == expected_value);
        checked_level = level;
        checked_requirement = expected_value;
    }
    OL_CHECK(model::level_for_experience(thresholds, 1, checked_requirement) == checked_level);
    OL_CHECK(model::level_for_experience(thresholds, 50, 0) == 50);
    const auto maximum = std::numeric_limits<std::int64_t>::max();
    OL_CHECK(!model::level_experience_requirement(thresholds, maximum).has_value());
    const auto highest = model::level_for_experience(thresholds, 1, maximum);
    OL_CHECK(highest.has_value());
    if (highest.has_value()) {
        OL_CHECK(model::level_experience_requirement(thresholds, *highest).has_value());
        OL_CHECK(!model::level_experience_requirement(thresholds, *highest + 1).has_value());
    }
}

void check_next_level_display() {
    using namespace openlegend;
    battle::BattleRenderer renderer{resource::DataRoot{test::game_data_root()}, 0};
    OL_CHECK(renderer.valid());
    if (!renderer.valid()) {
        return;
    }
    auto ranger = std::make_unique<model::RuntimeRangerState>();
    constexpr std::array<std::pair<std::int64_t, std::u8string_view>, 4> cases{{
        {29, u8" 52000"}, {30, u8" 57013"}, {39, u8"155011"}, {49, u8"580705"}}};
    for (const auto& [level, text] : cases) {
        ranger->roles[0U].level = level;
        render::IndexedFramebuffer actual;
        render::IndexedFramebuffer expected;
        actual.clear(0);
        expected.clear(0);
        OL_CHECK(renderer.render_character_status(
            *ranger, 0, 0U, actual, *model::calculate_playthrough_limits({}, 1)));
        OL_CHECK(renderer.draw_box(expected, 55, 0, 210U, 200U));
        OL_CHECK(renderer.draw_text_utf8(expected, 97, 175, text));
        for (std::size_t row = 175U; row < 191U; ++row) {
            for (std::size_t column = 97U; column < 145U; ++column) {
                const auto offset = row * render::IndexedFramebuffer::width + column;
                OL_CHECK(actual.pixels()[offset] == expected.pixels()[offset]);
            }
        }
    }
}

void check_derived_rules_and_invalid_inputs() {
    using namespace openlegend::model;
    constexpr std::array<std::uint16_t, 3> different{0, 10, 30};
    OL_CHECK(level_experience_requirement(different, 4) == 70);
    OL_CHECK(level_experience_requirement(different, 5) == 150);
    OL_CHECK(level_for_experience(different, 1, 149) == 4);
    OL_CHECK(!level_experience_requirement(different, 0).has_value());
    OL_CHECK(!level_for_experience(different, 0, 10).has_value());
    OL_CHECK(!level_for_experience(different, 1, -1).has_value());
    OL_CHECK(!experience_thresholds_valid({}));
    OL_CHECK(!experience_thresholds_valid(std::array<std::uint16_t, 2>{0, 10}));
    OL_CHECK(!experience_thresholds_valid(std::array<std::uint16_t, 3>{1, 10, 30}));
    OL_CHECK(!experience_thresholds_valid(std::array<std::uint16_t, 3>{0, 10, 10}));
    OL_CHECK(!experience_thresholds_valid(std::array<std::uint16_t, 3>{0, 10, 15}));
    constexpr std::array<std::uint16_t, 3> linear{0, 1, 2};
    OL_CHECK(!experience_thresholds_valid(linear));
    OL_CHECK(!level_experience_requirement(linear, 4).has_value());
    OL_CHECK(!level_for_experience(linear, 1, 10).has_value());
}

}

int main() {
    check_original_table_and_extension();
    check_derived_rules_and_invalid_inputs();
    check_next_level_display();
    return openlegend::test::failures == 0 ? 0 : 1;
}
