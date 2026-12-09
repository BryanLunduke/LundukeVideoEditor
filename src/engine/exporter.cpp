// SPDX-License-Identifier: GPL-3.0-or-later

#include "exporter.hpp"

#include "audio_mixer.hpp"
#include "compositor.hpp"

#include <chrono>

namespace lve {

ExportResult export_project(const Project &project, const ExportOptions &o) {
    const auto t0 = std::chrono::steady_clock::now();
    ExportResult r;

    WriterOptions wo;
    wo.width = project.width;
    wo.height = project.height;
    wo.fps = AVRational{project.fps_num, project.fps_den};
    wo.x264_preset = o.x264_preset;
    wo.crf = o.crf;
    wo.gop = 2 * project.fps_num / project.fps_den;
    wo.audio_bitrate = o.audio_bitrate;
    Writer writer(o.path, wo);

    CompositorOptions co;
    co.scale = 1.0;
    co.out_format = AV_PIX_FMT_YUV420P;
    co.keep_window = kSecond / 2;  // export only goes forward
    Compositor comp(project, co);
    AudioMixer mixer(project, AV_SAMPLE_FMT_FLTP, writer.audio_frame_size());
    mixer.seek(o.start);

    const Micros end = o.end < 0 ? project.duration() : o.end;
    const std::int64_t first = av_rescale(o.start, project.fps_num, kSecond * project.fps_den);
    const std::int64_t last = av_rescale(end, project.fps_num, kSecond * project.fps_den);
    const std::int64_t total = std::max<std::int64_t>(1, last - first);
    std::int64_t audio_samples = 0;

    for (std::int64_t k = first; k < last; ++k) {
        FramePtr f = comp.render(project.frame_time(k));
        f->pts = k - first;
        writer.video(f.get());
        ++r.frames;
        // Keep audio up to the end of this video frame.
        const std::int64_t need = av_rescale(k - first + 1, std::int64_t(AudioMixer::kRate) * project.fps_den,
                                             project.fps_num);
        while (audio_samples < need) {
            FramePtr a = mixer.next();
            a->pts = audio_samples;
            audio_samples += a->nb_samples;
            writer.audio(a.get());
        }
        if (o.progress && !o.progress(double(k - first + 1) / total)) {
            r.cancelled = true;
            break;
        }
    }
    writer.finish();
    r.graphs_built = comp.graphs_built();
    r.seconds_of_video = double(r.frames) * project.fps_den / project.fps_num;
    r.wall_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    r.realtime_factor = r.wall_seconds > 0 ? r.seconds_of_video / r.wall_seconds : 0;
    return r;
}

}  // namespace lve
