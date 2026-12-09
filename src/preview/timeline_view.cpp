// SPDX-License-Identifier: GPL-3.0-or-later

#include "timeline_view.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

using lve::Micros;

TimelineView::TimelineView(const lve::Project &project, std::mutex &project_mutex)
    : project_(project), project_mutex_(project_mutex) {
    add_events(Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK | Gdk::POINTER_MOTION_MASK);
    set_size_request(-1, kRuler + 6 * kRow + 8);
}

void TimelineView::set_playhead(Micros t) {
    if (t == playhead_)
        return;
    playhead_ = t;
    queue_draw();
}

double TimelineView::x_at(Micros t) const {
    const double w = std::max(1, get_allocated_width() - kHeader - 8);
    return kHeader + w * double(t) / double(std::max<Micros>(1, duration_));
}

Micros TimelineView::time_at(double x) const {
    const double w = std::max(1, get_allocated_width() - kHeader - 8);
    const double f = std::clamp((x - kHeader) / w, 0.0, 1.0);
    return Micros(f * double(duration_));
}

bool TimelineView::on_draw(const Cairo::RefPtr<Cairo::Context> &cr) {
    std::lock_guard<std::mutex> lock(project_mutex_);
    duration_ = std::max<Micros>(1, project_.duration());
    const int width = get_allocated_width();
    const int height = get_allocated_height();

    cr->set_source_rgb(0.17, 0.18, 0.20);
    cr->paint();

    // Ruler.
    cr->set_source_rgb(0.24, 0.25, 0.28);
    cr->rectangle(0, 0, width, kRuler);
    cr->fill();
    cr->select_font_face("Sans", Cairo::FONT_SLANT_NORMAL, Cairo::FONT_WEIGHT_NORMAL);
    cr->set_font_size(10);
    for (Micros s = 0; s <= duration_; s += lve::kSecond) {
        const double x = x_at(s);
        const bool major = (s / lve::kSecond) % 5 == 0;
        cr->set_source_rgba(1, 1, 1, major ? 0.7 : 0.3);
        cr->move_to(x + 0.5, major ? 8 : 14);
        cr->line_to(x + 0.5, kRuler);
        cr->stroke();
        if (major) {
            char buf[16];
            std::snprintf(buf, sizeof buf, "0:%02lld", static_cast<long long>(s / lve::kSecond));
            cr->move_to(x + 3, 11);
            cr->show_text(buf);
        }
    }

    // Picture tracks top-down (top layer first), then audio.
    std::vector<const lve::Track *> order;
    for (auto it = project_.tracks.rbegin(); it != project_.tracks.rend(); ++it)
        if (it->kind != lve::TrackKind::Audio)
            order.push_back(&*it);
    for (const auto &t : project_.tracks)
        if (t.kind == lve::TrackKind::Audio)
            order.push_back(&t);

    int y = kRuler + 2;
    for (const lve::Track *t : order) {
        double r, g, b;
        switch (t->kind) {
        case lve::TrackKind::Video: r = 0.24, g = 0.49, b = 0.79; break;
        case lve::TrackKind::Overlay: r = 0.85, g = 0.60, b = 0.15; break;
        default: r = 0.30, g = 0.62, b = 0.32; break;
        }
        // Header.
        cr->set_source_rgb(0.21, 0.22, 0.25);
        cr->rectangle(0, y, kHeader - 2, kRow - 2);
        cr->fill();
        cr->set_source_rgb(r, g, b);
        cr->rectangle(0, y, 4, kRow - 2);
        cr->fill();
        cr->set_source_rgb(0.92, 0.92, 0.92);
        cr->set_font_size(11);
        cr->move_to(10, y + 14);
        cr->show_text(t->name.substr(0, t->name.find(' ')));
        cr->set_font_size(9);
        cr->set_source_rgba(1, 1, 1, 0.6);
        cr->move_to(10, y + 26);
        if (t->kind == lve::TrackKind::Audio) {
            char buf[32];
            std::snprintf(buf, sizeof buf, "vol %d%%", int(t->volume * 100 + 0.5));
            cr->show_text(buf);
        } else {
            const auto rest = t->name.find(' ');
            cr->show_text(rest == std::string::npos ? "" : t->name.substr(rest + 1));
        }

        for (const auto &c : t->clips) {
            const double x0 = x_at(c.start), x1 = x_at(c.end());
            cr->set_source_rgb(r * 0.75, g * 0.75, b * 0.75);
            cr->rectangle(x0 + 1, y + 1, std::max(2.0, x1 - x0 - 2), kRow - 4);
            cr->fill_preserve();
            cr->set_source_rgb(r, g, b);
            cr->set_line_width(1);
            cr->stroke();
            if (t->kind == lve::TrackKind::Audio) {
                // A fake waveform band, so audio reads as audio.
                cr->set_source_rgba(1, 1, 1, 0.25);
                for (double x = x0 + 3; x < x1 - 3; x += 3) {
                    const double a = 4 + 6 * (0.5 + 0.5 * std::sin(x * 0.37) * std::sin(x * 0.051));
                    cr->rectangle(x, y + kRow / 2.0 - a, 1.5, 2 * a);
                }
                cr->fill();
            }
            cr->save();
            cr->rectangle(x0 + 2, y, std::max(0.0, x1 - x0 - 4), kRow);
            cr->clip();
            cr->set_source_rgb(1, 1, 1);
            cr->set_font_size(10);
            cr->move_to(x0 + 5, y + 13);
            std::string label = c.name;
            if (c.link)
                label += "  \u221e";  // linked marker
            cr->show_text(label);
            cr->restore();
        }
        y += kRow;
    }

    // Playhead.
    const double px = x_at(playhead_);
    cr->set_source_rgb(0.90, 0.22, 0.21);
    cr->set_line_width(2);
    cr->move_to(px, 0);
    cr->line_to(px, height);
    cr->stroke();
    cr->move_to(px - 6, 0);
    cr->line_to(px + 6, 0);
    cr->line_to(px, 9);
    cr->close_path();
    cr->fill();
    return true;
}

bool TimelineView::on_button_press_event(GdkEventButton *event) {
    if (event->button != 1 || event->x < kHeader)
        return false;
    dragging_ = true;
    if (on_scrub)
        on_scrub(time_at(event->x));
    return true;
}

bool TimelineView::on_motion_notify_event(GdkEventMotion *event) {
    if (!dragging_)
        return false;
    if (on_scrub)
        on_scrub(time_at(event->x));
    return true;
}

bool TimelineView::on_button_release_event(GdkEventButton *) {
    dragging_ = false;
    return true;
}
