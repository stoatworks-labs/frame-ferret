#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "app/config.h"
#include "app/engine.h"
#include "app/factory.h"
#include "app/main_loop.h"
#include "app/node.h"
#include "app/router.h"
#include "control/control_api.h"
#include "control/http_server.h"
#include "core/json.h"
#include "diag/diag.h"
#include "net/interfaces.h"
#include "transports/ndi.h"
#include "sinks/decklink.h"
#include "sources/camera_input.h"
#include "sources/screen_capture.h"
#include "transports/omt.h"

namespace {

std::atomic<bool> g_stop{false};

void onSignal(int) { g_stop.store(true); }

/// Bits per second needed for uncompressed ST 2110-20, so that `interfaces`
/// can say whether a NIC is fast enough for the raster the operator wants.
/// 10-bit 4:2:2 is 20 bits per pixel of active picture; the 1.05 allows for
/// RTP/UDP/IP/Ethernet headers and the 2110-21 sender leaky-bucket margin.
double bitrate2110(int w, int h, const ferret::Rate& rate) {
  return static_cast<double>(w) * h * 20.0 * rate.approx() * 1.05;
}

std::string humanBps(uint64_t bps) {
  if (bps == 0) return "unknown";
  char buf[64];
  if (bps >= 1000000000ULL) {
    std::snprintf(buf, sizeof(buf), "%.0f Gb/s", bps / 1e9);
  } else {
    std::snprintf(buf, sizeof(buf), "%.0f Mb/s", bps / 1e6);
  }
  return buf;
}

int cmdInterfaces() {
  std::string error;
  auto found = ferret::listInterfaces(error);
  if (found.empty()) {
    std::fprintf(stderr, "could not enumerate interfaces: %s\n",
                 error.empty() ? "none found" : error.c_str());
    return 1;
  }

  // Sort so the output is stable between runs and useful first: real, up,
  // multicast-capable interfaces before loopback and down ones.
  std::sort(found.begin(), found.end(),
            [](const ferret::NetInterface& a, const ferret::NetInterface& b) {
              if (a.isLoopback != b.isLoopback) return b.isLoopback;
              if (a.isUp != b.isUp) return a.isUp;
              if (a.isV6 != b.isV6) return b.isV6;
              return a.name < b.name;
            });

  std::printf("%-10s %-40s %-8s %-10s %s\n", "NAME", "ADDRESS", "STATE",
              "MCAST", "LINK");
  for (const auto& n : found) {
    std::printf("%-10s %-40s %-8s %-10s %s%s\n", n.name.c_str(),
                n.address.c_str(), n.isUp ? "up" : "down",
                n.supportsMulticast ? "yes" : "no",
                humanBps(n.linkSpeedBps).c_str(),
                n.isLoopback ? "  (loopback)" : "");
  }

  // The 2110 headline, because it is the constraint most likely to be missed
  // until the day of the show.
  const ferret::Rate r{50, 1};
  std::printf(
      "\nST 2110-20 uncompressed needs about %.1f Gb/s for 1080p50 and "
      "%.1f Gb/s for 2160p50.\n"
      "A 1 GbE interface cannot carry either. See docs/02-st2110.md.\n",
      bitrate2110(1920, 1080, r) / 1e9, bitrate2110(3840, 2160, r) / 1e9);

  return 0;
}

int cmdKinds() {
  std::printf("%-16s %-8s %s\n", "KIND", "SOURCE", "SINK");
  for (int i = 0; i <= static_cast<int>(ferret::NodeKind::htmlOverlay); ++i) {
    auto k = static_cast<ferret::NodeKind>(i);
    std::printf("%-16s %-8s %s\n", ferret::toString(k),
                ferret::canSource(k) ? "yes" : "-",
                ferret::canSink(k) ? "yes" : "-");
  }
  return 0;
}

/// The effective configuration, as a crash report and a diagnostics bundle
/// carry it.
///
/// Built here rather than serialised from the parser so it describes what is
/// actually running — the config file after the launcher's --bind and --port
/// have won, with every default filled in. A bundle that echoed the file back
/// would be silent about exactly the two fields most likely to be in dispute.
///
/// `control_token` is named to be caught by diag's redaction, which keys on
/// names that look like secrets. Do not rename it to something that reads as
/// innocuous.
ferret::json::Value describeConfig(const ferret::AppConfig& config) {
  using ferret::json::Value;

  Value out = Value::object();
  out.set("rate", Value(config.rate.label()));
  out.set("control_bind", Value(config.controlBind));
  out.set("control_port", Value(config.controlPort));
  out.set("control_token", Value(config.controlToken));

  Value nodes = Value::array();
  for (const auto& n : config.nodes) {
    Value node = Value::object();
    node.set("id", Value(n.id));
    node.set("kind", Value(ferret::toString(n.kind)));
    node.set("label", Value(n.label));
    node.set("interface", Value(n.interfaceSelector));
    node.set("target", Value(n.target));
    node.set("rate", Value(n.rate.label()));
    node.set("width", Value(n.width));
    node.set("height", Value(n.height));
    node.set("format", Value(ferret::toString(n.format)));
    nodes.push(std::move(node));
  }
  out.set("nodes", std::move(nodes));

  Value routes = Value::object();
  for (const auto& [sink, source] : config.routes) {
    routes.set(sink, Value(source));
  }
  out.set("routes", std::move(routes));

  Value routers = Value::array();
  for (const auto& r : config.routers) {
    Value router = Value::object();
    router.set("id", Value(r.id));
    router.set("name", Value(r.name));
    router.set("initial", Value(r.initial));
    Value inputs = Value::array();
    for (const auto& i : r.inputs) {
      Value input = Value::object();
      input.set("id", Value(i.id));
      input.set("source", Value(i.source));
      input.set("output", Value(i.output));
      input.set("from", Value(i.from));
      inputs.push(std::move(input));
    }
    router.set("inputs", std::move(inputs));
    routers.push(std::move(router));
  }
  out.set("routers", std::move(routers));
  return out;
}

/// Builds the engine from `config` and reports what could not be built.
bool prepare(const ferret::AppConfig& config, ferret::Engine& engine,
             std::vector<ferret::NodeFailure>& failures,
             std::vector<ferret::NodeFailure>& warnings,
             std::vector<ferret::PreviewSink*>& previews) {
  std::string error;
  if (!ferret::buildNodes(config, engine, failures, warnings, previews,
                          error)) {
    ferret::diag::error("%s", error.c_str());
    return false;
  }
  // Logged rather than printed, and not both: diag mirrors warn and above to
  // stderr itself, so an operator at a terminal still sees every line while the
  // log keeps the copy the bug report needs. Adding an fprintf beside these
  // prints each unavailable node twice — and these reasons are long.
  //
  // An unavailable node is the single most common thing a bug report is really
  // about, and on site nobody is watching stderr: the show was started by the
  // launcher hours earlier.
  for (const auto& f : failures) {
    ferret::diag::warn("unavailable: %s — %s", f.id.c_str(), f.reason.c_str());
  }
  for (const auto& w : warnings) {
    ferret::diag::warn("%s — %s", w.id.c_str(), w.reason.c_str());
  }
  return true;
}

/// Writes a diagnostics bundle and prints where it went.
///
/// A command of its own rather than only an API route, because the fault that
/// most needs a bundle is the one where the engine did not start and there is
/// no control page to click.
int cmdDiagnostics(const std::string& configPath) {
  // Best effort: a bundle is worth more with the config in it, but a config
  // that will not parse is itself a thing worth reporting, so a bad file must
  // not stop the bundle being written.
  ferret::AppConfig config;
  std::string error;
  if (configPath.empty()) {
    config = ferret::selftestConfig();
    config.controlPort = 8740;
  } else if (!ferret::loadConfigFile(configPath, &config, error)) {
    ferret::diag::warn("--config %s could not be read: %s", configPath.c_str(),
                       error.c_str());
  }
  ferret::diag::setConfig(describeConfig(config));

  const std::string bundle = ferret::diag::collectBundle();
  std::printf("%s\n", bundle.c_str());
  std::printf("\nLog       %s\nDirectory %s\n",
              ferret::diag::logFilePath().c_str(),
              ferret::diag::logDirectory().c_str());
  std::printf(
      "\nConfig values are redacted, but have a look before sending it.\n");
  return 0;
}

int cmdRun(const std::string& configPath, const std::string& bindOverride,
           int portOverride) {
  ferret::AppConfig config;
  if (configPath.empty()) {
    config = ferret::selftestConfig();
    config.controlPort = 8740;
    std::printf(
        "No --config given, so running the built-in colour-bars "
        "configuration.\n");
  } else {
    std::string error;
    if (!ferret::loadConfigFile(configPath, &config, error)) {
      // Logged, not just printed: this is the whole of a "it will not start"
      // report when the launcher started it and nobody saw the terminal.
      ferret::diag::error("--config %s: %s", configPath.c_str(),
                          error.c_str());
      return 1;
    }
  }

  // The tray launcher owns where the control page listens, and passes it here.
  // It must win over the config file, or a launcher that offers the operator a
  // choice of interface and port would be lying about both.
  if (!bindOverride.empty()) config.controlBind = bindOverride;
  if (portOverride > 0) config.controlPort = portOverride;

  // After the overrides, so a crash report and a bundle describe the run that
  // actually happened rather than the file it started from.
  ferret::diag::setConfig(describeConfig(config));

  ferret::Engine engine;
  std::vector<ferret::NodeFailure> failures, warnings;
  std::vector<ferret::PreviewSink*> previews;
  if (!prepare(config, engine, failures, warnings, previews)) return 1;

  std::string error;
  // A config of routers alone has no frames to serve, and an engine with no
  // sinks refuses to start.
  const bool routersOnly = config.nodes.empty() && !config.routers.empty();
  if (!routersOnly && !engine.start(error)) {
    ferret::diag::error("engine did not start: %s", error.c_str());
    return 1;
  }
  ferret::diag::info("engine running at %s with %zu nodes",
                     config.rate.label().c_str(), config.nodes.size());

  ferret::NdiRouterSet routers(
      config.routers,
      {ferret::makeNdiRoute,
       [&engine](const std::string& output, const std::string& from,
                 std::string& why) {
         return engine.router().route(output, from, why);
       },
       [&engine](const std::string& output) {
         return engine.router().routedSource(output);
       },
       [&engine](const std::string& source) {
         return engine.router().sourceConnected(source);
       },
       ferret::ndiSenderName});
  for (const auto& r : routers.status()) {
    if (!r.unavailable.empty()) {
      ferret::diag::warn("router %s unavailable: %s", r.id.c_str(),
                         r.unavailable.c_str());
    }
  }
  std::unique_ptr<ferret::NdiRouterWatcher> watcher;
  if (!config.routers.empty()) {
    std::string why;
    auto watch = ferret::ndiSourceWatch(why);
    if (watch) {
      watcher = std::make_unique<ferret::NdiRouterWatcher>(routers,
                                                           std::move(watch));
    }
  }

  ferret::ControlApi api(engine, config, failures, warnings, previews,
                         routers);
  ferret::HttpServer server;
  if (config.controlPort > 0) {
    if (!ferret::HttpServer::portAvailable(config.controlBind,
                                           config.controlPort)) {
      // Checked before binding because the usual cause is a second copy of
      // this program already running, and that is worth saying plainly rather
      // than leaving as a bind error.
      ferret::diag::error(
          "control port %s:%d is already in use — is Frame Ferret already "
          "running?",
          config.controlBind.c_str(), config.controlPort);
      engine.stop();
      return 1;
    }
    if (!server.start(config.controlBind, config.controlPort,
                      config.controlToken,
                      [&api](const ferret::HttpServer::Request& request,
                             ferret::HttpServer::Response& response) {
                        api.handle(request, response);
                      },
                      error)) {
      ferret::diag::error("control server: %s", error.c_str());
      engine.stop();
      return 1;
    }
    std::printf("Control page: http://%s:%d/\n", config.controlBind.c_str(),
                server.port());
    if (!config.routers.empty()) {
      std::printf("Show page:    http://%s:%d/show\n",
                  config.controlBind.c_str(), server.port());
    }
  }

  // Signal handlers go in HERE, after prepare() has built every node — never
  // earlier. libomt embeds the .NET runtime, and .NET installs its own
  // SIGINT/SIGTERM handlers when it starts, which is on first OMT
  // sender/receiver creation inside buildNodes. Anything registered before
  // that is silently overwritten: Ctrl-C stops working and the process lingers
  // holding OMT's port, after which the *next* sender announces itself while
  // the zombie still owns it, so receivers connect to a source that never
  // sends. Moving these two lines above prepare() reintroduces all of that.
  std::signal(SIGINT, onSignal);
  std::signal(SIGTERM, onSignal);

  // The crash handler goes back in for the same reason, and it is a re-install
  // rather than the first one: main() already put it up so a crash *during*
  // node building is still reported. .NET takes SIGSEGV and SIGBUS as well as
  // the two above — it uses them for its own null checks — so whatever was
  // registered before buildNodes may no longer be ours. Re-registering costs
  // nothing and is the difference between a crash report and silence.
  ferret::diag::installCrashHandler();
  std::printf("Running at %s fps. Ctrl-C to stop.\n",
              config.rate.label().c_str());

  // waitServicingMainLoop, never sleep_for. On macOS the Syphon sink creates
  // its server with a dispatch_sync onto the main queue, and that only
  // completes if the main thread is inside a run loop — a plain sleep here
  // deadlocks the frame thread on its first Syphon frame. See app/main_loop.h.
  while (!g_stop.load()) {
    ferret::waitServicingMainLoop(0.1);
  }

  std::printf("\nStopping.\n");
  server.stop();
  watcher.reset();
  engine.stop();

  const auto counters = engine.counters();
  // Logged as well, because these four numbers are the first question asked of
  // any "it went black" report and the terminal they were printed to is long
  // gone by the time anyone files one.
  ferret::diag::info("stopped: %llu ticks, %llu frames, %llu black, %llu late",
                     static_cast<unsigned long long>(counters.ticks),
                     static_cast<unsigned long long>(counters.framesDelivered),
                     static_cast<unsigned long long>(counters.blackDelivered),
                     static_cast<unsigned long long>(counters.lateTicks));
  std::printf("%llu ticks, %llu frames, %llu black, %llu late\n",
              static_cast<unsigned long long>(counters.ticks),
              static_cast<unsigned long long>(counters.framesDelivered),
              static_cast<unsigned long long>(counters.blackDelivered),
              static_cast<unsigned long long>(counters.lateTicks));
  return 0;
}

/// Drives colour bars into a preview for a few seconds and checks that frames
/// actually arrived, actually advanced, and were not black.
///
/// The "advanced" part is the one that matters: a frozen output passes any
/// test that only counts frames, and freezing is the failure mode this whole
/// program is built to avoid.
int cmdSelftest() {
  ferret::AppConfig config = ferret::selftestConfig();

  ferret::Engine engine;
  std::vector<ferret::NodeFailure> failures, warnings;
  std::vector<ferret::PreviewSink*> previews;
  if (!prepare(config, engine, failures, warnings, previews)) return 1;

  if (previews.empty()) {
    std::fprintf(stderr, "selftest: no preview sink was built\n");
    return 1;
  }

  std::string error;
  if (!engine.start(error)) {
    std::fprintf(stderr, "selftest: %s\n", error.c_str());
    return 1;
  }

  const int seconds = 3;
  std::vector<uint8_t> first, last;

  // Wait for the first real frame before sampling. Sampling immediately after
  // start() catches the engine before its first tick, and an empty buffer then
  // compares unequal to everything — which would make the "picture advanced"
  // check below pass for the wrong reason forever.
  bool gotFirst = false;
  for (int i = 0; i < 200 && !gotFirst; ++i) {
    gotFirst = previews[0]->encodeBmp(first);
    if (!gotFirst) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  std::this_thread::sleep_for(std::chrono::seconds(seconds));
  const bool gotLast = previews[0]->encodeBmp(last);

  const auto counters = engine.counters();
  const auto stats = previews[0]->stats();
  engine.stop();

  std::printf("ticks           %llu\n",
              static_cast<unsigned long long>(counters.ticks));
  std::printf("frames          %llu\n",
              static_cast<unsigned long long>(counters.framesDelivered));
  std::printf("black           %llu\n",
              static_cast<unsigned long long>(counters.blackDelivered));
  std::printf("late ticks      %llu\n",
              static_cast<unsigned long long>(counters.lateTicks));
  std::printf("measured fps    %.2f\n", counters.measuredFps);
  std::printf("preview         %dx%d %s, %llu frames\n", stats.width,
              stats.height, stats.format.c_str(),
              static_cast<unsigned long long>(stats.frames));

  int failed = 0;
  auto check = [&failed](bool ok, const char* what) {
    std::printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failed;
  };

  const double expected = config.rate.approx() * seconds;
  check(counters.framesDelivered > 0, "frames were delivered");
  check(counters.blackDelivered == 0, "no black frames were delivered");
  check(gotFirst && gotLast, "the preview produced an image");
  check(counters.framesDelivered > expected * 0.8,
        "frame rate held within 20% of nominal");
  // The moving marker means two samples three seconds apart must differ. A
  // frozen source passes every other check here, and freezing is the failure
  // mode this whole program is built to avoid — so both samples must be real.
  check(gotFirst && gotLast && first != last,
        "the picture advanced between samples");

  std::printf("%s\n", failed == 0 ? "selftest PASSED" : "selftest FAILED");
  return failed == 0 ? 0 : 1;
}

int cmdSources(const std::string& protocol) {
  int failures = 0;

  if (protocol.empty() || protocol == "ndi") {
    std::string error;
    if (!ferret::NdiRuntime::available()) {
      std::printf("ndi: unavailable — %s\n",
                  ferret::NdiRuntime::unavailableReason().c_str());
      ++failures;
    } else {
      const auto sources = ferret::ndiListSources(2000, error);
      std::printf("ndi (%s):\n", ferret::NdiRuntime::loadedPath().c_str());
      if (sources.empty()) std::printf("  (none visible)\n");
      for (const auto& s : sources) std::printf("  %s\n", s.c_str());
    }
  }

  if (protocol.empty() || protocol == "omt") {
    std::string error;
    if (!ferret::OmtRuntime::available()) {
      std::printf("omt: unavailable — %s\n",
                  ferret::OmtRuntime::unavailableReason().c_str());
      ++failures;
    } else {
      const auto sources = ferret::omtListSources(error);
      std::printf("omt (%s):\n", ferret::OmtRuntime::loadedPath().c_str());
      if (sources.empty()) {
        std::printf("  (none visible)%s\n",
                    error.empty() ? "" : (" — " + error).c_str());
        std::printf(
            "  OMT discovery lists only senders it has learned about. A "
            "receiver can always connect directly with omt://host:port.\n");
      }
      for (const auto& s : sources) std::printf("  %s\n", s.c_str());
    }
  }

  if (protocol.empty() || protocol == "decklink") {
    if (!ferret::DeckLinkRuntime::builtIn()) {
      std::printf("decklink: %s\n",
                  ferret::DeckLinkRuntime::unavailableReason().c_str());
    } else {
      const auto devices = ferret::DeckLinkRuntime::listDevices();
      std::printf("decklink:\n");
      if (devices.empty()) {
        std::printf("  (none) — %s\n",
                    ferret::DeckLinkRuntime::unavailableReason().c_str());
      }
      for (size_t i = 0; i < devices.size(); ++i) {
        std::printf("  %zu: %s\n", i, devices[i].c_str());
      }
    }
  }

  return failures > 0 && protocol.empty() ? 0 : (failures ? 1 : 0);
}

int cmdScreens() {
  if (!ferret::ScreenCapture::supported()) {
    std::printf("%s\n", ferret::ScreenCapture::unsupportedReason().c_str());
    return 1;
  }
  if (!ferret::ScreenCapture::permitted()) {
    std::printf("%s\n", ferret::ScreenCapture::permissionReason().c_str());
    return 1;
  }

  const auto displays = ferret::ScreenCapture::listDisplays();
  std::printf("displays:\n");
  for (size_t i = 0; i < displays.size(); ++i) {
    std::printf("  %zu: %s  %dx%d\n", i, displays[i].name.c_str(),
                displays[i].width, displays[i].height);
  }

  const auto windows = ferret::ScreenCapture::listWindows();
  std::printf("\nwindows (%zu):\n", windows.size());
  for (size_t i = 0; i < windows.size() && i < 30; ++i) {
    std::printf("  %-28s  %s  %dx%d\n", windows[i].application.c_str(),
                windows[i].title.c_str(), windows[i].width, windows[i].height);
  }
  if (windows.size() > 30) {
    std::printf("  ... and %zu more\n", windows.size() - 30);
  }
  return 0;
}

int cmdCameras() {
  if (!ferret::CameraInput::supported()) {
    std::printf("%s\n", ferret::CameraInput::unsupportedReason().c_str());
    return 1;
  }
  const auto devices = ferret::CameraInput::list();
  if (devices.empty()) std::printf("(no cameras or capture devices)\n");
  for (const auto& d : devices) {
    std::printf("%s\n  id %s\n", d.name.c_str(), d.id.c_str());
    // Several pixel formats share a size and rate; one line each is enough.
    std::string last;
    for (const auto& m : d.modes) {
      char line[96];
      std::snprintf(line, sizeof(line), "  %dx%d  %.2f-%.2f fps", m.width,
                    m.height, m.minFps, m.maxFps);
      if (line != last) std::printf("%s\n", line);
      last = line;
    }
  }
  return 0;
}

int usage() {
  std::printf(
      "Frame Ferret %s — a virtual capture card.\n"
      "\n"
      "Usage: frame-ferret <command> [options]\n"
      "\n"
      "  run [--config <file>] [--bind <addr>] [--port <n>]\n"
      "                          Run the engine and serve the control page\n"
      "  selftest                Drive colour bars through the frame path\n"
      "  sources [--protocol X]  List NDI and OMT sources visible now\n"
      "  interfaces              List NICs available for binding, with speed\n"
      "  kinds                   List node kinds and the directions each takes\n"
      "  screens                 List displays and windows available to capture\n"
      "  cameras                 List cameras and USB capture devices\n"
      "  diagnostics [--config <file>]\n"
      "                          Write a diagnostics bundle and print its path\n"
      "  version                 Print the version\n"
      "\n"
      "`run` with no config serves the built-in colour-bars configuration on\n"
      "http://127.0.0.1:8740/.\n"
      "\n"
      "`--collect-diagnostics` is accepted as an alias for `diagnostics`, which\n"
      "is the spelling the issue form asks for. See docs/diagnostics.md.\n"
      "\n"
      "`kinds` lists every node kind in the design, built or not.\n"
      "docs/ROADMAP.md says which are built and on which platforms, and a\n"
      "node this build cannot make says why when `run` starts it.\n",
      FERRET_VERSION);
  return 0;
}

/// Every command, so main() has one place to shut logging down.
///
/// Split out rather than left in main() because each command returns from a
/// dozen places, and a `diag::shutdown()` before each of those returns is a
/// list somebody will add a thirteenth entry to and not notice — the symptom
/// being a truncated log for exactly the failure that produced it.
int dispatch(int argc, char** argv) {
  if (argc < 2) return usage();

  const std::string cmd = argv[1];
  if (cmd == "interfaces") return cmdInterfaces();
  if (cmd == "kinds") return cmdKinds();
  if (cmd == "screens") return cmdScreens();
  if (cmd == "cameras") return cmdCameras();
  if (cmd == "selftest") return cmdSelftest();
  if (cmd == "sources") {
    std::string protocol;
    for (int i = 2; i < argc; ++i) {
      const std::string arg = argv[i];
      if (arg == "--protocol" && i + 1 < argc) protocol = argv[++i];
    }
    return cmdSources(protocol);
  }
  if (cmd == "run") {
    std::string configPath;
    std::string bind;
    int port = 0;
    for (int i = 2; i < argc; ++i) {
      const std::string arg = argv[i];
      if ((arg == "--config" || arg == "-c") && i + 1 < argc) {
        configPath = argv[++i];
      } else if (arg == "--bind" && i + 1 < argc) {
        bind = argv[++i];
      } else if (arg == "--port" && i + 1 < argc) {
        port = std::atoi(argv[++i]);
        if (port <= 0 || port > 65535) {
          std::fprintf(stderr, "--port must be 1-65535\n");
          return 1;
        }
      } else {
        std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
        return 1;
      }
    }
    return cmdRun(configPath, bind, port);
  }
  // `--collect-diagnostics` is a flag rather than a command because that is the
  // spelling the fleet's issue form prints when a repo has no diagnostics doc,
  // and a reporter who has been told to run it should not have to discover
  // that this particular binary spells it differently.
  if (cmd == "diagnostics" || cmd == "--collect-diagnostics") {
    std::string configPath;
    for (int i = 2; i < argc; ++i) {
      const std::string arg = argv[i];
      if ((arg == "--config" || arg == "-c") && i + 1 < argc) {
        configPath = argv[++i];
      } else {
        std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
        return 1;
      }
    }
    return cmdDiagnostics(configPath);
  }
  if (cmd == "version") {
    std::printf("%s\n", FERRET_VERSION);
    return 0;
  }
  if (cmd == "-h" || cmd == "--help" || cmd == "help") return usage();

  std::fprintf(stderr, "unknown command: %s\n", cmd.c_str());
  usage();
  return 1;
}

}  // namespace

int main(int argc, char** argv) {
  // Before anything touches CoreGraphics — window capture asserts otherwise.
  ferret::initialiseWindowServer();

  // Logging goes up before anything that can fail, so a fault while nodes are
  // being built has somewhere to say so. The crash handler is installed here
  // too and re-installed after buildNodes — see cmdRun for why.
  ferret::diag::Options diagOptions;
  diagOptions.appName = "FrameFerret";
  diagOptions.envPrefix = "FERRET";
  diagOptions.version = FERRET_VERSION;
  ferret::diag::init(diagOptions);

  const int status = dispatch(argc, argv);
  ferret::diag::shutdown();
  return status;
}
