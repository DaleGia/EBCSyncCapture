#include "observation_controls.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDateTime>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QGridLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QTabWidget>
#include <QTimer>
#include <QToolTip>

#include <algorithm>
#include <cmath>
#include <exception>
#include <sstream>

#include "bias/live.hpp"
#include "profiles/live_profiles.hpp"

namespace ebc::desktop {
namespace {

QString text(const std::string &value) { return QString::fromStdString(value); }
QString path_text(const std::filesystem::path &path) { return text(path.string()); }

QLabel *label(QString value = {}) {
    auto *result = new QLabel(std::move(value));
    result->setWordWrap(true);
    result->setTextFormat(Qt::PlainText);
    result->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return result;
}

template<class F>
QPushButton *button(const QString &title, QWidget *owner, F action) {
    auto *result = new QPushButton(title, owner);
    QObject::connect(result, &QPushButton::clicked, owner, std::move(action));
    return result;
}

QComboBox *combo(const QStringList &items, int index = 0) {
    auto *result = new QComboBox;
    result->addItems(items);
    result->setCurrentIndex(index);
    return result;
}

QSpinBox *integer(int lo, int hi, int value) {
    auto *result = new QSpinBox;
    result->setRange(lo, hi);
    result->setValue(value);
    result->setKeyboardTracking(false);
    return result;
}

void select(QComboBox *box, int index) {
    const QSignalBlocker blocker(box);
    box->setCurrentIndex(index);
}

class Preview final : public QWidget {
public:
    Preview() {
        setMinimumSize(280, 200);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    }

    void refresh(ObservationControls &state) {
        state_ = &state;
        if (mask_ != state.hot_pixels || mask_view_ != state.hot_pixel_view) {
            state.hot_pixel_inspection.clear();
            mask_ = state.hot_pixels;
            mask_view_ = state.hot_pixel_view;
            heatmap_ = {};
            if (mask_view_ == 2 && mask_) {
                heatmap_ = QImage(mask_->width, mask_->height, QImage::Format_Grayscale8);
                heatmap_.fill(0);
                if (!mask_->heatmap.empty()) {
                    for (int y = 0; y < mask_->height; ++y)
                        std::copy_n(mask_->heatmap.data() + y * mask_->width, mask_->width, heatmap_.scanLine(y));
                }
            }
            update();
        }
        if (mask_view_ == 2 && mask_) return;
        if (!state.preview || !state.streaming || state.performance.preview_shed) {
            const QString status = !state.streaming ? "Camera disconnected" :
                !state.preview ? "Preview off" : "Preview suspended to protect acquisition";
            if (status != message_ || !image_.isNull()) {
                state.frames.take();
                message_ = status;
                image_ = {};
                new_image_ = false;
                update();
            }
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now < next_frame_) return;
        next_frame_ = now + std::chrono::microseconds(1'000'000 / state.preview_fps);
        const auto frame = state.frames.take();
        if (frame.empty()) {
            if (message_ != "Waiting for events" && image_.isNull()) {
                message_ = "Waiting for events";
                update();
            }
            return;
        }
        image_ = QImage(frame.data, frame.cols, frame.rows, static_cast<qsizetype>(frame.step),
                        QImage::Format_BGR888).copy();
        new_image_ = true;
        state_ = &state;
        update();
    }

private:
    QRect display_rect(const QSize &sensor) const {
        QRect target(QPoint{}, sensor.scaled(size(), Qt::KeepAspectRatio));
        target.moveCenter(rect().center());
        return target;
    }

    void mousePressEvent(QMouseEvent *event) override {
        if (mask_view_ == 0 || !mask_) return;
        const auto target = display_rect({mask_->width, mask_->height});
        const auto pos = event->position().toPoint();
        if (!target.contains(pos)) return;
        const auto sx = static_cast<double>(target.width()) / mask_->width;
        const auto sy = static_cast<double>(target.height()) / mask_->height;
        auto x = static_cast<int>((pos.x() - target.x()) / sx);
        auto y = static_cast<int>((pos.y() - target.y()) / sy);
        const auto &pixels = mask_->pixels;
        const detection::HotPixelCalibration::Pixel *pixel = nullptr;
        double closest = 16;
        for (const auto &candidate : pixels) {
            const auto dx = target.x() + (candidate.x + 0.5) * sx - pos.x();
            const auto dy = target.y() + (candidate.y + 0.5) * sy - pos.y();
            const auto distance = dx * dx + dy * dy;
            if (distance <= closest) {
                closest = distance;
                pixel = &candidate;
            }
        }
        if (pixel) {
            x = pixel->x;
            y = pixel->y;
        }
        auto description = QString("Pixel (%1, %2)").arg(x).arg(y);
        if (pixel) {
            const auto scale = 1e6 / mask_->window_us;
            description += QString("\nMasked %1\nMinimum per-window rates: ON %2, OFF %3 events/s")
                .arg(pixel->polarities == 3 ? "ON and OFF" : pixel->polarities == 2 ? "ON" : "OFF")
                .arg(pixel->minimum_counts[1] * scale, 0, 'f', 1)
                .arg(pixel->minimum_counts[0] * scale, 0, 'f', 1);
        } else {
            description += "\nUnmasked";
        }
        state_->hot_pixel_inspection = description.toStdString();
        QToolTip::showText(event->globalPosition().toPoint(), description, this);
    }

    void paintEvent(QPaintEvent *) override {
        QPainter painter(this);
        painter.fillRect(rect(), QColor(24, 27, 32));
        const auto &shown = mask_view_ == 2 && !heatmap_.isNull() ? heatmap_ : image_;
        if (shown.isNull() && (!mask_ || mask_view_ == 0)) {
            painter.setPen(Qt::white);
            painter.drawText(rect(), Qt::AlignCenter, message_);
            return;
        }
        const auto target = display_rect(shown.isNull() ? QSize(mask_->width, mask_->height) : shown.size());
        if (!shown.isNull()) painter.drawImage(target, shown);
        if (mask_view_ && mask_) {
            const auto sx = double(target.width()) / mask_->width;
            const auto sy = double(target.height()) / mask_->height;
            for (const auto &p : mask_->pixels) {
                const auto color = p.polarities == 3 ? QColor(255, 210, 74) :
                                   p.polarities == 2 ? QColor(255, 112, 136) : QColor(89, 218, 255);
                const auto width = std::max(3.0, sx), height = std::max(3.0, sy);
                painter.fillRect(QRectF(target.x() + (p.x + 0.5) * sx - width / 2,
                                       target.y() + (p.y + 0.5) * sy - height / 2,
                                       width, height), color);
            }
        }
        if (new_image_ && mask_view_ != 2) {
            ++state_->preview_frames_presented;
            new_image_ = false;
        }
    }

    ObservationControls *state_{};
    std::chrono::steady_clock::time_point next_frame_{};
    bool new_image_{false};
    QImage image_;
    QImage heatmap_;
    std::shared_ptr<const detection::HotPixelCalibration> mask_;
    int mask_view_{0};
    QString message_;
};

class ProfileEditor final : public QDialog {
public:
    explicit ProfileEditor(QWidget *parent, ObservationControls &state)
        : QDialog(parent), state_(state) {
        setWindowTitle("Detection profiles");
        resize(680, 580);
        auto *layout = new QVBoxLayout(this);
        auto *first = new QHBoxLayout;
        layout->addLayout(first);
        auto *preset = combo({"Lunar night", "Lunar daytime", "Meteor and fireball"});
        first->addWidget(preset);
        first->addWidget(action("Restore default", [this, preset] {
            set_draft(profiles::defaults().at(preset->currentIndex()));
        }));
        first->addWidget(action("New", [this] {
            auto profile = profiles::duplicate(profiles::defaults().front(), "custom", "Custom profile");
            set_draft(profile);
        }));
        first->addWidget(action("Duplicate", [this] {
            const auto profile = parse();
            set_draft(profiles::duplicate(profile, profile.id.substr(0, 118) + "-copy",
                                        profile.name.substr(0, 246) + " copy"));
        }));

        auto *fields = new QHBoxLayout;
        layout->addLayout(fields);
        field_ = new QComboBox;
        field_->setAccessibleName("Profile field");
        fields->addWidget(field_, 2);
        value_ = new QLineEdit;
        value_->setAccessibleName("Profile field value");
        fields->addWidget(value_, 1);
        fields->addWidget(action("Set field", [this] {
            auto draft = read_document();
            const nlohmann::json::json_pointer key(field_->currentText().toStdString());
            auto &old = draft.at(key);
            const auto typed = value_->text().toStdString();
            auto next = old.is_string() ? nlohmann::json(typed) : nlohmann::json::parse(typed);
            const bool type_matches = old.is_number_integer() ? next.is_number_integer() :
                old.is_number_float() ? next.is_number() : old.type() == next.type();
            if (!type_matches)
                throw std::invalid_argument(key.to_string() + " requires " + old.type_name());
            old = std::move(next);
            draft["builtin"] = false;
            editor_->setPlainText(text(draft.dump(2)));
            status_->setText("Draft updated. Apply at the next bin to activate it.");
        }));
        connect(field_, &QComboBox::currentTextChanged, this, [this](const QString &key) {
            if (key.isEmpty()) return;
            try {
                const auto draft = read_document();
                const auto &value = draft.at(nlohmann::json::json_pointer(key.toStdString()));
                value_->setText(text(value.is_string() ? value.get<std::string>() : value.dump()));
            } catch (const std::exception &error) {
                status_->setText(text(error.what()));
            }
        });
        editor_ = new QPlainTextEdit;
        editor_->setLineWrapMode(QPlainTextEdit::NoWrap);
        editor_->setAccessibleName("Detection profile JSON");
        layout->addWidget(editor_);
        status_ = label();
        layout->addWidget(status_);
        auto *files = new QHBoxLayout;
        layout->addLayout(files);
        files->addWidget(action("Load / Import", [this] {
            const auto path = QFileDialog::getOpenFileName(this, "Load detection profile", {}, "JSON (*.json)");
            if (!path.isEmpty())
                set_draft(profiles::load(path.toStdString(), state_.width, state_.height, state_.history_us),
                          path.toStdString());
        }));
        files->addWidget(action("Save", [this] {
            if (path_.empty()) {
                save_as();
                return;
            }
            const auto stored = profiles::load(path_, state_.width, state_.height, state_.history_us);
            if (stored.builtin) throw std::invalid_argument("Use Save As to preserve the built-in profile");
            save(path_, true);
        }));
        files->addWidget(action("Save As / Export", [this] { save_as(); }));
        files->addWidget(action("Delete file", [this] {
            if (path_.empty()) throw std::invalid_argument("Load a custom profile file first");
            if (QMessageBox::question(this, "Delete custom profile", path_text(path_),
                                     QMessageBox::Yes | QMessageBox::Cancel) != QMessageBox::Yes) return;
            profiles::remove_custom_file(path_, state_.width, state_.height, state_.history_us);
            path_.clear();
            status_->setText("Profile file deleted");
        }));
        files->addWidget(action("Apply at next bin", [this] {
            state_.profiles->stage(parse());
            status_->setText("Profile queued for the next detection-bin boundary");
        }));
        set_draft(state.profiles->initial());
    }

private:
    template<class F>
    QPushButton *action(const QString &title, F perform) {
        return button(title, this, [this, perform = std::move(perform)] {
            try { perform(); }
            catch (const std::exception &error) { status_->setText(text(error.what())); }
        });
    }

    nlohmann::json read_document() const {
        return nlohmann::json::parse(editor_->toPlainText().toStdString());
    }

    profiles::DetectionProfile parse() const {
        auto json = read_document();
        auto profile = profiles::from_json(json);
        if (profile.builtin) {
            const auto initial = profiles::to_json(original_);
            json["builtin"] = initial == json && original_.builtin;
            profile = profiles::from_json(json);
        }
        profiles::validate(profile, state_.width, state_.height, state_.history_us);
        return profile;
    }

    void set_draft(const profiles::DetectionProfile &profile, std::filesystem::path path = {}) {
        original_ = profile;
        path_ = std::move(path);
        const auto draft = profiles::to_json(profile);
        editor_->setPlainText(text(draft.dump(2)));
        field_->clear();
        for (auto item = draft.begin(); item != draft.end(); ++item) {
            if (item.key() == "schema" || item.key() == "version" ||
                item.key() == "builtin" || item.key() == "configuration_revision") continue;
            const auto key = '/' + item.key();
            if (!item->is_object()) {
                field_->addItem(text(key));
                continue;
            }
            for (auto child = item->begin(); child != item->end(); ++child)
                field_->addItem(text(key + '/' + child.key()));
        }
        status_->setText("Editing " + text(profile.name));
    }

    void save(const std::filesystem::path &path, bool replace) {
        profiles::save(path, parse(), replace, state_.width, state_.height, state_.history_us);
        path_ = path;
        status_->setText("Saved " + path_text(path_));
    }

    void save_as() {
        const auto path = QFileDialog::getSaveFileName(this, "Export detection profile", {}, "JSON (*.json)",
                                                       nullptr, QFileDialog::DontConfirmOverwrite);
        if (!path.isEmpty()) save(path.toStdString(), false);
    }

    ObservationControls &state_;
    profiles::DetectionProfile original_;
    std::filesystem::path path_;
    QPlainTextEdit *editor_{};
    QLabel *status_{};
    QComboBox *field_{};
    QLineEdit *value_{};
};

class Plot final : public QWidget {
public:
    explicit Plot(QString title) : title_(std::move(title)) { setMinimumSize(205, 55); }

    void set_points(std::vector<double> points) {
        points_ = std::move(points);
        update();
    }

private:
    void paintEvent(QPaintEvent *) override {
        QPainter painter(this);
        painter.fillRect(rect(), palette().base());
        painter.setPen(palette().text().color());
        painter.drawText(QPoint(5, 15), title_);
        double lo = std::numeric_limits<double>::infinity(), hi = -lo;
        for (double value : points_) {
            if (!std::isfinite(value)) continue;
            lo = std::min(lo, value);
            hi = std::max(hi, value);
        }
        const auto last = points_.empty() ? std::numeric_limits<double>::quiet_NaN() : points_.back();
        painter.drawText(rect().adjusted(0, 0, -5, 0), Qt::AlignRight | Qt::AlignTop,
                         std::isfinite(last) ? QString::number(last, 'g', 4) : "unavailable");
        if (points_.size() < 2 || !std::isfinite(lo)) return;
        painter.setPen(palette().highlight().color());
        std::optional<QPointF> previous;
        for (std::size_t i = 0; i < points_.size(); ++i) {
            if (!std::isfinite(points_[i])) {
                previous.reset();
                continue;
            }
            const auto normalized = hi > lo ? (points_[i] - lo) / (hi - lo) : 0.5;
            const QPointF point(5 + (width() - 10.0) * i / (points_.size() - 1),
                                height() - 5 - (height() - 25.0) * normalized);
            if (previous) painter.drawLine(*previous, point);
            previous = point;
        }
    }

    QString title_;
    std::vector<double> points_;
};

class BiasDiagnostics final : public QDialog {
public:
    BiasDiagnostics(QWidget *parent, ObservationControls &state)
        : QDialog(parent), state_(state) {
        setWindowTitle("PID diagnostics");
        auto *layout = new QVBoxLayout(this);
        status_ = label();
        layout->addWidget(status_);
        duration_ = combo({"30 seconds", "5 minutes", "30 minutes"});
        layout->addWidget(duration_);
        auto *gains = new QHBoxLayout;
        layout->addLayout(gains);
        const std::array names{"Kp", "Ki", "Kd"};
        for (std::size_t i = 0; i < names.size(); ++i) {
            gains->addWidget(label(names[i]));
            auto *value = new QDoubleSpinBox;
            value->setRange(0, 100);
            value->setDecimals(6);
            value->setValue(state.gains[i]);
            gains_[i] = value;
            gains->addWidget(value);
        }
        gains->addWidget(button("Apply gains", this, [this] {
            state_.pid->request_gains({gains_[0]->value(), gains_[1]->value(), gains_[2]->value()});
        }));
        auto *plots = new QGridLayout;
        layout->addLayout(plots);
        const std::array names_plot{"Measured MEv/s", "Smoothed MEv/s", "Target MEv/s",
            "ON readback", "OFF readback", "P (ON)", "I (ON)", "D (ON)", "ON error %",
            "OFF error %", "P (OFF)", "I (OFF)", "D (OFF)"};
        for (std::size_t i = 0; i < plots_.size(); ++i) {
            plots_[i] = new Plot(names_plot[i]);
            plots->addWidget(plots_[i], static_cast<int>(i / 2), static_cast<int>(i % 2));
        }
    }

    void refresh() {
        if (!isVisible()) return;
        const auto iteration = state_.pid->latest();
        if (iteration.sample.monotonic_ns <= 0) return;
        const auto &result = iteration.decision;
        const auto ratio = result.raw_off_eps > 0 ? QString::number(result.raw_on_eps / result.raw_off_eps, 'g', 3) : "unknown";
        status_->setText("ON/OFF " + ratio + " | " +
                         (result.inhibited ? text(result.inhibition_reason) : QString("tracking")) +
                         (result.within_deadband ? " | deadband" : "") +
                         (result.saturated || result.output_limited ? " | limited" : ""));
        const std::array durations{30, 300, 1800};
        const auto points = state_.pid->plot(std::chrono::seconds(durations.at(duration_->currentIndex())), 180);
        for (std::size_t i = 0; i < plots_.size(); ++i) {
            std::vector<double> values;
            values.reserve(points.size());
            for (const auto &sample : points) {
                const auto value = sample.values[i];
                values.push_back(i == 8 || i == 9 ? 100 * std::expm1(value) : value);
            }
            plots_[i]->set_points(std::move(values));
        }
    }

private:
    ObservationControls &state_;
    QLabel *status_{};
    QComboBox *duration_{};
    std::array<QDoubleSpinBox *, 3> gains_{};
    std::array<Plot *, 13> plots_{};
};

class ObservationWindow final : public QMainWindow {
public:
    explicit ObservationWindow(ObservationControls &state) : state_(state) {
        setWindowTitle("EBCSyncCapture");
        resize(1200, 690);
        auto *central = new QWidget;
        auto *layout = new QVBoxLayout(central);
        auto *splitter = new QSplitter;
        tabs_ = new QTabWidget;
        tabs_->setMinimumWidth(440);
        splitter->addWidget(tabs_);
        preview_ = new Preview;
        splitter->addWidget(preview_);
        splitter->setStretchFactor(1, 1);
        layout->addWidget(splitter, 1);
        connection_ = label();
        health_ = label();
        layout->addWidget(connection_);
        layout->addWidget(health_);
        setCentralWidget(central);
        setup_capture();
        setup_timing();
        setup_bias();
        setup_detection();
        setup_performance();
        setup_settings();
        tabs_->setCurrentIndex(state.tab);
        connect(tabs_, &QTabWidget::currentChanged, this, [this](int index) { state_.tab = index; });
        refresh();
    }

    void refresh() {
        if (state_.tab != tabs_->currentIndex()) tabs_->setCurrentIndex(state_.tab);
        const auto &perf = state_.performance;
        const auto &metrics = perf.metrics;
        const std::array warnings{"Normal", "Advisory", "Warning", "Critical"};
        const std::array integrity{"Idle", "Active", "Active", "At risk", "FAILED"};
        const auto lag = [](const auto &value) {
            return value ? QString::number(*value / 1000) + " ms" : QString("unknown");
        };
        connection_->setText((state_.streaming ? "Camera " + text(state_.camera) : QString("Camera disconnected")) +
                             "  |  " + text(state_.timing_quality) + "  |  " +
                             text(state_.raw_status) + "  |  " + text(state_.hdf5_status));
        health_->setText(QString("%1  |  %2  |  %3 MEv/s  |  lag %4  |  %5 software drops  |  hardware loss unknown")
            .arg(warnings.at(static_cast<std::size_t>(metrics.warning)),
                 integrity.at(static_cast<std::size_t>(metrics.recording_integrity)))
            .arg(metrics.incoming_events_per_second / 1e6, 0, 'f', 2)
            .arg(lag(metrics.processing_lag_us)).arg(metrics.software_dropped_events));
        health_->setStyleSheet(metrics.warning >= performance::WarningLevel::Warning ?
                               "font-weight: bold; color: #d05240" : QString{});
        preview_button_->setText(state_.preview ? "Stop preview" : "Start preview");
        preview_button_->setEnabled(state_.streaming && static_cast<bool>(state_.toggle_preview));
        raw_button_->setText(state_.raw_recording ? "Stop RAW" : "Start RAW");
        raw_button_->setEnabled(state_.streaming && !state_.raw_finalizing && static_cast<bool>(state_.toggle_raw));
        hdf5_button_->setText(state_.hdf5_recording ? "Stop HDF5" : "Start HDF5");
        hdf5_button_->setEnabled(state_.streaming && !state_.hdf5_busy && static_cast<bool>(state_.toggle_hdf5));
        hdf5_mode_->setEnabled(!state_.hdf5_busy && !state_.hdf5_recording);
        select(hdf5_mode_, state_.triggered_hdf5 ? 1 : 0);
        directory_->setText(path_text(state_.directory));
        raw_status_->setText(text(state_.raw_status));
        hdf5_status_->setText(text(state_.hdf5_status));
        hdf5_status_->setToolTip(text(state_.hdf5_details));
        capture_stats_->setText(QString("%1 s  |  %2 MB  |  %3 candidates")
            .arg(perf.recorded_seconds, 0, 'f', 1).arg(perf.output_bytes / 1e6, 0, 'f', 1).arg(perf.candidates));

        if (state_.tab == 1) {
            for (std::size_t i = 0; i < timing_.size(); ++i) timing_[i]->setText(text(state_.timing[i]));
        }
        if (state_.tab == 2) {
            select(bias_mode_, state_.bias_mode);
            bias_status_->setText(text(state_.bias_status));
            for (std::size_t i = 0; i < bias_fields_.size(); ++i) {
                const auto &field = state_.biases[i];
                auto *widget = bias_fields_[i];
                widget->setEnabled(field.writable);
                if ((!widget->hasFocus() || !field.writable) && field.readback) {
                    const QSignalBlocker blocker(widget);
                    auto [lo, hi] = field.limits.value_or(std::pair(*field.readback, *field.readback));
                    widget->setRange(std::min(lo, *field.readback), std::max(hi, *field.readback));
                    widget->setValue(*field.readback);
                }
                widget->setToolTip(field.readback ? "Camera readback " + QString::number(*field.readback)
                                                   : QString("Unavailable"));
            }
        }
        profile_status_->setText(text(state_.profile_status));
        hot_status_->setText(text(state_.hot_pixel_status));
        hot_inspection_->setText(text(state_.hot_pixel_inspection));
        if (state_.hot_pixels) {
            const auto days = std::max<qint64>(0, QDateTime::currentMSecsSinceEpoch() -
                state_.hot_pixels->created_utc_ns / 1'000'000) / 86'400'000;
            hot_count_->setText(QString("%1 pixels · %2 · calibrated %3 day(s) ago · minimum %4 events/s")
                .arg(state_.hot_pixels->pixels.size())
                .arg(state_.hot_pixels_enabled ? "enabled" : "disabled in profile")
                .arg(days).arg(state_.hot_pixels->minimum_rate));
        } else hot_count_->setText("No calibrated mask");
        hot_calibrate_->setEnabled(state_.streaming && !state_.dark_running && bool(state_.calibrate_hot_pixels));
        hot_cancel_->setEnabled(state_.dark_running && bool(state_.cancel_hot_pixels));
        hot_clear_->setEnabled(state_.streaming && !state_.dark_running && bool(state_.hot_pixels));
        hot_restore_->setEnabled(state_.streaming && !state_.dark_running && state_.hot_restore_available);
        hot_load_->setEnabled(state_.streaming && !state_.dark_running && bool(state_.load_hot_pixels));
        hot_save_->setEnabled(bool(state_.hot_pixels));
        settings_status_->setText(text(state_.settings_status));
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_detail_) {
            next_detail_ = now + std::chrono::milliseconds(perf.preview_shed ? 1000 : 200);
            if (pid_) pid_->refresh();
            if (state_.tab == 4) refresh_performance();
        }
    }

    void refresh_preview() { preview_->refresh(state_); }

private:
    QFormLayout *tab(const QString &name) {
        auto *page = new QWidget;
        auto *form = new QFormLayout(page);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        auto *scroll = new QScrollArea;
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        scroll->setWidget(page);
        tabs_->addTab(scroll, name);
        return form;
    }

    void setup_capture() {
        auto *form = tab("Capture");
        directory_ = label();
        form->addRow("Recording directory", directory_);
        form->addRow(button("Choose directory", this, [this] {
            const auto path = QFileDialog::getExistingDirectory(this, "Recording directory", path_text(state_.directory));
            if (!path.isEmpty()) state_.directory = path.toStdString();
        }));
        preview_button_ = button("Start preview", this, [this] { state_.toggle_preview(); });
        form->addRow(preview_button_);
        raw_button_ = button("Start RAW", this, [this] { state_.toggle_raw(); });
        form->addRow(raw_button_);
        raw_status_ = label();
        form->addRow(raw_status_);
        hdf5_mode_ = combo({"Continuous HDF5", "Triggered HDF5"}, state_.triggered_hdf5 ? 1 : 0);
        connect(hdf5_mode_, &QComboBox::currentIndexChanged, this, [this](int index) {
            state_.triggered_hdf5 = index == 1;
        });
        form->addRow("HDF5 mode", hdf5_mode_);
        hdf5_button_ = button("Start HDF5", this, [this] { state_.toggle_hdf5(); });
        form->addRow(hdf5_button_);
        hdf5_status_ = label();
        form->addRow(hdf5_status_);
        capture_stats_ = label();
        form->addRow("Recording totals", capture_stats_);
    }

    void setup_timing() {
        auto *form = tab("Timing");
        const std::array names{"GNSS time (UTC)", "PPS (UTC)", "PPS (local time)", "PPS interval jitter (µs)",
                               "Location (WGS84)", "Altitude MSL (m)"};
        for (std::size_t i = 0; i < timing_.size(); ++i) {
            timing_[i] = label("Unavailable");
            form->addRow(names[i], timing_[i]);
        }
    }

    void setup_bias() {
        auto *form = tab("Bias");
        bias_mode_ = combo({"Manual", "Auto Tune", "Locked", "Auto Track"}, state_.bias_mode);
        bias_mode_->setEnabled(state_.pid);
        connect(bias_mode_, &QComboBox::currentIndexChanged, this, [this](int mode) { state_.change_bias_mode(mode); });
        form->addRow("Bias mode", bias_mode_);
        bias_status_ = label();
        form->addRow(bias_status_);
        const std::array names{"ON contrast", "OFF contrast", "Bandwidth", "High pass", "Refractory period"};
        for (std::size_t i = 0; i < bias_fields_.size(); ++i) {
            auto *field = integer(0, 0, 0);
            bias_fields_[i] = field;
            connect(field, &QSpinBox::valueChanged, this, [this, i](int value) { state_.change_bias(i, value); });
            form->addRow(names[i], field);
        }
        auto *pointing = new QCheckBox("Moving telescope");
        pointing->setEnabled(state_.pid);
        connect(pointing, &QCheckBox::toggled, this, [this](bool active) { state_.pointing(active); });
        form->addRow(pointing);
        auto *restore = button("Restore original contrast biases", this, [this] { state_.restore_biases(); });
        restore->setEnabled(state_.bias_restore_available);
        form->addRow(restore);
        auto *diagnostics = button("PID diagnostics", this, [this] { pid_->show(); pid_->raise(); });
        diagnostics->setEnabled(state_.pid);
        form->addRow(diagnostics);
        if (state_.pid) pid_ = new BiasDiagnostics(this, state_);
    }

    void setup_detection() {
        auto *form = tab("Detection");
        profile_status_ = label();
        form->addRow("Active profile", profile_status_);
        auto *edit = button("Detection profiles", this, [this] {
            if (!editor_) editor_ = new ProfileEditor(this, state_);
            editor_->show();
            editor_->raise();
        });
        edit->setEnabled(state_.profiles);
        form->addRow(edit);
        auto *rate = integer(1, 100'000, 50);
        form->addRow("Minimum dark rate (events/s per polarity)", rate);
        hot_calibrate_ = button("Calibrate hot pixels", this, [this, rate] {
            if (QMessageBox::question(this, "Dark calibration",
                    "Cover the lens completely. Keep it covered until the three 10-second windows finish.",
                    QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Cancel) == QMessageBox::Ok)
                state_.calibrate_hot_pixels(rate->value());
        });
        hot_cancel_ = button("Cancel dark capture", this, [this] { state_.cancel_hot_pixels(); });
        hot_load_ = button("Load hot-pixel mask", this, [this] {
            const auto path = QFileDialog::getOpenFileName(this, "Load hot-pixel mask", {}, "JSON (*.json)");
            if (!path.isEmpty()) state_.load_hot_pixels(path.toStdString());
        });
        hot_save_ = button("Export hot-pixel mask", this, [this] {
            const auto path = QFileDialog::getSaveFileName(this, "Export hot-pixel mask", {}, "JSON (*.json)");
            if (path.isEmpty() || !state_.hot_pixels) return;
            QSaveFile output(path);
            const auto json = QByteArray::fromStdString(detection::hot_pixel_json(*state_.hot_pixels).dump(2) + '\n');
            if (!output.open(QIODevice::WriteOnly) || output.write(json) != json.size() || !output.commit())
                QMessageBox::warning(this, "Export failed", output.errorString());
        });
        hot_clear_ = button("Clear mask", this, [this] { state_.clear_hot_pixels(); });
        hot_restore_ = button("Restore previous mask", this, [this] { state_.restore_hot_pixels(); });
        auto *view = combo({"Off", "Overlay", "Dark-rate heatmap"});
        connect(view, &QComboBox::currentIndexChanged, this, [this](int selected) {
            state_.hot_pixel_view = selected;
        });
        hot_count_ = label();
        hot_status_ = label();
        hot_inspection_ = label();
        form->addRow(hot_calibrate_, hot_cancel_);
        form->addRow(hot_status_);
        form->addRow(hot_count_);
        form->addRow(hot_load_, hot_save_);
        form->addRow(hot_clear_, hot_restore_);
        form->addRow("Mask display", view);
        form->addRow(label("Pink: ON · Blue: OFF · Yellow: both. Click a pixel to inspect."));
        form->addRow(hot_inspection_);
    }

    void setup_performance() {
        auto *form = tab("Performance");
        const std::array names{"Event rates", "Processing and writer lag", "Queue blocks / peak",
                               "Event pool and history", "Process and disk", "Disk capacity",
                               "Input and timing", "Overload actions"};
        for (std::size_t i = 0; i < performance_.size(); ++i) {
            performance_[i] = label("Waiting for acquisition telemetry");
            form->addRow(names[i], performance_[i]);
        }
    }

    void setup_settings() {
        auto *form = tab("Settings");
        auto *window = integer(1000, 1'000'000'000, state_.preview_window_us);
        auto *fps = integer(1, 120, state_.preview_fps);
        connect(window, &QSpinBox::valueChanged, this, [this](int value) { state_.change_preview_window(value); });
        connect(fps, &QSpinBox::valueChanged, this, [this](int value) { state_.change_preview_rate(value); });
        window->setEnabled(static_cast<bool>(state_.change_preview_window));
        fps->setEnabled(static_cast<bool>(state_.change_preview_rate));
        form->addRow("Preview accumulation (µs)", window);
        form->addRow("Preview refresh rate (frames/s)", fps);
        auto *policy = combo({"Preserve science", "Real-time detection"}, state_.overload_policy);
        policy->setEnabled(static_cast<bool>(state_.change_policy));
        connect(policy, &QComboBox::currentIndexChanged, this, [this](int value) { state_.change_policy(value); });
        form->addRow("Overload policy", policy);
        auto *mode = combo({"Preview only", "Native RAW", "Continuous HDF5",
                            "Triggered HDF5", "RAW and triggered HDF5"}, state_.launch_mode);
        connect(mode, &QComboBox::currentIndexChanged, this, [this](int value) { state_.launch_mode = value; });
        form->addRow("Mode armed with --record-from-settings", mode);
        auto *compression = integer(-1, 9, state_.compression);
        compression->setSpecialValueText("Uncompressed");
        connect(compression, &QSpinBox::valueChanged, this, [this](int value) { state_.compression = value; });
        form->addRow("HDF5 deflate level", compression);
        auto *save = button("Save settings", this, [this] { state_.save_settings(); });
        save->setEnabled(static_cast<bool>(state_.save_settings));
        form->addRow(save);
        settings_status_ = label();
        form->addRow(settings_status_);
    }

    void refresh_performance() {
        const auto &perf = state_.performance;
        const auto &m = perf.metrics;
        const auto milliseconds = [](const auto &value, int scale = 1000) {
            return value ? QString::number(*value / scale) + " ms" : QString("unknown");
        };
        performance_[0]->setText(QString("In %1  |  processed %2  |  written %3 MEv/s")
            .arg(m.incoming_events_per_second / 1e6, 0, 'f', 2)
            .arg(m.processed_events_per_second / 1e6, 0, 'f', 2)
            .arg(m.written_events_per_second / 1e6, 0, 'f', 2));
        performance_[1]->setText(QString("Science %1  |  writer %2  |  queue age %3")
            .arg(milliseconds(m.processing_lag_us), milliseconds(m.recording_lag_us),
                 milliseconds(m.oldest_queue_age_ns, 1'000'000)));
        performance_[2]->setText(QString("Preview %1/%2  |  science %3/%4  |  HDF5 %5/%6  |  RAW %7/%8")
            .arg(perf.preview.blocks).arg(perf.preview.high_water_blocks)
            .arg(perf.science.blocks).arg(perf.science.high_water_blocks)
            .arg(perf.hdf5.commands).arg(perf.hdf5.high_water_commands)
            .arg(perf.raw.commands).arg(perf.raw.high_water_commands));
        performance_[3]->setText(QString("Queue fill %1%  |  retained %2 s  |  pool peak %3 MB")
            .arg(m.maximum_queue_fill * 100, 0, 'f', 1).arg(perf.history.retained_history_us / 1e6, 0, 'f', 2)
            .arg(perf.pool.high_water_bytes / 1e6, 0, 'f', 1));
        performance_[4]->setText(QString("CPU %1%  |  RSS %2 MB  |  disk %3 MB/s")
            .arg(perf.process_cpu_percent, 0, 'f', 1).arg(perf.rss_bytes / 1e6, 0, 'f', 1)
            .arg(perf.disk_bytes_per_second / 1e6, 0, 'f', 2));
        performance_[5]->setText(QString("Free %1  |  time left %2")
            .arg(perf.disk_available ? QString::number(*perf.disk_available / (1ULL << 30)) + " GiB" : "unknown",
                 perf.seconds_remaining ? QString::number(*perf.seconds_remaining / 60, 'f', 1) + " min" : "unknown"));
        performance_[6]->setText(QString("%1  |  skipped bins %2  |  missed PPS %3")
            .arg(m.stream_stalled ? "Input stalled" : m.detector_idle ? "Detector idle" : "Input active")
            .arg(m.skipped_detection_bins).arg(m.missed_pps_pulses));
        performance_[7]->setText(QString(perf.preview_shed ? "Preview suspended" : "Preview permitted") +
            (perf.realtime_skip ? "  |  real-time shedding" : "") +
            (perf.continuous_fallback ? "  |  continuous fallback" : ""));
    }

    ObservationControls &state_;
    QTabWidget *tabs_{};
    Preview *preview_{};
    ProfileEditor *editor_{};
    BiasDiagnostics *pid_{};
    QLabel *connection_{}, *health_{}, *directory_{}, *raw_status_{}, *hdf5_status_{}, *capture_stats_{};
    QLabel *profile_status_{}, *settings_status_{}, *bias_status_{};
    QLabel *hot_count_{}, *hot_status_{}, *hot_inspection_{};
    QPushButton *hot_calibrate_{}, *hot_cancel_{}, *hot_load_{}, *hot_save_{}, *hot_clear_{}, *hot_restore_{};
    QPushButton *preview_button_{}, *raw_button_{}, *hdf5_button_{};
    QComboBox *hdf5_mode_{}, *bias_mode_{};
    std::array<QSpinBox *, 5> bias_fields_{};
    std::array<QLabel *, 6> timing_{};
    std::array<QLabel *, 8> performance_{};
    std::chrono::steady_clock::time_point next_detail_{};
};

} // namespace

void run_qt(ObservationControls &controls, std::chrono::milliseconds auto_exit) {
    int argc = 1;
    char name[] = "EBCSyncCapture";
    char *argv[] = {name, nullptr};
    QApplication application(argc, argv);
    ObservationWindow window(controls);
    window.show();
    QTimer refresh;
    std::exception_ptr failure;
    std::chrono::steady_clock::time_point next_status_refresh;
    QObject::connect(&refresh, &QTimer::timeout, &window, [&] {
        try {
            if (controls.close_requested && controls.close_requested()) {
                application.quit();
                return;
            }
            controls.tick();
            const auto now = std::chrono::steady_clock::now();
            if (now >= next_status_refresh) {
                window.refresh();
                next_status_refresh = now + std::chrono::milliseconds(100);
            }
            window.refresh_preview();
        } catch (...) {
            failure = std::current_exception();
            application.quit();
        }
    });
    refresh.start(8);
    if (auto_exit.count() > 0)
        QTimer::singleShot(auto_exit, &application, &QApplication::quit);
    application.exec();
    if (failure) std::rethrow_exception(failure);
}

} // namespace ebc::desktop
