#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace vradio {

struct TrackMetadata {
    std::string title;
    std::string artist;
    std::string album;
    std::vector<uint8_t> cover_bytes; // Encoded PNG/JPEG/BMP bytes if present
    std::string cover_mime;
};

// Pure byte-buffer parsers (unit-testable without touching the filesystem).
bool parse_id3v2_metadata(const std::vector<uint8_t>& data, TrackMetadata& out);
bool parse_flac_metadata(const std::vector<uint8_t>& data, TrackMetadata& out);
bool parse_ogg_metadata(const std::vector<uint8_t>& data, TrackMetadata& out);
bool parse_flac_picture_block(const uint8_t* ptr, size_t len,
                              std::vector<uint8_t>& out_bytes,
                              std::string& out_mime);

// Extracts title/artist/album/cover from a local audio file, falling back to
// folder cover art (cover.png/jpg, folder.png/jpg, station.png/jpg) and filename.
TrackMetadata read_track_metadata(const std::filesystem::path& audio_path,
                                  const std::filesystem::path& station_cover_path = {});

// Finds an image cover inside a station folder if present.
std::filesystem::path find_folder_cover(const std::filesystem::path& dir);

// Base64 helper (used for OGG METADATA_BLOCK_PICTURE).
std::vector<uint8_t> base64_decode(const std::string& input);

} // namespace vradio
