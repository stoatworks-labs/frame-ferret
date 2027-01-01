#include "sources/camera_input.h"

#include "check.h"

using namespace ferret;

namespace {

using Mode = CameraInput::Mode;
using Device = CameraInput::Device;

const Device kBuiltIn{"id-0", "MacBook Pro Camera", {}};
const Device kAtem{"id-1", "Blackmagic Design", {}};
const Device kAtem2{"id-2", "Blackmagic Design", {}};

void theRightDeviceOrNone() {
  std::string e;
  CHECK_EQ(matchCamera("Blackmagic", {kBuiltIn, kAtem}, e), 1);
  CHECK_EQ(matchCamera("id-2", {kAtem, kAtem2}, e), 1);
  CHECK_EQ(matchCamera("", {kAtem}, e), 0);

  // The one that matters: capture device unplugged, laptop camera still there.
  CHECK_EQ(matchCamera("Blackmagic", {kBuiltIn}, e), -1);
  CHECK(e.find("MacBook Pro Camera") != std::string::npos);
  CHECK_EQ(matchCamera("", {kBuiltIn, kAtem}, e), -1);
  CHECK_EQ(matchCamera("Blackmagic Design", {kAtem, kAtem2}, e), -1);
  CHECK_EQ(matchCamera("", {}, e), -1);
  CHECK(!e.empty());
}

void theNearestModeWins() {
  const std::vector<Mode> m = {{1280, 720, 60, 60},
                               {1920, 1080, 25, 25},
                               {1920, 1080, 59.94006, 59.94006},
                               {1920, 1080, 50, 50},
                               {3840, 2160, 50, 50}};
  CHECK_EQ(chooseCameraMode(m, 1920, 1080, 50), 3);
  CHECK_EQ(chooseCameraMode(m, 1920, 1080, 60000.0 / 1001), 2);
  CHECK_EQ(chooseCameraMode(m, 1920, 1080, 25), 1);
  // Size first, then the fastest there is.
  CHECK_EQ(chooseCameraMode(m, 1920, 1080, 120), 2);
  // No such size: the biggest inside it, else the smallest of all.
  CHECK_EQ(chooseCameraMode(m, 1600, 900, 60), 0);
  CHECK_EQ(chooseCameraMode(m, 640, 480, 60), 0);
  CHECK_EQ(chooseCameraMode({}, 1920, 1080, 50), -1);
  CHECK_EQ(chooseCameraMode({{1920, 1080, 15, 30}}, 1920, 1080, 25), 0);
}

void run() {
  theRightDeviceOrNone();
  theNearestModeWins();
}

}  // namespace

TEST_MAIN("camera_input")
