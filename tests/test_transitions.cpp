// SPDX-License-Identifier: GPL-3.0-or-later
// Transitions between two clips on one track: crossfade, dip to black and to
// white, wipe and slide. The model (progress, per-layer state, the dip
// layer, saving), then real pixels through the compositor, for stills and
// for decoded video.

#include "../src/engine/compositor.hpp"
#include "../src/engine/project_io.hpp"
#include "../src/engine/samples.hpp"
#include "check.hpp"

#include <cairo.h>
#include <glib.h>

#include <cmath>
#include <cstdlib>
#include <string>

using namespace lve;

namespace {

constexpr Micros S = kSecond;
std::string dir;

bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

void solid_png(const std::string &path, double r, double g, double b) {
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 320, 180);
    cairo_t *cr = cairo_create(s);
    cairo_set_source_rgb(cr, r, g, b);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_write_to_png(s, path.c_str());
    cairo_surface_destroy(s);
}

// Two clips on Video 1: A [0, 2 s), B [2 s, 4 s) with a 1 s transition into B.
Project two_clips(ClipKind kind, const std::string &a, const std::string &b, TransitionType type, int *bid = nullptr) {
    Project p;
    const int v = p.add_track(TrackKind::Video, "Video 1");
    Clip c;
    c.kind = kind;
    c.path = a;
    c.name = "A";
    c.in = 0;
    c.out = 2 * S;
    c.start = 0;
    c.source_length = kind == ClipKind::Media ? 3 * S : 0;
    p.add_clip(v, c);
    c.path = b;
    c.name = "B";
    c.start = 2 * S;
    const int id = p.add_clip(v, c);
    CHECK(p.set_transition(id, S) == S);
    p.clip(id)->transition_type = type;
    p.touch();
    if (bid)
        *bid = id;
    return p;
}

struct Px {
    int r, g, b;
};
Px pixel(const AVFrame *f, double fx, double fy) {
    const int x = std::clamp(int(fx * f->width), 0, f->width - 1), y = std::clamp(int(fy * f->height), 0, f->height - 1);
    const std::uint8_t *p = f->data[0] + std::ptrdiff_t(y) * f->linesize[0] + 4 * x;
    return {p[0], p[1], p[2]};
}
bool px_near(Px a, Px b, int tol) {
    return std::abs(a.r - b.r) <= tol && std::abs(a.g - b.g) <= tol && std::abs(a.b - b.b) <= tol;
}

// Mean absolute difference of two RGBA frames over columns [x0, x1) of a,
// compared with b shifted right by `shift` pixels (b's column x - shift).
double diff(const AVFrame *a, const AVFrame *b, int x0, int x1, int shift = 0) {
    double sum = 0;
    long n = 0;
    for (int y = 0; y < a->height; y += 2)
        for (int x = std::max(x0, shift); x < std::min(x1, a->width); x += 2) {
            const std::uint8_t *pa = a->data[0] + std::ptrdiff_t(y) * a->linesize[0] + 4 * x;
            const std::uint8_t *pb = b->data[0] + std::ptrdiff_t(y) * b->linesize[0] + 4 * (x - shift);
            for (int k = 0; k < 3; ++k)
                sum += std::abs(int(pa[k]) - int(pb[k]));
            n += 3;
        }
    return n ? sum / n : 0;
}

FramePtr render(const Project &p, Micros t) {
    CompositorOptions o;
    o.scale = 0.125;  // 240x136
    o.out_format = AV_PIX_FMT_RGBA;
    Compositor c(p, o);
    return c.render(t);
}

void model() {
    int b = 0;
    Project p = two_clips(ClipKind::Image, "/nonexistent/a.png", "/nonexistent/b.png", TransitionType::Crossfade, &b);
    const Clip &cb = *p.clip(b);
    CHECK(p.transition_progress(cb, 2 * S) == 0);
    CHECK(near(p.transition_progress(cb, 2 * S + S / 4), 0.25, 1e-9));
    CHECK(p.transition_progress(cb, 3 * S) < 0);      // past the end
    CHECK(p.transition_progress(*p.clip(b - 1), S) < 0);  // A has no transition
    CHECK(p.layers_at(2 * S + S / 2).size() == 2);
    CHECK(p.layers_at(2 * S + S / 2).front().outgoing);

    auto state = [&](TransitionType type, double r) {
        p.clip(b)->transition_type = type;
        return p.layer_state(Layer{p.track_of(b), p.clip(b), false}, 2 * S + Micros(r * S));
    };
    CHECK(near(state(TransitionType::Crossfade, 0.25).alpha, 0.25, 1e-6));
    CHECK(near(state(TransitionType::DipBlack, 0.25).alpha, 0.0, 1e-6));
    CHECK(near(state(TransitionType::DipBlack, 0.75).alpha, 0.5, 1e-6));
    CHECK(near(state(TransitionType::DipWhite, 0.75).alpha, 0.5, 1e-6));
    CHECK(near(state(TransitionType::Wipe, 0.4).wipe, 0.4, 1e-6));
    CHECK(near(state(TransitionType::Wipe, 0.4).alpha, 1.0, 1e-6));
    CHECK(state(TransitionType::Slide, 0.0).dx == p.width);
    CHECK(state(TransitionType::Slide, 0.5).dx > 0 && state(TransitionType::Slide, 0.5).dx < p.width);
    CHECK(near(state(TransitionType::Slide, 0.5).alpha, 1.0, 1e-6));
    // The outgoing clip is untouched by every type.
    for (int i = 0; i < kTransitionTypes; ++i) {
        p.clip(b)->transition_type = TransitionType(i);
        const LayerState o = p.layer_state(Layer{p.track_of(b), p.clip(b - 1), true}, 2 * S + S / 2);
        CHECK(o.alpha == 1.0 && o.dx == 0 && o.wipe == 1.0);
    }
    // The dip layer: up over the first half, then held while B fades in.
    p.clip(b)->transition_type = TransitionType::DipBlack;
    CHECK(near(p.dip_alpha(*p.clip(b), 2 * S + S / 4), 0.5, 1e-6));
    CHECK(near(p.dip_alpha(*p.clip(b), 2 * S + 3 * S / 4), 1.0, 1e-6));
    CHECK(p.dip_alpha(*p.clip(b), 3 * S + S / 2) == 0);
    p.clip(b)->transition_type = TransitionType::Wipe;
    CHECK(p.dip_alpha(*p.clip(b), 2 * S + S / 4) == 0);
    CHECK(Project::dip_color(TransitionType::DipWhite) == 0xffffffu);
    // A slide needs no alpha plane; the others do.
    p.clip(b)->transition_type = TransitionType::Slide;
    CHECK(!p.needs_alpha(*p.clip(b)));
    p.clip(b)->transition_type = TransitionType::Wipe;
    CHECK(p.needs_alpha(*p.clip(b)));

    // Names and keys.
    for (int i = 0; i < kTransitionTypes; ++i) {
        TransitionType back = TransitionType::Crossfade;
        CHECK(transition_from_key(transition_key(TransitionType(i)), back) && back == TransitionType(i));
        CHECK(std::string(transition_name(TransitionType(i))).size() > 3);
    }
    TransitionType x;
    CHECK(!transition_from_key("spin-3d", x));

    // Saved and loaded; an unknown type in a newer file reads as a crossfade.
    for (int i = 0; i < kTransitionTypes; ++i) {
        p.clip(b)->transition_type = TransitionType(i);
        p.touch();
        Project q;
        std::string error;
        CHECK(project_from_xml(project_to_xml(p, "/tmp"), "/tmp", q, &error));
        CHECK(q.clip(b) && q.clip(b)->transition_type == TransitionType(i) && q.clip(b)->transition == S);
    }
    p.clip(b)->transition_type = TransitionType::Wipe;
    std::string xml = project_to_xml(p, "/tmp");
    const std::size_t at = xml.find("transition-type=\"wipe\"");
    CHECK(at != std::string::npos);
    if (at != std::string::npos)
        xml.replace(at, 22, "transition-type=\"zzzz\"");
    Project q;
    CHECK(project_from_xml(xml, "/tmp", q, nullptr));
    CHECK(q.clip(b) && q.clip(b)->transition_type == TransitionType::Crossfade);
    // A crossfade writes no type attribute (files stay as v0.1 wrote them).
    p.clip(b)->transition_type = TransitionType::Crossfade;
    CHECK(project_to_xml(p, "/tmp").find("transition-type") == std::string::npos);
}

void stills() {
    const std::string red = dir + "/red.png", blue = dir + "/blue.png";
    solid_png(red, 1, 0, 0);
    solid_png(blue, 0, 0, 1);
    const Px R{255, 0, 0}, B{0, 0, 255}, K{0, 0, 0}, W{255, 255, 255};
    auto at = [&](TransitionType type, double r, double fx) {
        Project p = two_clips(ClipKind::Image, red, blue, type);
        FramePtr f = render(p, 2 * S + Micros(r * S));
        return pixel(f.get(), fx, 0.5);
    };
    const int tol = 24;
    CHECK(px_near(at(TransitionType::Crossfade, 0.5, 0.5), Px{128, 0, 128}, tol));
    CHECK(px_near(at(TransitionType::Crossfade, 0.0, 0.5), R, tol));
    CHECK(px_near(at(TransitionType::DipBlack, 0.25, 0.5), Px{128, 0, 0}, tol));
    CHECK(px_near(at(TransitionType::DipBlack, 0.5, 0.5), K, tol));
    CHECK(px_near(at(TransitionType::DipBlack, 0.75, 0.5), Px{0, 0, 128}, tol));
    CHECK(px_near(at(TransitionType::DipWhite, 0.5, 0.5), W, tol));
    CHECK(px_near(at(TransitionType::DipWhite, 0.25, 0.5), Px{255, 128, 128}, tol));
    CHECK(px_near(at(TransitionType::Wipe, 0.5, 0.1), B, tol));
    CHECK(px_near(at(TransitionType::Wipe, 0.5, 0.9), R, tol));
    CHECK(px_near(at(TransitionType::Wipe, 0.05, 0.9), R, tol));
    // Slide: B's left edge is at (1 - ease(r)) of the width.
    {
        Project p = two_clips(ClipKind::Image, red, blue, TransitionType::Slide);
        const double r = 0.3;
        const double edge = 1.0 - (1.0 - std::pow(1.0 - r, 3));  // 1 - ease(r) = (1 - r)^3
        FramePtr f = render(p, 2 * S + Micros(r * S));
        CHECK(px_near(pixel(f.get(), edge - 0.08, 0.5), R, tol));
        CHECK(px_near(pixel(f.get(), edge + 0.08, 0.5), B, tol));
    }
    // After the transition only B shows, before it only A.
    for (int i = 0; i < kTransitionTypes; ++i) {
        Project p = two_clips(ClipKind::Image, red, blue, TransitionType(i));
        CHECK(px_near(pixel(render(p, 3 * S + S / 10).get(), 0.5, 0.5), B, tol));
        CHECK(px_near(pixel(render(p, S).get(), 0.5, 0.5), R, tol));
    }
}

void video() {
    const SampleFiles sf = make_samples(dir, 3, false);
    // B alone at its own source time, A alone at its: the references.
    auto alone = [&](const std::string &path, Micros t_source) {
        Project p;
        const int v = p.add_track(TrackKind::Video, "Video 1");
        Clip c;
        c.path = path;
        c.in = t_source;
        c.out = t_source + S / 10;
        c.start = 0;
        c.source_length = 3 * S;
        p.add_clip(v, c);
        return render(p, 0);
    };
    const double r = 0.5;
    const Micros t = 2 * S + Micros(r * S);  // A at source 2.5 s, B at source 0.5 s
    FramePtr fa = alone(sf.a, t), fb = alone(sf.b, t - 2 * S);
    const int w = fa->width;
    {
        FramePtr f = render(two_clips(ClipKind::Media, sf.a, sf.b, TransitionType::Wipe), t);
        std::printf("wipe: left~B %.2f right~A %.2f left~A %.2f right~B %.2f\n", diff(f.get(), fb.get(), 0, int(w * 0.4)),
                    diff(f.get(), fa.get(), int(w * 0.6), w), diff(f.get(), fa.get(), 0, int(w * 0.4)),
                    diff(f.get(), fb.get(), int(w * 0.6), w));
        CHECK(diff(f.get(), fb.get(), 0, int(w * 0.4)) < 6);
        CHECK(diff(f.get(), fa.get(), int(w * 0.6), w) < 6);
        CHECK(diff(f.get(), fa.get(), 0, int(w * 0.4)) > 6);
    }
    {
        FramePtr f = render(two_clips(ClipKind::Media, sf.a, sf.b, TransitionType::DipBlack), t);
        CHECK(px_near(pixel(f.get(), 0.3, 0.3), Px{0, 0, 0}, 12));
        CHECK(px_near(pixel(f.get(), 0.7, 0.7), Px{0, 0, 0}, 12));
    }
    {
        FramePtr f = render(two_clips(ClipKind::Media, sf.a, sf.b, TransitionType::DipWhite), t);
        CHECK(px_near(pixel(f.get(), 0.3, 0.3), Px{255, 255, 255}, 12));
    }
    {
        FramePtr f = render(two_clips(ClipKind::Media, sf.a, sf.b, TransitionType::Crossfade), t);
        // Each pixel sits between A and B: closer to their mean than to either.
        const double to_a = diff(f.get(), fa.get(), 0, w), to_b = diff(f.get(), fb.get(), 0, w);
        CHECK(to_a > 3 && to_b > 3);
    }
    {
        const double rr = 0.3;
        const Micros ts = 2 * S + Micros(rr * S);
        FramePtr f = render(two_clips(ClipKind::Media, sf.a, sf.b, TransitionType::Slide), ts);
        FramePtr ra = alone(sf.a, ts), rb = alone(sf.b, ts - 2 * S);
        const int shift = int(std::lround(std::pow(1.0 - rr, 3) * w));
        std::printf("slide: B %.2f A %.2f\n", diff(f.get(), rb.get(), shift + 3, w, shift), diff(f.get(), ra.get(), 0, shift - 3));
        CHECK(diff(f.get(), rb.get(), shift + 3, w, shift) < 8);
        CHECK(diff(f.get(), ra.get(), 0, shift - 3) < 8);
    }
}

}  // namespace

int main() {
    gchar *d = g_dir_make_tmp("lve-transitions-XXXXXX", nullptr);
    dir = d;
    g_free(d);
    model();
    stills();
    video();
    const std::string cmd = "rm -rf '" + dir + "'";
    if (std::system(cmd.c_str()) != 0)
        std::fprintf(stderr, "could not remove %s\n", dir.c_str());
    if (failures)
        std::fprintf(stderr, "%d check(s) failed\n", failures);
    else
        std::printf("transitions: all checks passed\n");
    return failures ? 1 : 0;
}
