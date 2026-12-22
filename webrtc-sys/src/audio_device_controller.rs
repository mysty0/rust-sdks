// Copyright 2026 LiveKit, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

pub use cxx::SharedPtr;

use crate::impl_thread_safety;

#[cxx::bridge(namespace = "livekit_ffi")]
pub mod ffi {
    unsafe extern "C++" {
        include!("livekit/audio_device_controller.h");
        include!("livekit/peer_connection_factory.h");

        type AudioDeviceController;
        type PeerConnectionFactory = crate::peer_connection_factory::ffi::PeerConnectionFactory;

        fn audio_device(self: &PeerConnectionFactory) -> SharedPtr<AudioDeviceController>;

        /// Prepares enumeration without enabling or starting microphone/speaker I/O.
        fn prepare_audio_device_enumeration(self: &AudioDeviceController) -> bool;

        fn playout_devices(self: &AudioDeviceController) -> i16;
        fn recording_devices(self: &AudioDeviceController) -> i16;
        fn playout_device_name(self: &AudioDeviceController, index: u16) -> String;
        fn recording_device_name(self: &AudioDeviceController, index: u16) -> String;
        fn playout_device_guid(self: &AudioDeviceController, index: u16) -> String;
        fn recording_device_guid(self: &AudioDeviceController, index: u16) -> String;

        fn set_playout_device(self: &AudioDeviceController, index: u16) -> bool;
        fn set_recording_device(self: &AudioDeviceController, index: u16) -> bool;
        /// Selects the system default output endpoint.
        fn set_default_playout_device(self: &AudioDeviceController) -> bool;
        /// Selects the system default input endpoint.
        fn set_default_recording_device(self: &AudioDeviceController) -> bool;
        fn set_playout_device_by_guid(self: &AudioDeviceController, guid: String) -> bool;
        fn set_recording_device_by_guid(self: &AudioDeviceController, guid: String) -> bool;
        /// Switches atomically, including restoration after any failed operation.
        fn switch_audio_device(
            self: &AudioDeviceController,
            recording: bool,
            use_default: bool,
            guid: String,
        ) -> u32;

        fn stop_recording(self: &AudioDeviceController) -> bool;
        fn init_recording(self: &AudioDeviceController) -> bool;
        fn start_recording(self: &AudioDeviceController) -> bool;
        fn recording_is_initialized(self: &AudioDeviceController) -> bool;

        fn stop_playout(self: &AudioDeviceController) -> bool;
        fn init_playout(self: &AudioDeviceController) -> bool;
        fn start_playout(self: &AudioDeviceController) -> bool;
        fn playout_is_initialized(self: &AudioDeviceController) -> bool;

        fn builtin_aec_is_available(self: &AudioDeviceController) -> bool;
        fn builtin_agc_is_available(self: &AudioDeviceController) -> bool;
        fn builtin_ns_is_available(self: &AudioDeviceController) -> bool;
        fn enable_builtin_aec(self: &AudioDeviceController, enable: bool) -> bool;
        fn enable_builtin_agc(self: &AudioDeviceController, enable: bool) -> bool;
        fn enable_builtin_ns(self: &AudioDeviceController, enable: bool) -> bool;

        fn set_adm_recording_enabled(self: &AudioDeviceController, enabled: bool);
        fn adm_recording_enabled(self: &AudioDeviceController) -> bool;

        fn set_adm_playout_enabled(self: &AudioDeviceController, enabled: bool);
        fn adm_playout_enabled(self: &AudioDeviceController) -> bool;

        fn acquire_platform_adm(self: &AudioDeviceController) -> bool;
        fn release_platform_adm(self: &AudioDeviceController);
        fn platform_adm_ref_count(self: &AudioDeviceController) -> i32;
        fn is_platform_adm_active(self: &AudioDeviceController) -> bool;

        fn set_capture_level_observer(
            self: &AudioDeviceController,
            observer: Box<CaptureLevelWrapper>,
        );
        fn clear_capture_level_observer(self: &AudioDeviceController);

        fn set_capture_processor(
            self: &AudioDeviceController,
            processor: Box<CaptureProcessorWrapper>,
        );
        fn clear_capture_processor(self: &AudioDeviceController);
    }

    extern "Rust" {
        type CaptureLevelWrapper;

        fn on_level(
            self: &CaptureLevelWrapper,
            rms_dbfs: f32,
            peak_dbfs: f32,
            speech_probability: f32,
        );

        type CaptureProcessorWrapper;

        fn process(self: &CaptureProcessorWrapper, samples: &mut [f32]);
    }
}

/// Receives the level of every captured microphone buffer (10 ms), in dBFS
/// (0 = full scale, -100 = silence), and WebRTC's voice activity detector's
/// estimate that the buffer holds speech (0..1; negative when it has none
/// yet). Called on the audio capture thread: be quick, never block.
pub trait CaptureLevelObserver: Send + Sync {
    fn on_level(&self, rms_dbfs: f32, peak_dbfs: f32, speech_probability: f32);
}

pub struct CaptureLevelWrapper {
    observer: std::sync::Arc<dyn CaptureLevelObserver>,
}

impl CaptureLevelWrapper {
    pub fn new(observer: std::sync::Arc<dyn CaptureLevelObserver>) -> Self {
        Self { observer }
    }

    fn on_level(&self, rms_dbfs: f32, peak_dbfs: f32, speech_probability: f32) {
        self.observer.on_level(rms_dbfs, peak_dbfs, speech_probability);
    }
}

/// Rewrites the microphone signal after WebRTC's own processing (echo cancellation, noise
/// suppression, gain control) and right before the encoder.
///
/// `samples` is one 10 ms mono frame: 480 samples at 48 kHz, whatever the device runs at, as floats
/// in the 16-bit range (-32768..32767). Called on the audio capture thread: never block.
pub trait CaptureProcessor: Send + Sync {
    fn process(&self, samples: &mut [f32]);
}

pub struct CaptureProcessorWrapper {
    processor: std::sync::Arc<dyn CaptureProcessor>,
}

impl CaptureProcessorWrapper {
    pub fn new(processor: std::sync::Arc<dyn CaptureProcessor>) -> Self {
        Self { processor }
    }

    fn process(&self, samples: &mut [f32]) {
        self.processor.process(samples);
    }
}

impl_thread_safety!(ffi::AudioDeviceController, Send + Sync);

#[cfg(test)]
mod tests {
    use crate::peer_connection_factory::ffi::create_peer_connection_factory;
    use std::sync::Mutex;

    static TEST_MUTEX: Mutex<()> = Mutex::new(());

    #[test]
    fn enumeration_preserves_audio_enable_policy_without_activating_platform_io() {
        let _guard = TEST_MUTEX.lock().expect("test mutex poisoned");
        for recording_enabled in [false, true] {
            for playout_enabled in [false, true] {
                for _ in 0..3 {
                    let factory = create_peer_connection_factory();
                    let audio = factory.audio_device();
                    audio.set_adm_recording_enabled(recording_enabled);
                    audio.set_adm_playout_enabled(playout_enabled);
                    let playout_initialized = audio.playout_is_initialized();

                    // Enumeration may fail on a host without an audio backend. Neither
                    // success nor partial initialization may activate platform I/O.
                    if audio.prepare_audio_device_enumeration() {
                        for index in 0..audio.recording_devices().max(0) as u16 {
                            let _ = audio.recording_device_name(index);
                            let _ = audio.recording_device_guid(index);
                        }
                        for index in 0..audio.playout_devices().max(0) as u16 {
                            let _ = audio.playout_device_name(index);
                            let _ = audio.playout_device_guid(index);
                        }
                    }

                    assert_eq!(audio.adm_recording_enabled(), recording_enabled);
                    assert_eq!(audio.adm_playout_enabled(), playout_enabled);
                    assert_eq!(audio.platform_adm_ref_count(), 0);
                    assert!(!audio.is_platform_adm_active());
                    assert!(!audio.recording_is_initialized());
                    assert_eq!(audio.playout_is_initialized(), playout_initialized);
                }
            }
        }
    }

    #[test]
    fn test_audio_device_controller_bridge() {
        let _guard = TEST_MUTEX.lock().expect("test mutex poisoned");
        let factory = create_peer_connection_factory();
        let audio = factory.audio_device();

        let recording_count = audio.recording_devices();
        let playout_count = audio.playout_devices();
        assert!(recording_count >= 0);
        assert!(playout_count >= 0);

        if recording_count > 0 {
            let _ = audio.recording_device_name(0);
            let guid = audio.recording_device_guid(0);
            assert!(!guid.is_empty(), "recording device guid should not be empty");
            let _ = audio.set_recording_device_by_guid(guid);
        }

        if playout_count > 0 {
            let _ = audio.playout_device_name(0);
            let guid = audio.playout_device_guid(0);
            assert!(!guid.is_empty(), "playout device guid should not be empty");
            let _ = audio.set_playout_device_by_guid(guid);
        }

        let initial_recording = audio.adm_recording_enabled();
        audio.set_adm_recording_enabled(!initial_recording);
        assert_eq!(audio.adm_recording_enabled(), !initial_recording);
        audio.set_adm_recording_enabled(initial_recording);
        assert_eq!(audio.adm_recording_enabled(), initial_recording);

        let initial_playout = audio.adm_playout_enabled();
        audio.set_adm_playout_enabled(!initial_playout);
        assert_eq!(audio.adm_playout_enabled(), !initial_playout);
        audio.set_adm_playout_enabled(initial_playout);
        assert_eq!(audio.adm_playout_enabled(), initial_playout);

        assert!(audio.platform_adm_ref_count() >= 0);
        let _ = audio.is_platform_adm_active();
    }
}
