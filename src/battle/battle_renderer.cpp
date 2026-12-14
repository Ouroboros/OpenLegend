#include "openlegend/model/runtime_snapshot.hpp"
#include "openlegend/attributes.hpp"
#include "openlegend/battle/battle_renderer.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <iterator>

#include "openlegend/compat/byte_reader.hpp"
#include "openlegend/model/checked_arithmetic.hpp"
#include "openlegend/model/experience.hpp"
#include "openlegend/model/hurt.hpp"
#include "openlegend/render/reference_layout.hpp"
#include "openlegend/render/rle_sprite_renderer.hpp"
#include "openlegend/resource/legacy_assets.hpp"
#include "openlegend/resource/legacy_sprite.hpp"
#include "openlegend/text/game_strings.hpp"

namespace openlegend::battle {
namespace {

using namespace openlegend::text::game_strings;
namespace palette_colors = render::legacy_color;
namespace text_colors = render::legacy_color::text;

NODISCARD std::u8string decimal_text(
    const std::int64_t value,
    const int width = 0) {
    std::array<char, 32> buffer{};
    const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    std::u8string result;
    const auto count = static_cast<int>(converted.ptr - buffer.data());
    result.reserve(static_cast<std::size_t>(std::max(width, count)));
    for (int index = count; index < width; ++index) {
        result.push_back(u8' ');
    }
    for (const auto* cursor = buffer.data(); cursor != converted.ptr; ++cursor) {
        result.push_back(static_cast<char8_t>(*cursor));
    }
    return result;
}

NODISCARD std::span<const std::uint8_t> zero_terminated_prefix(
    const std::span<const std::uint8_t> bytes) {
    const auto end = std::find(bytes.begin(), bytes.end(), std::uint8_t{0U});
    return bytes.first(static_cast<std::size_t>(std::distance(bytes.begin(), end)));
}

NODISCARD std::span<const std::uint8_t> fixed_text(
    const std::span<const std::uint8_t> bytes,
    const std::size_t begin,
    const std::size_t maximum) {
    return zero_terminated_prefix(bytes.subspan(begin, maximum));
}

NODISCARD std::optional<int> legacy_name_extent(
    const std::span<const std::uint8_t> name_bytes) noexcept {
    for (std::size_t offset = 1U; offset <= 6U && offset < name_bytes.size(); ++offset) {
        if (name_bytes[offset] == 0U) {
            return static_cast<int>(offset);
        }
    }
    return std::nullopt;
}

struct CharacterStatusField {
    std::u8string_view label;
    std::optional<std::int64_t> value;
};

// 攻击、防御含装备加成，装备加成与战斗结算一致乘以周目数；轻功加成不乘。
NODISCARD std::array<CharacterStatusField, 11> character_status_fields(
    const model::RuntimeRangerState& ranger, const model::RoleState& role,
    const std::int64_t playthrough = 1) {
    const auto effective = [&](const std::size_t role_field, const std::size_t item_field) {
        std::optional<std::int64_t> value = role.word(role_field);
        const auto multiplier = item_field == model::item_word::add_speed ? 1 : playthrough;
        for (const auto equipment : role.equipment) {
            if (equipment.value >= 0 && static_cast<std::size_t>(equipment.value) < ranger.items.size()) {
                const auto bonus = model::checked_multiply(
                    ranger.items[static_cast<std::size_t>(equipment.value)].word(item_field), multiplier);
                value = bonus.has_value() ? model::checked_add(*value, *bonus) : std::nullopt;
                if (!value) {
                    return value;
                }
            }
        }
        return value;
    };
    return {{
        {kAttackLabel, effective(model::role_word::attack, model::item_word::add_attack)},
        {kDefenceLabel, effective(model::role_word::defence, model::item_word::add_defence)},
        {kSpeedLabel, effective(model::role_word::speed, model::item_word::add_speed)},
        {kMedicineLabel, role.medicine}, {kUsePoisonLabel, role.use_poison},
        {kDetoxLabel, role.detoxification}, {kFistLabel, role.fist}, {kSwordLabel, role.sword},
        {kKnifeLabel, role.knife}, {kUnusualLabel, role.unusual}, {kHiddenLabel, role.hidden_weapon},
    }};
}

}  // namespace

BattleRenderer::BattleRenderer(
    const resource::DataRoot& data_root,
    const std::int16_t battlefield_id)
    : data_root_(data_root),
      battlefield_id_(battlefield_id),
      cloud_sprites_(resource::PackedArchive::open(
          data_root.path() / "CLOUD.IDX", data_root.path() / "CLOUD.GRP")),
      portraits_(resource::PackedArchive::open(
          data_root.path() / "HDGRP.IDX", data_root.path() / "HDGRP.GRP")),
      item_sprites_(resource::PackedArchive::open(
          data_root.path() / "MMAP.IDX", data_root.path() / "MMAP.GRP")) {
    cloud_frame_cache_.resize(cloud_sprites_.entry_count());
    portrait_frame_cache_.resize(portraits_.entry_count());
    item_frame_cache_.resize(item_sprites_.entry_count());
    if (battlefield_id_ < 0 || battlefield_id_ > 999) {
        error_ = "battlefield sprite id is outside filename range";
        return;
    }
    if (!cloud_sprites_.valid() || cloud_sprites_.entry_count() <= 5U) {
        error_ = cloud_sprites_.valid()
            ? "CLOUD archive is missing battle cursor frames"
            : cloud_sprites_.error();
        return;
    }
    if (!portraits_.valid()) {
        error_ = portraits_.error();
        return;
    }
    const auto final_item_sprite = render::legacy_item_sprite_index(
        static_cast<std::int16_t>(model::kItemCount - 1U));
    if (!item_sprites_.valid() || !final_item_sprite.has_value() ||
        item_sprites_.entry_count() <= *final_item_sprite) {
        error_ = item_sprites_.valid()
            ? "MMAP archive is missing item icon frames"
            : item_sprites_.error();
        return;
    }
    const auto palette_file = data_root.read("MMAP.COL");
    if (!palette_file) {
        error_ = palette_file.error;
        return;
    }
    const auto palette = resource::parse_vga_palette(palette_file.bytes);
    if (!palette) {
        error_ = palette.error;
        return;
    }
    palette_ = palette.palette;
    auto ascii = data_root.read("FONT3.E16");
    auto big5 = data_root.read("FONT3.C16");
    if (!ascii) {
        error_ = ascii.error;
        return;
    }
    if (!big5) {
        error_ = big5.error;
        return;
    }
    if (ascii.bytes.size() != 128U * 16U || big5.bytes.size() % 32U != 0U) {
        error_ = "battle renderer fonts have unexpected sizes";
        return;
    }
    const auto experience_data = load_progression_data(data_root);
    if (!experience_data.error.empty()) {
        error_ = experience_data.error;
        return;
    }
    experience_thresholds_ = experience_data.thresholds;
    practice_rules_ = experience_data.practice_rules;
    ascii_font_ = std::move(ascii.bytes);
    big5_font_ = std::move(big5.bytes);
    big5_cache_.emplace(big5_font_);
    build_rgb4_lookup();
}

bool BattleRenderer::load_battlefield_assets() {
    if (!valid()) {
        return false;
    }
    if (battlefield_assets_loaded_) {
        return true;
    }

    const auto& names = data_root_.asset_names();
    const auto index_name = names.name(resource::AssetFileKind::battlefield_index, battlefield_id_);
    const auto group_name = names.name(resource::AssetFileKind::battlefield_group, battlefield_id_);
    if (!index_name.has_value() || !group_name.has_value()) {
        error_ = "no battlefield file name for battlefield " + std::to_string(battlefield_id_);
        return false;
    }
    auto battlefield_index = data_root_.read(*index_name);
    auto battlefield_group = data_root_.read(*group_name);
    // 多个战场共用一份贴图时（部分MOD），索引末尾没有0结束标记，补上后格式与原版相同。
    if (battlefield_index && battlefield_index.bytes.size() >= 4U &&
        compat::read_u32le(battlefield_index.bytes, battlefield_index.bytes.size() - 4U) != 0U) {
        battlefield_index.bytes.insert(battlefield_index.bytes.end(), 4U, std::uint8_t{0U});
    }
    if (!battlefield_index) {
        error_ = battlefield_index.error;
        return false;
    }
    if (!battlefield_group) {
        error_ = battlefield_group.error;
        return false;
    }
    if (battlefield_index.bytes.size() < 8U ||
        battlefield_index.bytes.size() % 4U != 0U ||
        compat::read_u32le(
            battlefield_index.bytes,
            battlefield_index.bytes.size() - 4U) != 0U) {
        error_ = "battlefield WDX does not have the original trailing zero word";
        return false;
    }
    battlefield_offsets_.clear();
    battlefield_offsets_.reserve(battlefield_index.bytes.size() / 4U - 1U);
    std::uint32_t previous{};
    for (std::size_t offset = 0U;
         offset + 4U < battlefield_index.bytes.size();
         offset += 4U) {
        const auto value = compat::read_u32le(battlefield_index.bytes, offset);
        if (value < previous || value > battlefield_group.bytes.size()) {
            error_ = "battlefield WDX contains an invalid cumulative offset";
            return false;
        }
        battlefield_offsets_.push_back(value);
        previous = value;
    }
    battlefield_group_ = battlefield_group.bytes;
    battlefield_assets_loaded_ = true;
    return true;
}

bool BattleRenderer::load_effect_assets() {
    if (!valid()) {
        return false;
    }
    if (effect_assets_loaded_) {
        return true;
    }
    effect_sprites_ = resource::PackedArchive::open(
        data_root_.path() / "EFT.IDX", data_root_.path() / "EFT.GRP");
    if (!effect_sprites_.valid()) {
        error_ = effect_sprites_.error();
        return false;
    }
    fight_frame_cache_.clear();
    effect_assets_loaded_ = true;
    return true;
}

bool BattleRenderer::load_battle_assets() {
    return load_battlefield_assets() && load_effect_assets();
}

void BattleRenderer::build_rgb4_lookup() noexcept {
    for (int red = 0; red < 16; ++red) {
        for (int green = 0; green < 16; ++green) {
            for (int blue = 0; blue < 16; ++blue) {
                auto best_distance = 30'000;
                std::uint8_t best_index{};
                for (std::size_t index = 0U; index < palette_.size(); ++index) {
                    const auto red_delta = red * 4 + 2 - palette_[index].red;
                    const auto green_delta = green * 4 + 2 - palette_[index].green;
                    const auto blue_delta = blue * 4 + 2 - palette_[index].blue;
                    const auto distance = red_delta * red_delta + green_delta * green_delta +
                        blue_delta * blue_delta;
                    if (distance < best_distance) {
                        best_distance = distance;
                        best_index = static_cast<std::uint8_t>(index);
                    }
                }
                rgb4_lookup_[static_cast<std::size_t>(red * 256 + green * 16 + blue)] =
                    best_index;
            }
        }
    }
}

bool BattleRenderer::render(
    const BattleRenderPlan& plan,
    render::IndexedFramebuffer& framebuffer) {
    if (!valid() || !battlefield_assets_loaded_ || !effect_assets_loaded_) {
        return false;
    }
    framebuffer.set_palette(palette_);
    for (const auto& command : plan.commands) {
        switch (command.kind) {
        case BattleRenderCommandKind::legacy_sprite:
            static_cast<void>(draw_fight_sprite(
                framebuffer,
                command.sprite_id,
                command.screen_x,
                command.screen_y));
            break;
        case BattleRenderCommandKind::cursor_overlay:
            static_cast<void>(draw_cursor_overlay(
                framebuffer,
                command.overlay_variant,
                command.screen_x,
                command.screen_y,
                command.style));
            break;
        case BattleRenderCommandKind::highlighted_sprite:
            static_cast<void>(draw_tinted_fight_sprite(
                framebuffer,
                command.sprite_id,
                command.screen_x,
                command.screen_y,
                static_cast<std::uint8_t>(command.style)));
            break;
        case BattleRenderCommandKind::damage_text:
            static_cast<void>(draw_damage_text(framebuffer, command));
            break;
        case BattleRenderCommandKind::area_overlay:
            static_cast<void>(draw_area_overlay(framebuffer, command.screen_x, command.screen_y));
            break;
        }
    }
    return true;
}

bool BattleRenderer::render_status_panel(
    const BattleStatusPanelPlan& plan,
    render::IndexedFramebuffer& framebuffer) {
    const auto power = decimal_text(plan.physical_power, 3);
    const auto hp = decimal_text(plan.hp, 3);
    const auto maximum_hp = decimal_text(plan.maximum_hp, 3);
    const auto mp = decimal_text(plan.mp, 3);
    const auto maximum_mp = decimal_text(plan.maximum_mp, 3);
    const auto expanded = std::max({power.size(), hp.size(), maximum_hp.size(),
                                    mp.size(), maximum_mp.size()}) > 3U;
    const auto number_width = 8 * static_cast<int>(std::max({
        power.size() + 4U, hp.size(), maximum_hp.size(), mp.size(), maximum_mp.size()}));
    const auto panel_width = expanded ? std::max<int>(plan.panel_width, 47 + number_width)
                                     : plan.panel_width;
    const auto panel_x = expanded && plan.side_offset == 0
        ? plan.panel_x + plan.panel_width - panel_width : plan.panel_x;
    const auto center_shift = panel_x - plan.panel_x + (panel_width - plan.panel_width) / 2;
    if (!valid() || !draw_box(
            framebuffer,
            panel_x,
            plan.panel_y,
            static_cast<std::uint16_t>(panel_width),
            static_cast<std::uint16_t>(expanded ? 176 : plan.panel_height)) ||
        !draw_portrait(
            framebuffer,
            plan.portrait_id,
            plan.portrait_x + center_shift,
            plan.portrait_y)) {
        return false;
    }
    if (plan.name_x.has_value() &&
        !draw_text_big5(
            framebuffer,
            *plan.name_x + center_shift,
            plan.name_y,
            text::Big5TextView{zero_terminated_prefix(plan.name_bytes)},
            text_colors::notice)) {
        return false;
    }
    if (expanded) {
        const auto value_x = panel_x + 42;
        const auto power_end = value_x + 8 * static_cast<int>(power.size());
        return draw_text_utf8(framebuffer, panel_x + 5, 101, kPowerLabel, text_colors::menu_normal) &&
            draw_text_utf8(framebuffer, value_x, 101, power, text_colors::notice) &&
            draw_text_utf8(framebuffer, power_end, 101, kSlash, text_colors::selected) &&
            draw_text_utf8(framebuffer, power_end + 8, 101, kHundred, text_colors::menu_normal) &&
            draw_text_utf8(framebuffer, panel_x + 5, 118, kLifeLabel, text_colors::menu_normal) &&
            draw_text_utf8(framebuffer, value_x, 118, hp, plan.hurt_color) &&
            draw_text_utf8(framebuffer, value_x - 8, 135, kSlash, text_colors::selected) &&
            draw_text_utf8(framebuffer, value_x, 135, maximum_hp, plan.poison_color) &&
            draw_text_utf8(framebuffer, panel_x + 5, 152, kMpLabel, text_colors::menu_normal) &&
            draw_text_utf8(framebuffer, value_x, 152, mp, plan.mp_color) &&
            draw_text_utf8(framebuffer, value_x - 8, 169, kSlash, plan.mp_color) &&
            draw_text_utf8(framebuffer, value_x, 169, maximum_mp, plan.mp_color);
    }
    const auto x = [offset = plan.side_offset](const int value) {
        return value - offset;
    };
    return draw_text_utf8(framebuffer, x(225), 101, kPowerLabel, text_colors::menu_normal) &&
        draw_text_utf8(framebuffer, x(262), 101, power, text_colors::notice) &&
        draw_text_utf8(framebuffer, x(285), 101, kSlash, text_colors::selected) &&
        draw_text_utf8(framebuffer, x(292), 101, kHundred, text_colors::menu_normal) &&
        draw_text_utf8(framebuffer, x(225), 118, kLifeLabel, text_colors::menu_normal) &&
        draw_text_utf8(
            framebuffer,
            x(262),
            118,
            hp,
            plan.hurt_color) &&
        draw_text_utf8(framebuffer, x(285), 118, kSlash, text_colors::selected) &&
        draw_text_utf8(
            framebuffer,
            x(292),
            118,
            maximum_hp,
            plan.poison_color) &&
        draw_text_utf8(framebuffer, x(225), 135, kMpLabel, text_colors::menu_normal) &&
        draw_text_utf8(
            framebuffer,
            x(262),
            135,
            mp,
            plan.mp_color) &&
        draw_text_utf8(
            framebuffer,
            x(285),
            135,
            kSlash,
            plan.mp_color) &&
        draw_text_utf8(
            framebuffer,
            x(292),
            135,
            maximum_mp,
            plan.mp_color);
}

bool BattleRenderer::render_medicine_selection(
    const model::RuntimeRangerState& ranger, const std::size_t cursor, const std::size_t party_count,
    render::IndexedFramebuffer& framebuffer, const model::PlaythroughLimits& limits) {
    // 紧凑列表：每行“名字 生命/上限 內傷N”，列宽按最长内容，框随内容收缩。
    struct Row {
        std::span<const std::uint8_t> name;
        std::array<std::uint8_t, model::role_word::name_bytes> name_storage{};
        std::u8string life;
        std::u8string hurt;
        render::TextColors hurt_color{};
    };
    std::vector<Row> rows(party_count);
    int name_width = 0;
    int life_width = 0;
    int hurt_width = 0;
    const auto utf8_width = [](const std::u8string_view text) {
        int width = 0;
        for (const auto unit : text) {
            if (unit < 0x80U) {
                width += 8;
            } else if ((unit & 0xC0U) != 0x80U) {
                width += 16;
            }
        }
        return width;
    };
    for (std::size_t slot = 0U; slot < party_count; ++slot) {
        const auto role_id = ranger.header.team_member(slot).value;
        if (role_id < 0 || static_cast<std::size_t>(role_id) >= ranger.roles.size()) {
            return false;
        }
        const auto& role = ranger.roles[static_cast<std::size_t>(role_id)];
        const auto hurt = model::hurt_band(role.hurt, limits.hurt_ratio_denominator);
        if (!hurt) {
            return false;
        }
        auto& row = rows[slot];
        row.name_storage = role.legacy_name();
        row.name = zero_terminated_prefix(row.name_storage);
        row.life = decimal_text(role.hp) + std::u8string{kSlash} + decimal_text(role.maximum_hp);
        row.hurt = std::u8string{kHurtStatusLabel} + u8" " + decimal_text(role.hurt);
        row.hurt_color = *hurt == model::HurtBand::severe ? text_colors::severe_injury
            : *hurt == model::HurtBand::moderate ? text_colors::moderate_injury : text_colors::notice;
        name_width = std::max(name_width, 8 * static_cast<int>(row.name.size()));
        life_width = std::max(life_width, utf8_width(row.life));
        hurt_width = std::max(hurt_width, utf8_width(row.hurt));
    }
    constexpr int kGap = 12;
    constexpr int kPadding = 6;
    const auto list_width = kPadding * 2 + name_width + kGap + life_width + kGap + hurt_width + 2;
    if (list_width > framebuffer.coordinate_width()) {
        const auto page = cursor / 3U;
        const auto begin = page * 3U;
        const auto pages = (party_count + 2U) / 3U;
        if (!draw_box(framebuffer, 0, 0, 320U, 26U) ||
            !draw_text_utf8(framebuffer, 8, 5, kMedicineTargetTitle, text_colors::notice) ||
            !draw_text_utf8(framebuffer, 286, 5,
                decimal_text(static_cast<std::int64_t>(page + 1U)) + u8"/" +
                    decimal_text(static_cast<std::int64_t>(pages)), text_colors::menu_normal) ||
            !draw_box(framebuffer, 0, 27, 320U, 173U)) {
            return false;
        }
        for (std::size_t slot = begin; slot < std::min(begin + 3U, party_count); ++slot) {
            const auto role_id = ranger.header.team_member(slot).value;
            const auto& role = ranger.roles[static_cast<std::size_t>(role_id)];
            const auto selected = slot == cursor;
            const auto color = selected ? text_colors::selected : text_colors::menu_normal;
            const auto hp_color = selected ? text_colors::selected : rows[slot].hurt_color;
            const auto y = 34 + 51 * static_cast<int>(slot - begin);
            if (!draw_text_big5(framebuffer, 8, y, text::Big5TextView{rows[slot].name}, color) ||
                !draw_text_utf8(framebuffer, 8, y + 17, kLifeLabel, color) ||
                !draw_text_utf8(framebuffer, 152, y + 17, decimal_text(role.hp), hp_color) ||
                !draw_text_utf8(framebuffer, 8, y + 34, u8"生命上限", color) ||
                !draw_text_utf8(framebuffer, 152, y + 34, decimal_text(role.maximum_hp), color)) {
                return false;
            }
        }
        return true;
    }
    // 内容过宽时整体左移，不越出画面。
    const auto left = std::max(0, std::min(70, framebuffer.coordinate_width() - list_width));
    const auto encoded_title = text::encode_big5(kMedicineTargetTitle);
    if (!encoded_title.has_value()) {
        return false;
    }
    const auto title_width = static_cast<std::uint16_t>(8U * encoded_title->size() + 12U);
    if (!draw_box(framebuffer, left, 18, title_width, 26U) ||
        !draw_text_utf8(framebuffer, left + 5, 22, kMedicineTargetTitle, text_colors::notice) ||
        !draw_box(framebuffer, left, 45, static_cast<std::uint16_t>(list_width),
            static_cast<std::uint16_t>(20U * party_count + 10U))) {
        return false;
    }
    const auto life_x = left + kPadding + name_width + kGap;
    const auto hurt_x = life_x + life_width + kGap;
    for (std::size_t slot = 0U; slot < party_count; ++slot) {
        const auto& row = rows[slot];
        const auto selected = slot == cursor;
        const auto color = selected ? text_colors::selected : text_colors::menu_normal;
        const auto y = 52 + 20 * static_cast<int>(slot);
        if (!draw_text_big5(framebuffer, left + kPadding, y, text::Big5TextView{row.name}, color) ||
            !draw_text_utf8(framebuffer, life_x + life_width - utf8_width(row.life), y, row.life,
                selected ? text_colors::selected : row.hurt_color) ||
            !draw_text_utf8(framebuffer, hurt_x, y, row.hurt,
                selected ? text_colors::selected : row.hurt_color)) {
            return false;
        }
    }
    return true;
}

bool BattleRenderer::render_character_selection(
    const model::RuntimeRangerState& ranger,
    const std::size_t cursor,
    const PartySelectionKind kind,
    render::IndexedFramebuffer& framebuffer,
    const model::PlaythroughLimits& limits,
    const std::optional<std::int16_t> item_id) {
    std::size_t party_count = model::kTeamMemberCount;
    for (std::size_t slot = 1U; slot < model::kTeamMemberCount; ++slot) {
        if (ranger.header.team_member(slot).value <= 0) {
            party_count = slot;
            break;
        }
    }
    if (!valid() || cursor >= party_count) {
        return false;
    }
    if (kind == PartySelectionKind::medicine_target) {
        return render_medicine_selection(ranger, cursor, party_count, framebuffer, limits);
    }
    std::u8string_view title;
    std::u8string_view subtitle;
    std::uint16_t list_width = 62U;
    switch (kind) {
    case PartySelectionKind::medicine_target:
        title = kMedicineTargetTitle;
        subtitle = kLifePointsLabel;
        list_width = 118U;
        break;
    case PartySelectionKind::detoxification_target:
        title = kDetoxificationTargetTitle;
        subtitle = kPoisonLevelLabel;
        list_width = 86U;
        break;
    case PartySelectionKind::status: title = kStatusSelectionTitle; break;
    case PartySelectionKind::equipment_target: title = kEquipmentTargetTitle; break;
    case PartySelectionKind::practice_target: title = kPracticeTargetTitle; break;
    case PartySelectionKind::item_target: title = kItemTargetTitle; break;
    case PartySelectionKind::leave_party: title = kLeavePartyTitle; break;
    }
    const auto has_details = !subtitle.empty();
    const auto has_item_title =
        kind == PartySelectionKind::equipment_target ||
        kind == PartySelectionKind::practice_target ||
        kind == PartySelectionKind::item_target;
    std::span<const std::uint8_t> item_name;
    if (has_item_title) {
        if (!item_id.has_value() || *item_id < 0 ||
            static_cast<std::size_t>(*item_id) >= ranger.items.size()) {
            return false;
        }
        item_name = fixed_text(
            std::span<const std::uint8_t>{ranger.items[static_cast<std::size_t>(*item_id)].bytes},
            2U * model::item_word::secondary_name_begin,
            2U * model::item_word::secondary_name_count);
    }
    const auto encoded_title = text::encode_big5(title);
    if (!encoded_title.has_value()) {
        return false;
    }
    const auto title_width = static_cast<std::uint16_t>(
        8U * (encoded_title->size() + item_name.size()) +
        (has_item_title ? 28U : 12U));
    const auto list_height = static_cast<std::uint16_t>(
        20U * party_count + (has_details ? 30U : 10U));
    if (!valid() || party_count == 0U || cursor >= party_count ||
        !draw_box(framebuffer, 70, 18, title_width, 26U) ||
        !draw_text_utf8(framebuffer, 75, 22, title, text_colors::notice) ||
        (has_item_title &&
         !draw_text_big5(
             framebuffer, 145, 22, text::Big5TextView{item_name}, text_colors::negative_value)) ||
        !draw_box(framebuffer, 70, 45, list_width, list_height) ||
        (has_details && !draw_text_utf8(framebuffer, 75, 52, subtitle, text_colors::notice))) {
        return false;
    }
    for (std::size_t slot = 0U; slot < party_count; ++slot) {
        const auto role_id = ranger.header.team_member(slot).value;
        if (role_id < 0 || static_cast<std::size_t>(role_id) >= ranger.roles.size()) {
            return false;
        }
        const auto& role = ranger.roles[static_cast<std::size_t>(role_id)];
        const auto name_storage = role.legacy_name();
        const auto selected = slot == cursor;
        const auto color = selected ? text_colors::selected : text_colors::menu_normal;
        const auto y = (has_details ? 72 : 52) + 20 * static_cast<int>(slot);
        const auto name_extent = legacy_name_extent(name_storage);
        if (name_extent.has_value() &&
            !draw_text_big5(
                framebuffer,
                99 - 4 * *name_extent,
                y,
                text::Big5TextView{zero_terminated_prefix(name_storage)},
                color)) {
            return false;
        }
        if (kind == PartySelectionKind::detoxification_target &&
            !draw_text_utf8(
                framebuffer,
                127,
                y,
                decimal_text(role.word(model::role_word::poison), 3),
                color)) {
            return false;
        }
    }
    return true;
}

bool BattleRenderer::render_status_side_selection(
    const std::size_t cursor, render::IndexedFramebuffer& framebuffer) {
    if (!valid() || cursor >= kStatusSideLabels.size()) {
        return false;
    }
    const auto encoded_title = text::encode_big5(kStatusSideTitle);
    if (!encoded_title.has_value()) {
        return false;
    }
    const auto title_width = static_cast<std::uint16_t>(8U * encoded_title->size() + 12U);
    if (!draw_box(framebuffer, 70, 18, title_width, 26U) ||
        !draw_text_utf8(framebuffer, 75, 22, kStatusSideTitle, text_colors::notice) ||
        !draw_box(framebuffer, 70, 45, 62U,
            static_cast<std::uint16_t>(20U * kStatusSideLabels.size() + 10U))) {
        return false;
    }
    for (std::size_t index = 0U; index < kStatusSideLabels.size(); ++index) {
        if (!draw_text_utf8(
                framebuffer, 85, 52 + 20 * static_cast<int>(index), kStatusSideLabels[index],
                index == cursor ? text_colors::selected : text_colors::menu_normal)) {
            return false;
        }
    }
    return true;
}

bool BattleRenderer::render_character_status_selection(
    const model::RuntimeRangerState& ranger,
    const std::size_t cursor,
    render::IndexedFramebuffer& framebuffer,
    const model::PlaythroughLimits& limits) {
    return render_character_selection(
        ranger, cursor, PartySelectionKind::status, framebuffer, limits);
}

bool BattleRenderer::render_party_ability_selection(
    const model::RuntimeRangerState& ranger,
    const std::span<const std::uint8_t> party_slots,
    const std::size_t cursor,
    const PartyAbilityKind kind,
    render::IndexedFramebuffer& framebuffer) {
    const auto title = kind == PartyAbilityKind::medicine
        ? kMedicineUserTitle
        : kDetoxificationUserTitle;
    const auto subtitle = kind == PartyAbilityKind::medicine
        ? kMedicineAbilityLabel
        : kDetoxificationAbilityLabel;
    const auto ability_word = kind == PartyAbilityKind::medicine
        ? model::role_word::medicine
        : model::role_word::detoxification;
    if (!valid() || party_slots.empty() || cursor >= party_slots.size()) {
        return false;
    }
    std::size_t number_width = 3U;
    for (const auto party_slot : party_slots) {
        if (party_slot >= model::kTeamMemberCount) {
            return false;
        }
        const auto role_id = ranger.header.team_member(party_slot).value;
        if (role_id < 0 || static_cast<std::size_t>(role_id) >= ranger.roles.size()) {
            return false;
        }
        number_width = std::max(number_width,
            decimal_text(ranger.roles[static_cast<std::size_t>(role_id)].word(ability_word), 2).size());
    }
    if (!draw_box(framebuffer, 70, 18, 108U, 26U) ||
        !draw_text_utf8(framebuffer, 75, 22, title, text_colors::notice) ||
        !draw_box(
            framebuffer,
            70,
            45,
            static_cast<std::uint16_t>(66U + 8U * number_width),
            static_cast<std::uint16_t>(20U * party_slots.size() + 30U)) ||
        !draw_text_utf8(framebuffer, 75, 52, subtitle, text_colors::notice)) {
        return false;
    }
    for (std::size_t index = 0U; index < party_slots.size(); ++index) {
        const auto party_slot = party_slots[index];
        if (party_slot >= model::kTeamMemberCount) {
            return false;
        }
        const auto role_id = ranger.header.team_member(party_slot).value;
        if (role_id < 0 || static_cast<std::size_t>(role_id) >= ranger.roles.size()) {
            return false;
        }
        const auto& role = ranger.roles[static_cast<std::size_t>(role_id)];
        const auto name_storage = role.legacy_name();
        const auto color = index == cursor
            ? text_colors::selected
            : text_colors::menu_normal;
        const auto y = 72 + 20 * static_cast<int>(index);
        const auto name_extent = legacy_name_extent(name_storage);
        if ((name_extent.has_value() &&
             !draw_text_big5(
                 framebuffer,
                 99 - 4 * *name_extent,
                 y,
                 text::Big5TextView{zero_terminated_prefix(name_storage)},
                 color)) ||
            !draw_text_utf8(
                framebuffer, 130, y, decimal_text(role.word(ability_word), 2), color)) {
            return false;
        }
    }
    return true;
}

bool BattleRenderer::render_party_action_notice(
    const PartyAbilityKind kind,
    const std::optional<std::int64_t> amount,
    const std::optional<std::int64_t> hurt_amount,
    render::IndexedFramebuffer& framebuffer) {
    if (!valid()) {
        return false;
    }
    if (!amount.has_value()) {
        const auto message = kind == PartyAbilityKind::medicine
            ? kNoMedicineUser
            : kNoDetoxificationUser;
        return draw_box(framebuffer, 70, 18, 154U, 26U) &&
            draw_text_utf8(framebuffer, 75, 22, message, text_colors::notice);
    }
    const auto label = kind == PartyAbilityKind::medicine
        ? kMedicineResultLabel
        : kDetoxificationResultLabel;
    const auto number = decimal_text(*amount, 3);
    const auto show_hurt =
        kind == PartyAbilityKind::medicine && hurt_amount.has_value();
    const auto hurt_number =
        show_hurt ? decimal_text(*hurt_amount, 3) : std::u8string{};
    const auto width = static_cast<std::uint16_t>(
        72U + 8U * std::max(number.size(), hurt_number.size()));
    const auto height = static_cast<std::uint16_t>(show_hurt ? 46U : 26U);
    const auto left = 112 - (static_cast<int>(width) - 96) / 2;
    if (!draw_box(framebuffer, left, 47, width, height) ||
        !draw_text_utf8(framebuffer, left + 5, 51, label, text_colors::selected) ||
        !draw_text_utf8(framebuffer, left + 69, 51, number, text_colors::notice)) {
        return false;
    }
    if (!show_hurt) {
        return true;
    }
    return draw_text_utf8(
               framebuffer, left + 5, 71, kHurtHealedResultLabel, text_colors::selected) &&
        draw_text_utf8(framebuffer, left + 69, 71, hurt_number, text_colors::notice);
}

std::uint8_t BattleRenderer::character_status_page_count(
    const model::RuntimeRangerState&, const std::int16_t) const {
    // 与现代状态页的 狀態/能力/武功 三个标签页保持一致。
    return 3U;
}

bool BattleRenderer::render_wide_character_status(
    const model::RuntimeRangerState& ranger, const std::int16_t role_id, const std::uint8_t page,
    render::IndexedFramebuffer& framebuffer, const model::PlaythroughLimits& limits) {
    const auto& role = ranger.roles[static_cast<std::size_t>(role_id)];
    if (!draw_box(framebuffer, 0, 0, 320U, 200U) ||
        !draw_text_utf8(framebuffer, 286, 3, decimal_text(page + 1) + u8"/4", text_colors::menu_normal)) {
        return false;
    }
    const auto draw_value = [&](const std::u8string_view label, const std::int64_t value, const int row,
                                const render::TextColors colors = text_colors::notice,
                                const render::TextColors label_colors = text_colors::menu_normal) {
        return draw_text_utf8(framebuffer, 8, row, label, label_colors) &&
            draw_text_utf8(framebuffer, 152, row, decimal_text(value), colors);
    };
    if (page == 0U) {
        const auto hurt = model::hurt_band(role.hurt, limits.hurt_ratio_denominator);
        if (!hurt) {
            return false;
        }
        const auto hurt_color = *hurt == model::HurtBand::severe ? text_colors::severe_injury
            : *hurt == model::HurtBand::moderate ? text_colors::moderate_injury : text_colors::notice;
        const auto poison_color = role.poison == 0 ? text_colors::menu_normal
            : role.poison >= 50 ? text_colors::severe_poison : text_colors::poison;
        const auto mp_color = role.mp_type == 0 ? text_colors::yin_mp
            : role.mp_type == 1 ? text_colors::notice : role.mp_type == 2 ? text_colors::selected : poison_color;
        const auto name = role.legacy_name();
        const auto power_end = 152 + static_cast<int>(decimal_text(role.physical_power).size()) * 8;
        return draw_portrait(framebuffer, role.head_id, 78, 68) &&
            draw_text_big5(framebuffer, 64, 70, text::Big5TextView{zero_terminated_prefix(name)}, text_colors::selected) &&
            draw_value(kLevelLabel, role.level, 90) &&
            draw_value(kLifeLabel, role.hp, 107, hurt_color) &&
            draw_value(u8"生命上限", role.maximum_hp, 124, poison_color) &&
            draw_value(kMpLabel, role.mp, 141, mp_color) &&
            draw_value(u8"內力上限", role.maximum_mp, 158, mp_color) &&
            draw_value(kPowerLabel, role.physical_power, 175) &&
            draw_text_utf8(framebuffer, power_end, 175, kSlash, text_colors::selected) &&
            draw_text_utf8(framebuffer, power_end + 8, 175, kHundred, text_colors::menu_normal);
    }
    if (page == 1U) {
        if (!draw_text_utf8(framebuffer, 8, 3, u8"能力", text_colors::selected)) {
            return false;
        }
        const auto fields = character_status_fields(ranger, role);
        for (std::size_t index = 0U; index < fields.size(); ++index) {
            if (!fields[index].value || !draw_value(fields[index].label, *fields[index].value,
                    20 + 16 * static_cast<int>(index), text_colors::notice, text_colors::selected)) {
                return false;
            }
        }
        return true;
    }
    if (page == 2U) {
        if (!draw_text_utf8(framebuffer, 8, 3, u8"經驗與裝備", text_colors::selected) ||
            !draw_value(kExperienceLabel, role.experience, 24) ||
            !draw_text_utf8(framebuffer, 8, 41, kUpgradeLabel, text_colors::menu_normal)) {
            return false;
        }
        const auto next_level = model::checked_add(role.level, 1);
        const auto next_experience = next_level
            ? model::level_experience_requirement(experience_thresholds_, *next_level) : std::nullopt;
        if (!draw_text_utf8(framebuffer, 152, 41,
                next_experience ? decimal_text(*next_experience) : std::u8string{kMaximumLevel}, text_colors::notice) ||
            !draw_text_utf8(framebuffer, 8, 58, kEquipmentLabel, text_colors::menu_normal)) {
            return false;
        }
        for (std::size_t slot = 0U; slot < role.equipment.size(); ++slot) {
            const auto item_id = role.equipment[slot].value;
            if (item_id >= 0 && static_cast<std::size_t>(item_id) < ranger.items.size() &&
                !draw_text_big5(framebuffer, 8, 75 + 17 * static_cast<int>(slot),
                    text::Big5TextView{fixed_text(ranger.items[static_cast<std::size_t>(item_id)].bytes,
                        model::item_word::secondary_name_begin * 2U, model::item_word::secondary_name_count * 2U)},
                    text_colors::notice)) {
                return false;
            }
        }
        if (!draw_text_utf8(framebuffer, 8, 109, kPracticeLabel, text_colors::menu_normal)) {
            return false;
        }
        const auto practice_id = role.practice_item.value;
        if (practice_id >= 0 && static_cast<std::size_t>(practice_id) < ranger.items.size()) {
            const auto item_index = static_cast<std::size_t>(practice_id);
            const auto& item = ranger.items[item_index];
            const auto cost = model::manual_experience_requirement(role, item, item_index, practice_rules_);
            if (!cost) {
                error_ = "character practice experience requirement is invalid or overflows";
                return false;
            }
            return draw_text_big5(framebuffer, 104, 109,
                       text::Big5TextView{fixed_text(item.bytes, model::item_word::secondary_name_begin * 2U,
                           model::item_word::secondary_name_count * 2U)}, text_colors::notice) &&
                draw_value(u8"修練經驗", role.item_experience, 126) &&
                draw_value(u8"所需經驗", cost->experience, 143);
        }
        return true;
    }
    if (!draw_text_utf8(framebuffer, 8, 3, kMagicLabel, text_colors::menu_normal)) {
        return false;
    }
    for (std::size_t slot = 0U; slot < role.magic_ids.size(); ++slot) {
        const auto magic_id = role.magic_ids[slot].value;
        if (magic_id <= 0 || static_cast<std::size_t>(magic_id) >= ranger.magics.size()) {
            continue;
        }
        const auto row = 20 + 16 * static_cast<int>(slot);
        if (!draw_text_big5(framebuffer, 8, row,
                text::Big5TextView{fixed_text(ranger.magics[static_cast<std::size_t>(magic_id)].bytes,
                    model::magic_word::name_byte, model::magic_word::name_bytes)}, text_colors::notice) ||
            !draw_text_utf8(framebuffer, 152, row, decimal_text(role.magic_levels[slot] / 100 + 1), text_colors::selected)) {
            return false;
        }
    }
    return true;
}

bool BattleRenderer::render_character_status(
    const model::RuntimeRangerState& ranger,
    const std::int16_t role_id,
    const std::uint8_t page,
    render::IndexedFramebuffer& framebuffer,
    const model::PlaythroughLimits& limits) {
    if (!valid() || role_id < 0 || static_cast<std::size_t>(role_id) >= ranger.roles.size() ||
        page >= character_status_page_count(ranger, role_id)) {
        return false;
    }
    if (character_status_page_count(ranger, role_id) == 4U) {
        return render_wide_character_status(ranger, role_id, page, framebuffer, limits);
    }
    const auto& role = ranger.roles[static_cast<std::size_t>(role_id)];
    const auto name_storage = role.legacy_name();
    if (!draw_box(framebuffer, 55, 0, 210U, 200U) ||
        !draw_portrait(
            framebuffer,
            role.head_id,
            78,
            68)) {
        return false;
    }
    const auto name_extent = legacy_name_extent(name_storage);
    if (name_extent.has_value() &&
        !draw_text_big5(
            framebuffer,
            104 - 4 * *name_extent,
            70,
            text::Big5TextView{zero_terminated_prefix(name_storage)},
            text_colors::selected)) {
        return false;
    }

    const auto draw_number = [this, &framebuffer](
                                 const int x,
                                 const int y,
                                 const std::int64_t value,
                                 const int width,
                                 const render::TextColors color = text_colors::notice) {
        return draw_text_utf8(framebuffer, x, y, decimal_text(value, width), color);
    };
    if (page == 0U) {
        const auto hurt = model::hurt_band(role.hurt, limits.hurt_ratio_denominator);
        if (!hurt.has_value()) {
            return false;
        }
        const auto hurt_color = *hurt == model::HurtBand::severe ? text_colors::severe_injury
            : *hurt == model::HurtBand::moderate ? text_colors::moderate_injury
                                               : text_colors::notice;
        const auto poison = role.word(model::role_word::poison);
        const auto poison_color = poison == 0 ? text_colors::menu_normal
            : poison >= 50 ? text_colors::severe_poison
                           : text_colors::poison;
        auto mp_color = poison_color;
        switch (role.word(model::role_word::mp_type)) {
        case 0: mp_color = text_colors::yin_mp; break;
        case 1: mp_color = text_colors::notice; break;
        case 2: mp_color = text_colors::selected; break;
        default: break;
        }
        if (!draw_text_utf8(framebuffer, 60, 90, kLevelLabel, text_colors::menu_normal) ||
            !draw_number(100, 90, role.word(model::role_word::level), 3) ||
            !draw_text_utf8(framebuffer, 60, 107, kLifeLabel, text_colors::menu_normal) ||
            !draw_number(97, 107, role.word(model::role_word::hp), 3, hurt_color) ||
            !draw_text_utf8(framebuffer, 120, 107, kSlash, text_colors::selected) ||
            !draw_number(
                127,
                107,
                role.word(model::role_word::maximum_hp),
                3,
                poison_color) ||
            !draw_text_utf8(framebuffer, 60, 124, kMpLabel, text_colors::menu_normal) ||
            !draw_number(97, 124, role.word(model::role_word::mp), 3, mp_color) ||
            !draw_text_utf8(framebuffer, 120, 124, kSlash, mp_color) ||
            !draw_number(127, 124, role.word(model::role_word::maximum_mp), 3, mp_color) ||
            !draw_text_utf8(framebuffer, 60, 141, kPowerLabel, text_colors::menu_normal) ||
            !draw_number(97, 141, role.word(model::role_word::physical_power), 3) ||
            !draw_text_utf8(framebuffer, 120, 141, kSlash, text_colors::selected) ||
            !draw_text_utf8(framebuffer, 127, 141, kHundred, text_colors::menu_normal) ||
            !draw_text_utf8(framebuffer, 60, 158, kExperienceLabel, text_colors::menu_normal) ||
            !draw_number(97, 158, role.unsigned_word(model::role_word::experience), 6) ||
            !draw_text_utf8(framebuffer, 60, 175, kUpgradeLabel, text_colors::menu_normal)) {
            return false;
        }
        const auto level = role.level;
        if (level < 0) {
            return false;
        }
        const auto next_level = model::checked_add(level, 1);
        const auto next_experience = next_level.has_value()
            ? model::level_experience_requirement(experience_thresholds_, *next_level)
            : std::nullopt;
        if (next_experience.has_value()) {
            if (!draw_number(97, 175, *next_experience, 6)) {
                return false;
            }
        } else if (!draw_text_utf8(framebuffer, 97, 175, kMaximumLevel, text_colors::notice)) {
            return false;
        }

        const auto fields = character_status_fields(ranger, role);
        for (std::size_t index = 0U; index < fields.size(); ++index) {
            const auto y = 5 + 17 * static_cast<int>(index);
            if (!fields[index].value.has_value() ||
                !draw_text_utf8(framebuffer, 160, y, fields[index].label, text_colors::selected) ||
                !draw_number(230, y, *fields[index].value, 3)) {
                return false;
            }
        }
        return true;
    }

    if (!draw_text_utf8(framebuffer, 60, 90, kEquipmentLabel, text_colors::menu_normal)) {
        return false;
    }
    for (std::size_t slot = 0U; slot < model::role_word::equipment_count; ++slot) {
        const auto item_id = role.word(model::role_word::equipment_begin + slot);
        if (item_id >= 0 && static_cast<std::size_t>(item_id) < ranger.items.size()) {
            const auto& item = ranger.items[static_cast<std::size_t>(item_id)];
            if (!draw_text_big5(
                    framebuffer,
                    60,
                    107 + 17 * static_cast<int>(slot),
                    text::Big5TextView{fixed_text(
                        item.bytes,
                        model::item_word::secondary_name_begin * 2U,
                        model::item_word::secondary_name_count * 2U)},
                    text_colors::notice)) {
                return false;
            }
        }
    }
    if (!draw_text_utf8(framebuffer, 60, 141, kPracticeLabel, text_colors::menu_normal)) {
        return false;
    }
    const auto practice_item_id = role.word(model::role_word::practice_item);
    if (practice_item_id >= 0 &&
        static_cast<std::size_t>(practice_item_id) < ranger.items.size()) {
        const auto& item = ranger.items[static_cast<std::size_t>(practice_item_id)];
        if (!draw_text_big5(
                framebuffer,
                60,
                158,
                text::Big5TextView{fixed_text(
                    item.bytes,
                    model::item_word::secondary_name_begin * 2U,
                    model::item_word::secondary_name_count * 2U)},
                text_colors::notice) ||
            !draw_number(
                60,
                175,
                role.unsigned_word(model::role_word::item_experience),
                5) ||
            !draw_text_utf8(framebuffer, 100, 175, kSlash, text_colors::selected)) {
            return false;
        }
        const auto cost = model::manual_experience_requirement(
            role, item, static_cast<std::size_t>(practice_item_id), practice_rules_);
        if (!cost.has_value()) {
            error_ = "character practice experience requirement is invalid or overflows";
            return false;
        }
        if (!draw_number(108, 175, cost->experience, 5, text_colors::menu_normal)) {
            return false;
        }
    }
    if (!draw_text_utf8(framebuffer, 160, 5, kMagicLabel, text_colors::menu_normal)) {
        return false;
    }
    for (std::size_t slot = 0U; slot < model::role_word::magic_count; ++slot) {
        const auto magic_id = role.word(model::role_word::magic_id_begin + slot);
        if (magic_id <= 0 || static_cast<std::size_t>(magic_id) >= ranger.magics.size()) {
            continue;
        }
        const auto y = 22 + 17 * static_cast<int>(slot);
        if (!draw_text_big5(
                framebuffer,
                160,
                y,
                text::Big5TextView{fixed_text(
                    ranger.magics[static_cast<std::size_t>(magic_id)].bytes,
                    model::magic_word::name_byte,
                    model::magic_word::name_bytes)},
                text_colors::notice) ||
            !draw_number(
                242,
                y,
                role.magic_levels[slot] / 100 + 1,
                2,
                text_colors::selected)) {
            return false;
        }
    }
    return true;
}

bool BattleRenderer::render_item_effect(
    const model::RuntimeRangerState& ranger,
    const std::int16_t item_id,
    const BattleItemEffectResult& effect,
    render::IndexedFramebuffer& framebuffer) {
    if (!valid() || item_id < 0 || static_cast<std::size_t>(item_id) >= ranger.items.size() ||
        effect.poison_overflow_damage < 0) {
        return false;
    }
    std::vector<std::int64_t> values{effect.deltas.begin(), effect.deltas.end()};
    values.push_back(-effect.poison_overflow_damage);
    std::vector<std::u8string> numbers;
    numbers.reserve(values.size());
    auto width = static_cast<int>(effect.panel_width);
    for (const auto delta : values) {
        auto number = decimal_text(delta);
        if (delta < 0) {
            number.erase(number.begin());
        }
        if (number.size() < 3U) {
            number.insert(0U, 3U - number.size(), u8' ');
        }
        width = std::max(width, 124 + static_cast<int>(number.size()) * 8);
        numbers.push_back(std::move(number));
    }
    const auto left = effect.panel_x - (width - effect.panel_width) / 2;
    if (!draw_box(
            framebuffer, left, effect.panel_y, static_cast<std::uint16_t>(width),
            static_cast<std::uint16_t>(effect.panel_height))) {
        return false;
    }
    const auto& item = ranger.items[static_cast<std::size_t>(item_id)];
    const auto name = fixed_text(
        item.bytes,
        2U * model::item_word::secondary_name_begin,
        2U * model::item_word::secondary_name_count);
    text::GameText header;
    header.append_utf8(kUseItemPrefix);
    header.append_legacy(text::Big5TextView{name});
    if (!draw_text_mixed(
            framebuffer, left + 5, effect.panel_y + 7, header, text_colors::selected)) {
        return false;
    }
    std::int16_t visible_row = 0;
    for (std::size_t index = 0U; index < values.size(); ++index) {
        const auto delta = values[index];
        if (delta == 0) {
            continue;
        }
        const auto y = effect.panel_y + 27 + 18 * visible_row;
        if (!draw_text_utf8(
                framebuffer,
                left + 5,
                y,
                kItemEffectLabels[index < effect.deltas.size() ? index : 0U],
                text_colors::notice)) {
            return false;
        }
        if (index == 4U) {
            if (!draw_text_utf8(framebuffer, left + 85, y, kItemMpTypeChanged, text_colors::notice)) {
                return false;
            }
        } else {
            if (!draw_text_utf8(
                    framebuffer,
                    left + 85,
                    y,
                    delta > 0 ? kItemIncrease : kItemDecrease,
                    delta > 0 ? text_colors::notice : text_colors::negative_value)) {
                return false;
            }
            if (!draw_text_utf8(
                    framebuffer, left + 117, y, numbers[index], text_colors::notice)) {
                return false;
            }
        }
        ++visible_row;
    }
    return true;
}

bool BattleRenderer::draw_box(
    render::IndexedFramebuffer& framebuffer,
    const int x,
    const int y,
    const std::uint16_t width,
    const std::uint16_t height) const noexcept {
    if (width <= 10U || height <= 10U) {
        return false;
    }
    const auto blend = [this, &framebuffer](
                           const int left,
                           const int top,
                           const int rectangle_width,
                           const int rectangle_height) {
        const auto begin_x = std::max(left, 0);
        const auto end_x = std::min(
            left + rectangle_width, framebuffer.coordinate_width());
        const auto begin_y = std::max(top, 0);
        const auto end_y = std::min(
            top + rectangle_height, framebuffer.coordinate_height());
        if (begin_x >= end_x || begin_y >= end_y) {
            return;
        }
        static_cast<void>(framebuffer.transform_rectangle(
            begin_x,
            begin_y,
            end_x - begin_x,
            end_y - begin_y,
            [this](std::uint8_t& destination) {
                destination = blend_pixel(
                    palette_colors::black, destination, 4);
            }));
    };
    const auto w = static_cast<int>(width);
    const auto h = static_cast<int>(height);
    blend(x + 5, y, w - 10, 1);
    blend(x + 4, y + 1, w - 8, 1);
    blend(x + 3, y + 2, w - 6, 1);
    blend(x + 2, y + 3, w - 4, 1);
    blend(x + 1, y + 4, w - 2, 1);
    blend(x, y + 5, w, h - 10);
    blend(x + 1, y + h - 5, w - 2, 1);
    blend(x + 2, y + h - 4, w - 4, 1);
    blend(x + 3, y + h - 3, w - 6, 1);
    blend(x + 4, y + h - 2, w - 8, 1);
    blend(x + 5, y + h - 1, w - 10, 1);

    const auto fill = [&framebuffer](
                          const int left,
                          const int top,
                          const int rectangle_width,
                          const int rectangle_height) {
        return framebuffer.fill_rectangle(
            left,
            top,
            static_cast<std::uint16_t>(rectangle_width),
            static_cast<std::uint16_t>(rectangle_height),
            palette_colors::panel_outline);
    };
    return fill(x + 5, y + 1, w - 10, 1) &&
        fill(x + 4, y + 2, 1, 2) && fill(x + w - 5, y + 2, 1, 2) &&
        fill(x + 2, y + 4, 2, 1) && fill(x + w - 4, y + 4, 2, 1) &&
        fill(x + 1, y + 5, 1, h - 10) && fill(x + w - 2, y + 5, 1, h - 10) &&
        fill(x + 2, y + h - 5, 2, 1) && fill(x + w - 4, y + h - 5, 2, 1) &&
        fill(x + 4, y + h - 4, 1, 2) && fill(x + w - 5, y + h - 4, 1, 2) &&
        fill(x + 5, y + h - 2, w - 10, 1);
}

bool BattleRenderer::draw_text_utf8(
    render::IndexedFramebuffer& framebuffer,
    const int x,
    const int y,
    const std::u8string_view text,
    const render::TextColors colors) {
    if (!big5_cache_.has_value()) {
        return false;
    }
    return render::draw_text_utf8(
        framebuffer,
        x,
        y,
        text,
        ascii_font_,
        *big5_cache_,
        colors);
}

bool BattleRenderer::draw_text_mixed(
    render::IndexedFramebuffer& framebuffer,
    const int x,
    const int y,
    const text::GameText& text,
    const render::TextColors colors) {
    if (!big5_cache_.has_value()) {
        return false;
    }
    return render::draw_text_mixed(
        framebuffer,
        x,
        y,
        text,
        ascii_font_,
        *big5_cache_,
        colors);
}

bool BattleRenderer::draw_text_big5(
    render::IndexedFramebuffer& framebuffer,
    const int x,
    const int y,
    const text::Big5TextView text,
    const render::TextColors colors) {
    if (!big5_cache_.has_value()) {
        return false;
    }
    return render::draw_text_big5(
        framebuffer,
        x,
        y,
        text,
        ascii_font_,
        *big5_cache_,
        colors);
}

std::array<std::pair<std::u8string_view, std::optional<std::int64_t>>, 11>
BattleRenderer::character_status_abilities(
    const model::RuntimeRangerState& ranger, const model::RoleState& role,
    const std::int64_t playthrough) const {
    const auto fields = character_status_fields(ranger, role, playthrough);
    std::array<std::pair<std::u8string_view, std::optional<std::int64_t>>, 11> result{};
    for (std::size_t index = 0U; index < fields.size(); ++index) {
        result[index] = {fields[index].label, fields[index].value};
    }
    return result;
}

const resource::SpriteFrameView* BattleRenderer::portrait_frame(
    const std::int16_t portrait_id) const {
    if (portrait_id < 0 || static_cast<std::size_t>(portrait_id) >= portraits_.entry_count()) {
        return nullptr;
    }
    return archive_frame(
        portraits_, portrait_frame_cache_, static_cast<std::size_t>(portrait_id));
}

std::optional<std::int64_t> BattleRenderer::next_level_experience(
    const std::int64_t level) const {
    const auto next_level = model::checked_add(level, 1);
    return next_level
        ? model::level_experience_requirement(experience_thresholds_, *next_level) : std::nullopt;
}

bool BattleRenderer::draw_portrait(
    render::IndexedFramebuffer& framebuffer,
    const std::int16_t portrait_id,
    const int x,
    const int y) const {
    if (portrait_id < 0 || static_cast<std::size_t>(portrait_id) >= portraits_.entry_count()) {
        return false;
    }
    const auto* frame = archive_frame(
        portraits_, portrait_frame_cache_, static_cast<std::size_t>(portrait_id));
    if (frame == nullptr) {
        return false;
    }
    render::draw_rle_sprite(framebuffer, *frame, x, y);
    return true;
}

const resource::SpriteFrameView* BattleRenderer::item_icon_frame(
    const std::int16_t item_id) const {
    const auto sprite_index = render::legacy_item_sprite_index(item_id);
    if (!sprite_index.has_value() || *sprite_index >= item_sprites_.entry_count()) {
        return nullptr;
    }
    return archive_frame(item_sprites_, item_frame_cache_, *sprite_index);
}

bool BattleRenderer::draw_item_icon(
    render::IndexedFramebuffer& framebuffer,
    const std::int16_t item_id,
    const int x,
    const int y) const {
    const auto sprite_index = render::legacy_item_sprite_index(item_id);
    if (!sprite_index.has_value() || *sprite_index >= item_sprites_.entry_count()) {
        return false;
    }
    const auto* frame = archive_frame(item_sprites_, item_frame_cache_, *sprite_index);
    if (frame == nullptr) {
        return false;
    }
    render::draw_rle_sprite(framebuffer, *frame, x, y);
    return true;
}

bool BattleRenderer::load_fight_package(const std::int16_t fight_head_id) {
    if (fight_head_id < 0 || fight_head_id > 999) {
        return false;
    }
    const auto& names = data_root_.asset_names();
    const auto index_name = names.name(resource::AssetFileKind::fight_index, fight_head_id);
    const auto group_name = names.name(resource::AssetFileKind::fight_group, fight_head_id);
    if (!index_name.has_value() || !group_name.has_value()) {
        return false;
    }
    auto archive = resource::PackedArchive::open(
        data_root_.path() / *index_name, data_root_.path() / *group_name);
    if (!archive.valid()) {
        return false;
    }
    fight_sprites_ = std::move(archive);
    fight_frame_cache_.clear();
    return true;
}

std::span<const std::uint8_t> BattleRenderer::fight_entry(
    const std::int32_t legacy_id) const {
    if (legacy_id < 0 || legacy_id > 0x7FFE) {
        return {};
    }
    const auto pointer_index = static_cast<std::size_t>(legacy_id / 2);
    if (pointer_index >= static_cast<std::size_t>(kBattleFightPointerBase) &&
        fight_sprites_.has_value()) {
        const auto local_index = pointer_index - static_cast<std::size_t>(kBattleFightPointerBase);
        if (local_index < fight_sprites_->entry_count()) {
            return fight_sprites_->entry(local_index);
        }
    }
    if (pointer_index >= static_cast<std::size_t>(kBattleEffectPointerBase)) {
        const auto local_index = pointer_index - static_cast<std::size_t>(kBattleEffectPointerBase);
        if (local_index < effect_sprites_.entry_count()) {
            return effect_sprites_.entry(local_index);
        }
    }
    if (pointer_index <= battlefield_offsets_.size()) {
        const auto begin = pointer_index == 0U
            ? 0U
            : static_cast<std::size_t>(battlefield_offsets_[pointer_index - 1U]);
        const auto end = pointer_index < battlefield_offsets_.size()
            ? static_cast<std::size_t>(battlefield_offsets_[pointer_index])
            : battlefield_group_.size();
        if (end >= begin && end <= battlefield_group_.size()) {
            return std::span<const std::uint8_t>{battlefield_group_}.subspan(
                begin, end - begin);
        }
    }
    return {};
}

const resource::SpriteFrameView* BattleRenderer::archive_frame(
    const resource::PackedArchive& archive,
    std::vector<std::optional<resource::SpriteFrameView>>& cache,
    const std::size_t index) const {
    if (index >= archive.entry_count() || index >= cache.size()) {
        return nullptr;
    }
    if (!cache[index].has_value()) {
        cache[index].emplace(resource::SpriteFrameView::parse(archive.entry(index)));
    }
    return cache[index]->valid() ? &*cache[index] : nullptr;
}

const resource::SpriteFrameView* BattleRenderer::fight_frame(
    const std::int32_t legacy_id) const {
    const auto found = fight_frame_cache_.find(legacy_id);
    if (found != fight_frame_cache_.end()) {
        return found->second.valid() ? &found->second : nullptr;
    }
    const auto [entry, inserted] = fight_frame_cache_.emplace(
        legacy_id, resource::SpriteFrameView::parse(fight_entry(legacy_id)));
    static_cast<void>(inserted);
    return entry->second.valid() ? &entry->second : nullptr;
}

bool BattleRenderer::draw_fight_sprite(
    render::IndexedFramebuffer& framebuffer,
    const std::int32_t legacy_id,
    const int anchor_x,
    const int anchor_y) const {
    const auto* frame = fight_frame(legacy_id);
    if (frame == nullptr) {
        return false;
    }
    render::draw_rle_sprite(framebuffer, *frame, anchor_x, anchor_y);
    return true;
}

bool BattleRenderer::draw_tinted_fight_sprite(
    render::IndexedFramebuffer& framebuffer,
    const std::int32_t legacy_id,
    const int anchor_x,
    const int anchor_y,
    const render::PaletteIndex color) const {
    const auto* frame = fight_frame(legacy_id);
    if (frame == nullptr) {
        return false;
    }
    const auto left = anchor_x - static_cast<int>(frame->x_offset());
    const auto top = anchor_y - static_cast<int>(frame->y_offset());
    for (std::size_t row_index = 0U; row_index < frame->rows().size(); ++row_index) {
        const auto y = top + static_cast<int>(row_index);
        auto x = left;
        for (const auto& run : frame->rows()[row_index].runs) {
            x += static_cast<int>(run.skip);
            for ([[maybe_unused]] const auto pixel : run.pixels) {
                if (y >= 0 && y < framebuffer.coordinate_height() &&
                    x >= 0 && x < framebuffer.coordinate_width()) {
                    framebuffer.draw_pixel(x, y, color);
                }
                ++x;
            }
        }
    }
    return true;
}

bool BattleRenderer::draw_area_overlay(
    render::IndexedFramebuffer& framebuffer, const int anchor_x, const int anchor_y) const {
    constexpr std::uint8_t kAreaColor = render::legacy_color::text::severe_injury.foreground;
    constexpr std::int16_t kAreaWeight = 2;
    const auto* frame = archive_frame(cloud_sprites_, cloud_frame_cache_, 4U);
    if (frame == nullptr) {
        return false;
    }
    const auto left = anchor_x - static_cast<int>(frame->x_offset());
    const auto top = anchor_y - static_cast<int>(frame->y_offset());
    for (std::size_t row_index = 0U; row_index < frame->rows().size(); ++row_index) {
        const auto y = top + static_cast<int>(row_index);
        auto x = left;
        for (const auto& run : frame->rows()[row_index].runs) {
            x += static_cast<int>(run.skip);
            for (std::size_t pixel = 0U; pixel < run.pixels.size(); ++pixel) {
                if (y >= 0 && y < framebuffer.coordinate_height() &&
                    x >= 0 && x < framebuffer.coordinate_width()) {
                    static_cast<void>(framebuffer.transform_rectangle(
                        x, y, 1, 1, [this](std::uint8_t& destination) {
                            destination = blend_pixel(kAreaColor, destination, kAreaWeight);
                        }));
                }
                ++x;
            }
        }
    }
    return true;
}

bool BattleRenderer::draw_cursor_overlay(
    render::IndexedFramebuffer& framebuffer,
    const std::int16_t variant,
    const int anchor_x,
    const int anchor_y,
    const std::int16_t source_weight) const {
    if (variant < 0 || variant > 1 || source_weight < 0 || source_weight > 8) {
        return false;
    }
    const auto* frame = archive_frame(
        cloud_sprites_, cloud_frame_cache_, static_cast<std::size_t>(variant) + 4U);
    if (frame == nullptr) {
        return false;
    }
    const auto left = anchor_x - static_cast<int>(frame->x_offset());
    const auto top = anchor_y - static_cast<int>(frame->y_offset());
    for (std::size_t row_index = 0U; row_index < frame->rows().size(); ++row_index) {
        const auto y = top + static_cast<int>(row_index);
        auto x = left;
        for (const auto& run : frame->rows()[row_index].runs) {
            x += static_cast<int>(run.skip);
            for (const auto source : run.pixels) {
                if (y >= 0 && y < framebuffer.coordinate_height() &&
                    x >= 0 && x < framebuffer.coordinate_width()) {
                    static_cast<void>(framebuffer.transform_rectangle(
                        x,
                        y,
                        1,
                        1,
                        [this, source, source_weight](std::uint8_t& destination) {
                            destination = blend_pixel(
                                source, destination, source_weight);
                        }));
                }
                ++x;
            }
        }
    }
    return true;
}

bool BattleRenderer::draw_damage_text(
    render::IndexedFramebuffer& framebuffer,
    const BattleRenderCommand& command) {
    std::u8string text;
    text.push_back(command.overlay_variant < 0 ? u8'-' : u8'+');
    text.append(decimal_text(command.value, 3));
    // 战场以原生坐标绘制；数字字高按画面换算为10个参考像素（比战斗面板字号大一号），
    // 16行点阵按此比例缩放。
    constexpr int kDamageReferenceHeight = 10;
    constexpr int kGlyphRows = 16;
    const auto glyph_height = std::max(render::scale_legacy_reference_length(
        kDamageReferenceHeight, framebuffer.coordinate_width(), framebuffer.coordinate_height()), 1);
    const auto scaled = [glyph_height](const int length) {
        return length * glyph_height / kGlyphRows;
    };
    const auto glyph_count = static_cast<int>(text.size());
    const auto width = scaled(8 * glyph_count + 1);
    const auto height = scaled(16);
    // 以原版位置的文字中心为中心。
    auto left = command.screen_x + 4 * glyph_count - width / 2;
    const auto top = command.screen_y + 8 - height / 2;
    // 沿用原版右缘规则：超过4个字符且起点在画面内时，左移到不越出右边缘。
    if (glyph_count > 4 && left >= 0 && left < framebuffer.coordinate_width() - scaled(8)) {
        left = std::min(left, std::max(0, framebuffer.coordinate_width() - width));
    }
    if (ascii_font_.size() < 128U * 16U) {
        return false;
    }
    const auto colors = render::TextColors::from_legacy_packed(
        std::bit_cast<std::uint16_t>(command.style));
    const auto fill = [&framebuffer](const int x0, const int y0, const int x1, const int y1,
                          const std::uint8_t color) {
        const auto clipped_left = std::max(x0, 0);
        const auto clipped_top = std::max(y0, 0);
        const auto clipped_right = std::min(x1, framebuffer.coordinate_width());
        const auto clipped_bottom = std::min(y1, framebuffer.coordinate_height());
        if (clipped_right > clipped_left && clipped_bottom > clipped_top) {
            static_cast<void>(framebuffer.fill_rectangle(clipped_left, clipped_top,
                static_cast<std::uint16_t>(clipped_right - clipped_left),
                static_cast<std::uint16_t>(clipped_bottom - clipped_top), color));
        }
    };
    for (int glyph = 0; glyph < glyph_count; ++glyph) {
        const auto character = static_cast<std::size_t>(text[static_cast<std::size_t>(glyph)]);
        const auto* bitmap = ascii_font_.data() + character * 16U;
        for (int row = 0; row < 16; ++row) {
            auto mask = std::uint8_t{0x80U};
            for (int column = 0; column < 8; ++column) {
                if ((bitmap[row] & mask) != 0U) {
                    // 与原版相同：前景像素右侧一格画阴影，后续前景可覆盖阴影。
                    const auto cell = 8 * glyph + column;
                    fill(left + scaled(cell), top + scaled(row), left + scaled(cell + 1),
                        top + scaled(row + 1), colors.foreground);
                    fill(left + scaled(cell + 1), top + scaled(row), left + scaled(cell + 2),
                        top + scaled(row + 1), colors.right_shadow);
                }
                mask = static_cast<std::uint8_t>(mask >> 1U);
            }
        }
    }
    return true;
}

std::uint8_t BattleRenderer::blend_pixel(
    const std::uint8_t source,
    const std::uint8_t destination,
    const std::int16_t source_weight) const noexcept {
    const auto destination_weight = 8 - source_weight;
    const auto weighted = [source_weight, destination_weight](
                              const std::uint8_t source_component,
                              const std::uint8_t destination_component) {
        return static_cast<std::uint8_t>(
            source_weight * source_component / 32 +
            destination_weight * destination_component / 32);
    };
    const auto red = weighted(palette_[source].red, palette_[destination].red);
    const auto green = weighted(palette_[source].green, palette_[destination].green);
    const auto blue = weighted(palette_[source].blue, palette_[destination].blue);
    return rgb4_lookup_[static_cast<std::size_t>(red) * 256U +
                        static_cast<std::size_t>(green) * 16U + blue];
}

}  // namespace openlegend::battle
