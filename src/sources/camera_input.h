#pragma once

#include <memory>
#include <string>
#include <vector>

#include "app/node.h"

namespace ferret {

/// A camera or USB capture device as a source: a webcam, a capture dongle, an
/// ATEM Mini's USB output. macOS only so far (AVFoundation); Windows needs
/// Media Foundation, which is not written.
///
/// Video only. A capture device's sound is a separate audio device to the OS,
/// and nothing here opens it.
class CameraInput {
 public:
  static bool supported();
  static std::string unsupportedReason();

  /// Asks for Camera permission if it has never been asked for, and waits for
  /// the answer. Empty when allowed, otherwise what to do about it.
  static std::string requestPermission();

  struct Mode {
    int width = 0;
    int height = 0;
    double minFps = 0;
    double maxFps = 0;
  };
  struct Device {
    std::string id;  ///< stable across replugging into the same port
    std::string name;
    std::vector<Mode> modes;
  };
  /// Works without permission: listing is not looking.
  static std::vector<Device> list();
};

/// Which device `target` means: a whole id, a whole name, then a substring of
/// the name. Empty takes the only device there is. Anything ambiguous is
/// refused, so that a laptop's own camera never goes to the screens because
/// the capture device was unplugged. -1 with `error` set.
int matchCamera(const std::string& target,
                const std::vector<CameraInput::Device>& devices,
                std::string& error);

/// The mode nearest to what was asked for: the exact raster if there is one,
/// else the biggest that fits inside it, else the smallest there is; then one
/// that can run at `fps`, else the fastest. -1 only for an empty list.
int chooseCameraMode(const std::vector<CameraInput::Mode>& modes, int width,
                     int height, double fps);

/// The source. Succeeds with the device missing and waits for it to appear,
/// and picks it up again after it is unplugged, because a USB lead gets
/// knocked out during a show. Fails on a missing permission, which waiting
/// does not fix.
///
/// The picture arrives at the mode chosen above, not scaled to the node's
/// width and height.
std::unique_ptr<Source> makeCameraSource(const NodeConfig& config,
                                         std::string& error);

}  // namespace ferret
