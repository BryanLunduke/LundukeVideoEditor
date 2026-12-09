// SPDX-License-Identifier: GPL-3.0-or-later

#include "preview_area.hpp"

#include <epoxy/gl.h>

#include <cstdio>

namespace {

const char *kVertex = R"(#version 150
in vec2 pos;
in vec2 uv;
out vec2 v_uv;
void main() { v_uv = uv; gl_Position = vec4(pos, 0.0, 1.0); }
)";

const char *kFragment = R"(#version 150
in vec2 v_uv;
out vec4 color;
uniform sampler2D tex;
void main() { color = vec4(texture(tex, v_uv).rgb, 1.0); }
)";

unsigned compile(unsigned type, const char *src) {
    unsigned s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    int ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        std::fprintf(stderr, "preview: shader: %s\n", log);
    }
    return s;
}

}  // namespace

PreviewArea::PreviewArea() {
    set_required_version(3, 2);
    set_auto_render(false);
    set_has_alpha(false);
    set_hexpand(true);
    set_vexpand(true);
    set_size_request(480, 270);
}

PreviewArea::~PreviewArea() = default;

void PreviewArea::on_realize() {
    Gtk::GLArea::on_realize();
    make_current();
    if (has_error()) {
        std::fprintf(stderr, "preview: no GL context\n");
        return;
    }
    const char *r = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
    renderer_ = r ? r : "";
    program_ = glCreateProgram();
    unsigned vs = compile(GL_VERTEX_SHADER, kVertex);
    unsigned fs = compile(GL_FRAGMENT_SHADER, kFragment);
    glAttachShader(program_, vs);
    glAttachShader(program_, fs);
    glBindAttribLocation(program_, 0, "pos");
    glBindAttribLocation(program_, 1, "uv");
    glLinkProgram(program_);
    glDeleteShader(vs);
    glDeleteShader(fs);

    glGenVertexArrays(1, &vao_);
    glGenBuffers(1, &vbo_);
    glGenTextures(1, &tex_);
    glBindTexture(GL_TEXTURE_2D, tex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

void PreviewArea::on_unrealize() {
    make_current();
    if (!has_error()) {
        glDeleteTextures(1, &tex_);
        glDeleteBuffers(1, &vbo_);
        glDeleteVertexArrays(1, &vao_);
        glDeleteProgram(program_);
    }
    Gtk::GLArea::on_unrealize();
}

void PreviewArea::show_frame(lve::FramePtr frame) {
    pending_ = std::move(frame);
    queue_render();
}

double PreviewArea::displayed_fps() const { return double(recent_.size()); }

bool PreviewArea::on_render(const Glib::RefPtr<Gdk::GLContext> &) {
    const int sf = get_scale_factor();
    const int w = get_allocated_width() * sf;
    const int h = get_allocated_height() * sf;
    glViewport(0, 0, w, h);
    glClearColor(0.055f, 0.062f, 0.074f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!program_)
        return true;

    glBindTexture(GL_TEXTURE_2D, tex_);
    const bool fresh = bool(pending_);
    if (pending_) {
        const AVFrame *f = pending_.get();
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, f->linesize[0] / 4);
        if (f->width != tex_w_ || f->height != tex_h_) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, f->width, f->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, f->data[0]);
            tex_w_ = f->width;
            tex_h_ = f->height;
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->width, f->height, GL_RGBA, GL_UNSIGNED_BYTE, f->data[0]);
        }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        pending_.reset();
    }
    if (tex_w_ == 0)
        return true;

    // Letterbox to 16:9 of the project picture.
    const double aspect = double(tex_w_) / tex_h_;
    double qw = 1.0, qh = 1.0;
    if (double(w) / h > aspect)
        qw = aspect * h / w;
    else
        qh = w / aspect / h;
    const float quad[] = {
        float(-qw), float(-qh), 0.f, 1.f,  //
        float(qw),  float(-qh), 1.f, 1.f,  //
        float(-qw), float(qh),  0.f, 0.f,  //
        float(qw),  float(qh),  1.f, 0.f,
    };
    glUseProgram(program_);
    glBindVertexArray(vao_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<void *>(2 * sizeof(float)));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);

    if (fresh) {
        ++displayed_;
        const auto now = std::chrono::steady_clock::now();
        recent_.push_back(now);
        while (!recent_.empty() && now - recent_.front() > std::chrono::seconds(1))
            recent_.pop_front();
        if (on_drawn)
            on_drawn();
    }
    return true;
}
