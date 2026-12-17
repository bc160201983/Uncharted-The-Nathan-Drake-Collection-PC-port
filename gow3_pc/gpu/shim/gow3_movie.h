#pragma once
// Movie frames at a patched render resolution. Uncharted's movie player reads the decoded frames
// texel for texel with the display size it renders at (luma W x H, chroma W/2 x H/2 after
// W * align(H, 64) bytes), assuming movies are as large as the screen; its movies are 1080p and
// its frame buffers 4 MiB each, so above 1080p they came out green and tiled. The decoder
// (shim/videodec2) also writes each frame scaled to the display size into a scratch frame of
// guest memory, and the texture cache (ImageInfo) reads the planes from there. Without a scratch
// frame the planes are read as decoded (right colors, 1:1 in a corner).
// GOW3_MOVIE_SIZE=<width>x<height> is that display size (tools/probe_uncharted.py); unset, nothing
// changes.

#include <cstddef>
#include <cstdint>

namespace Gow3Movie {

// Shared movie-frame detection (VideoOut movie pacing and the presenter's optional movie-only
// FSR 1 pass). The Videodec2 shim stamps each decoded frame in steady-clock nanoseconds; a
// frame decoded within DecodeWindowNs is prerecorded movie content (300 ms, the same window as
// VideoOut's 60 Hz movie pacing). 0 = no frame decoded yet.
inline constexpr std::int64_t DecodeWindowNs = 300'000'000;

inline bool MovieDecodeActiveAt(std::int64_t now_ns, std::int64_t last_decode_ns,
                                std::int64_t window_ns = DecodeWindowNs) {
    return last_decode_ns > 0 && now_ns >= last_decode_ns && now_ns - last_decode_ns < window_ns;
}
// Called by sceVideodec2Decode for each decoded movie frame.
void NoteDecodedFrame(std::int64_t now_ns);
// The last decoded frame's steady-clock nanosecond timestamp (0 before the first).
std::int64_t LastDecodedFrameNs();
// A movie frame was decoded within the window of now.
bool MovieDecodeActive();
// Movie-frame display buffer classification (shared by the movie-only FSR 1 pass): what the
// last write to a display buffer held. MovieFramePresented prefers that classification and
// falls back to decoder activity before any display write was seen.
/// A movie conversion compute dispatch wrote the display buffer at `address`; `movie_shader`
/// is true when the program is a recognized movie conversion shader (combined movie dispatches
/// fall back to decoder activity). A following non-movie display draw (the game's display copy)
/// stays movie content for that frame.
void NoteDisplayComputeWrite(std::uint64_t address, bool movie_shader);
/// A write to the display buffer at `address`: `movie` when it draws movie content.
void NoteDisplayWrite(std::uint64_t address, bool movie);
/// Whether the display buffer at `address` holds a movie frame: the classification of its last
/// write when known, otherwise decoder activity.
bool MovieFramePresented(std::uint64_t address);

// The display size movies are read with (GOW3_MOVIE_SIZE); false when unset.
bool DisplaySize(std::uint32_t& width, std::uint32_t& height);

// A decoded NV12 frame at base: luma width x height with pitch bytes per row, chroma after rows.
void RecordFrame(std::uint64_t base, std::uint32_t width, std::uint32_t height, std::uint32_t pitch,
                 std::uint32_t rows);

// The scratch frame for the game's frame buffer at base (mapped on first use): the display size
// in NV12, luma pitch ScaledPitch(), chroma (pitch ScaledChromaPitch()) after ScaledRows() rows.
// Null when none can be mapped.
std::uint8_t* ScratchFrame(std::uint64_t base);
std::uint32_t ScaledPitch();
std::uint32_t ScaledRows();
/// Bytes per chroma row (2-byte texels): its width padded to 64 texels, as the GPU reads a
/// linear texture (1440 texels at 1620p are read with a pitch of 1472).
std::uint32_t ScaledChromaPitch();
/// Bytes of a scratch frame: luma, then the chroma plane (ScaledRows() / 2 rows).
std::uint64_t ScaledFrameBytes();

// The movie player's conversion shader samples a frame at u = (x + 0.5) / 1920 and
// v = (y + 0.5) / 1088 with those factors as literals, so above 1080p it covers only the top-left
// 1920x1080. A shader holding both literals is a movie shader: its cache key gets the display size
// mixed in (a patched copy never meets an unpatched one in the shader cache), and its literals are
// rescaled to the display size (the scratch frame). Without GOW3_MOVIE_SIZE nothing changes.
std::uint64_t ShaderKey(std::uint64_t hash, const std::uint32_t* code, std::size_t words);
bool IsMovieShader(const std::uint32_t* code, std::size_t words);
/// A shader program key (raw or display-size patched) of a movie conversion shader.
bool IsMovieShaderKey(std::uint64_t key);
// A movie shader literal at the display size; false for any other value.
bool MovieShaderConstant(std::uint32_t bits, float& patched);
/// Host movie FSR 1 (decoder path): when enabled, the native decoded movie frame's luma is
/// scaled with FSR 1 EASU (and RCAS when `rcas` is on, at `rcas_attenuation`) to the picture
/// size it is shown at, instead of bicubic; chroma follows the existing bicubic scale.
void ConfigureMovieFsr1(bool enabled, bool rcas, float rcas_attenuation);
bool MovieFsr1Active();
bool MovieFsr1Rcas();
float MovieFsr1RcasAttenuation();
/// True when the last decoded movie frame's luma was FSR 1 upscaled by the decoder.
bool MovieFsr1Applied();
/// Scales the native decoded luma plane (src_w x src_h, 8-bit) into the picture area
/// (left,top,fit_w,fit_h) of the display-size scratch luma plane using FSR 1 EASU, followed
/// by RCAS when configured. Frame rows outside the fit area are left untouched (black bars).
void ScaleMovieLumaFsr1(const std::uint8_t* src_y, std::uint32_t src_pitch,
                        std::uint32_t src_w, std::uint32_t src_h, std::uint8_t* dst_y,
                        std::uint32_t dst_pitch, std::uint32_t left, std::uint32_t top,
                        std::uint32_t fit_w, std::uint32_t fit_h);

// An image over a recorded frame described with the display size: the plane in the scratch
// frame, else as decoded (address, size and pitch in elements). bits: bits per element (8 luma,
// 16 chroma). True when changed.
bool Remap(std::uint64_t& address, std::uint32_t& width, std::uint32_t& height, std::uint32_t& pitch,
           std::uint32_t bits);

} // namespace Gow3Movie
