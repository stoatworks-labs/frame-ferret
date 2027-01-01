#include "app/factory.h"

#include "sources/camera_input.h"
#include "sources/screen_capture.h"
#include "sources/test_pattern.h"
#include "sources/video_file.h"
#include "sources/virtual_display.h"
#include "transports/ndi.h"
#include "sinks/decklink.h"
#include "sinks/syphon.h"
#include "transports/omt.h"
#include "transports/srt.h"
#include "transports/st2110.h"

namespace ferret {

bool isImplemented(NodeKind kind) {
  switch (kind) {
    case NodeKind::testPattern:
    case NodeKind::preview:
    case NodeKind::ndi:
    case NodeKind::omt:
    case NodeKind::decklink:
    case NodeKind::sharedSurfaceOut:
    case NodeKind::srt:
    case NodeKind::st2110:
    case NodeKind::displayCapture:
    case NodeKind::windowCapture:
    case NodeKind::applicationCapture:
    case NodeKind::virtualDisplay:
    case NodeKind::cameraIn:
    case NodeKind::videoFile:
      return true;
    default:
      return false;
  }
}

namespace {

/// Records any setting on `node` that this build accepts but cannot apply.
void checkUnhonouredSettings(const NodeConfig& node,
                             std::vector<NodeFailure>& warnings) {
  if (node.interfaceSelector.empty()) return;

  if (node.kind == NodeKind::omt && !kOmtSupportsInterfaceBinding) {
    warnings.push_back(
        {node.id,
         "\"interface\": \"" + node.interfaceSelector +
             "\" cannot be applied to an OMT node — libomt exposes no "
             "interface selector, the same limitation NDI has."});
    return;
  }

  if (node.kind == NodeKind::ndi && !kNdiSupportsInterfaceBinding) {
    warnings.push_back(
        {node.id,
         "\"interface\": \"" + node.interfaceSelector +
             "\" cannot be applied to an NDI node. The NDI C API has no "
             "interface parameter — not on send, receive or discovery — so "
             "this stream will use whatever route the OS picks. Bind it with "
             "the NDI runtime's own ndi-config.v1.json instead."});
  }
}

}  // namespace

bool buildNodes(const AppConfig& config, Engine& engine,
                std::vector<NodeFailure>& failures,
                std::vector<NodeFailure>& warnings,
                std::vector<PreviewSink*>& previews, std::string& error) {
  engine.setRate(config.rate);

  int built = 0;

  for (const auto& node : config.nodes) {
    if (!node.enabled) continue;

    checkUnhonouredSettings(node, warnings);

    if (!isImplemented(node.kind)) {
      failures.push_back(
          {node.id, std::string("node kind \"") + toString(node.kind) +
                        "\" is designed but not implemented in this build — "
                        "see docs/ROADMAP.md"});
      continue;
    }

    std::string reason;
    switch (node.kind) {
      case NodeKind::testPattern: {
        auto source = makeTestPatternSource(node, reason);
        if (!source) {
          failures.push_back({node.id, reason});
          continue;
        }
        // The generator emits full-range BGRA. Declaring anything else here
        // would make the router plan copies that are really conversions.
        engine.addSource(std::move(source), PixelFormat::bgra8);
        ++built;
        break;
      }

      case NodeKind::preview: {
        auto sink = std::make_unique<PreviewSink>(node);
        previews.push_back(sink.get());
        engine.addSink(std::move(sink));
        ++built;
        break;
      }

      case NodeKind::displayCapture:
      case NodeKind::windowCapture:
      case NodeKind::applicationCapture: {
        auto source = node.kind == NodeKind::displayCapture
                          ? makeDisplaySource(node, reason)
                      : node.kind == NodeKind::windowCapture
                          ? makeWindowSource(node, reason)
                          : makeApplicationSource(node, reason);
        if (!source) {
          failures.push_back({node.id, reason});
          continue;
        }
        // ScreenCaptureKit delivers BGRA, full range.
        engine.addSource(std::move(source), PixelFormat::bgra8);
        ++built;
        break;
      }

      case NodeKind::virtualDisplay: {
        // Planned here as well as inside the source so a rate the display
        // cannot run at exactly is a warning on the page, not only a line on
        // stderr.
        VirtualDisplayPlan plan;
        std::string planError;
        if (planVirtualDisplay(node, &plan, planError) &&
            !plan.warning.empty()) {
          warnings.push_back({node.id, plan.warning});
        }
        auto source = makeVirtualDisplaySource(node, reason);
        if (!source) {
          failures.push_back({node.id, reason});
          continue;
        }
        // ScreenCaptureKit (macOS) or Desktop Duplication (Windows): BGRA,
        // full range.
        engine.addSource(std::move(source), PixelFormat::bgra8);
        ++built;
        break;
      }

      case NodeKind::videoFile: {
        // Converted to the engine's rate by ffmpeg, whatever the node says: it
        // hands over one frame a tick, and its sound is counted by the frame.
        NodeConfig atEngineRate = node;
        atEngineRate.rate = config.rate;
        auto source = makeVideoFileSource(atEngineRate, reason);
        if (!source) {
          failures.push_back({node.id, reason});
          continue;
        }
        engine.addSource(std::move(source), PixelFormat::uyvy8);
        ++built;
        break;
      }

      case NodeKind::cameraIn: {
        auto source = makeCameraSource(node, reason);
        if (!source) {
          failures.push_back({node.id, reason});
          continue;
        }
        // Not a failure: the source waits for it. But say so now, with the
        // names that are there, rather than leave a black output to explain.
        std::string missing;
        if (matchCamera(node.target, CameraInput::list(), missing) < 0) {
          warnings.push_back({node.id, missing + ". Waiting for it"});
        }
        engine.addSource(std::move(source), PixelFormat::uyvy8);
        ++built;
        break;
      }

      case NodeKind::st2110: {
        const bool usedAsSource = config.usedAsSource(node.id);
        if (usedAsSource) {
          auto source = makeSt2110Source(node, reason);
          if (!source) {
            failures.push_back({node.id, reason});
            continue;
          }
          engine.addSource(std::move(source),
                           PixelFormat::ycbcr422_10_pgroup);
        } else {
          auto sink = makeSt2110Sink(node, reason);
          if (!sink) {
            failures.push_back({node.id, reason});
            continue;
          }
          engine.addSink(std::move(sink));
        }
        ++built;
        break;
      }

      case NodeKind::srt: {
        // Direction from the routes, as for NDI and OMT: a node named as some
        // sink's source is a receiver, anything else is a sender.
        const bool usedAsSource = config.usedAsSource(node.id);
        if (usedAsSource) {
          auto source = makeSrtSource(node, reason);
          if (!source) {
            failures.push_back({node.id, reason});
            continue;
          }
          engine.addSource(std::move(source), PixelFormat::uyvy8);
        } else {
          auto sink = makeSrtSink(node, reason);
          if (!sink) {
            failures.push_back({node.id, reason});
            continue;
          }
          engine.addSink(std::move(sink));
        }
        ++built;
        break;
      }

      case NodeKind::sharedSurfaceOut: {
        auto sink = makeSyphonSink(node, reason);
        if (!sink) {
          failures.push_back({node.id, reason});
          continue;
        }
        engine.addSink(std::move(sink));
        ++built;
        break;
      }

      case NodeKind::decklink: {
        auto sink = makeDeckLinkSink(node, reason);
        if (!sink) {
          failures.push_back({node.id, reason});
          continue;
        }
        engine.addSink(std::move(sink));
        ++built;
        break;
      }

      case NodeKind::omt: {
        const bool usedAsSource = config.usedAsSource(node.id);

        if (usedAsSource) {
          auto source = makeOmtSource(node, reason);
          if (!source) {
            failures.push_back({node.id, reason});
            continue;
          }
          // Asked for UYVYorBGRA, so 4:2:2 sources arrive untouched.
          engine.addSource(std::move(source), PixelFormat::uyvy8);
        } else {
          auto sink = makeOmtSink(node, reason);
          if (!sink) {
            failures.push_back({node.id, reason});
            continue;
          }
          engine.addSink(std::move(sink));
        }
        ++built;
        break;
      }

      case NodeKind::ndi: {
        // Direction comes from the routes, not from a separate field: a node
        // named as some sink's source is a receiver, anything else is a
        // sender. That keeps "a protocol is just a port on a router" true in
        // the config as well as in the code.
        const bool usedAsSource = config.usedAsSource(node.id);

        if (usedAsSource) {
          auto source = makeNdiSource(node, reason);
          if (!source) {
            failures.push_back({node.id, reason});
            continue;
          }
          // The receiver is asked for UYVY_BGRA, so 4:2:2 sources arrive
          // untouched. Declaring uyvy8 here means the router plans a copy for
          // them and a conversion only where one is genuinely needed.
          engine.addSource(std::move(source), PixelFormat::uyvy8);
        } else {
          auto sink = makeNdiSink(node, reason);
          if (!sink) {
            failures.push_back({node.id, reason});
            continue;
          }
          engine.addSink(std::move(sink));
        }
        ++built;
        break;
      }

      default:
        // Unreachable: isImplemented() gates this switch.
        failures.push_back({node.id, "internal: unhandled node kind"});
        break;
    }
  }

  // Routes are applied after every node exists, so a config may list them in
  // any order.
  for (const auto& [sinkId, sourceId] : config.routes) {
    std::string routeError;
    if (!engine.router().route(sinkId, sourceId, routeError)) {
      // The route named nodes that failed to build. Not fatal — the sink will
      // simply sit unrouted and say so.
      failures.push_back({sinkId, "route not applied: " + routeError});
    }
  }

  // Routers alone are a whole show: they switch other machines' sources and
  // carry no frames, so there may be nothing here to build.
  if (built == 0 && config.routers.empty()) {
    error =
        "no nodes could be built — every node in the config is either disabled "
        "or not implemented in this build";
    return false;
  }
  return true;
}

}  // namespace ferret
