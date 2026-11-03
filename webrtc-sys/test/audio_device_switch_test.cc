/*
 * Copyright 2026 LiveKit, Inc.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may obtain a copy at http://www.apache.org/licenses/LICENSE-2.0
 */

// Hardware-free regression test for the transaction used by AdmProxy.
// From webrtc-sys/test:
//   c++ -std=c++17 -I ../include audio_device_switch_test.cc -o audio_device_switch_test
//   ./audio_device_switch_test

#include "livekit/audio_device_switch.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

using livekit_ffi::DeviceSwitchStep;
using livekit_ffi::SwitchAudioDeviceTransaction;

int failures = 0;

void Expect(bool condition, const char* description) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", description);
    ++failures;
  }
}

struct Device {
  bool initialized;
  bool running;
  std::string endpoint = "old endpoint";
  DeviceSwitchStep fail = DeviceSwitchStep::kNone;
  DeviceSwitchStep fail_rollback = DeviceSwitchStep::kNone;
  bool restoring = false;
  int stops = 0;
  int starts = 0;

  auto Switch() {
    const auto original_endpoint = endpoint;
    return SwitchAudioDeviceTransaction(
        initialized, running,
        [&] {
          ++stops;
          // WASAPI Stop clears initialization, including on some failures.
          initialized = false;
          running = false;
          const bool rollback_stop = stops > 1 || fail == DeviceSwitchStep::kSelect;
          return rollback_stop ? fail_rollback != DeviceSwitchStep::kStop
                               : fail != DeviceSwitchStep::kStop;
        },
        [&](bool rollback) {
          restoring = rollback;
          // Selection may mutate native state even when it reports failure.
          endpoint = rollback ? original_endpoint : "new endpoint";
          return (rollback ? fail_rollback : fail) != DeviceSwitchStep::kSelect;
        },
        [&] {
          if ((restoring ? fail_rollback : fail) == DeviceSwitchStep::kInit) {
            return false;
          }
          initialized = true;
          return true;
        },
        [&] {
          ++starts;
          // A failed start can leave a partially started stream to clean up.
          running = true;
          return (restoring ? fail_rollback : fail) != DeviceSwitchStep::kStart;
        });
  }
};

void TestFailuresRestoreActiveAudio() {
  for (auto failure : {DeviceSwitchStep::kStop, DeviceSwitchStep::kSelect,
                       DeviceSwitchStep::kInit, DeviceSwitchStep::kStart}) {
    Device device{true, true};
    device.fail = failure;
    const auto result = device.Switch();
    Expect(result.failure == failure, "preserves the original failed operation");
    Expect(result.rollback_failure == DeviceSwitchStep::kNone, "rollback succeeds");
    Expect(device.endpoint == "old endpoint", "restores the original endpoint");
    Expect(device.initialized && device.running, "restores active audio after Stop cleared init");
  }
}

void TestInactiveAudioNeverStarts() {
  for (bool initialized : {false, true}) {
    for (auto failure : {DeviceSwitchStep::kNone, DeviceSwitchStep::kSelect,
                         DeviceSwitchStep::kInit}) {
      Device device{initialized, false};
      device.fail = failure;
      const auto result = device.Switch();
      Expect(device.initialized == initialized, "preserves inactive initialization");
      Expect(!device.running && device.starts == 0, "does not start inactive audio");
      Expect(result.rollback_failure == DeviceSwitchStep::kNone, "inactive rollback succeeds");
    }
  }
}

void TestRollbackFailuresRemainDistinct() {
  for (auto rollback_failure : {DeviceSwitchStep::kStop, DeviceSwitchStep::kSelect,
                                DeviceSwitchStep::kInit, DeviceSwitchStep::kStart}) {
    Device device{true, true};
    device.fail = DeviceSwitchStep::kStart;
    device.fail_rollback = rollback_failure;
    const auto result = device.Switch();
    Expect(result.failure == DeviceSwitchStep::kStart, "rollback keeps the primary failure");
    Expect(result.rollback_failure == rollback_failure, "reports the failed rollback operation");
    Expect(result.code() != static_cast<unsigned>(result.failure), "rollback has a distinct status");
  }
}

void TestRepeatedFailuresDoNotLoseRunningState() {
  Device device{true, true};
  for (int i = 0; i < 3; ++i) {
    device.fail = DeviceSwitchStep::kSelect;
    device.restoring = false;
    device.stops = 0;
    device.Switch();
    Expect(device.initialized && device.running, "repeated failure leaves old audio running");
  }
  device.fail = DeviceSwitchStep::kNone;
  device.restoring = false;
  device.stops = 0;
  const auto result = device.Switch();
  Expect(result.failure == DeviceSwitchStep::kNone, "subsequent switch succeeds");
  Expect(device.endpoint == "new endpoint" && device.running, "subsequent switch remains audible");
}

}  // namespace

int main() {
  TestFailuresRestoreActiveAudio();
  TestInactiveAudioNeverStarts();
  TestRollbackFailuresRemainDistinct();
  TestRepeatedFailuresDoNotLoseRunningState();
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
