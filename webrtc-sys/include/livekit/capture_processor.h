/*
 * Copyright 2026 LiveKit, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "api/audio/audio_processing.h"
#include "common_audio/resampler/push_sinc_resampler.h"
#include "modules/audio_processing/audio_buffer.h"
#include "rtc_base/synchronization/mutex.h"
#include "rtc_base/thread_annotations.h"

namespace livekit_ffi {

/// Sample rate and length of the frames a `CaptureProcessorCallback` gets.
constexpr int kCaptureProcessorRateHz = 48000;
constexpr size_t kCaptureProcessorFrames = kCaptureProcessorRateHz / 100;

/// Rewrites one 10 ms mono frame (`kCaptureProcessorFrames` samples at 48 kHz)
/// in place. Samples are floats in the 16-bit range (-32768..32767).
using CaptureProcessorCallback = std::function<void(float*, size_t)>;

/// Where the application installs its processor. Shared between the audio
/// processing module, which reads it for every frame, and the application.
class CaptureProcessorSlot {
 public:
  void set(CaptureProcessorCallback callback) {
    auto shared = callback ? std::make_shared<CaptureProcessorCallback>(
                                 std::move(callback))
                           : nullptr;
    webrtc::MutexLock lock(&mutex_);
    callback_.swap(shared);
  }

  std::shared_ptr<CaptureProcessorCallback> get() const {
    webrtc::MutexLock lock(&mutex_);
    return callback_;
  }

 private:
  mutable webrtc::Mutex mutex_;
  std::shared_ptr<CaptureProcessorCallback> callback_ RTC_GUARDED_BY(mutex_);
};

/// The last stage of WebRTC's capture processing: runs after echo
/// cancellation, noise suppression and gain control, right before the encoder,
/// and hands the microphone signal to the application's processor.
///
/// Anything that alters the microphone signal belongs here and not before the
/// audio processing module: the echo canceller needs the signal as the device
/// delivered it. Without a processor the signal is left untouched.
///
/// The audio processing module serializes all calls (under its capture lock).
class CapturePostProcessor final : public webrtc::CustomProcessing {
 public:
  explicit CapturePostProcessor(std::shared_ptr<CaptureProcessorSlot> slot)
      : slot_(std::move(slot)) {}

  void Initialize(int /*sample_rate_hz*/, int /*num_channels*/) override {
    // `Process` sizes the resamplers from the buffer it is given.
    resampled_frames_ = 0;
    to_processor_ = nullptr;
    from_processor_ = nullptr;
  }

  void Process(webrtc::AudioBuffer* audio) override {
    const size_t frames = audio->num_frames();
    const size_t channels = audio->num_channels();
    if (channels == 0 || frames == 0) {
      return;
    }
    const std::shared_ptr<CaptureProcessorCallback> callback = slot_->get();
    if (!callback) {
      return;
    }

    float* signal = audio->channels()[0];
    if (frames == kCaptureProcessorFrames) {
      (*callback)(signal, frames);
    } else {
      // A device slower than 48 kHz (a Bluetooth headset, for example).
      if (resampled_frames_ != frames) {
        to_processor_ = std::make_unique<webrtc::PushSincResampler>(
            frames, kCaptureProcessorFrames);
        from_processor_ = std::make_unique<webrtc::PushSincResampler>(
            kCaptureProcessorFrames, frames);
        resampled_frames_ = frames;
      }
      to_processor_->Resample(signal, frames, frame_.data(), frame_.size());
      (*callback)(frame_.data(), frame_.size());
      from_processor_->Resample(frame_.data(), frame_.size(), signal, frames);
    }
    // The microphone is one signal; more channels only repeat it.
    for (size_t channel = 1; channel < channels; ++channel) {
      std::copy_n(signal, frames, audio->channels()[channel]);
    }
  }

  std::string ToString() const override { return "CapturePostProcessor"; }

 private:
  const std::shared_ptr<CaptureProcessorSlot> slot_;
  size_t resampled_frames_ = 0;
  std::unique_ptr<webrtc::PushSincResampler> to_processor_;
  std::unique_ptr<webrtc::PushSincResampler> from_processor_;
  std::array<float, kCaptureProcessorFrames> frame_{};
};

}  // namespace livekit_ffi
