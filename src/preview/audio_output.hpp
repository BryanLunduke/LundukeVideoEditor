// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Sound for the preview, through libavdevice's PulseAudio output (LCOS runs
// PipeWire with its pulse server). Writes block when the device buffer is
// full, so the audio thread is paced by the sound card, and the played
// position is the master clock for the picture.

#include "../engine/av.hpp"
#include "../engine/timeline.hpp"

#include <string>

namespace lve {

class AudioOutput {
public:
    AudioOutput() = default;
    ~AudioOutput();
    AudioOutput(const AudioOutput &) = delete;
    AudioOutput &operator=(const AudioOutput &) = delete;

    // 48 kHz stereo float. False (with a reason) if there is no sound server.
    // stream: the name the sound server shows ("Preview", "Source Monitor").
    bool open(std::string *error, const char *stream = "Preview");
    void close();
    bool is_open() const { return ctx_ != nullptr; }
    // Interleaved stereo, n frames. Blocks while the device buffer is full.
    bool write(const float *samples, int n);
    // Samples actually heard so far (written minus what is still buffered).
    std::int64_t played() const;
    std::int64_t written() const { return written_; }

private:
    AVFormatContext *ctx_ = nullptr;
    AVPacket *pkt_ = nullptr;
    std::int64_t written_ = 0;
};

}  // namespace lve
