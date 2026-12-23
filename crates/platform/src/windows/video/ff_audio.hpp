#pragma once

#include <windows.h>
#include <xaudio2.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

// A 48 kHz interleaved stereo float sink. Call all methods on the host MTA.
class FfAudio final {
public:
    FfAudio() noexcept = default;
    FfAudio(const FfAudio&) = delete;
    FfAudio& operator=(const FfAudio&) = delete;

    ~FfAudio() { shutdown(); }

    bool init() noexcept {
        if (source_) return true;

        module_ = LoadLibraryExW(L"xaudio2_9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module_) return false;

        using Create = HRESULT (WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR);
        auto create = reinterpret_cast<Create>(reinterpret_cast<void*>(
            GetProcAddress(module_, "XAudio2Create")));
        if (!create || FAILED(create(&engine_, 0, XAUDIO2_DEFAULT_PROCESSOR)) ||
            FAILED(engine_->CreateMasteringVoice(&master_))) {
            shutdown();
            return false;
        }

        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        format.nChannels = channels_;
        format.nSamplesPerSec = 48000;
        format.wBitsPerSample = sizeof(float) * 8;
        format.nBlockAlign = channels_ * sizeof(float);
        format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;

        samples_.reset(new (std::nothrow) float[capacity_ * channels_]);
        if (!samples_ ||
            FAILED(engine_->CreateSourceVoice(&source_, &format, XAUDIO2_VOICE_NOPITCH, 1.0f)) ||
            FAILED(source_->SetVolume(gain_))) {
            shutdown();
            return false;
        }
        return true;
    }

    bool push(const float* stereo, std::uint32_t frames) noexcept {
        if (!source_ || !stereo || frames == 0 || frames > max_block_ || !finish_reset()) {
            return false;
        }

        XAUDIO2_VOICE_STATE state{};
        source_->GetState(&state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        if (state.BuffersQueued == buffer_count_) return false;

        // Only reuse storage after GetState confirms the corresponding buffer left the voice.
        const auto oldest = state.BuffersQueued == 0 ? 0 :
            starts_[(blocks_submitted_ - state.BuffersQueued) % buffer_count_];
        auto start = state.BuffersQueued == 0 ? 0 : write_;
        const auto tail = capacity_ - start % capacity_;
        if (tail < frames) start += tail;
        if (start + frames - oldest > capacity_) return false;

        float* target = samples_.get() + (start % capacity_) * channels_;
        const auto bytes = static_cast<UINT32>(frames * channels_ * sizeof(float));
        std::memcpy(target, stereo, bytes);

        XAUDIO2_BUFFER buffer{};
        buffer.AudioBytes = bytes;
        buffer.pAudioData = reinterpret_cast<const BYTE*>(target);
        if (FAILED(source_->SubmitSourceBuffer(&buffer))) return false;

        starts_[blocks_submitted_ % buffer_count_] = start;
        ++blocks_submitted_;
        write_ = start + frames;
        frames_submitted_ += frames;

        if (needs_origin_) {
            // A flushed, stopped voice may reset its sample counter on submission.
            source_->GetState(&state);
            sample_origin_ = state.SamplesPlayed;
            needs_origin_ = false;
        }
        if (start_requested_ && !started_) start_voice();
        return true;
    }

    std::uint32_t queued_frames() const noexcept {
        if (!source_ || reset_pending_) return 0;

        XAUDIO2_VOICE_STATE state{};
        source_->GetState(&state);
        if (state.BuffersQueued == 0) return 0;
        const auto played = state.SamplesPlayed >= sample_origin_ ?
            state.SamplesPlayed - sample_origin_ : state.SamplesPlayed;
        return played < frames_submitted_ ?
            static_cast<std::uint32_t>(frames_submitted_ - played) : 0;
    }

    bool start() noexcept {
        if (!source_) return false;
        start_requested_ = true;
        if (!finish_reset() || needs_origin_) return true;
        return start_voice();
    }

    void pause() noexcept {
        start_requested_ = false;
        if (started_ && SUCCEEDED(source_->Stop())) started_ = false;
    }

    void reset() noexcept {
        if (!source_) return;

        pause();
        source_->SetVolume(0.0f);
        reset_pending_ = true;
        finish_reset();
    }

    void volume(float value) noexcept {
        // Treat NaN as silence as well.
        gain_ = value > 0.0f ? (value < 1.0f ? value : 1.0f) : 0.0f;
        if (source_ && !reset_pending_) source_->SetVolume(gain_);
    }

private:
    static constexpr std::uint32_t channels_ = 2;
    static constexpr std::uint32_t capacity_ = 65536;
    static constexpr std::uint32_t max_block_ = 16384;
    static constexpr std::uint32_t buffer_count_ = XAUDIO2_MAX_QUEUED_BUFFERS;

    bool start_voice() noexcept {
        if (!started_) started_ = SUCCEEDED(source_->Start());
        return started_;
    }

    bool finish_reset() noexcept {
        if (!reset_pending_) return true;

        // Stop is asynchronous. A flush can leave the active buffer until it takes effect.
        if (started_) {
            if (FAILED(source_->Stop())) return false;
            started_ = false;
        }
        if (FAILED(source_->FlushSourceBuffers())) return false;

        XAUDIO2_VOICE_STATE state{};
        source_->GetState(&state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        if (state.BuffersQueued != 0) return false;

        write_ = 0;
        blocks_submitted_ = 0;
        frames_submitted_ = 0;
        needs_origin_ = true;
        if (FAILED(source_->SetVolume(gain_))) return false;
        reset_pending_ = false;
        return true;
    }

    void shutdown() noexcept {
        // DestroyVoice synchronizes with the engine before sample storage is freed.
        if (source_) source_->DestroyVoice();
        if (master_) master_->DestroyVoice();
        if (engine_) engine_->Release();
        if (module_) FreeLibrary(module_);
        source_ = nullptr;
        master_ = nullptr;
        engine_ = nullptr;
        module_ = nullptr;
        samples_.reset();
    }

    HMODULE module_ = nullptr;
    IXAudio2* engine_ = nullptr;
    IXAudio2MasteringVoice* master_ = nullptr;
    IXAudio2SourceVoice* source_ = nullptr;
    std::unique_ptr<float[]> samples_;
    std::array<std::uint64_t, buffer_count_> starts_{};
    std::uint64_t write_ = 0;
    std::uint64_t blocks_submitted_ = 0;
    std::uint64_t frames_submitted_ = 0;
    std::uint64_t sample_origin_ = 0;
    float gain_ = 0.0f;
    bool started_ = false;
    bool start_requested_ = false;
    bool reset_pending_ = false;
    bool needs_origin_ = false;
};
