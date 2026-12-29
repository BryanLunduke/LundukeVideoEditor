// SPDX-License-Identifier: GPL-3.0-or-later
#include "export_dialog.hpp"

#include "../engine/export_queue.hpp"
#include "../engine/grade.hpp"
#include "../engine/history.hpp"
#include "../engine/writer.hpp"
#include "glyphs.hpp"
#include "render_util.hpp"
#include "theme.hpp"
#include "ui_util.hpp"
#include "widgets.hpp"

#include <glib/gstdio.h>

#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <memory>
#include <mutex>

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
    : Gtk::Window(Gtk::WINDOW_TOPLEVEL), editor_(editor) {
    {
        std::lock_guard<std::mutex> lock(editor_.mutex);
        History::assign_sharing(snapshot_, editor_.project);
    }
    set_title("Export");
    set_transient_for(parent);
    set_type_hint(Gdk::WINDOW_TYPE_HINT_DIALOG);
    set_position(Gtk::WIN_POS_CENTER_ON_PARENT);
    set_default_size(760, 520);
    // Fit inside the screen's work area, including 800×600 (U1). The natural
    // width can exceed the default size, so clamp again after the first map
    // and whenever an allocation grows past the screen.
    auto fitting = std::make_shared<bool>(false);
    auto fit_alive = alive_;
    auto fit_to_workarea = [this, fitting, fit_alive] {
        if (!fit_alive || !*fit_alive)
            return;
        if (*fitting)
            return;
        auto display = get_display();
        if (!display)
            return;
        Gdk::Rectangle wa;
        auto win = get_window();
        if (win) {
            if (auto mon = display->get_monitor_at_window(win))
                mon->get_workarea(wa);
        } else if (auto mon = display->get_primary_monitor()) {
            mon->get_workarea(wa);
        }
        if (wa.get_width() <= 0 || wa.get_height() <= 0)
            return;
        const int max_w = std::max(480, wa.get_width() - 16);
        const int max_h = std::max(360, wa.get_height() - 36);
        int w = 0, h = 0;
        get_size(w, h);
        if (w <= 0)
            w = 760;
        if (h <= 0)
            h = 520;
        const int nw = std::min(w, max_w);
        const int nh = std::min(h, max_h);
        if (nw != w || nh != h) {
            *fitting = true;
            resize(nw, nh);
            *fitting = false;
        }
        int x = 0, y = 0;
        get_position(x, y);
        const int nx = std::clamp(x, wa.get_x(), std::max(wa.get_x(), wa.get_x() + wa.get_width() - nw));
        const int ny = std::clamp(y, wa.get_y(), std::max(wa.get_y(), wa.get_y() + wa.get_height() - nh));
        if (nx != x || ny != y)
            move(nx, ny);
        set_size_request(std::min(480, max_w), std::min(360, max_h));
    };
    signal_realize().connect(fit_to_workarea);
    signal_map().connect([this, fit_to_workarea] {
        fit_to_workarea();
        fit_idle_.disconnect();
        fit_idle_ = Glib::signal_idle().connect([fit_to_workarea] {
            fit_to_workarea();
            return false;
        });
    });
    signal_size_allocate().connect([fit_to_workarea](Gtk::Allocation &) { fit_to_workarea(); });
    get_style_context()->add_class("lve-export");
    thumb_dispatch_.connect(sigc::mem_fun(*this, &ExportDialog::thumb_ready));
    start_thumb();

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
        n->set_ellipsize(Pango::ELLIPSIZE_END);
        n->set_max_width_chars(22);
        col->pack_start(*n, Gtk::PACK_SHRINK);
        auto *detail = dim_text(p.detail);
        detail->set_ellipsize(Pango::ELLIPSIZE_END);
        detail->set_max_width_chars(28);
        col->pack_start(*detail, Gtk::PACK_SHRINK);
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
    left->pack_start(*cap_label("YOUR PRESETS"), Gtk::PACK_SHRINK);
    left->pack_start(user_presets_, Gtk::PACK_SHRINK);
    auto *savep = Gtk::manage(new Gtk::Button("Save these settings as a preset"));
    savep->get_style_context()->add_class("flat");
    savep->signal_clicked().connect([this] {
        Gtk::Dialog d("Save preset", *this, true);
        d.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
        d.add_button("_Save", Gtk::RESPONSE_ACCEPT);
        Gtk::Entry name;
        name.set_placeholder_text("Preset name");
        d.get_content_area()->pack_start(name, Gtk::PACK_SHRINK);
        d.show_all();
        if (d.run() != Gtk::RESPONSE_ACCEPT || name.get_text().empty())
            return;
        UserExportPreset p;
        p.name = name.get_text();
        p.id = "user-" + std::to_string(g_get_real_time());
        p.settings = settings();
        std::string err;
        if (!save_user_preset(p, &err))
            status_.set_text(err);
        rebuild_user_presets();
    });
    left->pack_start(*savep, Gtk::PACK_SHRINK);
    left->set_size_request(220, -1);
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
    settings->pack_start(*make_thumb(240, 135), Gtk::PACK_SHRINK);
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
    speed_.append("ultrafast", "Draft");
    speed_.append("veryfast", "Fast");
    speed_.append("medium", "Balanced");
    speed_.append("slow", "High Quality");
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
    std::string lut_error;
    const bool lut_ok = snapshot_.output_lut.empty() || lut_readable(snapshot_.output_lut, &lut_error);
    look_.append("project", snapshot_.output_lut.empty()
                                ? std::string("None")
                                : lut_ok ? "Project LUT (" + Glib::path_get_basename(snapshot_.output_lut) + ")"
                                         : "Project LUT missing (" + Glib::path_get_basename(snapshot_.output_lut) + ")");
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
    captions_.append("0", "Burn in");
    captions_.append("1", "Soft track");
    captions_.append("2", "Burn in and soft track");
    captions_.append("3", "None");
    captions_.set_active_id("0");
    captions_.set_tooltip_text("Burn in draws captions on the picture. Soft track keeps them as a subtitle stream you can turn on or off.");
    grid_.attach(*label("Captions"), 0, r);
    grid_.attach(captions_, 1, r++);
    chapters_.set_active(!snapshot_.markers.empty());
    chapters_.set_sensitive(!snapshot_.markers.empty());
    chapters_.set_tooltip_text("Write timeline markers as chapters in MP4, MOV and MKV.");
    grid_.attach(chapters_, 1, r++);
    advanced_.add(grid_);
    advanced_.set_expanded(false);
    settings->pack_start(advanced_, Gtk::PACK_SHRINK);
    // Opening Advanced shows the new rows.
    advanced_.property_expanded().signal_changed().connect([this, rsc] {
        if (!advanced_.get_expanded())
            return;
        auto alive = alive_;
        Glib::signal_idle().connect_once([alive, rsc] {
            if (!alive || !*alive)
                return;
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
    queue_btn_ = Gtk::manage(new Gtk::Button("Add to Queue"));
    queue_btn_->set_tooltip_text("Queue this export and keep editing");
    queue_btn_->signal_clicked().connect([this] { add_to_queue(); });
    auto *qshow = Gtk::manage(new Gtk::Button("Queue"));
    qshow->get_style_context()->add_class("flat");
    qshow->signal_clicked().connect([this] { show_queue(); });
    buttons->pack_end(*export_, Gtk::PACK_SHRINK);
    buttons->pack_end(*queue_btn_, Gtk::PACK_SHRINK);
    buttons->pack_end(*qshow, Gtk::PACK_SHRINK);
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
    pin->pack_start(*make_thumb(280, 158), Gtk::PACK_SHRINK);
    progress_title_.get_style_context()->add_class("h1");
    progress_title_.set_xalign(0);
    progress_title_.set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
    pin->pack_start(progress_title_, Gtk::PACK_SHRINK);
    progress_.set_size_request(280, -1);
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
    look_.signal_changed().connect([this] { update_estimate(); });
    format_.signal_changed().connect([this] { on_format(); });
    name_.signal_changed().connect([this] { update_estimate(); });
    name_.signal_activate().connect([this] { start(); });

    show_all_children();
    select_preset("youtube-1080p");
    rebuild_user_presets();
    // Size estimates on every preset card.
    for (const auto &p : export_presets()) {
        ExportSettings s = preset_settings(p.id);
        preset_sizes_[p.id]->set_text("\u2248 " + human_size(estimate_bytes(snapshot_, s)));
    }
    export_->grab_focus();
}

void ExportDialog::start_thumb() {
    const std::uint64_t gen = ++thumb_gen_;
    Project snap;
    History::assign_sharing(snap, snapshot_);
    const Micros t = snap.duration() / 3;
    if (thumb_thread_.joinable()) {
        thumb_quit_ = true;
        thumb_thread_.join();
        thumb_quit_ = false;
    }
    thumb_thread_ = std::thread([this, snap, t, gen] {
        ui::FrameRgba rgba = ui::frame_rgba(snap, t, 320);
        if (thumb_quit_ || gen != thumb_gen_)
            return;
        {
            std::lock_guard<std::mutex> lock(thumb_mutex_);
            thumb_rgba_ = std::move(rgba);
        }
        thumb_dispatch_.emit();
    });
}

void ExportDialog::thumb_ready() {
    ui::FrameRgba rgba;
    {
        std::lock_guard<std::mutex> lock(thumb_mutex_);
        rgba = std::move(thumb_rgba_);
    }
    thumb_ = ui::pixbuf_from_rgba(rgba);
    if (thumb_area_)
        thumb_area_->queue_draw();
}

Gtk::Widget *ExportDialog::make_thumb(int w, int h) {
    auto *d = Gtk::manage(new Gtk::DrawingArea());
    thumb_area_ = d;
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
    if (alive_)
        *alive_ = false;
    poll_.disconnect();
    fit_idle_.disconnect();
    queue_timer_.disconnect();
    if (queue_win_) {
        delete queue_win_;
        queue_win_ = nullptr;
    }
    cancel_ = true;
    thumb_quit_ = true;
    ++thumb_gen_;
    if (thumb_thread_.joinable())
        thumb_thread_.join();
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


void ExportDialog::apply_settings_to_ui(const ExportSettings &s) {
    base_crf_ = s.crf;
    base_speed_ = s.speed;
    std::string fmt = "mp4";
    if (!s.video) {
        if (s.audio_codec == "flac")
            fmt = "flac";
        else if (s.audio_codec == "libmp3lame")
            fmt = "mp3";
        else if (s.audio_codec == "pcm_s16le")
            fmt = "wav";
        else if (s.audio_codec == "pcm_s24le")
            fmt = "wav24";
        else
            fmt = "opus";
    } else if (s.video_codec == "libsvtav1" || s.video_codec == "libaom-av1")
        fmt = "webm-av1";
    else if (s.video_codec == "libvpx-vp9")
        fmt = "webm-vp9";
    else if (s.video_codec == "prores_ks")
        fmt = s.profile == "hq" ? "prores-422hq" : s.profile == "4444" ? "prores-4444" : "prores-422";
    else if (s.video_codec == "dnxhd")
        fmt = s.profile == "dnxhr_hqx" ? "dnxhr-hqx" : "dnxhr-hq";
    else if (s.video_codec == "libx265" || s.video_codec.find("hevc") != std::string::npos)
        fmt = "hevc-10bit";
    else if (s.video_codec == "ffv1")
        fmt = "ffv1";
    else if (s.video_codec == "png")
        fmt = "png-sequence";
    else if (s.video_codec == "tiff")
        fmt = "tiff-sequence";
    else if (s.pix_fmt.find("422") != std::string::npos)
        fmt = "h264-422-10bit";
    else if (s.audio_codec == "flac")
        fmt = "mkv";
    else if (s.path.size() >= 4 && s.path.substr(s.path.size() - 4) == ".mov")
        fmt = "mov";
    if (!format_.set_active_id(fmt))
        format_.set_active(0);
    if (s.width > 0)
        size_.set_active_id(std::to_string(s.width) + "x" + std::to_string(s.height));
    else
        size_.set_active_id("0");
    if (size_.get_active_row_number() < 0)
        size_.set_active_id("0");
    if (s.fps_num > 0)
        fps_.set_active_id(std::to_string(s.fps_num));
    else
        fps_.set_active_id("0");
    if (fps_.get_active_row_number() < 0)
        fps_.set_active_id("0");
    quality_.set_active_id("0");
    speed_.set_active_id(s.speed == "fast" ? "medium" : s.speed);
    if (speed_.get_active_row_number() < 0)
        speed_.set_active_id("veryfast");
    audio_.set_active_id(std::to_string(s.audio_bitrate));
    if (audio_.get_active_row_number() < 0)
        audio_.set_active_id("192000");
    if (s.loudness_target != 0)
        loudness_.set_active_id(std::to_string(int(s.loudness_target)));
    else
        loudness_.set_active_id(s.loudnorm ? "-14" : "0");
    if (loudness_.get_active_row_number() < 0)
        loudness_.set_active_id(s.loudnorm ? "-14" : "0");
    look_.set_active_id(s.lut_from_project && s.lut.empty() ? "project" : "none");
    if (look_.get_active_row_number() < 0)
        look_.set_active_id("project");
    captions_.set_active_id(std::to_string(int(s.captions)));
    chapters_.set_active(s.chapters);
    update_estimate();
}

void ExportDialog::apply_preset(const std::string &id) {
    preset_ = id;
    user_preset_ = false;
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
    ExportSettings s = user_preset_ ? user_base_ : preset_settings(preset_);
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
    s.captions = CaptionExport(std::clamp(std::atoi(captions_.get_active_id().c_str()), 0, 3));
    s.chapters = chapters_.get_active();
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
    if (s.lut_from_project && !snapshot_.output_lut.empty()) {
        std::string lut_error;
        if (!lut_readable(snapshot_.output_lut, &lut_error))
            status_.set_text("The project output LUT cannot be read: " + snapshot_.output_lut +
                             (lut_error.empty() ? std::string() : " (" + lut_error + ")") +
                             ". Choose None, or put the .cube file back, before exporting.");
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
    if (s.lut_from_project && !snapshot_.output_lut.empty()) {
        std::string lut_error;
        if (!lut_readable(snapshot_.output_lut, &lut_error)) {
            status_.set_text("The project output LUT cannot be read: " + snapshot_.output_lut +
                             (lut_error.empty() ? std::string() : " (" + lut_error + ")") +
                             ". Choose None, or put the .cube file back, before exporting.");
            return;
        }
    }
    std::string probe_path = s.path;
    if (s.video && is_sequence_codec(s.video_codec)) {
        std::string pat = sequence_pattern(s.path);
        std::string raw;
        for (std::size_t i = 0; i < pat.size(); ++i) {
            if (pat[i] == '%' && i + 1 < pat.size() && pat[i + 1] == '%') {
                raw += '%';
                ++i;
            } else {
                raw += pat[i];
            }
        }
        const auto pos = raw.find("%06d");
        if (pos != std::string::npos)
            raw.replace(pos, 4, "000001");
        probe_path = raw;
    }
    auto media_conflict = [&](const std::string &target) -> std::string {
        auto same = [&](const std::string &media) {
            if (media.empty() || is_sequence_path(media))
                return false;
            struct stat sa {}, sb {};
            if (::stat(media.c_str(), &sa) == 0 && ::stat(target.c_str(), &sb) == 0 && sa.st_dev == sb.st_dev &&
                sa.st_ino == sb.st_ino)
                return true;
            gchar *ca = g_canonicalize_filename(media.c_str(), nullptr);
            gchar *cb = g_canonicalize_filename(target.c_str(), nullptr);
            const bool eq = ca && cb && strcmp(ca, cb) == 0;
            g_free(ca);
            g_free(cb);
            return eq;
        };
        for (const auto &m : snapshot_.media)
            if (same(m.path))
                return m.path;
        auto scan = [&](const std::vector<Track> &trs) -> std::string {
            for (const Track &t : trs)
                for (const Clip &c : t.clips)
                    if (same(c.path))
                        return c.path;
            return {};
        };
        if (std::string h = scan(snapshot_.tracks); !h.empty())
            return h;
        for (const Sequence &sq : snapshot_.sequences)
            if (std::string h = scan(sq.tracks); !h.empty())
                return h;
        return {};
    };
    if (std::string hit = media_conflict(s.path); !hit.empty() ||
                                                 (!(hit = media_conflict(probe_path)).empty())) {
        status_.set_text("This would overwrite source media used by the project: " + Glib::path_get_basename(hit));
        return;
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
        save_last_export(settings(), preset_);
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

void ExportDialog::rebuild_user_presets() {
    for (auto *w : user_presets_.get_children())
        user_presets_.remove(*w);
    for (const auto &p : load_user_presets()) {
        auto *row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
        auto *b = Gtk::manage(new Gtk::Button(p.name));
        b->set_tooltip_text("Use this saved preset");
        const UserExportPreset copy = p;
        b->signal_clicked().connect([this, copy] {
            for (auto &[k, ev] : preset_cards_)
                ev->get_style_context()->remove_class("sel");
            preset_ = copy.id;
            user_preset_ = true;
            user_base_ = copy.settings;
            apply_settings_to_ui(copy.settings);
        });
        auto *del = Gtk::manage(new Gtk::Button("Delete"));
        del->get_style_context()->add_class("flat");
        const std::string id = p.id;
        del->signal_clicked().connect([this, id] {
            delete_user_preset(id);
            rebuild_user_presets();
        });
        row->pack_start(*b, Gtk::PACK_EXPAND_WIDGET);
        row->pack_start(*del, Gtk::PACK_SHRINK);
        user_presets_.pack_start(*row, Gtk::PACK_SHRINK);
    }
    user_presets_.show_all();
}

void ExportDialog::add_to_queue() {
    ExportSettings s = settings();
    if (s.path.empty() || name_.get_text().empty()) {
        status_.set_text("Type a file name.");
        return;
    }
    app_export_queue().add(snapshot_, s, Glib::path_get_basename(s.path));
    app_export_queue().start();
    save_last_export(s, preset_);
    status_.set_text("Added to the export queue.");
    show_queue();
}

void ExportDialog::show_queue() {
    if (queue_win_) {
        queue_win_->present();
        return;
    }
    queue_win_ = new Gtk::Window();
    queue_win_->set_title("Export Queue");
    queue_win_->set_transient_for(*this);
    queue_win_->set_default_size(420, 280);
    auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 6));
    box->set_border_width(12);
    auto *list = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4));
    auto refresh = [list] {
        for (auto *w : list->get_children())
            list->remove(*w);
        for (const auto &j : app_export_queue().snapshot()) {
            auto *row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
            std::string st = j.status == JobStatus::Queued     ? "Queued"
                             : j.status == JobStatus::Running  ? "Running"
                             : j.status == JobStatus::Done     ? "Done"
                             : j.status == JobStatus::Failed   ? "Failed"
                                                               : "Cancelled";
            char buf[64];
            std::snprintf(buf, sizeof buf, "  %.0f%%", j.progress * 100);
            auto *lab = Gtk::manage(new Gtk::Label(j.name + "  ·  " + st + buf));
            lab->set_xalign(0);
            lab->set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
            row->pack_start(*lab, Gtk::PACK_EXPAND_WIDGET);
            const int id = j.id;
            auto *up = Gtk::manage(new Gtk::Button("Up"));
            up->signal_clicked().connect([id] { app_export_queue().move(id, -1); });
            auto *dn = Gtk::manage(new Gtk::Button("Down"));
            dn->signal_clicked().connect([id] { app_export_queue().move(id, 1); });
            auto *rm = Gtk::manage(new Gtk::Button(j.status == JobStatus::Running ? "Cancel" : "Remove"));
            rm->signal_clicked().connect([id, running = j.status == JobStatus::Running] {
                if (running)
                    app_export_queue().cancel(id);
                else
                    app_export_queue().remove(id);
            });
            row->pack_end(*rm, Gtk::PACK_SHRINK);
            row->pack_end(*dn, Gtk::PACK_SHRINK);
            row->pack_end(*up, Gtk::PACK_SHRINK);
            list->pack_start(*row, Gtk::PACK_SHRINK);
        }
        list->show_all();
    };
    refresh();
    auto *sc = Gtk::manage(new Gtk::ScrolledWindow());
    sc->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    sc->add(*list);
    box->pack_start(*sc, Gtk::PACK_EXPAND_WIDGET);
    auto *close = Gtk::manage(new Gtk::Button("Close"));
    close->signal_clicked().connect([this] {
        if (queue_win_)
            queue_win_->hide();
    });
    box->pack_start(*close, Gtk::PACK_SHRINK);
    queue_win_->add(*box);
    queue_win_->signal_hide().connect([this] {
        Gtk::Window *win = queue_win_;
        queue_win_ = nullptr;
        queue_timer_.disconnect();
        if (!win)
            return;
        auto alive = alive_;
        Glib::signal_idle().connect_once([alive, win] {
            // Delete after hide returns so the hide handler is not running
            // on a freed window. If the dialog is already gone, still free it.
            (void)alive;
            delete win;
        });
    });
    queue_timer_.disconnect();
    auto queue_alive = alive_;
    queue_timer_ = Glib::signal_timeout().connect(
        [this, queue_alive, refresh] {
            if (!queue_alive || !*queue_alive)
                return false;
            if (!queue_win_ || !queue_win_->get_visible())
                return false;
            refresh();
            return true;
        },
        250);
    queue_win_->show_all();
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
