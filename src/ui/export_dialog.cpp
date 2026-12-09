// SPDX-License-Identifier: GPL-3.0-or-later
#include "export_dialog.hpp"

#include "../engine/writer.hpp"
#include "ui_util.hpp"

#include <glib/gstdio.h>

#include <cmath>
#include <iomanip>

using namespace lve;

namespace {

struct Format {
    const char *id, *label, *ext, *vcodec, *acodec;
};
// vcodec "" = audio only. "av1" picks the encoder that is installed.
const Format kFormats[] = {
    {"mp4", "MP4 \u00b7 H.264 + AAC", "mp4", "libx264", "aac"},
    {"mov", "MOV \u00b7 H.264 + AAC", "mov", "libx264", "aac"},
    {"mkv", "MKV \u00b7 H.264 + FLAC", "mkv", "libx264", "flac"},
    {"webm-vp9", "WebM \u00b7 VP9 + Opus", "webm", "libvpx-vp9", "libopus"},
    {"webm-av1", "WebM \u00b7 AV1 + Opus", "webm", "av1", "libopus"},
    {"opus", "Audio \u00b7 Opus", "opus", "", "libopus"},
    {"flac", "Audio \u00b7 FLAC", "flac", "", "flac"},
    {"mp3", "Audio \u00b7 MP3", "mp3", "", "libmp3lame"},
    {"wav", "Audio \u00b7 WAV", "wav", "", "pcm_s16le"},
};

const Format *format_by_id(const std::string &id) {
    for (const auto &f : kFormats)
        if (id == f.id)
            return &f;
    return &kFormats[0];
}

std::string human_size(double bytes) {
    char buf[64];
    if (bytes >= 1e9)
        std::snprintf(buf, sizeof buf, "%.1f GB", bytes / 1e9);
    else if (bytes >= 1e6)
        std::snprintf(buf, sizeof buf, "%.0f MB", bytes / 1e6);
    else
        std::snprintf(buf, sizeof buf, "%.0f KB", bytes / 1e3);
    return buf;
}

std::string default_folder() {
    const char *v = g_get_user_special_dir(G_USER_DIRECTORY_VIDEOS);
    if (v && Glib::file_test(v, Glib::FILE_TEST_IS_DIR))
        return v;
    return Glib::get_home_dir();
}

Gtk::Label *label(const std::string &t) {
    auto *l = Gtk::manage(new Gtk::Label(t));
    l->set_xalign(1);
    return l;
}

}  // namespace

ExportDialog::ExportDialog(Gtk::Window &parent, Editor &editor)
    : Gtk::Dialog("Export", parent, true), editor_(editor), snapshot_(editor.project) {
    set_default_size(760, 460);
    set_border_width(8);
    get_style_context()->add_class("lve-export");

    // Presets.
    auto *left = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4));
    left->pack_start(*heading("Presets"), Gtk::PACK_SHRINK);
    presets_.set_selection_mode(Gtk::SELECTION_BROWSE);
    for (const auto &p : export_presets()) {
        auto *row = Gtk::manage(new Gtk::ListBoxRow());
        auto *b = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 1));
        b->set_border_width(6);
        auto *n = Gtk::manage(new Gtk::Label());
        n->set_markup("<b>" + Glib::Markup::escape_text(p.name) + "</b>");
        n->set_xalign(0);
        auto *d = Gtk::manage(new Gtk::Label(p.detail));
        d->set_xalign(0);
        d->get_style_context()->add_class("dim-label");
        b->pack_start(*n, Gtk::PACK_SHRINK);
        b->pack_start(*d, Gtk::PACK_SHRINK);
        row->add(*b);
        row->set_name(p.id);
        presets_.append(*row);
    }
    presets_.signal_row_selected().connect([this](Gtk::ListBoxRow *row) {
        if (row)
            apply_preset(row->get_name());
    });
    auto *ps = Gtk::manage(new Gtk::ScrolledWindow());
    ps->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    ps->set_size_request(250, -1);
    ps->add(presets_);
    left->pack_start(*ps, Gtk::PACK_EXPAND_WIDGET);
    body_.pack_start(*left, Gtk::PACK_SHRINK);

    // Settings.
    grid_.set_row_spacing(6);
    grid_.set_column_spacing(8);
    int r = 0;
    std::string base = editor_.path().empty() ? "Untitled" : Glib::path_get_basename(editor_.path());
    if (base.size() > 4 && base.substr(base.size() - 4) == ".lve")
        base = base.substr(0, base.size() - 4);
    name_.set_text(base);
    name_.set_hexpand(true);
    grid_.attach(*label("File name"), 0, r);
    grid_.attach(name_, 1, r++);
    folder_.set_current_folder(editor_.path().empty() ? default_folder() : Glib::path_get_dirname(editor_.path()));
    grid_.attach(*label("Folder"), 0, r);
    grid_.attach(folder_, 1, r++);
    for (const auto &f : kFormats) {
        if (std::string(f.vcodec) == "av1" && !Writer::encoder_available("libsvtav1") &&
            !Writer::encoder_available("libaom-av1"))
            continue;
        if (*f.vcodec && std::string(f.vcodec) != "av1" && !Writer::encoder_available(f.vcodec))
            continue;
        if (!Writer::encoder_available(f.acodec))
            continue;
        format_.append(f.id, f.label);
    }
    grid_.attach(*label("Format"), 0, r);
    grid_.attach(format_, 1, r++);
    const int pw = snapshot_.width, ph = snapshot_.height;
    size_.append("0", "Project (" + std::to_string(pw) + "\u00d7" + std::to_string(ph) + ")");
    for (int h : {2160, 1440, 1080, 720, 480}) {
        const int w = int(std::lround(double(h) * pw / std::max(1, ph))) & ~1;
        size_.append(std::to_string(w) + "x" + std::to_string(h), std::to_string(w) + "\u00d7" + std::to_string(h));
    }
    grid_.attach(*label("Size"), 0, r);
    grid_.attach(size_, 1, r++);
    fps_.append("0", "Project (" + Glib::ustring::format(std::setprecision(4), snapshot_.fps()) + " fps)");
    for (const char *f : {"24", "25", "30", "50", "60"})
        fps_.append(f, std::string(f) + " fps");
    fps_.set_active_id("0");
    grid_.attach(*label("Frame rate"), 0, r);
    grid_.attach(fps_, 1, r++);
    quality_.append("4", "Smaller file");
    quality_.append("0", "Good");
    quality_.append("-3", "High");
    quality_.append("-6", "Best");
    grid_.attach(*label("Quality"), 0, r);
    grid_.attach(quality_, 1, r++);
    speed_.append("veryfast", "Fast");
    speed_.append("medium", "Balanced");
    speed_.append("slow", "Smallest (slow)");
    grid_.attach(*label("Encoding"), 0, r);
    grid_.attach(speed_, 1, r++);
    for (int k : {96, 128, 160, 192, 256, 320})
        audio_.append(std::to_string(k * 1000), std::to_string(k) + " kbit/s");
    grid_.attach(*label("Audio"), 0, r);
    grid_.attach(audio_, 1, r++);
    grid_.attach(loudnorm_, 1, r++);
    range_.append("all", "Whole project (" + format_time(snapshot_.duration(), snapshot_.fps()) + ")");
    if (snapshot_.in_point >= 0 || snapshot_.out_point >= 0) {
        const Micros a = std::max<Micros>(0, snapshot_.in_point);
        const Micros b = snapshot_.out_point >= 0 ? snapshot_.out_point : snapshot_.duration();
        if (b > a)
            range_.append("inout", "In to Out (" + format_time(b - a, snapshot_.fps()) + ")");
    }
    range_.set_active_id("all");
    grid_.attach(*label("Range"), 0, r);
    grid_.attach(range_, 1, r++);
    estimate_.set_xalign(0);
    estimate_.get_style_context()->add_class("dim-label");
    grid_.attach(estimate_, 1, r++);
    progress_.set_show_text(true);
    progress_.set_no_show_all(true);
    grid_.attach(progress_, 0, r++, 2, 1);
    status_.set_xalign(0);
    status_.set_line_wrap(true);
    grid_.attach(status_, 0, r++, 2, 1);
    body_.pack_start(grid_, Gtk::PACK_EXPAND_WIDGET);
    get_content_area()->pack_start(body_, Gtk::PACK_EXPAND_WIDGET);

    for (auto *w : std::initializer_list<Gtk::ComboBoxText *>{&format_, &size_, &fps_, &quality_, &speed_, &audio_, &range_})
        w->signal_changed().connect([this] { update_estimate(); });
    loudnorm_.signal_toggled().connect([this] { update_estimate(); });
    format_.signal_changed().connect([this] { on_format(); });

    close_ = add_button("Close", Gtk::RESPONSE_CLOSE);
    export_ = add_button("Export", Gtk::RESPONSE_OK);
    export_->get_style_context()->add_class("suggested-action");
    set_default_response(Gtk::RESPONSE_OK);

    presets_.select_row(*presets_.get_row_at_index(0));
    show_all_children();
}

ExportDialog::~ExportDialog() {
    poll_.disconnect();
    cancel_ = true;
    if (thread_.joinable())
        thread_.join();
}

void ExportDialog::on_format() {
    const Format *f = format_by_id(format_.get_active_id());
    const bool video = *f->vcodec;
    for (auto *w : std::initializer_list<Gtk::Widget *>{&size_, &fps_, &quality_, &speed_})
        w->set_sensitive(video);
    audio_.set_sensitive(std::string(f->acodec) != "flac" && std::string(f->acodec) != "pcm_s16le");
}

std::string ExportDialog::extension() const { return format_by_id(format_.get_active_id())->ext; }

void ExportDialog::apply_preset(const std::string &id) {
    preset_ = id;
    const ExportSettings s = preset_settings(id);
    base_crf_ = s.crf;
    base_speed_ = s.speed;
    std::string fmt = "mp4";
    if (!s.video)
        fmt = "opus";
    else if (s.video_codec == "libsvtav1" || s.video_codec == "libaom-av1")
        fmt = "webm-av1";
    else if (s.audio_codec == "flac")
        fmt = "mkv";
    if (!format_.set_active_id(fmt))
        format_.set_active(0);
    if (s.width > 0)
        size_.set_active_id(std::to_string(s.width) + "x" + std::to_string(s.height));
    else
        size_.set_active_id("0");
    if (size_.get_active_row_number() < 0)
        size_.set_active_id("0");
    quality_.set_active_id("0");
    speed_.set_active_id(s.speed == "fast" ? "medium" : s.speed);
    if (speed_.get_active_row_number() < 0)
        speed_.set_active_id("veryfast");
    audio_.set_active_id(std::to_string(s.audio_bitrate));
    if (audio_.get_active_row_number() < 0)
        audio_.set_active_id("192000");
    loudnorm_.set_active(s.loudnorm);
    update_estimate();
}

ExportSettings ExportDialog::settings() const {
    ExportSettings s = preset_settings(preset_);
    const Format *f = format_by_id(format_.get_active_id());
    s.video = *f->vcodec != 0;
    s.audio = true;
    if (s.video) {
        s.video_codec = f->vcodec;
        if (s.video_codec == "av1")
            s.video_codec = Writer::encoder_available("libsvtav1") ? "libsvtav1" : "libaom-av1";
        // CRF scales differ: x264 ~20 is good, VP9/AV1 ~32.
        const int base = s.video_codec == "libx264" ? (preset_ == "archive" ? 12 : base_crf_ > 26 ? 20 : base_crf_)
                                                    : (base_crf_ >= 28 ? base_crf_ : 32);
        s.crf = std::clamp(base + std::atoi(quality_.get_active_id().c_str()), 0, 60);
        s.speed = speed_.get_active_id();
        const std::string sz = size_.get_active_id();
        if (sz == "0" || sz.empty()) {
            s.width = s.height = 0;
        } else {
            std::sscanf(sz.c_str(), "%dx%d", &s.width, &s.height);
        }
        const int fps = std::atoi(fps_.get_active_id().c_str());
        s.fps_num = fps;
        s.fps_den = 1;
    }
    s.audio_codec = f->acodec;
    s.audio_bitrate = std::atoi(audio_.get_active_id().c_str());
    s.loudnorm = loudnorm_.get_active();
    if (range_.get_active_id() == "inout") {
        s.start = std::max<Micros>(0, snapshot_.in_point);
        s.end = snapshot_.out_point >= 0 ? snapshot_.out_point : -1;
    }
    std::string name = name_.get_text();
    const std::string ext = std::string(".") + f->ext;
    if (name.size() < ext.size() || name.compare(name.size() - ext.size(), ext.size(), ext) != 0)
        name += ext;
    s.path = Glib::build_filename(folder_.get_filename(), name);
    return s;
}

void ExportDialog::update_estimate() {
    if (format_.get_active_row_number() < 0)
        return;
    const ExportSettings s = settings();
    estimate_.set_text("About " + human_size(estimate_bytes(snapshot_, s)) + " \u00b7 " + Glib::path_get_basename(s.path));
}

void ExportDialog::set_running(bool on) {
    for (auto *w : std::initializer_list<Gtk::Widget *>{&presets_, &name_, &folder_, &format_, &size_, &fps_, &quality_,
                                                        &speed_, &audio_, &loudnorm_, &range_})
        w->set_sensitive(!on);
    if (!on)
        on_format();
    export_->set_sensitive(!on);
    close_->set_label(on ? "Cancel" : "Close");
    progress_.set_visible(true);
}

void ExportDialog::start() {
    if (running_)
        return;
    if (snapshot_.duration() <= 0) {
        status_.set_text("The timeline is empty.");
        return;
    }
    ExportSettings s = settings();
    if (Glib::path_get_basename(s.path).empty() || name_.get_text().empty()) {
        status_.set_text("Type a file name.");
        return;
    }
    if (!Glib::file_test(Glib::path_get_dirname(s.path), Glib::FILE_TEST_IS_DIR)) {
        status_.set_text("The folder does not exist.");
        return;
    }
    if (Glib::file_test(s.path, Glib::FILE_TEST_EXISTS)) {
        Gtk::MessageDialog d(*this, "Replace \u201c" + Glib::path_get_basename(s.path) + "\u201d?", false,
                             Gtk::MESSAGE_QUESTION, Gtk::BUTTONS_NONE, true);
        d.set_secondary_text("A file with this name is already in the folder. It is only replaced when the export finishes.");
        d.add_button("Cancel", Gtk::RESPONSE_CANCEL);
        d.add_button("Replace", Gtk::RESPONSE_ACCEPT);
        if (d.run() != Gtk::RESPONSE_ACCEPT)
            return;
    }
    target_ = s.path;
    cancel_ = false;
    done_ = false;
    fraction_ = 0;
    running_ = true;
    started_ = g_get_monotonic_time();
    s.progress = [this](double f) {
        fraction_ = f;
        return !cancel_.load();
    };
    set_running(true);
    progress_.set_fraction(0);
    progress_.set_text("Starting\u2026");
    status_.set_text("Exporting to " + target_);
    if (thread_.joinable())
        thread_.join();
    thread_ = std::thread([this, s] {
        result_ = export_project(snapshot_, s);
        done_ = true;
    });
    poll_ = Glib::signal_timeout().connect(sigc::mem_fun(*this, &ExportDialog::poll), 100);
}

bool ExportDialog::poll() {
    const double f = fraction_;
    const double secs = (g_get_monotonic_time() - started_) / 1e6;
    char buf[96];
    if (f > 0.02) {
        const double left = secs / f - secs;
        std::snprintf(buf, sizeof buf, "%.0f%% \u00b7 about %.0f s left", f * 100, std::max(0.0, left));
    } else {
        std::snprintf(buf, sizeof buf, "%.0f%%", f * 100);
    }
    progress_.set_fraction(std::clamp(f, 0.0, 1.0));
    progress_.set_text(cancel_ ? "Cancelling\u2026" : buf);
    if (!done_)
        return true;
    finish();
    return false;
}

void ExportDialog::finish() {
    if (thread_.joinable())
        thread_.join();
    running_ = false;
    set_running(false);
    char buf[160];
    if (result_.ok) {
        std::snprintf(buf, sizeof buf, "Done in %.1f s (%.1f\u00d7 real time).", result_.wall_seconds,
                      result_.realtime_factor);
        progress_.set_fraction(1);
        progress_.set_text("Finished");
        status_.set_text(std::string(buf) + "\n" + target_);
        last_file_ = target_;
    } else if (result_.cancelled) {
        progress_.set_fraction(0);
        progress_.set_text("Cancelled");
        status_.set_text("Export cancelled. Nothing was written.");
    } else {
        progress_.set_text("Failed");
        status_.set_text("Export failed: " + result_.error);
    }
}

void ExportDialog::on_response(int id) {
    if (id == Gtk::RESPONSE_OK) {
        start();
        return;
    }
    if (running_) {
        // Cancel; the dialog stays until the thread has cleaned up.
        cancel_ = true;
        return;
    }
    hide();
}

bool ExportDialog::on_delete_event(GdkEventAny *) {
    if (running_) {
        cancel_ = true;
        return true;
    }
    return false;
}
