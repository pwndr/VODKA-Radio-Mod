#include "wasapi_output.hpp"

#include <windows.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace vradio {

namespace {

// Dedicated AudioSessionGuid for VODKA Radio Mod so Windows isolates it from vodka.exe's default session.
// {7A4C2E91-9B18-4D72-A63E-3F81B2C90D14}
const GUID kRadioSessionGuid = {
    0x7a4c2e91, 0x9b18, 0x4d72, {0xa6, 0x3e, 0x3f, 0x81, 0xb2, 0xc9, 0x0d, 0x14}
};

const GUID kSubTypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};

template <typename T>
void safe_release(T*& p) noexcept {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

uint32_t float_to_bits(float v) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

float bits_to_float(uint32_t bits) noexcept {
    float v = 0.0f;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

} // namespace

WasapiRadioOutput::WasapiRadioOutput(SpscAudioRing<32768>& ring) : ring_(ring) {}

WasapiRadioOutput::~WasapiRadioOutput() {
    stop();
}

void WasapiRadioOutput::set_volume(float vol) noexcept {
    const float clamped = std::clamp(std::isfinite(vol) ? vol : 0.75f, 0.0f, 1.0f);
    volume_bits_.store(float_to_bits(clamped), std::memory_order_release);
}

bool WasapiRadioOutput::start() {
    if (worker_.joinable()) return true;
    stop_req_.store(false, std::memory_order_release);
    worker_ = std::thread([this]() { thread_main(); });
    return true;
}

void WasapiRadioOutput::stop() {
    stop_req_.store(true, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
}

void WasapiRadioOutput::thread_main() {
    // Keep normal priority: never compete with VODKA's TIME_CRITICAL MMCSS audio decoder/mixer.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);

    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_owned = SUCCEEDED(com_hr);

    std::vector<float> scratch;
    scratch.reserve(4096 * 2);

    while (!stop_req_.load(std::memory_order_acquire)) {
        IMMDeviceEnumerator* enumerator = nullptr;
        IMMDevice* device = nullptr;
        IAudioClient* client = nullptr;
        IAudioRenderClient* render = nullptr;
        HANDLE ev = nullptr;
        WAVEFORMATEX* mix_fmt = nullptr;

        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator),
                                      nullptr,
                                      CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator),
                                      reinterpret_cast<void**>(&enumerator));
        if (SUCCEEDED(hr) && enumerator) {
            hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        }
        if (SUCCEEDED(hr) && device) {
            hr = device->Activate(__uuidof(IAudioClient),
                                  CLSCTX_ALL,
                                  nullptr,
                                  reinterpret_cast<void**>(&client));
        }
        if (SUCCEEDED(hr) && client) {
            hr = client->GetMixFormat(&mix_fmt);
        }

        uint32_t out_rate = 48000;
        uint16_t out_channels = 2;
        bool is_float = true;
        uint16_t out_bits = 32;

        if (SUCCEEDED(hr) && mix_fmt) {
            out_rate = mix_fmt->nSamplesPerSec;
            out_channels = mix_fmt->nChannels;
            out_bits = mix_fmt->wBitsPerSample;
            if (mix_fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
                is_float = true;
            } else if (mix_fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix_fmt->cbSize >= 22) {
                const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mix_fmt);
                is_float = (IsEqualGUID(ext->SubFormat, kSubTypeIeeeFloat) != 0);
            } else {
                is_float = false;
            }
            mix_rate_.store(out_rate, std::memory_order_release);

            ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!ev) {
                hr = E_FAIL;
            }
        }

        if (SUCCEEDED(hr) && client && mix_fmt && ev) {
            // 40 ms shared-mode buffer, event-driven callback, isolated AudioSessionGuid
            const REFERENCE_TIME buf_duration = 400000; // 40 ms in 100 ns units
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                    buf_duration,
                                    0,
                                    mix_fmt,
                                    &kRadioSessionGuid);
        }
        if (SUCCEEDED(hr) && client && ev) {
            hr = client->SetEventHandle(ev);
        }
        if (SUCCEEDED(hr) && client) {
            hr = client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render));
        }

        UINT32 buffer_frames = 0;
        if (SUCCEEDED(hr) && client) {
            hr = client->GetBufferSize(&buffer_frames);
        }

        if (SUCCEEDED(hr) && client && render && ev && buffer_frames > 0) {
            // Prefill silence
            BYTE* init_data = nullptr;
            if (SUCCEEDED(render->GetBuffer(buffer_frames, &init_data)) && init_data) {
                render->ReleaseBuffer(buffer_frames, AUDCLNT_BUFFERFLAGS_SILENT);
            }
            hr = client->Start();
            GainRamp ramp(out_rate, 15.0f);

            while (SUCCEEDED(hr) && !stop_req_.load(std::memory_order_acquire)) {
                const DWORD wait_res = WaitForSingleObject(ev, 50);
                if (stop_req_.load(std::memory_order_acquire)) break;
                if (wait_res != WAIT_OBJECT_0 && wait_res != WAIT_TIMEOUT) break;

                UINT32 padding = 0;
                hr = client->GetCurrentPadding(&padding);
                if (FAILED(hr)) break;
                if (padding >= buffer_frames) continue;

                const UINT32 avail = buffer_frames - padding;
                BYTE* dst = nullptr;
                hr = render->GetBuffer(avail, &dst);
                if (FAILED(hr) || !dst) break;

                callbacks_.fetch_add(1, std::memory_order_relaxed);
                const bool play_now = playing_.load(std::memory_order_acquire);
                const float target_vol = play_now ? bits_to_float(volume_bits_.load(std::memory_order_acquire)) : 0.0f;
                ramp.set_target(target_vol);

                if (!play_now && ramp.current() <= 0.0001f) {
                    render->ReleaseBuffer(avail, AUDCLNT_BUFFERFLAGS_SILENT);
                    continue;
                }

                scratch.resize(static_cast<size_t>(avail) * 2);
                const size_t popped = ring_.pop(scratch.data(), avail);
                if (popped < avail) {
                    std::fill(scratch.begin() + static_cast<std::ptrdiff_t>(popped * 2),
                              scratch.end(),
                              0.0f);
                }
                ramp.apply_stereo_inplace(scratch.data(), avail);

                if (is_float && out_bits == 32) {
                    float* fdst = reinterpret_cast<float*>(dst);
                    if (out_channels == 2) {
                        std::memcpy(fdst, scratch.data(), static_cast<size_t>(avail) * 2 * sizeof(float));
                    } else if (out_channels == 1) {
                        for (UINT32 i = 0; i < avail; ++i) {
                            fdst[i] = 0.5f * (scratch[i * 2] + scratch[i * 2 + 1]);
                        }
                    } else {
                        std::memset(fdst, 0, static_cast<size_t>(avail) * out_channels * sizeof(float));
                        for (UINT32 i = 0; i < avail; ++i) {
                            fdst[i * out_channels] = scratch[i * 2];
                            fdst[i * out_channels + 1] = scratch[i * 2 + 1];
                        }
                    }
                    hr = render->ReleaseBuffer(avail, 0);
                } else if (!is_float && out_bits == 16) {
                    int16_t* sdst = reinterpret_cast<int16_t*>(dst);
                    std::memset(sdst, 0, static_cast<size_t>(avail) * out_channels * sizeof(int16_t));
                    for (UINT32 i = 0; i < avail; ++i) {
                        const int16_t l = static_cast<int16_t>(std::clamp(scratch[i * 2], -1.0f, 1.0f) * 32767.0f);
                        const int16_t r = static_cast<int16_t>(std::clamp(scratch[i * 2 + 1], -1.0f, 1.0f) * 32767.0f);
                        if (out_channels == 1) {
                            sdst[i] = static_cast<int16_t>((static_cast<int32_t>(l) + r) / 2);
                        } else {
                            sdst[i * out_channels] = l;
                            sdst[i * out_channels + 1] = r;
                        }
                    }
                    hr = render->ReleaseBuffer(avail, 0);
                } else {
                    hr = render->ReleaseBuffer(avail, AUDCLNT_BUFFERFLAGS_SILENT);
                }
            }
            client->Stop();
        }

        if (mix_fmt) CoTaskMemFree(mix_fmt);
        if (ev) CloseHandle(ev);
        safe_release(render);
        safe_release(client);
        safe_release(device);
        safe_release(enumerator);

        // Retry slowly if audio device was invalidated or unavailable
        for (int i = 0; i < 20 && !stop_req_.load(std::memory_order_acquire); ++i) {
            Sleep(50);
        }
    }

    if (com_owned) {
        CoUninitialize();
    }
}

uint32_t WasapiRadioOutput::set_other_process_sessions_volume(bool mute, float volume) {
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_owned = SUCCEEDED(com_hr);

    uint32_t updated = 0;
    const DWORD my_pid = GetCurrentProcessId();
    const float clamped_vol = std::clamp(std::isfinite(volume) ? volume : 1.0f, 0.0f, 1.0f);

    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioSessionManager2* mgr = nullptr;
    IAudioSessionEnumerator* sess_enum = nullptr;

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator),
                                  nullptr,
                                  CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&enumerator));
    if (SUCCEEDED(hr) && enumerator) {
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    }
    if (SUCCEEDED(hr) && device) {
        hr = device->Activate(__uuidof(IAudioSessionManager2),
                              CLSCTX_ALL,
                              nullptr,
                              reinterpret_cast<void**>(&mgr));
    }
    if (SUCCEEDED(hr) && mgr) {
        hr = mgr->GetSessionEnumerator(&sess_enum);
    }
    if (SUCCEEDED(hr) && sess_enum) {
        int count = 0;
        if (SUCCEEDED(sess_enum->GetCount(&count)) && count > 0) {
            for (int i = 0; i < count; ++i) {
                IAudioSessionControl* ctrl = nullptr;
                if (FAILED(sess_enum->GetSession(i, &ctrl)) || !ctrl) continue;

                IAudioSessionControl2* ctrl2 = nullptr;
                if (SUCCEEDED(ctrl->QueryInterface(__uuidof(IAudioSessionControl2),
                                                     reinterpret_cast<void**>(&ctrl2))) &&
                    ctrl2) {
                    DWORD pid = 0;
                    GUID grouping = GUID_NULL;
                    ctrl2->GetProcessId(&pid);
                    ctrl->GetGroupingParam(&grouping);

                    if (pid == my_pid && !IsEqualGUID(grouping, kRadioSessionGuid)) {
                        ISimpleAudioVolume* vol = nullptr;
                        if (SUCCEEDED(ctrl->QueryInterface(__uuidof(ISimpleAudioVolume),
                                                             reinterpret_cast<void**>(&vol))) &&
                            vol) {
                            vol->SetMute(mute ? TRUE : FALSE, nullptr);
                            vol->SetMasterVolume(clamped_vol, nullptr);
                            ++updated;
                            safe_release(vol);
                        }
                    }
                    safe_release(ctrl2);
                }
                safe_release(ctrl);
            }
        }
    }

    safe_release(sess_enum);
    safe_release(mgr);
    safe_release(device);
    safe_release(enumerator);

    if (com_owned) {
        CoUninitialize();
    }
    return updated;
}

} // namespace vradio
