#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ferret {

/// One thing a router can be pointed at: a button on the show page.
///
/// Either `source` or `output` is set, never both:
///
///  - `source` is an NDI source somewhere on the network, a camera say. Its
///    receivers connect to it directly and nothing passes through this machine.
///  - `output` is the id of one of this config's own `ndi` nodes, sending from
///    here. With `from` set as well, choosing the input first routes that node
///    from `from` on the crosspoint, so several buttons can share one NDI
///    sender and swapping between them never makes a receiver reconnect.
struct RouterInputConfig {
  std::string id;
  std::string label;
  std::string source;
  std::string output;
  std::string from;
};

/// A virtual NDI source. Receivers are set to `name` once; choosing an input
/// redirects every one of them. No frames are decoded, encoded or relayed.
struct RouterConfig {
  std::string id;
  std::string name;     ///< the NDI name to publish
  std::string initial;  ///< input id to start on; empty starts on nothing
  std::vector<RouterInputConfig> inputs;
};

struct NdiSourceInfo {
  std::string name;  ///< full, "MACHINE (Source)"
  std::string url;
};

/// Finds `wanted` among `found`. Returns its index, or -1 with `error` set.
///
/// A full name wins, then an exact "(Source)" part, then a substring. Anything
/// short of a full name must be UNIQUE: two rooms with identical cameras is
/// the normal case here, and picking the first would put the wrong room on
/// screen half the time.
int matchNdiSource(const std::string& wanted,
                   const std::vector<NdiSourceInfo>& found,
                   std::string& error);

/// The published virtual source, behind an interface so the decisions in
/// NdiRouterSet are testable with no NDI runtime.
class NdiRoute {
 public:
  virtual ~NdiRoute() = default;
  virtual bool point(const NdiSourceInfo& source) = 0;
  virtual bool clear() = 0;
  virtual int connections() = 0;
  /// "MACHINE (name)", as receivers see it.
  virtual std::string publishedName() const = 0;
};

/// Everything the routers need from the rest of the program.
struct NdiRouterHooks {
  std::function<std::unique_ptr<NdiRoute>(const std::string& name,
                                          std::string& error)>
      makeRoute;
  /// Crosspoint: route `output` from `from`.
  std::function<bool(const std::string& output, const std::string& from,
                     std::string& error)>
      routeOutput;
  std::function<std::string(const std::string& output)> routedFrom;
  /// Whether a node of this config has a live picture right now.
  std::function<bool(const std::string& nodeId)> hasPicture;
  /// Full NDI name an `ndi` node is sending as; empty if it is not running.
  std::function<std::string(const std::string& nodeId)> senderName;
};

/// The routers, and every decision about them.
///
/// Two rules shape it:
///
///  - **A press that cannot work changes nothing.** If the camera is not on
///    the network the press is refused with the reason and the screens keep
///    the picture they have. Only the configured `initial` waits, because at
///    start-up there is no picture to protect.
///  - **A source that goes away stays selected.** When it comes back, possibly
///    at a new address, the router is re-pointed without anyone pressing
///    anything.
class NdiRouterSet {
 public:
  NdiRouterSet(std::vector<RouterConfig> config, NdiRouterHooks hooks);

  /// The sources visible now. Applies a waiting `initial`, and follows a
  /// source whose address changed.
  void update(const std::vector<NdiSourceInfo>& found);

  /// Chooses an input by id; an empty id points the router at nothing.
  bool select(const std::string& routerId, const std::string& inputId,
              std::string& error);

  /// Points a router at any source on the network by full name, with or
  /// without a button for it.
  bool selectSource(const std::string& routerId, const std::string& ndiName,
                    std::string& error);

  struct InputStatus {
    std::string id, label;
    bool ready = false;
    bool active = false;
    std::string reason;  ///< why it is not ready
  };
  struct Status {
    std::string id, name, publishedName;
    std::string unavailable;  ///< non-empty: this router could not be made
    std::string source;       ///< full NDI name in use; empty for nothing
    bool present = false;     ///< `source` is visible on the network
    std::string waitingFor;   ///< label of an `initial` not seen yet
    int connections = 0;
    std::vector<InputStatus> inputs;
  };
  std::vector<Status> status() const;

  /// Sources a router may be pointed at: everything found except the routers
  /// themselves, because one pointed at itself is a loop with no picture.
  std::vector<std::string> sources() const;

 private:
  struct Entry {
    RouterConfig config;
    std::unique_ptr<NdiRoute> route;
    std::string unavailable;
    std::string selected;  ///< input id last chosen; empty for a bare source
    NdiSourceInfo pointed;
    bool present = false;
    bool waiting = false;
  };

  Entry* find(const std::string& id, std::string& error);
  bool resolve(const RouterInputConfig& input, NdiSourceInfo* out,
               std::string& error) const;
  bool apply(Entry& entry, const RouterInputConfig& input, std::string& error);
  bool point(Entry& entry, const NdiSourceInfo& source, std::string& error);
  bool isActive(const Entry& entry, const RouterInputConfig& input) const;

  NdiRouterHooks hooks_;
  mutable std::mutex mutex_;
  std::vector<Entry> entries_;
  std::vector<NdiSourceInfo> found_;
};

/// Watches the network for NDI sources and keeps a NdiRouterSet up to date.
/// `watch(ms)` blocks for up to `ms` and returns what is visible.
class NdiRouterWatcher {
 public:
  using Watch = std::function<std::vector<NdiSourceInfo>(unsigned ms)>;
  NdiRouterWatcher(NdiRouterSet& routers, Watch watch);
  ~NdiRouterWatcher();

 private:
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

}  // namespace ferret
