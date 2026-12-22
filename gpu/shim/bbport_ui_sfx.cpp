// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_ui_sfx.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>
#include "bbport_game_menu.h"
#include "bbport_settings.h"

extern "C" {
#include "libatrac9.h"
int runtime_file_host_path(const char* guest, char* out, std::size_t size);
}

namespace BbUiSfx {
namespace {

constexpr int kOutSampleRate = 48000;
constexpr int kOutChannels = 2;
constexpr int kMaxVoices = 12;
constexpr int kSoundCount = static_cast<int>(Sound::Count);

struct ClipSpec {
    Sound sound;
    const char* fsb_name;
    float base_gain;
    int cooldown_ms;
    float dry_gain;
    float wet_gain;
};

// Matches launcher_v2/ui/app.js Gothic Stone-Chamber Stereo Reverb (dry 0.88, wet 0.34) for all
// UI navigation clips, calibrated to match Bloodborne's native FMOD main-menu bus headroom across
// the full System -> Environment -> Sound Effects (0..10) perceptual volume curve.
// All 7 native menu clips share uniform base_gain so their internal .fsb loudness ratios stay 1:1
// with FromSoftware's own menu mix; full-scale 0 dBFS stereo bells are trimmed to sit cleanly in mix.
constexpr std::array<ClipSpec, kSoundCount> kClipSpecs = {{
    {Sound::Hover, "CURSOL_MOVE", 0.54f, 45, 0.88f, 0.34f},
    {Sound::Select, "CURSOL_SELECT", 0.54f, 25, 0.88f, 0.34f},
    {Sound::Confirm, "CURSOL_OK", 0.54f, 40, 0.88f, 0.34f},
    {Sound::Cancel, "CURSOL_CANCEL", 0.54f, 30, 0.88f, 0.34f},
    {Sound::MenuOpen, "menu_open", 0.54f, 60, 0.88f, 0.34f},
    {Sound::MenuClose, "menu_close", 0.54f, 60, 0.88f, 0.34f},
    {Sound::TabSwitch, "mainmenu_categoly_kirikae", 0.54f, 40, 0.88f, 0.34f},
    {Sound::BellHost, "bell_host_oneshot_new", 0.34f, 250, 0.90f, 0.28f},
    {Sound::BellFriend, "bell_friend_oneshot_new", 0.34f, 250, 0.90f, 0.28f},
    {Sound::BellCancel, "bell_cansel", 0.34f, 200, 0.90f, 0.28f},
    {Sound::InvasionOmen, "multi_yocho_start_1shot", 0.34f, 500, 0.90f, 0.28f},
    {Sound::TravelWarp, "multi_kikan", 0.42f, 250, 0.90f, 0.28f},
}};

struct DecodedClip {
    std::vector<float> stereo_48k; // interleaved L,R float32 @ 48 kHz
};

struct Voice {
    const float* data = nullptr;
    std::size_t samples = 0; // total float elements (frames * 2)
    std::size_t pos = 0;
    float gain = 1.0f;
    bool active = false;
};

std::once_flag g_init_once;
std::atomic<bool> g_ready{false};
std::atomic<int> g_loaded_count{0};
std::array<DecodedClip, kSoundCount> g_clips{};

std::mutex g_mixer_mutex;
std::array<Voice, kMaxVoices> g_voices{};
std::atomic<int> g_active_voices{0};
SDL_AudioStream* g_stream = nullptr;
bool g_stream_tried = false;
float g_env_gain = 1.0f;
std::array<std::int64_t, kSoundCount> g_last_play_ms{};

inline std::uint32_t ReadU32(const std::uint8_t* p) {
    std::uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline std::uint64_t ReadU64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::filesystem::path LocateMainFsb() {
    namespace fs = std::filesystem;
    std::error_code ec;
    char host_path[1024]{};

    // Prefer English/modded direct path if present.
    if (runtime_file_host_path("/app0/dvdroot_ps4/sound/sprj_main_eng.fsb", host_path, sizeof(host_path)) == 0) {
        fs::path p(host_path);
        if (fs::is_regular_file(p, ec)) {
            return p;
        }
    }

    // Otherwise scan dvdroot_ps4/sound for any regional sprj_main_*.fsb (e.g. sprj_main_ded.fsb).
    if (runtime_file_host_path("/app0/dvdroot_ps4/sound", host_path, sizeof(host_path)) == 0) {
        fs::path snd_dir(host_path);
        if (fs::is_directory(snd_dir, ec)) {
            for (const auto& entry : fs::directory_iterator(snd_dir, ec)) {
                if (!entry.is_regular_file(ec)) {
                    continue;
                }
                const std::string fn = entry.path().filename().string();
                if (fn.rfind("sprj_main_", 0) == 0 && fn.size() > 4 &&
                    fn.substr(fn.size() - 4) == ".fsb") {
                    return entry.path();
                }
            }
        }
    }
    return {};
}

std::vector<float> DecodeAt9ToStereo48k(const std::uint8_t* at9_data, std::size_t at9_size,
                                        std::uint32_t target_samples,
                                        const std::uint8_t config_data[4]) {
    void* handle = Atrac9GetHandle();
    if (!handle) {
        return {};
    }
    unsigned char cfg[4] = {config_data[0], config_data[1], config_data[2], config_data[3]};
    if (Atrac9InitDecoder(handle, cfg) != 0) {
        Atrac9ReleaseHandle(handle);
        return {};
    }
    Atrac9CodecInfo info{};
    if (Atrac9GetCodecInfo(handle, &info) != 0 || info.superframeSize <= 0 ||
        info.frameSamples <= 0 || info.channels <= 0 || info.samplingRate <= 0) {
        Atrac9ReleaseHandle(handle);
        return {};
    }

    const std::size_t ch = static_cast<std::size_t>(info.channels);
    const std::size_t fsamp = static_cast<std::size_t>(info.frameSamples);
    std::vector<float> stereo_src;
    stereo_src.reserve((static_cast<std::size_t>(target_samples) + fsamp) * 2u);
    std::vector<short> frame_buf(fsamp * ch);

    constexpr float kInv32768 = 1.0f / 32768.0f;
    std::size_t sf_off = 0;
    std::size_t decoded_frames = 0;
    while (sf_off + static_cast<std::size_t>(info.superframeSize) <= at9_size) {
        std::size_t pos = sf_off;
        for (int f = 0; f < info.framesInSuperframe; ++f) {
            int used = 0;
            const int rc = Atrac9Decode(handle, at9_data + pos, frame_buf.data(), &used);
            if (rc != 0 || used <= 0) {
                break;
            }
            pos += static_cast<std::size_t>(used);
            const std::size_t take =
                (target_samples > 0 && decoded_frames + fsamp > target_samples)
                    ? (target_samples - decoded_frames)
                    : fsamp;
            if (ch == 1) {
                // Equal-power -3 dB center pan (matches FMOD's 2D mono->stereo pan law).
                constexpr float kCenterPan = 0.70710678f;
                for (std::size_t s = 0; s < take; ++s) {
                    const float v = float(frame_buf[s]) * kInv32768 * kCenterPan;
                    stereo_src.push_back(v);
                    stereo_src.push_back(v);
                }
            } else if (ch == 4) {
                for (std::size_t s = 0; s < take; ++s) {
                    const float fl = float(frame_buf[s * 4 + 0]) * kInv32768;
                    const float fr = float(frame_buf[s * 4 + 1]) * kInv32768;
                    const float rl = float(frame_buf[s * 4 + 2]) * kInv32768;
                    const float rr = float(frame_buf[s * 4 + 3]) * kInv32768;
                    stereo_src.push_back(std::clamp(fl * 0.65f + rl * 0.48f, -1.0f, 1.0f));
                    stereo_src.push_back(std::clamp(fr * 0.65f + rr * 0.48f, -1.0f, 1.0f));
                }
            } else {
                for (std::size_t s = 0; s < take; ++s) {
                    stereo_src.push_back(float(frame_buf[s * ch + 0]) * kInv32768);
                    stereo_src.push_back(float(frame_buf[s * ch + 1]) * kInv32768);
                }
            }
            decoded_frames += take;
            if (target_samples > 0 && decoded_frames >= target_samples) {
                break;
            }
        }
        sf_off += static_cast<std::size_t>(info.superframeSize);
        if (target_samples > 0 && decoded_frames >= target_samples) {
            break;
        }
    }
    Atrac9ReleaseHandle(handle);

    if (stereo_src.empty()) {
        return {};
    }
    if (info.samplingRate == kOutSampleRate) {
        return stereo_src;
    }

    // Linear resample to 48 kHz so clips encoded at 24 kHz / 44.1 kHz play at exact native pitch.
    const std::size_t src_frames = stereo_src.size() / 2u;
    const double ratio = double(kOutSampleRate) / double(info.samplingRate);
    const std::size_t dst_frames = std::max<std::size_t>(1, static_cast<std::size_t>(std::llround(src_frames * ratio)));
    std::vector<float> out(dst_frames * 2u);
    for (std::size_t i = 0; i < dst_frames; ++i) {
        const double src_pos = double(i) / ratio;
        const std::size_t idx0 = std::min(src_frames - 1, static_cast<std::size_t>(src_pos));
        const std::size_t idx1 = std::min(src_frames - 1, idx0 + 1);
        const float frac = static_cast<float>(src_pos - double(idx0));
        out[i * 2 + 0] = stereo_src[idx0 * 2 + 0] + (stereo_src[idx1 * 2 + 0] - stereo_src[idx0 * 2 + 0]) * frac;
        out[i * 2 + 1] = stereo_src[idx0 * 2 + 1] + (stereo_src[idx1 * 2 + 1] - stereo_src[idx0 * 2 + 1]) * frac;
    }
    return out;
}

// Iterative in-place radix-2 Cooley-Tukey FFT used once on the background loader thread to bake
// the exact Gothic Stone-Chamber Stereo Reverb (launcher_v2/ui/app.js) at zero runtime CPU cost.
struct ComplexF {
    float r = 0.0f;
    float i = 0.0f;
};

void FftRadix2(std::vector<ComplexF>& a, bool inverse) {
    const std::size_t n = a.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            std::swap(a[i], a[j]);
        }
    }
    constexpr double kPi = 3.14159265358979323846;
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const double ang = (inverse ? 2.0 : -2.0) * kPi / double(len);
        const ComplexF wlen{static_cast<float>(std::cos(ang)), static_cast<float>(std::sin(ang))};
        for (std::size_t i = 0; i < n; i += len) {
            ComplexF w{1.0f, 0.0f};
            const std::size_t half = len >> 1;
            for (std::size_t j = 0; j < half; ++j) {
                const ComplexF u = a[i + j];
                const ComplexF v{a[i + j + half].r * w.r - a[i + j + half].i * w.i,
                                 a[i + j + half].r * w.i + a[i + j + half].i * w.r};
                a[i + j] = {u.r + v.r, u.i + v.i};
                a[i + j + half] = {u.r - v.r, u.i - v.i};
                const float wr = w.r * wlen.r - w.i * wlen.i;
                const float wi = w.r * wlen.i + w.i * wlen.r;
                w = {wr, wi};
            }
        }
    }
    if (inverse) {
        const float inv_n = 1.0f / float(n);
        for (ComplexF& x : a) {
            x.r *= inv_n;
            x.i *= inv_n;
        }
    }
}

struct ChamberReverbIr {
    static constexpr std::size_t kIrFrames = 64800;    // 1.35 s @ 48 kHz (exact launcher parity)
    static constexpr std::size_t kBlockFrames = 65536; // kBlockFrames + kIrFrames = 130336 <= 131072
    static constexpr std::size_t kFftSize = 131072;
    std::array<std::vector<ComplexF>, 2> ir_fft;

    void Build() {
        constexpr std::size_t kPreDelay = 672; // 14 ms @ 48 kHz
        std::array<std::vector<float>, 2> ir;
        std::uint32_t rng = 0xBB100D37u;
        auto next_uniform = [&]() -> float {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            return float(rng) * (2.0f / 4294967295.0f) - 1.0f;
        };

        double sum_sq = 0.0;
        for (int ch = 0; ch < 2; ++ch) {
            ir[static_cast<std::size_t>(ch)].assign(kIrFrames, 0.0f);
            float* data = ir[static_cast<std::size_t>(ch)].data();
            float lp = 0.0f;
            for (std::size_t i = kPreDelay; i < kIrFrames; ++i) {
                const float t = float(i - kPreDelay) / float(kIrFrames - kPreDelay);
                const float env = std::pow(1.0f - t, 2.8f);
                const float white = next_uniform();
                lp = lp * 0.72f + white * 0.28f;
                data[i] = lp * env;
            }
            const float er_l[3] = {0.019f, 0.031f, 0.047f};
            const float er_r[3] = {0.023f, 0.037f, 0.053f};
            const float* er = (ch == 0) ? er_l : er_r;
            for (int idx = 0; idx < 3; ++idx) {
                const std::size_t pos = static_cast<std::size_t>(float(kOutSampleRate) * er[idx]);
                if (pos < kIrFrames) {
                    data[pos] += (0.42f - float(idx) * 0.1f) * (idx % 2 == 0 ? 1.0f : -1.0f);
                }
            }
            for (std::size_t i = 0; i < kIrFrames; ++i) {
                sum_sq += double(data[i]) * double(data[i]);
            }
        }

        // Web Audio ConvolverNode RMS normalization (matches launcher_v2 WebAudio graph).
        // Slightly boosted (+6 dB over raw W3C GainCalibration 0.00125) to match WebKitGTK/Chromium's
        // audible stone-chamber reverb tail depth on short Bloodborne menu transients.
        const double mean_power = std::max(1e-12, sum_sq / double(2u * kIrFrames));
        const float ir_scale = static_cast<float>((1.0 / std::sqrt(mean_power)) * 0.0022);

        // 2nd-order Butterworth Biquad Lowpass @ 3600 Hz (Q = 0.7071) applied directly to the IR
        // (LTI commutativity: LP(x * h) == x * LP(h)).
        constexpr double kPi = 3.14159265358979323846;
        const double w0 = 2.0 * kPi * 3600.0 / double(kOutSampleRate);
        const double cos_w0 = std::cos(w0);
        const double alpha = std::sin(w0) / (2.0 * 0.70710678);
        const double a0 = 1.0 + alpha;
        const double b0 = ((1.0 - cos_w0) * 0.5) / a0;
        const double b1 = (1.0 - cos_w0) / a0;
        const double b2 = ((1.0 - cos_w0) * 0.5) / a0;
        const double a1 = (-2.0 * cos_w0) / a0;
        const double a2 = (1.0 - alpha) / a0;

        for (int ch = 0; ch < 2; ++ch) {
            auto& fft_buf = ir_fft[static_cast<std::size_t>(ch)];
            fft_buf.assign(kFftSize, ComplexF{});
            const float* src = ir[static_cast<std::size_t>(ch)].data();
            double x1 = 0.0, x2 = 0.0, y1 = 0.0, y2 = 0.0;
            for (std::size_t i = 0; i < kIrFrames; ++i) {
                const double x0 = double(src[i]) * double(ir_scale);
                const double y0 = b0 * x0 + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
                x2 = x1;
                x1 = x0;
                y2 = y1;
                y1 = y0;
                fft_buf[i].r = static_cast<float>(y0);
            }
            FftRadix2(fft_buf, false);
        }
    }

    std::vector<float> ConvolveStereo(const std::vector<float>& dry_stereo, float dry_gain,
                                      float wet_gain) const {
        if (dry_stereo.empty()) {
            return {};
        }
        const std::size_t dry_frames = dry_stereo.size() / 2u;
        const std::size_t out_frames = dry_frames + kIrFrames;
        std::vector<float> out(out_frames * 2u, 0.0f);
        std::vector<ComplexF> buf(kFftSize);

        for (int ch = 0; ch < 2; ++ch) {
            const auto& H = ir_fft[static_cast<std::size_t>(ch)];
            for (std::size_t blk = 0; blk < dry_frames; blk += kBlockFrames) {
                const std::size_t take = std::min(kBlockFrames, dry_frames - blk);
                std::fill(buf.begin(), buf.end(), ComplexF{});
                for (std::size_t i = 0; i < take; ++i) {
                    buf[i].r = dry_stereo[(blk + i) * 2u + static_cast<std::size_t>(ch)];
                }
                FftRadix2(buf, false);
                for (std::size_t i = 0; i < kFftSize; ++i) {
                    const float ar = buf[i].r, ai = buf[i].i;
                    const float br = H[i].r, bi = H[i].i;
                    buf[i] = {ar * br - ai * bi, ar * bi + ai * br};
                }
                FftRadix2(buf, true);
                const std::size_t valid = std::min(take + kIrFrames, out_frames - blk);
                for (std::size_t i = 0; i < valid; ++i) {
                    out[(blk + i) * 2u + static_cast<std::size_t>(ch)] += buf[i].r * wet_gain;
                }
            }
            for (std::size_t i = 0; i < dry_frames; ++i) {
                out[i * 2u + static_cast<std::size_t>(ch)] +=
                    dry_stereo[i * 2u + static_cast<std::size_t>(ch)] * dry_gain;
            }
        }

        // Trim trailing digital silence below -80 dB while preserving the full natural stone tail.
        std::size_t end_frame = out_frames;
        while (end_frame > dry_frames) {
            const float l = std::fabs(out[(end_frame - 1) * 2u + 0]);
            const float r = std::fabs(out[(end_frame - 1) * 2u + 1]);
            if (l > 1e-4f || r > 1e-4f) {
                break;
            }
            --end_frame;
        }
        out.resize(end_frame * 2u);
        // Gentle 10 ms tail fade-out prevents any truncation click at buffer end.
        const std::size_t fade = std::min<std::size_t>(480u, end_frame);
        for (std::size_t i = 0; i < fade; ++i) {
            const float g = float(fade - 1 - i) / float(fade);
            const std::size_t f = end_frame - fade + i;
            out[f * 2u + 0] *= g;
            out[f * 2u + 1] *= g;
        }
        return out;
    }
};

void LoadAllClipsWorker() {
    const char* audio_env = std::getenv("BB_AUDIO");
    if (audio_env && std::strcmp(audio_env, "none") == 0) {
        return;
    }
    if (const char* gain_env = std::getenv("BB_AUDIO_GAIN"); gain_env && gain_env[0]) {
        char* end = nullptr;
        const float g = std::strtof(gain_env, &end);
        if (end != gain_env && g > 0.0f && g <= 8.0f) {
            g_env_gain = g;
        }
    }

    const std::filesystem::path fsb_path = LocateMainFsb();
    if (fsb_path.empty()) {
        return;
    }
    std::ifstream f(fsb_path, std::ios::binary);
    if (!f) {
        return;
    }
    std::uint8_t header[60]{};
    if (!f.read(reinterpret_cast<char*>(header), sizeof(header)) || std::memcmp(header, "FSB5", 4) != 0) {
        return;
    }
    const std::uint32_t num_samples = ReadU32(header + 8);
    const std::uint32_t shdr_size = ReadU32(header + 12);
    const std::uint32_t name_size = ReadU32(header + 16);
    const std::uint32_t data_size = ReadU32(header + 20);
    const std::uint32_t mode = ReadU32(header + 24);
    if (mode != 13 || num_samples == 0 || name_size == 0) {
        return; // 13 == ATRAC9
    }

    std::vector<std::uint8_t> meta(static_cast<std::size_t>(shdr_size) + static_cast<std::size_t>(name_size));
    if (!f.read(reinterpret_cast<char*>(meta.data()), static_cast<std::streamsize>(meta.size()))) {
        return;
    }

    struct SampleMeta {
        std::uint64_t data_off = 0;
        std::uint32_t num_pcm_samples = 0;
        std::uint8_t at9_cfg[4]{};
        bool has_at9_cfg = false;
        std::string name;
    };
    std::vector<SampleMeta> samples(num_samples);
    std::size_t pos = 0;
    for (std::uint32_t i = 0; i < num_samples && pos + 8 <= shdr_size; ++i) {
        const std::uint64_t sh = ReadU64(meta.data() + pos);
        pos += 8;
        bool has_chunks = (sh & 1ull) != 0;
        samples[i].data_off = ((sh >> 6) & 0x0FFFFFFFull) * 16ull;
        samples[i].num_pcm_samples = static_cast<std::uint32_t>((sh >> 34) & 0x3FFFFFFFull);
        while (has_chunks && pos + 4 <= shdr_size) {
            const std::uint32_t ch = ReadU32(meta.data() + pos);
            pos += 4;
            has_chunks = (ch & 1u) != 0;
            const std::uint32_t ch_size = (ch >> 1) & 0xFFFFFFu;
            const std::uint32_t ch_type = (ch >> 25) & 0x7Fu;
            if (pos + ch_size > shdr_size) {
                break;
            }
            if (ch_type == 9 && ch_size >= 8) { // AT9DATA chunk
                std::memcpy(samples[i].at9_cfg, meta.data() + pos + 4, 4);
                samples[i].has_at9_cfg = true;
            }
            pos += ch_size;
        }
    }

    const std::uint8_t* nt = meta.data() + shdr_size;
    for (std::uint32_t i = 0; i < num_samples && (i + 1) * 4 <= name_size; ++i) {
        const std::uint32_t rel = ReadU32(nt + i * 4);
        if (rel < name_size) {
            const char* s = reinterpret_cast<const char*>(nt + rel);
            const std::size_t max_len = name_size - rel;
            const std::size_t len = strnlen(s, max_len);
            samples[i].name.assign(s, len);
        }
    }

    const std::uint64_t data_base = 60ull + shdr_size + name_size;
    ChamberReverbIr reverb;
    reverb.Build();
    int loaded = 0;
    std::vector<std::uint8_t> raw;
    for (int ci = 0; ci < kSoundCount; ++ci) {
        const ClipSpec& spec = kClipSpecs[static_cast<std::size_t>(ci)];
        for (std::uint32_t i = 0; i < num_samples; ++i) {
            if (samples[i].name != spec.fsb_name || !samples[i].has_at9_cfg) {
                continue;
            }
            const std::uint64_t next_off =
                (i + 1 < num_samples) ? samples[i + 1].data_off : static_cast<std::uint64_t>(data_size);
            if (next_off <= samples[i].data_off) {
                break;
            }
            const std::size_t raw_len = static_cast<std::size_t>(next_off - samples[i].data_off);
            raw.resize(raw_len);
            f.seekg(static_cast<std::streamoff>(data_base + samples[i].data_off));
            if (f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw_len))) {
                auto pcm = DecodeAt9ToStereo48k(raw.data(), raw.size(), samples[i].num_pcm_samples,
                                                samples[i].at9_cfg);
                if (!pcm.empty()) {
                    auto wet = reverb.ConvolveStereo(pcm, spec.dry_gain, spec.wet_gain);
                    g_clips[static_cast<std::size_t>(ci)].stereo_48k = std::move(wet);
                    ++loaded;
                }
            }
            break;
        }
    }

    g_loaded_count.store(loaded, std::memory_order_relaxed);
    if (loaded > 0) {
        g_ready.store(true, std::memory_order_release);
        std::printf("UI SFX: decoded %d/%d authentic Bloodborne clips with gothic chamber reverb from %s\n",
                    loaded, kSoundCount, fsb_path.filename().string().c_str());
    }
}

void SDLCALL AudioCallback(void* /*userdata*/, SDL_AudioStream* stream, int additional_amount,
                           int /*total_amount*/) {
    if (additional_amount <= 0) {
        return;
    }
    constexpr int kChunkFloats = 1024; // 512 stereo frames
    float mix[kChunkFloats];
    int bytes_left = additional_amount;

    // Fast path when completely idle: push zeroed frames without taking the mutex.
    if (g_active_voices.load(std::memory_order_acquire) == 0) {
        std::memset(mix, 0, sizeof(mix));
        while (bytes_left > 0) {
            const int chunk_bytes = std::min<int>(bytes_left, int(sizeof(mix)));
            SDL_PutAudioStreamData(stream, mix, chunk_bytes);
            bytes_left -= chunk_bytes;
        }
        return;
    }

    std::scoped_lock lock{g_mixer_mutex};
    while (bytes_left > 0) {
        const int chunk_bytes = std::min<int>(bytes_left, int(sizeof(mix)));
        const int chunk_floats = chunk_bytes / int(sizeof(float));
        std::memset(mix, 0, static_cast<std::size_t>(chunk_bytes));
        int alive = 0;
        for (Voice& v : g_voices) {
            if (!v.active || !v.data) {
                continue;
            }
            const std::size_t rem = v.samples - v.pos;
            const std::size_t n = std::min<std::size_t>(rem, static_cast<std::size_t>(chunk_floats));
            for (std::size_t i = 0; i < n; ++i) {
                mix[i] += v.data[v.pos + i] * v.gain;
            }
            v.pos += n;
            if (v.pos >= v.samples) {
                v.active = false;
            } else {
                ++alive;
            }
        }
        g_active_voices.store(alive, std::memory_order_release);
        for (int i = 0; i < chunk_floats; ++i) {
            mix[i] = std::clamp(mix[i], -0.95f, 0.95f);
        }
        SDL_PutAudioStreamData(stream, mix, chunk_bytes);
        bytes_left -= chunk_bytes;
    }
}

bool EnsureAudioStreamLocked() {
    if (g_stream) {
        return true;
    }
    if (g_stream_tried) {
        return false;
    }
    g_stream_tried = true;
    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            return false;
        }
    }
    SDL_AudioSpec spec{};
    spec.format = SDL_AUDIO_F32;
    spec.channels = kOutChannels;
    spec.freq = kOutSampleRate;
    g_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &AudioCallback, nullptr);
    if (!g_stream) {
        std::printf("UI SFX: SDL_OpenAudioDeviceStream failed: %s\n", SDL_GetError());
        return false;
    }
    SDL_ResumeAudioStreamDevice(g_stream);
    return true;
}

} // namespace

void Init() {
    std::call_once(g_init_once, [] {
        const char* sync_env = std::getenv("BB_PREWARM_SYNC");
        if (sync_env && sync_env[0] == '1') {
            LoadAllClipsWorker();
        } else {
            std::thread(LoadAllClipsWorker).detach();
        }
    });
}

void Play(Sound sound, float gain_scale) {
    const int idx = static_cast<int>(sound);
    if (idx < 0 || idx >= kSoundCount) {
        return;
    }
    if (!g_ready.load(std::memory_order_acquire)) {
        return;
    }
    const auto& cfg = BbSettings::Get();
    if (!cfg.ui_sfx.load(std::memory_order_relaxed)) {
        return;
    }
    const int se_vol = BbGameMenu::LiveSeVolume();
    if (se_vol <= 0) {
        return;
    }
    const auto& clip = g_clips[static_cast<std::size_t>(idx)];
    if (clip.stereo_48k.empty()) {
        return;
    }

    const ClipSpec& spec = kClipSpecs[static_cast<std::size_t>(idx)];
    const std::int64_t now = NowMs();

    std::scoped_lock lock{g_mixer_mutex};
    if (now - g_last_play_ms[static_cast<std::size_t>(idx)] < spec.cooldown_ms) {
        return;
    }
    if (!EnsureAudioStreamLocked()) {
        return;
    }
    g_last_play_ms[static_cast<std::size_t>(idx)] = now;

    // Match Bloodborne's native System -> Environment -> Sound Effects (0..10) perceptual taper:
    // 0 = mute, 5 = ~-11 dB (0.287), 7 = ~-5.6 dB (0.526), 10 = 0 dB (1.0).
    const float vol_norm = std::pow(float(se_vol) / 10.0f, 1.8f);
    const float final_gain = std::clamp(spec.base_gain * gain_scale * vol_norm * g_env_gain, 0.0f, 1.2f);

    // Pick a free voice slot, or steal the furthest-along voice if all 8 are busy.
    int slot = -1;
    std::size_t best_pos = 0;
    for (int i = 0; i < kMaxVoices; ++i) {
        if (!g_voices[static_cast<std::size_t>(i)].active) {
            slot = i;
            break;
        }
        if (slot < 0 || g_voices[static_cast<std::size_t>(i)].pos > best_pos) {
            slot = i;
            best_pos = g_voices[static_cast<std::size_t>(i)].pos;
        }
    }
    if (slot < 0) {
        slot = 0;
    }
    Voice& v = g_voices[static_cast<std::size_t>(slot)];
    v.data = clip.stereo_48k.data();
    v.samples = clip.stereo_48k.size();
    v.pos = 0;
    v.gain = final_gain;
    v.active = true;

    int alive = 0;
    for (const Voice& entry : g_voices) {
        if (entry.active) {
            ++alive;
        }
    }
    g_active_voices.store(alive, std::memory_order_release);
}

int LoadedClipCount() {
    return g_loaded_count.load(std::memory_order_relaxed);
}

} // namespace BbUiSfx
