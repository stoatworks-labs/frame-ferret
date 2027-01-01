#include "app/config.h"

#include <fstream>
#include <set>
#include <sstream>

#include "core/json.h"

namespace ferret {
namespace {

bool parseNode(const json::Value& v, size_t index, NodeConfig* out,
               std::string& error) {
  const std::string where = "nodes[" + std::to_string(index) + "]";

  if (!v.isObject()) {
    error = where + " is not an object";
    return false;
  }

  out->id = v["id"].asString();
  if (out->id.empty()) {
    error = where + " has no \"id\"";
    return false;
  }

  const std::string kind = v["kind"].asString();
  if (kind.empty()) {
    error = where + " (\"" + out->id + "\") has no \"kind\"";
    return false;
  }
  if (!nodeKindFromString(kind, &out->kind)) {
    error = where + " (\"" + out->id + "\") has unknown kind \"" + kind +
            "\" — run `frame-ferret kinds` for the list";
    return false;
  }

  out->label = v.has("label") ? v["label"].asString() : out->id;
  out->interfaceSelector = v["interface"].asString();
  out->target = v["target"].asString();
  out->ffmpegPath = v["ffmpeg"].asString();
  out->encoder = v["encoder"].asString();

  if (v.has("crop")) {
    const json::Value& c = v["crop"];
    if (!c.isObject()) {
      error = where + " (\"" + out->id + "\") has a \"crop\" that is not an object";
      return false;
    }
    out->cropX = c["x"].asInt(0);
    out->cropY = c["y"].asInt(0);
    out->cropW = c["w"].asInt(0);
    out->cropH = c["h"].asInt(0);
    if (out->cropX < 0 || out->cropY < 0 || out->cropW < 0 || out->cropH < 0) {
      error = where + " (\"" + out->id + "\") has a negative crop";
      return false;
    }
  }
  out->enabled = v.has("enabled") ? v["enabled"].asBool(true) : true;

  if (v.has("width")) out->width = v["width"].asInt(out->width);
  if (v.has("height")) out->height = v["height"].asInt(out->height);
  if (out->width <= 0 || out->height <= 0) {
    error = where + " (\"" + out->id + "\") has a non-positive width or height";
    return false;
  }

  if (v.has("rate")) {
    const std::string spelling = v["rate"].asString();
    if (!parseRate(spelling, &out->rate)) {
      error = where + " (\"" + out->id + "\") has an unrecognised rate \"" +
              spelling +
              "\" — use an integer, a broadcast decimal like 59.94, or an "
              "explicit rational like 60000/1001";
      return false;
    }
  }

  if (v.has("format")) {
    const std::string spelling = v["format"].asString();
    out->format = pixelFormatFromString(spelling);
    if (out->format == PixelFormat::unknown) {
      error = where + " (\"" + out->id + "\") has unknown format \"" +
              spelling + "\"";
      return false;
    }
  }

  return true;
}

/// Parses "routers". Runs after the nodes, which its inputs refer to.
bool parseRouters(const json::Value& routers, AppConfig* cfg,
                  std::string& error) {
  if (!routers.isArray()) {
    error = "\"routers\" must be an array";
    return false;
  }
  auto node = [cfg](const std::string& id) -> const NodeConfig* {
    for (const auto& n : cfg->nodes) {
      if (n.id == id) return &n;
    }
    return nullptr;
  };

  std::set<std::string> ids, names;
  for (size_t i = 0; i < routers.size(); ++i) {
    const json::Value& v = routers.at(i);
    std::string where = "routers[" + std::to_string(i) + "]";
    if (!v.isObject()) {
      error = where + " is not an object";
      return false;
    }
    RouterConfig r;
    r.id = v["id"].asString();
    if (r.id.empty()) {
      error = where + " has no \"id\"";
      return false;
    }
    where += " (\"" + r.id + "\")";
    if (!ids.insert(r.id).second) {
      error = "duplicate router id \"" + r.id + "\"";
      return false;
    }
    r.name = v.has("name") ? v["name"].asString() : r.id;
    r.initial = v["initial"].asString();
    if (r.name.empty() || !names.insert(r.name).second) {
      error = where + " needs an NDI \"name\" no other router has";
      return false;
    }
    for (const auto& n : cfg->nodes) {
      if (n.kind == NodeKind::ndi && !cfg->usedAsSource(n.id) &&
          (n.target.empty() ? n.id : n.target) == r.name) {
        error = where + " has the same NDI name as node \"" + n.id + "\"";
        return false;
      }
    }

    const json::Value& inputs = v["inputs"];
    if (!inputs.isArray() || inputs.size() == 0) {
      error = where + " needs an \"inputs\" array with something in it";
      return false;
    }
    std::set<std::string> inputIds;
    for (size_t j = 0; j < inputs.size(); ++j) {
      const json::Value& in = inputs.at(j);
      const std::string at = where + " inputs[" + std::to_string(j) + "]";
      if (!in.isObject()) {
        error = at + " is not an object";
        return false;
      }
      RouterInputConfig input;
      input.id = in["id"].asString();
      if (input.id.empty() || !inputIds.insert(input.id).second) {
        error = at + " needs an \"id\" no other input of this router has";
        return false;
      }
      input.label = in.has("label") ? in["label"].asString() : input.id;
      input.source = in["source"].asString();
      input.output = in["output"].asString();
      input.from = in["from"].asString();

      if (input.source.empty() == input.output.empty()) {
        error = at +
                " needs either \"source\" (an NDI source on the network) or "
                "\"output\" (an ndi node in this config), and not both";
        return false;
      }
      if (!input.from.empty() && input.output.empty()) {
        error = at + " has \"from\" without an \"output\" to route it to";
        return false;
      }
      if (!input.output.empty()) {
        const NodeConfig* out = node(input.output);
        if (!out || out->kind != NodeKind::ndi) {
          error = at + " has an \"output\" that is not an ndi node: \"" +
                  input.output + "\"";
          return false;
        }
      }
      if (!input.from.empty()) {
        const NodeConfig* from = node(input.from);
        if (!from || !canSource(from->kind)) {
          error = at + " has a \"from\" that is not a source node: \"" +
                  input.from + "\"";
          return false;
        }
      }
      r.inputs.push_back(std::move(input));
    }
    if (!r.initial.empty() && !inputIds.count(r.initial)) {
      error = where + " starts on \"" + r.initial +
              "\", which is not one of its inputs";
      return false;
    }
    cfg->routers.push_back(std::move(r));
  }

  // An ndi node is built as one direction only, so one that feeds something
  // can never be the sender a button points at.
  for (const auto& r : cfg->routers) {
    for (const auto& input : r.inputs) {
      if (!input.output.empty() && cfg->usedAsSource(input.output)) {
        error = "router \"" + r.id + "\" uses \"" + input.output +
                "\" as an output, but that node is a receiver";
        return false;
      }
    }
  }
  return true;
}

}  // namespace

bool AppConfig::usedAsSource(const std::string& nodeId) const {
  for (const auto& [sinkId, sourceId] : routes) {
    if (sourceId == nodeId) return true;
  }
  for (const auto& r : routers) {
    for (const auto& input : r.inputs) {
      if (input.from == nodeId) return true;
    }
  }
  return false;
}

bool parseConfig(const std::string& text, AppConfig* out, std::string& error) {
  if (!out) return false;

  std::string parseError;
  auto parsed = json::parse(text, &parseError);
  if (!parsed) {
    error = "config is not valid JSON: " + parseError;
    return false;
  }
  const json::Value& root = *parsed;
  if (!root.isObject()) {
    error = "config root must be an object";
    return false;
  }

  AppConfig cfg;

  if (root.has("rate")) {
    const std::string spelling = root["rate"].asString();
    if (!parseRate(spelling, &cfg.rate)) {
      error = "top-level \"rate\" is unrecognised: \"" + spelling + "\"";
      return false;
    }
  }

  if (root.has("control")) {
    const json::Value& c = root["control"];
    if (!c.isObject()) {
      error = "\"control\" must be an object";
      return false;
    }
    if (c.has("bind")) cfg.controlBind = c["bind"].asString();
    if (c.has("port")) cfg.controlPort = c["port"].asInt(cfg.controlPort);
    if (c.has("token")) cfg.controlToken = c["token"].asString();
    if (cfg.controlPort < 0 || cfg.controlPort > 65535) {
      error = "\"control.port\" is out of range: " +
              std::to_string(cfg.controlPort);
      return false;
    }
  }

  if (!root.has("nodes") || !root["nodes"].isArray()) {
    error = "config needs a \"nodes\" array";
    return false;
  }

  std::set<std::string> ids;
  const json::Value& nodes = root["nodes"];
  for (size_t i = 0; i < nodes.size(); ++i) {
    NodeConfig n;
    if (!parseNode(nodes.at(i), i, &n, error)) return false;
    if (!ids.insert(n.id).second) {
      // Duplicate ids would make the crosspoint ambiguous and the control API
      // address the wrong node, so this is fatal rather than a warning.
      error = "duplicate node id \"" + n.id + "\"";
      return false;
    }
    cfg.nodes.push_back(std::move(n));
  }

  if (root.has("routes")) {
    const json::Value& routes = root["routes"];
    if (!routes.isObject()) {
      error = "\"routes\" must be an object mapping sink id to source id";
      return false;
    }
    for (const auto& [sinkId, sourceValue] : routes.members()) {
      const std::string sourceId = sourceValue.asString();

      auto find = [&cfg](const std::string& id) -> const NodeConfig* {
        for (const auto& n : cfg.nodes) {
          if (n.id == id) return &n;
        }
        return nullptr;
      };

      const NodeConfig* sink = find(sinkId);
      if (!sink) {
        error = "routes names unknown sink \"" + sinkId + "\"";
        return false;
      }
      if (!canSink(sink->kind)) {
        error = "\"" + sinkId + "\" is a " + toString(sink->kind) +
                ", which cannot be a sink";
        return false;
      }
      if (sourceId.empty()) continue;  // explicit "unrouted" is allowed

      const NodeConfig* source = find(sourceId);
      if (!source) {
        error = "routes points \"" + sinkId + "\" at unknown source \"" +
                sourceId + "\"";
        return false;
      }
      if (!canSource(source->kind)) {
        error = "\"" + sourceId + "\" is a " + toString(source->kind) +
                ", which cannot be a source";
        return false;
      }
      cfg.routes[sinkId] = sourceId;
    }
  }

  if (root.has("routers") && !parseRouters(root["routers"], &cfg, error)) {
    return false;
  }

  *out = std::move(cfg);
  return true;
}

bool loadConfigFile(const std::string& path, AppConfig* out,
                    std::string& error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    error = "cannot open config file: " + path;
    return false;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return parseConfig(buffer.str(), out, error);
}

AppConfig selftestConfig() {
  AppConfig cfg;
  cfg.rate = Rate{50, 1};
  cfg.controlPort = 0;  // no control server

  NodeConfig bars;
  bars.id = "bars";
  bars.label = "Colour bars";
  bars.kind = NodeKind::testPattern;
  bars.width = 1280;
  bars.height = 720;
  bars.rate = cfg.rate;
  cfg.nodes.push_back(bars);

  NodeConfig preview;
  preview.id = "preview";
  preview.label = "Preview";
  preview.kind = NodeKind::preview;
  preview.width = 1280;
  preview.height = 720;
  preview.rate = cfg.rate;
  cfg.nodes.push_back(preview);

  cfg.routes["preview"] = "bars";
  return cfg;
}

}  // namespace ferret
