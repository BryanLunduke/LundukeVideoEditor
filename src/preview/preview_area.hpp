// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The preview picture: a Gtk::GLArea that shows RGBA frames as a texture,
// letterboxed. Same approach as Lunduke Video (GtkGLArea + libepoxy).
// Round 2: PBO uploads, Before/After split, zebras and false colour in
// shaders, with a CPU fallback when the GL program will not compile.
// Round 5B: YUV/NV12 PBO uploads, a direct NV12 shader, and a sampler3D
// colour-grade LUT for live preview.

#include "../engine/av.hpp"
#include "../engine/grade.hpp"

#include <gtkmm.h>

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <string>

class PreviewArea : public Gtk::GLArea {
public:
    PreviewArea();
    ~PreviewArea() override;

    // Takes the frame; it is uploaded at the next draw.
    void show_frame(lve::FramePtr frame);
    void show_compare(lve::FramePtr after, lve::FramePtr before, double split);
    void set_overlay(const std::string &mode, double zebra_ire, int zebra_phase);
    // Live colour grade / LUT. Null turns the 3D LUT off.
    void set_lut(std::shared_ptr<const lve::Lut3D> lut);
    bool shaders_ok() const { return shaders_ok_; }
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
    void upload(unsigned tex, int &tw, int &th, const AVFrame *f, int pbo_index);
    void upload_yuv(const AVFrame *f);
    void upload_lut();
    void bind_lut(unsigned prog);
    unsigned program_ = 0, yuv_program_ = 0, nv12_program_ = 0, vao_ = 0, vbo_ = 0, tex_ = 0, tex_before_ = 0;
    unsigned tex_y_ = 0, tex_u_ = 0, tex_v_ = 0, tex_uv_ = 0, tex_lut_ = 0;
    bool yuv_ = false;
    bool nv12_ = false;
    int yuv_w_ = 0, yuv_h_ = 0;
    unsigned pbo_[2] = {0, 0};
    unsigned pbo_yuv_[2] = {0, 0};
    int pbo_i_ = 0;
    int tex_w_ = 0, tex_h_ = 0;
    int before_w_ = 0, before_h_ = 0;
    lve::FramePtr pending_;
    lve::FramePtr pending_before_;
    bool compare_ = false;
    double split_ = 0.5;
    std::string overlay_ = "off";
    double zebra_ire_ = 95;
    int zebra_phase_ = 0;
    bool shaders_ok_ = false;
    bool pbo_ok_ = false;
    long displayed_ = 0;
    std::deque<std::chrono::steady_clock::time_point> recent_;
    std::string renderer_;
    std::shared_ptr<const lve::Lut3D> lut_;
    std::shared_ptr<const lve::Lut3D> lut_uploaded_;
    int lut_size_ = 0;
};
