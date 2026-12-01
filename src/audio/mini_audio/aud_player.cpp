#define MINIAUDIO_IMPLEMENTATION

#include "aud_player.h"

#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>

#include "fmt/format.h"
#include "logs.h"

void MiniAudioPlayer::check_result(ma_result result, const char* action) {
    if (result != MA_SUCCESS) {
        const std::string message = fmt::format("Failed to {}: {}", action, ma_result_description(result));
        throw std::runtime_error(message);
    }
}

MiniAudioPlayer::MiniAudioPlayer() : engine_initialized_(false), playing_(false), device_lost_(false), engine_() {
    try {
        check_result(ma_engine_init(nullptr, &engine_), "initialize miniaudio engine");
        engine_initialized_ = true;
    } catch (const std::exception& e) {
        LOG::error("Failed to initialize MiniAudioPlayer: {}", e.what());
        throw;
    }
}

MiniAudioPlayer::~MiniAudioPlayer() {
    if (engine_initialized_) {
        ma_engine_stop(&engine_);
        ma_engine_uninit(&engine_);
        engine_initialized_ = false;
    }
    playing_ = false;
    device_lost_ = false;
}

bool MiniAudioPlayer::is_playing() {
    std::lock_guard<std::mutex> locker(mutex_);
    return playing_;
}

bool MiniAudioPlayer::rebuild_engine_locked() {
    std::lock_guard<std::mutex> locker(mutex_);

    // 先停止并释放引擎资源
    if (engine_initialized_) {
        LOG::warn("re-initializing miniaudio engine after device loss");
        ma_engine_stop(&engine_);
        ma_engine_uninit(&engine_);
        engine_initialized_ = false;
        playing_ = false;
        device_lost_ = false;
    }

    // 重新初始化引擎
    if (ma_engine_init(nullptr, &engine_) != MA_SUCCESS) {
        LOG::error("ma_engine_init failed after device loss");
        device_lost_ = true;
        playing_ = false;
        return false;
    }

    engine_initialized_ = true;
    device_lost_ = false;
    playing_ = false;
    return true;
}

double MiniAudioPlayer::now_ms() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::milli>(clock::now().time_since_epoch()).count();
}

bool MiniAudioPlayer::ensure_engine_ready_locked() {
    std::lock_guard<std::mutex> locker(mutex_);
    if (!engine_initialized_ || device_lost_) {
        return rebuild_engine_locked();
    }
    return true;
}

void MiniAudioPlayer::play(const std::vector<float>& samples, int sample_rate) {
    if (samples.empty()) {
        LOG::warn("Skip playing empty audio");
        return;
    }

    if (sample_rate <= 0) {
        throw std::invalid_argument("sample_rate must be positive");
    }

    if (!ensure_engine_ready_locked()) {
        throw std::runtime_error("MiniAudioPlayer engine is not ready");
    }

    std::lock_guard<std::mutex> locker(mutex_);

    playing_ = true;

    ma_audio_buffer_config config =
        ma_audio_buffer_config_init(ma_format_f32, 1, static_cast<ma_uint64>(samples.size()), samples.data(), nullptr);

    // miniaudio 0.11 keeps sampleRate as 0 in ma_audio_buffer_config_init; set it explicitly so that
    // ma_sound can resample the TTS output to the engine's sample rate.
    config.sampleRate = static_cast<ma_uint32>(sample_rate);

    PlayBackResources resources;

    try {
        check_result(ma_audio_buffer_init(&config, &resources.buffer), "create audio buffer from PCM samples");
    } catch (const std::exception& e) {
        LOG::error("Failed to init audio buffer MiniAudioPlayer: {}", e.what());
        device_lost_ = true;
        playing_ = false;
        return;
    }

    resources.buffer_initialized = true;

    try {
        check_result(ma_sound_init_from_data_source(&engine_, &resources.buffer, 0, nullptr, &resources.sound),
                     "create sound from audio buffer");
    } catch (const std::exception& e) {
        LOG::error("Failed to init sound from audio buffer MiniAudioPlayer: {}", e.what());
        device_lost_ = true;
        playing_ = false;
        return;
    }

    resources.sound_initialized = true;

    try {
        check_result(ma_sound_start(&resources.sound), "start audio playback");
    } catch (const std::exception& e) {
        LOG::error("Failed to start audio playback MiniAudioPlayer: {}", e.what());
        device_lost_ = true;
        playing_ = false;
        return;
    }

    LOG::debug("Playing {} samples at {} Hz", samples.size(), sample_rate);

    // 计算预期播放时间和截止时间
    const double expected_ms = 1000.0 * static_cast<double>(samples.size()) / static_cast<double>(sample_rate);
    // 设置一个较长的截止时间，以便在设备丢失或播放卡住时能够及时退出
    const double deadline_ms = now_ms() + expected_ms * 3.0;
    // 设置一个播放卡住的时间限制，如果播放超过这个时间没有进展，则认为设备丢失
    const double stall_limit_ms = 2000.0;

    ma_uint64 last_cursor = 0;
    double last_progress_ms = now_ms();
    bool cursor_initialized = false;

    while (ma_sound_is_playing(&resources.sound) || !ma_sound_at_end(&resources.sound)) {
        // 检查设备状态，设备丢失时停止播放
        ma_device* device = ma_engine_get_device(&engine_);
        if (device == nullptr || ma_device_get_state(device) != ma_device_state_started) {
            LOG::error("audio device lost during playback (state={})",
                       device ? static_cast<int>(ma_device_get_state(device)) : -1);
            device_lost_ = true;
            playing_ = false;
            ma_sound_stop(&resources.sound);
            return;
        }

        // 超时计算
        ma_uint64 cursor = 0;
        if (ma_sound_get_cursor_in_pcm_frames(&resources.sound, &cursor) == MA_SUCCESS) {
            const double now = now_ms();
            if (!cursor_initialized || cursor != last_cursor) {
                cursor_initialized = true;
                last_cursor = cursor;
                last_progress_ms = now;
            } else if (now - last_progress_ms > stall_limit_ms) {
                LOG::error("playback stalled for {:.0f} ms, marking device lost", now - last_progress_ms);
                device_lost_ = true;
                playing_ = false;
                ma_sound_stop(&resources.sound);
                return;
            }
        }

        if (now_ms() > deadline_ms) {
            LOG::error("playback timeout, expected {:.0f} ms", expected_ms);
            device_lost_ = true;
            playing_ = false;
            ma_sound_stop(&resources.sound);
            return;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    device_lost_ = false;
    playing_ = false;
}
