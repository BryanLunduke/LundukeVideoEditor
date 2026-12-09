// SPDX-License-Identifier: GPL-3.0-or-later
// FW8: several sequences in one project, and nesting one in another
// (preview, sound, export, project file).

#include "../src/engine/audio_mixer.hpp"
#include "../src/engine/compositor.hpp"
#include "../src/engine/exporter.hpp"
#include "../src/engine/nested.hpp"
#include "../src/engine/project_io.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

using namespace lve;

namespace {

constexpr Micros S = kSecond, F = kSecond / 25;

void write_wav(const std::string &path, double seconds, double tone_until) {
    const int R = 48000;
    const int n = int(seconds * R);
    FILE *f = std::fopen(path.c_str(), "wb");
    auto u32 = [&](std::uint32_t v) { std::fwrite(&v, 4, 1, f); };
    auto u16 = [&](std::uint16_t v) { std::fwrite(&v, 2, 1, f); };
    std::fwrite("RIFF", 1, 4, f);
    u32(36 + n * 2);
    std::fwrite("WAVEfmt ", 1, 8, f);
    u32(16), u16(1), u16(1), u32(R), u32(R * 2), u16(2), u16(16);
    std::fwrite("data", 1, 4, f);
    u32(n * 2);
    for (int i = 0; i < n; ++i) {
        const double t = double(i) / R;
        const std::int16_t x = t < tone_until ? std::int16_t(12000 * std::sin(2 * M_PI * 1000 * t)) : 0;
        std::fwrite(&x, 2, 1, f);
    }
    std::fclose(f);
}

Clip media(const std::string &path, Micros in, Micros out, Micros start, Micros len) {
    Clip c;
    c.path = path;
    c.name = path.substr(path.rfind('/') + 1);
    c.in = in;
    c.out = out;
    c.start = start;
    c.source_length = len;
    return c;
}

// Centre pixel of the composite at t: 'R' red, 'B' blue, 'K' black, '?' other.
char colour_at(const Project &p, Micros t) {
    CompositorOptions o;
    o.out_format = AV_PIX_FMT_RGBA;
    Compositor c(p, o);
    FramePtr f = c.render(t);
    int r, g, b;
    tu::rgba_at(f.get(), f->width / 2, f->height / 2, r, g, b);
    if (r > 180 && g < 60 && b < 60)
        return 'R';
    if (b > 180 && r < 60 && g < 60)
        return 'B';
    if (r < 30 && g < 30 && b < 30)
        return 'K';
    std::fprintf(stderr, "colour %d %d %d\n", r, g, b);
    return '?';
}

double rms(const Project &p, Micros at, int frames) {
    AudioMixer m(p, AV_SAMPLE_FMT_FLT, 1024);
    m.seek(at);
    double acc = 0;
    long n = 0;
    for (int i = 0; i < frames; ++i) {
        FramePtr f = m.next();
        const float *d = reinterpret_cast<const float *>(f->data[0]);
        for (int k = 0; k < f->nb_samples * 2; ++k, ++n)
            acc += double(d[k]) * d[k];
    }
    return std::sqrt(acc / std::max(1L, n));
}

}  // namespace

int main() {
    const std::string dir = tu::make_tmp("lve-seq-XXXXXX");
    const std::string red = dir + "/red.mkv", blue = dir + "/blue.mkv", tone = dir + "/tone.wav";
    ColourTags tags;
    tags.matrix = AVCOL_SPC_BT709;
    tags.range = AVCOL_RANGE_MPEG;
    tags.primaries = AVCOL_PRI_BT709;
    tags.trc = AVCOL_TRC_BT709;
    auto solid = [&](const std::string &path, unsigned y, unsigned u, unsigned v) {
        tu::write_video(path, 64, 36, AV_PIX_FMT_YUV420P, tags, 25, [&](AVFrame *fr, int) {
            tu::fill_plane(fr, 0, y);
            tu::fill_plane(fr, 1, u);
            tu::fill_plane(fr, 2, v);
        }, "ffv1", {25, 1});
    };
    solid(red, 63, 102, 240);
    solid(blue, 32, 240, 118);
    write_wav(tone, 2.0, 1.0);  // a tone for 1 s, then 1 s of silence

    Project p;
    p.width = 64;
    p.height = 36;
    p.fps_num = 25;
    const int v1 = p.add_track(TrackKind::Video, "Video 1");
    const int a1 = p.add_track(TrackKind::Audio, "Audio 1");
    CHECK(p.sequence_ids() == std::vector<int>{1});

    // A second sequence, "Reel 1": red 0..1 s, blue 1..2 s, the tone under.
    const int reel = p.new_sequence("Reel 1");
    CHECK(reel == 2 && p.sequence_ids() == (std::vector<int>{1, 2}));
    CHECK(p.open_sequence(reel));
    CHECK(p.sequence_id == reel && p.sequence_name == "Reel 1" && p.tracks.size() == 2);
    const int rv = p.tracks[0].id, ra = p.tracks[1].id;
    CHECK(p.add_clip(rv, media(red, 0, S, 0, S)) && p.add_clip(rv, media(blue, 0, S, S, S)));
    CHECK(p.add_clip(ra, media(tone, 0, 2 * S, 0, 2 * S)));
    p.add_marker(S / 2, "reel marker");
    CHECK(colour_at(p, S / 2) == 'R' && colour_at(p, 3 * S / 2) == 'B');
    // Back to the first: its own (empty) tracks; the reel is stored.
    CHECK(p.open_sequence(1));
    CHECK(p.tracks.size() == 2 && p.tracks[0].id == v1 && p.markers.empty() && p.sequences.size() == 1);
    CHECK(p.sequence_duration(reel) == 2 * S);

    // Nest the reel at 1 s on V1 + A1, trimmed to start half a second in.
    const int nid = p.nest_sequence(reel, v1, a1, S);
    CHECK(nid > 0);
    Clip *n = p.clip(nid);
    CHECK(n && n->path == sequence_path(reel) && n->name == "Reel 1" && n->duration() == 2 * S && n->link);
    CHECK(p.trim_in(nid, S / 2));
    n = p.clip(nid);
    CHECK(n->start == S + S / 2 && n->duration() == 3 * S / 2);
    // Preview: red until 2 s on the timeline (reel 0.5..1), then blue.
    CHECK(colour_at(p, S / 2) == 'K');
    CHECK(colour_at(p, S + 3 * S / 4) == 'R');
    CHECK(colour_at(p, 2 * S + S / 2) == 'B');

    // The nested renderer and mix are kept across edits that don't change
    // the sequence, and opened again when something inside it changes.
    {
        Project q = p;
        CompositorOptions o;
        o.out_format = AV_PIX_FMT_RGBA;
        Compositor comp(q, o);
        AudioMixer mix(q, AV_SAMPLE_FMT_FLT, 1024);
        auto centre = [&](Micros t) {
            FramePtr f = comp.render(t);
            int r, g, b;
            tu::rgba_at(f.get(), f->width / 2, f->height / 2, r, g, b);
            return r > 180 && g < 60 ? 'R' : b > 180 && r < 60 ? 'B' : '?';
        };
        CHECK(centre(S + 3 * S / 4) == 'R');
        mix.seek(S + 3 * S / 4);
        mix.next();
        const int v0 = NestedSource::opened(), a0 = NestedAudio::opened();
        // Edits outside the nested sequence: a clip added, a marker, a rename.
        CHECK(q.add_clip(v1, media(blue, 0, S, 10 * S, S)));
        q.add_marker(9 * S, "elsewhere");
        CHECK(q.rename_sequence(reel, "Reel One"));
        q.touch();
        CHECK(centre(S + 3 * S / 4) == 'R');
        mix.project_changed();
        mix.seek(S + 3 * S / 4);
        mix.next();
        CHECK(NestedSource::opened() == v0);
        CHECK(NestedAudio::opened() == a0);
        // An edit inside it: its red clip becomes blue.
        for (Sequence &sq : q.sequences)
            if (sq.id == reel)
                sq.tracks[0].clips[0].path = blue;
        q.touch();
        CHECK(centre(S + 3 * S / 4) == 'B');
        mix.project_changed();
        mix.seek(S + 3 * S / 4);
        mix.next();
        CHECK(NestedSource::opened() == v0 + 1);
        CHECK(NestedAudio::opened() == a0 + 1);
        // Same signature for the same content; different after the edit.
        CHECK(nested_signature(p, reel) == nested_signature(p, reel));
        CHECK(nested_signature(p, reel) != nested_signature(q, reel));
    }
    // Sound: the reel's tone plays under its first second only.
    const double loud = rms(p, S + 3 * S / 4, 5), quiet = rms(p, 2 * S + S / 4, 5);
    std::fprintf(stderr, "nested rms: %.4f during the tone, %.5f after\n", loud, quiet);
    CHECK(loud > 0.1 && quiet < 0.01);
    // At 2x the reel's blue comes sooner.
    {
        Project q = p;
        CHECK(q.set_speed(nid, 2.0));
        CHECK(colour_at(q, S + S / 2 + S / 8) == 'R' && colour_at(q, S + S / 2 + S / 2) == 'B');
    }
    // An edit inside the reel shows through the nested clip.
    {
        Project q = p;
        CHECK(q.open_sequence(reel));
        q.tracks[0].clips[1].path = red;  // blue -> red
        q.touch();
        CHECK(q.open_sequence(1));
        CHECK(colour_at(q, 2 * S + S / 2) == 'R');
    }

    // No sequence inside itself, directly or through another.
    CHECK(p.open_sequence(reel));
    CHECK(p.nest_sequence(reel, rv, 0, 0) == 0);
    CHECK(p.nest_sequence(1, rv, 0, 3 * S) == 0);  // 1 already contains the reel
    CHECK(p.open_sequence(1));
    CHECK(p.sequence_contains(1, reel) && !p.sequence_contains(reel, 1));
    CHECK(!p.delete_sequence(reel));  // in use
    CHECK(p.sequence_used(reel));

    // Duplicate: new ids everywhere, links kept inside the copy.
    const int dup = p.duplicate_sequence(1, "");
    CHECK(dup == 3 && p.sequence_title(dup) == "Sequence 1 copy");
    {
        const Sequence &d = p.sequences.back();
        std::set<int> ids;
        for (const Track &t : p.tracks)
            for (const Clip &c : t.clips)
                ids.insert(c.id);
        bool fresh = true, linked = false;
        for (const Track &t : d.tracks)
            for (const Clip &c : t.clips) {
                fresh &= !ids.count(c.id);
                linked |= c.link != 0;
            }
        CHECK(fresh && linked);
    }
    CHECK(p.rename_sequence(dup, "Alt cut") && p.sequence_title(dup) == "Alt cut");
    CHECK(p.delete_sequence(dup) && p.sequences.size() == 1);

    // Export: the nested reel comes out as in the preview.
    {
        ExportSettings s = preset_settings("ffv1");
        s.path = dir + "/nested.mkv";
        s.audio = true;
        s.audio_codec = "flac";
        const ExportResult r = export_project(p, s);
        if (!r.ok)
            std::fprintf(stderr, "export: %s\n", r.error.c_str());
        CHECK(r.ok);
        VideoSource v(s.path);
        const AVFrame *f1 = v.frame_at(S + 3 * S / 4);
        auto eight = [](const AVFrame *f) {  // the ffv1 preset is 10-bit
            return av_pix_fmt_desc_get(AVPixelFormat(f->format))->comp[0].depth > 8 ? 4 : 1;
        };
        const int y1 = f1 ? tu::sample_at(f1, 0, 32, 18) / eight(f1) : -1;
        const AVFrame *f2 = v.frame_at(2 * S + S / 2);
        const int y2 = f2 ? tu::sample_at(f2, 0, 32, 18) / eight(f2) : -1;
        std::fprintf(stderr, "export Y: %d (red ~63), %d (blue ~32)\n", y1, y2);
        CHECK(std::abs(y1 - 63) <= 3 && std::abs(y2 - 32) <= 3);
    }

    // Nest clips: the selection becomes a new sequence and one clip.
    {
        Project q;
        q.width = 64;
        q.height = 36;
        q.fps_num = 25;
        const int qv = q.add_track(TrackKind::Video, "Video 1");
        const int qa = q.add_track(TrackKind::Audio, "Audio 1");
        const int c1 = q.add_clip(qv, media(red, 0, S, 2 * S, S));
        const int c2 = q.add_clip(qv, media(blue, 0, S, 3 * S, S));
        const int s1 = q.add_clip(qa, media(tone, 0, S, 2 * S, 2 * S));
        CHECK(q.link(c1, s1));
        const int ns = q.nest_clips({c1, c2}, "Bit");
        CHECK(ns > 0);
        CHECK(q.track(qv)->clips.size() == 1 && q.track(qa)->clips.size() == 1);
        const Clip &nc = q.track(qv)->clips[0];
        CHECK(nc.path == sequence_path(ns) && nc.start == 2 * S && nc.duration() == 2 * S && nc.link);
        CHECK(q.sequence_duration(ns) == 2 * S);
        CHECK(colour_at(q, 2 * S + S / 2) == 'R' && colour_at(q, 3 * S + S / 2) == 'B');
        CHECK(q.validate().empty());
    }

    // Project file: format 3 with the stored sequences; back the same.
    {
        const std::string path = dir + "/seq.lve";
        std::string err;
        CHECK(project_format_needed(p) == 3);
        CHECK(save_project(p, path, &err));
        Project q;
        CHECK(load_project(path, q, &err));
        CHECK(q.sequence_id == 1 && q.sequence_name == "Sequence 1" && q.sequences.size() == 1);
        CHECK(q.sequences[0].id == reel && q.sequences[0].name == "Reel 1" && q.sequences[0].markers.size() == 1);
        CHECK(q.sequences[0].tracks.size() == 2 && q.sequences[0].tracks[0].clips.size() == 2);
        const Clip *qn = q.clip(nid);
        CHECK(qn && qn->path == sequence_path(reel) && qn->in == S / 2);
        CHECK(q.missing_media().empty());
        CHECK(colour_at(q, 2 * S + S / 2) == 'B');
        CHECK(q.next_id() >= p.next_id());
        // A project with one sequence writes no sequence attributes.
        Project one;
        one.add_track(TrackKind::Video, "Video 1");
        CHECK(project_to_xml(one, dir).find("sequence") == std::string::npos);
    }

    tu::rm_tree(dir);
    if (failures)
        std::fprintf(stderr, "%d failures\n", failures);
    return failures ? 1 : 0;
}
