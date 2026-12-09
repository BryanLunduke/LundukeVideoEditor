// SPDX-License-Identifier: GPL-3.0-or-later
// FW9: dual-system sound sync.

#include "../src/engine/audio_sync.hpp"
#include "../src/engine/media.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

using namespace lve;

namespace {

constexpr int R = 48000;

void write_wav(const std::string &path, const std::vector<float> &s) {
    FILE *f = std::fopen(path.c_str(), "wb");
    auto u32 = [&](std::uint32_t v) { std::fwrite(&v, 4, 1, f); };
    auto u16 = [&](std::uint16_t v) { std::fwrite(&v, 2, 1, f); };
    const std::uint32_t bytes = std::uint32_t(s.size() * 2);
    std::fwrite("RIFF", 1, 4, f);
    u32(36 + bytes);
    std::fwrite("WAVEfmt ", 1, 8, f);
    u32(16);
    u16(1);
    u16(1);
    u32(R);
    u32(R * 2);
    u16(2);
    u16(16);
    std::fwrite("data", 1, 4, f);
    u32(bytes);
    for (float v : s) {
        const std::int16_t x = std::int16_t(std::lround(std::clamp(v, -1.f, 1.f) * 32000));
        std::fwrite(&x, 2, 1, f);
    }
    std::fclose(f);
}

// A minute of "speech": bursts of filtered noise and tones with gaps.
std::vector<float> scene(unsigned seed, double seconds) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> u(-1, 1);
    std::vector<float> s(std::size_t(seconds * R), 0.f);
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t len = std::size_t((0.08 + 0.4 * (u(rng) + 1) / 2) * R);
        const std::size_t gap = std::size_t((0.03 + 0.25 * (u(rng) + 1) / 2) * R);
        const double f = 150 + 300 * (u(rng) + 1);
        float lp = 0;
        for (std::size_t k = 0; k < len && i + k < s.size(); ++k) {
            const double env = std::exp(-3.0 * double(k) / double(len)) * std::min(1.0, double(k) / 200.0);
            lp = 0.7f * lp + 0.3f * u(rng);
            s[i + k] = float(env * (0.35 * std::sin(2 * M_PI * f * double(k) / R) + 0.5 * lp));
        }
        i += len + gap;
    }
    return s;
}

}  // namespace

int main() {
    const std::string dir = tu::make_tmp("lve-sync-XXXXXX");
    // The recorder: 60 s, clean. The camera: the same scene from 12.3456 s
    // for 30 s, quieter, inverted, with hiss and a dull mic.
    const std::vector<float> rec = scene(7, 60.0);
    const double off_s = 12.3456;
    std::vector<float> cam(std::size_t(30.0 * R));
    std::mt19937 rng(99);
    std::normal_distribution<float> hiss(0.f, 0.01f);
    float lp = 0;
    for (std::size_t i = 0; i < cam.size(); ++i) {
        const float x = rec[i + std::size_t(std::llround(off_s * R))];
        lp = 0.6f * lp + 0.4f * x;
        cam[i] = -0.3f * lp + hiss(rng);
    }
    const std::string rec_path = dir + "/Recorder.wav", cam_path = dir + "/Camera.wav", other = dir + "/Other.wav";
    write_wav(rec_path, rec);
    write_wav(cam_path, cam);
    write_wav(other, scene(1234, 60.0));
    const Micros want = Micros(std::llround(off_s * kSecond));

    // Found to well under a frame, from a trimmed part of the clip.
    double last = -1;
    bool mono = true;
    SyncResult r = find_sync(cam_path, 2 * kSecond, 25 * kSecond, rec_path, [&](double p) {
        if (p < last)
            mono = false;
        last = p;
    });
    std::fprintf(stderr, "offset %lld us (want %lld), confidence %.2f\n", (long long)r.offset, (long long)want, r.confidence);
    CHECK(r.ok);
    CHECK(std::llabs(r.offset - want) <= 250);
    CHECK(r.confidence >= kMinSyncConfidence);
    CHECK(mono && last == 1.0);

    // Recorder started after the camera: a negative offset.
    std::vector<float> rec2(rec.begin() + std::size_t(20 * R), rec.end());
    const std::string rec2_path = dir + "/Late.wav";
    write_wav(rec2_path, rec2);
    SyncResult r2 = find_sync(cam_path, 0, 30 * kSecond, rec2_path);
    const Micros want2 = want - 20 * kSecond;  // -7.6544 s
    std::fprintf(stderr, "offset2 %lld us (want %lld), confidence %.2f\n", (long long)r2.offset, (long long)want2, r2.confidence);
    CHECK(r2.ok);
    CHECK(std::llabs(r2.offset - want2) <= 250);

    // Unrelated sound: no match, said plainly.
    SyncResult bad = find_sync(cam_path, 0, 30 * kSecond, other);
    std::fprintf(stderr, "unrelated: ok %d confidence %.2f\n", int(bad.ok), bad.confidence);
    CHECK(!bad.ok && !bad.error.empty());

    // Cancel.
    std::atomic<bool> stop{true};
    SyncResult c = find_sync(cam_path, 0, 30 * kSecond, rec_path, {}, &stop);
    CHECK(!c.ok);

    // Placing it: camera clip (in 2 s) at 10 s on V1 with its own sound.
    MediaItem rm;
    CHECK(probe_media(rec_path, rm, nullptr));
    Project p;
    const int v1 = p.add_track(TrackKind::Video, "Video 1");
    const int a1 = p.add_track(TrackKind::Audio, "Audio 1");
    Clip v;
    v.path = cam_path;
    v.name = "Camera";
    v.in = 2 * kSecond;
    v.out = 25 * kSecond;
    v.start = 10 * kSecond;
    v.source_length = 30 * kSecond;
    const int vid = p.add_clip(v1, v);
    const int cam_a = p.add_clip(a1, v);
    CHECK(p.link(vid, cam_a));
    std::string err;
    const int aid = apply_sync(p, vid, rm, r.offset, 0, &err);
    CHECK(aid > 0);
    const Clip *ac = p.clip(aid);
    CHECK(ac && ac->path == rec_path);
    CHECK(ac && ac->start == 10 * kSecond && ac->in == 2 * kSecond + r.offset && ac->out == 25 * kSecond + r.offset);
    CHECK(p.clip(vid)->link == aid && ac->link == vid);
    CHECK(p.clip(cam_a)->link == 0 && p.clip(cam_a)->volume == 0);
    CHECK(p.track_of(aid)->id != a1);
    CHECK(p.media_item(rec_path));
    CHECK(p.validate().empty());
    // Moving the clip now moves the synced sound.
    CHECK(p.move(vid, kSecond));
    CHECK(p.clip(aid)->start == 11 * kSecond);

    // The late recorder: it starts 7.65 s into the clip's media, so the
    // sound starts later on the timeline and keeps the alignment.
    Project q;
    const int qv = q.add_track(TrackKind::Video, "Video 1");
    const int qa = q.add_track(TrackKind::Audio, "Audio 1");
    MediaItem r2m;
    CHECK(probe_media(rec2_path, r2m, nullptr));
    Clip w = v;
    w.in = 0;
    w.out = 30 * kSecond;
    w.start = 0;
    const int qvid = q.add_clip(qv, w);
    // An existing (unlinked) clip of the recorder on A1 gets moved into place.
    Clip ra;
    ra.path = rec2_path;
    ra.name = "Late";
    ra.in = 0;
    ra.out = 5 * kSecond;
    ra.start = 40 * kSecond;
    ra.source_length = r2m.duration;
    const int qaid = q.add_clip(qa, ra);
    CHECK(apply_sync(q, qvid, r2m, r2.offset, qaid, &err) == qaid);
    const Clip *qc = q.clip(qaid);
    // Timeline time t shows camera source t; the recorder plays t + offset.
    CHECK(qc && qc->in == 0 && std::llabs(qc->start - (-r2.offset)) <= 1);
    CHECK(qc && qc->source_time(qc->start + 5 * kSecond) - (5 * kSecond + qc->start + r2.offset) == 0);
    CHECK(q.clip(qvid)->link == qaid);

    // Refused, nothing changed: a sped-up clip.
    Project s = q;
    s.unlink(qvid);
    CHECK(s.set_speed(qvid, 2.0));
    const auto rev = s.revision();
    CHECK(apply_sync(s, qvid, r2m, r2.offset, 0, &err) == 0 && !err.empty());
    CHECK(s.revision() == rev);
    // Refused: the recording doesn't reach the clip.
    CHECK(apply_sync(p, vid, rm, 200 * kSecond, 0, &err) == 0);

    tu::rm_tree(dir);
    if (failures)
        std::fprintf(stderr, "%d failures\n", failures);
    return failures ? 1 : 0;
}
