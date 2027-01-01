// The decisions about cameras, which need no camera, and the platforms that
// have no implementation. macOS is camera_input.mm.
#include "sources/camera_input.h"

namespace ferret {

int matchCamera(const std::string& target,
                const std::vector<CameraInput::Device>& devices,
                std::string& error) {
  std::string all;
  for (const auto& d : devices) all += (all.empty() ? "" : ", ") + d.name;

  if (devices.empty()) {
    error = "no camera or capture device is connected";
    return -1;
  }
  if (target.empty()) {
    if (devices.size() == 1) return 0;
    error = "more than one camera is connected (" + all +
            "), so \"target\" must name one";
    return -1;
  }

  for (size_t i = 0; i < devices.size(); ++i) {
    if (devices[i].id == target) return static_cast<int>(i);
  }
  for (int pass = 0; pass < 2; ++pass) {
    int at = -1;
    int count = 0;
    for (size_t i = 0; i < devices.size(); ++i) {
      const bool hit =
          pass == 0 ? devices[i].name == target
                    : devices[i].name.find(target) != std::string::npos;
      if (!hit) continue;
      at = static_cast<int>(i);
      ++count;
    }
    if (count == 1) return at;
    if (count > 1) {
      error = "\"" + target + "\" matches " + std::to_string(count) +
              " cameras, so use the device id that `frame-ferret cameras` "
              "prints";
      return -1;
    }
  }
  error = "no camera matching \"" + target + "\" is connected (found: " + all +
          ")";
  return -1;
}

int chooseCameraMode(const std::vector<CameraInput::Mode>& modes, int width,
                     int height, double fps) {
  // Devices report 59.94 as 59.94006 or 59.9401, so a rate matches loosely.
  constexpr double kSlack = 0.02;
  auto area = [](const CameraInput::Mode& m) {
    return static_cast<long>(m.width) * m.height;
  };
  auto rasterRank = [&](const CameraInput::Mode& m) {
    if (m.width == width && m.height == height) return 0;
    return m.width <= width && m.height <= height ? 1 : 2;
  };
  auto runs = [&](const CameraInput::Mode& m) {
    return fps >= m.minFps - kSlack && fps <= m.maxFps + kSlack;
  };
  auto better = [&](const CameraInput::Mode& a, const CameraInput::Mode& b) {
    const int ra = rasterRank(a), rb = rasterRank(b);
    if (ra != rb) return ra < rb;
    if (area(a) != area(b)) return ra == 1 ? area(a) > area(b)
                                           : area(a) < area(b);
    if (runs(a) != runs(b)) return runs(a);
    return !runs(a) && a.maxFps > b.maxFps;
  };
  int best = -1;
  for (size_t i = 0; i < modes.size(); ++i) {
    if (best < 0 || better(modes[i], modes[static_cast<size_t>(best)])) {
      best = static_cast<int>(i);
    }
  }
  return best;
}

#if !defined(__APPLE__)

bool CameraInput::supported() { return false; }
std::string CameraInput::unsupportedReason() {
  return "camera and USB capture input is implemented on macOS only so far";
}
std::string CameraInput::requestPermission() { return unsupportedReason(); }
std::vector<CameraInput::Device> CameraInput::list() { return {}; }

std::unique_ptr<Source> makeCameraSource(const NodeConfig&,
                                         std::string& error) {
  error = CameraInput::unsupportedReason();
  return nullptr;
}

#endif

}  // namespace ferret
