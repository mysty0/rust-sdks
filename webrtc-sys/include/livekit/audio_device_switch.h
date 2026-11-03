/*
 * Copyright 2026 LiveKit, Inc.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may obtain a copy at http://www.apache.org/licenses/LICENSE-2.0
 */

#pragma once

#include <cstdint>

namespace livekit_ffi {

// Shared with the Rust decoder in native/peer_connection_factory.rs.
enum class DeviceSwitchStep : uint8_t {
  kNone = 0,
  kStop = 1,
  kSelect = 2,
  kInit = 3,
  kStart = 4,
};

struct DeviceSwitchResult {
  DeviceSwitchStep failure = DeviceSwitchStep::kNone;
  DeviceSwitchStep rollback_failure = DeviceSwitchStep::kNone;

  uint32_t code() const {
    return static_cast<uint32_t>(failure) |
           (static_cast<uint32_t>(rollback_failure) << 8);
  }
};

// Runs on the ADM owner thread. select(true) restores the captured endpoint;
// every operation is injectable so failure paths can be tested without devices.
template <typename Stop, typename Select, typename Init, typename Start>
DeviceSwitchResult SwitchAudioDeviceTransaction(bool was_initialized,
                                                bool was_running,
                                                Stop&& stop,
                                                Select&& select,
                                                Init&& init,
                                                Start&& start) {
  const auto rollback = [&](DeviceSwitchStep failure) -> DeviceSwitchResult {
    // Always clean up: failed Init/Start can leave partially allocated resources
    // even when the ADM reports that the direction is no longer initialized.
    if (!stop()) return {failure, DeviceSwitchStep::kStop};
    if (!select(true)) return {failure, DeviceSwitchStep::kSelect};
    if ((was_initialized || was_running) && !init()) {
      return {failure, DeviceSwitchStep::kInit};
    }
    if (was_running && !start()) return {failure, DeviceSwitchStep::kStart};
    return {failure, DeviceSwitchStep::kNone};
  };

  if ((was_initialized || was_running) && !stop()) {
    return rollback(DeviceSwitchStep::kStop);
  }
  if (!select(false)) return rollback(DeviceSwitchStep::kSelect);
  if ((was_initialized || was_running) && !init()) {
    return rollback(DeviceSwitchStep::kInit);
  }
  if (was_running && !start()) return rollback(DeviceSwitchStep::kStart);
  return {};
}

}  // namespace livekit_ffi
