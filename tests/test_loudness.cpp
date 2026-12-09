// SPDX-License-Identifier: GPL-3.0-or-later
// PW4: loudness measurement (EBU R128) and two-pass export normalisation.

#include "../src/engine/exporter.hpp"
#include "../src/engine/loudness.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <cmath>
#include <cstdlib>

using namespace lve;

namespace {

std::string dir;

// Stereo 48 kHz FLAC: a 1 kHz sine at `dbfs`, and every 0.5 s a 2 ms burst
// at `click_dbfs` (0 = none).
std::string write_tone(const std::string &name, double dbfs, double seconds, double click_dbfs = 0) {
    const std::string path = dir + "/" + name;
    WriterOptions o;
    o.video = false;
    o.audio = true;
    o.audio_codec = "flac";
    Writer w(path, o);
    const double a = std::pow(10.0, dbfs / 20.0), ca = std::pow(10.0, click_dbfs / 20.0);
    const std::int64_t total = std::int64_t(seconds * 48000);
    std::int64_t pts = 0;
    while (pts < total) {
        FramePtr f = make_frame();
        f->nb_samples = int(std::min<std::int64_t>(w.audio_frame_size(), total - pts));
        f->format = AV_SAMPLE_FMT_S32;  // FLAC's format here
        f->sample_rate = 48000;
        AVChannelLayout st = AV_CHANNEL_LAYOUT_STEREO;
        av_channel_layout_copy(&f->ch_layout, &st);
        av_frame_get_buffer(f.get(), 0);
        const AVSampleFormat fmt = w.audio_format();
        f->format = fmt;
        av_frame_unref(f.get());
        f->nb_samples = int(std::min<std::int64_t>(w.audio_frame_size(), total - pts));
        f->format = fmt;
        f->sample_rate = 48000;
        av_channel_layout_copy(&f->ch_layout, &st);
        av_frame_get_buffer(f.get(), 0);
        for (int i = 0; i < f->nb_samples; ++i) {
            const std::int64_t n = pts + i;
            double v = a * std::sin(2 * M_PI * 1000.0 * double(n) / 48000.0);
            if (click_dbfs != 0 && (n % 24000) < 96)
                v = ca * std::sin(2 * M_PI * 1000.0 * double(n) / 48000.0);
            for (int ch = 0; ch < 2; ++ch) {
                if (fmt == AV_SAMPLE_FMT_S32)
                    reinterpret_cast<std::int32_t *>(f->data[0])[2 * i + ch] = std::int32_t(std::lround(v * 2147483000.0));
                else if (fmt == AV_SAMPLE_FMT_S16)
                    reinterpret_cast<std::int16_t *>(f->data[0])[2 * i + ch] = std::int16_t(std::lround(v * 32760.0));
                else if (fmt == AV_SAMPLE_FMT_S32P)
                    reinterpret_cast<std::int32_t *>(f->extended_data[ch])[i] = std::int32_t(std::lround(v * 2147483000.0));
                else if (fmt == AV_SAMPLE_FMT_S16P)
                    reinterpret_cast<std::int16_t *>(f->extended_data[ch])[i] = std::int16_t(std::lround(v * 32760.0));
            }
        }
        f->pts = pts;
        pts += f->nb_samples;
        w.audio(f.get());
    }
    w.finish();
    return path;
}

Project audio_project(const std::string &path, double seconds) {
    Project p;
    p.width = 320;
    p.height = 180;
    const int t = p.add_track(TrackKind::Audio, "Audio 1");
    Clip c;
    c.kind = ClipKind::Media;
    c.path = path;
    c.in = 0;
    c.out = Micros(seconds * kSecond);
    c.source_length = c.out;
    p.add_clip(t, c);
    return p;
}

}  // namespace

int main() {
    dir = tu::make_tmp("lve-loud-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);

    // Targets.
    int n = 0;
    const LoudnessTarget *t = loudness_targets(n);
    CHECK(n == 4);
    CHECK(loudness_target_for(-23) && loudness_target_for(-24) && loudness_target_for(-16) && loudness_target_for(-14));
    CHECK(t[1].true_peak == -2);

    // 1. A 1 kHz sine at -20 dBFS on both channels reads about -20 LUFS,
    //    true peak about -20 dBTP.
    const std::string tone = write_tone("tone.flac", -20, 6);
    Project p = audio_project(tone, 6);
    Loudness m = measure_project(p, 0, -1);
    std::fprintf(stderr, "tone: %s (I %.2f, TP %.2f)\n", loudness_summary(m).c_str(), m.integrated, m.true_peak);
    CHECK(m.valid);
    CHECK(std::fabs(m.integrated - (-20.0)) < 0.5);
    CHECK(std::fabs(m.true_peak - (-20.0)) < 0.5);
    CHECK(m.range < 1.0);

    // 2. Export to each target: the written file measures within 0.5 LU.
    for (double target : {-23.0, -24.0, -16.0, -14.0}) {
        ExportSettings s = preset_settings("audio-only");
        s.audio_codec = "flac";
        s.path = dir + "/out.flac";
        s.loudness_target = target;
        s.true_peak = loudness_target_for(target)->true_peak;
        ExportResult r = export_project(p, s);
        CHECK(r.ok);
        std::fprintf(stderr, "target %.0f: before %s, after %s\n", target, loudness_summary(r.loudness_before).c_str(),
                     loudness_summary(r.loudness_after).c_str());
        CHECK(std::fabs(r.loudness_before.integrated - m.integrated) < 0.1);
        CHECK(std::fabs(r.loudness_after.integrated - target) < 0.5);
        // And reading the file back agrees.
        Project q = audio_project(s.path, 6);
        Loudness back = measure_project(q, 0, -1);
        CHECK(std::fabs(back.integrated - target) < 0.5);
    }

    // 3. A quiet mix with loud clicks: +gain would clip, so the limiter
    //    holds the true peak near the ceiling while the level still lands.
    const std::string clicks = write_tone("clicks.flac", -32, 6, -1);
    Project pc = audio_project(clicks, 6);
    Loudness mc = measure_project(pc, 0, -1);
    std::fprintf(stderr, "clicks: %s\n", loudness_summary(mc).c_str());
    CHECK(mc.true_peak > -2);
    const std::string f = loudness_filter(mc, -14, -1);
    CHECK(f.find("alimiter") != std::string::npos);
    {
        ExportSettings s = preset_settings("audio-only");
        s.audio_codec = "flac";
        s.path = dir + "/clicks-out.flac";
        s.loudness_target = -14;
        s.true_peak = -1;
        ExportResult r = export_project(pc, s);
        CHECK(r.ok);
        std::fprintf(stderr, "clicks to -14: after %s\n", loudness_summary(r.loudness_after).c_str());
        CHECK(r.loudness_after.true_peak <= -0.5);
        CHECK(std::fabs(r.loudness_after.integrated - (-14.0)) < 1.0);
    }

    // 4. The old "loudnorm" switch means -14 LUFS; off means untouched.
    {
        ExportSettings s = preset_settings("audio-only");
        s.audio_codec = "flac";
        s.path = dir + "/legacy.flac";
        s.loudnorm = true;
        ExportResult r = export_project(p, s);
        CHECK(r.ok && std::fabs(r.loudness_after.integrated - (-14.0)) < 0.5);
        s.loudnorm = false;
        r = export_project(p, s);
        CHECK(r.ok && !r.loudness_before.valid && std::fabs(r.loudness_after.integrated - m.integrated) < 0.2);
    }

    // 5. Silence: measured as -70, no gain added.
    {
        Project e = audio_project(write_tone("silence.flac", -200, 2), 2);
        Loudness ms = measure_project(e, 0, -1);
        CHECK(ms.integrated <= -69.9);
        CHECK(loudness_filter(ms, -14, -1).empty());
    }
    // 6. Live meter: momentary follows the signal and reset clears it.
    {
        LoudnessMeter meter;
        std::vector<float> buf(2 * 4800);
        const double a = std::pow(10.0, -20 / 20.0);
        for (int block = 0; block < 40; ++block) {  // 4 s: short-term needs 3
            for (int i = 0; i < 4800; ++i)
                buf[2 * i] = buf[2 * i + 1] = float(a * std::sin(2 * M_PI * 1000.0 * (block * 4800 + i) / 48000.0));
            meter.feed(buf.data(), 4800);
        }
        Loudness l = meter.result();
        std::fprintf(stderr, "live meter: M %.2f S %.2f I %.2f\n", l.momentary, l.short_term, l.integrated);
        CHECK(l.valid && std::fabs(l.momentary - (-20.0)) < 0.7 && std::fabs(l.short_term - (-20.0)) < 0.7);
        meter.reset();
        CHECK(!meter.result().valid);
    }

    tu::rm_tree(dir);
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
