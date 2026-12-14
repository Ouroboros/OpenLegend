#include "openlegend/attributes.hpp"
#include "openlegend/ui/game_menu.hpp"

#include <algorithm>

#include "openlegend/input/legacy_key.hpp"

namespace openlegend::ui {
namespace {

NODISCARD constexpr bool confirms(const std::uint8_t key) noexcept {
    return key == input::legacy_key::enter || key == input::legacy_key::space ||
        key == input::legacy_key::keypad_insert;
}

template <typename Integer>
void move_down(Integer& selection, const Integer count) noexcept {
    if (count == 0) {
        return;
    }
    selection = selection + 1 == count ? 0 : static_cast<Integer>(selection + 1);
}

template <typename Integer>
void move_up(Integer& selection, const Integer count) noexcept {
    if (count == 0) {
        return;
    }
    selection = selection == 0 ? static_cast<Integer>(count - 1)
                               : static_cast<Integer>(selection - 1);
}

void move_slot_page_down(std::uint16_t& selection) noexcept {
    selection = static_cast<std::uint16_t>(
        std::min<std::uint32_t>(
            static_cast<std::uint32_t>(selection) + kSaveListPageSize,
            kSaveSlotCount - 1U));
}

void move_slot_page_up(std::uint16_t& selection) noexcept {
    selection = selection < kSaveListPageSize
        ? 0U
        : static_cast<std::uint16_t>(selection - kSaveListPageSize);
}

}  // namespace

void GameMenuController::set_context(const GameMenuContext context) noexcept {
    context_ = context;
    if (selection_ >= visible_main_items()) {
        selection_ = 0U;
    }
    if (context_ == GameMenuContext::scene &&
        (screen_ == GameMenuScreen::system || screen_ == GameMenuScreen::load_slots ||
         screen_ == GameMenuScreen::save_slots ||
         screen_ == GameMenuScreen::delete_confirmation ||
         screen_ == GameMenuScreen::quit_confirmation)) {
        screen_ = GameMenuScreen::main;
    }
}

void GameMenuController::set_party_count(const std::uint8_t count) noexcept {
    party_count_ = std::clamp<std::uint8_t>(count, 1U, 6U);
    set_all_party_options();
}

void GameMenuController::set_party_abilities(
    const std::array<std::int64_t, 6U>& medicine,
    const std::array<std::int64_t, 6U>& detoxification) noexcept {
    medicine_abilities_ = medicine;
    detoxification_abilities_ = detoxification;
}

void GameMenuController::set_inventory_count(const std::uint16_t count) noexcept {
    base_inventory_count_ = std::min<std::uint16_t>(count, 200U);
    std::ranges::fill(base_inventory_slots_, static_cast<std::int16_t>(-1));
    for (std::uint16_t index = 0U; index < base_inventory_count_; ++index) {
        base_inventory_slots_[index] = static_cast<std::int16_t>(index);
    }
    apply_item_category();
}

void GameMenuController::set_inventory_slots(
    const std::span<const std::int16_t> slots) noexcept {
    base_inventory_count_ = static_cast<std::uint16_t>(
        std::min<std::size_t>(slots.size(), base_inventory_slots_.size()));
    std::ranges::fill(base_inventory_slots_, static_cast<std::int16_t>(-1));
    std::ranges::copy(slots.first(base_inventory_count_), base_inventory_slots_.begin());
    apply_item_category();
}

void GameMenuController::set_inventory_categories(
    const std::span<const std::uint8_t> categories) noexcept {
    std::ranges::fill(base_inventory_categories_, std::uint8_t{6U});
    std::ranges::copy(
        categories.first(std::min<std::size_t>(
            categories.size(), base_inventory_categories_.size())),
        base_inventory_categories_.begin());
    apply_item_category();
}

void GameMenuController::move_item_cursor(const int delta) noexcept {
    if (inventory_count_ == 0U) {
        item_cursor_ = 0U;
        item_scroll_ = 0U;
        return;
    }
    const auto last = static_cast<int>(inventory_count_) - 1;
    const auto target = static_cast<int>(item_cursor_) + delta;
    const auto page = static_cast<int>(kItemListVisibleRows);
    if (delta == page || delta == -page) {
        // 翻页：可见区整体移动一页，光标保持在屏内同一行，两端停住。
        const auto maximum_scroll = std::max(static_cast<int>(inventory_count_) - page, 0);
        item_scroll_ = static_cast<std::uint16_t>(
            std::clamp(static_cast<int>(item_scroll_) + delta, 0, maximum_scroll));
    }
    // 单步上下在首尾循环；翻页与跳转停在两端。
    item_cursor_ = static_cast<std::uint16_t>(
        delta == -1 && target < 0     ? last
        : delta == 1 && target > last ? 0
                                      : std::clamp(target, 0, last));
    if (item_cursor_ < item_scroll_) {
        item_scroll_ = item_cursor_;
    } else if (item_cursor_ >= item_scroll_ + kItemListVisibleRows) {
        item_scroll_ = static_cast<std::uint16_t>(item_cursor_ - kItemListVisibleRows + 1U);
    }
}

void GameMenuController::apply_item_category() noexcept {
    // 分类 0 为全部；其余按注入的槽位分类过滤。
    std::ranges::fill(inventory_slots_, static_cast<std::int16_t>(-1));
    std::uint16_t count = 0U;
    for (std::uint16_t index = 0U; index < base_inventory_count_; ++index) {
        if (item_category_selection_ != 0U &&
            base_inventory_categories_[index] != item_category_selection_) {
            continue;
        }
        inventory_slots_[count++] = base_inventory_slots_[index];
    }
    inventory_count_ = count;
    move_item_cursor(0);
}

void GameMenuController::complete_party_action(
    const std::int64_t amount,
    const std::optional<std::int64_t> hurt_amount) noexcept {
    if (screen_ == GameMenuScreen::party_notice &&
        (pending_party_command_ == GameMenuCommand::medicine ||
         pending_party_command_ == GameMenuCommand::detoxification)) {
        party_action_amount_ = amount;
        party_action_hurt_amount_ = hurt_amount;
    }
}

void GameMenuController::complete_slot_operation() noexcept {
    if (screen_ == GameMenuScreen::load_slots || screen_ == GameMenuScreen::save_slots) {
        screen_ = GameMenuScreen::system;
    }
}

void GameMenuController::begin_item_target_selection(
    const GameMenuItemTargetKind kind) noexcept {
    pending_party_command_ = GameMenuCommand::items;
    item_target_kind_ = kind;
    set_all_party_options();
    party_stage_ = GameMenuPartyStage::direct;
    party_selection_ = 0U;
    screen_ = GameMenuScreen::party_select;
}

void GameMenuController::show_item_confirmation(
    const GameMenuItemConfirmation confirmation) noexcept {
    item_confirmation_ = confirmation;
    screen_ = GameMenuScreen::item_confirmation;
}

void GameMenuController::show_notice(const GameMenuNotice notice) noexcept {
    notice_ = notice;
    screen_ = GameMenuScreen::notice;
}

GameMenuResult GameMenuController::handle_key(const std::uint8_t translated_key) noexcept {
    if (screen_ == GameMenuScreen::party_notice) {
        if (translated_key != 0U) {
            screen_ = GameMenuScreen::main;
            party_action_amount_.reset();
            party_action_hurt_amount_.reset();
        }
        return {};
    }
    if (screen_ == GameMenuScreen::quit_confirmation) {
        if (translated_key == input::legacy_key::yes) {
            screen_ = GameMenuScreen::system;
            return {GameMenuCommand::exit_game, 0U, 0U};
        }
        if (translated_key == input::legacy_key::no) {
            screen_ = GameMenuScreen::system;
        }
        return {};
    }
    if (screen_ == GameMenuScreen::delete_confirmation) {
        if (translated_key == input::legacy_key::yes) {
            screen_ = delete_return_screen_;
            return {GameMenuCommand::delete_slot, slot_selection_, 0U};
        }
        if (translated_key == input::legacy_key::no) {
            screen_ = delete_return_screen_;
        }
        return {};
    }
    if (screen_ == GameMenuScreen::status_panel) {
        if (translated_key == input::legacy_key::down) {
            move_down(party_selection_, party_option_count_);
        } else if (translated_key == input::legacy_key::up) {
            move_up(party_selection_, party_option_count_);
        } else if (translated_key == input::legacy_key::right) {
            status_page_ = static_cast<std::uint8_t>((status_page_ + 1U) % status_page_count_);
        } else if (translated_key == input::legacy_key::left) {
            status_page_ = status_page_ == 0U
                ? static_cast<std::uint8_t>(status_page_count_ - 1U)
                : static_cast<std::uint8_t>(status_page_ - 1U);
        } else if (translated_key == input::legacy_key::escape || confirms(translated_key)) {
            screen_ = GameMenuScreen::main;
            status_page_ = 0U;
        }
        return {};
    }
    if (screen_ == GameMenuScreen::item_effect || screen_ == GameMenuScreen::notice) {
        // 物品效果与物品相关提示看完后回到物品页，其余提示回主菜单。
        if (translated_key != 0U) {
            screen_ = screen_ == GameMenuScreen::item_effect ||
                    notice_ != GameMenuNotice::leave_protagonist
                ? GameMenuScreen::items : GameMenuScreen::main;
        }
        return {};
    }
    if (screen_ == GameMenuScreen::item_confirmation) {
        return {};
    }

    if (translated_key == input::legacy_key::down) {
        switch (screen_) {
        case GameMenuScreen::main: move_down(selection_, visible_main_items()); break;
        case GameMenuScreen::party_select: move_down(party_selection_, party_option_count_); break;
        case GameMenuScreen::items: move_item_cursor(1); break;
        case GameMenuScreen::system: move_down(system_selection_, std::uint8_t{3U}); break;
        case GameMenuScreen::load_slots:
        case GameMenuScreen::save_slots: move_down(slot_selection_, kSaveSlotCount); break;
        case GameMenuScreen::party_notice:
        case GameMenuScreen::status_panel:
        case GameMenuScreen::item_confirmation:
        case GameMenuScreen::item_effect:
        case GameMenuScreen::notice:
        case GameMenuScreen::delete_confirmation:
        case GameMenuScreen::quit_confirmation: break;
        }
        return {};
    }
    if (translated_key == input::legacy_key::up) {
        switch (screen_) {
        case GameMenuScreen::main: move_up(selection_, visible_main_items()); break;
        case GameMenuScreen::party_select: move_up(party_selection_, party_option_count_); break;
        case GameMenuScreen::items: move_item_cursor(-1); break;
        case GameMenuScreen::system: move_up(system_selection_, std::uint8_t{3U}); break;
        case GameMenuScreen::load_slots:
        case GameMenuScreen::save_slots: move_up(slot_selection_, kSaveSlotCount); break;
        case GameMenuScreen::party_notice:
        case GameMenuScreen::status_panel:
        case GameMenuScreen::item_confirmation:
        case GameMenuScreen::item_effect:
        case GameMenuScreen::notice:
        case GameMenuScreen::delete_confirmation:
        case GameMenuScreen::quit_confirmation: break;
        }
        return {};
    }
    if (translated_key == input::legacy_key::escape) {
        switch (screen_) {
        case GameMenuScreen::main: return {GameMenuCommand::resume, 0U, 0U};
        case GameMenuScreen::party_select:
            if (party_stage_ == GameMenuPartyStage::target) {
                set_ability_party_options(pending_party_command_);
                party_stage_ = GameMenuPartyStage::source;
                party_selection_ = source_party_selection_;
            } else {
                // 取消选择物品使用对象时回到物品页。
                screen_ = pending_party_command_ == GameMenuCommand::items
                    ? GameMenuScreen::items : GameMenuScreen::main;
            }
            return {};
        case GameMenuScreen::items:
        case GameMenuScreen::system:
            screen_ = GameMenuScreen::main;
            return {};
        case GameMenuScreen::load_slots:
        case GameMenuScreen::save_slots:
            screen_ = GameMenuScreen::system;
            return {};
        case GameMenuScreen::party_notice:
        case GameMenuScreen::status_panel:
        case GameMenuScreen::item_confirmation:
        case GameMenuScreen::item_effect:
        case GameMenuScreen::notice:
        case GameMenuScreen::delete_confirmation:
        case GameMenuScreen::quit_confirmation: break;
        }
    }
    if (screen_ == GameMenuScreen::load_slots ||
        screen_ == GameMenuScreen::save_slots) {
        if (translated_key == input::legacy_key::home) {
            slot_selection_ = 0U;
            return {};
        }
        if (translated_key == input::legacy_key::end) {
            slot_selection_ = static_cast<std::uint16_t>(kSaveSlotCount - 1U);
            return {};
        }
        if (translated_key == input::legacy_key::page_down) {
            move_slot_page_down(slot_selection_);
            return {};
        }
        if (translated_key == input::legacy_key::page_up) {
            move_slot_page_up(slot_selection_);
            return {};
        }
        if (translated_key == input::legacy_key::delete_save) {
            delete_return_screen_ = screen_;
            screen_ = GameMenuScreen::delete_confirmation;
            return {};
        }
    }
    if (screen_ == GameMenuScreen::items) {
        if (translated_key == input::legacy_key::left ||
            translated_key == input::legacy_key::right) {
            item_category_selection_ = translated_key == input::legacy_key::right
                ? static_cast<std::uint8_t>((item_category_selection_ + 1U) % kItemCategoryCount)
                : static_cast<std::uint8_t>(
                      (item_category_selection_ + kItemCategoryCount - 1U) % kItemCategoryCount);
            item_cursor_ = 0U;
            item_scroll_ = 0U;
            apply_item_category();
            return {};
        }
        if (translated_key == input::legacy_key::page_down) {
            move_item_cursor(static_cast<int>(kItemListVisibleRows));
            return {};
        }
        if (translated_key == input::legacy_key::page_up) {
            move_item_cursor(-static_cast<int>(kItemListVisibleRows));
            return {};
        }
        if (translated_key == input::legacy_key::home) {
            move_item_cursor(-static_cast<int>(inventory_count_));
            return {};
        }
        if (translated_key == input::legacy_key::end) {
            move_item_cursor(static_cast<int>(inventory_count_));
            return {};
        }
    }
    if (!confirms(translated_key) ||
        (screen_ == GameMenuScreen::items &&
         translated_key == input::legacy_key::keypad_insert)) {
        return {};
    }

    switch (screen_) {
    case GameMenuScreen::main: return confirm_main();
    case GameMenuScreen::party_select:
        if ((pending_party_command_ == GameMenuCommand::medicine ||
             pending_party_command_ == GameMenuCommand::detoxification) &&
            party_stage_ == GameMenuPartyStage::source) {
            source_party_selection_ = party_selection_;
            source_party_slot_ = selected_party_slot();
            set_all_party_options();
            party_stage_ = GameMenuPartyStage::target;
            party_selection_ = 0U;
            return {};
        }
        if (pending_party_command_ == GameMenuCommand::medicine ||
            pending_party_command_ == GameMenuCommand::detoxification) {
            const auto target_slot = selected_party_slot();
            screen_ = GameMenuScreen::party_notice;
            party_action_amount_.reset();
            party_action_hurt_amount_.reset();
            return {pending_party_command_, source_party_slot_, target_slot};
        }
        if (pending_party_command_ == GameMenuCommand::status) {
            screen_ = GameMenuScreen::status_panel;
            status_page_ = 0U;
            return {};
        }
        if (pending_party_command_ == GameMenuCommand::items) {
            const auto inventory_slot = selected_inventory_slot();
            if (!inventory_slot.has_value()) {
                return {};
            }
            const auto target_slot = selected_party_slot();
            screen_ = GameMenuScreen::main;
            return {GameMenuCommand::items, target_slot, *inventory_slot};
        }
        screen_ = GameMenuScreen::main;
        return {pending_party_command_, 0U, selected_party_slot()};
    case GameMenuScreen::items:
        if (const auto inventory_slot = selected_inventory_slot();
            inventory_slot.has_value()) {
            screen_ = GameMenuScreen::main;
            return {GameMenuCommand::items, 0U, *inventory_slot};
        }
        return {};
    case GameMenuScreen::system:
        slot_selection_ = 0U;
        if (system_selection_ == 0U) {
            screen_ = GameMenuScreen::load_slots;
        } else if (system_selection_ == 1U) {
            screen_ = GameMenuScreen::save_slots;
        } else {
            screen_ = GameMenuScreen::quit_confirmation;
        }
        return {};
    case GameMenuScreen::load_slots:
    case GameMenuScreen::save_slots: {
        const auto command = screen_ == GameMenuScreen::load_slots
                                 ? GameMenuCommand::load_slot
                                 : GameMenuCommand::save_slot;
        return {command, slot_selection_, 0U};
    }
    case GameMenuScreen::party_notice:
    case GameMenuScreen::status_panel:
    case GameMenuScreen::item_confirmation:
    case GameMenuScreen::item_effect:
    case GameMenuScreen::notice:
    case GameMenuScreen::delete_confirmation:
    case GameMenuScreen::quit_confirmation: return {};
    }
    return {};
}

GameMenuResult GameMenuController::confirm_main() noexcept {
    party_action_amount_.reset();
    party_action_hurt_amount_.reset();
    switch (selection_) {
    case 0U:
        pending_party_command_ = GameMenuCommand::medicine;
        set_ability_party_options(pending_party_command_);
        party_stage_ = GameMenuPartyStage::source;
        if (party_option_count_ == 0U) {
            screen_ = GameMenuScreen::party_notice;
            return {};
        }
        break;
    case 1U:
        pending_party_command_ = GameMenuCommand::detoxification;
        set_ability_party_options(pending_party_command_);
        party_stage_ = GameMenuPartyStage::source;
        if (party_option_count_ == 0U) {
            screen_ = GameMenuScreen::party_notice;
            return {};
        }
        break;
    case 2U:
        screen_ = GameMenuScreen::items;
        item_cursor_ = 0U;
        item_scroll_ = 0U;
        apply_item_category();
        return {};
    case 3U:
        pending_party_command_ = GameMenuCommand::status;
        set_all_party_options();
        party_stage_ = GameMenuPartyStage::direct;
        party_selection_ = 0U;
        status_page_ = 0U;
        screen_ = GameMenuScreen::status_panel;
        return {};
    case 4U:
        pending_party_command_ = GameMenuCommand::leave_party;
        set_all_party_options();
        party_stage_ = GameMenuPartyStage::direct;
        break;
    case 5U:
        screen_ = GameMenuScreen::system;
        system_selection_ = 0U;
        return {};
    default: return {};
    }
    screen_ = GameMenuScreen::party_select;
    party_selection_ = 0U;
    return {};
}

void GameMenuController::set_all_party_options() noexcept {
    party_option_count_ = party_count_;
    for (std::uint8_t slot = 0U; slot < party_count_; ++slot) {
        party_options_[slot] = slot;
    }
    if (party_selection_ >= party_option_count_) {
        party_selection_ = 0U;
    }
}

void GameMenuController::set_ability_party_options(const GameMenuCommand command) noexcept {
    const auto& abilities = command == GameMenuCommand::medicine
        ? medicine_abilities_
        : detoxification_abilities_;
    party_option_count_ = 0U;
    for (std::uint8_t slot = 0U; slot < party_count_; ++slot) {
        if (abilities[slot] >= 10) {
            party_options_[party_option_count_++] = slot;
        }
    }
    party_selection_ = 0U;
}

}  // namespace openlegend::ui
