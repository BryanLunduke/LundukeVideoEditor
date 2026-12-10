// SPDX-License-Identifier: GPL-3.0-or-later
#include "export_dialog.hpp"

#include "../engine/writer.hpp"
#include "glyphs.hpp"
#include "render_util.hpp"
#include "theme.hpp"
#include "ui_util.hpp"
#include "widgets.hpp"

#include <glib/gstdio.h>

#include <cmath>
#include <iomanip>

using namespace lve;

namespace {

struct Format {
    const char *id, *label, *ext, *vcodec, *acodec;
    const char *profile = "";  // encoder profile (ProRes, DNxHR)
    const char *pix_fmt = "";  // "" = 8-bit 4:2:0
    bool crf = true;           // has a quality setting
};
// vcodec "" = audio only. "av1" picks the encoder that is installed.
const Format kFormats[] = {
    {"mp4", "MP4 \u00b7 H.264 + AAC", "mp4", "libx264", "aac"},
    {"mov", "MOV \u00b7 H.264 + AAC", "mov", "libx264", "aac"},
    {"mkv", "MKV \u00b7 H.264 + FLAC", "mkv", "libx264", "flac"},
    {"webm-vp9", "WebM \u00b7 VP9 + Opus", "webm", "libvpx-vp9", "libopus"},
    {"webm-av1", "WebM \u00b7 AV1 + Opus", "webm", "av1", "libopus"},
    // FW3: mastering and hand-off.
    {"prores-422", "MOV \u00b7 ProRes 422 + PCM", "mov", "prores_ks", "pcm_s24le", "standard", "yuv422p10le", false},
    {"prores-422hq", "MOV \u00b7 ProRes 422 HQ + PCM", "mov", "prores_ks", "pcm_s24le", "hq", "yuv422p10le", false},
    {"prores-4444", "MOV \u00b7 ProRes 4444 + PCM", "mov", "prores_ks", "pcm_s24le", "4444", "yuv444p10le", false},
    {"dnxhr-hq", "MOV \u00b7 DNxHR HQ + PCM", "mov", "dnxhd", "pcm_s24le", "dnxhr_hq", "yuv422p", false},
    {"dnxhr-hqx", "MOV \u00b7 DNxHR HQX 10-bit + PCM", "mov", "dnxhd", "pcm_s24le", "dnxhr_hqx", "yuv422p10le", false},
    {"hevc-10bit", "MP4 \u00b7 HEVC 10-bit + AAC", "mp4", "libx265", "aac", "", "yuv420p10le"},
    {"h264-422-10bit", "MOV \u00b7 H.264 4:2:2 10-bit + PCM", "mov", "libx264", "pcm_s24le", "", "yuv422p10le"},
    {"ffv1", "MKV \u00b7 FFV1 lossless + FLAC", "mkv", "ffv1", "flac", "", "yuv422p10le", false},
    {"png-sequence", "PNG sequence (16-bit) + WAV", "png", "png", "pcm_s24le", "", "rgb48be", false},
    {"tiff-sequence", "TIFF sequence (16-bit) + WAV", "tif", "tiff", "pcm_s24le", "", "rgb48le", false},
    {"opus", "Audio \u00b7 Opus", "opus", "", "libopus"},
    {"flac", "Audio \u00b7 FLAC", "flac", "", "flac"},
    {"mp3", "Audio \u00b7 MP3", "mp3", "", "libmp3lame"},
    {"wav", "Audio \u00b7 WAV", "wav", "", "pcm_s16le"},
    {"wav24", "Audio \u00b7 WAV 24-bit", "wav", "", "pcm_s24le"},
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



namespace {

double clip_seconds(const Project &p, const ExportSettings &s) {
    const Micros a = s.start, b = s.end >= 0 ? s.end : p.duration();
    return std::max(0.0, double(b - a) / kSecond);
}

// A rough encode time, so the button can say "roughly 15 seconds".
double estimate_seconds(const Project &p, const ExportSettings &s) {
    const double len = clip_seconds(p, s);
    if (!s.video)
        return len * 0.03 + 0.5;
    const double w = s.width > 0 ? s.width : p.width, h = s.height > 0 ? s.height : p.height;
    const double px = w * h / (1920.0 * 1080.0);
    double per = s.speed == "slow" ? 1.2 : s.speed == "medium" ? 0.55 : 0.28;
    if (s.video_codec == "libsvtav1" || s.video_codec == "libaom-av1")
        per *= 3.0;
    else if (s.video_codec == "libvpx-vp9" || s.video_codec == "libx265")
        per *= 2.5;
    else if (s.video_codec == "prores_ks" || s.video_codec == "dnxhd" || s.video_codec == "ffv1" ||
             is_sequence_codec(s.video_codec))
        per = 0.35;
    const double fps = s.fps_num > 0 ? double(s.fps_num) / std::max(1, s.fps_den) : p.fps();
    return len * (0.12 + per * px) * fps / 30.0 + 1.0;
}

std::string human_time(double secs) {
    char buf[64];
    if (secs < 60)
        std::snprintf(buf, sizeof buf, "%.0f seconds", std::max(1.0, std::round(secs / 5) * 5));
    else
        std::snprintf(buf, sizeof buf, "%.0f minute%s", std::round(secs / 60), std::round(secs / 60) == 1 ? "" : "s");
    return buf;
}

}  // namespace

ExportDialog::ExportDialog(Gtk::Window &parent, Editor &editor)
    : Gtk::Window(Gtk::WINDOW_TOPLEVEL), editor_(editor), snapshot_(editor.project) {
    set_title("Export");
    set_transient_for(parent);
    set_type_hint(Gdk::WINDOW_TYPE_HINT_DIALOG);
    set_position(Gtk::WIN_POS_CENTER_ON_PARENT);
    set_default_size(820, 540);
    // Never taller than the screen's work area (U1).
    signal_realize().connect([this] {
        auto win = get_window();
        auto display = get_display();
        if (!win || !display)
            return;
        Gdk::Rectangle wa;
        if (auto mon = display->get_monitor_at_window(win))
            mon->get_workarea(wa);
        if (wa.get_height() > 0) {
            int w = 0, h = 0;
            get_size(w, h);
            if (h > wa.get_height() - 40)
                resize(w, std::max(360, wa.get_height() - 40));
        }
    });
    get_style_context()->add_class("lve-export");
    thumb_ = ui::frame_pixbuf(snapshot_, snapshot_.duration() / 3, 320);

    // ---- Setup page.
    auto *setup = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 18));
    setup->set_border_width(18);
    auto *left = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 8));
    left->pack_start(*cap_label("CHOOSE A PRESET"), Gtk::PACK_SHRINK);
    for (const auto &p : export_presets()) {
        auto *ev = Gtk::manage(new Gtk::EventBox());
        ev->get_style_context()->add_class("preset");
        auto *row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 10));
        auto *g = Gtk::manage(new glyph::Icon(p.id == "audio-only"                  ? "music"
                                              : p.id == "archive" || p.id == "ffv1" ? "save"
                                              : p.ext == "png" || p.ext == "tif"     ? "image"
                                                                                     : "film",
                                              18));
        row->pack_start(*g, Gtk::PACK_SHRINK);
        auto *col = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 1));
        auto *n = Gtk::manage(new Gtk::Label());
        n->set_markup("<b>" + Glib::Markup::escape_text(p.name) + "</b>");
        n->set_xalign(0);
        col->pack_start(*n, Gtk::PACK_SHRINK);
        col->pack_start(*dim_text(p.detail), Gtk::PACK_SHRINK);
        row->pack_start(*col, Gtk::PACK_EXPAND_WIDGET);
        auto *sz = Gtk::manage(new Gtk::Label());
        sz->get_style_context()->add_class("chip");
        sz->set_valign(Gtk::ALIGN_CENTER);
        row->pack_end(*sz, Gtk::PACK_SHRINK);
        preset_sizes_[p.id] = sz;
        ev->add(*row);
        const std::string id = p.id;
        ev->signal_button_press_event().connect([this, id](GdkEventButton *e) {
            if (e->button == 1)
                select_preset(id);
            return true;
        });
        preset_cards_[p.id] = ev;
        presets_.pack_start(*ev, Gtk::PACK_SHRINK);
    }
    // Sixteen presets: they scroll.
    auto *psc = Gtk::manage(new Gtk::ScrolledWindow());
    psc->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    psc->set_overlay_scrolling(true);
    psc->add(presets_);
    left->pack_start(*psc, Gtk::PACK_EXPAND_WIDGET);
    left->set_size_request(330, -1);
    setup->pack_start(*left, Gtk::PACK_SHRINK);

    // The settings scroll (U1: with Advanced open the dialog was 791 px tall
    // and the Export button fell off a 768-px screen); the estimate and the
    // buttons stay at the bottom.
    auto *right = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 8));
    auto *settings = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 8));
    settings->set_margin_end(10);  // room for the scrollbar
    auto *rsc = Gtk::manage(new Gtk::ScrolledWindow());
    rsc->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    rsc->set_propagate_natural_height(true);
    rsc->add(*settings);
    right->pack_start(*rsc, Gtk::PACK_EXPAND_WIDGET);
    settings->pack_start(*make_thumb(320, 180), Gtk::PACK_SHRINK);
    std::string base = editor_.path().empty() ? "Untitled" : Glib::path_get_basename(editor_.path());
    if (base.size() > 4 && base.substr(base.size() - 4) == ".lve")
        base = base.substr(0, base.size() - 4);
    name_.set_text(base);
    name_.set_hexpand(true);
    settings->pack_start(*cap_label("FILE NAME"), Gtk::PACK_SHRINK);
    settings->pack_start(name_, Gtk::PACK_SHRINK);
    settings->pack_start(*cap_label("SAVE IN"), Gtk::PACK_SHRINK);
    folder_.set_current_folder(editor_.path().empty() ? default_folder() : Glib::path_get_dirname(editor_.path()));
    settings->pack_start(folder_, Gtk::PACK_SHRINK);

    grid_.set_row_spacing(6);
    grid_.set_column_spacing(8);
    grid_.set_margin_top(6);
    int r = 0;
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
    // PW4: two-pass loudness normalisation to a delivery target.
    loudness_.append("0", "As mixed (no change)");
    {
        int nt = 0;
        const LoudnessTarget *t = loudness_targets(nt);
        for (int i = 0; i < nt; ++i)
            loudness_.append(std::to_string(int(t[i].lufs)), t[i].label);
    }
    loudness_.set_tooltip_text("Measures the whole mix first, then sets one gain (and a limiter only if the peaks need "
                               "it). The finished file is measured again.");
    grid_.attach(*label("Loudness"), 0, r);
    grid_.attach(loudness_, 1, r++);
    // PW1: a LUT on the whole picture.
    look_.append("project", snapshot_.output_lut.empty()
                                ? std::string("None")
                                : "Project LUT (" + Glib::path_get_basename(snapshot_.output_lut) + ")");
    if (!snapshot_.output_lut.empty())
        look_.append("none", "None");
    look_.set_active_id("project");
    look_.set_tooltip_text("The output LUT is set in Project Settings; it is used by the preview too.");
    grid_.attach(*label("Output LUT"), 0, r);
    grid_.attach(look_, 1, r++);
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
    advanced_.add(grid_);
    advanced_.set_expanded(false);
    settings->pack_start(advanced_, Gtk::PACK_SHRINK);
    // Opening Advanced shows the new rows.
    advanced_.property_expanded().signal_changed().connect([this, rsc] {
        if (!advanced_.get_expanded())
            return;
        Glib::signal_idle().connect_once([rsc] {
            auto adj = rsc->get_vadjustment();
            adj->set_value(adj->get_upper() - adj->get_page_size());
        });
    });
    estimate_.set_xalign(0);
    estimate_.get_style_context()->add_class("h2");
    right->pack_start(estimate_, Gtk::PACK_SHRINK);
    status_.set_xalign(0);
    status_.set_line_wrap(true);
    status_.get_style_context()->add_class("dim");
    right->pack_start(status_, Gtk::PACK_SHRINK);
    auto *buttons = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    auto *close = Gtk::manage(new Gtk::Button("Close"));
    close->get_style_context()->add_class("flat");
    close->signal_clicked().connect([this] { hide(); });
    export_ = glyph::button("export", "Export with these settings (Enter)", "Export", "accent");
    export_->get_style_context()->add_class("big");
    if (auto *icon = dynamic_cast<glyph::Icon *>(static_cast<Gtk::Box *>(export_->get_child())->get_children()[0]))
        icon->set_color(1, 1, 1);
    export_->signal_clicked().connect([this] { start(); });
    buttons->pack_end(*export_, Gtk::PACK_SHRINK);
    buttons->pack_end(*close, Gtk::PACK_SHRINK);
    right->pack_start(*buttons, Gtk::PACK_SHRINK);
    setup->pack_start(*right, Gtk::PACK_EXPAND_WIDGET);
    stack_.add(*setup, "setup");

    // ---- Progress page.
    auto *prog = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 10));
    prog->set_border_width(24);
    prog->set_valign(Gtk::ALIGN_CENTER);
    prog->set_halign(Gtk::ALIGN_CENTER);
    prog->get_style_context()->add_class("card");
    auto *pin = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 10));
    pin->set_border_width(20);
    pin->pack_start(*make_thumb(320, 180), Gtk::PACK_SHRINK);
    progress_title_.get_style_context()->add_class("h1");
    progress_title_.set_xalign(0);
    progress_title_.set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
    pin->pack_start(progress_title_, Gtk::PACK_SHRINK);
    progress_.set_size_request(380, -1);
    pin->pack_start(progress_, Gtk::PACK_SHRINK);
    progress_text_.set_xalign(0);
    progress_text_.get_style_context()->add_class("num");
    pin->pack_start(progress_text_, Gtk::PACK_SHRINK);
    pin->pack_start(*dim_text("You can keep editing while this runs, or close this window: the export carries on "
                              "and the status bar shows how far it is.",
                              true),
                    Gtk::PACK_SHRINK);
    auto *pb = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    auto *cancel = Gtk::manage(new Gtk::Button("Cancel export"));
    cancel->signal_clicked().connect([this] { cancel_ = true; });
    auto *bg = Gtk::manage(new Gtk::Button("Keep editing"));
    bg->get_style_context()->add_class("flat");
    bg->signal_clicked().connect([this] { hide(); });
    pb->pack_end(*bg, Gtk::PACK_SHRINK);
    pb->pack_end(*cancel, Gtk::PACK_SHRINK);
    pin->pack_start(*pb, Gtk::PACK_SHRINK);
    prog->pack_start(*pin, Gtk::PACK_SHRINK);
    stack_.add(*prog, "progress");

    // ---- Done page.
    auto *done = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 10));
    done->set_valign(Gtk::ALIGN_CENTER);
    done->set_halign(Gtk::ALIGN_CENTER);
    auto *badge = Gtk::manage(new Gtk::DrawingArea());
    badge->set_size_request(64, 64);
    badge->signal_draw().connect([this](const Cairo::RefPtr<Cairo::Context> &cr) {
        const bool ok = result_.ok;
        cr->arc(32, 32, 28, 0, 2 * M_PI);
        if (ok)
            cr->set_source_rgb(theme::kAccent.r, theme::kAccent.g, theme::kAccent.b);
        else
            cr->set_source_rgb(0.70, 0.22, 0.18);
        cr->fill();
        cr->set_source_rgb(1, 1, 1);
        cr->translate(16, 16);
        glyph::draw(cr, ok ? "check" : "x", 32);
        return true;
    });
    done->pack_start(*badge, Gtk::PACK_SHRINK);
    done_title_.get_style_context()->add_class("big-title");
    done->pack_start(done_title_, Gtk::PACK_SHRINK);
    done_detail_.get_style_context()->add_class("dim");
    done_detail_.set_line_wrap(true);
    done_detail_.set_justify(Gtk::JUSTIFY_CENTER);
    done_detail_.set_max_width_chars(60);
    done_detail_.set_selectable(true);
    done_detail_.set_can_focus(false);  // selectable, but not selected-all on show
    done->pack_start(done_detail_, Gtk::PACK_SHRINK);
    auto *db = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    db->set_halign(Gtk::ALIGN_CENTER);
    auto *show = glyph::button("folder", "Open the folder in the file manager", "Show in folder", "");
    show->signal_clicked().connect([this] {
        try {
            Gio::AppInfo::launch_default_for_uri(Glib::filename_to_uri(Glib::path_get_dirname(last_file_)));
        } catch (...) {
        }
    });
    auto *open = glyph::button("play", "Play it in the default video player", "Open", "");
    open->signal_clicked().connect([this] {
        try {
            Gio::AppInfo::launch_default_for_uri(Glib::filename_to_uri(last_file_));
        } catch (...) {
        }
    });
    auto *copy = glyph::button("copy", "Copy the file's path", "Copy path", "");
    copy->signal_clicked().connect([this] {
        Gtk::Clipboard::get()->set_text(last_file_);
        done_detail_.set_text(done_detail_.get_text().raw() + "\nPath copied.");
    });
    auto *again = Gtk::manage(new Gtk::Button("Export again"));
    again->get_style_context()->add_class("flat");
    again->signal_clicked().connect([this] { stack_.set_visible_child("setup"); });
    auto *finished = Gtk::manage(new Gtk::Button("Done"));
    finished->get_style_context()->add_class("accent");
    finished->signal_clicked().connect([this] { hide(); });
    for (auto *b : std::initializer_list<Gtk::Widget *>{show, open, copy})
        db->pack_start(*b, Gtk::PACK_SHRINK);
    done->pack_start(*db, Gtk::PACK_SHRINK);
    auto *db2 = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    db2->set_halign(Gtk::ALIGN_CENTER);
    db2->pack_start(*again, Gtk::PACK_SHRINK);
    db2->pack_start(*finished, Gtk::PACK_SHRINK);
    done->pack_start(*db2, Gtk::PACK_SHRINK);
    stack_.add(*done, "done");

    stack_.set_transition_type(Gtk::STACK_TRANSITION_TYPE_CROSSFADE);
    stack_.set_transition_duration(theme::animations() ? 160 : 0);
    add(stack_);

    for (auto *w : std::initializer_list<Gtk::ComboBoxText *>{&format_, &size_, &fps_, &quality_, &speed_, &audio_, &range_})
        w->signal_changed().connect([this] { update_estimate(); });
    loudness_.signal_changed().connect([this] { update_estimate(); });
    format_.signal_changed().connect([this] { on_format(); });
    name_.signal_changed().connect([this] { update_estimate(); });
    name_.signal_activate().connect([this] { start(); });

    show_all_children();
    select_preset("youtube-1080p");
    // Size estimates on every preset card.
    for (const auto &p : export_presets()) {
        ExportSettings s = preset_settings(p.id);
        preset_sizes_[p.id]->set_text("\u2248 " + human_size(estimate_bytes(snapshot_, s)));
    }
    export_->grab_focus();
}

Gtk::Widget *ExportDialog::make_thumb(int w, int h) {
    auto *d = Gtk::manage(new Gtk::DrawingArea());
    d->set_size_request(w, h);
    d->set_halign(Gtk::ALIGN_START);
    d->signal_draw().connect([this, w, h](const Cairo::RefPtr<Cairo::Context> &cr) {
        theme::rounded_rect(cr, 0, 0, w, h, 8);
        cr->clip();
        cr->set_source_rgb(0.06, 0.07, 0.08);
        cr->paint();
        if (thumb_) {
            const double s = std::min(double(w) / thumb_->get_width(), double(h) / thumb_->get_height());
            cr->save();
            cr->translate((w - thumb_->get_width() * s) / 2, (h - thumb_->get_height() * s) / 2);
            cr->scale(s, s);
            Gdk::Cairo::set_source_pixbuf(cr, thumb_, 0, 0);
            cr->paint();
            cr->restore();
        }
        // Duration pill.
        const std::string len = format_time(snapshot_.duration(), snapshot_.fps());
        theme::pill(cr, *this, w - 70, h - 26, len, {0.92, 0.94, 0.96}, 8, true);
        return true;
    });
    return d;
}

ExportDialog::~ExportDialog() {
    poll_.disconnect();
    cancel_ = true;
    if (thread_.joinable())
        thread_.join();
}

void ExportDialog::select_preset(const std::string &id) {
    for (auto &[k, ev] : preset_cards_) {
        if (k == id)
            ev->get_style_context()->add_class("sel");
        else
            ev->get_style_context()->remove_class("sel");
    }
    apply_preset(id);
}

void ExportDialog::on_format() {
    const Format *f = format_by_id(format_.get_active_id());
    const bool video = *f->vcodec;
    for (auto *w : std::initializer_list<Gtk::Widget *>{&size_, &fps_})
        w->set_sensitive(video);
    // ProRes, DNxHR, FFV1 and image frames have no quality / speed dial.
    quality_.set_sensitive(video && f->crf);
    speed_.set_sensitive(video && f->crf && std::string(f->vcodec) != "ffv1");
    audio_.set_sensitive(std::string(f->acodec) != "flac" && std::string(f->acodec).rfind("pcm_", 0) != 0);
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
    else if (format_by_id(id)->id == id)
        fmt = id;  // the mastering presets have a format of the same name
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
    loudness_.set_active_id(s.loudnorm ? "-14" : "0");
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
        s.profile = f->profile;
        s.pix_fmt = f->pix_fmt;
        // CRF scales differ: x264 / x265 ~20 is good, VP9/AV1 ~32.
        const bool x26 = s.video_codec == "libx264" || s.video_codec == "libx265";
        const int base = x26 ? (preset_ == "archive" ? 12 : base_crf_ > 26 ? 20 : base_crf_)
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
    s.loudnorm = false;
    s.loudness_target = std::atof(loudness_.get_active_id().c_str());
    if (const LoudnessTarget *t = loudness_target_for(s.loudness_target))
        s.true_peak = t->true_peak;
    s.lut_from_project = look_.get_active_id() != "none";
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
    estimate_.set_text("About " + human_size(estimate_bytes(snapshot_, s)) + ", roughly " +
                       human_time(estimate_seconds(snapshot_, s)));
    if (s.video && is_sequence_codec(s.video_codec)) {
        // One numbered file per frame, and the sound beside them.
        char first[32];
        std::snprintf(first, sizeof first, "%06d", 1);
        std::string pat = Glib::path_get_basename(sequence_pattern(s.path));
        std::string shown;
        for (std::size_t i = 0; i < pat.size(); ++i) {
            if (pat.compare(i, 4, "%06d") == 0) {
                shown += first;
                i += 3;
            } else if (pat.compare(i, 2, "%%") == 0) {
                shown += '%';
                ++i;
            } else {
                shown += pat[i];
            }
        }
        std::string base = Glib::path_get_basename(s.path);
        base = base.substr(0, base.rfind('.'));
        status_.set_text("Saves frames as " + shown + ", " + shown.substr(0, shown.size() - 10) + "000002\u2026 and the sound as " +
                         base + ".wav");
    } else {
        status_.set_text("Saves as " + Glib::path_get_basename(s.path));
    }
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
        name_.grab_focus();
        return;
    }
    if (!Glib::file_test(Glib::path_get_dirname(s.path), Glib::FILE_TEST_IS_DIR)) {
        status_.set_text("The folder does not exist.");
        return;
    }
    std::string probe_path = s.path;
    if (s.video && is_sequence_codec(s.video_codec)) {
        char buf[4096];
        std::snprintf(buf, sizeof buf, sequence_pattern(s.path).c_str(), 1);
        probe_path = buf;
    }
    if (Glib::file_test(probe_path, Glib::FILE_TEST_EXISTS)) {
        Gtk::MessageDialog d(*this, "Replace \u201c" + Glib::path_get_basename(s.path) + "\u201d?", false,
                             Gtk::MESSAGE_QUESTION, Gtk::BUTTONS_NONE, true);
        d.set_secondary_text("A file with this name is already in the folder. It is only replaced when the export finishes.");
        d.add_button("Cancel", Gtk::RESPONSE_CANCEL);
        d.add_button("Replace", Gtk::RESPONSE_ACCEPT)->get_style_context()->add_class("accent");
        if (d.run() != Gtk::RESPONSE_ACCEPT)
            return;
    }
    target_ = probe_path;  // a sequence's first frame
    cancel_ = false;
    done_ = false;
    fraction_ = 0;
    running_ = true;
    started_ = g_get_monotonic_time();
    s.progress = [this](double f) {
        fraction_ = f;
        return !cancel_.load();
    };
    progress_.set_fraction(0);
    progress_title_.set_text("Exporting \u201c" + Glib::path_get_basename(target_) + "\u201d");
    progress_text_.set_text("Starting\u2026");
    stack_.set_visible_child("progress");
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
        std::snprintf(buf, sizeof buf, "%.0f%%  \u00b7  about %.0f s left", f * 100, std::max(0.0, left));
    } else {
        std::snprintf(buf, sizeof buf, "%.0f%%", f * 100);
    }
    progress_.set_fraction(std::clamp(f, 0.0, 1.0));
    progress_text_.set_text(cancel_ ? "Cancelling\u2026" : buf);
    signal_progress.emit(f);
    if (!done_)
        return true;
    finish();
    return false;
}

void ExportDialog::finish() {
    if (thread_.joinable())
        thread_.join();
    running_ = false;
    char buf[200];
    if (result_.ok) {
        last_file_ = target_;
        double bytes = 0;
        try {
            bytes = double(Gio::File::create_for_path(target_)->query_info("standard::size")->get_size());
        } catch (...) {
        }
        std::snprintf(buf, sizeof buf, "%s  \u00b7  %s  \u00b7  done in %.1f s (%.1f\u00d7 real time)",
                      Glib::path_get_basename(target_).c_str(), human_size(bytes).c_str(), result_.wall_seconds,
                      result_.realtime_factor);
        done_title_.set_text("Your video is ready");
        std::string sound;
        if (result_.loudness_after.valid) {
            // PW4: the output measurement report.
            sound = "\nSound: " + loudness_summary(result_.loudness_after);
            if (result_.loudness_before.valid)
                sound += "  (mix was " + loudness_summary(result_.loudness_before) + ")";
        }
        done_detail_.set_text(std::string(buf) + sound + "\n" + Glib::path_get_dirname(target_));
        stack_.set_visible_child("done");
    } else if (result_.cancelled) {
        stack_.set_visible_child("setup");
        status_.set_text("Export cancelled. Nothing was written.");
    } else {
        done_title_.set_text("The export didn't finish");
        done_detail_.set_text(result_.error);
        stack_.set_visible_child("done");
    }
    signal_finished.emit(result_.ok, target_);
}

bool ExportDialog::on_key_press_event(GdkEventKey *e) {
    if (e->keyval == GDK_KEY_Escape) {
        hide();
        return true;
    }
    return Gtk::Window::on_key_press_event(e);
}

bool ExportDialog::on_delete_event(GdkEventAny *) {
    // Closing while it runs hides the window; the export carries on.
    hide();
    return true;
}
