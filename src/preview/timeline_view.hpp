// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A plain timeline drawing for the spike: one row per track, clips as
// blocks, linked clips marked, the playhead in red. Click or drag to scrub.

#include "../engine/timeline.hpp"

#include <gtkmm.h>

#include <functional>
#include <mutex>

class TimelineView : public Gtk::DrawingArea {
public:
    TimelineView(const lve::Project &project, std::mutex &project_mutex);
    void set_playhead(lve::Micros t);
    std::function<void(lve::Micros)> on_scrub;

protected:
    bool on_draw(const Cairo::RefPtr<Cairo::Context> &cr) override;
    bool on_button_press_event(GdkEventButton *event) override;
    bool on_motion_notify_event(GdkEventMotion *event) override;
    bool on_button_release_event(GdkEventButton *event) override;

private:
    lve::Micros time_at(double x) const;
    double x_at(lve::Micros t) const;

    const lve::Project &project_;
    std::mutex &project_mutex_;
    lve::Micros playhead_ = 0;
    lve::Micros duration_ = 1;
    bool dragging_ = false;
    static constexpr int kHeader = 92;
    static constexpr int kRuler = 22;
    static constexpr int kRow = 34;
};
