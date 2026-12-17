#include "gow3_movie.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#include <xmmintrin.h>

extern "C" void* runtime_map_guest_memory(std::uint64_t size);

namespace Gow3Movie {
namespace {

struct Size {
    std::uint32_t width = 0, height = 0;
};

const Size& Display() {
    static const Size size = [] {
        Size s;
        if (const char* env = std::getenv("GOW3_MOVIE_SIZE")) {
            if (std::sscanf(env, "%ux%u", &s.width, &s.height) != 2 || s.width < 64 || s.height < 64 ||
                s.width > 7680 || s.height > 4320) {
                s = {};
            }
        }
        return s;
    }();
    return size;
}

constexpr std::uint32_t Align64(std::uint32_t value) {
    return (value + 63) & ~63u;
}

// The frame buffers of the open decoders (a game cycles through a handful): base, and the layout
// packed as width | height << 16 | pitch << 32 | rows << 48; and their scratch frames.
struct Frame {
    std::atomic<std::uint64_t> base{0};
    std::atomic<std::uint64_t> layout{0};
};
std::array<Frame, 32> frames;
std::atomic<std::uint32_t> next{0};

struct Scratch {
    std::atomic<std::uint64_t> base{0};
    std::atomic<std::uint64_t> address{0};
};
std::array<Scratch, 16> scratch;
std::mutex scratch_mutex;

// The last decoded movie frame's steady-clock nanosecond timestamp (shared movie detection).
std::atomic<std::int64_t> last_decoded_frame_ns{0};
// Raw and display-size patched keys of movie conversion shaders seen by ShaderKey, for
// NoteDisplayStorageWrite / NoteDisplayDraw (no GOW3_MOVIE_SIZE required).
std::array<std::atomic<std::uint64_t>, 16> movie_shader_keys{};

// Host movie FSR 1 (decoder scaler): configured by the presenter from the graphics settings,
// applied to decoded movie luma when the picture area is larger than the native frame.
std::atomic<bool> movie_fsr1_enabled{false};
std::atomic<bool> movie_fsr1_rcas{false};
std::atomic<float> movie_fsr1_attenuation{1.0f};
std::atomic<bool> movie_fsr1_applied{false};

// Movie frames each display buffer last held (movie-only FSR 1 detection).
struct DisplayMovie {
    std::uint64_t address = 0;
    bool movie = false;
    bool movie_pending = false; // a movie compute dispatch wrote it for the coming draw
    std::int64_t pending_ns = 0;
};
std::array<DisplayMovie, 16> display_movies{};
std::uint32_t next_display = 0;
std::mutex display_movies_mutex;
/// A display copy draw after the movie compute dispatch is the same frame; after a movie ends a
/// new frame's non-movie draw is at least one frame interval later and must not keep the flag.
constexpr std::int64_t DisplayFollowNs = 4'000'000;

std::uint64_t FindScratch(std::uint64_t base) {
    for (auto& entry : scratch) {
        if (entry.base.load(std::memory_order_acquire) == base) {
            return entry.address.load(std::memory_order_acquire);
        }
    }
    return 0;
}

void AddMovieShaderKey(std::uint64_t key) {
    if (!key) {
        return;
    }
    for (auto& entry : movie_shader_keys) {
        std::uint64_t seen = entry.load(std::memory_order_acquire);
        if (seen == key) {
            return;
        }
        if (seen == 0 && entry.compare_exchange_strong(seen, key, std::memory_order_acq_rel)) {
            return;
        }
    }
}

std::int64_t SteadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

DisplayMovie& DisplayEntry(std::uint64_t address) {
    for (auto& entry : display_movies) {
        if (entry.address == address) {
            return entry;
        }
    }
    auto& entry = display_movies[next_display++ % display_movies.size()];
    entry.address = address;
    entry.movie = false;
    entry.movie_pending = false;
    entry.pending_ns = 0;
    return entry;
}

} // namespace

void NoteDecodedFrame(std::int64_t now_ns) {
    if (now_ns > 0) {
        last_decoded_frame_ns.store(now_ns, std::memory_order_release);
    }
}

std::int64_t LastDecodedFrameNs() {
    return last_decoded_frame_ns.load(std::memory_order_acquire);
}

bool MovieDecodeActive() {
    return MovieDecodeActiveAt(SteadyNowNs(), LastDecodedFrameNs());
}

void NoteDisplayComputeWrite(std::uint64_t address, bool movie_shader) {
    if (!address) {
        return;
    }
    const bool movie = movie_shader || MovieDecodeActive();
    const std::int64_t now_ns = SteadyNowNs();
    std::scoped_lock lock{display_movies_mutex};
    auto& entry = DisplayEntry(address);
    entry.movie = movie;
    entry.movie_pending = movie;
    entry.pending_ns = movie ? now_ns : 0;
}

void NoteDisplayWrite(std::uint64_t address, bool movie) {
    if (!address) {
        return;
    }
    const std::int64_t now_ns = SteadyNowNs();
    std::scoped_lock lock{display_movies_mutex};
    auto& entry = DisplayEntry(address);
    if (movie) {
        entry.movie = true;
    } else if (entry.movie_pending &&
               MovieDecodeActiveAt(now_ns, entry.pending_ns, DisplayFollowNs)) {
        // The game's display copy of the movie frame the compute dispatch just wrote.
        entry.movie = true;
    } else {
        entry.movie = false;
    }
    entry.movie_pending = false;
    entry.pending_ns = 0;
}

bool MovieFramePresented(std::uint64_t address) {
    {
        std::scoped_lock lock{display_movies_mutex};
        for (const auto& entry : display_movies) {
            if (address && entry.address == address) {
                return entry.movie;
            }
        }
    }
    return MovieDecodeActive();
}

void ConfigureMovieFsr1(bool enabled, bool rcas, float rcas_attenuation) {
    movie_fsr1_enabled.store(enabled, std::memory_order_relaxed);
    movie_fsr1_rcas.store(rcas, std::memory_order_relaxed);
    movie_fsr1_attenuation.store(rcas_attenuation, std::memory_order_relaxed);
}

bool MovieFsr1Active() {
    return movie_fsr1_enabled.load(std::memory_order_relaxed);
}

bool MovieFsr1Rcas() {
    return movie_fsr1_rcas.load(std::memory_order_relaxed);
}

float MovieFsr1RcasAttenuation() {
    return movie_fsr1_attenuation.load(std::memory_order_relaxed);
}

bool MovieFsr1Applied() {
    return movie_fsr1_applied.load(std::memory_order_acquire);
}

namespace {

// Compact SSE2 host implementation of FidelityFX FSR 1's EASU (the 12-tap edge-directed
// upscale) and RCAS (when the game's sharpening setting is on) for the movie luma plane.
// FSR 1's GPU pass is on the scene/display image at the presenter; this runs in the decoder
// on the native movie frame so a 1080p movie shown at 2560x1600 is upscaled from 1080p, not
// from the already bicubic-scaled display-size frame (and subtitle/HUD/AutoHDR paths stay
// unchanged). Chroma keeps the existing bicubic scale.
using V = __m128;
const V kVZero = _mm_setzero_ps();
const V kVOne = _mm_set1_ps(1.0f);
constexpr float kRcasLimit = 0.25f - 1.0f / 16.0f;
constexpr float kInv255 = 1.0f / 255.0f;

inline V VAbs(V v) { return _mm_andnot_ps(_mm_set1_ps(-0.0f), v); }
inline V VMin(V a, V b) { return _mm_min_ps(a, b); }
inline V VMax(V a, V b) { return _mm_max_ps(a, b); }
inline V VSat(V v) { return VMin(VMax(v, kVZero), kVOne); }
inline V VRcp(V v) {
    const V zero = _mm_cmpeq_ps(v, kVZero);
    return _mm_andnot_ps(zero, _mm_rcp_ps(v)); // 0 -> 0 (no 0*inf NaN in flat areas)
}
inline V VRsq(V v) {
    const V zero = _mm_cmpeq_ps(v, kVZero);
    return _mm_andnot_ps(zero, _mm_rsqrt_ps(v));
}
inline V VSel(V mask, V a, V b) {
    return _mm_or_ps(_mm_and_ps(mask, a), _mm_andnot_ps(mask, b));
}

inline void EasuSet(V& dirx, V& diry, V& len, V ppx, V ppy, int which, V lA, V lB, V lC,
                    V lD, V lE) {
    const V omx = _mm_sub_ps(kVOne, ppx);
    const V omy = _mm_sub_ps(kVOne, ppy);
    V w;
    if (which == 0) w = _mm_mul_ps(omx, omy);
    else if (which == 1) w = _mm_mul_ps(ppx, omy);
    else if (which == 2) w = _mm_mul_ps(omx, ppy);
    else w = _mm_mul_ps(ppx, ppy);
    V lenX = VMax(VAbs(_mm_sub_ps(lD, lC)), VAbs(_mm_sub_ps(lC, lB)));
    V dirX = _mm_sub_ps(lD, lB);
    dirx = _mm_add_ps(dirx, _mm_mul_ps(dirX, w));
    lenX = VSat(_mm_mul_ps(VAbs(dirX), VRcp(lenX)));
    lenX = _mm_mul_ps(lenX, lenX);
    len = _mm_add_ps(len, _mm_mul_ps(lenX, w));
    V lenY = VMax(VAbs(_mm_sub_ps(lE, lC)), VAbs(_mm_sub_ps(lC, lA)));
    V dirY = _mm_sub_ps(lE, lA);
    diry = _mm_add_ps(diry, _mm_mul_ps(dirY, w));
    lenY = VSat(_mm_mul_ps(VAbs(dirY), VRcp(lenY)));
    lenY = _mm_mul_ps(lenY, lenY);
    len = _mm_add_ps(len, _mm_mul_ps(lenY, w));
}

inline void EasuTap(V& aC, V& aW, V offx, V offy, V dirx, V diry, V lenx, V leny, V lob,
                    V clp, V c) {
    V vx = _mm_add_ps(_mm_mul_ps(offx, dirx), _mm_mul_ps(offy, diry));
    V vy = _mm_add_ps(_mm_mul_ps(offx, _mm_sub_ps(kVZero, diry)), _mm_mul_ps(offy, dirx));
    vx = _mm_mul_ps(vx, lenx);
    vy = _mm_mul_ps(vy, leny);
    V d2 = VMin(_mm_add_ps(_mm_mul_ps(vx, vx), _mm_mul_ps(vy, vy)), clp);
    V wB = _mm_sub_ps(_mm_mul_ps(_mm_set1_ps(2.0f / 5.0f), d2), kVOne);
    V wA = _mm_sub_ps(_mm_mul_ps(lob, d2), kVOne);
    wB = _mm_mul_ps(wB, wB);
    wA = _mm_mul_ps(wA, wA);
    wB = _mm_sub_ps(_mm_mul_ps(_mm_set1_ps(25.0f / 16.0f), wB),
                    _mm_set1_ps(25.0f / 16.0f - 1.0f));
    V w = _mm_mul_ps(wB, wA);
    aC = _mm_add_ps(aC, _mm_mul_ps(c, w));
    aW = _mm_add_ps(aW, w);
}

struct LumaSource {
    const std::uint8_t* data;
    int pitch;
    int w, h;
    inline V load4(const int* xs, int y) const {
        const int yy = std::clamp(y, 0, h - 1);
        const int x0 = std::clamp(xs[0], 0, w - 1);
        const int x1 = std::clamp(xs[1], 0, w - 1);
        const int x2 = std::clamp(xs[2], 0, w - 1);
        const int x3 = std::clamp(xs[3], 0, w - 1);
        const std::uint8_t* row = data + std::size_t(yy) * pitch;
        return _mm_set_ps(float(row[x3]) * kInv255, float(row[x2]) * kInv255,
                          float(row[x1]) * kInv255, float(row[x0]) * kInv255);
    }
};

inline V Easu4(const LumaSource& src, const int* xb, int by, V ppx, V ppy) {
    static constexpr int kDx[12] = {0, 1, -1, 0, -1, 1, 2, 0, 1, 2, 0, 1};
    static constexpr int kDy[12] = {-1, -1, 1, 0, 0, 0, 0, 1, 1, 1, 2, 2};
    V t[12];
    for (int k = 0; k < 12; ++k) {
        int xs[4] = {xb[0] + kDx[k], xb[1] + kDx[k], xb[2] + kDx[k], xb[3] + kDx[k]};
        t[k] = src.load4(xs, by + kDy[k]);
    }
    V b = t[0], c = t[1], i = t[2], f = t[3], e = t[4], g = t[5], hh = t[6], j = t[7], k = t[8],
      l = t[9], n = t[10], o = t[11];
    V dirx = kVZero, diry = kVZero, len = kVZero;
    EasuSet(dirx, diry, len, ppx, ppy, 0, b, e, f, g, j);
    EasuSet(dirx, diry, len, ppx, ppy, 1, c, f, g, hh, k);
    EasuSet(dirx, diry, len, ppx, ppy, 2, f, i, j, k, n);
    EasuSet(dirx, diry, len, ppx, ppy, 3, g, j, k, l, o);
    V dir2 = _mm_add_ps(_mm_mul_ps(dirx, dirx), _mm_mul_ps(diry, diry));
    V zro = _mm_cmplt_ps(dir2, _mm_set1_ps(1.0f / 32768.0f));
    V dirR = VSel(zro, kVOne, VRsq(dir2));
    dirx = VSel(zro, kVOne, dirx);
    dirx = _mm_mul_ps(dirx, dirR);
    diry = _mm_mul_ps(diry, dirR);
    len = _mm_mul_ps(len, _mm_set1_ps(0.5f));
    len = _mm_mul_ps(len, len);
    V stretch = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(dirx, dirx), _mm_mul_ps(diry, diry)),
                           VRcp(VMax(VAbs(dirx), VAbs(diry))));
    V lenx = _mm_add_ps(kVOne, _mm_mul_ps(_mm_sub_ps(stretch, kVOne), len));
    V leny = _mm_add_ps(kVOne, _mm_mul_ps(_mm_set1_ps(-0.5f), len));
    V lob = _mm_add_ps(_mm_set1_ps(0.5f),
                       _mm_mul_ps(_mm_set1_ps((1.0f / 4.0f - 0.04f) - 0.5f), len));
    V clp = VRcp(lob);
    V min4 = VMin(VMin(VMin(f, j), g), k);
    V max4 = VMax(VMax(VMax(f, j), g), k);
    V aC = kVZero, aW = kVZero;
    const auto off = [&](float x, float y, V cc) {
        EasuTap(aC, aW, _mm_sub_ps(_mm_set1_ps(x), ppx), _mm_sub_ps(_mm_set1_ps(y), ppy), dirx,
                diry, lenx, leny, lob, clp, cc);
    };
    off(0, -1, b);
    off(1, -1, c);
    off(-1, 1, i);
    off(0, 1, j);
    off(0, 0, f);
    off(-1, 0, e);
    off(1, 1, k);
    off(2, 1, l);
    off(2, 0, hh);
    off(1, 0, g);
    off(1, 2, o);
    off(0, 2, n);
    V res = _mm_div_ps(aC, aW);
    return VMin(max4, VMax(min4, res));
}

struct LumaScratch {
    std::uint32_t w{}, h{};
    std::vector<std::uint8_t> data;
};

inline int MovieThreads() {
    static const int threads = [] {
        const unsigned hw = std::thread::hardware_concurrency();
        return int(std::clamp(hw ? hw : 1u, 1u, 16u));
    }();
    return threads;
}

void ScaleLuma(const LumaSource& src, std::uint8_t* out, std::uint32_t out_pitch,
               std::uint32_t fit_w, std::uint32_t fit_h, bool rcas, float attenuation) {
    const float stepx = float(src.w) / float(fit_w);
    const float offx = 0.5f * stepx - 0.5f;
    const float stepy = float(src.h) / float(fit_h);
    const float offy = 0.5f * stepy - 0.5f;
    thread_local LumaScratch scratch;
    std::uint8_t* easu_out = out;
    if (rcas) {
        if (scratch.w != fit_w || scratch.h != fit_h) {
            scratch.w = fit_w;
            scratch.h = fit_h;
            scratch.data.resize(std::size_t(fit_w) * fit_h);
        }
        easu_out = scratch.data.data();
    }
    const int threads = MovieThreads();
    const auto easu_rows = [&](int tid) {
        for (std::uint32_t oy = std::uint32_t(tid); oy < fit_h; oy += std::uint32_t(threads)) {
            const float ppy = float(oy) * stepy + offy;
            const float fpy = std::floor(ppy);
            const V vppy = _mm_set1_ps(ppy - fpy);
            const int by = int(fpy);
            for (std::uint32_t ox = 0; ox < fit_w; ox += 4) {
                int xb[4];
                float fx[4];
                for (int i = 0; i < 4; ++i) {
                    const std::uint32_t x = std::min(ox + std::uint32_t(i), fit_w - 1);
                    const float ppx = float(x) * stepx + offx;
                    const float f = std::floor(ppx);
                    xb[i] = int(f);
                    fx[i] = ppx - f;
                }
                const V res = Easu4(src, xb, by, _mm_loadu_ps(fx), vppy);
                const V scaled = _mm_mul_ps(res, _mm_set1_ps(255.0f));
                alignas(16) std::int32_t vals[4];
                _mm_storeu_si128(reinterpret_cast<__m128i*>(vals), _mm_cvtps_epi32(scaled));
                const std::uint32_t n = std::min<std::uint32_t>(4, fit_w - ox);
                std::uint8_t* dst_row = easu_out + std::size_t(oy) * (rcas ? fit_w : out_pitch);
                for (std::uint32_t i = 0; i < n; ++i) {
                    dst_row[ox + i] = std::uint8_t(std::clamp(vals[i], 0, 255));
                }
            }
        }
    };
    std::vector<std::thread> workers;
    workers.reserve(std::size_t(threads > 1 ? threads - 1 : 0));
    for (int t = 1; t < threads; ++t) {
        workers.emplace_back(easu_rows, t);
    }
    easu_rows(0);
    for (auto& worker : workers) {
        worker.join();
    }
    if (!rcas) {
        return;
    }
    const V sharp = _mm_set1_ps(std::exp2(-attenuation));
    const V limit = _mm_set1_ps(kRcasLimit);
    const std::uint8_t* rcas_in = scratch.data.data();
    const auto rcas_rows = [&](int tid) {
        const std::uint8_t* in = rcas_in;
        for (std::uint32_t oy = std::uint32_t(tid); oy < fit_h; oy += std::uint32_t(threads)) {
            const int y0 = int(oy);
            const int yb = std::max(y0 - 1, 0), yh = std::min<int>(y0 + 1, int(fit_h) - 1);
            for (std::uint32_t ox = 0; ox < fit_w; ox += 4) {
                const int xs[4] = {int(ox), int(std::min(ox + 1, fit_w - 1)),
                                   int(std::min(ox + 2, fit_w - 1)),
                                   int(std::min(ox + 3, fit_w - 1))};
                alignas(16) float top[4], left[4], mid[4], right[4], bot[4];
                for (int i = 0; i < 4; ++i) {
                    const int x = xs[i];
                    const int xl = std::max(x - 1, 0), xr = std::min<int>(x + 1, int(fit_w) - 1);
                    auto load = [&](int xx, int yy) {
                        return float(in[std::size_t(yy) * fit_w + xx]) * kInv255;
                    };
                    top[i] = load(x, yb);
                    left[i] = load(xl, y0);
                    mid[i] = load(x, y0);
                    right[i] = load(xr, y0);
                    bot[i] = load(x, yh);
                }
                const V B = _mm_loadu_ps(top), D = _mm_loadu_ps(left), E = _mm_loadu_ps(mid);
                const V F = _mm_loadu_ps(right), H = _mm_loadu_ps(bot);
                const V mn4 = VMin(VMin(VMin(B, D), F), H);
                const V mx4 = VMax(VMax(VMax(B, D), F), H);
                // Grayscale RGB (R=G=B=Y): luma times 2 = 4*Y.
                const V hitMin = _mm_mul_ps(VMin(mn4, E), VRcp(_mm_mul_ps(_mm_set1_ps(4.0f), mx4)));
                const V hitMax = _mm_mul_ps(_mm_sub_ps(kVOne, VMax(mx4, E)),
                                            VRcp(_mm_sub_ps(_mm_mul_ps(_mm_set1_ps(4.0f), mn4),
                                                            _mm_set1_ps(4.0f))));
                V lobe = VMax(_mm_sub_ps(kVZero, hitMin), hitMax);
                lobe = _mm_mul_ps(VMax(_mm_sub_ps(kVZero, limit), VMin(lobe, kVZero)), sharp);
                const V rcpL = VRcp(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(4.0f), lobe), kVOne));
                const V sum = _mm_add_ps(
                    _mm_mul_ps(lobe, _mm_add_ps(_mm_add_ps(B, D), _mm_add_ps(F, H))), E);
                const V res = _mm_mul_ps(sum, rcpL);
                alignas(16) float outv[4];
                _mm_storeu_ps(outv, res);
                const std::uint32_t n = std::min<std::uint32_t>(4, fit_w - ox);
                std::uint8_t* dst_row = out + std::size_t(oy) * out_pitch;
                for (std::uint32_t i = 0; i < n; ++i) {
                    dst_row[ox + i] = std::uint8_t(
                        std::clamp(std::lround(outv[i] * 255.0f), 0L, 255L));
                }
            }
        }
    };
    workers.clear();
    for (int t = 1; t < threads; ++t) {
        workers.emplace_back(rcas_rows, t);
    }
    rcas_rows(0);
    for (auto& worker : workers) {
        worker.join();
    }
}

} // namespace

void ScaleMovieLumaFsr1(const std::uint8_t* src_y, std::uint32_t src_pitch,
                        std::uint32_t src_w, std::uint32_t src_h, std::uint8_t* dst_y,
                        std::uint32_t dst_pitch, std::uint32_t left, std::uint32_t top,
                        std::uint32_t fit_w, std::uint32_t fit_h) {
    if (!src_y || !dst_y || !src_w || !src_h || !fit_w || !fit_h) {
        return;
    }
    const LumaSource src{src_y, int(src_pitch), int(src_w), int(src_h)};
    ScaleLuma(src, dst_y + std::size_t(top) * dst_pitch + left, dst_pitch, fit_w, fit_h,
              MovieFsr1Rcas(), MovieFsr1RcasAttenuation());
    movie_fsr1_applied.store(true, std::memory_order_release);
}

bool DisplaySize(std::uint32_t& width, std::uint32_t& height) {
    width = Display().width;
    height = Display().height;
    return width != 0;
}

std::uint32_t ScaledPitch() {
    return Align64(Display().width);
}

std::uint32_t ScaledRows() {
    return Align64(Display().height);
}

std::uint32_t ScaledChromaPitch() {
    return Align64(Display().width / 2) * 2;
}

std::uint64_t ScaledFrameBytes() {
    return std::uint64_t(ScaledPitch()) * ScaledRows() + std::uint64_t(ScaledChromaPitch()) * ScaledRows() / 2;
}

void RecordFrame(std::uint64_t base, std::uint32_t width, std::uint32_t height, std::uint32_t pitch,
                 std::uint32_t rows) {
    movie_fsr1_applied.store(false, std::memory_order_release);
    if (!Display().width || !base) {
        return;
    }
    const std::uint64_t layout = std::uint64_t(width & 0xffff) | std::uint64_t(height & 0xffff) << 16 |
                                 std::uint64_t(pitch & 0xffff) << 32 | std::uint64_t(rows & 0xffff) << 48;
    for (auto& frame : frames) {
        if (frame.base.load(std::memory_order_acquire) == base) {
            frame.layout.store(layout, std::memory_order_release);
            return;
        }
    }
    auto& frame = frames[next.fetch_add(1, std::memory_order_relaxed) % frames.size()];
    frame.base.store(0, std::memory_order_release);
    frame.layout.store(layout, std::memory_order_release);
    frame.base.store(base, std::memory_order_release);
}

std::uint8_t* ScratchFrame(std::uint64_t base) {
    if (!Display().width || !base) {
        return nullptr;
    }
    if (const std::uint64_t address = FindScratch(base)) {
        return reinterpret_cast<std::uint8_t*>(address);
    }
    std::scoped_lock lock{scratch_mutex};
    if (const std::uint64_t address = FindScratch(base)) {
        return reinterpret_cast<std::uint8_t*>(address);
    }
    for (auto& entry : scratch) {
        if (entry.base.load(std::memory_order_acquire)) {
            continue;
        }
        const std::uint64_t bytes = ScaledFrameBytes();
        void* address = runtime_map_guest_memory(bytes);
        if (!address) {
            std::printf("Movie: no scratch frame (%llu bytes) for %#llx; movies are shown as decoded\n",
                        (unsigned long long)bytes, (unsigned long long)base);
            std::fflush(stdout);
            return nullptr;
        }
        entry.address.store(reinterpret_cast<std::uint64_t>(address), std::memory_order_release);
        entry.base.store(base, std::memory_order_release);
        std::printf("Movie: frame buffer %#llx read as %ux%u from %p\n", (unsigned long long)base,
                    Display().width, Display().height, address);
        std::fflush(stdout);
        return static_cast<std::uint8_t*>(address);
    }
    return nullptr;
}

namespace {
// The literals of a shader made for 1920x1088 movie frames: 1/1920, 0.5/1920, 1/1088, 0.5/1088.
constexpr std::uint32_t kU = 0x3a088889, kHalfU = 0x39888889, kV = 0x3a70f0f1, kHalfV = 0x39f0f0f1;
} // namespace

bool IsMovieShader(const std::uint32_t* code, std::size_t words) {
    bool u = false, v = false;
    for (std::size_t i = 0; i < words && !(u && v); ++i) {
        u |= code[i] == kU;
        v |= code[i] == kV;
    }
    return u && v;
}

std::uint64_t ShaderKey(std::uint64_t hash, const std::uint32_t* code, std::size_t words) {
    if (!code) {
        return hash;
    }
    // Per thread: no lock on the draw path; one scan per shader and thread. Movie conversion
    // shaders are registered even without GOW3_MOVIE_SIZE (the 1080p display size), so movie
    // frames can be classified at every resolution.
    thread_local std::unordered_map<std::uint64_t, std::uint64_t> keys;
    if (const auto it = keys.find(hash); it != keys.end()) {
        return it->second;
    }
    std::uint64_t key = hash;
    if (IsMovieShader(code, words)) {
        AddMovieShaderKey(hash);
        if (Display().width) {
            key ^= (std::uint64_t(Display().width) << 32 | Display().height) *
                   0x9e3779b97f4a7c15ull;
            AddMovieShaderKey(key);
        }
    }
    keys.emplace(hash, key);
    return key;
}

bool IsMovieShaderKey(std::uint64_t key) {
    if (!key) {
        return false;
    }
    for (const auto& entry : movie_shader_keys) {
        if (entry.load(std::memory_order_acquire) == key) {
            return true;
        }
    }
    return false;
}

bool MovieShaderConstant(std::uint32_t bits, float& patched) {
    const Size& display = Display();
    if (!display.width) {
        return false;
    }
    // The frame is the display size now; vertically the shader keeps its 1080 / 1088 proportion.
    const float width = float(display.width), height = float(display.height) * 1088.0f / 1080.0f;
    switch (bits) {
    case kU:
        patched = 1.0f / width;
        return true;
    case kHalfU:
        patched = 0.5f / width;
        return true;
    case kV:
        patched = 1.0f / height;
        return true;
    case kHalfV:
        patched = 0.5f / height;
        return true;
    default:
        return false;
    }
}

bool Remap(std::uint64_t& address, std::uint32_t& width, std::uint32_t& height, std::uint32_t& pitch,
           std::uint32_t bits) {
    const Size& display = Display();
    if (!display.width) {
        return false;
    }
    const bool luma = bits == 8 && width == display.width && height == display.height;
    const bool chroma = bits == 16 && width == display.width / 2 && height == display.height / 2;
    if (!luma && !chroma) {
        return false;
    }
    // The player's chroma offset: (width * align(height, 64)) & ~63, in 32 bits.
    const std::uint64_t chroma_offset = std::uint32_t(display.width * Align64(display.height)) & ~63u;
    for (auto& frame : frames) {
        const std::uint64_t base = frame.base.load(std::memory_order_acquire);
        if (!base || address != (luma ? base : base + chroma_offset)) {
            continue;
        }
        if (const std::uint64_t copy = FindScratch(base)) {
            address = luma ? copy : copy + std::uint64_t(ScaledPitch()) * ScaledRows();
            pitch = luma ? ScaledPitch() : ScaledChromaPitch() / 2;
            return true;
        }
        const std::uint64_t layout = frame.layout.load(std::memory_order_acquire);
        const std::uint32_t w = layout & 0xffff, h = (layout >> 16) & 0xffff;
        const std::uint32_t p = (layout >> 32) & 0xffff, rows = (layout >> 48) & 0xffff;
        if (luma) {
            width = w;
            height = h;
            pitch = p;
        } else {
            address = base + std::uint64_t(p) * rows;
            width = w / 2;
            height = h / 2;
            pitch = p / 2;
        }
        return true;
    }
    return false;
}

} // namespace Gow3Movie
