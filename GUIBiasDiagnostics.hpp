#pragma once

#include "bias/live.hpp"
#include <nanogui/nanogui.h>

#include <algorithm>
#include <array>
#include <iomanip>
#include <sstream>
#include <utility>

class GUIBiasDiagnostics final : public nanogui::Window {
public:
    GUIBiasDiagnostics(nanogui::Widget *parent, ebc::bias::LiveController *controller,
                       std::array<double, 3> initial)
        : Window(parent, "Bias diagnostics"), controller_(controller) {
        setPosition({20, 70});
        setLayout(new nanogui::GroupLayout());
        status_ = new nanogui::Label(this, "Waiting for bias telemetry");
        status_->setFixedWidth(525);
        duration_ = new nanogui::ComboBox(this, {"30 seconds", "5 minutes", "30 minutes"});
        auto *gains = new nanogui::Widget(this);
        gains->setLayout(new nanogui::BoxLayout(nanogui::Orientation::Horizontal,
            nanogui::Alignment::Middle, 0, 6));
        const std::array<const char *, 3> names{"Kp", "Ki", "Kd"};
        for (std::size_t i = 0; i < names.size(); ++i) {
            new nanogui::Label(gains, names[i]);
            gains_[i] = new nanogui::FloatBox<double>(gains, initial[i]);
            gains_[i]->setFixedWidth(70);
            gains_[i]->setMinValue(0);
            gains_[i]->setMaxValue(100);
            gains_[i]->setEditable(controller_ != nullptr);
        }
        auto *apply = new nanogui::Button(gains, "Apply gains");
        apply->setEnabled(controller_ != nullptr);
        apply->setCallback([this] {
            if (controller_)
                controller_->request_gains({gains_[0]->value(), gains_[1]->value(), gains_[2]->value()});
        });

        auto *plot = new nanogui::Widget(this);
        plot->setLayout(new nanogui::GridLayout(nanogui::Orientation::Horizontal, 2,
            nanogui::Alignment::Fill, 0, 5));
        const std::array<const char *, 13> captions{"Measured MEv/s", "Smoothed MEv/s", "Target MEv/s",
            "ON readback", "OFF readback", "P (ON)", "I (ON)", "D (ON)", "ON error %", "OFF error %", "P (OFF)", "I (OFF)", "D (OFF)"};
        for (std::size_t i = 0; i < captions.size(); ++i) {
            graphs_[i] = new nanogui::Graph(plot, captions[i]);
            graphs_[i]->setFixedSize({252, 51});
        }
        auto *close = new nanogui::Button(this, "Close");
        close->setCallback([this] { setVisible(false); });
        setVisible(false);
    }

    void refresh() {
        if (!visible() || !controller_) return;
        const auto iteration = controller_->latest();
        const auto &result = iteration.decision;
        if (iteration.sample.monotonic_ns <= 0) return;
        std::ostringstream label;
        label << std::fixed << std::setprecision(2) << "ON/OFF ";
        if (result.raw_off_eps > 0) label << result.raw_on_eps / result.raw_off_eps;
        else label << "unknown";
        label << "  |  " << (result.inhibited ? result.inhibition_reason : "tracking");
        if (result.within_deadband) label << "  |  in deadband";
        if (result.saturated || result.output_limited) label << "  |  limited";
        if (iteration.last_adjustment_ns > 0)
            label << "  |  adjusted " << (iteration.sample.monotonic_ns - iteration.last_adjustment_ns) / 1e9 << " s ago";
        status_->setCaption(label.str());

        const std::array<int, 3> durations{30, 300, 1800};
        const auto points = controller_->plot(std::chrono::seconds(durations[duration_->selectedIndex()]), 180);
        for (std::size_t i = 0; i < graphs_.size(); ++i) {
            if (points.size() < 2) continue;
            Eigen::VectorXf values(points.size());
            bool available = false;
            for (std::size_t index = 0; index < points.size(); ++index) {
                auto value = points[index].values[i];
                if (i == 8 || i == 9) value = 100 * std::expm1(value);
                available |= std::isfinite(value);
                values[index] = std::isfinite(value) ? value : 0;
            }
            if (!available) {
                graphs_[i]->setHeader("unavailable");
                graphs_[i]->setValues({});
                continue;
            }
            const auto minimum = values.minCoeff();
            const auto range = values.maxCoeff() - minimum;
            std::ostringstream last;
            last << std::fixed << std::setprecision(2) << values[values.size() - 1];
            graphs_[i]->setHeader(last.str());
            if (range > 0) values = (values.array() - minimum) / range;
            else values.setConstant(0.5F);
            graphs_[i]->setValues(values);
        }
    }

private:
    ebc::bias::LiveController *controller_;
    nanogui::Label *status_;
    nanogui::ComboBox *duration_;
    std::array<nanogui::FloatBox<double> *, 3> gains_{};
    std::array<nanogui::Graph *, 13> graphs_{};
};
