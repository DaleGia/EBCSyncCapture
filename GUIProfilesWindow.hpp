#pragma once

#include "GUIControl.hpp"
#include "profiles/live_profiles.hpp"

class GUIProfilesWindow final : public nanogui::Window {
public:
    GUIProfilesWindow(GUIControl &gui, ebc::profiles::LiveProfiles &live,
                      std::uint16_t width, std::uint16_t height, std::int64_t history,
                      bool enabled)
        : Window(gui.controlScreen, "Detection profiles"), screen_(gui.controlScreen),
          live_(live), width_(width), height_(height), history_(history), enabled_(enabled),
          defaults_(ebc::profiles::defaults()), draft_(ebc::profiles::to_json(live.initial())) {
        setPosition({20, 110});
        setFixedWidth(560);
        setLayout(new nanogui::GroupLayout(10, 6, 10, 0));
        status_ = new nanogui::TextBox(this);
        status_->setEditable(false);
        message_ = new nanogui::TextBox(this);
        message_->setEditable(false);

        auto *preset_row = row();
        presets_ = new nanogui::ComboBox(preset_row, {"Lunar night", "Lunar daytime", "Meteor and fireball"});
        button(preset_row, "Restore default", [this] {
            set_draft(defaults_.at(presets_->selectedIndex()));
        });
        button(preset_row, "New", [this] { set_draft(custom_copy(defaults_.front(), "custom")); });
        button(preset_row, "Duplicate", [this] {
            const auto source = parse();
            set_draft(custom_copy(source, source.id.substr(0, 118) + "-copy"));
        });

        field_ = new nanogui::ComboBox(this);
        field_->setCallback([this](int index) { show_field(index); });
        auto *value_row = row();
        value_ = new nanogui::TextBox(value_row);
        value_->setFixedWidth(355);
        value_->setEditable(true);
        button(value_row, "Set field", [this] {
            const nlohmann::json::json_pointer key(fields_.at(field_->selectedIndex()));
            auto next = draft_;
            const auto &old = draft_.at(key);
            auto replacement = old.is_string() ? nlohmann::json(value_->value())
                                               : nlohmann::json::parse(value_->value());
            const bool type_matches = old.is_number_integer() ? replacement.is_number_integer()
                                    : old.is_number_float() ? replacement.is_number()
                                    : old.type() == replacement.type();
            if (!type_matches) throw std::invalid_argument(fields_.at(field_->selectedIndex()) +
                                                           " requires " + old.type_name());
            next[key] = std::move(replacement);
            next["builtin"] = false;
            // Validate the selected field's type and units at Apply/Save so
            // interdependent fields can be edited together in one draft.
            draft_ = std::move(next);
            report("Draft updated. Apply to activate.");
        });

        auto *file_row = row();
        button(file_row, "Load / Import", [this] {
            const auto path = choose_file(false);
            if (path.empty()) return;
            const auto profile = ebc::profiles::load(path, width_, height_, history_);
            set_draft(profile, path);
        });
        button(file_row, "Save", [this] {
            if (path_.empty()) return save_as();
            const auto profile = validated();
            const auto stored = ebc::profiles::load(path_, width_, height_, history_);
            if (stored.builtin) throw std::invalid_argument("Use Save As to preserve the built-in profile");
            ebc::profiles::save(path_, profile, true, width_, height_, history_);
            report("Saved " + path_.string());
        });
        button(file_row, "Save As / Export", [this] { save_as(); });
        button(file_row, "Delete file", [this] { confirm_delete(); });

        auto *apply_row = row();
        auto *apply = button(apply_row, "Apply at next bin", [this] {
            live_.stage(validated());
            report("Valid profile queued for the next detection-bin boundary.");
            refresh();
        });
        apply->setEnabled(enabled_);
        button(apply_row, "Close", [this] { setVisible(false); });

        collect(draft_, "");
        field_->setItems(fields_);
        show_field(0);
        refresh();
        report("Strings use plain text. Numbers, booleans and arrays use JSON.");
        setVisible(false);
    }

    void open() {
        setVisible(true);
        requestFocus();
        screen_->performLayout();
    }

    void refresh() {
        status_->setValue(enabled_ ? live_.status() : "Detection off. Start with --start-detection to apply profiles.");
        status_->setTooltip(status_->value());
    }

private:
    nanogui::Widget *row() {
        auto *widget = new nanogui::Widget(this);
        widget->setLayout(new nanogui::BoxLayout(nanogui::Orientation::Horizontal,
            nanogui::Alignment::Middle, 0, 6));
        return widget;
    }

    nanogui::Button *button(nanogui::Widget *parent, const char *label,
                             std::function<void()> action) {
        auto *result = new nanogui::Button(parent, label);
        result->setCallback([this, action = std::move(action)] {
            try { action(); }
            catch (const std::exception &error) { report(std::string("Error: ") + error.what()); }
        });
        return result;
    }

    void report(const std::string &text) {
        message_->setValue(text);
        message_->setTooltip(text);
    }

    static std::filesystem::path choose_file(bool save) {
        return nanogui::file_dialog({{"json", "Detection profile JSON"}}, save);
    }

    static ebc::profiles::DetectionProfile custom_copy(const ebc::profiles::DetectionProfile &source,
                                                       const std::string &id) {
        return ebc::profiles::duplicate(source, id, source.name.substr(0, 246) + " copy");
    }

    void collect(const nlohmann::json &value, const std::string &prefix) {
        for (auto item = value.begin(); item != value.end(); ++item) {
            if (prefix.empty() && (item.key() == "schema" || item.key() == "version" ||
                item.key() == "configuration_revision" || item.key() == "builtin")) continue;
            const auto key = prefix + '/' + item.key();
            if (item->is_object()) collect(*item, key);
            else fields_.push_back(key);
        }
    }

    void show_field(int index) {
        const auto &key = fields_.at(index);
        const auto &field = draft_.at(nlohmann::json::json_pointer(key));
        value_->setValue(field.is_string() ? field.get<std::string>() : field.dump());
        const bool later_stage = key == "/integration_windows_us" ||
            key.find("/adaptive_threshold/") == 0 || key.find("/hot_pixels/") == 0;
        value_->setTooltip(later_stage ? "Stored in the profile for the multi-window, adaptive or hot-pixel processing stage."
                                        : key);
    }

    void set_draft(const ebc::profiles::DetectionProfile &profile, std::filesystem::path path = {}) {
        draft_ = ebc::profiles::to_json(profile);
        path_ = std::move(path);
        show_field(field_->selectedIndex());
        report("Editing " + profile.name + ". Apply to activate.");
    }

    ebc::profiles::DetectionProfile parse() const { return ebc::profiles::from_json(draft_); }

    ebc::profiles::DetectionProfile validated() const {
        auto profile = parse();
        ebc::profiles::validate(profile, width_, height_, history_);
        return profile;
    }

    void save_as() {
        const auto profile = validated();
        const auto target = choose_file(true);
        if (target.empty()) return;
        ebc::profiles::save(target, profile, false, width_, height_, history_);
        path_ = target;
        report("Saved " + path_.string());
    }

    void confirm_delete() {
        if (path_.empty()) throw std::invalid_argument("Load a custom profile file first");
        const auto target = path_;
        auto *dialog = new nanogui::MessageDialog(screen_, nanogui::MessageDialog::Type::Warning,
            "Delete custom profile", target.string(), "Delete", "Cancel", true);
        dialog->setCallback([this, target](int choice) {
            if (choice != 0) return;
            try {
                ebc::profiles::remove_custom_file(target, width_, height_, history_);
                if (path_ == target) path_.clear();
                report("Deleted profile file. The active settings remain in effect.");
            } catch (const std::exception &error) { report(error.what()); }
        });
    }

    EBCControlScreen *screen_;
    ebc::profiles::LiveProfiles &live_;
    std::uint16_t width_, height_;
    std::int64_t history_;
    bool enabled_;
    std::vector<ebc::profiles::DetectionProfile> defaults_;
    nlohmann::json draft_;
    std::filesystem::path path_;
    std::vector<std::string> fields_;
    nanogui::TextBox *status_, *message_, *value_;
    nanogui::ComboBox *presets_, *field_;
};
