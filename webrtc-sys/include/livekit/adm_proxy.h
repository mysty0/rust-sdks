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
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>

#include "api/environment/environment.h"
#include "api/scoped_refptr.h"
#include "api/sequence_checker.h"
#include "livekit/synthetic_audio_device.h"
#include "modules/audio_device/include/audio_device.h"
#include "modules/audio_device/include/audio_device_defines.h"
#include "modules/audio_processing/vad/voice_activity_detector.h"
#include "rtc_base/synchronization/mutex.h"
#include "rtc_base/thread.h"
#include "rtc_base/thread_annotations.h"

namespace livekit_ffi {

/// Level of one captured buffer, in dBFS (0 = full scale, -100 = silence), and
/// WebRTC's estimate that it contains speech (0..1; negative if not computed).
using CaptureLevelCallback =
    std::function<void(float rms_dbfs, float peak_dbfs, float speech_probability)>;

/// A pass-through `AudioTransport` that sits between the platform ADM and
/// WebRTC's audio pipeline and reports the level of every captured buffer,
/// plus the speech probability from WebRTC's own voice activity detector
/// (`webrtc::VoiceActivityDetector`: the standalone GMM VAD combined with the
/// pitch-based VAD, the same one Discord's engine links).
///
/// It sees the microphone signal as the device delivers it: before WebRTC's
/// audio processing (AEC, noise suppression, AGC) and before the track's
/// mute/enable state is applied. That is what a "speaking" indicator needs,
/// with no network round trip. Everything is forwarded unchanged.
///
/// `RecordedDataIsAvailable` runs on the ADM's capture thread; the callback is
/// invoked there, so it must be cheap and must not block.
class CaptureLevelTap : public webrtc::AudioTransport {
 public:
  /// The transport that receives everything. Set from the worker thread
  /// while no capture or playout is running (WebRTC's own contract for
  /// `RegisterAudioCallback`).
  void set_inner(webrtc::AudioTransport* inner) {
    inner_.store(inner, std::memory_order_release);
  }

  void set_callback(CaptureLevelCallback callback) {
    auto shared = callback ? std::make_shared<CaptureLevelCallback>(
                                 std::move(callback))
                           : nullptr;
    webrtc::MutexLock lock(&mutex_);
    callback_ = std::move(shared);
    has_callback_.store(callback_ != nullptr, std::memory_order_release);
  }

  int32_t RecordedDataIsAvailable(const void* audioSamples,
                                  size_t nSamples,
                                  size_t nBytesPerSample,
                                  size_t nChannels,
                                  uint32_t samplesPerSec,
                                  uint32_t totalDelayMS,
                                  int32_t clockDrift,
                                  uint32_t currentMicLevel,
                                  bool keyPressed,
                                  uint32_t& newMicLevel) override {
    Observe(audioSamples, nSamples, nBytesPerSample, nChannels, samplesPerSec);
    auto* inner = inner_.load(std::memory_order_acquire);
    if (!inner) {
      newMicLevel = currentMicLevel;
      return 0;
    }
    return inner->RecordedDataIsAvailable(
        audioSamples, nSamples, nBytesPerSample, nChannels, samplesPerSec,
        totalDelayMS, clockDrift, currentMicLevel, keyPressed, newMicLevel);
  }

  int32_t RecordedDataIsAvailable(
      const void* audioSamples,
      size_t nSamples,
      size_t nBytesPerSample,
      size_t nChannels,
      uint32_t samplesPerSec,
      uint32_t totalDelayMS,
      int32_t clockDrift,
      uint32_t currentMicLevel,
      bool keyPressed,
      uint32_t& newMicLevel,
      std::optional<int64_t> estimatedCaptureTimeNS) override {
    Observe(audioSamples, nSamples, nBytesPerSample, nChannels, samplesPerSec);
    auto* inner = inner_.load(std::memory_order_acquire);
    if (!inner) {
      newMicLevel = currentMicLevel;
      return 0;
    }
    return inner->RecordedDataIsAvailable(
        audioSamples, nSamples, nBytesPerSample, nChannels, samplesPerSec,
        totalDelayMS, clockDrift, currentMicLevel, keyPressed, newMicLevel,
        estimatedCaptureTimeNS);
  }

  int32_t NeedMorePlayData(size_t nSamples,
                           size_t nBytesPerSample,
                           size_t nChannels,
                           uint32_t samplesPerSec,
                           void* audioSamples,
                           size_t& nSamplesOut,
                           int64_t* elapsed_time_ms,
                           int64_t* ntp_time_ms) override {
    auto* inner = inner_.load(std::memory_order_acquire);
    if (!inner) {
      std::memset(audioSamples, 0, nSamples * nBytesPerSample);
      nSamplesOut = nSamples;
      return 0;
    }
    return inner->NeedMorePlayData(nSamples, nBytesPerSample, nChannels,
                                   samplesPerSec, audioSamples, nSamplesOut,
                                   elapsed_time_ms, ntp_time_ms);
  }

  void PullRenderData(int bits_per_sample,
                      int sample_rate,
                      size_t number_of_channels,
                      size_t number_of_frames,
                      void* audio_data,
                      int64_t* elapsed_time_ms,
                      int64_t* ntp_time_ms) override {
    auto* inner = inner_.load(std::memory_order_acquire);
    if (!inner) {
      std::memset(audio_data, 0,
                  number_of_frames * number_of_channels *
                      (static_cast<size_t>(bits_per_sample) / 8));
      return;
    }
    inner->PullRenderData(bits_per_sample, sample_rate, number_of_channels,
                          number_of_frames, audio_data, elapsed_time_ms,
                          ntp_time_ms);
  }

 private:
  static float ToDbfs(double linear) {
    // linear is relative to full scale (1.0). Floor at -100 dBFS.
    return linear <= 1e-5 ? -100.0f
                          : static_cast<float>(20.0 * std::log10(linear));
  }

  void Observe(const void* samples,
               size_t n_samples,
               size_t bytes_per_sample,
               size_t channels,
               uint32_t samples_per_sec) {
    if (!has_callback_.load(std::memory_order_acquire) || !samples ||
        channels == 0 || n_samples == 0 ||
        bytes_per_sample != sizeof(int16_t) * channels) {
      return;  // only 16-bit PCM is reported
    }
    std::shared_ptr<CaptureLevelCallback> callback;
    {
      webrtc::MutexLock lock(&mutex_);
      callback = callback_;
    }
    if (!callback) {
      return;
    }
    const auto* pcm = static_cast<const int16_t*>(samples);
    const size_t count = n_samples * channels;
    double sum_squares = 0.0;
    int peak = 0;
    for (size_t i = 0; i < count; ++i) {
      const int v = pcm[i] < 0 ? -static_cast<int>(pcm[i]) : pcm[i];
      sum_squares += static_cast<double>(v) * static_cast<double>(v);
      peak = std::max(peak, v);
    }
    const double rms = std::sqrt(sum_squares / static_cast<double>(count));
    (*callback)(ToDbfs(rms / 32768.0), ToDbfs(peak / 32768.0),
                SpeechProbability(pcm, n_samples, channels, samples_per_sec));
  }

  // WebRTC's VAD on a 10 ms buffer (mono: the first channel). Only the
  // capture thread calls this, one buffer at a time, so the detector's state
  // needs no lock. -1 when the buffer is not a whole 10 ms or the VAD has not
  // produced its first answer yet.
  float SpeechProbability(const int16_t* pcm,
                          size_t n_samples,
                          size_t channels,
                          uint32_t samples_per_sec) {
    if (samples_per_sec == 0 || n_samples != samples_per_sec / 100) {
      return -1.0f;
    }
    const int16_t* mono = pcm;
    if (channels > 1) {
      mono_.resize(n_samples);
      for (size_t i = 0; i < n_samples; ++i) {
        mono_[i] = pcm[i * channels];
      }
      mono = mono_.data();
    }
    vad_.ProcessChunk(mono, n_samples, static_cast<int>(samples_per_sec));
    // The VAD works on longer chunks: most buffers produce no new answer, so
    // keep the latest one until it has the next.
    const auto& probabilities = vad_.chunkwise_voice_probabilities();
    if (!probabilities.empty()) {
      last_probability_ = static_cast<float>(probabilities.back());
    }
    return last_probability_;
  }

  std::atomic<webrtc::AudioTransport*> inner_{nullptr};
  std::atomic<bool> has_callback_{false};
  webrtc::Mutex mutex_;
  std::shared_ptr<CaptureLevelCallback> callback_ RTC_GUARDED_BY(mutex_);
  // Capture thread only.
  webrtc::VoiceActivityDetector vad_;
  std::vector<int16_t> mono_;
  float last_probability_ = -1.0f;
};

/// ADM Proxy that manages synthetic and platform audio modes.
///
/// This proxy implements the AudioDeviceModule interface and switches between:
/// 1. **Synthetic mode**: Uses `SyntheticAudioDevice`, which pumps the WebRTC
///    audio pipeline without platform audio. Remote audio is delivered via FFI
///    callbacks to external audio systems (e.g., Unity AudioSource).
/// 2. **Platform mode**: Real audio I/O through the Platform ADM with microphone
///    capture and speaker playout. Used when PlatformAudio is active for VoIP
///    with AEC.
///
/// ## Threading Model
///
/// The proxy is worker-thread-affine. Every public method marshals once at the
/// boundary onto the WebRTC worker thread via `RunOnWorker` and runs inline
/// when the caller is already on the worker, which is the case for all calls
/// originating from WebRTC internals (AudioState, the voice engine). All
/// mutable state, including both sub ADMs, is owned by the worker thread, so
/// no locks are needed and mode transitions execute as plain sequential code.
///
/// This also satisfies the platform ADM threading contract: platform
/// implementations bind a sequence checker to their construction thread and
/// expect every control call on it. The platform ADM is created lazily on
/// first acquire, inside the worker-marshaled acquire path, so it binds to
/// the worker thread just like an eagerly constructed one would. The proxy
/// itself must be constructed on the worker thread so the synthetic ADM
/// binds to it as well.
/// Destruction may happen on any thread, teardown hops to the worker.
///
/// Note for future extensions: platform ADM observer callbacks must not call
/// synchronously back into AudioDeviceController, as that would block the
/// observer thread on the worker while the worker may be waiting on it.
///
/// ## Mode Selection
///
/// - **Playout**: Uses Platform ADM when `ref_count > 0 && playout_enabled`,
///   otherwise uses synthetic mode (internal audio pumping task).
/// - **Recording**: Uses Platform ADM when `ref_count > 0 && recording_enabled`,
///   otherwise recording is unavailable (synthetic mode has no microphone).
///
/// ## Lifecycle Management
///
/// Platform ADM is created lazily on the first `AcquirePlatformAdm()` call,
/// so apps that never use PlatformAudio never construct it. Once created it
/// stays alive until the proxy is destroyed (re-creation caused iOS KVO
/// races). Reference counting controls which mode is active:
/// - `AcquirePlatformAdm()`: Increments ref count
/// - `ReleasePlatformAdm()`: Decrements ref count
/// - When ref_count is 0, playout uses synthetic mode
///
/// ## Audio Modes
///
/// | Mode | Recording | Playout | Use Case |
/// |------|-----------|---------|----------|
/// | Synthetic | NativeAudioSource | Internal task + FFI | Unity audio, agents |
/// | Platform | Platform ADM mic | Platform ADM speakers | VoIP with AEC |
///
class AdmProxy : public webrtc::AudioDeviceModule {
 public:
  /// Must be constructed on the worker thread.
  explicit AdmProxy(const webrtc::Environment& env,
                    webrtc::Thread* worker_thread);
  ~AdmProxy() override;

  // ===========================================================================
  // Platform ADM Lifecycle Management
  // ===========================================================================

  /// Acquires a reference to the Platform ADM.
  ///
  /// On first call, creates and initializes the Platform ADM. On subsequent
  /// calls, just increments the reference count.
  ///
  /// @return true if Platform ADM is ready for use, false if initialization failed.
  bool AcquirePlatformAdm();

  /// Initializes device enumeration without acquiring or starting platform I/O.
  bool PrepareAudioDeviceEnumeration();

  /// Releases a reference to the Platform ADM.
  ///
  /// When the reference count reaches zero, the proxy returns to synthetic
  /// mode. The Platform ADM instance stays alive until destruction.
  void ReleasePlatformAdm();

  /// Returns the current reference count for the Platform ADM.
  int platform_adm_ref_count() const;

  /// Returns true if Platform ADM is currently active (ref_count > 0).
  bool is_platform_adm_active() const;

  // ===========================================================================
  // Recording/Playout Control
  // ===========================================================================

  /// Control whether recording (microphone) is enabled.
  ///
  /// When disabled (default), InitRecording/StartRecording return success but
  /// do nothing. This allows NativeAudioSource to work without interference.
  ///
  /// @note Only effective when Platform ADM is active.
  void set_recording_enabled(bool enabled);
  bool recording_enabled() const;

  /// Control whether playout goes through Platform ADM speakers.
  ///
  /// When disabled (default), playout uses synthetic mode - remote audio is
  /// delivered via FFI callbacks to the application (e.g., Unity AudioSource).
  ///
  /// When enabled, remote audio plays through the platform speakers with AEC.
  ///
  /// @note Only effective when Platform ADM is active.
  void set_playout_enabled(bool enabled);
  bool playout_enabled() const;

  /// Switches an endpoint atomically on the worker, restoring state on failure.
  /// The callback is synchronous and is never retained by the proxy.
  uint32_t SwitchAudioDevice(bool recording,
                            const std::function<bool()>& select_device);

  // ===========================================================================
  // AudioDeviceModule Interface
  // ===========================================================================

  int32_t ActiveAudioLayer(AudioLayer* audioLayer) const override;
  int32_t RegisterAudioCallback(webrtc::AudioTransport* transport) override;

  int32_t Init() override;
  int32_t Terminate() override;
  bool Initialized() const override;

  int16_t PlayoutDevices() override;
  int16_t RecordingDevices() override;
  int32_t PlayoutDeviceName(uint16_t index,
                            char name[webrtc::kAdmMaxDeviceNameSize],
                            char guid[webrtc::kAdmMaxGuidSize]) override;
  int32_t RecordingDeviceName(uint16_t index,
                              char name[webrtc::kAdmMaxDeviceNameSize],
                              char guid[webrtc::kAdmMaxGuidSize]) override;

  int32_t SetPlayoutDevice(uint16_t index) override;
  int32_t SetPlayoutDevice(WindowsDeviceType device) override;
  int32_t SetRecordingDevice(uint16_t index) override;
  int32_t SetRecordingDevice(WindowsDeviceType device) override;

  int32_t PlayoutIsAvailable(bool* available) override;
  int32_t InitPlayout() override;
  bool PlayoutIsInitialized() const override;
  int32_t RecordingIsAvailable(bool* available) override;
  int32_t InitRecording() override;
  bool RecordingIsInitialized() const override;

  int32_t StartPlayout() override;
  int32_t StopPlayout() override;
  bool Playing() const override;
  int32_t StartRecording() override;
  int32_t StopRecording() override;
  bool Recording() const override;

  int32_t InitSpeaker() override;
  bool SpeakerIsInitialized() const override;
  int32_t InitMicrophone() override;
  bool MicrophoneIsInitialized() const override;

  int32_t SpeakerVolumeIsAvailable(bool* available) override;
  int32_t SetSpeakerVolume(uint32_t volume) override;
  int32_t SpeakerVolume(uint32_t* volume) const override;
  int32_t MaxSpeakerVolume(uint32_t* maxVolume) const override;
  int32_t MinSpeakerVolume(uint32_t* minVolume) const override;

  int32_t MicrophoneVolumeIsAvailable(bool* available) override;
  int32_t SetMicrophoneVolume(uint32_t volume) override;
  int32_t MicrophoneVolume(uint32_t* volume) const override;
  int32_t MaxMicrophoneVolume(uint32_t* maxVolume) const override;
  int32_t MinMicrophoneVolume(uint32_t* minVolume) const override;

  int32_t SpeakerMuteIsAvailable(bool* available) override;
  int32_t SetSpeakerMute(bool enable) override;
  int32_t SpeakerMute(bool* enabled) const override;

  int32_t MicrophoneMuteIsAvailable(bool* available) override;
  int32_t SetMicrophoneMute(bool enable) override;
  int32_t MicrophoneMute(bool* enabled) const override;

  int32_t StereoPlayoutIsAvailable(bool* available) const override;
  int32_t SetStereoPlayout(bool enable) override;
  int32_t StereoPlayout(bool* enabled) const override;
  int32_t StereoRecordingIsAvailable(bool* available) const override;
  int32_t SetStereoRecording(bool enable) override;
  int32_t StereoRecording(bool* enabled) const override;

  int32_t PlayoutDelay(uint16_t* delayMS) const override;

  bool BuiltInAECIsAvailable() const override;
  bool BuiltInAGCIsAvailable() const override;
  bool BuiltInNSIsAvailable() const override;

  int32_t EnableBuiltInAEC(bool enable) override;
  int32_t EnableBuiltInAGC(bool enable) override;
  int32_t EnableBuiltInNS(bool enable) override;

#if defined(WEBRTC_IOS)
  int GetPlayoutAudioParameters(webrtc::AudioParameters* params) const override;
  int GetRecordAudioParameters(webrtc::AudioParameters* params) const override;
#endif

  int32_t SetObserver(webrtc::AudioDeviceObserver* observer) override;

 private:
  // Runs fn on the worker thread, inline when already on it.
  template <typename Fn>
  auto RunOnWorker(Fn&& fn) const {
    if (worker_thread_->IsCurrent()) {
      return fn();
    }
    return worker_thread_->BlockingCall(std::forward<Fn>(fn));
  }

  // Forwards a call to the platform ADM on the worker thread.
  // Returns default_value when no platform ADM is available.
  template <typename R, typename Fn>
  R WithPlatformAdm(R default_value, Fn&& fn) const {
    return RunOnWorker([&]() -> R {
      RTC_DCHECK_RUN_ON(worker_thread_);
      if (!platform_adm_) {
        return default_value;
      }
      return fn(*platform_adm_);
    });
  }

  // Returns true if platform mode is active for playout
  // (ref_count > 0 && playout_enabled)
  bool IsPlatformPlayoutActive() const RTC_RUN_ON(worker_thread_);

  // Returns the ADM to use for recording operations.
  // Platform ADM when recording is enabled (ref_count > 0 && recording_enabled),
  // nullptr otherwise (recording not available in synthetic mode).
  webrtc::AudioDeviceModule* RecordingAdm() const RTC_RUN_ON(worker_thread_);

  // Switches playout between synthetic and platform mode based on current
  // state. Called when ref_count or playout_enabled changes.
  // If playout is active, stops the old mode and starts the new one.
  void SwitchPlayoutMode() RTC_RUN_ON(worker_thread_);

  // Switches recording to the correct ADM based on current state.
  // Called when ref_count or recording_enabled changes.
  // If recording is active, stops the old ADM and starts the new one.
  void SwitchRecordingAdm() RTC_RUN_ON(worker_thread_);

  // Lazily creates and initializes the Platform ADM on first acquire, then
  // replays cached state (audio transport, device selection, channel config)
  // onto it. Runs on the worker thread so the fresh ADM binds its sequence
  // checker there. Returns true if the ADM is available after the call.
  bool EnsurePlatformAdmCreated() RTC_RUN_ON(worker_thread_);

  // Keep a stable GUID when the backend supplies one, so rollback cannot select
  // a different endpoint after a device list reorder.
  using DeviceSelection =
      std::variant<uint16_t, WindowsDeviceType, std::string>;
  DeviceSelection SelectionForIndex(bool recording, uint16_t index) const
      RTC_RUN_ON(worker_thread_);
  int32_t ApplyDeviceSelection(bool recording, const DeviceSelection& selection)
      RTC_RUN_ON(worker_thread_);

  const webrtc::Environment env_;
  webrtc::Thread* const worker_thread_;

  // All mutable state below is owned by the worker thread.

  // Synthetic ADM for synthetic mode - pumps the WebRTC audio pipeline without
  // platform audio via SyntheticAudioDevice's internal task.
  webrtc::scoped_refptr<SyntheticAudioDevice> synthetic_adm_
      RTC_GUARDED_BY(worker_thread_);

  // Platform ADM for real audio I/O (microphone capture, speaker playout with AEC)
  webrtc::scoped_refptr<webrtc::AudioDeviceModule> platform_adm_
      RTC_GUARDED_BY(worker_thread_);

  // Reference count for Platform ADM users (PlatformAudio instances)
  int platform_adm_ref_count_ RTC_GUARDED_BY(worker_thread_) = 0;

  // Audio transport callback (registered by WebRTC)
  webrtc::AudioTransport* audio_transport_ RTC_GUARDED_BY(worker_thread_) =
      nullptr;

 public:
  /// Report the level of every captured microphone buffer to `callback`, on
  /// the capture thread (an empty function turns it off). Only the platform
  /// ADM's capture is observed.
  void SetCaptureLevelCallback(CaptureLevelCallback callback);

 private:
  // Sits between the platform ADM and `audio_transport_`: forwards
  // everything, reports capture levels. Thread-safe on its own.
  CaptureLevelTap capture_tap_;

  // State tracking
  bool playing_ RTC_GUARDED_BY(worker_thread_) = false;
  bool recording_ RTC_GUARDED_BY(worker_thread_) = false;

  // Control flags
  // When false (default), recording operations are no-ops (NativeAudioSource mode)
  bool recording_enabled_ RTC_GUARDED_BY(worker_thread_) = false;
  // When false (default), playout uses synthetic mode (internal task pumps audio)
  bool playout_enabled_ RTC_GUARDED_BY(worker_thread_) = false;

  // Device selection made before the Platform ADM exists (it is created
  // lazily on first acquire), re-applied once it is created. Holds either a
  // stable GUID, numeric index (when no GUID is available), or Windows default
  // device type. Explicit device zero and a default role remain distinct.
  std::optional<DeviceSelection> selected_playout_device_
      RTC_GUARDED_BY(worker_thread_);
  std::optional<DeviceSelection> selected_recording_device_
      RTC_GUARDED_BY(worker_thread_);

  // Observer registered before the Platform ADM exists, stored for the same
  // replay-on-creation reason as the device selection.
  webrtc::AudioDeviceObserver* audio_observer_ RTC_GUARDED_BY(worker_thread_) =
      nullptr;

  // Channel configuration requested by the voice engine at factory init,
  // stored for the same replay-on-creation reason as the device indices.
  std::optional<bool> selected_stereo_playout_ RTC_GUARDED_BY(worker_thread_);
  std::optional<bool> selected_stereo_recording_
      RTC_GUARDED_BY(worker_thread_);
};

}  // namespace livekit_ffi
