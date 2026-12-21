#pragma once

#include <functional>
#include <memory>

namespace turbomedia {

// Optional admission hooks supplied by the application before worker startup.
// Invoke on the control owner before probing/opening the selected device.
// An empty function preserves standalone operation. An empty result denies
// access. Destroy the token after the native handle and its last callback.
struct DeviceAccess {
  using Token = std::shared_ptr<void>;
  using Reserve = std::function<Token()>;
  Reserve microphone, speaker, camera, screen;
};

} // namespace turbomedia
