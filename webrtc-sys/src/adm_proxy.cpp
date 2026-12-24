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

#include "livekit/adm_proxy.h"

#include "livekit/audio_device_switch.h"

#include "api/audio/audio_device.h"
#include "api/audio/create_audio_device_module.h"
#include "api/make_ref_counted.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"

#if defined(__ANDROID__)
#include <jni.h>
#include "sdk/android/native_api/audio_device_module/audio_device_android.h"
#include "sdk/android/native_api/base/init.h"
#endif

namespace livekit_ffi {

#if defined(WEBRTC_WIN)
namespace {

// AudioDeviceWindowsCore treats kDefaultCommunicationDevice (-1) as
// ERole::eCommunications, which triggers Windows' 80% Communications
// auto-ducking on other apps' audio. Normalize to kDefaultDevice (-2 /
// ERole::eConsole) everywhere so WebRTC opens console-role WASAPI streams.
webrtc::AudioDeviceModule::WindowsDeviceType NormalizeWindowsDeviceType(
    webrtc::AudioDeviceModule::WindowsDeviceType device) {
  return device == webrtc::AudioDeviceModule::kDefaultCommunicationDevice
             ? webrtc::AudioDeviceModule::kDefaultDevice
             : device;
}

}  // namespace
#endif

AdmProxy::AdmProxy(const webrtc::Environment& env, webrtc::Thread* worker_thread)
    : env_(env),
      worker_thread_(worker_thread) {
  RTC_DCHECK(worker_thread_);
  // The proxy must be constructed on the worker thread so the synthetic ADM
  // created below binds to it.
  RTC_DCHECK_RUN_ON(worker_thread_);

  // Create the synthetic ADM for synthetic mode. SyntheticAudioDevice pumps
  // the WebRTC audio pipeline without platform audio, allowing FFI callbacks
  // to receive decoded remote audio.
  synthetic_adm_ = webrtc::make_ref_counted<SyntheticAudioDevice>(env_);
  if (synthetic_adm_->Init() != 0) {
    RTC_LOG(LS_ERROR) << "AdmProxy: Failed to initialize synthetic ADM";
  }

  // The Platform ADM is created lazily in EnsurePlatformAdmCreated() on the
  // first AcquirePlatformAdm() call. Applications that never use PlatformAudio
  // never construct the platform ADM at all, so factory creation has no audio
  // side effects beyond the synthetic ADM. On Android laziness is also a hard
  // requirement: CreateAndroidAudioDeviceModule needs JNI (the application
  // context) which may not be initialized when this constructor runs.
  // State that WebRTC or the application configures before the first acquire
  // (audio transport, device selection, channel config) is cached below and
  // replayed onto the fresh ADM.
}

AdmProxy::~AdmProxy() {
  RTC_LOG(LS_VERBOSE) << "AdmProxy::~AdmProxy()";

  // The last reference may be dropped on any thread. Tear down on the worker
  // so the sub ADMs are terminated and destroyed on their owning thread.
  RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (synthetic_adm_) {
      synthetic_adm_->Terminate();
      synthetic_adm_ = nullptr;
    }
    if (platform_adm_) {
      platform_adm_->Terminate();
      platform_adm_ = nullptr;
    }
  });
}

// =============================================================================
// Helper Methods (worker thread only)
// =============================================================================

bool AdmProxy::IsPlatformPlayoutActive() const {
  // Platform playout is active when: ref_count > 0 AND playout explicitly enabled.
  // Otherwise, synthetic mode handles playout via the internal pumping task.
  return platform_adm_ && platform_adm_ref_count_ > 0 && playout_enabled_;
}

webrtc::AudioDeviceModule* AdmProxy::RecordingAdm() const {
  // Recording only available through platform ADM when enabled.
  // Synthetic mode doesn't support recording (no microphone).
  if (platform_adm_ && platform_adm_ref_count_ > 0 && recording_enabled_) {
    return platform_adm_.get();
  }
  return nullptr;
}

// =============================================================================
// Platform ADM Lifecycle Management
// =============================================================================

bool AdmProxy::EnsurePlatformAdmCreated() {
  if (platform_adm_) {
    return true;  // Already created
  }

  // This runs on the worker thread (see the RTC_RUN_ON annotation), so the
  // fresh ADM binds its sequence checker to the worker thread, exactly as an
  // eagerly constructed one would.
#if defined(__ANDROID__)
  // Use CreateAndroidAudioDeviceModule which properly uses GetAppContext()
  // to get the application context set via ContextUtils.initialize().
  platform_adm_ = webrtc::CreateAndroidAudioDeviceModule(
      env_, webrtc::AudioDeviceModule::kPlatformDefaultAudio);

  if (!platform_adm_) {
    RTC_LOG(LS_ERROR) << "AdmProxy: CreateAndroidAudioDeviceModule returned nullptr. "
                      << "Ensure ContextUtils.initialize() was called.";
    return false;
  }
#else
  platform_adm_ = webrtc::CreateAudioDeviceModule(
      env_, webrtc::AudioDeviceModule::kPlatformDefaultAudio);

  if (!platform_adm_) {
    RTC_LOG(LS_ERROR) << "AdmProxy: CreateAudioDeviceModule returned nullptr";
    return false;
  }
#endif

  int32_t init_result = platform_adm_->Init();
  if (init_result != 0) {
    RTC_LOG(LS_ERROR) << "AdmProxy: Platform ADM Init() failed with error=" << init_result;
    platform_adm_ = nullptr;
    return false;
  }

#if defined(WEBRTC_WIN)
  // AudioDeviceWindowsCore constructs with _inputDevice/_outputDevice set to -1
  // (kDefaultCommunicationDevice / ERole::eCommunications). Override that
  // constructor default with kDefaultDevice (ERole::eConsole) whenever no
  // device has been selected yet so Windows Communications auto-ducking never
  // engages.
  if (!selected_playout_device_.has_value()) {
    platform_adm_->SetPlayoutDevice(webrtc::AudioDeviceModule::kDefaultDevice);
  }
  if (!selected_recording_device_.has_value()) {
    platform_adm_->SetRecordingDevice(webrtc::AudioDeviceModule::kDefaultDevice);
  }
#endif

  // WebRTC registered its audio transport before the ADM existed,
  // pass it along so recorded audio actually reaches the pipeline
  // (through the capture-level tap, which forwards it unchanged)
  if (audio_transport_) {
    capture_tap_.set_inner(audio_transport_);
    platform_adm_->RegisterAudioCallback(&capture_tap_);
  }

  // Re-apply any device selection made before the ADM existed
  if (selected_playout_device_.has_value()) {
    if (ApplyDeviceSelection(false, *selected_playout_device_) == 0) {
      if (const auto* index = std::get_if<uint16_t>(&*selected_playout_device_)) {
        selected_playout_device_ = SelectionForIndex(false, *index);
      }
    } else {
#if defined(WEBRTC_WIN)
      // Do not leave AudioDeviceWindowsCore at its constructor -1 default if a
      // previously cached device disappeared before re-creation.
      platform_adm_->SetPlayoutDevice(webrtc::AudioDeviceModule::kDefaultDevice);
#endif
    }
  }
  if (selected_recording_device_.has_value()) {
    if (ApplyDeviceSelection(true, *selected_recording_device_) == 0) {
      if (const auto* index = std::get_if<uint16_t>(&*selected_recording_device_)) {
        selected_recording_device_ = SelectionForIndex(true, *index);
      }
    } else {
#if defined(WEBRTC_WIN)
      platform_adm_->SetRecordingDevice(
          webrtc::AudioDeviceModule::kDefaultDevice);
#endif
    }
  }

  // Re-register an observer set before the ADM existed
  if (audio_observer_) {
    platform_adm_->SetObserver(audio_observer_);
  }

  // Re-apply the channel configuration the voice engine requested at factory
  // init, before the ADM existed
  if (selected_stereo_playout_.has_value()) {
    platform_adm_->SetStereoPlayout(*selected_stereo_playout_);
  }
  if (selected_stereo_recording_.has_value()) {
    platform_adm_->SetStereoRecording(*selected_stereo_recording_);
  }

  return true;
}

bool AdmProxy::PrepareAudioDeviceEnumeration() {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    // Unlike AcquirePlatformAdm, enumeration never increments the ref count and
    // never starts playout or recording (IsPlatformPlayoutActive() and
    // RecordingAdm() stay false/nullptr while ref_count == 0, even if a Room is
    // alive in synthetic mode). The ADM remains initialized so the immediately
    // following PlayoutDevices()/RecordingDevices() FFI calls can query it; on
    // desktop, releasing an active call via ReleasePlatformAdm() tears it down.
    return EnsurePlatformAdmCreated();
  });
}

bool AdmProxy::AcquirePlatformAdm() {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);

    // Lazily create the Platform ADM on first acquire. Apps that never use
    // PlatformAudio never construct it.
    if (!EnsurePlatformAdmCreated()) {
      RTC_LOG(LS_ERROR) << "AdmProxy::AcquirePlatformAdm() - Failed to create Platform ADM";
      return false;
    }

    int old_ref_count = platform_adm_ref_count_;
    platform_adm_ref_count_++;

    // If this is the first acquisition and playout/recording is enabled,
    // we may need to switch from synthetic mode to platform ADM
    if (old_ref_count == 0) {
      SwitchPlayoutMode();
      SwitchRecordingAdm();
    }

    return true;
  });
}

void AdmProxy::ReleasePlatformAdm() {
  RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);

    if (platform_adm_ref_count_ <= 0) {
      RTC_LOG(LS_WARNING) << "AdmProxy::ReleasePlatformAdm() called with ref_count="
                          << platform_adm_ref_count_;
      return;
    }

    platform_adm_ref_count_--;

    // If ref_count reaches 0, stop any active/initialized platform streams,
    // hand playout back to synthetic_adm_ if WebRTC is still playing, and on
    // desktop terminate + destroy platform_adm_ so no OS audio streams or
    // Bluetooth HFP handles linger while idle.
    // Mobile keeps platform_adm_ alive until ~AdmProxy() to avoid iOS KVO
    // race conditions from re-creating the ADM.
    if (platform_adm_ref_count_ == 0) {
      recording_enabled_ = false;
      playout_enabled_ = false;

      if (platform_adm_) {
        if (platform_adm_->Recording() ||
            platform_adm_->RecordingIsInitialized()) {
          platform_adm_->StopRecording();
        }
        if (platform_adm_->Playing() ||
            platform_adm_->PlayoutIsInitialized()) {
          platform_adm_->StopPlayout();
        }
      }

      recording_ = false;

      if (playing_ && synthetic_adm_) {
        synthetic_adm_->StartPlayout();
      }

#if !defined(WEBRTC_IOS) && !defined(__ANDROID__)
      if (platform_adm_) {
        if (audio_observer_) {
          platform_adm_->SetObserver(nullptr);
        }
        platform_adm_->RegisterAudioCallback(nullptr);
        platform_adm_->Terminate();
        platform_adm_ = nullptr;
      }
#endif
    }
  });
}

int AdmProxy::platform_adm_ref_count() const {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    return platform_adm_ref_count_;
  });
}

bool AdmProxy::is_platform_adm_active() const {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    return platform_adm_ != nullptr && platform_adm_ref_count_ > 0;
  });
}

// =============================================================================
// Recording/Playout Control
// =============================================================================

void AdmProxy::set_recording_enabled(bool enabled) {
  RunOnWorker([this, enabled] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (recording_enabled_ == enabled) {
      return;
    }
    recording_enabled_ = enabled;
    SwitchRecordingAdm();
  });
}

bool AdmProxy::recording_enabled() const {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    return recording_enabled_;
  });
}

void AdmProxy::set_playout_enabled(bool enabled) {
  RunOnWorker([this, enabled] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (playout_enabled_ == enabled) {
      return;
    }
    playout_enabled_ = enabled;
    SwitchPlayoutMode();
  });
}

bool AdmProxy::playout_enabled() const {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    return playout_enabled_;
  });
}

// =============================================================================
// Mode Switching Helpers (worker thread only)
// =============================================================================

void AdmProxy::SwitchPlayoutMode() {
  if (!playing_) return;

  if (IsPlatformPlayoutActive()) {
    // Switch to platform mode - stop synthetic, start platform ADM
    if (synthetic_adm_) {
      synthetic_adm_->StopPlayout();
    }
    if (platform_adm_) {
      platform_adm_->InitPlayout();
      platform_adm_->StartPlayout();
    }
  } else {
    // Switch to synthetic mode - stop platform ADM, start synthetic ADM
    if (platform_adm_) {
      platform_adm_->StopPlayout();
    }
    if (synthetic_adm_) {
      synthetic_adm_->StartPlayout();
    }
  }
}

void AdmProxy::SwitchRecordingAdm() {
  if (!recording_) return;

  // Stop platform ADM recording (only one that supports recording)
  if (platform_adm_) platform_adm_->StopRecording();

  // Start if new ADM supports recording
  auto* adm = RecordingAdm();
  if (adm) {
    adm->InitRecording();
    adm->StartRecording();
  } else {
    recording_ = false;
  }
}

// =============================================================================
// AudioDeviceModule Interface Implementation
// =============================================================================

int32_t AdmProxy::ActiveAudioLayer(AudioLayer* audioLayer) const {
  return RunOnWorker([this, audioLayer] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (platform_adm_) {
      return platform_adm_->ActiveAudioLayer(audioLayer);
    }
    *audioLayer = AudioLayer::kDummyAudio;
    return 0;
  });
}

int32_t AdmProxy::RegisterAudioCallback(webrtc::AudioTransport* transport) {
  return RunOnWorker([this, transport] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    audio_transport_ = transport;
    capture_tap_.set_inner(transport);

    // Register with both ADMs so they're ready when we switch modes. The
    // platform ADM goes through the capture-level tap.
    if (synthetic_adm_) {
      synthetic_adm_->RegisterAudioCallback(transport);
    }
    if (platform_adm_) {
      platform_adm_->RegisterAudioCallback(transport ? &capture_tap_
                                                     : nullptr);
    }
    return 0;
  });
}

void AdmProxy::SetCaptureLevelCallback(CaptureLevelCallback callback) {
  capture_tap_.set_callback(std::move(callback));
}

int32_t AdmProxy::Init() {
  // Init is a no-op - the sub ADMs are initialized at creation time
  return 0;
}

int32_t AdmProxy::Terminate() {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    int32_t result = 0;
    if (synthetic_adm_) {
      result = synthetic_adm_->Terminate();
    }
    if (platform_adm_) {
      int32_t platform_result = platform_adm_->Terminate();
      if (result == 0) result = platform_result;
    }
    return result;
  });
}

bool AdmProxy::Initialized() const {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    // We're initialized if at least one ADM is initialized
    bool synthetic_init = synthetic_adm_ && synthetic_adm_->Initialized();
    bool platform_init = platform_adm_ && platform_adm_->Initialized();
    return synthetic_init || platform_init;
  });
}

int16_t AdmProxy::PlayoutDevices() {
  // In synthetic mode, there are no platform devices
  return WithPlatformAdm<int16_t>(0, [](webrtc::AudioDeviceModule& adm) {
    return adm.PlayoutDevices();
  });
}

int16_t AdmProxy::RecordingDevices() {
  // In synthetic mode, there are no platform devices
  return WithPlatformAdm<int16_t>(0, [](webrtc::AudioDeviceModule& adm) {
    return adm.RecordingDevices();
  });
}

int32_t AdmProxy::PlayoutDeviceName(uint16_t index,
                                    char name[webrtc::kAdmMaxDeviceNameSize],
                                    char guid[webrtc::kAdmMaxGuidSize]) {
  return WithPlatformAdm<int32_t>(-1, [&](webrtc::AudioDeviceModule& adm) {
    return adm.PlayoutDeviceName(index, name, guid);
  });
}

int32_t AdmProxy::RecordingDeviceName(uint16_t index,
                                      char name[webrtc::kAdmMaxDeviceNameSize],
                                      char guid[webrtc::kAdmMaxGuidSize]) {
  return WithPlatformAdm<int32_t>(-1, [&](webrtc::AudioDeviceModule& adm) {
    return adm.RecordingDeviceName(index, name, guid);
  });
}

AdmProxy::DeviceSelection AdmProxy::SelectionForIndex(bool recording,
                                                     uint16_t index) const {
  if (platform_adm_) {
    char name[webrtc::kAdmMaxDeviceNameSize] = {0};
    char guid[webrtc::kAdmMaxGuidSize] = {0};
    const auto result = recording
        ? platform_adm_->RecordingDeviceName(index, name, guid)
        : platform_adm_->PlayoutDeviceName(index, name, guid);
    if (result == 0 && guid[0] != '\0') return std::string(guid);
  }
  return index;
}

int32_t AdmProxy::ApplyDeviceSelection(bool recording,
                                     const DeviceSelection& selection) {
  if (!platform_adm_) return 0;
  if (const auto* index = std::get_if<uint16_t>(&selection)) {
    return recording ? platform_adm_->SetRecordingDevice(*index)
                     : platform_adm_->SetPlayoutDevice(*index);
  }
  if (const auto* role = std::get_if<WindowsDeviceType>(&selection)) {
#if defined(WEBRTC_WIN)
    const WindowsDeviceType normalized = NormalizeWindowsDeviceType(*role);
#else
    const WindowsDeviceType normalized = *role;
#endif
    return recording ? platform_adm_->SetRecordingDevice(normalized)
                     : platform_adm_->SetPlayoutDevice(normalized);
  }
  const auto& target_guid = std::get<std::string>(selection);
  const auto count = recording ? platform_adm_->RecordingDevices()
                               : platform_adm_->PlayoutDevices();
  for (int16_t i = 0; i < count; ++i) {
    char name[webrtc::kAdmMaxDeviceNameSize] = {0};
    char guid[webrtc::kAdmMaxGuidSize] = {0};
    const auto result = recording
        ? platform_adm_->RecordingDeviceName(i, name, guid)
        : platform_adm_->PlayoutDeviceName(i, name, guid);
    if (result == 0 && target_guid == guid) {
      return recording ? platform_adm_->SetRecordingDevice(i)
                       : platform_adm_->SetPlayoutDevice(i);
    }
  }
  return -1;
}

uint32_t AdmProxy::SwitchAudioDevice(
    bool recording, const std::function<bool()>& select_device) {
  return RunOnWorker([&] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (!platform_adm_) {
      return DeviceSwitchResult{DeviceSwitchStep::kSelect}.code();
    }
    auto& selection = recording ? selected_recording_device_
                                : selected_playout_device_;
    // On Windows, default endpoints are normalized to the console role
    // (kDefaultDevice / ERole::eConsole) to avoid Communications auto-ducking.
    // Preserve that role rather than replacing it with zero.
#if defined(WEBRTC_WIN)
    const auto previous = selection.value_or(
        DeviceSelection(webrtc::AudioDeviceModule::kDefaultDevice));
#else
    const auto previous = selection.value_or(DeviceSelection(uint16_t{0}));
#endif
    const bool initialized = recording ? platform_adm_->RecordingIsInitialized()
                                       : platform_adm_->PlayoutIsInitialized();
    const bool running = recording ? platform_adm_->Recording()
                                   : platform_adm_->Playing();
    // Call the underlying ADM directly: proxy StopPlayout deliberately ignores
    // stop errors, and proxy flags express WebRTC's requested running state.
    const auto result = SwitchAudioDeviceTransaction(
        initialized, running,
        [&] {
          return (recording ? platform_adm_->StopRecording()
                            : platform_adm_->StopPlayout()) == 0;
        },
        [&](bool rollback) {
          if (!rollback) return select_device();
          if (ApplyDeviceSelection(recording, previous) != 0) return false;
          selection = previous;
          return true;
        },
        [&] {
          return (recording ? platform_adm_->InitRecording()
                            : platform_adm_->InitPlayout()) == 0;
        },
        [&] {
          return (recording ? platform_adm_->StartRecording()
                            : platform_adm_->StartPlayout()) == 0;
        });
    return result.code();
  });
}

int32_t AdmProxy::SetPlayoutDevice(uint16_t index) {
  return RunOnWorker([this, index] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    const auto selection = SelectionForIndex(false, index);
    if (platform_adm_ && platform_adm_->SetPlayoutDevice(index) != 0) return -1;
    selected_playout_device_ = selection;
    return 0;
  });
}

int32_t AdmProxy::SetPlayoutDevice(WindowsDeviceType device) {
  return RunOnWorker([this, device] {
    RTC_DCHECK_RUN_ON(worker_thread_);
#if defined(WEBRTC_WIN)
    const WindowsDeviceType normalized = NormalizeWindowsDeviceType(device);
#else
    const WindowsDeviceType normalized = device;
#endif
    if (platform_adm_ && platform_adm_->SetPlayoutDevice(normalized) != 0)
      return -1;
    selected_playout_device_ = DeviceSelection(normalized);
    return 0;
  });
}

int32_t AdmProxy::SetRecordingDevice(uint16_t index) {
  return RunOnWorker([this, index] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    const auto selection = SelectionForIndex(true, index);
    if (platform_adm_ && platform_adm_->SetRecordingDevice(index) != 0) return -1;
    selected_recording_device_ = selection;
    return 0;
  });
}

int32_t AdmProxy::SetRecordingDevice(WindowsDeviceType device) {
  return RunOnWorker([this, device] {
    RTC_DCHECK_RUN_ON(worker_thread_);
#if defined(WEBRTC_WIN)
    const WindowsDeviceType normalized = NormalizeWindowsDeviceType(device);
#else
    const WindowsDeviceType normalized = device;
#endif
    if (platform_adm_ && platform_adm_->SetRecordingDevice(normalized) != 0)
      return -1;
    selected_recording_device_ = DeviceSelection(normalized);
    return 0;
  });
}

int32_t AdmProxy::PlayoutIsAvailable(bool* available) {
  return RunOnWorker([this, available] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (platform_adm_) {
      return platform_adm_->PlayoutIsAvailable(available);
    }
    *available = true;  // Synthetic playout is always available
    return 0;
  });
}

int32_t AdmProxy::InitPlayout() {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (IsPlatformPlayoutActive()) {
      return platform_adm_->InitPlayout();
    }
    // Synthetic mode
    if (synthetic_adm_) {
      return synthetic_adm_->InitPlayout();
    }
    return -1;
  });
}

bool AdmProxy::PlayoutIsInitialized() const {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (IsPlatformPlayoutActive()) {
      return platform_adm_->PlayoutIsInitialized();
    }
    // Synthetic mode
    return synthetic_adm_ && synthetic_adm_->PlayoutIsInitialized();
  });
}

int32_t AdmProxy::RecordingIsAvailable(bool* available) {
  return RunOnWorker([this, available] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (platform_adm_) {
      return platform_adm_->RecordingIsAvailable(available);
    }
    *available = false;  // Recording not available in synthetic mode
    return 0;
  });
}

int32_t AdmProxy::InitRecording() {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    auto* adm = RecordingAdm();
    if (!adm) {
      // Recording not available (no platform ADM or recording disabled)
      // Return success to avoid breaking WebRTC's initialization flow
      return 0;
    }
    return adm->InitRecording();
  });
}

bool AdmProxy::RecordingIsInitialized() const {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    auto* adm = RecordingAdm();
    if (adm) {
      return adm->RecordingIsInitialized();
    }
    return false;  // Recording not available
  });
}

int32_t AdmProxy::StartPlayout() {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    playing_ = true;

    if (IsPlatformPlayoutActive()) {
      return platform_adm_->StartPlayout();
    }
    // Synthetic mode
    if (synthetic_adm_) {
      return synthetic_adm_->StartPlayout();
    }
    return -1;
  });
}

int32_t AdmProxy::StopPlayout() {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    playing_ = false;

    // Stop both ADMs
    if (synthetic_adm_) {
      synthetic_adm_->StopPlayout();
    }
    if (platform_adm_) {
      platform_adm_->StopPlayout();
    }
    return 0;
  });
}

bool AdmProxy::Playing() const {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (IsPlatformPlayoutActive()) {
      return platform_adm_->Playing();
    }
    return synthetic_adm_ && synthetic_adm_->Playing();
  });
}

int32_t AdmProxy::StartRecording() {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    auto* adm = RecordingAdm();
    if (!adm) {
      // Recording not available - return success to avoid breaking WebRTC
      return 0;
    }
    recording_ = true;
    return adm->StartRecording();
  });
}

int32_t AdmProxy::StopRecording() {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    recording_ = false;

    auto* adm = RecordingAdm();
    if (adm) {
      return adm->StopRecording();
    }
    return 0;
  });
}

bool AdmProxy::Recording() const {
  return RunOnWorker([this] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    auto* adm = RecordingAdm();
    if (adm) {
      return adm->Recording();
    }
    return false;
  });
}

int32_t AdmProxy::InitSpeaker() {
  return WithPlatformAdm<int32_t>(0, [](webrtc::AudioDeviceModule& adm) {
    return adm.InitSpeaker();
  });
}

bool AdmProxy::SpeakerIsInitialized() const {
  return WithPlatformAdm<bool>(true, [](webrtc::AudioDeviceModule& adm) {
    return adm.SpeakerIsInitialized();
  });
}

int32_t AdmProxy::InitMicrophone() {
  return WithPlatformAdm<int32_t>(0, [](webrtc::AudioDeviceModule& adm) {
    return adm.InitMicrophone();
  });
}

bool AdmProxy::MicrophoneIsInitialized() const {
  return WithPlatformAdm<bool>(false, [](webrtc::AudioDeviceModule& adm) {
    return adm.MicrophoneIsInitialized();
  });
}

int32_t AdmProxy::SpeakerVolumeIsAvailable(bool* available) {
  return RunOnWorker([this, available] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (platform_adm_) {
      return platform_adm_->SpeakerVolumeIsAvailable(available);
    }
    *available = false;
    return 0;
  });
}

int32_t AdmProxy::SetSpeakerVolume(uint32_t volume) {
  return WithPlatformAdm<int32_t>(-1, [volume](webrtc::AudioDeviceModule& adm) {
    return adm.SetSpeakerVolume(volume);
  });
}

int32_t AdmProxy::SpeakerVolume(uint32_t* volume) const {
  return WithPlatformAdm<int32_t>(-1, [volume](webrtc::AudioDeviceModule& adm) {
    return adm.SpeakerVolume(volume);
  });
}

int32_t AdmProxy::MaxSpeakerVolume(uint32_t* maxVolume) const {
  return WithPlatformAdm<int32_t>(-1, [maxVolume](webrtc::AudioDeviceModule& adm) {
    return adm.MaxSpeakerVolume(maxVolume);
  });
}

int32_t AdmProxy::MinSpeakerVolume(uint32_t* minVolume) const {
  return WithPlatformAdm<int32_t>(-1, [minVolume](webrtc::AudioDeviceModule& adm) {
    return adm.MinSpeakerVolume(minVolume);
  });
}

int32_t AdmProxy::MicrophoneVolumeIsAvailable(bool* available) {
  return RunOnWorker([this, available] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (platform_adm_) {
      return platform_adm_->MicrophoneVolumeIsAvailable(available);
    }
    *available = false;
    return 0;
  });
}

int32_t AdmProxy::SetMicrophoneVolume(uint32_t volume) {
  return WithPlatformAdm<int32_t>(-1, [volume](webrtc::AudioDeviceModule& adm) {
    return adm.SetMicrophoneVolume(volume);
  });
}

int32_t AdmProxy::MicrophoneVolume(uint32_t* volume) const {
  return WithPlatformAdm<int32_t>(-1, [volume](webrtc::AudioDeviceModule& adm) {
    return adm.MicrophoneVolume(volume);
  });
}

int32_t AdmProxy::MaxMicrophoneVolume(uint32_t* maxVolume) const {
  return WithPlatformAdm<int32_t>(-1, [maxVolume](webrtc::AudioDeviceModule& adm) {
    return adm.MaxMicrophoneVolume(maxVolume);
  });
}

int32_t AdmProxy::MinMicrophoneVolume(uint32_t* minVolume) const {
  return WithPlatformAdm<int32_t>(-1, [minVolume](webrtc::AudioDeviceModule& adm) {
    return adm.MinMicrophoneVolume(minVolume);
  });
}

int32_t AdmProxy::SpeakerMuteIsAvailable(bool* available) {
  return RunOnWorker([this, available] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (platform_adm_) {
      return platform_adm_->SpeakerMuteIsAvailable(available);
    }
    *available = false;
    return 0;
  });
}

int32_t AdmProxy::SetSpeakerMute(bool enable) {
  return WithPlatformAdm<int32_t>(-1, [enable](webrtc::AudioDeviceModule& adm) {
    return adm.SetSpeakerMute(enable);
  });
}

int32_t AdmProxy::SpeakerMute(bool* enabled) const {
  return WithPlatformAdm<int32_t>(-1, [enabled](webrtc::AudioDeviceModule& adm) {
    return adm.SpeakerMute(enabled);
  });
}

int32_t AdmProxy::MicrophoneMuteIsAvailable(bool* available) {
  return RunOnWorker([this, available] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (platform_adm_) {
      return platform_adm_->MicrophoneMuteIsAvailable(available);
    }
    *available = false;
    return 0;
  });
}

int32_t AdmProxy::SetMicrophoneMute(bool enable) {
  return WithPlatformAdm<int32_t>(-1, [enable](webrtc::AudioDeviceModule& adm) {
    return adm.SetMicrophoneMute(enable);
  });
}

int32_t AdmProxy::MicrophoneMute(bool* enabled) const {
  return WithPlatformAdm<int32_t>(-1, [enabled](webrtc::AudioDeviceModule& adm) {
    return adm.MicrophoneMute(enabled);
  });
}

int32_t AdmProxy::StereoPlayoutIsAvailable(bool* available) const {
  return RunOnWorker([this, available] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (platform_adm_) {
      return platform_adm_->StereoPlayoutIsAvailable(available);
    }
    *available = true;
    return 0;
  });
}

int32_t AdmProxy::SetStereoPlayout(bool enable) {
  return RunOnWorker([this, enable] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    // Stored so a selection made before the Platform ADM exists can be
    // re-applied once it is created
    selected_stereo_playout_ = enable;
    if (platform_adm_) {
      return platform_adm_->SetStereoPlayout(enable);
    }
    return 0;
  });
}

int32_t AdmProxy::StereoPlayout(bool* enabled) const {
  return RunOnWorker([this, enabled] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (platform_adm_) {
      return platform_adm_->StereoPlayout(enabled);
    }
    // Report a pending pre-acquire configuration, or the default
    *enabled = selected_stereo_playout_.value_or(true);
    return 0;
  });
}

int32_t AdmProxy::StereoRecordingIsAvailable(bool* available) const {
  return RunOnWorker([this, available] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (platform_adm_) {
      return platform_adm_->StereoRecordingIsAvailable(available);
    }
    *available = false;
    return 0;
  });
}

int32_t AdmProxy::SetStereoRecording(bool enable) {
  return RunOnWorker([this, enable] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    // Stored so a selection made before the Platform ADM exists can be
    // re-applied once it is created
    selected_stereo_recording_ = enable;
    if (platform_adm_) {
      return platform_adm_->SetStereoRecording(enable);
    }
    return 0;
  });
}

int32_t AdmProxy::StereoRecording(bool* enabled) const {
  return RunOnWorker([this, enabled] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (platform_adm_) {
      return platform_adm_->StereoRecording(enabled);
    }
    // Report a pending pre-acquire configuration, or the default
    *enabled = selected_stereo_recording_.value_or(false);
    return 0;
  });
}

int32_t AdmProxy::PlayoutDelay(uint16_t* delayMS) const {
  return RunOnWorker([this, delayMS] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    if (IsPlatformPlayoutActive()) {
      return platform_adm_->PlayoutDelay(delayMS);
    }
    if (synthetic_adm_) {
      return synthetic_adm_->PlayoutDelay(delayMS);
    }
    *delayMS = 0;
    return 0;
  });
}

bool AdmProxy::BuiltInAECIsAvailable() const {
  return WithPlatformAdm<bool>(false, [](webrtc::AudioDeviceModule& adm) {
    return adm.BuiltInAECIsAvailable();
  });
}

bool AdmProxy::BuiltInAGCIsAvailable() const {
  return WithPlatformAdm<bool>(false, [](webrtc::AudioDeviceModule& adm) {
    return adm.BuiltInAGCIsAvailable();
  });
}

bool AdmProxy::BuiltInNSIsAvailable() const {
  return WithPlatformAdm<bool>(false, [](webrtc::AudioDeviceModule& adm) {
    return adm.BuiltInNSIsAvailable();
  });
}

int32_t AdmProxy::EnableBuiltInAEC(bool enable) {
  return WithPlatformAdm<int32_t>(-1, [enable](webrtc::AudioDeviceModule& adm) {
    return adm.EnableBuiltInAEC(enable);
  });
}

int32_t AdmProxy::EnableBuiltInAGC(bool enable) {
  return WithPlatformAdm<int32_t>(-1, [enable](webrtc::AudioDeviceModule& adm) {
    return adm.EnableBuiltInAGC(enable);
  });
}

int32_t AdmProxy::EnableBuiltInNS(bool enable) {
  return WithPlatformAdm<int32_t>(-1, [enable](webrtc::AudioDeviceModule& adm) {
    return adm.EnableBuiltInNS(enable);
  });
}

#if defined(WEBRTC_IOS)
int AdmProxy::GetPlayoutAudioParameters(webrtc::AudioParameters* params) const {
  return WithPlatformAdm<int>(-1, [params](webrtc::AudioDeviceModule& adm) {
    return adm.GetPlayoutAudioParameters(params);
  });
}

int AdmProxy::GetRecordAudioParameters(webrtc::AudioParameters* params) const {
  return WithPlatformAdm<int>(-1, [params](webrtc::AudioDeviceModule& adm) {
    return adm.GetRecordAudioParameters(params);
  });
}
#endif

int32_t AdmProxy::SetObserver(webrtc::AudioDeviceObserver* observer) {
  return RunOnWorker([this, observer] {
    RTC_DCHECK_RUN_ON(worker_thread_);
    // Stored (including nullptr to clear) so a registration made before the
    // Platform ADM exists is re-applied once it is created
    audio_observer_ = observer;
    if (platform_adm_) {
      return platform_adm_->SetObserver(observer);
    }
    return 0;
  });
}

}  // namespace livekit_ffi
