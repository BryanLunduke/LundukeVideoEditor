// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The preview picture: a Gtk::GLArea that shows RGBA frames as a texture,
// letterboxed. Same approach as Lunduke Video (GtkGLArea + libepoxy).

#include "../engine/av.hpp"

#include <gtkmm.h>

#include <chrono>
#include <deque>
#include <functional>

class PreviewArea : public Gtk::GLArea {
public:
    PreviewArea();
    ~PreviewArea() override;

    // Takes the frame; it is uploaded at the next draw.
    void show_frame(lve::FramePtr frame);
    double displayed_fps() const;
    long displayed() const { return displayed_; }
    // Called after a frame has been drawn (GUI thread).
    std::function<void()> on_drawn;
    std::string gl_renderer() const { return renderer_; }

protected:
    void on_realize() override;
    void on_unrealize() override;
    bool on_render(const Glib::RefPtr<Gdk::GLContext> &context) override;

private:
    unsigned program_ = 0, vao_ = 0, vbo_ = 0, tex_ = 0;
    int tex_w_ = 0, tex_h_ = 0;
    lve::FramePtr pending_;
    long displayed_ = 0;
    std::deque<std::chrono::steady_clock::time_point> recent_;
    std::string renderer_;
};
