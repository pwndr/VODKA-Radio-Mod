#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace vradio {

struct DecodedChunkInfo {
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;
};

// Local-only Media Foundation audio decoder (MP3, FLAC, OGG, OPUS, WAV, AAC/M4A).
// Never accesses network URLs; opens local files strictly via MFCreateFile + IMFByteStream.
class LocalAudioDecoder {
public:
    LocalAudioDecoder();
    ~LocalAudioDecoder();

    LocalAudioDecoder(const LocalAudioDecoder&) = delete;
    LocalAudioDecoder& operator=(const LocalAudioDecoder&) = delete;

    bool open(const std::filesystem::path& path, uint32_t target_sample_rate, std::string& error_out);
    void close() noexcept;
    bool is_open() const noexcept;

    // Reads the next chunk of interleaved stereo f32 PCM resampled to target_sample_rate.
    // Returns true if frames were produced (or still active), false on EOF or error.
    // Sets `eof_out = true` on clean end-of-stream.
    bool read_stereo_frames(std::vector<float>& out_interleaved, bool& eof_out);

    uint32_t source_sample_rate() const noexcept { return src_rate_; }
    uint32_t source_channels() const noexcept { return src_channels_; }
    uint32_t target_sample_rate() const noexcept { return dst_rate_; }

private:
    struct Impl;
    Impl* impl_ = nullptr;
    uint32_t src_rate_ = 48000;
    uint32_t src_channels_ = 2;
    uint32_t dst_rate_ = 48000;

    // Linear stereo resampler state for exact src_rate -> dst_rate conversion
    double resample_pos_ = 0.0;
    float prev_l_ = 0.0f;
    float prev_r_ = 0.0f;
    bool has_prev_ = false;
};

} // namespace vradio
