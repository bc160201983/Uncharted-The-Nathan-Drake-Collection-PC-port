#include "../gpu/shim/videodec2/videodec2.h"
#include "../gpu/shim/videodec2/videodec_error.h"
#include "../gpu/shim/gow3_movie.h"
extern "C" {
#include <libavcodec/avcodec.h>
}
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <vector>
#include "test_environment.h"
using namespace Libraries::Videodec2;
int main() {
    SetTestEnv("GOW3_MOVIE_SIZE", nullptr);
    // Movie conversion shaders are recognized by their 1/1920 and 1/1088 sampling literals even
    // without GOW3_MOVIE_SIZE (the 1080p display size), for shared movie-frame detection.
    const std::uint32_t movie_code[]{0x3a088889, 0x39888889, 0x3a70f0f1, 0x39f0f0f1};
    assert(Gow3Movie::ShaderKey(0x1234, movie_code, 4) == 0x1234);
    assert(Gow3Movie::IsMovieShaderKey(0x1234));
    assert(!Gow3Movie::IsMovieShaderKey(0x5678));
    OrbisVideodec2ComputeMemoryInfo compute{};
    compute.this_size=sizeof(compute);
    assert(!sceVideodec2QueryComputeMemoryInfo(&compute) && compute.cpu_gpu_memory_size);
    OrbisVideodec2DecoderConfigInfo config{};
    config.this_size=sizeof(config); config.codec_type=OrbisVideodec2CodecType::Avc;
    config.max_frame_width=64; config.max_frame_height=48; config.max_dpb_frame_count=4;
    OrbisVideodec2DecoderMemoryInfo memory{};
    memory.this_size=sizeof(memory);
    assert(!sceVideodec2QueryDecoderMemoryInfo(&config,&memory));
    assert(memory.max_frame_buffer_size>=64*48*3/2+sizeof(OrbisVideodec2AvcPictureInfo));
    OrbisVideodec2Decoder decoder=nullptr;
    assert(!sceVideodec2CreateDecoder(&config,&memory,&decoder));
    std::array<u8,65536> pixels{},stream{};
    FILE* file=fopen("tests/data/tiny.h264","rb"); assert(file);
    const int size=(int)fread(stream.data(),1,stream.size(),file); fclose(file);
    OrbisVideodec2FrameBuffer buffer{};
    buffer.this_size=sizeof(buffer); buffer.frame_buffer=pixels.data(); buffer.frame_buffer_size=pixels.size();
    OrbisVideodec2OutputInfo output{};
    output.this_size=48; /* Old SDK ABI must leave newer trailing fields untouched. */
    output.frame_format=0xabcdef01; output.frame_pitch_in_bytes=0x12345678;
    AVCodecParserContext* parser=av_parser_init(AV_CODEC_ID_H264); assert(parser);
    AVCodecContext* parsing=avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264)); assert(parsing);
    int units=0,pictures=0,seen=0;
    auto check=[&] {
        assert(output.frame_format==0xabcdef01 && output.frame_pitch_in_bytes==0x12345678);
        if (!output.is_valid) return;
        assert(output.frame_width==64 && output.frame_pitch==64 && output.frame_height==48);
        assert(output.frame_buffer_size==64*48*3/2 && buffer.is_accepted);
        OrbisVideodec2AvcPictureInfo info{}; info.this_size=sizeof(info);
        assert(!sceVideodec2GetPictureInfo(&output,&info,nullptr));
        assert(info.is_valid && info.attached_data>=1000 && info.attached_data<1006);
        int bit=1<<(info.attached_data-1000); assert(!(seen&bit)); seen|=bit; ++pictures;
        info.this_size=7;
        assert(sceVideodec2GetPictureInfo(&output,&info,nullptr)==ORBIS_VIDEODEC2_ERROR_STRUCT_SIZE);
    };
    const u8* next=stream.data();
    for (int left=size;;) {
        uint8_t* au=nullptr; int au_size=0; const bool flushing=!left;
        int used=av_parser_parse2(parser,parsing,&au,&au_size,next,left,AV_NOPTS_VALUE,AV_NOPTS_VALUE,0);
        assert(used>=0); next+=used; left-=used;
        if (au_size) {
            OrbisVideodec2InputData input{sizeof(input),au,(u64)au_size,(u64)units,(u64)units,1000+(u64)units};
            assert(!sceVideodec2Decode(decoder,&input,&buffer,&output)); check(); ++units;
        }
        if (flushing && !au_size) break;
    }
    for (int i=0;i<8;++i) { assert(!sceVideodec2Flush(decoder,&buffer,&output)); check(); }
    assert(units==6 && pictures==6 && seen==0x3f);
    // Shared movie-frame detection (Gow3Movie): the decode timestamp is stamped and a frame is
    // movie content only within the 300 ms window (steady-clock nanoseconds).
    const auto last_frame = Gow3Movie::LastDecodedFrameNs();
    assert(last_frame > 0);
    assert(Gow3Movie::MovieDecodeActiveAt(last_frame, last_frame));
    assert(Gow3Movie::MovieDecodeActiveAt(last_frame + 299'999'999, last_frame));
    assert(!Gow3Movie::MovieDecodeActiveAt(last_frame + 300'000'000, last_frame));
    assert(!Gow3Movie::MovieDecodeActiveAt(last_frame - 1, last_frame));
    assert(!Gow3Movie::MovieDecodeActiveAt(last_frame, 0));
    assert(Gow3Movie::MovieDecodeActive());
    // Display-buffer classification: the last display write decides (so a gameplay frame right
    // after a movie is not movie content), unknown buffers fall back to decoder activity.
    Gow3Movie::NoteDisplayWrite(0x1000, false);
    Gow3Movie::NoteDisplayWrite(0x2000, true);
    assert(!Gow3Movie::MovieFramePresented(0x1000));
    assert(Gow3Movie::MovieFramePresented(0x2000));
    assert(Gow3Movie::MovieFramePresented(0x3000));
    // A movie compute dispatch followed by the game's non-movie display copy is one movie frame;
    // the next frame's display copy (without another movie compute dispatch) is not.
    Gow3Movie::NoteDisplayComputeWrite(0x4000, false); // decoder activity marks it movie
    assert(Gow3Movie::MovieFramePresented(0x4000));
    Gow3Movie::NoteDisplayWrite(0x4000, false);
    assert(Gow3Movie::MovieFramePresented(0x4000));
    Gow3Movie::NoteDisplayWrite(0x4000, false);
    assert(!Gow3Movie::MovieFramePresented(0x4000));
    // Host movie FSR 1 (decoder path): EASU on the native luma plane to the picture area;
    // flat areas stay put, edges/letterbox are sane, RCAS follows the configured sharpness.
    assert(!Gow3Movie::MovieFsr1Active());
    Gow3Movie::ConfigureMovieFsr1(true, false, 1.0f);
    assert(Gow3Movie::MovieFsr1Active() && !Gow3Movie::MovieFsr1Rcas());
    const u32 sw = 320, sh = 180, fw = 512, fh = 288, dw = 512, dh = 320, top = 16;
    std::vector<u8> sy(sw * sh);
    for (u32 y = 0; y < sh; ++y) {
        for (u32 x = 0; x < sw; ++x) {
            u8 v = 64;
            if (x >= 160) v = 192;                 // step edge
            if (y >= 140 && ((x / 3) & 1)) v = 220; // fine detail
            sy[y * sw + x] = v;
        }
    }
    std::vector<u8> dy(dw * dh, 0);
    Gow3Movie::ScaleMovieLumaFsr1(sy.data(), sw, sw, sh, dy.data(), dw, 0, top, fw, fh);
    assert(Gow3Movie::MovieFsr1Applied());
    assert(dy[0] == 0 && dy[(dh - 1) * dw] == 0); // letterbox bars untouched
    assert(std::abs(int(dy[(top + 20) * dw + 40]) - 64) <= 3);
    assert(std::abs(int(dy[(top + 20) * dw + fw - 40]) - 192) <= 3);
    assert(std::abs(int(dy[(top + 60) * dw + 256]) - int(dy[(top + 60) * dw + 250])) > 80);
    std::vector<u8> no_rcas = dy;
    Gow3Movie::ConfigureMovieFsr1(true, true, 0.5f);
    assert(Gow3Movie::MovieFsr1Rcas());
    std::vector<u8> with_rcas(dw * dh, 0);
    Gow3Movie::ScaleMovieLumaFsr1(sy.data(), sw, sw, sh, with_rcas.data(), dw, 0, top, fw, fh);
    int rcas_diff = 0;
    for (size_t i = 0; i < dy.size(); ++i) {
        assert(!((i / dw) < top || (i / dw) >= top + fh) || with_rcas[i] == 0);
        rcas_diff += std::abs(int(with_rcas[i]) - int(no_rcas[i]));
    }
    assert(rcas_diff > 1000);
    // RCAS off again; a weaker RCAS moves fewer values.
    std::vector<u8> soft_rcas(dw * dh, 0);
    Gow3Movie::ConfigureMovieFsr1(true, true, 4.0f);
    Gow3Movie::ScaleMovieLumaFsr1(sy.data(), sw, sw, sh, soft_rcas.data(), dw, 0, top, fw, fh);
    int soft_diff = 0;
    for (size_t i = 0; i < dy.size(); ++i) soft_diff += std::abs(int(soft_rcas[i]) - int(no_rcas[i]));
    assert(soft_diff < rcas_diff);
    Gow3Movie::ConfigureMovieFsr1(false, false, 1.0f);
    assert(!Gow3Movie::MovieFsr1Active());
    av_parser_close(parser); avcodec_free_context(&parsing);
    assert(!sceVideodec2Reset(decoder));
    output.this_size=8;
    OrbisVideodec2InputData invalid{sizeof(invalid),stream.data(),(u64)size,0,0,0};
    assert(sceVideodec2Decode(decoder,&invalid,&buffer,&output)==ORBIS_VIDEODEC2_ERROR_STRUCT_SIZE);
    output.this_size=sizeof(output);
    invalid.au_size=0;
    assert(sceVideodec2Decode(decoder,&invalid,&buffer,&output)==ORBIS_VIDEODEC2_ERROR_ACCESS_UNIT_SIZE);
    assert(!sceVideodec2DeleteDecoder(decoder));
    puts("Videodec2: six decoded frames, reordered metadata and old output ABI tests passed");
}
