#include "playlist.hpp"
#include "utf8_path.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <random>

namespace vradio {

bool is_supported_audio_extension(const std::filesystem::path& path) {
    std::string ext = path_to_utf8(path.extension());
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static constexpr std::array<const char*, 7> kExts = {
        ".mp3", ".flac", ".ogg", ".opus", ".wav", ".m4a", ".aac"
    };
    return std::find(kExts.begin(), kExts.end(), ext) != kExts.end();
}

namespace {

uint32_t make_random_seed(uint32_t explicit_seed) noexcept {
    if (explicit_seed != 0) return explicit_seed;
    std::random_device rd;
    const auto now = static_cast<uint64_t>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count());
    return rd() ^ static_cast<uint32_t>(now) ^ static_cast<uint32_t>(now >> 32);
}

RadioStation scan_single_dir(const std::string& station_name,
                             const std::filesystem::path& dir,
                             bool shuffle,
                             std::mt19937& rng) {
    RadioStation st;
    st.name = station_name;
    st.dir = dir;
    st.cover_path = find_folder_cover(dir);

    std::error_code ec;
    std::vector<std::filesystem::path> audio_files;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        if (is_supported_audio_extension(entry.path())) {
            audio_files.push_back(entry.path());
        }
    }
    std::sort(audio_files.begin(), audio_files.end(),
              [](const std::filesystem::path& a, const std::filesystem::path& b) {
                  return path_to_utf8(a.filename()) < path_to_utf8(b.filename());
              });
    if (shuffle && audio_files.size() > 1) {
        std::shuffle(audio_files.begin(), audio_files.end(), rng);
    }

    st.tracks.reserve(audio_files.size());
    for (const auto& p : audio_files) {
        TrackEntry te;
        te.path = p;
        te.meta = read_track_metadata(p, st.cover_path);
        st.tracks.push_back(std::move(te));
    }
    return st;
}

} // namespace

size_t RadioLibrary::scan(const std::filesystem::path& music_dir,
                          bool shuffle,
                          uint32_t seed,
                          const std::string& root_station_name) {
    stations_.clear();
    station_idx_ = 0;
    track_idx_ = 0;
    shuffle_ = shuffle;
    rng_.seed(make_random_seed(seed));

    std::error_code ec;
    if (!std::filesystem::is_directory(music_dir, ec)) {
        return 0;
    }

    // 1. Loose files directly in music_dir become the primary station (default "VODKA").
    const std::string root_name = root_station_name.empty() ? "VODKA" : root_station_name;
    RadioStation root_station = scan_single_dir(root_name, music_dir, shuffle, rng_);
    if (!root_station.tracks.empty()) {
        stations_.push_back(std::move(root_station));
    }

    // 2. Each immediate subdirectory becomes its own station named after the folder.
    std::vector<std::filesystem::path> subdirs;
    for (const auto& entry : std::filesystem::directory_iterator(music_dir, ec)) {
        if (ec) break;
        if (entry.is_directory(ec)) {
            subdirs.push_back(entry.path());
        }
    }
    std::sort(subdirs.begin(), subdirs.end(),
              [](const std::filesystem::path& a, const std::filesystem::path& b) {
                  return path_to_utf8(a.filename()) < path_to_utf8(b.filename());
              });

    for (const auto& sub : subdirs) {
        RadioStation st = scan_single_dir(path_to_utf8(sub.filename()), sub, shuffle, rng_);
        if (!st.tracks.empty()) {
            stations_.push_back(std::move(st));
        }
    }

    size_t total = 0;
    for (const auto& st : stations_) total += st.tracks.size();
    return total;
}

const RadioStation* RadioLibrary::current_station() const noexcept {
    if (stations_.empty() || station_idx_ >= stations_.size()) return nullptr;
    return &stations_[station_idx_];
}

const TrackEntry* RadioLibrary::current_track() const noexcept {
    const RadioStation* st = current_station();
    if (!st || st->tracks.empty() || track_idx_ >= st->tracks.size()) return nullptr;
    return &st->tracks[track_idx_];
}

const TrackEntry* RadioLibrary::next_track() noexcept {
    if (stations_.empty() || station_idx_ >= stations_.size()) return nullptr;
    auto& tracks = stations_[station_idx_].tracks;
    if (tracks.empty()) return nullptr;

    if (track_idx_ + 1 < tracks.size()) {
        ++track_idx_;
    } else {
        // End of cycle: re-shuffle cleanly in shuffle mode without repeating the just-finished track!
        if (shuffle_ && tracks.size() > 1) {
            const auto last_path = tracks[track_idx_].path;
            std::shuffle(tracks.begin(), tracks.end(), rng_);
            if (tracks[0].path == last_path) {
                std::swap(tracks[0], tracks[1]);
            }
        }
        track_idx_ = 0;
    }
    return &tracks[track_idx_];
}

const TrackEntry* RadioLibrary::prev_track() noexcept {
    const RadioStation* st = current_station();
    if (!st || st->tracks.empty()) return nullptr;
    track_idx_ = (track_idx_ == 0) ? (st->tracks.size() - 1) : (track_idx_ - 1);
    return &st->tracks[track_idx_];
}

const TrackEntry* RadioLibrary::next_station() noexcept {
    if (stations_.empty()) return nullptr;
    station_idx_ = (station_idx_ + 1) % stations_.size();
    track_idx_ = 0;
    return current_track();
}

const TrackEntry* RadioLibrary::prev_station() noexcept {
    if (stations_.empty()) return nullptr;
    station_idx_ = (station_idx_ == 0) ? (stations_.size() - 1) : (station_idx_ - 1);
    track_idx_ = 0;
    return current_track();
}

} // namespace vradio
