#include "app/ndi_router.h"

#include <map>

#include "check.h"

using namespace ferret;

namespace {

/// Everything libndi and the crosspoint would have been told.
struct World {
  std::vector<std::string> pointed;  ///< "name@url" per routing_change
  int clears = 0;
  bool refusePoint = false;
  bool refuseRoute = false;
  std::string dark;  ///< the one node with no picture
  std::map<std::string, std::string> crosspoint;
  std::map<std::string, std::string> senders;
};

class FakeRoute : public NdiRoute {
 public:
  FakeRoute(World& w, std::string name) : w_(w), name_(std::move(name)) {}
  bool point(const NdiSourceInfo& s) override {
    if (w_.refusePoint) return false;
    w_.pointed.push_back(s.name + "@" + s.url);
    return true;
  }
  bool clear() override {
    ++w_.clears;
    return true;
  }
  int connections() override { return 3; }
  std::string publishedName() const override { return "MAC (" + name_ + ")"; }

 private:
  World& w_;
  std::string name_;
};

NdiRouterHooks hooks(World& w) {
  return {[&w](const std::string& name, std::string&) {
            return std::make_unique<FakeRoute>(w, name);
          },
          [&w](const std::string& out, const std::string& from,
               std::string& error) {
            if (w.refuseRoute) {
              error = "no such source";
              return false;
            }
            w.crosspoint[out] = from;
            return true;
          },
          [&w](const std::string& out) { return w.crosspoint[out]; },
          [&w](const std::string& id) { return id != w.dark; },
          [&w](const std::string& id) { return w.senders[id]; }};
}

RouterConfig room(const std::string& initial = "") {
  RouterConfig r;
  r.id = "room1";
  r.name = "Room 1 Screens";
  r.initial = initial;
  r.inputs = {{"cam", "Camera", "CAM1", "", ""},
              {"video", "Video", "", "program", "player"},
              {"ppt", "PowerPoint", "", "program", "slides"}};
  return r;
}

const NdiSourceInfo kCam{"PTZ (CAM1)", "10.0.0.5:5961"};
const NdiSourceInfo kProgram{"MAC (Program)", "10.0.0.2:5961"};

void aNameMatchesInOrderOfExactness() {
  std::string e;
  const std::vector<NdiSourceInfo> found = {
      {"A (CAM1 backup)", ""}, {"A (CAM1)", ""}, {"CAM1", ""}};
  CHECK_EQ(matchNdiSource("CAM1", found, e), 2);
  CHECK_EQ(matchNdiSource("A (CAM1 backup)", found, e), 0);
  CHECK_EQ(matchNdiSource("backup", found, e), 0);
  CHECK_EQ(matchNdiSource("", found, e), -1);
  CHECK_EQ(matchNdiSource("CAM1", {found[0], found[1]}, e), 1);
}

/// Two rooms with the same camera: guessing would show the wrong room.
void twoMatchesAreRefusedNotGuessed() {
  std::string e;
  CHECK_EQ(matchNdiSource("CAM1", {{"A (CAM1)", ""}, {"B (CAM1)", ""}}, e), -1);
  CHECK(e.find("A (CAM1)") != std::string::npos);
  CHECK(e.find("B (CAM1)") != std::string::npos);
  CHECK_EQ(matchNdiSource("CAM", {{"A (CAM1)", ""}, {"B (CAM2)", ""}}, e), -1);
}

void aPressPointsTheRouter() {
  World w;
  w.senders["program"] = kProgram.name;
  NdiRouterSet set({room()}, hooks(w));
  set.update({kCam, kProgram});
  std::string e;
  CHECK(w.pointed.empty());
  CHECK(set.select("room1", "cam", e));
  CHECK_EQ(w.pointed.size(), size_t{1});
  CHECK_EQ(w.pointed[0], std::string("PTZ (CAM1)@10.0.0.5:5961"));
  auto s = set.status()[0];
  CHECK_EQ(s.source, kCam.name);
  CHECK(s.present);
  CHECK(s.inputs[0].active);
  CHECK(!s.inputs[1].active);
  CHECK_EQ(s.connections, 3);

  CHECK(!set.select("nowhere", "cam", e));
  CHECK(!set.select("room1", "nothing-like-this", e));
  CHECK_EQ(w.pointed.size(), size_t{1});
}

/// The rule the page relies on: refused means nothing moved.
void aPressThatCannotWorkChangesNothing() {
  World w;
  w.senders["program"] = kProgram.name;
  NdiRouterSet set({room()}, hooks(w));
  std::string e;
  set.update({kProgram});
  CHECK(set.select("room1", "video", e));
  CHECK(!set.select("room1", "cam", e));
  CHECK(e.find("CAM1") != std::string::npos);
  CHECK_EQ(set.status()[0].source, kProgram.name);
  CHECK(set.status()[0].inputs[1].active);

  // Our own sender gone: the crosspoint must not move either.
  w.senders.clear();
  CHECK(!set.select("room1", "ppt", e));
  CHECK_EQ(w.crosspoint["program"], std::string("player"));

  w.senders["program"] = kProgram.name;
  // A source of ours with no picture would put black on the screens.
  w.dark = "slides";
  CHECK(!set.select("room1", "ppt", e));
  CHECK_EQ(e, std::string("\"slides\" has no picture"));
  CHECK(!set.status()[0].inputs[2].ready);
  CHECK_EQ(w.crosspoint["program"], std::string("player"));
  w.dark.clear();

  w.refuseRoute = true;
  CHECK(!set.select("room1", "ppt", e));
  CHECK_EQ(w.pointed.size(), size_t{1});
}

/// Video to PowerPoint shares one sender, so receivers must not be re-pointed.
void buttonsSharingASenderDoNotReconnectReceivers() {
  World w;
  w.senders["program"] = kProgram.name;
  NdiRouterSet set({room()}, hooks(w));
  set.update({kProgram});
  std::string e;
  CHECK(set.select("room1", "video", e));
  CHECK(set.select("room1", "ppt", e));
  CHECK(set.select("room1", "ppt", e));
  CHECK_EQ(w.pointed.size(), size_t{1});
  CHECK_EQ(w.crosspoint["program"], std::string("slides"));
  CHECK(!set.status()[0].inputs[1].active);
  CHECK(set.status()[0].inputs[2].active);

  // Somebody used the main page instead. The lit button follows.
  w.crosspoint["program"] = "player";
  CHECK(set.status()[0].inputs[1].active);
  CHECK(!set.status()[0].inputs[2].active);
}

void aLostSourceStaysSelectedAndIsFollowedBack() {
  World w;
  NdiRouterSet set({room()}, hooks(w));
  set.update({kCam});
  std::string e;
  CHECK(set.select("room1", "cam", e));
  set.update({});
  CHECK(!set.status()[0].present);
  CHECK_EQ(set.status()[0].source, kCam.name);
  CHECK(set.status()[0].inputs[0].active);
  CHECK(!set.status()[0].inputs[0].ready);
  CHECK_EQ(w.clears, 0);

  set.update({kCam});
  CHECK(set.status()[0].present);
  CHECK_EQ(w.pointed.size(), size_t{1});

  set.update({{kCam.name, "10.0.0.9:5962"}});
  CHECK_EQ(w.pointed.size(), size_t{2});
  CHECK_EQ(w.pointed[1], std::string("PTZ (CAM1)@10.0.0.9:5962"));
}

void theInitialInputWaitsButAPressWins() {
  World w;
  w.senders["program"] = kProgram.name;
  NdiRouterSet set({room("cam")}, hooks(w));
  CHECK_EQ(set.status()[0].waitingFor, std::string("Camera"));
  set.update({kCam});
  CHECK_EQ(set.status()[0].source, kCam.name);
  CHECK(set.status()[0].waitingFor.empty());

  NdiRouterSet other({room("cam")}, hooks(w));
  other.update({kProgram});
  std::string e;
  CHECK(other.select("room1", "video", e));
  other.update({kProgram, kCam});
  CHECK_EQ(other.status()[0].source, kProgram.name);
}

void nothingAndAnySource() {
  World w;
  NdiRouterSet set({room()}, hooks(w));
  // The router sees itself on the network and must not offer itself.
  set.update({kCam, {"MAC (Room 1 Screens)", ""}});
  CHECK_EQ(set.sources().size(), size_t{1});
  std::string e;
  CHECK(!set.selectSource("room1", "MAC (Room 1 Screens)", e));
  CHECK(!set.selectSource("room1", "CAM1", e));  // full names only
  CHECK(set.selectSource("room1", kCam.name, e));
  CHECK(!set.status()[0].inputs[0].active);
  CHECK(set.select("room1", "", e));
  CHECK_EQ(w.clears, 1);
  CHECK(set.status()[0].source.empty());

  w.refusePoint = true;
  CHECK(!set.select("room1", "cam", e));
  CHECK(set.status()[0].source.empty());
}

void aRouterThatCannotBeMadeSaysWhy() {
  World w;
  auto h = hooks(w);
  h.makeRoute = [](const std::string&, std::string& error) {
    error = "NDI is not installed";
    return std::unique_ptr<NdiRoute>();
  };
  NdiRouterSet set({room("cam")}, h);
  set.update({kCam});
  std::string e;
  CHECK(!set.select("room1", "cam", e));
  CHECK_EQ(e, std::string("NDI is not installed"));
  CHECK_EQ(set.status()[0].unavailable, e);
  CHECK(set.status()[0].waitingFor.empty());
}

void run() {
  aNameMatchesInOrderOfExactness();
  twoMatchesAreRefusedNotGuessed();
  aPressPointsTheRouter();
  aPressThatCannotWorkChangesNothing();
  buttonsSharingASenderDoNotReconnectReceivers();
  aLostSourceStaysSelectedAndIsFollowedBack();
  theInitialInputWaitsButAPressWins();
  nothingAndAnySource();
  aRouterThatCannotBeMadeSaysWhy();
}

}  // namespace

TEST_MAIN("ndi_router")
