#pragma once

#include "metadata.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace vradio {

struct TrackEntry {
    std::filesystem::path path;
    TrackMetadata meta;
};

struct RadioStation {
    std::string name;
    std::filesystem::path dir;
    std::filesystem::path cover_path;
    std::vector<TrackEntry> tracks;
};

bool is_supported_audio_extension(const std::filesystem::path& path);

class RadioLibrary {
public:
    // Scans `music_dir`:
    // - Audio files directly in `music_dir` form a station (named `root_station_name`, default "VODKA").
    // - Each immediate subdirectory with audio files forms its own station named after the folder.
    // - When `shuffle` is true, tracks are shuffled with high-entropy seed (or `seed` if non-zero)
    //   and automatically re-shuffled on cycle wrap without repeating the last-played track back-to-back.
    size_t scan(const std::filesystem::path& music_dir,
                bool shuffle = true,
                uint32_t seed = 0,
                const std::string& root_station_name = "VODKA");

    bool empty() const noexcept { return stations_.empty(); }
    size_t station_count() const noexcept { return stations_.size(); }
    size_t current_station_index() const noexcept { return station_idx_; }
    size_t current_track_index() const noexcept { return track_idx_; }

    const RadioStation* current_station() const noexcept;
    const TrackEntry* current_track() const noexcept;

    const TrackEntry* next_track() noexcept;
    const TrackEntry* prev_track() noexcept;
    const TrackEntry* next_station() noexcept;
    const TrackEntry* prev_station() noexcept;

    const std::vector<RadioStation>& stations() const noexcept { return stations_; }

private:
    std::vector<RadioStation> stations_;
    size_t station_idx_ = 0;
    size_t track_idx_ = 0;
    bool shuffle_ = false;
    std::mt19937 rng_{};
};

} // namespace vradio
