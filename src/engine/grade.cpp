// SPDX-License-Identifier: GPL-3.0-or-later

#include "grade.hpp"

#include "analyzer.hpp"
#include "colour.hpp"
#include "media.hpp"

#include <glib.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <functional>
#include <thread>
#include <vector>

namespace lve {

// ---------------------------------------------------------------- Grade

bool Grade::grade_identity() const {
    for (int i = 0; i < 4; ++i)
        if (lift[i] != 0 || gamma[i] != 0 || gain[i] != 0 || !curves[i].empty())
            return false;
    return temperature == 0 && tint == 0 && contrast == 1.0 && saturation == 1.0;
}

bool Grade::identity() const { return !enabled || ((lut.empty() || lut_mix <= 0) && grade_identity()); }

bool Grade::operator==(const Grade &o) const {
    for (int i = 0; i < 4; ++i)
        if (lift[i] != o.lift[i] || gamma[i] != o.gamma[i] || gain[i] != o.gain[i] || curves[i] != o.curves[i])
            return false;
    return lut == o.lut && lut_mix == o.lut_mix && temperature == o.temperature && tint == o.tint &&
           contrast == o.contrast && pivot == o.pivot && saturation == o.saturation && enabled == o.enabled;
}

// ---------------------------------------------------------------- .cube

void Lut3D::apply(const double in[3], double out[3]) const {
    double p[3];
    for (int c = 0; c < 3; ++c) {
        const double span = dmax[c] - dmin[c];
        double v = in[c];
        if (!std::isfinite(v))
            v = 0;
        if (std::isfinite(span) && span > 0 && std::isfinite(dmin[c]))
            v = (v - dmin[c]) / span;
        p[c] = std::clamp(std::isfinite(v) ? v : 0.0, 0.0, 1.0);
    }
    if (size1 > 1) {
        for (int c = 0; c < 3; ++c) {
            const double f = p[c] * (size1 - 1);
            const int i0 = std::clamp(int(f), 0, size1 - 2);
            const double t = f - i0;
            out[c] = table1[std::size_t(i0) * 3 + c] * (1 - t) + table1[std::size_t(i0 + 1) * 3 + c] * t;
        }
        return;
    }
    if (size < 2) {
        for (int c = 0; c < 3; ++c)
            out[c] = in[c];
        return;
    }
    const int n = size;
    int i0[3];
    double t[3];
    for (int c = 0; c < 3; ++c) {
        const double f = p[c] * (n - 1);
        i0[c] = std::clamp(int(f), 0, n - 2);
        t[c] = f - i0[c];
    }
    auto at = [&](int r, int g, int b, int c) { return rgb[(std::size_t(b) * n * n + std::size_t(g) * n + r) * 3 + c]; };
    for (int c = 0; c < 3; ++c) {
        double v = 0;
        for (int k = 0; k < 8; ++k) {
            const int dr = k & 1, dg = (k >> 1) & 1, db = (k >> 2) & 1;
            const double w = (dr ? t[0] : 1 - t[0]) * (dg ? t[1] : 1 - t[1]) * (db ? t[2] : 1 - t[2]);
            v += w * at(i0[0] + dr, i0[1] + dg, i0[2] + db, c);
        }
        out[c] = v;
    }
}

void Lut3D::apply_tetra(const double in[3], double out[3]) const {
    if (size1 > 1 || size < 2) {
        apply(in, out);
        return;
    }
    const int n = size;
    const float *tab = rgb.data();
    const int n2 = n * n;
    auto at = [&](int r, int g, int b) { return tab + (b * n2 + g * n + r) * 3; };
    auto norm = [&](double v, int c) {
        if (!std::isfinite(v))
            v = 0;
        const double span = dmax[c] - dmin[c];
        if (std::isfinite(span) && span > 0 && std::isfinite(dmin[c]))
            v = (v - dmin[c]) / span;
        if (!std::isfinite(v))
            v = 0;
        return float(std::clamp(v, 0.0, 1.0));
    };
    float p0 = norm(in[0], 0), p1 = norm(in[1], 1), p2 = norm(in[2], 2);
    const float f0 = p0 * (n - 1), f1 = p1 * (n - 1), f2 = p2 * (n - 1);
    const int r0 = std::clamp(int(f0), 0, n - 2), g0 = std::clamp(int(f1), 0, n - 2), b0 = std::clamp(int(f2), 0, n - 2);
    const float dr = f0 - r0, dg = f1 - g0, db = f2 - b0;
    const float *c000 = at(r0, g0, b0);
    const float *c111 = at(r0 + 1, g0 + 1, b0 + 1);
    const float *a = nullptr, *b = nullptr;
    float w1 = 0, w2 = 0, w3 = 0;
    if (dr >= dg) {
        if (dg >= db) {
            a = at(r0 + 1, g0, b0);
            b = at(r0 + 1, g0 + 1, b0);
            w1 = dr;
            w2 = dg;
            w3 = db;
        } else if (dr >= db) {
            a = at(r0 + 1, g0, b0);
            b = at(r0 + 1, g0, b0 + 1);
            w1 = dr;
            w2 = db;
            w3 = dg;
        } else {
            a = at(r0, g0, b0 + 1);
            b = at(r0 + 1, g0, b0 + 1);
            w1 = db;
            w2 = dr;
            w3 = dg;
        }
    } else {
        if (dr >= db) {
            a = at(r0, g0 + 1, b0);
            b = at(r0 + 1, g0 + 1, b0);
            w1 = dg;
            w2 = dr;
            w3 = db;
        } else if (dg >= db) {
            a = at(r0, g0 + 1, b0);
            b = at(r0, g0 + 1, b0 + 1);
            w1 = dg;
            w2 = db;
            w3 = dr;
        } else {
            a = at(r0, g0, b0 + 1);
            b = at(r0, g0 + 1, b0 + 1);
            w1 = db;
            w2 = dg;
            w3 = dr;
        }
    }
    for (int c = 0; c < 3; ++c)
        out[c] = c000[c] + w1 * (a[c] - c000[c]) + w2 * (b[c] - a[c]) + w3 * (c111[c] - b[c]);
}

bool load_cube(const std::string &path, Lut3D &out, std::string *error) {
    auto fail = [&](const std::string &why) {
        if (error)
            *error = why;
        return false;
    };
    std::ifstream in(path);
    if (!in)
        return fail("cannot read " + path);
    Lut3D l;
    std::string line;
    std::vector<float> vals;
    while (std::getline(in, line)) {
        const auto hash = line.find('#');
        if (hash != std::string::npos)
            line.erase(hash);
        std::istringstream ss(line);
        std::string key;
        if (!(ss >> key))
            continue;
        if (key == "TITLE")
            continue;
        if (key == "LUT_3D_SIZE") {
            ss >> l.size;
            if (l.size < 2 || l.size > 256)
                return fail("unsupported LUT size");
        } else if (key == "LUT_1D_SIZE") {
            ss >> l.size1;
            if (l.size1 < 2 || l.size1 > 65536)
                return fail("unsupported 1D LUT size");
        } else if (key == "DOMAIN_MIN") {
            ss >> l.dmin[0] >> l.dmin[1] >> l.dmin[2];
        } else if (key == "DOMAIN_MAX") {
            ss >> l.dmax[0] >> l.dmax[1] >> l.dmax[2];
        } else if (key == "LUT_1D_INPUT_RANGE" || key == "LUT_3D_INPUT_RANGE") {
            float a = 0, b = 1;
            ss >> a >> b;
            for (int c = 0; c < 3; ++c) {
                l.dmin[c] = a;
                l.dmax[c] = b;
            }
        } else {
            // A data row: three numbers.
            float r = 0, g = 0, b = 0;
            std::istringstream row(line);
            if (!(row >> r >> g >> b))
                continue;  // unknown keyword
            if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b))
                return fail("the LUT has a non-finite entry");
            vals.push_back(r);
            vals.push_back(g);
            vals.push_back(b);
        }
    }
    for (int c = 0; c < 3; ++c) {
        if (!std::isfinite(l.dmin[c]) || !std::isfinite(l.dmax[c]) || !(l.dmax[c] > l.dmin[c]))
            return fail("the LUT domain is not a finite increasing range");
    }
    if (l.size > 0) {
        if (vals.size() != std::size_t(l.size) * l.size * l.size * 3)
            return fail("the LUT has the wrong number of entries");
        l.rgb = std::move(vals);
        l.size1 = 0;
    } else if (l.size1 > 0) {
        if (vals.size() != std::size_t(l.size1) * 3)
            return fail("the LUT has the wrong number of entries");
        l.table1 = std::move(vals);
    } else {
        return fail("not a .cube LUT (no LUT_3D_SIZE)");
    }
    out = std::move(l);
    return true;
}

namespace {

struct CubeEntry {
    std::string stamp;
    std::shared_ptr<const Lut3D> lut;
    std::uint64_t used = 0;
};
std::mutex g_cube_mutex;
std::map<std::string, CubeEntry> g_cubes;
std::uint64_t g_cube_tick = 0;

// Same-second replacements keep st_mtime; include nsec, inode and device so
// an overwrite or atomic rename invalidates cached_cube / cube_lut_ram.
std::string cube_stat_stamp(const struct stat &st) {
    return std::to_string(static_cast<long long>(st.st_mtim.tv_sec)) + "|" +
           std::to_string(static_cast<long long>(st.st_mtim.tv_nsec)) + "|" +
           std::to_string(static_cast<long long>(st.st_size)) + "|" +
           std::to_string(static_cast<unsigned long long>(st.st_dev)) + "|" +
           std::to_string(static_cast<unsigned long long>(st.st_ino));
}

}  // namespace

std::size_t cube_cache_entries() {
    std::lock_guard<std::mutex> lock(g_cube_mutex);
    return g_cubes.size();
}

bool lut_readable(const std::string &path, std::string *error) {
    if (path.empty())
        return true;
    return bool(cached_cube(path, error));
}

std::shared_ptr<const Lut3D> cached_cube(const std::string &path, std::string *error) {
    auto &m = g_cube_mutex;
    auto &cache = g_cubes;
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        if (error)
            *error = "cannot find " + path;
        return nullptr;
    }
    const std::string stamp = cube_stat_stamp(st);
    std::lock_guard<std::mutex> lock(m);
    auto it = cache.find(path);
    if (it != cache.end() && it->second.stamp == stamp) {
        it->second.used = ++g_cube_tick;
        return it->second.lut;
    }
    auto l = std::make_shared<Lut3D>();
    if (!load_cube(path, *l, error))
        return nullptr;
    cache[path] = {stamp, l, ++g_cube_tick};
    // Keep the most recently used few; anything still in use lives on in
    // its shared_ptr.
    while (cache.size() > kCubeCacheSize) {
        auto oldest = cache.begin();
        for (auto i = cache.begin(); i != cache.end(); ++i)
            if (i->second.used < oldest->second.used)
                oldest = i;
        cache.erase(oldest);
    }
    return l;
}

// ---------------------------------------------------------------- grade

double curve_eval(const std::vector<std::pair<double, double>> &in, double x) {
    if (in.empty())
        return x;
    std::vector<std::pair<double, double>> p = in;
    std::sort(p.begin(), p.end());
    if (p.front().first > 1e-6)
        p.insert(p.begin(), {0.0, 0.0});
    if (p.back().first < 1 - 1e-6)
        p.push_back({1.0, 1.0});
    const std::size_t n = p.size();
    if (x <= p.front().first)
        return p.front().second;
    if (x >= p.back().first)
        return p.back().second;
    // Fritsch-Carlson monotone cubic.
    std::vector<double> d(n - 1), m(n);
    for (std::size_t i = 0; i + 1 < n; ++i) {
        const double h = std::max(1e-9, p[i + 1].first - p[i].first);
        d[i] = (p[i + 1].second - p[i].second) / h;
    }
    m[0] = d[0];
    m[n - 1] = d[n - 2];
    for (std::size_t i = 1; i + 1 < n; ++i)
        m[i] = d[i - 1] * d[i] <= 0 ? 0 : (d[i - 1] + d[i]) / 2;
    for (std::size_t i = 0; i + 1 < n; ++i) {
        if (d[i] == 0) {
            m[i] = m[i + 1] = 0;
            continue;
        }
        const double a = m[i] / d[i], b = m[i + 1] / d[i], s = a * a + b * b;
        if (s > 9) {
            const double t = 3 / std::sqrt(s);
            m[i] = t * a * d[i];
            m[i + 1] = t * b * d[i];
        }
    }
    std::size_t i = 0;
    while (i + 2 < n && x > p[i + 1].first)
        ++i;
    const double h = p[i + 1].first - p[i].first, t = (x - p[i].first) / h;
    const double t2 = t * t, t3 = t2 * t;
    return (2 * t3 - 3 * t2 + 1) * p[i].second + (t3 - 2 * t2 + t) * h * m[i] + (-2 * t3 + 3 * t2) * p[i + 1].second +
           (t3 - t2) * h * m[i + 1];
}

namespace {

// A wheel's colour offset: the point (x, y) in the wheel as a zero-sum RGB
// offset (hue = angle, strength = distance).
void wheel_rgb(const double w[4], double out[3]) {
    const double r = std::min(1.0, std::hypot(w[0], w[1]));
    const double a = std::atan2(w[1], w[0]);
    for (int c = 0; c < 3; ++c)
        out[c] = r * std::cos(a - c * 2.0 * M_PI / 3.0);
}

}  // namespace

void grade_rgb(const Grade &g, const Lut3D *lut, double v[3]) {
    if (lut && g.lut_mix > 0) {
        double o[3];
        lut->apply(v, o);
        for (int c = 0; c < 3; ++c)
            v[c] = v[c] + (o[c] - v[c]) * std::clamp(g.lut_mix, 0.0, 1.0);
    }
    if (g.grade_identity())
        return;
    // White balance: warm raises red and lowers blue; tint moves green.
    const double t = g.temperature / 100.0, n = g.tint / 100.0;
    v[0] *= 1 + 0.18 * t;
    v[2] *= 1 - 0.18 * t;
    v[1] *= 1 - 0.12 * n;
    double lw[3], gw[3], kw[3];
    wheel_rgb(g.lift, lw);
    wheel_rgb(g.gamma, gw);
    wheel_rgb(g.gain, kw);
    for (int c = 0; c < 3; ++c) {
        const double lift = g.lift[3] + 0.25 * lw[c];
        const double gain = 1 + g.gain[3] + 0.5 * kw[c];
        const double gam = g.gamma[3] + 0.5 * gw[c];
        double x = lift + (gain - lift) * v[c];
        x = std::max(0.0, x);
        x = std::pow(x, std::pow(2.0, -gam));
        x = (x - g.pivot) * g.contrast + g.pivot;
        v[c] = x;
    }
    const double y = 0.2126 * v[0] + 0.7152 * v[1] + 0.0722 * v[2];
    for (int c = 0; c < 3; ++c)
        v[c] = y + (v[c] - y) * g.saturation;
    for (int c = 0; c < 3; ++c) {
        double x = std::clamp(v[c], 0.0, 1.0);
        if (!g.curves[0].empty())
            x = curve_eval(g.curves[0], x);
        if (!g.curves[c + 1].empty())
            x = curve_eval(g.curves[c + 1], x);
        v[c] = x;
    }
    for (int c = 0; c < 3; ++c)
        v[c] = std::clamp(v[c], 0.0, 1.0);
}

bool write_cube(const std::string &path, int n, const std::function<void(double rgb[3])> &fn) {
    std::string s;
    s.reserve(std::size_t(n) * n * n * 28 + 64);
    s += "# Lunduke Video Editor grade\nLUT_3D_SIZE " + std::to_string(n) + "\n";
    char buf[96];
    for (int b = 0; b < n; ++b)
        for (int g = 0; g < n; ++g)
            for (int r = 0; r < n; ++r) {
                double v[3] = {double(r) / (n - 1), double(g) / (n - 1), double(b) / (n - 1)};
                fn(v);
                std::snprintf(buf, sizeof buf, "%.6f %.6f %.6f\n", v[0], v[1], v[2]);
                s += buf;
            }
    const std::string tmp = path + ".part";
    if (!g_file_set_contents(tmp.c_str(), s.data(), gssize(s.size()), nullptr))
        return false;
    return g_rename(tmp.c_str(), path.c_str()) == 0;
}

std::string bake_grade(const Grade &g, std::string *error) {
    if (g.identity())
        return {};
    std::shared_ptr<const Lut3D> lut;
    std::string id = "g2|";
    if (!g.lut.empty() && g.lut_mix > 0) {
        lut = cached_cube(g.lut, error);
        if (!lut && g.grade_identity())
            return {};
        // A missing LUT leaves the rest of the grade working.
        struct stat st {};
        ::stat(g.lut.c_str(), &st);
        id += g.lut + "|" + cube_stat_stamp(st) + "|";
    }
    char buf[512];
    std::snprintf(buf, sizeof buf, "%.6f|%.6f %.6f %.6f %.6f|%.6f %.6f %.6f %.6f|%.6f %.6f %.6f %.6f|%.4f %.4f %.4f %.4f %.4f",
                  g.lut_mix, g.lift[0], g.lift[1], g.lift[2], g.lift[3], g.gamma[0], g.gamma[1], g.gamma[2], g.gamma[3],
                  g.gain[0], g.gain[1], g.gain[2], g.gain[3], g.temperature, g.tint, g.contrast, g.pivot, g.saturation);
    id += buf;
    for (const auto &c : g.curves) {
        id += "|";
        for (const auto &pt : c)
            id += std::to_string(pt.first) + "," + std::to_string(pt.second) + ";";
    }
    gchar *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA1, id.c_str(), -1);
    const std::string path = cache_dir("grades") + "/" + std::string(sum).substr(0, 24) + ".cube";
    g_free(sum);
    if (g_file_test(path.c_str(), G_FILE_TEST_EXISTS))
        return path;
    const Lut3D *lp = lut.get();
    // Written aside and renamed, so a preview and an export baking the same
    // grade at once never read half a file.
    static std::atomic<unsigned> serial{0};
    const std::string tmp = path + ".tmp" + std::to_string(::getpid()) + "-" + std::to_string(serial++);
    if (!write_cube(tmp, 33, [&](double v[3]) { grade_rgb(g, lp, v); }) || g_rename(tmp.c_str(), path.c_str()) != 0) {
        g_unlink(tmp.c_str());
        if (error)
            *error = "cannot write " + path;
        return {};
    }
    return path;
}

std::string graph_escape(const std::string &v) {
    // Two levels: the option parser (\, ', :) and the graph parser
    // (\, ', [, ], ',', ;).
    std::string a;
    for (char ch : v) {
        if (ch == '\\' || ch == '\'' || ch == ':')
            a += '\\';
        a += ch;
    }
    std::string b;
    for (char ch : a) {
        if (ch == '\\' || ch == '\'' || ch == '[' || ch == ']' || ch == ',' || ch == ';')
            b += '\\';
        b += ch;
    }
    return b;
}

std::string lut_filter(const std::string &cube, AVPixelFormat work) {
    if (cube.empty())
        return {};
    // A LUT that cannot be read is left out (and said once), rather than
    // taking the whole picture offline.
    std::string err;
    std::shared_ptr<const Lut3D> l = cached_cube(cube, &err);
    if (!l) {
        static std::mutex m;
        static std::set<std::string> said;
        std::lock_guard<std::mutex> lk(m);
        if (said.insert(cube).second)
            std::fprintf(stderr, "lunduke-video-editor: LUT not used: %s (%s)\n", cube.c_str(), err.c_str());
        return {};
    }
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(work);
    const bool deep = d && d->comp[0].depth > 8;
    const std::string apply = l->size1 > 0 ? "lut1d=file=" + graph_escape(cube) + ":interp=linear"
                                           : "lut3d=file=" + graph_escape(cube) + ":interp=tetrahedral";
    return working_to_rgb() + ",format=" + (deep ? "gbrp16le" : "gbrp") + "," + apply + "," + rgb_to_working() +
           ",format=" + av_get_pix_fmt_name(work);
}

std::string grade_filter(const Grade &g, AVPixelFormat work) {
    if (g.identity())
        return {};
    // A LUT on its own goes to lut3d as it is.
    if (g.grade_identity() && g.lut_mix >= 1.0)
        return lut_filter(g.lut, work);
    const std::string baked = bake_grade(g);
    return lut_filter(baked, work);
}

namespace {

std::string grade_ram_key(const Grade &g) {
    std::string id = "g2|";
    if (!g.lut.empty() && g.lut_mix > 0) {
        struct stat st {};
        ::stat(g.lut.c_str(), &st);
        id += g.lut + "|" + cube_stat_stamp(st) + "|";
    }
    char buf[512];
    std::snprintf(buf, sizeof buf, "%.6f|%.6f %.6f %.6f %.6f|%.6f %.6f %.6f %.6f|%.6f %.6f %.6f %.6f|%.4f %.4f %.4f %.4f %.4f",
                  g.lut_mix, g.lift[0], g.lift[1], g.lift[2], g.lift[3], g.gamma[0], g.gamma[1], g.gamma[2], g.gamma[3],
                  g.gain[0], g.gain[1], g.gain[2], g.gain[3], g.temperature, g.tint, g.contrast, g.pivot, g.saturation);
    id += buf;
    for (const auto &c : g.curves) {
        id += "|";
        for (const auto &pt : c)
            id += std::to_string(pt.first) + "," + std::to_string(pt.second) + ";";
    }
    id += g.enabled ? "|1" : "|0";
    return id;
}

std::shared_ptr<Lut3D> resample_lut(const Lut3D &src, int n) {
    auto out = std::make_shared<Lut3D>();
    out->size = n;
    out->rgb.resize(std::size_t(n) * n * n * 3);
    for (int b = 0; b < n; ++b)
        for (int g = 0; g < n; ++g)
            for (int r = 0; r < n; ++r) {
                double in[3] = {double(r) / (n - 1), double(g) / (n - 1), double(b) / (n - 1)};
                double o[3];
                src.apply_tetra(in, o);
                const std::size_t i = (std::size_t(b) * n * n + std::size_t(g) * n + r) * 3;
                out->rgb[i] = float(o[0]);
                out->rgb[i + 1] = float(o[1]);
                out->rgb[i + 2] = float(o[2]);
            }
    return out;
}

std::mutex g_ram_mutex;
std::map<std::string, std::shared_ptr<const Lut3D>> g_ram_luts;

}  // namespace

std::shared_ptr<const Lut3D> bake_lut_ram(const Grade &g, std::string *error) {
    if (g.identity())
        return nullptr;
    const std::string key = grade_ram_key(g);
    {
        std::lock_guard<std::mutex> lock(g_ram_mutex);
        auto it = g_ram_luts.find(key);
        if (it != g_ram_luts.end())
            return it->second;
    }
    std::shared_ptr<const Lut3D> lut;
    if (!g.lut.empty() && g.lut_mix > 0) {
        lut = cached_cube(g.lut, error);
        if (!lut && g.grade_identity())
            return nullptr;
    }
    auto baked = std::make_shared<Lut3D>();
    baked->size = kGradeLutSize;
    baked->rgb.resize(std::size_t(kGradeLutSize) * kGradeLutSize * kGradeLutSize * 3);
    const Lut3D *lp = lut.get();
    const int n = kGradeLutSize;
    for (int b = 0; b < n; ++b)
        for (int gch = 0; gch < n; ++gch)
            for (int r = 0; r < n; ++r) {
                double v[3] = {double(r) / (n - 1), double(gch) / (n - 1), double(b) / (n - 1)};
                grade_rgb(g, lp, v);
                const std::size_t i = (std::size_t(b) * n * n + std::size_t(gch) * n + r) * 3;
                baked->rgb[i] = float(v[0]);
                baked->rgb[i + 1] = float(v[1]);
                baked->rgb[i + 2] = float(v[2]);
            }
    std::lock_guard<std::mutex> lock(g_ram_mutex);
    if (g_ram_luts.size() > 32)
        g_ram_luts.clear();
    g_ram_luts[key] = baked;
    return baked;
}

void yuv709_to_rgb(int Y, int U, int V, double rgb[3]) {
    const double y = 1.1643 * (Y / 255.0 - 0.062745);
    const double u = U / 255.0 - 0.5;
    const double v = V / 255.0 - 0.5;
    rgb[0] = std::clamp(y + 1.7927 * v, 0.0, 1.0);
    rgb[1] = std::clamp(y - 0.2132 * u - 0.5329 * v, 0.0, 1.0);
    rgb[2] = std::clamp(y + 2.1124 * u, 0.0, 1.0);
}

void rgb_to_yuv709(const double rgb[3], int &Y, int &U, int &V) {
    const double y = 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
    const double u = (rgb[2] - y) / 1.8556;
    const double v = (rgb[0] - y) / 1.5748;
    Y = std::clamp(int(std::lround((y * 219.0 / 255.0 + 16.0 / 255.0) * 255.0)), 0, 255);
    U = std::clamp(int(std::lround((u + 0.5) * 255.0)), 0, 255);
    V = std::clamp(int(std::lround((v + 0.5) * 255.0)), 0, 255);
}

std::shared_ptr<const Lut3D> cube_lut_ram(const std::string &path, std::string *error) {
    auto src = cached_cube(path, error);
    if (!src)
        return nullptr;
    if (src->size == kGradeLutSize && src->size1 == 0 && src->dmin[0] == 0 && src->dmax[0] == 1)
        return src;
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        if (error)
            *error = "cannot find " + path;
        return nullptr;
    }
    const std::string key = "cube|" + path + "|" + cube_stat_stamp(st) + "|" + std::to_string(src->size) + "|" +
                            std::to_string(src->size1);
    {
        std::lock_guard<std::mutex> lock(g_ram_mutex);
        auto it = g_ram_luts.find(key);
        if (it != g_ram_luts.end())
            return it->second;
    }
    auto baked = resample_lut(*src, kGradeLutSize);
    std::lock_guard<std::mutex> lock(g_ram_mutex);
    g_ram_luts[key] = baked;
    return baked;
}

std::shared_ptr<const Lut3D> fold_lut(const Lut3D *first, const Lut3D *second) {
    if (!first)
        return second ? resample_lut(*second, kGradeLutSize) : nullptr;
    if (!second)
        return first->size == kGradeLutSize && first->size1 == 0 ? std::shared_ptr<const Lut3D>(resample_lut(*first, kGradeLutSize))
                                                                : resample_lut(*first, kGradeLutSize);
    auto out = std::make_shared<Lut3D>();
    out->size = kGradeLutSize;
    out->rgb.resize(std::size_t(kGradeLutSize) * kGradeLutSize * kGradeLutSize * 3);
    const int n = kGradeLutSize;
    for (int b = 0; b < n; ++b)
        for (int g = 0; g < n; ++g)
            for (int r = 0; r < n; ++r) {
                double v[3] = {double(r) / (n - 1), double(g) / (n - 1), double(b) / (n - 1)};
                double mid[3], o[3];
                first->apply_tetra(v, mid);
                second->apply_tetra(mid, o);
                const std::size_t i = (std::size_t(b) * n * n + std::size_t(g) * n + r) * 3;
                out->rgb[i] = float(o[0]);
                out->rgb[i + 1] = float(o[1]);
                out->rgb[i + 2] = float(o[2]);
            }
    return out;
}

namespace {

void grade_rgb8_rows(AVFrame *f, const Lut3D &lut, int y0, int y1, int stride_px) {
    const int n = lut.size;
    const bool unit = lut.size1 < 2 && n >= 2 && lut.dmin[0] == 0 && lut.dmax[0] == 1 && lut.dmin[1] == 0 &&
                      lut.dmax[1] == 1 && lut.dmin[2] == 0 && lut.dmax[2] == 1;
    const float *tab = lut.rgb.data();
    const int n2 = n * n;
    const int scale = n > 1 ? n - 1 : 1;
    for (int y = y0; y < y1; ++y) {
        std::uint8_t *row = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
        for (int x = 0; x < f->width; ++x) {
            std::uint8_t *px = row + stride_px * x;
            if (!unit) {
                double rgb[3] = {px[0] / 255.0, px[1] / 255.0, px[2] / 255.0};
                double o[3];
                lut.apply_tetra(rgb, o);
                px[0] = std::uint8_t(std::clamp(int(o[0] * 255.0 + 0.5), 0, 255));
                px[1] = std::uint8_t(std::clamp(int(o[1] * 255.0 + 0.5), 0, 255));
                px[2] = std::uint8_t(std::clamp(int(o[2] * 255.0 + 0.5), 0, 255));
                continue;
            }
            const int r = px[0] * scale, g = px[1] * scale, b = px[2] * scale;
            const int r0 = std::min(n - 2, r / 255), g0 = std::min(n - 2, g / 255), b0 = std::min(n - 2, b / 255);
            const float dr = (r - r0 * 255) / 255.f, dg = (g - g0 * 255) / 255.f, db = (b - b0 * 255) / 255.f;
            auto at = [&](int rr, int gg, int bb) { return tab + (bb * n2 + gg * n + rr) * 3; };
            const float *c000 = at(r0, g0, b0);
            const float *c111 = at(r0 + 1, g0 + 1, b0 + 1);
            const float *a, *bb;
            float w1, w2, w3;
            if (dr >= dg) {
                if (dg >= db) {
                    a = at(r0 + 1, g0, b0);
                    bb = at(r0 + 1, g0 + 1, b0);
                    w1 = dr;
                    w2 = dg;
                    w3 = db;
                } else if (dr >= db) {
                    a = at(r0 + 1, g0, b0);
                    bb = at(r0 + 1, g0, b0 + 1);
                    w1 = dr;
                    w2 = db;
                    w3 = dg;
                } else {
                    a = at(r0, g0, b0 + 1);
                    bb = at(r0 + 1, g0, b0 + 1);
                    w1 = db;
                    w2 = dr;
                    w3 = dg;
                }
            } else if (dr >= db) {
                a = at(r0, g0 + 1, b0);
                bb = at(r0 + 1, g0 + 1, b0);
                w1 = dg;
                w2 = dr;
                w3 = db;
            } else if (dg >= db) {
                a = at(r0, g0 + 1, b0);
                bb = at(r0, g0 + 1, b0 + 1);
                w1 = dg;
                w2 = db;
                w3 = dr;
            } else {
                a = at(r0, g0, b0 + 1);
                bb = at(r0, g0 + 1, b0 + 1);
                w1 = db;
                w2 = dg;
                w3 = dr;
            }
            for (int c = 0; c < 3; ++c) {
                const float v = c000[c] + w1 * (a[c] - c000[c]) + w2 * (bb[c] - a[c]) + w3 * (c111[c] - bb[c]);
                px[c] = std::uint8_t(std::clamp(int(v * 255.f + 0.5f), 0, 255));
            }
        }
    }
}

void grade_rgb16_rows(AVFrame *f, const Lut3D &lut, int y0, int y1) {
    for (int y = y0; y < y1; ++y) {
        auto *row = reinterpret_cast<std::uint16_t *>(f->data[0] + std::ptrdiff_t(y) * f->linesize[0]);
        for (int x = 0; x < f->width; ++x) {
            double rgb[3] = {row[3 * x] / 65535.0, row[3 * x + 1] / 65535.0, row[3 * x + 2] / 65535.0};
            double o[3];
            lut.apply_tetra(rgb, o);
            row[3 * x] = std::uint16_t(std::clamp(int(std::lround(o[0] * 65535.0)), 0, 65535));
            row[3 * x + 1] = std::uint16_t(std::clamp(int(std::lround(o[1] * 65535.0)), 0, 65535));
            row[3 * x + 2] = std::uint16_t(std::clamp(int(std::lround(o[2] * 65535.0)), 0, 65535));
        }
    }
}

void parallel_rows(int height, const std::function<void(int, int)> &fn) {
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const int workers = height >= 240 ? int(std::clamp(hw, 1u, 8u)) : 1;
    if (workers <= 1) {
        fn(0, height);
        return;
    }
    std::vector<std::thread> pool;
    pool.reserve(std::size_t(workers));
    for (int w = 0; w < workers; ++w) {
        const int y0 = height * w / workers;
        const int y1 = height * (w + 1) / workers;
        pool.emplace_back([=, &fn] { fn(y0, y1); });
    }
    for (auto &th : pool)
        th.join();
}

// Split 4:2:0 work by chroma-row pairs so every even luma pair belongs to
// exactly one worker, with no gaps and no overlapping chroma writes.
void parallel_chroma_rows(int height, const std::function<void(int, int)> &fn) {
    const int pairs = std::max(1, (height + 1) / 2);
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const int workers = height >= 240 ? int(std::clamp(hw, 1u, 8u)) : 1;
    if (workers <= 1) {
        fn(0, height);
        return;
    }
    std::vector<std::thread> pool;
    pool.reserve(std::size_t(workers));
    for (int w = 0; w < workers; ++w) {
        const int p0 = pairs * w / workers;
        const int p1 = pairs * (w + 1) / workers;
        const int y0 = p0 * 2;
        const int y1 = std::min(height, p1 * 2);
        if (y0 < y1)
            pool.emplace_back([=, &fn] { fn(y0, y1); });
    }
    for (auto &th : pool)
        th.join();
}

struct LutSws {
    SwsContext *to_rgb = nullptr;
    SwsContext *to_src = nullptr;
    FramePtr rgb;
    int w = 0, h = 0;
    AVPixelFormat src = AV_PIX_FMT_NONE;
    AVPixelFormat rgb_fmt = AV_PIX_FMT_NONE;
    ~LutSws() {
        sws_freeContext(to_rgb);
        sws_freeContext(to_src);
    }
};

thread_local LutSws g_lut_sws;

inline int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

inline void yuv_to_rgb8(int Y, int U, int V, int &r, int &g, int &b, bool full) {
    // Integer BT.709. Limited matches the previous swscale path closely enough
    // for the 0.63 MAE budget; full range is JPEG YUV.
    if (full) {
        const int c = Y;
        const int d = U - 128;
        const int e = V - 128;
        r = clamp8((256 * c + 403 * e + 128) >> 8);
        g = clamp8((256 * c - 48 * d - 120 * e + 128) >> 8);
        b = clamp8((256 * c + 475 * d + 128) >> 8);
        return;
    }
    const int c = Y - 16;
    const int d = U - 128;
    const int e = V - 128;
    r = clamp8((298 * c + 459 * e + 128) >> 8);
    g = clamp8((298 * c - 55 * d - 136 * e + 128) >> 8);
    b = clamp8((298 * c + 541 * d + 128) >> 8);
}

inline void rgb_to_yuv8(int r, int g, int b, int &Y, int &U, int &V, bool full) {
    if (full) {
        Y = clamp8((77 * r + 150 * g + 29 * b + 128) >> 8);
        U = clamp8(((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128);
        V = clamp8(((128 * r - 107 * g - 21 * b + 128) >> 8) + 128);
        return;
    }
    Y = clamp8(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
    U = clamp8(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
    V = clamp8(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
}

void grade_rgb8_pixel(std::uint8_t *px, const Lut3D &lut) {
    // Same fast unit tetra as grade_rgb8_rows, for one RGB triple.
    const int n = lut.size;
    const bool unit = lut.size1 < 2 && n >= 2 && lut.dmin[0] == 0 && lut.dmax[0] == 1 && lut.dmin[1] == 0 &&
                      lut.dmax[1] == 1 && lut.dmin[2] == 0 && lut.dmax[2] == 1;
    if (!unit) {
        double rgb[3] = {px[0] / 255.0, px[1] / 255.0, px[2] / 255.0};
        double o[3];
        lut.apply_tetra(rgb, o);
        px[0] = std::uint8_t(std::clamp(int(o[0] * 255.0 + 0.5), 0, 255));
        px[1] = std::uint8_t(std::clamp(int(o[1] * 255.0 + 0.5), 0, 255));
        px[2] = std::uint8_t(std::clamp(int(o[2] * 255.0 + 0.5), 0, 255));
        return;
    }
    const float *tab = lut.rgb.data();
    const int n2 = n * n;
    const int scale = n > 1 ? n - 1 : 1;
    const int r = px[0] * scale, g = px[1] * scale, b = px[2] * scale;
    const int r0 = std::min(n - 2, r / 255), g0 = std::min(n - 2, g / 255), b0 = std::min(n - 2, b / 255);
    const float dr = (r - r0 * 255) / 255.f, dg = (g - g0 * 255) / 255.f, db = (b - b0 * 255) / 255.f;
    auto at = [&](int rr, int gg, int bb) { return tab + (bb * n2 + gg * n + rr) * 3; };
    const float *c000 = at(r0, g0, b0);
    const float *c111 = at(r0 + 1, g0 + 1, b0 + 1);
    const float *a, *bb;
    float w1, w2, w3;
    if (dr >= dg) {
        if (dg >= db) {
            a = at(r0 + 1, g0, b0);
            bb = at(r0 + 1, g0 + 1, b0);
            w1 = dr;
            w2 = dg;
            w3 = db;
        } else if (dr >= db) {
            a = at(r0 + 1, g0, b0);
            bb = at(r0 + 1, g0, b0 + 1);
            w1 = dr;
            w2 = db;
            w3 = dg;
        } else {
            a = at(r0, g0, b0 + 1);
            bb = at(r0 + 1, g0, b0 + 1);
            w1 = db;
            w2 = dr;
            w3 = dg;
        }
    } else if (dr >= db) {
        a = at(r0, g0 + 1, b0);
        bb = at(r0 + 1, g0 + 1, b0);
        w1 = dg;
        w2 = dr;
        w3 = db;
    } else if (dg >= db) {
        a = at(r0, g0 + 1, b0);
        bb = at(r0, g0 + 1, b0 + 1);
        w1 = dg;
        w2 = db;
        w3 = dr;
    } else {
        a = at(r0, g0, b0 + 1);
        bb = at(r0, g0 + 1, b0 + 1);
        w1 = db;
        w2 = dg;
        w3 = dr;
    }
    for (int c = 0; c < 3; ++c) {
        const float v = c000[c] + w1 * (a[c] - c000[c]) + w2 * (bb[c] - a[c]) + w3 * (c111[c] - bb[c]);
        px[c] = std::uint8_t(std::clamp(int(v * 255.f + 0.5f), 0, 255));
    }
}

// Cached YUV-domain grade. The RGB LUT is baked once into a 33^3 YUV grid
// (YUV→RGB→LUT→YUV at each node). The hot loop only tetra-interpolates
// (Y, U, V) to (Y', U', V'), with one chroma sample per 2×2 luma block.
struct YuvGradeLut {
    std::uint64_t key = 0;
    bool full = false;
    int n = 33;
    std::vector<std::uint8_t> tab;  // n^3 * 3, Y fastest, then U, then V
};

std::uint64_t lut_content_key(const Lut3D &lut, bool full) {
    std::uint64_t h = 1469598103934665603ull;
    auto mix = [&](std::uint64_t v) {
        h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    };
    mix(std::uint64_t(lut.size));
    mix(std::uint64_t(lut.size1));
    mix(full ? 1 : 0);
    for (int c = 0; c < 3; ++c) {
        mix(std::uint64_t(std::llround(double(lut.dmin[c]) * 1000000.0)));
        mix(std::uint64_t(std::llround(double(lut.dmax[c]) * 1000000.0)));
    }
    for (float v : lut.rgb) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof bits);
        mix(bits);
    }
    for (float v : lut.table1) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof bits);
        mix(bits);
    }
    return h;
}

thread_local YuvGradeLut g_yuv_lut;

const std::uint8_t *yuv_lut_at(const YuvGradeLut &L, int y, int u, int v) {
    return &L.tab[(std::size_t(v) * L.n * L.n + std::size_t(u) * L.n + y) * 3];
}

void bake_yuv_grade_lut(const Lut3D &lut, bool full, YuvGradeLut &out) {
    const int n = 33;
    out.key = lut_content_key(lut, full);
    out.full = full;
    out.n = n;
    out.tab.assign(std::size_t(n) * n * n * 3, 0);
    for (int vi = 0; vi < n; ++vi) {
        for (int ui = 0; ui < n; ++ui) {
            for (int yi = 0; yi < n; ++yi) {
                const int Y = yi * 255 / (n - 1);
                const int U = ui * 255 / (n - 1);
                const int V = vi * 255 / (n - 1);
                int r, g, b;
                yuv_to_rgb8(Y, U, V, r, g, b, full);
                std::uint8_t px[3] = {std::uint8_t(r), std::uint8_t(g), std::uint8_t(b)};
                grade_rgb8_pixel(px, lut);
                int Yo, Uo, Vo;
                rgb_to_yuv8(px[0], px[1], px[2], Yo, Uo, Vo, full);
                std::uint8_t *p = &out.tab[(std::size_t(vi) * n * n + std::size_t(ui) * n + yi) * 3];
                p[0] = std::uint8_t(Yo);
                p[1] = std::uint8_t(Uo);
                p[2] = std::uint8_t(Vo);
            }
        }
    }
}

const YuvGradeLut &cached_yuv_grade_lut(const Lut3D &lut, bool full) {
    const std::uint64_t key = lut_content_key(lut, full);
    if (g_yuv_lut.key != key || g_yuv_lut.full != full || g_yuv_lut.tab.empty())
        bake_yuv_grade_lut(lut, full, g_yuv_lut);
    return g_yuv_lut;
}

void apply_yuv_grade_rows(AVFrame *f, const YuvGradeLut &L, bool nv12, int y0, int y1) {
    const int n = L.n, w = f->width, h = f->height, scale = n - 1;
    y0 &= ~1;
    if (y1 < h)
        y1 = (y1 + 1) & ~1;
    y1 = std::min(y1, h);
    for (int y = y0; y < y1; y += 2) {
        for (int x = 0; x < w; x += 2) {
            const int U = nv12 ? f->data[1][(y / 2) * f->linesize[1] + x] : f->data[1][(y / 2) * f->linesize[1] + x / 2];
            const int V = nv12 ? f->data[1][(y / 2) * f->linesize[1] + x + 1]
                               : f->data[2][(y / 2) * f->linesize[2] + x / 2];
            const int us = U * scale, vs = V * scale;
            const int u0 = std::min(n - 2, us / 255), v0 = std::min(n - 2, vs / 255);
            const int du = us - u0 * 255, dv = vs - v0 * 255;
            int su = 0, sv = 0, cnt = 0;
            for (int dy = 0; dy < 2 && y + dy < h; ++dy) {
                std::uint8_t *yp = f->data[0] + std::ptrdiff_t(y + dy) * f->linesize[0];
                for (int dx = 0; dx < 2 && x + dx < w; ++dx) {
                    const int Y = yp[x + dx];
                    const int ys = Y * scale;
                    const int yi = std::min(n - 2, ys / 255);
                    const int dyf = ys - yi * 255;
                    const std::uint8_t *c000 = yuv_lut_at(L, yi, u0, v0);
                    const std::uint8_t *c111 = yuv_lut_at(L, yi + 1, u0 + 1, v0 + 1);
                    const std::uint8_t *a, *b;
                    int w1, w2, w3;
                    if (dyf >= du) {
                        if (du >= dv) {
                            a = yuv_lut_at(L, yi + 1, u0, v0);
                            b = yuv_lut_at(L, yi + 1, u0 + 1, v0);
                            w1 = dyf;
                            w2 = du;
                            w3 = dv;
                        } else if (dyf >= dv) {
                            a = yuv_lut_at(L, yi + 1, u0, v0);
                            b = yuv_lut_at(L, yi + 1, u0, v0 + 1);
                            w1 = dyf;
                            w2 = dv;
                            w3 = du;
                        } else {
                            a = yuv_lut_at(L, yi, u0, v0 + 1);
                            b = yuv_lut_at(L, yi + 1, u0, v0 + 1);
                            w1 = dv;
                            w2 = dyf;
                            w3 = du;
                        }
                    } else if (dyf >= dv) {
                        a = yuv_lut_at(L, yi, u0 + 1, v0);
                        b = yuv_lut_at(L, yi + 1, u0 + 1, v0);
                        w1 = du;
                        w2 = dyf;
                        w3 = dv;
                    } else if (du >= dv) {
                        a = yuv_lut_at(L, yi, u0 + 1, v0);
                        b = yuv_lut_at(L, yi, u0 + 1, v0 + 1);
                        w1 = du;
                        w2 = dv;
                        w3 = dyf;
                    } else {
                        a = yuv_lut_at(L, yi, u0, v0 + 1);
                        b = yuv_lut_at(L, yi, u0 + 1, v0 + 1);
                        w1 = dv;
                        w2 = du;
                        w3 = dyf;
                    }
                    const int o0 = c000[0] * 255 + w1 * (a[0] - c000[0]) + w2 * (b[0] - a[0]) + w3 * (c111[0] - b[0]);
                    const int o1 = c000[1] * 255 + w1 * (a[1] - c000[1]) + w2 * (b[1] - a[1]) + w3 * (c111[1] - b[1]);
                    const int o2 = c000[2] * 255 + w1 * (a[2] - c000[2]) + w2 * (b[2] - a[2]) + w3 * (c111[2] - b[2]);
                    yp[x + dx] = std::uint8_t(clamp8((o0 + 127) / 255));
                    su += clamp8((o1 + 127) / 255);
                    sv += clamp8((o2 + 127) / 255);
                    ++cnt;
                }
            }
            const int Uo = (su + cnt / 2) / std::max(1, cnt);
            const int Vo = (sv + cnt / 2) / std::max(1, cnt);
            if (nv12) {
                f->data[1][(y / 2) * f->linesize[1] + x] = std::uint8_t(Uo);
                f->data[1][(y / 2) * f->linesize[1] + x + 1] = std::uint8_t(Vo);
            } else {
                f->data[1][(y / 2) * f->linesize[1] + x / 2] = std::uint8_t(Uo);
                f->data[2][(y / 2) * f->linesize[2] + x / 2] = std::uint8_t(Vo);
            }
        }
    }
}

bool apply_lut_yuv420_direct(AVFrame *f, const Lut3D &lut) {
    const bool nv12 = f->format == AV_PIX_FMT_NV12;
    const bool full = f->format == AV_PIX_FMT_YUVJ420P || f->color_range == AVCOL_RANGE_JPEG;
    const int w = f->width, h = f->height;
    parallel_chroma_rows(h, [&](int y0, int y1) {
        for (int y = y0; y < y1; y += 2) {
            std::uint8_t *y0p = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
            std::uint8_t *y1p = y + 1 < h ? f->data[0] + std::ptrdiff_t(y + 1) * f->linesize[0] : y0p;
            for (int x = 0; x < w; x += 2) {
                const int U = nv12 ? f->data[1][(y / 2) * f->linesize[1] + x] : f->data[1][(y / 2) * f->linesize[1] + x / 2];
                const int V = nv12 ? f->data[1][(y / 2) * f->linesize[1] + x + 1]
                                   : f->data[2][(y / 2) * f->linesize[2] + x / 2];
                int su = 0, sv = 0, n = 0;
                for (int dy = 0; dy < 2 && y + dy < h; ++dy) {
                    std::uint8_t *yp = dy ? y1p : y0p;
                    for (int dx = 0; dx < 2 && x + dx < w; ++dx) {
                        std::uint8_t px[3];
                        int r, g, b;
                        yuv_to_rgb8(yp[x + dx], U, V, r, g, b, full);
                        px[0] = std::uint8_t(r);
                        px[1] = std::uint8_t(g);
                        px[2] = std::uint8_t(b);
                        grade_rgb8_pixel(px, lut);
                        int Yo, Uo, Vo;
                        rgb_to_yuv8(px[0], px[1], px[2], Yo, Uo, Vo, full);
                        yp[x + dx] = std::uint8_t(Yo);
                        su += Uo;
                        sv += Vo;
                        ++n;
                    }
                }
                const int Uo = (su + n / 2) / std::max(1, n);
                const int Vo = (sv + n / 2) / std::max(1, n);
                if (nv12) {
                    f->data[1][(y / 2) * f->linesize[1] + x] = std::uint8_t(Uo);
                    f->data[1][(y / 2) * f->linesize[1] + x + 1] = std::uint8_t(Vo);
                } else {
                    f->data[1][(y / 2) * f->linesize[1] + x / 2] = std::uint8_t(Uo);
                    f->data[2][(y / 2) * f->linesize[2] + x / 2] = std::uint8_t(Vo);
                }
            }
        }
    });
    return true;
}

bool apply_lut_yuv420(AVFrame *f, const Lut3D &lut) {
    const bool unit = lut.size1 < 2 && lut.size >= 2 && lut.dmin[0] == 0 && lut.dmax[0] == 1 && lut.dmin[1] == 0 &&
                      lut.dmax[1] == 1 && lut.dmin[2] == 0 && lut.dmax[2] == 1 && !lut.rgb.empty();
    if (!unit)
        return apply_lut_yuv420_direct(f, lut);
    const bool nv12 = f->format == AV_PIX_FMT_NV12;
    const bool full = f->format == AV_PIX_FMT_YUVJ420P || f->color_range == AVCOL_RANGE_JPEG;
    const YuvGradeLut &grid = cached_yuv_grade_lut(lut, full);
    // Row bands stay on even lines so neighbouring workers never share a 2×2 chroma block.
    parallel_chroma_rows(f->height, [&](int y0, int y1) { apply_yuv_grade_rows(f, grid, nv12, y0, y1); });
    return true;
}

bool apply_lut_yuv420p10(AVFrame *f, const Lut3D &lut) {
    const bool full = f->color_range == AVCOL_RANGE_JPEG;
    const int w = f->width, h = f->height;
    const int maxv = 1023;
    parallel_chroma_rows(h, [&](int y0, int y1) {
        for (int y = y0; y < y1; y += 2) {
            auto *y0p = reinterpret_cast<std::uint16_t *>(f->data[0] + std::ptrdiff_t(y) * f->linesize[0]);
            auto *y1p = y + 1 < h ? reinterpret_cast<std::uint16_t *>(f->data[0] + std::ptrdiff_t(y + 1) * f->linesize[0])
                                  : y0p;
            auto *up = reinterpret_cast<std::uint16_t *>(f->data[1] + std::ptrdiff_t(y / 2) * f->linesize[1]);
            auto *vp = reinterpret_cast<std::uint16_t *>(f->data[2] + std::ptrdiff_t(y / 2) * f->linesize[2]);
            for (int x = 0; x < w; x += 2) {
                const int U = up[x / 2];
                const int V = vp[x / 2];
                int su = 0, sv = 0, n = 0;
                for (int dy = 0; dy < 2 && y + dy < h; ++dy) {
                    auto *yp = dy ? y1p : y0p;
                    for (int dx = 0; dx < 2 && x + dx < w; ++dx) {
                        int r8, g8, b8;
                        yuv_to_rgb8((yp[x + dx] * 255 + maxv / 2) / maxv, (U * 255 + maxv / 2) / maxv,
                                    (V * 255 + maxv / 2) / maxv, r8, g8, b8, full);
                        double in[3] = {r8 / 255.0, g8 / 255.0, b8 / 255.0};
                        double o[3];
                        lut.apply_tetra(in, o);
                        int Yo, Uo, Vo;
                        rgb_to_yuv8(std::clamp(int(std::lround(o[0] * 255.0)), 0, 255),
                                    std::clamp(int(std::lround(o[1] * 255.0)), 0, 255),
                                    std::clamp(int(std::lround(o[2] * 255.0)), 0, 255), Yo, Uo, Vo, full);
                        yp[x + dx] = std::uint16_t((Yo * maxv + 127) / 255);
                        su += Uo;
                        sv += Vo;
                        ++n;
                    }
                }
                if (n > 0) {
                    up[x / 2] = std::uint16_t((((su + n / 2) / n) * maxv + 127) / 255);
                    vp[x / 2] = std::uint16_t((((sv + n / 2) / n) * maxv + 127) / 255);
                }
            }
        }
    });
    return true;
}

bool apply_lut_via_rgb(AVFrame *f, const Lut3D &lut, AVPixelFormat rgb_fmt) {
    LutSws &c = g_lut_sws;
    if (c.w != f->width || c.h != f->height || c.src != AVPixelFormat(f->format) || c.rgb_fmt != rgb_fmt) {
        sws_freeContext(c.to_rgb);
        sws_freeContext(c.to_src);
        c.to_rgb = c.to_src = nullptr;
        c.rgb.reset();
        c.w = f->width;
        c.h = f->height;
        c.src = AVPixelFormat(f->format);
        c.rgb_fmt = rgb_fmt;
    }
    c.to_rgb = sws_getCachedContext(c.to_rgb, f->width, f->height, AVPixelFormat(f->format), f->width, f->height, rgb_fmt,
                                    SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    c.to_src = sws_getCachedContext(c.to_src, f->width, f->height, rgb_fmt, f->width, f->height, AVPixelFormat(f->format),
                                    SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!c.to_rgb || !c.to_src)
        return false;
    const int *coeff = sws_getCoefficients(SWS_CS_ITU709);
    sws_setColorspaceDetails(c.to_rgb, coeff, 0, coeff, 1, 0, 1 << 16, 1 << 16);
    sws_setColorspaceDetails(c.to_src, coeff, 1, coeff, 0, 0, 1 << 16, 1 << 16);
    if (!c.rgb || c.rgb->width != f->width || c.rgb->height != f->height || c.rgb->format != rgb_fmt) {
        c.rgb = make_frame();
        c.rgb->width = f->width;
        c.rgb->height = f->height;
        c.rgb->format = rgb_fmt;
        if (av_frame_get_buffer(c.rgb.get(), 32) < 0)
            return false;
    } else if (av_frame_make_writable(c.rgb.get()) < 0) {
        return false;
    }
    sws_scale(c.to_rgb, f->data, f->linesize, 0, f->height, c.rgb->data, c.rgb->linesize);
    if (rgb_fmt == AV_PIX_FMT_RGB48LE)
        parallel_rows(c.rgb->height, [&](int y0, int y1) { grade_rgb16_rows(c.rgb.get(), lut, y0, y1); });
    else
        parallel_rows(c.rgb->height, [&](int y0, int y1) { grade_rgb8_rows(c.rgb.get(), lut, y0, y1, 3); });
    sws_scale(c.to_src, c.rgb->data, c.rgb->linesize, 0, c.rgb->height, f->data, f->linesize);
    return true;
}

}  // namespace

bool apply_lut_frame(AVFrame *f, const Lut3D &lut) {
    if (!f || (lut.size < 2 && lut.size1 < 2))
        return false;
    if (av_frame_make_writable(f) < 0)
        return false;
    if (f->format == AV_PIX_FMT_RGBA) {
        parallel_rows(f->height, [&](int y0, int y1) { grade_rgb8_rows(f, lut, y0, y1, 4); });
        return true;
    }
    if (f->format == AV_PIX_FMT_BGRA) {
        parallel_rows(f->height, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                std::uint8_t *row = f->data[0] + std::ptrdiff_t(y) * f->linesize[0];
                for (int x = 0; x < f->width; ++x) {
                    double rgb[3] = {row[4 * x + 2] / 255.0, row[4 * x + 1] / 255.0, row[4 * x] / 255.0};
                    double o[3];
                    lut.apply_tetra(rgb, o);
                    row[4 * x + 2] = std::uint8_t(std::clamp(int(std::lround(o[0] * 255.0)), 0, 255));
                    row[4 * x + 1] = std::uint8_t(std::clamp(int(std::lround(o[1] * 255.0)), 0, 255));
                    row[4 * x] = std::uint8_t(std::clamp(int(std::lround(o[2] * 255.0)), 0, 255));
                }
            }
        });
        return true;
    }
    if (f->format == AV_PIX_FMT_RGB24) {
        parallel_rows(f->height, [&](int y0, int y1) { grade_rgb8_rows(f, lut, y0, y1, 3); });
        return true;
    }
    if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P || f->format == AV_PIX_FMT_NV12)
        return apply_lut_yuv420(f, lut);
    if (f->format == AV_PIX_FMT_YUV420P10LE)
        return apply_lut_yuv420p10(f, lut);
    if (f->format == AV_PIX_FMT_YUV422P10LE || f->format == AV_PIX_FMT_YUV444P10LE)
        return apply_lut_via_rgb(f, lut, AV_PIX_FMT_RGB48LE);
    return false;
}

std::shared_ptr<const Lut3D> clip_look_lut(const Clip &c, const Track *tr) {
    std::shared_ptr<const Lut3D> lut;
    if (!c.grade.identity())
        lut = bake_lut_ram(c.grade);
    if (tr && !tr->lut.empty())
        lut = fold_lut(lut.get(), cube_lut_ram(tr->lut).get());
    return lut;
}

std::shared_ptr<const Lut3D> preview_composite_lut(const Project &p, Micros t, const std::string &output_lut) {
    std::shared_ptr<const Lut3D> look;
    bool have_clip = false;
    Grade clip_grade;
    std::string track_lut;
    for (const Layer &l : p.layers_at(t)) {
        if (!l.clip)
            continue;
        const Clip &c = *l.clip;
        if (c.kind == ClipKind::Adjust) {
            if (!c.grade.identity()) {
                auto g = bake_lut_ram(c.grade);
                look = fold_lut(look.get(), g.get());
            }
            continue;
        }
        if (c.kind != ClipKind::Media && c.kind != ClipKind::Image)
            continue;
        const Track *tr = l.track;
        const std::string tl = tr ? tr->lut : std::string();
        if (!have_clip) {
            have_clip = true;
            clip_grade = c.grade;
            track_lut = tl;
            if (!c.grade.identity())
                look = bake_lut_ram(c.grade);
            if (!tl.empty())
                look = fold_lut(look.get(), cube_lut_ram(tl).get());
        } else if (c.grade != clip_grade || tl != track_lut) {
            return nullptr;  // different looks: keep the CPU/export graph path
        }
    }
    if (!output_lut.empty())
        look = fold_lut(look.get(), cube_lut_ram(output_lut).get());
    return look;
}

}  // namespace lve
