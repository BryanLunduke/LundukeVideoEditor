// SPDX-License-Identifier: GPL-3.0-or-later

#include "preview_area.hpp"

#include <epoxy/gl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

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
uniform sampler2D before;
uniform int compare;
uniform float split;
uniform int overlay;
uniform float zebra;
uniform int phase;
uniform vec2 tex_size;

float luma(vec3 c) { return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b; }

vec3 false_colour(float l) {
    float ire = l * 100.0;
    if (ire >= 95.0) return vec3(1.0, 0.15, 0.15);
    if (ire >= 80.0) return vec3(1.0, 0.85, 0.15);
    if (ire <= 5.0) return vec3(0.15, 0.25, 1.0);
    if (ire <= 15.0) return vec3(0.15, 0.75, 1.0);
    return vec3(l * 0.75 + 0.06);
}

void main() {
    vec2 uv = v_uv;
    vec4 src = texture(tex, uv);
    if (compare != 0 && uv.x < split)
        src = texture(before, uv);
    vec3 rgb = src.rgb;
    if (overlay == 1) {
        float thr = clamp(zebra / 100.0, 0.0, 1.0);
        if (luma(rgb) >= thr) {
            float period = max(6.0, tex_size.x / 120.0);
            float stripe = mod(floor((uv.x * tex_size.x + uv.y * tex_size.y + float(phase)) / max(1.0, period * 0.5)), 2.0);
            if (stripe < 0.5)
                rgb = vec3(30.0 / 255.0);
        }
    } else if (overlay == 2) {
        rgb = false_colour(luma(rgb));
    }
    color = vec4(rgb, 1.0);
}
)";

const char *kFragmentSimple = R"(#version 150
in vec2 v_uv;
out vec4 color;
uniform sampler2D tex;
void main() { color = vec4(texture(tex, v_uv).rgb, 1.0); }
)";

// Round 4: BT.709 limited YUV -> RGB in the fragment shader.
const char *kFragmentYuv = R"(#version 150
in vec2 v_uv;
out vec4 color;
uniform sampler2D tex_y;
uniform sampler2D tex_u;
uniform sampler2D tex_v;
void main() {
    float y = texture(tex_y, v_uv).r;
    float u = texture(tex_u, v_uv).r - 0.5;
    float v = texture(tex_v, v_uv).r - 0.5;
    y = 1.1643 * (y - 0.062745);
    float r = y + 1.7927 * v;
    float g = y - 0.2132 * u - 0.5329 * v;
    float b = y + 2.1124 * u;
    color = vec4(clamp(r, 0.0, 1.0), clamp(g, 0.0, 1.0), clamp(b, 0.0, 1.0), 1.0);
}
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
        glDeleteShader(s);
        return 0;
    }
    return s;
}

unsigned link_program(const char *fs_src) {
    unsigned vs = compile(GL_VERTEX_SHADER, kVertex);
    unsigned fs = compile(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        if (vs)
            glDeleteShader(vs);
        if (fs)
            glDeleteShader(fs);
        return 0;
    }
    unsigned p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "pos");
    glBindAttribLocation(p, 1, "uv");
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    int ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

}  // namespace

PreviewArea::PreviewArea() {
    set_required_version(3, 2);
    set_auto_render(false);
    set_has_alpha(false);
    set_hexpand(true);
    set_vexpand(true);
    set_size_request(160, 72);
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
    program_ = link_program(kFragment);
    shaders_ok_ = program_ != 0;
    if (!program_)
        program_ = link_program(kFragmentSimple);
    yuv_program_ = link_program(kFragmentYuv);
    if (!program_) {
        std::fprintf(stderr, "preview: no usable GL program\n");
        return;
    }

    glGenVertexArrays(1, &vao_);
    glGenBuffers(1, &vbo_);
    glGenTextures(1, &tex_);
    glGenTextures(1, &tex_before_);
    glGenTextures(1, &tex_y_);
    glGenTextures(1, &tex_u_);
    glGenTextures(1, &tex_v_);
    for (unsigned t : {tex_, tex_before_, tex_y_, tex_u_, tex_v_}) {
        glBindTexture(GL_TEXTURE_2D, t);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    pbo_ok_ = epoxy_has_gl_extension("GL_ARB_pixel_buffer_object") || epoxy_gl_version() >= 21;
    if (pbo_ok_)
        glGenBuffers(2, pbo_);
}

void PreviewArea::on_unrealize() {
    make_current();
    if (!has_error()) {
        glDeleteTextures(1, &tex_);
        glDeleteTextures(1, &tex_before_);
        glDeleteTextures(1, &tex_y_);
        glDeleteTextures(1, &tex_u_);
        glDeleteTextures(1, &tex_v_);
        if (yuv_program_)
            glDeleteProgram(yuv_program_);
        if (pbo_ok_)
            glDeleteBuffers(2, pbo_);
        glDeleteBuffers(1, &vbo_);
        glDeleteVertexArrays(1, &vao_);
        glDeleteProgram(program_);
    }
    Gtk::GLArea::on_unrealize();
}

void PreviewArea::show_frame(lve::FramePtr frame) {
    pending_ = std::move(frame);
    pending_before_.reset();
    compare_ = false;
    queue_render();
}

void PreviewArea::upload_yuv(const AVFrame *f) {
    auto plane = [](unsigned tex, int w, int h, const std::uint8_t *data, int stride, bool resize) {
        glBindTexture(GL_TEXTURE_2D, tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, stride);
        if (resize)
            glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, data);
        else
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED, GL_UNSIGNED_BYTE, data);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    };
    const bool resize = f->width != yuv_w_ || f->height != yuv_h_;
    plane(tex_y_, f->width, f->height, f->data[0], f->linesize[0], resize);
    if (f->format == AV_PIX_FMT_NV12) {
        // Split NV12 chroma into U and V so the same shader runs.
        const int cw = (f->width + 1) / 2, ch = (f->height + 1) / 2;
        std::vector<std::uint8_t> u(std::size_t(cw) * ch), v(std::size_t(cw) * ch);
        for (int y = 0; y < ch; ++y) {
            const std::uint8_t *row = f->data[1] + std::ptrdiff_t(y) * f->linesize[1];
            for (int x = 0; x < cw; ++x) {
                u[std::size_t(y) * cw + x] = row[2 * x];
                v[std::size_t(y) * cw + x] = row[2 * x + 1];
            }
        }
        plane(tex_u_, cw, ch, u.data(), cw, resize);
        plane(tex_v_, cw, ch, v.data(), cw, resize);
    } else {
        const int cw = (f->width + 1) / 2, ch = (f->height + 1) / 2;
        plane(tex_u_, cw, ch, f->data[1], f->linesize[1], resize);
        plane(tex_v_, cw, ch, f->data[2], f->linesize[2], resize);
    }
    yuv_w_ = f->width;
    yuv_h_ = f->height;
    tex_w_ = f->width;
    tex_h_ = f->height;
    yuv_ = true;
}

void PreviewArea::show_compare(lve::FramePtr after, lve::FramePtr before, double split) {
    pending_ = std::move(after);
    pending_before_ = std::move(before);
    compare_ = bool(pending_before_);
    split_ = std::clamp(split, 0.0, 1.0);
    queue_render();
}

void PreviewArea::set_overlay(const std::string &mode, double zebra_ire, int zebra_phase) {
    overlay_ = mode;
    zebra_ire_ = zebra_ire;
    zebra_phase_ = zebra_phase;
    queue_render();
}

double PreviewArea::displayed_fps() const { return double(recent_.size()); }

void PreviewArea::upload(unsigned tex, int &tw, int &th, const AVFrame *f, int pbo_index) {
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, f->linesize[0] / 4);
    const bool resize = f->width != tw || f->height != th;
    if (pbo_ok_ && pbo_[pbo_index] && !resize) {
        const std::size_t bytes = std::size_t(f->linesize[0]) * std::size_t(f->height);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo_[pbo_index]);
        glBufferData(GL_PIXEL_UNPACK_BUFFER, GLsizeiptr(bytes), nullptr, GL_STREAM_DRAW);
        if (void *dst = glMapBuffer(GL_PIXEL_UNPACK_BUFFER, GL_WRITE_ONLY)) {
            if (f->linesize[0] == f->width * 4)
                std::memcpy(dst, f->data[0], bytes);
            else
                for (int y = 0; y < f->height; ++y)
                    std::memcpy(static_cast<std::uint8_t *>(dst) + std::size_t(y) * f->width * 4,
                                f->data[0] + std::ptrdiff_t(y) * f->linesize[0], std::size_t(f->width) * 4);
            glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->width, f->height, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        } else {
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->width, f->height, GL_RGBA, GL_UNSIGNED_BYTE, f->data[0]);
        }
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    } else if (resize) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, f->width, f->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, f->data[0]);
        tw = f->width;
        th = f->height;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->width, f->height, GL_RGBA, GL_UNSIGNED_BYTE, f->data[0]);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

bool PreviewArea::on_render(const Glib::RefPtr<Gdk::GLContext> &) {
    const int sf = get_scale_factor();
    const int w = get_allocated_width() * sf;
    const int h = get_allocated_height() * sf;
    glViewport(0, 0, w, h);
    glClearColor(0.055f, 0.062f, 0.074f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!program_)
        return true;

    const bool fresh = bool(pending_);
    if (pending_) {
        const int fmt = pending_->format;
        if (yuv_program_ && !compare_ && (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P || fmt == AV_PIX_FMT_NV12)) {
            upload_yuv(pending_.get());
        } else {
            yuv_ = false;
            upload(tex_, tex_w_, tex_h_, pending_.get(), pbo_i_);
            pbo_i_ ^= 1;
            if (compare_ && pending_before_)
                upload(tex_before_, before_w_, before_h_, pending_before_.get(), pbo_i_);
        }
        pending_.reset();
        pending_before_.reset();
    }
    if (tex_w_ == 0)
        return true;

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
    const unsigned prog = (yuv_ && yuv_program_ && !compare_) ? yuv_program_ : program_;
    glUseProgram(prog);
    glBindVertexArray(vao_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<void *>(2 * sizeof(float)));
    if (yuv_ && yuv_program_ && !compare_) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex_y_);
        glUniform1i(glGetUniformLocation(prog, "tex_y"), 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, tex_u_);
        glUniform1i(glGetUniformLocation(prog, "tex_u"), 1);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, tex_v_);
        glUniform1i(glGetUniformLocation(prog, "tex_v"), 2);
    } else {
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex_);
    glUniform1i(glGetUniformLocation(program_, "tex"), 0);
    if (shaders_ok_) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, tex_before_ ? tex_before_ : tex_);
        glUniform1i(glGetUniformLocation(program_, "before"), 1);
        glUniform1i(glGetUniformLocation(program_, "compare"), compare_ ? 1 : 0);
        glUniform1f(glGetUniformLocation(program_, "split"), float(split_));
        const int ov = overlay_ == "zebra" ? 1 : overlay_ == "false" ? 2 : 0;
        glUniform1i(glGetUniformLocation(program_, "overlay"), ov);
        glUniform1f(glGetUniformLocation(program_, "zebra"), float(zebra_ire_));
        glUniform1i(glGetUniformLocation(program_, "phase"), zebra_phase_);
        glUniform2f(glGetUniformLocation(program_, "tex_size"), float(tex_w_), float(tex_h_));
    }
    }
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
