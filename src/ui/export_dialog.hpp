// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// File > Export: preset cards with size estimates, a thumbnail, the file
// name and folder up front, everything else folded under Advanced, and one
// big Export button. Then a progress card (the editor stays usable; the
// window can be closed and the export keeps going) and a done card with
// Show in folder / Open / Copy path. The export runs on its own thread from
// a copy of the project, so editing can't change what is being written.

#include "../editor.hpp"
#include "../engine/export_queue.hpp"
#include "../engine/exporter.hpp"
#include "render_util.hpp"

#include <gtkmm.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

class ExportDialog : public Gtk::Window {
public:
    ExportDialog(Gtk::Window &parent, Editor &editor);
    ~ExportDialog() override;
    // The settings as chosen (path filled in).
    lve::ExportSettings settings() const;
    std::string last_file() const { return last_file_; }
    bool running() const { return running_; }
    void show_queue();

    sigc::signal<void(double)> signal_progress;
    sigc::signal<void(bool, std::string)> signal_finished;  // ok, path

protected:
    bool on_delete_event(GdkEventAny *e) override;
    bool on_key_press_event(GdkEventKey *e) override;

private:
    void select_preset(const std::string &id);
    void apply_preset(const std::string &id);
    void apply_settings_to_ui(const lve::ExportSettings &s);
    void update_estimate();
    void start();
    void finish();
    bool poll();
    void on_format();
    std::string extension() const;
    Gtk::Widget *make_thumb(int w, int h);
    void start_thumb();
    void thumb_ready();

    Editor &editor_;
    lve::Project snapshot_;
    Glib::RefPtr<Gdk::Pixbuf> thumb_;
    Gtk::DrawingArea *thumb_area_ = nullptr;
    std::thread thumb_thread_;
    Glib::Dispatcher thumb_dispatch_;
    std::mutex thumb_mutex_;
    std::uint64_t thumb_gen_ = 0;
    ui::FrameRgba thumb_rgba_;
    bool thumb_quit_ = false;
    Gtk::Stack stack_;
    // Setup.
    Gtk::Box presets_{Gtk::ORIENTATION_VERTICAL, 6};
    std::map<std::string, Gtk::EventBox *> preset_cards_;
    std::map<std::string, Gtk::Label *> preset_sizes_;
    Gtk::Entry name_;
    Gtk::FileChooserButton folder_{"Export folder", Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER};
    Gtk::Expander advanced_{"Advanced settings"};
    Gtk::Grid grid_;
    Gtk::ComboBoxText format_, size_, fps_, quality_, speed_, audio_, range_, loudness_, look_, captions_;
    Gtk::CheckButton chapters_{"Embed chapter markers"};
    Gtk::Label estimate_, status_;
    Gtk::Button *export_ = nullptr;
    Gtk::Button *queue_btn_ = nullptr;
    Gtk::Box user_presets_{Gtk::ORIENTATION_VERTICAL, 4};
    void rebuild_user_presets();
    void add_to_queue();
    Gtk::Window *queue_win_ = nullptr;
    sigc::connection queue_timer_;
    sigc::connection fit_idle_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    // Progress.
    Gtk::Label progress_title_, progress_text_;
    Gtk::ProgressBar progress_;
    // Done.
    Gtk::Label done_title_, done_detail_;

    std::string preset_ = "youtube-1080p";
    int base_crf_ = 20;
    std::string base_speed_ = "veryfast";
    bool user_preset_ = false;
    lve::ExportSettings user_base_;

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
