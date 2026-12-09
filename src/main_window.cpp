// SPDX-License-Identifier: GPL-3.0-or-later

#include "main_window.hpp"

#include "engine/samples.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>

#ifndef LVE_VERSION
#define LVE_VERSION "0.1.0"
#endif

using Clock = std::chrono::steady_clock;

namespace {

void placeholder(Gtk::Frame &frame, Gtk::Label &label, const char *title, const char *text) {
    frame.set_label(title);
    frame.set_shadow_type(Gtk::SHADOW_IN);
    label.set_text(text);
    label.set_line_wrap(true);
    label.set_justify(Gtk::JUSTIFY_CENTER);
    label.get_style_context()->add_class("dim-label");
    frame.add(label);
}

long rss_kb(const char *key) {
    std::ifstream in("/proc/self/status");
    std::string line;
    const std::size_t n = std::strlen(key);
    while (std::getline(in, line))
        if (line.compare(0, n, key) == 0)
            return std::atol(line.c_str() + n + 1);
    return 0;
}

std::string timecode(lve::Micros t) {
    char buf[32];
    const long long cs = t / 10000;
    std::snprintf(buf, sizeof buf, "%02lld:%02lld:%02lld.%02lld", cs / 360000, (cs / 6000) % 60, (cs / 100) % 60,
                  cs % 100);
    return buf;
}

double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

struct Summary {
    double median = 0, p95 = 0, max = 0;
};
Summary summarize(std::vector<double> v) {
    Summary s;
    if (v.empty())
        return s;
    std::sort(v.begin(), v.end());
    s.median = v[v.size() / 2];
    s.p95 = v[std::min(v.size() - 1, std::size_t(v.size() * 0.95))];
    s.max = v.back();
    return s;
}

}  // namespace

MainWindow::MainWindow(SpikeOptions spike) : spike_(std::move(spike)) {
    set_title("Lunduke Video Editor");
    set_default_size(1280, 800);

    add_action("quit", [this] { hide(); });
    add_action("about", [this] { show_about(); });
    build_menu();

    if (spike_.dir.empty())
        build_skeleton();
    else
        build_spike();

    media_frame_.set_size_request(240, -1);
    inspector_frame_.set_size_request(260, -1);

    top_right_.pack1(preview_frame_, true, false);
    top_right_.pack2(inspector_frame_, false, false);
    top_left_.pack1(media_frame_, false, false);
    top_left_.pack2(top_right_, true, false);
    vertical_.pack1(top_left_, true, false);
    vertical_.pack2(timeline_frame_, false, false);

    root_.pack_start(menubar_, Gtk::PACK_SHRINK);
    root_.pack_start(vertical_, Gtk::PACK_EXPAND_WIDGET);
    root_.pack_start(status_, Gtk::PACK_SHRINK);
    add(root_);
    show_all_children();
}

MainWindow::~MainWindow() {
    engine_.reset();  // stop the worker before the project goes away
    if (bench_file_)
        std::fclose(bench_file_);
}

void MainWindow::build_skeleton() {
    placeholder(media_frame_, media_label_, "Media", "Imported video, audio and images.");
    placeholder(preview_frame_, preview_label_, "Preview", "Live preview of the timeline.");
    placeholder(inspector_frame_, inspector_label_, "Inspector", "Clip, Text and Effects.");
    placeholder(timeline_frame_, timeline_label_, "Timeline", "Video, overlay and audio tracks.");
    timeline_frame_.set_size_request(-1, 220);
    status_.push("Lunduke Video Editor " LVE_VERSION ": nothing to edit yet.");
}

void MainWindow::build_spike() {
    set_title("Lunduke Video Editor - Engine spike (sample project)");
    set_default_size(1500, 920);
    project_ = lve::sample_project(spike_.dir, 30.0);
    for (const auto &t : project_.tracks) {
        for (const auto &c : t.clips) {
            if (c.kind == lve::ClipKind::Media && !c.fit)
                pip_clip_ = c.id;
            if (c.kind == lve::ClipKind::Text && !title_clip_)
                title_clip_ = c.id;
        }
        if (t.kind == lve::TrackKind::Audio)
            music_track_ = t.id;  // the last audio track is the music
    }

    // Media bin: what the project uses.
    media_frame_.set_label("Media");
    media_frame_.set_shadow_type(Gtk::SHADOW_IN);
    for (const auto &t : project_.tracks) {
        for (const auto &c : t.clips) {
            const char *kind = c.kind == lve::ClipKind::Text    ? "Text"
                               : c.kind == lve::ClipKind::Image ? "Image"
                               : t.kind == lve::TrackKind::Audio ? "Audio"
                                                                 : "Video";
            char buf[160];
            std::snprintf(buf, sizeof buf, "<b>%s</b>\n<small>%s · %s · %.1f s</small>",
                          Glib::Markup::escape_text(c.name).c_str(), kind, t.name.substr(0, 2).c_str(),
                          c.duration() / 1e6);
            auto l = Gtk::manage(new Gtk::Label());
            l->set_markup(buf);
            l->set_xalign(0);
            l->set_margin_start(6);
            l->set_margin_top(3);
            l->set_margin_bottom(3);
            media_list_.append(*l);
        }
    }
    media_scroll_.add(media_list_);
    media_scroll_.set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    media_frame_.add(media_scroll_);

    // Preview + transport.
    area_ = std::make_unique<PreviewArea>();
    area_->on_drawn = [this] { on_drawn(); };
    preview_frame_.set_label("Preview");
    preview_frame_.set_shadow_type(Gtk::SHADOW_IN);
    start_button_.set_image_from_icon_name("media-skip-backward", Gtk::ICON_SIZE_BUTTON);
    play_button_.set_image_from_icon_name("media-playback-start", Gtk::ICON_SIZE_BUTTON);
    start_button_.signal_clicked().connect([this] { seek(0); });
    play_button_.signal_clicked().connect([this] { toggle_play(); });
    time_label_.set_markup("<tt><b>00:00:00.00</b></tt>");
    quality_combo_.append("full", "Preview: Full");
    quality_combo_.append("half", "Preview: Half");
    quality_combo_.set_active_id(spike_.quality == "full" ? "full" : "half");
    proxy_check_.set_active(spike_.proxies);
    quality_combo_.signal_changed().connect([this] { set_quality_from_ui(); });
    proxy_check_.signal_toggled().connect([this] { set_quality_from_ui(); });
    transport_.set_margin_top(4);
    transport_.set_margin_bottom(4);
    transport_.set_margin_start(6);
    transport_.set_margin_end(6);
    transport_.pack_start(time_label_, Gtk::PACK_SHRINK, 8);
    transport_.pack_start(start_button_, Gtk::PACK_SHRINK);
    transport_.pack_start(play_button_, Gtk::PACK_SHRINK);
    transport_.pack_end(proxy_check_, Gtk::PACK_SHRINK);
    transport_.pack_end(quality_combo_, Gtk::PACK_SHRINK);
    preview_box_.pack_start(*area_, Gtk::PACK_EXPAND_WIDGET);
    preview_box_.pack_start(transport_, Gtk::PACK_SHRINK);
    preview_frame_.add(preview_box_);

    // Inspector: a few live controls.
    inspector_frame_.set_label("Inspector");
    inspector_frame_.set_shadow_type(Gtk::SHADOW_IN);
    inspector_box_.set_margin_start(8);
    inspector_box_.set_margin_end(8);
    inspector_box_.set_margin_top(6);
    auto heading = [this](const char *text) {
        auto l = Gtk::manage(new Gtk::Label());
        l->set_markup(std::string("<b>") + text + "</b>");
        l->set_xalign(0);
        inspector_box_.pack_start(*l, Gtk::PACK_SHRINK);
    };
    heading("Picture-in-picture (V2)");
    pip_opacity_.set_range(0, 100);
    pip_opacity_.set_value(100);
    pip_opacity_.set_digits(0);
    pip_opacity_.set_value_pos(Gtk::POS_RIGHT);
    auto lo = Gtk::manage(new Gtk::Label("Opacity"));
    lo->set_xalign(0);
    inspector_box_.pack_start(*lo, Gtk::PACK_SHRINK);
    inspector_box_.pack_start(pip_opacity_, Gtk::PACK_SHRINK);
    pip_opacity_.signal_value_changed().connect([this] {
        {
            std::lock_guard<std::mutex> lock(project_mutex_);
            project_.clip(pip_clip_)->xf.opacity = pip_opacity_.get_value() / 100.0;
            project_.touch();
        }
        edit_time_ = Clock::now();
        edit_pending_ = true;
        engine_->refresh();
    });
    heading("Title (T2)");
    {
        std::lock_guard<std::mutex> lock(project_mutex_);
        title_entry_.set_text(project_.clip(title_clip_)->text.text);
    }
    inspector_box_.pack_start(title_entry_, Gtk::PACK_SHRINK);
    title_entry_.signal_changed().connect([this] {
        {
            std::lock_guard<std::mutex> lock(project_mutex_);
            project_.clip(title_clip_)->text.text = title_entry_.get_text();
            project_.touch();
        }
        edit_time_ = Clock::now();
        edit_pending_ = true;
        engine_->refresh();
        timeline_->queue_draw();
    });
    heading("Music (A2)");
    music_volume_.set_range(0, 100);
    music_volume_.set_digits(0);
    music_volume_.set_value_pos(Gtk::POS_RIGHT);
    music_volume_.set_value(project_.track(music_track_)->volume * 100);
    auto lv = Gtk::manage(new Gtk::Label("Track volume (export mix)"));
    lv->set_xalign(0);
    inspector_box_.pack_start(*lv, Gtk::PACK_SHRINK);
    inspector_box_.pack_start(music_volume_, Gtk::PACK_SHRINK);
    music_volume_.signal_value_changed().connect([this] {
        std::lock_guard<std::mutex> lock(project_mutex_);
        project_.track(music_track_)->volume = music_volume_.get_value() / 100.0;
        timeline_->queue_draw();
    });
    heading("Engine");
    stats_label_.set_xalign(0);
    stats_label_.set_yalign(0);
    stats_label_.set_line_wrap(true);
    stats_label_.set_selectable(true);
    inspector_box_.pack_start(stats_label_, Gtk::PACK_SHRINK);
    inspector_frame_.add(inspector_box_);

    // Timeline.
    timeline_ = std::make_unique<TimelineView>(project_, project_mutex_);
    timeline_->on_scrub = [this](lve::Micros t) { seek(t); };
    timeline_frame_.set_label("Timeline");
    timeline_frame_.set_shadow_type(Gtk::SHADOW_IN);
    timeline_frame_.add(*timeline_);

    // Engine.
    engine_ = std::make_unique<lve::PreviewEngine>(project_, project_mutex_);
    engine_->set_notify([this] { frame_ready_.emit(); });
    frame_ready_.connect([this] { on_frame_ready(); });
    set_quality_from_ui();
    seek(lve::Micros(spike_.start * lve::kSecond));
    if (spike_.play)
        Glib::signal_timeout().connect_once([this] { toggle_play(); }, 500);
    Glib::signal_timeout().connect([this] { return update_stats(); }, 250);

    if (!spike_.bench_out.empty()) {
        bench_file_ = std::fopen(spike_.bench_out.c_str(), "w");
        Glib::signal_timeout().connect_once(
            [this] {
                bench_phase_ = 0;
                bench_tick_ = 0;
                Glib::signal_timeout().connect(
                    [this] {
                        bench_step();
                        return bench_phase_ >= 0;
                    },
                    100);
            },
            1500);
    }
}

void MainWindow::set_quality_from_ui() {
    if (!engine_)
        return;
    const bool full = quality_combo_.get_active_id() == "full";
    engine_->set_quality(full ? 1.0 : 0.5, proxy_check_.get_active());
}

void MainWindow::toggle_play() {
    if (engine_->playing()) {
        engine_->pause();
        play_button_.set_image_from_icon_name("media-playback-start", Gtk::ICON_SIZE_BUTTON);
    } else {
        engine_->play();
        play_button_.set_image_from_icon_name("media-playback-pause", Gtk::ICON_SIZE_BUTTON);
    }
}

void MainWindow::seek(lve::Micros t) {
    shown_seek_time_ = Clock::now();
    engine_->seek(t);
}

void MainWindow::on_frame_ready() {
    lve::PreviewFrame f = engine_->take();
    if (!f.frame)
        return;
    if (f.seek_id) {
        shown_seek_id_ = f.seek_id;
        shown_seek_time_ = f.seek_requested;
    } else {
        shown_seek_id_ = 0;
    }
    time_label_.set_markup("<tt><b>" + timecode(f.time) + "</b> / " + timecode(project_.duration()) + "</tt>");
    timeline_->set_playhead(f.time);
    area_->show_frame(std::move(f.frame));
}

void MainWindow::on_drawn() {
    if (shown_seek_id_) {
        last_screen_seek_ms_ = ms_since(shown_seek_time_);
        if (bench_phase_ >= 0 && bench_phase_ >= 5 && bench_phase_ <= 7)
            bench_samples_.push_back(last_screen_seek_ms_);
        shown_seek_id_ = 0;
    }
    if (edit_pending_) {
        last_edit_ms_ = ms_since(edit_time_);
        edit_pending_ = false;
        if (bench_phase_ == 8)
            bench_samples_.push_back(last_edit_ms_);
    }
}

bool MainWindow::update_stats() {
    const lve::PreviewStats s = engine_->stats();
    char buf[640];
    std::snprintf(buf, sizeof buf,
                  "<small>Preview: %s%s\nShown: %.0f fps   Rendered: %.0f fps\nSkipped while playing: %ld\n"
                  "Last frame: %.1f ms\nScrub to screen: %.0f ms\nEdit to screen: %.0f ms\nRSS: %.0f MB (peak %.0f)\n"
                  "GL: %s\nAudio out: none in the spike</small>",
                  quality_combo_.get_active_id() == "full" ? "Full 1920x1080" : "Half 960x540",
                  proxy_check_.get_active() ? " + proxies" : "", area_->displayed_fps(), s.render_fps, s.skipped,
                  s.last_render_ms, last_screen_seek_ms_, last_edit_ms_, rss_kb("VmRSS:") / 1024.0,
                  rss_kb("VmHWM:") / 1024.0, Glib::Markup::escape_text(area_->gl_renderer()).c_str());
    stats_label_.set_markup(buf);
    status_.pop();
    status_.push("Engine spike · FFmpeg filter graph preview · same graph as export · " +
                 std::string(engine_->playing() ? "playing" : "paused"));
    return true;
}

void MainWindow::bench_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::fputs(buf, stdout);
    std::fflush(stdout);
    if (bench_file_) {
        std::fputs(buf, bench_file_);
        std::fflush(bench_file_);
    }
}

// The scripted GUI bench. Phases run on a 100 ms tick:
//   0-2  play in real time for 8 s: Full, Half, Half + proxies
//   3-4  play uncapped (as fast as it can) for 6 s: Full, Half
//   5-7  25 random scrubs, 400 ms apart: Full, Half, Half + proxies
//   8    10 PiP opacity edits, 400 ms apart, Half
void MainWindow::bench_step() {
    struct Phase {
        const char *name;
        bool full, proxies, play, uncapped;
        int ticks;  // 100 ms each
    };
    static const Phase phases[] = {
        {"play Full (real time)", true, false, true, false, 90},
        {"play Half (real time)", false, false, true, false, 90},
        {"play Half + proxies (real time)", false, true, true, false, 90},
        {"play Full (uncapped)", true, false, true, true, 70},
        {"play Half (uncapped)", false, false, true, true, 70},
        {"scrub Full", true, false, false, false, 104},
        {"scrub Half", false, false, false, false, 104},
        {"scrub Half + proxies", false, true, false, false, 104},
        {"edit PiP opacity, Half", false, false, false, false, 44},
    };
    constexpr int n = int(sizeof phases / sizeof phases[0]);
    if (bench_phase_ >= n) {
        bench_log("memory: peak RSS %.0f MB, RSS now %.0f MB\n", rss_kb("VmHWM:") / 1024.0, rss_kb("VmRSS:") / 1024.0);
        bench_log("gl: %s\n", area_->gl_renderer().c_str());
        bench_phase_ = -1;
        Glib::signal_idle().connect_once([this] { hide(); });
        return;
    }
    const Phase &p = phases[bench_phase_];
    static std::mt19937 rng(7);
    if (bench_tick_ == 0) {
        quality_combo_.set_active_id(p.full ? "full" : "half");
        proxy_check_.set_active(p.proxies);
        engine_->set_uncapped(p.uncapped);
        if (p.play && !engine_->playing())
            toggle_play();
        if (!p.play && engine_->playing())
            toggle_play();
        bench_samples_.clear();
    }
    // Measure after a 1 s warm-up (graph and decoder setup).
    if (bench_tick_ == 10) {
        bench_t0_ = Clock::now();
        bench_displayed0_ = area_->displayed();
        const auto s = engine_->stats();
        bench_rendered0_ = s.rendered;
        bench_skipped0_ = s.skipped;
    }
    if (!p.play && bench_tick_ >= 10 && (bench_tick_ - 10) % 4 == 0 && bench_tick_ < p.ticks - 2) {
        if (bench_phase_ == 8) {
            pip_opacity_.set_value(40 + 6 * ((bench_tick_ - 10) / 4));
        } else {
            std::uniform_real_distribution<double> pos(0, 29.5);
            seek(lve::Micros(pos(rng) * lve::kSecond));
        }
    }
    ++bench_tick_;
    if (bench_tick_ >= p.ticks) {
        const double secs = ms_since(bench_t0_) / 1000.0;
        const auto s = engine_->stats();
        if (p.play) {
            bench_log("%-34s shown %5.1f fps, rendered %5.1f fps, skipped %ld frames in %.1f s\n", p.name,
                      (area_->displayed() - bench_displayed0_) / secs, (s.rendered - bench_rendered0_) / secs,
                      s.skipped - bench_skipped0_, secs);
        } else {
            const Summary q = summarize(bench_samples_);
            bench_log("%-34s %zu samples, request to screen: median %.0f ms, p95 %.0f ms, max %.0f ms\n", p.name,
                      bench_samples_.size(), q.median, q.p95, q.max);
        }
        if (engine_->playing())
            toggle_play();
        engine_->set_uncapped(false);
        ++bench_phase_;
        bench_tick_ = 0;
    }
}

void MainWindow::build_menu() {
    auto file = Gtk::manage(new Gtk::MenuItem("_File", true));
    auto file_menu = Gtk::manage(new Gtk::Menu());
    auto quit = Gtk::manage(new Gtk::MenuItem("_Quit", true));
    gtk_actionable_set_action_name(GTK_ACTIONABLE(quit->gobj()), "win.quit");
    file_menu->append(*quit);
    file->set_submenu(*file_menu);

    auto help = Gtk::manage(new Gtk::MenuItem("_Help", true));
    auto help_menu = Gtk::manage(new Gtk::Menu());
    auto about = Gtk::manage(new Gtk::MenuItem("_About", true));
    gtk_actionable_set_action_name(GTK_ACTIONABLE(about->gobj()), "win.about");
    help_menu->append(*about);
    help->set_submenu(*help_menu);

    menubar_.append(*file);
    menubar_.append(*help);
}

void MainWindow::show_about() {
    Gtk::AboutDialog dialog;
    dialog.set_transient_for(*this);
    dialog.set_program_name("Lunduke Video Editor");
    dialog.set_version(LVE_VERSION);
    dialog.set_comments("A simple, fast video editor for LCOS.");
    dialog.set_copyright("Copyright \u00a9 2026 Bryan Lunduke");
    dialog.set_license_type(Gtk::LICENSE_GPL_3_0);
    dialog.set_logo_icon_name("org.lunduke.LundukeVideoEditor");
    dialog.set_website("https://github.com/BryanLunduke/LundukeVideoEditor");
    dialog.run();
}
