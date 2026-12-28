#include "gow3_movie.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unordered_map>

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

// The keys of the movie shaders seen (ShaderKey), for CoverDisplay.
std::array<std::atomic<std::uint64_t>, 8> movie_keys{};
std::atomic<bool> movie_keys_present{false};
// The last decoded movie frame's steady-clock nanosecond timestamp (shared movie detection).
std::atomic<std::int64_t> last_decoded_frame_ns{0};
// Raw and display-size patched keys of movie conversion shaders seen by ShaderKey, for
// NoteDisplayStorageWrite / NoteDisplayDraw (no GOW3_MOVIE_SIZE required).
std::array<std::atomic<std::uint64_t>, 16> movie_shader_keys{};

// Latest native decoded movie frame size (for the GPU movie FSR 1 effective source).
std::atomic<std::uint32_t> native_width{0};
std::atomic<std::uint32_t> native_height{0};

// Movie frames each display buffer last held (shared by movie FSR 1 and movie AutoHDR).
struct DisplayMovie {
    std::uint64_t address = 0;
    bool movie = false;
    bool movie_pending = false; // a movie compute dispatch wrote it for the coming draw
    std::int64_t pending_ns = 0;
    // Movie content was written to this display buffer since the last present. Non-movie
    // writes in the same presentation interval (the game's display copy, subtitles, HUD) do
    // not clear the frame's movie classification.
    bool frame_movie_write = false;
};
std::array<DisplayMovie, 16> display_movies{};
std::uint32_t next_display = 0;
std::mutex display_movies_mutex;
/// A display copy draw after the movie compute dispatch is the same frame; after a movie ends a
/// new frame's non-movie draw is at least one frame interval later and must not keep the flag.
constexpr std::int64_t DisplayFollowNs = 4'000'000;

bool IsMovieKey(std::uint64_t key) {
    for (const auto& entry : movie_keys) {
        if (entry.load(std::memory_order_acquire) == key) {
            return true;
        }
    }
    return false;
}

void AddMovieKey(std::uint64_t key) {
    movie_keys_present.store(true, std::memory_order_release);
    if (IsMovieKey(key)) {
        return;
    }
    for (auto& entry : movie_keys) {
        std::uint64_t empty = 0;
        if (entry.compare_exchange_strong(empty, key, std::memory_order_acq_rel)) {
            return;
        }
        if (empty == key) {
            return;
        }
    }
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

std::uint64_t FindScratch(std::uint64_t base) {
    for (auto& entry : scratch) {
        if (entry.base.load(std::memory_order_acquire) == base) {
            return entry.address.load(std::memory_order_acquire);
        }
    }
    return 0;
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
    const std::int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    return MovieDecodeActiveAt(now_ns, LastDecodedFrameNs());
}

namespace {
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
    entry.frame_movie_write = false;
    return entry;
}
} // namespace

void NoteDisplayComputeWrite(std::uint64_t address, bool movie_shader) {
    if (!address) {
        return;
    }
    const bool movie = movie_shader || MovieDecodeActive();
    const std::int64_t now_ns = SteadyNowNs();
    std::scoped_lock lock{display_movies_mutex};
    auto& entry = DisplayEntry(address);
    if (!movie && entry.frame_movie_write) {
        // A non-movie compute dispatch after movie content in the same presentation interval is
        // still part of that movie frame; only the compute dispatch owns the follow window.
        entry.movie = true;
        entry.movie_pending = false;
        entry.pending_ns = 0;
        return;
    }
    entry.movie = movie;
    entry.movie_pending = movie;
    entry.pending_ns = movie ? now_ns : 0;
    if (movie) {
        entry.frame_movie_write = true;
    }
}

void NoteDisplayWrite(std::uint64_t address, bool movie) {
    if (!address) {
        return;
    }
    const std::int64_t now_ns = SteadyNowNs();
    std::scoped_lock lock{display_movies_mutex};
    auto& entry = DisplayEntry(address);
    if (movie) {
        // A movie display draw: no compute-dispatch follow window (that belongs only to
        // NoteDisplayComputeWrite); the frame interval marker covers copies/overlays.
        entry.movie = true;
        entry.movie_pending = false;
        entry.pending_ns = 0;
        entry.frame_movie_write = true;
    } else if (entry.frame_movie_write) {
        // A non-movie draw after movie content in the same presentation interval is either the
        // game's display copy of that movie frame or subtitles/HUD drawn over it. Both are
        // still movie content for the presented frame. The follow window is only for a movie
        // compute dispatch whose copy arrives after the present boundary in tests/drivers.
        entry.movie = true;
        entry.movie_pending = false;
        entry.pending_ns = 0;
    } else if (entry.movie_pending &&
               MovieDecodeActiveAt(now_ns, entry.pending_ns, DisplayFollowNs)) {
        // The game's display copy of the movie frame the compute dispatch just wrote.
        entry.movie = true;
        entry.movie_pending = false;
        entry.pending_ns = 0;
    } else {
        entry.movie = false;
        entry.movie_pending = false;
        entry.pending_ns = 0;
    }
}

bool MovieFramePresented(std::uint64_t address) {
    bool result = false;
    bool found = false;
    {
        std::scoped_lock lock{display_movies_mutex};
        for (auto& entry : display_movies) {
            if (address && entry.address == address) {
                result = entry.movie;
                found = true;
                // A new presentation interval starts for this buffer: only movie writes after
                // this belong to its next frame, so the first gameplay frame returns non-movie
                // immediately. Other buffers keep their in-progress frame markers.
                entry.frame_movie_write = false;
            }
        }
    }
    if (!found) {
        result = MovieDecodeActive();
    }
    return result;
}

bool NativeSize(std::uint32_t& width, std::uint32_t& height) {
    width = native_width.load(std::memory_order_acquire);
    height = native_height.load(std::memory_order_acquire);
    return width != 0 && height != 0;
}

bool StretchMovies() {
    static const bool stretch = [] {
        const char* env = std::getenv("GOW3_MOVIE_STRETCH");
        return env && env[0] == '1';
    }();
    return stretch;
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
    if (width && height) {
        native_width.store(width, std::memory_order_release);
        native_height.store(height, std::memory_order_release);
    }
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
            AddMovieKey(key);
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

void CoverDisplay(std::uint64_t key, std::uint32_t threads_x, std::uint32_t threads_y,
                  std::uint32_t& groups_x, std::uint32_t& groups_y) {
    // Called for every compute dispatch: no movie shader has been compiled yet in most
    // sessions, so leave before touching the display size or the key table.
    if (!movie_keys_present.load(std::memory_order_acquire)) {
        return;
    }
    const Size& display = Display();
    if (!display.width || !threads_x || !threads_y) {
        return;
    }
    // The player's dispatch count is the display size divided by the thread count, rounded
    // down. When both dimensions already divide exactly the patch cannot add any group.
    if (display.width % threads_x == 0 && display.height % threads_y == 0) {
        return;
    }
    if (!IsMovieKey(key)) {
        return;
    }
    groups_x = std::max(groups_x, (display.width + threads_x - 1) / threads_x);
    groups_y = std::max(groups_y, (display.height + threads_y - 1) / threads_y);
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
