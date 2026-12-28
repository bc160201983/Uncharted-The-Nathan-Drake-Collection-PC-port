// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <queue>
#include <vector>

#include "videodec2.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace Libraries::Videodec2 {

class VdecDecoder {
public:
    VdecDecoder(const OrbisVideodec2DecoderConfigInfo& configInfo,
                const OrbisVideodec2DecoderMemoryInfo& memoryInfo);
    ~VdecDecoder();

    s32 Decode(const OrbisVideodec2InputData& inputData, OrbisVideodec2FrameBuffer& frameBuffer,
               OrbisVideodec2OutputInfo& outputInfo);
    s32 Flush(OrbisVideodec2FrameBuffer& frameBuffer, OrbisVideodec2OutputInfo& outputInfo);
    s32 Reset();

private:
    void DrainFrames();
    AVFrame* ConvertNV12Frame(AVFrame& frame);
    bool WriteMovieCopy(const AVFrame& frame, u64 base);

private:
    AVCodecContext* m_codec_context = nullptr;
    SwsContext* m_sws_context = nullptr;
    SwsContext* m_scale_context = nullptr;
    AVFrame* m_scaled = nullptr;
    /// The scaled frame assembled in host memory before it is written to the scratch frame.
    std::vector<u8> m_movie_copy;
    /// Frames FFmpeg has produced but the game has not requested yet (also catches EAGAIN).
    std::queue<AVFrame*> m_frame_queue;
};


} // namespace Libraries::Videodec2