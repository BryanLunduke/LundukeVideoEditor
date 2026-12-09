// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// FFmpeg headers and small RAII helpers.

#ifndef __STDC_CONSTANT_MACROS
#define __STDC_CONSTANT_MACROS
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <memory>
#include <stdexcept>
#include <string>

namespace lve {

struct FrameDeleter {
    void operator()(AVFrame *f) const { av_frame_free(&f); }
};
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;

inline FramePtr make_frame() { return FramePtr(av_frame_alloc()); }

inline FramePtr ref_frame(const AVFrame *src) {
    return FramePtr(src ? av_frame_clone(src) : nullptr);
}

inline std::string av_error(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(err, buf, sizeof buf);
    return buf;
}

class AvError : public std::runtime_error {
public:
    AvError(const std::string &what, int err) : std::runtime_error(what + ": " + av_error(err)) {}
    explicit AvError(const std::string &what) : std::runtime_error(what) {}
};

inline void check(int ret, const std::string &what) {
    if (ret < 0)
        throw AvError(what, ret);
}

}  // namespace lve
