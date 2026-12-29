// SPDX-License-Identifier: GPL-2.0-or-later
// gow3 21 Oct 2026: trophies (gow3_trophies.h).

#include "gow3_trophies.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <SDL3/SDL.h>
#include "gow3_overlay.h"
#include "gow3_settings.h"

namespace Gow3Trophies {
namespace {

struct Entry {
    u64 offset = 0, size = 0;
};

struct TrophyText {
    std::string name, detail;
    char grade = 0;
    bool hidden = false;
};

using SetText = std::map<int, TrophyText>;

std::mutex mutex;
std::string pack;
int list_number = 0;
u32 flags[4]{};
std::map<std::string, Entry> entries; // the pack's files by name
std::map<int, SetText> names;          // trophy texts by list number, from GOW3_TROPHY_NAMES

u32 Be32(const unsigned char* p) {
    return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3];
}
u64 Be64(const unsigned char* p) {
    return u64(Be32(p)) << 32 | Be32(p + 4);
}

// A TRP pack: a big-endian header (magic 0xDCA24D00, version, file size, file count, entry
// size) and from 0x60 one entry per file: a 32-byte name, its offset and size.
bool ReadIndex(const std::string& path) {
    entries.clear();
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) {
        return false;
    }
    unsigned char header[0x60];
    bool ok = std::fread(header, 1, sizeof(header), file) == sizeof(header) &&
              Be32(header) == 0xDCA24D00u;
    const u32 count = ok ? Be32(header + 16) : 0, entry_size = ok ? Be32(header + 20) : 0;
    ok = ok && count < 4096 && entry_size >= 48 && entry_size <= 256;
    std::vector<unsigned char> entry(entry_size);
    for (u32 i = 0; ok && i < count; ++i) {
        if (std::fread(entry.data(), 1, entry_size, file) != entry_size) {
            ok = false;
            break;
        }
        const std::string name(reinterpret_cast<const char*>(entry.data()),
                               strnlen(reinterpret_cast<const char*>(entry.data()), 32));
        entries[name] = Entry{Be64(entry.data() + 32), Be64(entry.data() + 40)};
    }
    std::fclose(file);
    return ok && !entries.empty();
}

std::string Unescape(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) {
            const char next = text[++i];
            out += next == 'n' ? '\n' : next == 't' ? '\t' : next;
        } else {
            out += text[i];
        }
    }
    return out;
}

std::vector<std::string> SplitTabs(const std::string& line) {
    std::vector<std::string> fields;
    size_t start = 0;
    while (true) {
        const size_t tab = line.find('\t', start);
        if (tab == std::string::npos) {
            fields.push_back(line.substr(start));
            break;
        }
        fields.push_back(line.substr(start, tab - start));
        start = tab + 1;
    }
    return fields;
}

int ParseList(const std::string& text) {
    char* end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    return end != text.c_str() && *end == '\0' && value >= 1 && value <= 3 ? int(value) : 0;
}

// The launcher's names cache (tools/trophy_names.py; format gow3-trophy-names, version 1):
//   gow3-trophy-names<TAB>1<TAB>stamp
//   set<TAB>list<TAB>npcommid<TAB>title<TAB>detail
//   trophy<TAB>list<TAB>id<TAB>grade<TAB>hidden<TAB>name<TAB>detail
// Texts are escaped (\t, \n, \\); the stamp is only read by the script that writes it.
bool LoadNames(const std::string& path) {
    names.clear();
    if (path.empty()) {
        return false;
    }
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) {
        return false;
    }
    const bool seek = std::fseek(file, 0, SEEK_END) == 0;
    const long size = seek ? std::ftell(file) : -1;
    if (!seek || size <= 0 || size > (4 << 20) || std::fseek(file, 0, SEEK_SET) != 0) {
        std::fclose(file);
        return false;
    }
    std::string text(size_t(size), '\0');
    const bool read = std::fread(text.data(), 1, text.size(), file) == text.size();
    std::fclose(file);
    if (!read) {
        return false;
    }
    if (const size_t nul = text.find('\0'); nul != std::string::npos) {
        text.resize(nul);
    }
    bool header = false;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) {
            end = text.size();
        }
        std::string line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        const std::vector<std::string> part = SplitTabs(line);
        if (!header) {
            if (part.size() < 2 || part[0] != "gow3-trophy-names" || part[1] != "1") {
                names.clear();
                return false;
            }
            header = true;
            continue;
        }
        if (part[0] == "set" && part.size() >= 5) {
            if (const int list = ParseList(part[1])) {
                names.try_emplace(list);
            }
        } else if (part[0] == "trophy" && part.size() >= 7) {
            const int list = ParseList(part[1]);
            char* number_end = nullptr;
            const long number = std::strtol(part[2].c_str(), &number_end, 10);
            if (list && number_end != part[2].c_str() && *number_end == '\0' && number >= 0 &&
                number < 128) {
                TrophyText trophy;
                trophy.name = Unescape(part[5]);
                trophy.detail = Unescape(part[6]);
                trophy.grade = part[3].size() == 1 ? part[3][0] : 0;
                trophy.hidden = part[4] == "1";
                names[list][int(number)] = std::move(trophy);
            }
        }
    }
    if (!header) {
        names.clear();
        return false;
    }
    return !names.empty();
}

std::string GameName(int list) {
    switch (list) {
    case 1: return "Uncharted: Drake's Fortune";
    case 2: return "Uncharted 2: Among Thieves";
    case 3: return "Uncharted 3: Drake's Deception";
    default: return "Uncharted";
    }
}

bool IsEarned(const u32 bits[4], int id) {
    return id >= 0 && id < 128 && (bits[id / 32] >> (id % 32) & 1);
}

// The trophies of the pack, from its pictures (TROPnnn.PNG); mutex held.
std::vector<int> Ids() {
    std::vector<int> ids;
    for (const auto& [name, entry] : entries) {
        int id = 0;
        char tail[8]{};
        if (name.size() == 11 && std::sscanf(name.c_str(), "TROP%3d.%3s", &id, tail) == 2 &&
            !std::strcmp(tail, "PNG")) {
            ids.push_back(id);
        }
    }
    return ids;
}

// Two soft bell notes, our own sound, on the default output (the runtime opened SDL audio).
// GOW3_TROPHY_SOUND=0: none.
void Chime() {
    static const bool enabled = [] {
        const char* env = std::getenv("GOW3_TROPHY_SOUND");
        return !(env && env[0] == '0');
    }();
    if (!enabled || !SDL_WasInit(SDL_INIT_AUDIO)) {
        return;
    }
    static SDL_AudioStream* stream = [] {
        const SDL_AudioSpec spec{SDL_AUDIO_F32, 2, 48000};
        SDL_AudioStream* s =
            SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (s) {
            SDL_ResumeAudioStreamDevice(s);
        }
        return s;
    }();
    if (!stream) {
        return;
    }
    constexpr int Rate = 48000;
    constexpr float Pi = 3.14159265f;
    const int frames = Rate * 11 / 10;
    std::vector<float> pcm(size_t(frames) * 2, 0.0f);
    const struct {
        float start, hz;
    } notes[] = {{0.0f, 1318.5f}, {0.14f, 1975.5f}}; // E6, B6
    for (const auto& note : notes) {
        const int first = int(note.start * Rate);
        for (int i = first; i < frames; ++i) {
            const float t = float(i - first) / Rate;
            const float envelope = std::min(t / 0.004f, 1.0f) * std::exp(-t / 0.22f);
            const float v = 0.09f * envelope *
                            (std::sin(2 * Pi * note.hz * t) + 0.25f * std::sin(4 * Pi * note.hz * t));
            pcm[size_t(i) * 2] += v;
            pcm[size_t(i) * 2 + 1] += v;
        }
    }
    SDL_PutAudioStreamData(stream, pcm.data(), int(pcm.size() * sizeof(float)));
}

} // namespace

void SetList(const std::string& pack_path, int list, const u32 earned[4]) {
    std::scoped_lock lock{mutex};
    if (pack_path != pack || entries.empty()) {
        pack = pack_path;
        if (!ReadIndex(pack)) {
            std::printf("Trophies: no trophy pack at %s\n", pack.c_str());
        }
    }
    // The cache is loaded even while trophy_names is off: the in-game toggle can show the
    // already-parsed names immediately without restarting or the probe preparing it again.
    const char* names_path = std::getenv("GOW3_TROPHY_NAMES");
    if (!names_path || !names_path[0]) {
        names.clear();
    } else if (!LoadNames(names_path)) {
        std::printf("Trophies: no readable names cache at %s\n", names_path);
        names.clear();
    }
    list_number = list;
    std::memcpy(flags, earned, sizeof(flags));
    int count = 0;
    for (int id = 0; id < 128; ++id) {
        count += IsEarned(flags, id);
    }
    std::printf("Trophies: %s, %zu trophies, %d earned\n", GameName(list).c_str(), Ids().size(), count);
    if (const auto set = names.find(list); set != names.end()) {
        std::printf("Trophies: %zu names for list %d from the launcher's cache\n", set->second.size(), list);
    }
    std::fflush(stdout);
}

void Earned(int id, bool popup) {
    if (id < 0 || id >= 128) {
        return;
    }
    Gow3Png::Image picture;
    std::string line;
    {
        std::scoped_lock lock{mutex};
        flags[id / 32] |= 1u << (id % 32);
        if (!popup) {
            return;
        }
        const std::vector<int> ids = Ids();
        int count = 0;
        for (const int other : ids) {
            count += IsEarned(flags, other);
        }
        char progress[64];
        std::snprintf(progress, sizeof(progress), "%d of %zu trophies", count, ids.size());
        const std::string game = GameName(list_number);
        const std::string* name = nullptr;
        if (Gow3Settings::Get().trophy_names.load()) {
            if (const auto set = names.find(list_number); set != names.end()) {
                if (const auto found = set->second.find(id); found != set->second.end()) {
                    name = &found->second.name;
                }
            }
        }
        line = name && !name->empty() ? *name + "\n" + game + " - " + progress : game + "\n" + progress;
    }
    Picture(id, picture);
    Gow3Overlay::ShowTrophy(std::move(picture), "Trophy earned", line);
    Chime();
}

Summary List() {
    std::scoped_lock lock{mutex};
    Summary summary;
    if (entries.empty()) {
        return summary;
    }
    summary.game = GameName(list_number);
    summary.list = list_number;
    summary.ids = Ids();
    const auto set = names.find(list_number);
    // Off behaves like the old picture-only UI (before the names cache existed): no names,
    // details, hidden flags or grades, and names_loaded stays false for the footer fallback.
    const bool show_names = Gow3Settings::Get().trophy_names.load();
    for (const int id : summary.ids) {
        summary.earned.push_back(IsEarned(flags, id));
        const TrophyText* trophy = nullptr;
        if (show_names && set != names.end()) {
            if (const auto found = set->second.find(id); found != set->second.end()) {
                trophy = &found->second;
            }
        }
        summary.names_loaded = summary.names_loaded || (trophy && !trophy->name.empty());
        summary.names.push_back(trophy ? trophy->name : std::string());
        summary.details.push_back(trophy ? trophy->detail : std::string());
        summary.hidden.push_back(trophy && trophy->hidden);
        summary.grades.push_back(trophy ? trophy->grade : 0);
    }
    return summary;
}

bool Picture(int id, Gow3Png::Image& out) {
    out = {};
    std::string path;
    Entry entry;
    {
        std::scoped_lock lock{mutex};
        char name[16];
        std::snprintf(name, sizeof(name), "TROP%03d.PNG", id);
        const auto it = entries.find(name);
        if (it == entries.end()) {
            return false;
        }
        path = pack;
        entry = it->second;
    }
    if (entry.size == 0 || entry.size > (16u << 20)) {
        return false;
    }
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) {
        return false;
    }
    std::vector<unsigned char> bytes(entry.size);
    const bool read = std::fseek(file, long(entry.offset), SEEK_SET) == 0 &&
                      std::fread(bytes.data(), 1, bytes.size(), file) == bytes.size();
    std::fclose(file);
    return read && Gow3Png::DecodeRgba(bytes.data(), bytes.size(), out);
}

} // namespace Gow3Trophies
