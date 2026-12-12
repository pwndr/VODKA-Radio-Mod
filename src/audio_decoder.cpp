#include "audio_decoder.hpp"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <sstream>

namespace vradio {

namespace {

template <typename T>
void safe_release(T*& p) noexcept {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

std::string hr_to_string(HRESULT hr) {
    std::ostringstream oss;
    oss << "0x" << std::hex << static_cast<uint32_t>(hr);
    return oss.str();
}

} // namespace

struct LocalAudioDecoder::Impl {
    bool com_init = false;
    bool mf_init = false;
    IMFByteStream* byte_stream = nullptr;
    IMFSourceReader* reader = nullptr;
};

LocalAudioDecoder::LocalAudioDecoder() : impl_(new Impl()) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        impl_->com_init = true;
    }
    hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (SUCCEEDED(hr)) {
        impl_->mf_init = true;
    }
}

LocalAudioDecoder::~LocalAudioDecoder() {
    close();
    if (impl_) {
        if (impl_->mf_init) {
            MFShutdown();
            impl_->mf_init = false;
        }
        if (impl_->com_init) {
            CoUninitialize();
            impl_->com_init = false;
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool LocalAudioDecoder::is_open() const noexcept {
    return impl_ && impl_->reader != nullptr;
}

void LocalAudioDecoder::close() noexcept {
    if (!impl_) return;
    safe_release(impl_->reader);
    safe_release(impl_->byte_stream);
    resample_pos_ = 0.0;
    prev_l_ = 0.0f;
    prev_r_ = 0.0f;
    has_prev_ = false;
}

bool LocalAudioDecoder::open(const std::filesystem::path& path,
                             uint32_t target_sample_rate,
                             std::string& error_out) {
    close();
    error_out.clear();
    if (!impl_ || !impl_->mf_init) {
        error_out = "Media Foundation failed to initialize";
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        error_out = "File does not exist or is not a regular local file";
        return false;
    }

    dst_rate_ = (target_sample_rate >= 8000 && target_sample_rate <= 192000) ? target_sample_rate : 48000;

    // Strictly local file byte stream (MF_ACCESSMODE_READ, never invokes network resolvers).
    const std::wstring wpath = path.wstring();
    HRESULT hr = MFCreateFile(MF_ACCESSMODE_READ,
                              MF_OPENMODE_FAIL_IF_NOT_EXIST,
                              MF_FILEFLAGS_NONE,
                              wpath.c_str(),
                              &impl_->byte_stream);
    if (FAILED(hr) || !impl_->byte_stream) {
        error_out = "MFCreateFile failed: " + hr_to_string(hr);
        close();
        return false;
    }

    IMFAttributes* attrs = nullptr;
    hr = MFCreateAttributes(&attrs, 2);
    if (SUCCEEDED(hr) && attrs) {
        attrs->SetUINT32(MF_LOW_LATENCY, FALSE);
        attrs->SetUINT32(MF_SOURCE_READER_DISABLE_DXVA, TRUE);
    }

    hr = MFCreateSourceReaderFromByteStream(impl_->byte_stream, attrs, &impl_->reader);
    safe_release(attrs);
    if (FAILED(hr) || !impl_->reader) {
        error_out = "MFCreateSourceReaderFromByteStream failed: " + hr_to_string(hr);
        close();
        return false;
    }

    // Select ONLY the first audio stream.
    impl_->reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    hr = impl_->reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE);
    if (FAILED(hr)) {
        error_out = "No audio stream in file: " + hr_to_string(hr);
        close();
        return false;
    }

    // Ask for uncompressed 32-bit IEEE float PCM.
    IMFMediaType* partial = nullptr;
    hr = MFCreateMediaType(&partial);
    if (FAILED(hr) || !partial) {
        error_out = "MFCreateMediaType failed: " + hr_to_string(hr);
        close();
        return false;
    }
    partial->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    partial->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);

    hr = impl_->reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                                            nullptr,
                                            partial);
    safe_release(partial);
    if (FAILED(hr)) {
        error_out = "SetCurrentMediaType(Float) failed: " + hr_to_string(hr);
        close();
        return false;
    }

    // Query actual negotiated output type so we handle mono/multi-channel and any sample rate accurately.
    IMFMediaType* actual = nullptr;
    hr = impl_->reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &actual);
    if (FAILED(hr) || !actual) {
        error_out = "GetCurrentMediaType failed: " + hr_to_string(hr);
        close();
        return false;
    }

    UINT32 rate = 48000;
    UINT32 channels = 2;
    UINT32 bits = 32;
    actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
    actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
    actual->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
    safe_release(actual);

    if (rate < 8000 || rate > 384000 || channels == 0 || channels > 8 || bits != 32) {
        error_out = "Unsupported decoded audio format";
        close();
        return false;
    }

    src_rate_ = rate;
    src_channels_ = channels;
    resample_pos_ = 0.0;
    has_prev_ = false;
    return true;
}

bool LocalAudioDecoder::read_stereo_frames(std::vector<float>& out_interleaved, bool& eof_out) {
    out_interleaved.clear();
    eof_out = false;
    if (!is_open()) return false;

    DWORD stream_idx = 0;
    DWORD flags = 0;
    LONGLONG timestamp = 0;
    IMFSample* sample = nullptr;

    HRESULT hr = impl_->reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                                           0,
                                           &stream_idx,
                                           &flags,
                                           &timestamp,
                                           &sample);
    if (FAILED(hr)) {
        safe_release(sample);
        return false;
    }
    if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) {
        safe_release(sample);
        eof_out = true;
        return false;
    }
    if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0) {
        IMFMediaType* actual = nullptr;
        if (SUCCEEDED(impl_->reader->GetCurrentMediaType(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &actual)) &&
            actual) {
            UINT32 rate = src_rate_;
            UINT32 ch = src_channels_;
            actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
            actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
            if (rate >= 8000 && rate <= 384000) src_rate_ = rate;
            if (ch >= 1 && ch <= 8) src_channels_ = ch;
            safe_release(actual);
        }
    }
    if (!sample) {
        return true; // Empty sample, keep reading
    }

    IMFMediaBuffer* buf = nullptr;
    hr = sample->ConvertToContiguousBuffer(&buf);
    safe_release(sample);
    if (FAILED(hr) || !buf) {
        return false;
    }

    BYTE* raw = nullptr;
    DWORD max_len = 0;
    DWORD cur_len = 0;
    hr = buf->Lock(&raw, &max_len, &cur_len);
    if (FAILED(hr) || !raw) {
        safe_release(buf);
        return false;
    }

    const size_t bytes_per_frame = static_cast<size_t>(src_channels_) * sizeof(float);
    const size_t in_frames = (bytes_per_frame > 0) ? (cur_len / bytes_per_frame) : 0;

    std::vector<float> stereo;
    stereo.resize(in_frames * 2);
    const float* fraw = reinterpret_cast<const float*>(raw);

    for (size_t i = 0; i < in_frames; ++i) {
        float l = 0.0f;
        float r = 0.0f;
        if (src_channels_ == 1) {
            l = r = fraw[i];
        } else if (src_channels_ == 2) {
            l = fraw[i * 2];
            r = fraw[i * 2 + 1];
        } else {
            // Simple downmix for >2 channels (FL/FR + 0.707 * Center if present)
            l = fraw[i * src_channels_];
            r = fraw[i * src_channels_ + 1];
            if (src_channels_ >= 3) {
                const float c = fraw[i * src_channels_ + 2] * 0.7071f;
                l = (l + c) * 0.7071f;
                r = (r + c) * 0.7071f;
            }
        }
        stereo[i * 2] = std::isfinite(l) ? l : 0.0f;
        stereo[i * 2 + 1] = std::isfinite(r) ? r : 0.0f;
    }

    buf->Unlock();
    safe_release(buf);

    if (in_frames == 0) {
        return true;
    }

    if (src_rate_ == dst_rate_) {
        out_interleaved = std::move(stereo);
        return true;
    }

    // Linear stereo resampling from src_rate_ -> dst_rate_
    const double step = static_cast<double>(src_rate_) / static_cast<double>(dst_rate_);
    const size_t est_out = static_cast<size_t>(std::ceil(static_cast<double>(in_frames) / step)) + 4;
    out_interleaved.reserve(est_out * 2);

    while (resample_pos_ < static_cast<double>(in_frames)) {
        const long long idx0 = static_cast<long long>(std::floor(resample_pos_));
        const double frac = resample_pos_ - static_cast<double>(idx0);
        const long long idx1 = idx0 + 1;

        float l0 = 0.0f, r0 = 0.0f;
        if (idx0 < 0) {
            l0 = has_prev_ ? prev_l_ : stereo[0];
            r0 = has_prev_ ? prev_r_ : stereo[1];
        } else {
            l0 = stereo[static_cast<size_t>(idx0) * 2];
            r0 = stereo[static_cast<size_t>(idx0) * 2 + 1];
        }

        float l1 = l0, r1 = r0;
        if (idx1 >= 0 && static_cast<size_t>(idx1) < in_frames) {
            l1 = stereo[static_cast<size_t>(idx1) * 2];
            r1 = stereo[static_cast<size_t>(idx1) * 2 + 1];
        }

        out_interleaved.push_back(static_cast<float>(l0 + (l1 - l0) * frac));
        out_interleaved.push_back(static_cast<float>(r0 + (r1 - r0) * frac));
        resample_pos_ += step;
    }

    resample_pos_ -= static_cast<double>(in_frames);
    prev_l_ = stereo[(in_frames - 1) * 2];
    prev_r_ = stereo[(in_frames - 1) * 2 + 1];
    has_prev_ = true;
    return true;
}

} // namespace vradio
