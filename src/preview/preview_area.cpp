// SPDX-License-Identifier: GPL-3.0-or-later

#include "preview_area.hpp"

#include <epoxy/gl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

const char *kVertex = R"(#version 150
in vec2 pos;
in vec2 uv;
out vec2 v_uv;
void main() { v_uv = uv; gl_Position = vec4(pos, 0.0, 1.0); }
)";

// Shared grade / overlay helpers. Tetrahedral 3D LUT matches FFmpeg lut3d.
const char *kGradeFns = R"(
uniform sampler3D lut;
uniform int lut_on;
uniform float lut_size;
uniform sampler2D before;
uniform int compare;
uniform float split;
uniform int overlay;
uniform float zebra;
uniform int phase;
uniform vec2 tex_size;

float luma(vec3 c) { return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b; }

vec3 lut_sample(ivec3 p) { return texelFetch(lut, p, 0).rgb; }

vec3 apply_lut(vec3 c) {
    if (lut_on == 0)
        return c;
    float n = lut_size;
    vec3 f = clamp(c, 0.0, 1.0) * (n - 1.0);
    vec3 i0 = min(floor(f), vec3(n - 2.0));
    vec3 t = f - i0;
    ivec3 p0 = ivec3(i0);
    vec3 c000 = lut_sample(p0);
    vec3 c111 = lut_sample(p0 + ivec3(1, 1, 1));
    vec3 o;
    if (t.r >= t.g) {
        if (t.g >= t.b) {
            vec3 c100 = lut_sample(p0 + ivec3(1, 0, 0));
            vec3 c110 = lut_sample(p0 + ivec3(1, 1, 0));
            o = c000 + t.r * (c100 - c000) + t.g * (c110 - c100) + t.b * (c111 - c110);
        } else if (t.r >= t.b) {
            vec3 c100 = lut_sample(p0 + ivec3(1, 0, 0));
            vec3 c101 = lut_sample(p0 + ivec3(1, 0, 1));
            o = c000 + t.r * (c100 - c000) + t.b * (c101 - c100) + t.g * (c111 - c101);
        } else {
            vec3 c001 = lut_sample(p0 + ivec3(0, 0, 1));
            vec3 c101 = lut_sample(p0 + ivec3(1, 0, 1));
            o = c000 + t.b * (c001 - c000) + t.r * (c101 - c001) + t.g * (c111 - c101);
        }
    } else {
        if (t.r >= t.b) {
            vec3 c010 = lut_sample(p0 + ivec3(0, 1, 0));
            vec3 c110 = lut_sample(p0 + ivec3(1, 1, 0));
            o = c000 + t.g * (c010 - c000) + t.r * (c110 - c010) + t.b * (c111 - c110);
        } else if (t.g >= t.b) {
            vec3 c010 = lut_sample(p0 + ivec3(0, 1, 0));
            vec3 c011 = lut_sample(p0 + ivec3(0, 1, 1));
            o = c000 + t.g * (c010 - c000) + t.b * (c011 - c010) + t.r * (c111 - c011);
        } else {
            vec3 c001 = lut_sample(p0 + ivec3(0, 0, 1));
            vec3 c011 = lut_sample(p0 + ivec3(0, 1, 1));
            o = c000 + t.b * (c001 - c000) + t.g * (c011 - c001) + t.r * (c111 - c011);
        }
    }
    return o;
}

vec3 false_colour(float l) {
    float ire = l * 100.0;
    if (ire >= 95.0) return vec3(1.0, 0.15, 0.15);
    if (ire >= 80.0) return vec3(1.0, 0.85, 0.15);
    if (ire <= 5.0) return vec3(0.15, 0.25, 1.0);
    if (ire <= 15.0) return vec3(0.15, 0.75, 1.0);
    return vec3(l * 0.75 + 0.06);
}

uniform float scanlines;
uniform int chroma_on;
uniform vec3 chroma_key;
uniform float chroma_sim;
uniform float chroma_blend;
uniform float chroma_spill;

vec3 apply_chroma(vec3 rgb) {
    if (chroma_on == 0)
        return rgb;
    vec3 d = rgb - chroma_key;
    float dist = length(d);
    float a = 1.0;
    if (dist <= chroma_sim)
        a = 0.0;
    else if (chroma_blend > 0.0 && dist < chroma_sim + chroma_blend)
        a = (dist - chroma_sim) / chroma_blend;
    if (chroma_spill > 0.0 && a > 0.0) {
        if (chroma_key.g >= chroma_key.r && chroma_key.g >= chroma_key.b)
            rgb.g = min(rgb.g, max(rgb.r, rgb.b) + (1.0 - chroma_spill) * max(0.0, rgb.g - max(rgb.r, rgb.b)));
        else if (chroma_key.b >= chroma_key.r && chroma_key.b >= chroma_key.g)
            rgb.b = min(rgb.b, max(rgb.r, rgb.g) + (1.0 - chroma_spill) * max(0.0, rgb.b - max(rgb.r, rgb.g)));
    }
    return rgb * a;
}

vec3 finish(vec3 rgb, vec2 uv) {
    rgb = apply_chroma(rgb);
    rgb = apply_lut(rgb);
    if (scanlines > 0.01) {
        float k = 0.18 + scanlines * 0.42;
        if (mod(floor(uv.y * tex_size.y), 2.0) > 0.5)
            rgb *= (1.0 - k);
    }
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
    return rgb;
}

vec3 yuv_to_rgb(float y, float u, float v) {
    y = 1.1643 * (y - 0.062745);
    float r = y + 1.7927 * v;
    float g = y - 0.2132 * u - 0.5329 * v;
    float b = y + 2.1124 * u;
    return clamp(vec3(r, g, b), 0.0, 1.0);
}
)";

std::string frag_rgba() {
    return std::string(R"(#version 150
in vec2 v_uv;
out vec4 color;
uniform sampler2D tex;
)") + kGradeFns + R"(
void main() {
    vec2 uv = v_uv;
    vec4 src = texture(tex, uv);
    if (compare != 0 && uv.x < split)
        src = texture(before, uv);
    color = vec4(finish(src.rgb, uv), 1.0);
}
)";
}

std::string frag_yuv() {
    return std::string(R"(#version 150
in vec2 v_uv;
out vec4 color;
uniform sampler2D tex_y;
uniform sampler2D tex_u;
uniform sampler2D tex_v;
)") + kGradeFns + R"(
void main() {
    float y = texture(tex_y, v_uv).r;
    float u = texture(tex_u, v_uv).r - 0.5;
    float v = texture(tex_v, v_uv).r - 0.5;
    color = vec4(finish(yuv_to_rgb(y, u, v), v_uv), 1.0);
}
)";
}

std::string frag_nv12() {
    return std::string(R"(#version 150
in vec2 v_uv;
out vec4 color;
uniform sampler2D tex_y;
uniform sampler2D tex_uv;
)") + kGradeFns + R"(
void main() {
    float y = texture(tex_y, v_uv).r;
    vec2 uv = texture(tex_uv, v_uv).rg - vec2(0.5);
    color = vec4(finish(yuv_to_rgb(y, uv.x, uv.y), v_uv), 1.0);
}
)";
}

const char *kFragmentSimple = R"(#version 150
in vec2 v_uv;
out vec4 color;
uniform sampler2D tex;
void main() { color = vec4(texture(tex, v_uv).rgb, 1.0); }
)";

std::string frag_mixed() {
    return std::string(R"(#version 150
in vec2 v_uv;
out vec4 color;
uniform sampler2D tex;
uniform sampler2D tex_b;
uniform sampler3D lut;
uniform sampler3D lut_b;
uniform int lut_on;
uniform int lut_b_on;
uniform float lut_size;
uniform float lut_b_size;
uniform float mixv;
uniform sampler3D lut_post;
uniform int lut_post_on;
uniform float lut_post_size;
)") + R"(
vec3 lut_sample_n(sampler3D s, ivec3 p) { return texelFetch(s, p, 0).rgb; }
vec3 apply_lut_n(vec3 c, sampler3D s, int on, float n) {
    if (on == 0)
        return c;
    vec3 f = clamp(c, 0.0, 1.0) * (n - 1.0);
    vec3 i0 = min(floor(f), vec3(n - 2.0));
    vec3 t = f - i0;
    ivec3 p0 = ivec3(i0);
    vec3 c000 = lut_sample_n(s, p0);
    vec3 c111 = lut_sample_n(s, p0 + ivec3(1, 1, 1));
    vec3 o;
    if (t.r >= t.g) {
        if (t.g >= t.b) {
            vec3 c100 = lut_sample_n(s, p0 + ivec3(1, 0, 0));
            vec3 c110 = lut_sample_n(s, p0 + ivec3(1, 1, 0));
            o = c000 + t.r * (c100 - c000) + t.g * (c110 - c100) + t.b * (c111 - c110);
        } else if (t.r >= t.b) {
            vec3 c100 = lut_sample_n(s, p0 + ivec3(1, 0, 0));
            vec3 c101 = lut_sample_n(s, p0 + ivec3(1, 0, 1));
            o = c000 + t.r * (c100 - c000) + t.b * (c101 - c100) + t.g * (c111 - c101);
        } else {
            vec3 c001 = lut_sample_n(s, p0 + ivec3(0, 0, 1));
            vec3 c101 = lut_sample_n(s, p0 + ivec3(1, 0, 1));
            o = c000 + t.b * (c001 - c000) + t.r * (c101 - c001) + t.g * (c111 - c101);
        }
    } else {
        if (t.r >= t.b) {
            vec3 c010 = lut_sample_n(s, p0 + ivec3(0, 1, 0));
            vec3 c110 = lut_sample_n(s, p0 + ivec3(1, 1, 0));
            o = c000 + t.g * (c010 - c000) + t.r * (c110 - c010) + t.b * (c111 - c110);
        } else if (t.g >= t.b) {
            vec3 c010 = lut_sample_n(s, p0 + ivec3(0, 1, 0));
            vec3 c011 = lut_sample_n(s, p0 + ivec3(0, 1, 1));
            o = c000 + t.g * (c010 - c000) + t.b * (c011 - c010) + t.r * (c111 - c011);
        } else {
            vec3 c001 = lut_sample_n(s, p0 + ivec3(0, 0, 1));
            vec3 c011 = lut_sample_n(s, p0 + ivec3(0, 1, 1));
            o = c000 + t.b * (c001 - c000) + t.g * (c011 - c001) + t.r * (c111 - c011);
        }
    }
    return o;
}
void main() {
    vec4 ta = texture(tex, v_uv);
    vec4 tb = texture(tex_b, v_uv);
    vec3 a = apply_lut_n(ta.rgb, lut, lut_on, lut_size);
    vec3 b = apply_lut_n(tb.rgb, lut_b, lut_b_on, lut_b_size);
    vec3 rgb = a * ta.a;
    rgb = b * tb.a + rgb * (1.0 - tb.a);
    rgb = apply_lut_n(rgb, lut_post, lut_post_on, lut_post_size);
    color = vec4(rgb, 1.0);
}
)";
}

std::string frag_mixed_yuv() {
    return std::string(R"(#version 150
in vec2 v_uv;
out vec4 color;
uniform sampler2D tex_y;
uniform sampler2D tex_u;
uniform sampler2D tex_v;
uniform sampler2D tex_yb;
uniform sampler2D tex_ub;
uniform sampler2D tex_vb;
uniform sampler2D tex_aa;
uniform sampler2D tex_ab;
uniform sampler3D lut;
uniform sampler3D lut_b;
uniform int lut_on;
uniform int lut_b_on;
uniform float lut_size;
uniform float lut_b_size;
uniform float mixv;
uniform sampler3D lut_post;
uniform int lut_post_on;
uniform float lut_post_size;
uniform float scanlines;
uniform vec2 tex_size;
)") + R"(
vec3 yuv_to_rgb(float y, float u, float v) {
    y = 1.1643 * (y - 0.062745);
    float r = y + 1.7927 * v;
    float g = y - 0.2132 * u - 0.5329 * v;
    float b = y + 2.1124 * u;
    return clamp(vec3(r, g, b), 0.0, 1.0);
}
vec3 lut_sample_n(sampler3D s, ivec3 p) { return texelFetch(s, p, 0).rgb; }
vec3 apply_lut_n(vec3 c, sampler3D s, int on, float n) {
    if (on == 0)
        return c;
    vec3 f = clamp(c, 0.0, 1.0) * (n - 1.0);
    vec3 i0 = min(floor(f), vec3(n - 2.0));
    vec3 t = f - i0;
    ivec3 p0 = ivec3(i0);
    vec3 c000 = lut_sample_n(s, p0);
    vec3 c111 = lut_sample_n(s, p0 + ivec3(1, 1, 1));
    vec3 o;
    if (t.r >= t.g) {
        if (t.g >= t.b) {
            vec3 c100 = lut_sample_n(s, p0 + ivec3(1, 0, 0));
            vec3 c110 = lut_sample_n(s, p0 + ivec3(1, 1, 0));
            o = c000 + t.r * (c100 - c000) + t.g * (c110 - c100) + t.b * (c111 - c110);
        } else if (t.r >= t.b) {
            vec3 c100 = lut_sample_n(s, p0 + ivec3(1, 0, 0));
            vec3 c101 = lut_sample_n(s, p0 + ivec3(1, 0, 1));
            o = c000 + t.r * (c100 - c000) + t.b * (c101 - c100) + t.g * (c111 - c101);
        } else {
            vec3 c001 = lut_sample_n(s, p0 + ivec3(0, 0, 1));
            vec3 c101 = lut_sample_n(s, p0 + ivec3(1, 0, 1));
            o = c000 + t.b * (c001 - c000) + t.r * (c101 - c001) + t.g * (c111 - c101);
        }
    } else {
        if (t.r >= t.b) {
            vec3 c010 = lut_sample_n(s, p0 + ivec3(0, 1, 0));
            vec3 c110 = lut_sample_n(s, p0 + ivec3(1, 1, 0));
            o = c000 + t.g * (c010 - c000) + t.r * (c110 - c010) + t.b * (c111 - c110);
        } else if (t.g >= t.b) {
            vec3 c010 = lut_sample_n(s, p0 + ivec3(0, 1, 0));
            vec3 c011 = lut_sample_n(s, p0 + ivec3(0, 1, 1));
            o = c000 + t.g * (c010 - c000) + t.b * (c011 - c010) + t.r * (c111 - c011);
        } else {
            vec3 c001 = lut_sample_n(s, p0 + ivec3(0, 0, 1));
            vec3 c011 = lut_sample_n(s, p0 + ivec3(0, 1, 1));
            o = c000 + t.b * (c001 - c000) + t.g * (c011 - c001) + t.r * (c111 - c011);
        }
    }
    return o;
}
void main() {
    vec3 a = yuv_to_rgb(texture(tex_y, v_uv).r, texture(tex_u, v_uv).r - 0.5, texture(tex_v, v_uv).r - 0.5);
    vec3 b = yuv_to_rgb(texture(tex_yb, v_uv).r, texture(tex_ub, v_uv).r - 0.5, texture(tex_vb, v_uv).r - 0.5);
    float aa = texture(tex_aa, v_uv).r;
    float ab = texture(tex_ab, v_uv).r;
    a = apply_lut_n(a, lut, lut_on, lut_size);
    b = apply_lut_n(b, lut_b, lut_b_on, lut_b_size);
    vec3 rgb = a * aa;
    rgb = b * ab + rgb * (1.0 - ab);
    rgb = apply_lut_n(rgb, lut_post, lut_post_on, lut_post_size);
    if (scanlines > 0.01) {
        float k = 0.18 + scanlines * 0.42;
        if (mod(floor(v_uv.y * tex_size.y), 2.0) > 0.5)
            rgb *= (1.0 - k);
    }
    color = vec4(rgb, 1.0);
}
)";
}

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

void plane_pbo(unsigned tex, int w, int h, const std::uint8_t *data, int stride, int bpp, unsigned pbo, bool resize,
               unsigned internal, unsigned format) {
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / std::max(1, bpp));
    if (pbo && !resize) {
        const std::size_t packed = std::size_t(w) * bpp;
        const std::size_t bytes = packed * std::size_t(h);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
        glBufferData(GL_PIXEL_UNPACK_BUFFER, GLsizeiptr(bytes), nullptr, GL_STREAM_DRAW);
        if (void *dst = glMapBuffer(GL_PIXEL_UNPACK_BUFFER, GL_WRITE_ONLY)) {
            if (stride == int(packed))
                std::memcpy(dst, data, bytes);
            else
                for (int y = 0; y < h; ++y)
                    std::memcpy(static_cast<std::uint8_t *>(dst) + std::size_t(y) * packed,
                                data + std::ptrdiff_t(y) * stride, packed);
            glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, format, GL_UNSIGNED_BYTE, nullptr);
        } else {
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, format, GL_UNSIGNED_BYTE, data);
        }
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    } else if (resize) {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, int(internal), w, h, 0, format, GL_UNSIGNED_BYTE, data);
    } else {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, format, GL_UNSIGNED_BYTE, data);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

}  // namespace

PreviewArea::PreviewArea() {
    set_required_version(3, 2);
    set_auto_render(false);
    set_has_alpha(false);
    set_hexpand(true);
    set_vexpand(true);
    set_halign(Gtk::ALIGN_FILL);
    set_valign(Gtk::ALIGN_FILL);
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
    const std::string rgba = frag_rgba();
    program_ = link_program(rgba.c_str());
    shaders_ok_ = program_ != 0;
    if (!program_)
        program_ = link_program(kFragmentSimple);
    const std::string yuv = frag_yuv();
    yuv_program_ = link_program(yuv.c_str());
    const std::string nv = frag_nv12();
    nv12_program_ = link_program(nv.c_str());
    const std::string mx = frag_mixed();
    mixed_program_ = link_program(mx.c_str());
    const std::string mxy = frag_mixed_yuv();
    mixed_yuv_program_ = link_program(mxy.c_str());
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
    glGenTextures(1, &tex_uv_);
    glGenTextures(1, &tex_lut_);
    glGenTextures(1, &tex_lut_b_);
    glGenTextures(1, &tex_lut_post_);
    glGenTextures(1, &tex_b_);
    glGenTextures(1, &tex_yb_);
    glGenTextures(1, &tex_ub_);
    glGenTextures(1, &tex_vb_);
    glGenTextures(1, &tex_aa_);
    glGenTextures(1, &tex_ab_);
    for (unsigned t : {tex_, tex_before_, tex_y_, tex_u_, tex_v_, tex_uv_, tex_yb_, tex_ub_, tex_vb_, tex_aa_, tex_ab_}) {
        glBindTexture(GL_TEXTURE_2D, t);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    for (unsigned t3 : {tex_lut_, tex_lut_b_, tex_lut_post_}) {
        glBindTexture(GL_TEXTURE_3D, t3);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    }
    glBindTexture(GL_TEXTURE_2D, tex_b_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    pbo_ok_ = epoxy_has_gl_extension("GL_ARB_pixel_buffer_object") || epoxy_gl_version() >= 21;
    if (pbo_ok_) {
        glGenBuffers(2, pbo_);
        glGenBuffers(2, pbo_yuv_);
    }
}

void PreviewArea::on_unrealize() {
    make_current();
    if (!has_error()) {
        glDeleteTextures(1, &tex_);
        glDeleteTextures(1, &tex_before_);
        glDeleteTextures(1, &tex_y_);
        glDeleteTextures(1, &tex_u_);
        glDeleteTextures(1, &tex_v_);
        glDeleteTextures(1, &tex_uv_);
        glDeleteTextures(1, &tex_lut_);
        glDeleteTextures(1, &tex_lut_b_);
        glDeleteTextures(1, &tex_lut_post_);
        glDeleteTextures(1, &tex_b_);
        glDeleteTextures(1, &tex_yb_);
        glDeleteTextures(1, &tex_ub_);
        glDeleteTextures(1, &tex_vb_);
        glDeleteTextures(1, &tex_aa_);
        glDeleteTextures(1, &tex_ab_);
        if (yuv_program_)
            glDeleteProgram(yuv_program_);
        if (nv12_program_)
            glDeleteProgram(nv12_program_);
        if (mixed_program_)
            glDeleteProgram(mixed_program_);
        if (mixed_yuv_program_)
            glDeleteProgram(mixed_yuv_program_);
        if (pbo_ok_) {
            glDeleteBuffers(2, pbo_);
            glDeleteBuffers(2, pbo_yuv_);
        }
        glDeleteBuffers(1, &vbo_);
        glDeleteVertexArrays(1, &vao_);
        glDeleteProgram(program_);
    }
    Gtk::GLArea::on_unrealize();
}

void PreviewArea::show_frame(lve::FramePtr frame) {
    pending_ = std::move(frame);
    pending_before_.reset();
    pending_b_.reset();
    compare_ = false;
    mixed_ = false;
    queue_render();
}

void PreviewArea::show_mixed(lve::FramePtr layer_a, lve::FramePtr layer_b, std::shared_ptr<const lve::Lut3D> lut_a,
                             std::shared_ptr<const lve::Lut3D> lut_b, double mix,
                             std::shared_ptr<const lve::Lut3D> lut_post) {
    pending_ = std::move(layer_a);
    pending_b_ = std::move(layer_b);
    pending_before_.reset();
    compare_ = false;
    mixed_ = bool(pending_ && pending_b_);
    lut_ = std::move(lut_a);
    lut_b_ = std::move(lut_b);
    lut_post_ = std::move(lut_post);
    mix_ = std::clamp(mix, 0.0, 1.0);
    queue_render();
}

void PreviewArea::set_lut(std::shared_ptr<const lve::Lut3D> lut) {
    lut_ = std::move(lut);
    queue_render();
}

void PreviewArea::show_mixed_alpha(lve::FramePtr alpha_a, lve::FramePtr alpha_b) {
    pending_alpha_a_ = std::move(alpha_a);
    pending_alpha_b_ = std::move(alpha_b);
    queue_render();
}

void PreviewArea::set_scanlines(double amount) {
    scanlines_ = std::clamp(amount, 0.0, 1.0);
    queue_render();
}

void PreviewArea::set_chroma(bool on, int r, int g, int b, double similarity, double blend, double spill) {
    chroma_on_ = on;
    chroma_rgb_[0] = float(std::clamp(r, 0, 255) / 255.0);
    chroma_rgb_[1] = float(std::clamp(g, 0, 255) / 255.0);
    chroma_rgb_[2] = float(std::clamp(b, 0, 255) / 255.0);
    chroma_sim_ = float(similarity);
    chroma_blend_ = float(blend);
    chroma_spill_ = float(spill);
    queue_render();
}

void PreviewArea::upload_lut() {
    if (!lut_ || lut_->size < 2 || lut_->rgb.size() < std::size_t(lut_->size) * lut_->size * lut_->size * 3) {
        lut_size_ = 0;
        lut_uploaded_.reset();
        return;
    }
    if (lut_uploaded_ == lut_ && lut_size_ == lut_->size)
        return;
    const int n = lut_->size;
    glBindTexture(GL_TEXTURE_3D, tex_lut_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage3D(GL_TEXTURE_3D, 0, GL_RGB32F, n, n, n, 0, GL_RGB, GL_FLOAT, lut_->rgb.data());
    lut_size_ = n;
    lut_uploaded_ = lut_;
}

void PreviewArea::upload_lut_b() {
    if (!lut_b_ || lut_b_->size < 2 || lut_b_->rgb.size() < std::size_t(lut_b_->size) * lut_b_->size * lut_b_->size * 3) {
        lut_b_size_ = 0;
        lut_b_uploaded_.reset();
        return;
    }
    if (lut_b_uploaded_ == lut_b_ && lut_b_size_ == lut_b_->size)
        return;
    const int n = lut_b_->size;
    glBindTexture(GL_TEXTURE_3D, tex_lut_b_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage3D(GL_TEXTURE_3D, 0, GL_RGB32F, n, n, n, 0, GL_RGB, GL_FLOAT, lut_b_->rgb.data());
    lut_b_size_ = n;
    lut_b_uploaded_ = lut_b_;
}

void PreviewArea::upload_lut_post() {
    if (!lut_post_ || lut_post_->size < 2 ||
        lut_post_->rgb.size() < std::size_t(lut_post_->size) * lut_post_->size * lut_post_->size * 3) {
        lut_post_size_ = 0;
        lut_post_uploaded_.reset();
        return;
    }
    if (lut_post_uploaded_ == lut_post_ && lut_post_size_ == lut_post_->size)
        return;
    const int n = lut_post_->size;
    glBindTexture(GL_TEXTURE_3D, tex_lut_post_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage3D(GL_TEXTURE_3D, 0, GL_RGB32F, n, n, n, 0, GL_RGB, GL_FLOAT, lut_post_->rgb.data());
    lut_post_size_ = n;
    lut_post_uploaded_ = lut_post_;
}

void PreviewArea::bind_lut(unsigned prog) {
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_3D, tex_lut_);
    glUniform1i(glGetUniformLocation(prog, "lut"), 3);
    const int on = lut_size_ >= 2 ? 1 : 0;
    glUniform1i(glGetUniformLocation(prog, "lut_on"), on);
    glUniform1f(glGetUniformLocation(prog, "lut_size"), float(std::max(2, lut_size_)));
}

void PreviewArea::upload_yuv(const AVFrame *f) {
    const bool resize = f->width != yuv_w_ || f->height != yuv_h_;
    const unsigned pbo = pbo_ok_ ? pbo_yuv_[pbo_i_] : 0;
    const int cw = (f->width + 1) / 2, ch = (f->height + 1) / 2;
    plane_pbo(tex_y_, f->width, f->height, f->data[0], f->linesize[0], 1, pbo, resize, GL_R8, GL_RED);
    if (f->format == AV_PIX_FMT_NV12) {
        plane_pbo(tex_uv_, cw, ch, f->data[1], f->linesize[1], 2, pbo_ok_ ? pbo_yuv_[pbo_i_ ^ 1] : 0, resize, GL_RG8,
                  GL_RG);
        nv12_ = true;
    } else {
        plane_pbo(tex_u_, cw, ch, f->data[1], f->linesize[1], 1, pbo_ok_ ? pbo_yuv_[pbo_i_ ^ 1] : 0, resize, GL_R8,
                  GL_RED);
        plane_pbo(tex_v_, cw, ch, f->data[2], f->linesize[2], 1, pbo, resize, GL_R8, GL_RED);
        nv12_ = false;
    }
    pbo_i_ ^= 1;
    yuv_w_ = f->width;
    yuv_h_ = f->height;
    tex_w_ = f->width;
    tex_h_ = f->height;
    yuv_ = true;
}

void PreviewArea::show_compare(lve::FramePtr after, lve::FramePtr before, double split) {
    pending_ = std::move(after);
    pending_before_ = std::move(before);
    pending_b_.reset();
    compare_ = bool(pending_before_);
    mixed_ = false;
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
        if (mixed_ && pending_b_) {
            const bool yuv_mix = pending_->format == AV_PIX_FMT_YUV420P && pending_b_->format == AV_PIX_FMT_YUV420P &&
                                 mixed_yuv_program_;
            yuv_ = yuv_mix;
            nv12_ = false;
            if (yuv_mix) {
                const int cw = (pending_->width + 1) / 2, ch = (pending_->height + 1) / 2;
                plane_pbo(tex_y_, pending_->width, pending_->height, pending_->data[0], pending_->linesize[0], 1, 0, true,
                          GL_R8, GL_RED);
                plane_pbo(tex_u_, cw, ch, pending_->data[1], pending_->linesize[1], 1, 0, true, GL_R8, GL_RED);
                plane_pbo(tex_v_, cw, ch, pending_->data[2], pending_->linesize[2], 1, 0, true, GL_R8, GL_RED);
                plane_pbo(tex_yb_, pending_b_->width, pending_b_->height, pending_b_->data[0], pending_b_->linesize[0], 1,
                          0, true, GL_R8, GL_RED);
                plane_pbo(tex_ub_, cw, ch, pending_b_->data[1], pending_b_->linesize[1], 1, 0, true, GL_R8, GL_RED);
                plane_pbo(tex_vb_, cw, ch, pending_b_->data[2], pending_b_->linesize[2], 1, 0, true, GL_R8, GL_RED);
                if (pending_alpha_a_)
                    plane_pbo(tex_aa_, pending_alpha_a_->width, pending_alpha_a_->height, pending_alpha_a_->data[0],
                              pending_alpha_a_->linesize[0], 1, 0, true, GL_R8, GL_RED);
                if (pending_alpha_b_)
                    plane_pbo(tex_ab_, pending_alpha_b_->width, pending_alpha_b_->height, pending_alpha_b_->data[0],
                              pending_alpha_b_->linesize[0], 1, 0, true, GL_R8, GL_RED);
                tex_w_ = pending_->width;
                tex_h_ = pending_->height;
            } else {
                upload(tex_, tex_w_, tex_h_, pending_.get(), pbo_i_);
                pbo_i_ ^= 1;
                upload(tex_b_, tex_b_w_, tex_b_h_, pending_b_.get(), pbo_i_);
            }
            pending_alpha_a_.reset();
            pending_alpha_b_.reset();
        } else if ((yuv_program_ || nv12_program_) && !compare_ &&
            (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P || fmt == AV_PIX_FMT_NV12)) {
            upload_yuv(pending_.get());
        } else {
            yuv_ = false;
            nv12_ = false;
            upload(tex_, tex_w_, tex_h_, pending_.get(), pbo_i_);
            pbo_i_ ^= 1;
            if (compare_ && pending_before_)
                upload(tex_before_, before_w_, before_h_, pending_before_.get(), pbo_i_);
        }
        pending_.reset();
        pending_before_.reset();
        pending_b_.reset();
    }
    upload_lut();
    upload_lut_b();
    upload_lut_post();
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
    unsigned prog = program_;
    if (mixed_ && yuv_ && mixed_yuv_program_) {
        prog = mixed_yuv_program_;
        glUseProgram(prog);
        glBindVertexArray(vao_);
        glBindBuffer(GL_ARRAY_BUFFER, vbo_);
        glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STREAM_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<void *>(2 * sizeof(float)));
        auto bind2d = [&](int unit, unsigned tex, const char *name) {
            glActiveTexture(GL_TEXTURE0 + unit);
            glBindTexture(GL_TEXTURE_2D, tex);
            glUniform1i(glGetUniformLocation(prog, name), unit);
        };
        bind2d(0, tex_y_, "tex_y");
        bind2d(1, tex_u_, "tex_u");
        bind2d(2, tex_v_, "tex_v");
        bind2d(6, tex_yb_, "tex_yb");
        bind2d(7, tex_ub_, "tex_ub");
        bind2d(8, tex_vb_, "tex_vb");
        bind2d(9, tex_aa_, "tex_aa");
        bind2d(10, tex_ab_, "tex_ab");
        glActiveTexture(GL_TEXTURE3);
        glBindTexture(GL_TEXTURE_3D, tex_lut_);
        glUniform1i(glGetUniformLocation(prog, "lut"), 3);
        glUniform1i(glGetUniformLocation(prog, "lut_on"), lut_size_ >= 2 ? 1 : 0);
        glUniform1f(glGetUniformLocation(prog, "lut_size"), float(std::max(2, lut_size_)));
        glActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_3D, tex_lut_b_);
        glUniform1i(glGetUniformLocation(prog, "lut_b"), 4);
        glUniform1i(glGetUniformLocation(prog, "lut_b_on"), lut_b_size_ >= 2 ? 1 : 0);
        glUniform1f(glGetUniformLocation(prog, "lut_b_size"), float(std::max(2, lut_b_size_)));
        glActiveTexture(GL_TEXTURE5);
        glBindTexture(GL_TEXTURE_3D, tex_lut_post_);
        glUniform1i(glGetUniformLocation(prog, "lut_post"), 5);
        glUniform1i(glGetUniformLocation(prog, "lut_post_on"), lut_post_size_ >= 2 ? 1 : 0);
        glUniform1f(glGetUniformLocation(prog, "lut_post_size"), float(std::max(2, lut_post_size_)));
        glUniform1f(glGetUniformLocation(prog, "mixv"), float(mix_));
        glUniform1f(glGetUniformLocation(prog, "scanlines"), float(scanlines_));
        glUniform2f(glGetUniformLocation(prog, "tex_size"), float(tex_w_), float(tex_h_));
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
    if (mixed_ && mixed_program_) {
        prog = mixed_program_;
        glUseProgram(prog);
        glBindVertexArray(vao_);
        glBindBuffer(GL_ARRAY_BUFFER, vbo_);
        glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STREAM_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<void *>(2 * sizeof(float)));
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex_);
        glUniform1i(glGetUniformLocation(prog, "tex"), 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, tex_b_);
        glUniform1i(glGetUniformLocation(prog, "tex_b"), 1);
        glActiveTexture(GL_TEXTURE3);
        glBindTexture(GL_TEXTURE_3D, tex_lut_);
        glUniform1i(glGetUniformLocation(prog, "lut"), 3);
        glUniform1i(glGetUniformLocation(prog, "lut_on"), lut_size_ >= 2 ? 1 : 0);
        glUniform1f(glGetUniformLocation(prog, "lut_size"), float(std::max(2, lut_size_)));
        glActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_3D, tex_lut_b_);
        glUniform1i(glGetUniformLocation(prog, "lut_b"), 4);
        glUniform1i(glGetUniformLocation(prog, "lut_b_on"), lut_b_size_ >= 2 ? 1 : 0);
        glUniform1f(glGetUniformLocation(prog, "lut_b_size"), float(std::max(2, lut_b_size_)));
        glActiveTexture(GL_TEXTURE5);
        glBindTexture(GL_TEXTURE_3D, tex_lut_post_);
        glUniform1i(glGetUniformLocation(prog, "lut_post"), 5);
        glUniform1i(glGetUniformLocation(prog, "lut_post_on"), lut_post_size_ >= 2 ? 1 : 0);
        glUniform1f(glGetUniformLocation(prog, "lut_post_size"), float(std::max(2, lut_post_size_)));
        glUniform1f(glGetUniformLocation(prog, "mixv"), float(mix_));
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
    if (yuv_ && !compare_) {
        if (nv12_ && nv12_program_)
            prog = nv12_program_;
        else if (yuv_program_)
            prog = yuv_program_;
    }
    glUseProgram(prog);
    glBindVertexArray(vao_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<void *>(2 * sizeof(float)));
    auto set_overlay = [&](unsigned p) {
        if (!shaders_ok_)
            return;
        glUniform1i(glGetUniformLocation(p, "compare"), compare_ ? 1 : 0);
        glUniform1f(glGetUniformLocation(p, "split"), float(split_));
        const int ov = overlay_ == "zebra" ? 1 : overlay_ == "false" ? 2 : 0;
        glUniform1i(glGetUniformLocation(p, "overlay"), ov);
        glUniform1f(glGetUniformLocation(p, "zebra"), float(zebra_ire_));
        glUniform1i(glGetUniformLocation(p, "phase"), zebra_phase_);
        glUniform2f(glGetUniformLocation(p, "tex_size"), float(tex_w_), float(tex_h_));
        glUniform1f(glGetUniformLocation(p, "scanlines"), float(scanlines_));
        glUniform1i(glGetUniformLocation(p, "chroma_on"), chroma_on_ ? 1 : 0);
        glUniform3f(glGetUniformLocation(p, "chroma_key"), chroma_rgb_[0], chroma_rgb_[1], chroma_rgb_[2]);
        glUniform1f(glGetUniformLocation(p, "chroma_sim"), chroma_sim_);
        glUniform1f(glGetUniformLocation(p, "chroma_blend"), chroma_blend_);
        glUniform1f(glGetUniformLocation(p, "chroma_spill"), chroma_spill_);
        bind_lut(p);
    };
    if (yuv_ && !compare_ && prog != program_) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex_y_);
        glUniform1i(glGetUniformLocation(prog, "tex_y"), 0);
        if (nv12_) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, tex_uv_);
            glUniform1i(glGetUniformLocation(prog, "tex_uv"), 1);
        } else {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, tex_u_);
            glUniform1i(glGetUniformLocation(prog, "tex_u"), 1);
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, tex_v_);
            glUniform1i(glGetUniformLocation(prog, "tex_v"), 2);
        }
        set_overlay(prog);
    } else {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex_);
        glUniform1i(glGetUniformLocation(program_, "tex"), 0);
        if (shaders_ok_) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, tex_before_ ? tex_before_ : tex_);
            glUniform1i(glGetUniformLocation(program_, "before"), 1);
            set_overlay(program_);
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
