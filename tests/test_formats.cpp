// SPDX-License-Identifier: GPL-3.0-or-later
// FW3: mastering / hand-off exports. Each preset is exported for real and
// the file read back: codec, profile, pixel format, colour tags, sound
// format, and (for the lossless ones) the picture itself.

#include "../src/engine/exporter.hpp"
#include "../src/engine/media.hpp"
#include "check.hpp"
#include "film_util.hpp"

#include <cmath>
#include <cstdlib>
#include <cstring>

using namespace lve;

namespace {

std::string dir;
constexpr int W = 320, H = 180;

struct Probe {
    bool ok = false;
    AVCodecID vcodec = AV_CODEC_ID_NONE, acodec = AV_CODEC_ID_NONE;
    int profile = -99, w = 0, h = 0;
    AVPixelFormat pix = AV_PIX_FMT_NONE;
    AVColorSpace matrix = AVCOL_SPC_UNSPECIFIED;
    AVColorRange range = AVCOL_RANGE_UNSPECIFIED;
    AVColorPrimaries prim = AVCOL_PRI_UNSPECIFIED;
    AVColorTransferCharacteristic trc = AVCOL_TRC_UNSPECIFIED;
    int abits = 0;
    unsigned vtag = 0;
};

Probe probe(const std::string &path) {
    Probe p;
    AVFormatContext *fc = nullptr;
    if (avformat_open_input(&fc, path.c_str(), nullptr, nullptr) < 0)
        return p;
    avformat_find_stream_info(fc, nullptr);
    for (unsigned i = 0; i < fc->nb_streams; ++i) {
        const AVCodecParameters *cp = fc->streams[i]->codecpar;
        if (cp->codec_type == AVMEDIA_TYPE_VIDEO) {
            p.vcodec = cp->codec_id;
            p.profile = cp->profile;
            p.w = cp->width;
            p.h = cp->height;
            p.pix = AVPixelFormat(cp->format);
            p.matrix = cp->color_space;
            p.range = cp->color_range;
            p.prim = cp->color_primaries;
            p.trc = cp->color_trc;
            p.vtag = cp->codec_tag;
        } else if (cp->codec_type == AVMEDIA_TYPE_AUDIO) {
            p.acodec = cp->codec_id;
            p.abits = cp->bits_per_raw_sample ? cp->bits_per_raw_sample : cp->bits_per_coded_sample;
        }
    }
    p.ok = true;
    avformat_close_input(&fc);
    return p;
}

// A project with a grey ramp clip and a sine tone (so there is sound).
Project ramp_project(const std::string &src, const std::string &tone) {
    Project p = tu::one_clip_project(src, W, H, kSecond / 2);
    const int at = p.add_track(TrackKind::Audio, "Audio 1");
    Clip a;
    a.kind = ClipKind::Media;
    a.path = tone;
    a.in = 0;
    a.out = kSecond / 2;
    a.source_length = kSecond / 2;
    p.add_clip(at, a);
    return p;
}

void write_tone(const std::string &path) {
    WriterOptions o;
    o.video = false;
    o.audio = true;
    o.audio_codec = "flac";
    Writer w(path, o);
    std::int64_t pts = 0;
    while (pts < 48000 / 2) {
        FramePtr f = make_frame();
        f->nb_samples = w.audio_frame_size();
        f->format = w.audio_format();
        f->sample_rate = 48000;
        AVChannelLayout st = AV_CHANNEL_LAYOUT_STEREO;
        av_channel_layout_copy(&f->ch_layout, &st);
        av_frame_get_buffer(f.get(), 0);
        av_samples_set_silence(f->data, 0, f->nb_samples, 2, AVSampleFormat(f->format));
        f->pts = pts;
        pts += f->nb_samples;
        w.audio(f.get());
    }
    w.finish();
}

int count_files(const std::string &d, const std::string &prefix, const std::string &ext) {
    int n = 0;
    if (GDir *dd = g_dir_open(d.c_str(), 0, nullptr)) {
        while (const char *nm = g_dir_read_name(dd)) {
            const std::string s = nm;
            if (s.rfind(prefix, 0) == 0 && s.size() > ext.size() && s.compare(s.size() - ext.size(), ext.size(), ext) == 0)
                ++n;
        }
        g_dir_close(dd);
    }
    return n;
}

}  // namespace

int main() {
    dir = tu::make_tmp("lve-formats-XXXXXX");
    g_setenv("LVE_CACHE_DIR", (dir + "/cache").c_str(), TRUE);
    const ColourTags tv709{AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709};
    const std::string src = dir + "/ramp.mkv";
    tu::write_video(src, W, H, AV_PIX_FMT_YUV422P10LE, tv709, 15, [&](AVFrame *f, int) {
        tu::fill_plane(f, 1, 512);
        tu::fill_plane(f, 2, 512);
        for (int y = 0; y < f->height; ++y)
            for (int x = 0; x < f->width; ++x)
                reinterpret_cast<std::uint16_t *>(f->data[0] + std::ptrdiff_t(y) * f->linesize[0])[x] =
                    std::uint16_t(64 + x * 876 / W);
    });
    const std::string tone = dir + "/tone.flac";
    write_tone(tone);
    Project p = ramp_project(src, tone);
    p.precision = 10;

    struct Want {
        const char *preset, *ext;
        AVCodecID v, a;
        AVPixelFormat pix;
        int profile;  // -99 = do not check
    };
    const Want wants[] = {
        {"prores-422", "mov", AV_CODEC_ID_PRORES, AV_CODEC_ID_PCM_S24LE, AV_PIX_FMT_YUV422P10LE, AV_PROFILE_PRORES_STANDARD},
        {"prores-422hq", "mov", AV_CODEC_ID_PRORES, AV_CODEC_ID_PCM_S24LE, AV_PIX_FMT_YUV422P10LE, AV_PROFILE_PRORES_HQ},
        // ProRes 4444 is a 12-bit format; FFmpeg decodes it as 12-bit.
        {"prores-4444", "mov", AV_CODEC_ID_PRORES, AV_CODEC_ID_PCM_S24LE, AV_PIX_FMT_YUV444P12LE, AV_PROFILE_PRORES_4444},
        {"dnxhr-hq", "mov", AV_CODEC_ID_DNXHD, AV_CODEC_ID_PCM_S24LE, AV_PIX_FMT_YUV422P, AV_PROFILE_DNXHR_HQ},
        {"dnxhr-hqx", "mov", AV_CODEC_ID_DNXHD, AV_CODEC_ID_PCM_S24LE, AV_PIX_FMT_YUV422P10LE, AV_PROFILE_DNXHR_HQX},
        {"hevc-10bit", "mp4", AV_CODEC_ID_HEVC, AV_CODEC_ID_AAC, AV_PIX_FMT_YUV420P10LE, AV_PROFILE_HEVC_MAIN_10},
        {"h264-422-10bit", "mov", AV_CODEC_ID_H264, AV_CODEC_ID_PCM_S24LE, AV_PIX_FMT_YUV422P10LE, AV_PROFILE_H264_HIGH_422},
        {"ffv1", "mkv", AV_CODEC_ID_FFV1, AV_CODEC_ID_FLAC, AV_PIX_FMT_YUV422P10LE, -99},
    };
    for (const Want &w : wants) {
        ExportSettings s = preset_settings(w.preset);
        s.path = dir + "/out-" + w.preset + "." + w.ext;
        s.width = W;
        s.height = H;
        s.loudnorm = false;
        ExportResult r = export_project(p, s);
        if (!r.ok)
            std::fprintf(stderr, "%s: %s\n", w.preset, r.error.c_str());
        CHECK(r.ok);
        Probe pr = probe(s.path);
        const bool good = pr.ok && pr.vcodec == w.v && pr.acodec == w.a && pr.pix == w.pix && pr.w == W && pr.h == H &&
                          (w.profile == -99 || pr.profile == w.profile) && pr.matrix == AVCOL_SPC_BT709 &&
                          pr.prim == AVCOL_PRI_BT709 && pr.trc == AVCOL_TRC_BT709;
        if (!good)
            std::fprintf(stderr, "%s: codec %d/%d pix %s profile %d tags %d/%d/%d/%d\n", w.preset, pr.vcodec, pr.acodec,
                         av_get_pix_fmt_name(pr.pix) ? av_get_pix_fmt_name(pr.pix) : "?", pr.profile, pr.matrix,
                         pr.range, pr.prim, pr.trc);
        CHECK(good);
        if (w.a == AV_CODEC_ID_PCM_S24LE)
            CHECK(pr.abits == 24);
        if (w.v == AV_CODEC_ID_HEVC)
            CHECK(pr.vtag == MKTAG('h', 'v', 'c', '1'));
        // Lossless: the 10-bit ramp survives exactly.
        if (w.v == AV_CODEC_ID_FFV1 || w.v == AV_CODEC_ID_PRORES) {
            VideoSource vs(s.path);
            const AVFrame *f = vs.frame_at(kSecond / 4);
            CHECK(f && f->format == w.pix);
            if (f) {
                int worst = 0;
                for (int x = 0; x < W; ++x)
                    worst = std::max(worst, std::abs((w.pix == AV_PIX_FMT_YUV444P12LE ? tu::sample_at(f, 0, x, H / 2) / 4
                                                                                      : tu::sample_at(f, 0, x, H / 2)) -
                                                     (64 + x * 876 / W)));
                std::fprintf(stderr, "%s: ramp worst error %d (10-bit codes)\n", w.preset, worst);
                CHECK(worst <= (w.v == AV_CODEC_ID_FFV1 ? 0 : 4));
            }
        }
    }
    // Image sequences: one file per frame plus a WAV, 16-bit RGB; nothing
    // left behind on cancel; a % in the name is literal.
    for (const char *preset : {"png-sequence", "tiff-sequence"}) {
        const bool png = std::strcmp(preset, "png-sequence") == 0;
        const std::string sub = dir + "/" + preset;
        g_mkdir(sub.c_str(), 0755);
        ExportSettings s = preset_settings(preset);
        s.path = sub + std::string("/shot 50%.") + (png ? "png" : "tif");
        s.width = W;
        s.height = H;
        ExportResult r = export_project(p, s);
        if (!r.ok)
            std::fprintf(stderr, "%s: %s\n", preset, r.error.c_str());
        CHECK(r.ok && r.frames == 15);
        CHECK(count_files(sub, "shot 50%_", png ? ".png" : ".tif") == 15);
        CHECK(g_file_test((sub + "/shot 50%.wav").c_str(), G_FILE_TEST_EXISTS));
        Probe pr = probe(sub + "/shot 50%_000001." + (png ? "png" : "tif"));
        CHECK(pr.ok && (pr.pix == AV_PIX_FMT_RGB48BE || pr.pix == AV_PIX_FMT_RGB48LE));
        Probe wv = probe(sub + "/shot 50%.wav");
        CHECK(wv.acodec == AV_CODEC_ID_PCM_S24LE);
        // Cancel half way: nothing new, no hidden folder.
        const std::string sub2 = sub + "-cancel";
        g_mkdir(sub2.c_str(), 0755);
        s.path = sub2 + (png ? "/c.png" : "/c.tif");
        s.progress = [](double f) { return f < 0.5; };
        r = export_project(p, s);
        CHECK(r.cancelled && !r.ok);
        int left = 0;
        if (GDir *dd = g_dir_open(sub2.c_str(), 0, nullptr)) {
            while (g_dir_read_name(dd))
                ++left;
            g_dir_close(dd);
        }
        CHECK(left == 0);
    }
    // Every preset has a working encoder here.
    for (const auto &ps : export_presets()) {
        ExportSettings s = preset_settings(ps.id);
        if (s.video)
            CHECK(Writer::encoder_available(s.video_codec));
        CHECK(Writer::encoder_available(s.audio_codec));
        CHECK(estimate_bytes(p, s) > 0);
    }

    tu::rm_tree(dir);
    if (failures)
        std::fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
