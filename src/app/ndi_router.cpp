#include "app/ndi_router.h"

#include <algorithm>

namespace ferret {

int matchNdiSource(const std::string& wanted,
                   const std::vector<NdiSourceInfo>& found,
                   std::string& error) {
  if (wanted.empty()) {
    error = "no NDI source name given";
    return -1;
  }

  for (size_t i = 0; i < found.size(); ++i) {
    if (found[i].name == wanted) return static_cast<int>(i);
  }

  const std::string streamPart = "(" + wanted + ")";
  auto endsWithStream = [&](const std::string& name) {
    return name.size() >= streamPart.size() &&
           name.compare(name.size() - streamPart.size(), streamPart.size(),
                        streamPart) == 0;
  };
  auto contains = [&](const std::string& name) {
    return name.find(wanted) != std::string::npos;
  };

  for (int pass = 0; pass < 2; ++pass) {
    int at = -1;
    std::string names;
    int count = 0;
    for (size_t i = 0; i < found.size(); ++i) {
      const bool hit =
          pass == 0 ? endsWithStream(found[i].name) : contains(found[i].name);
      if (!hit) continue;
      at = static_cast<int>(i);
      ++count;
      names += (names.empty() ? "" : ", ") + found[i].name;
    }
    if (count == 1) return at;
    if (count > 1) {
      error = "\"" + wanted + "\" matches " + std::to_string(count) +
              " NDI sources (" + names + "), so use the full name";
      return -1;
    }
  }

  error = "no NDI source matching \"" + wanted + "\" is on the network";
  return -1;
}

NdiRouterSet::NdiRouterSet(std::vector<RouterConfig> config,
                           NdiRouterHooks hooks)
    : hooks_(std::move(hooks)) {
  for (auto& c : config) {
    Entry e;
    std::string error;
    e.route = hooks_.makeRoute(c.name, error);
    if (!e.route) {
      e.unavailable =
          error.empty() ? "the NDI router could not be created" : error;
    }
    e.waiting = e.route && !c.initial.empty();
    e.config = std::move(c);
    entries_.push_back(std::move(e));
  }
}

NdiRouterSet::Entry* NdiRouterSet::find(const std::string& id,
                                        std::string& error) {
  for (auto& e : entries_) {
    if (e.config.id != id) continue;
    if (!e.route) {
      error = e.unavailable;
      return nullptr;
    }
    return &e;
  }
  error = "no router with id \"" + id + "\"";
  return nullptr;
}

bool NdiRouterSet::resolve(const RouterInputConfig& input, NdiSourceInfo* out,
                           std::string& error) const {
  std::string wanted = input.source;
  if (!input.output.empty()) {
    wanted = hooks_.senderName(input.output);
    if (wanted.empty()) {
      error = "NDI output \"" + input.output + "\" is not running";
      return false;
    }
  }
  if (!input.from.empty() && !hooks_.hasPicture(input.from)) {
    error = "\"" + input.from + "\" has no picture";
    return false;
  }
  const int at = matchNdiSource(wanted, found_, error);
  if (at < 0) return false;
  *out = found_[static_cast<size_t>(at)];
  return true;
}

bool NdiRouterSet::point(Entry& entry, const NdiSourceInfo& source,
                         std::string& error) {
  // Already there: say nothing to libndi. Repeating a route could make every
  // receiver reconnect, and the operator pressed a lit button.
  if (entry.pointed.name != source.name || entry.pointed.url != source.url) {
    if (!entry.route->point(source)) {
      error = "NDI refused to route to \"" + source.name + "\"";
      return false;
    }
  }
  entry.pointed = source;
  entry.present = true;
  entry.waiting = false;
  return true;
}

bool NdiRouterSet::apply(Entry& entry, const RouterInputConfig& input,
                         std::string& error) {
  NdiSourceInfo target;
  if (!resolve(input, &target, error)) return false;
  // The crosspoint first, so the receivers arrive to the right picture rather
  // than to the previous one.
  if (!input.from.empty() &&
      !hooks_.routeOutput(input.output, input.from, error)) {
    return false;
  }
  if (!point(entry, target, error)) return false;
  entry.selected = input.id;
  return true;
}

void NdiRouterSet::update(const std::vector<NdiSourceInfo>& found) {
  std::lock_guard<std::mutex> lock(mutex_);

  found_.clear();
  for (const auto& s : found) {
    const bool ours = std::any_of(
        entries_.begin(), entries_.end(), [&s](const Entry& e) {
          return e.route && e.route->publishedName() == s.name;
        });
    if (!ours) found_.push_back(s);
  }

  for (auto& e : entries_) {
    if (!e.route) continue;
    std::string ignored;

    if (e.waiting) {
      for (const auto& input : e.config.inputs) {
        if (input.id == e.config.initial) apply(e, input, ignored);
      }
      continue;
    }
    if (e.pointed.name.empty()) continue;

    const auto it = std::find_if(
        found_.begin(), found_.end(),
        [&e](const NdiSourceInfo& s) { return s.name == e.pointed.name; });
    e.present = it != found_.end();
    if (e.present) point(e, *it, ignored);
  }
}

bool NdiRouterSet::select(const std::string& routerId,
                          const std::string& inputId, std::string& error) {
  std::lock_guard<std::mutex> lock(mutex_);
  Entry* e = find(routerId, error);
  if (!e) return false;

  if (inputId.empty()) {
    if (!e->route->clear()) {
      error = "NDI refused to clear the route";
      return false;
    }
    e->pointed = {};
    e->selected.clear();
    e->present = false;
    e->waiting = false;
    return true;
  }

  for (const auto& input : e->config.inputs) {
    if (input.id == inputId) return apply(*e, input, error);
  }
  error = "router \"" + routerId + "\" has no input \"" + inputId + "\"";
  return false;
}

bool NdiRouterSet::selectSource(const std::string& routerId,
                                const std::string& ndiName,
                                std::string& error) {
  std::lock_guard<std::mutex> lock(mutex_);
  Entry* e = find(routerId, error);
  if (!e) return false;
  for (const auto& s : found_) {
    if (s.name != ndiName) continue;
    if (!point(*e, s, error)) return false;
    e->selected.clear();
    return true;
  }
  error = "no NDI source named \"" + ndiName + "\" is on the network";
  return false;
}

bool NdiRouterSet::isActive(const Entry& entry,
                            const RouterInputConfig& input) const {
  if (entry.pointed.name.empty()) return false;
  if (input.output.empty()) return entry.selected == input.id;
  // Asked of the crosspoint rather than remembered: the other page can change
  // it, and a lit button that is not on the screens is worse than none lit.
  return hooks_.senderName(input.output) == entry.pointed.name &&
         (input.from.empty() ? entry.selected == input.id
                             : hooks_.routedFrom(input.output) == input.from);
}

std::vector<NdiRouterSet::Status> NdiRouterSet::status() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<Status> out;
  for (const auto& e : entries_) {
    Status s;
    s.id = e.config.id;
    s.name = e.config.name;
    s.unavailable = e.unavailable;
    if (e.route) {
      s.publishedName = e.route->publishedName();
      s.connections = e.route->connections();
    }
    s.source = e.pointed.name;
    s.present = e.present;
    for (const auto& input : e.config.inputs) {
      InputStatus i;
      i.id = input.id;
      i.label = input.label;
      i.active = isActive(e, input);
      NdiSourceInfo ignored;
      i.ready = resolve(input, &ignored, i.reason);
      if (e.waiting && input.id == e.config.initial) s.waitingFor = i.label;
      s.inputs.push_back(std::move(i));
    }
    out.push_back(std::move(s));
  }
  return out;
}

std::vector<std::string> NdiRouterSet::sources() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::string> out;
  for (const auto& s : found_) out.push_back(s.name);
  std::sort(out.begin(), out.end());
  return out;
}

NdiRouterWatcher::NdiRouterWatcher(NdiRouterSet& routers, Watch watch)
    : thread_([this, &routers, watch = std::move(watch)] {
        while (!stop_.load()) routers.update(watch(250));
      }) {}

NdiRouterWatcher::~NdiRouterWatcher() {
  stop_.store(true);
  if (thread_.joinable()) thread_.join();
}

}  // namespace ferret
