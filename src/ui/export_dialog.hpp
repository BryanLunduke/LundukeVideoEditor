// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// File > Export: presets on the left, the settings they fill in on the
// right, then progress with Cancel. The export runs on its own thread from a
// copy of the project, so editing can't change what is being written.

#include "../editor.hpp"
#include "../engine/exporter.hpp"

#include <gtkmm.h>

#include <atomic>
#include <thread>

class ExportDialog : public Gtk::Dialog {
public:
    ExportDialog(Gtk::Window &parent, Editor &editor);
    ~ExportDialog() override;
    // The settings as chosen (path filled in).
    lve::ExportSettings settings() const;
    std::string last_file() const { return last_file_; }

protected:
    void on_response(int id) override;
    bool on_delete_event(GdkEventAny *e) override;

private:
    void apply_preset(const std::string &id);
    void update_estimate();
    void start();
    void finish();
    bool poll();
    void set_running(bool on);
    void on_format();
    std::string extension() const;

    Editor &editor_;
    lve::Project snapshot_;
    Gtk::Box body_{Gtk::ORIENTATION_HORIZONTAL, 12};
    Gtk::ListBox presets_;
    Gtk::Grid grid_;
    Gtk::Entry name_;
    Gtk::FileChooserButton folder_{"Export folder", Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER};
    Gtk::ComboBoxText format_, size_, fps_, quality_, speed_, audio_, range_;
    Gtk::CheckButton loudnorm_{"Normalize loudness to -14 LUFS (YouTube)"};
    Gtk::Label estimate_, status_;
    Gtk::ProgressBar progress_;
    Gtk::Button *export_ = nullptr, *close_ = nullptr;
    std::string preset_ = "youtube-1080p";
    int base_crf_ = 20;
    std::string base_speed_ = "veryfast";

    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_{false};
    std::atomic<bool> done_{false};
    std::atomic<double> fraction_{0};
    lve::ExportResult result_;
    sigc::connection poll_;
    std::string target_, last_file_;
    gint64 started_ = 0;
};
