#pragma once

namespace ferret {

/// The show page, served at "/show": one big button per router input.
///
/// Meant for a phone or a tablet in somebody's hand in the dark, so it has
/// nothing on it that is not needed mid-show. Same rules as web_assets.h, and
/// guarded by the same test.
///
/// A button is lit only when the server says the input is on air, never
/// because it was pressed: a refused press must not look like one that worked.
inline constexpr const char* kShowPageHtml = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Frame Ferret show</title>
<style>
  :root {
    --bg: #14161a; --panel: #1c1f26; --line: #2a2f3a; --ink: #e6e9ef;
    --dim: #8b93a4; --accent: #c9a227; --live: #3fb950; --bad: #f85149;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0; padding: 16px; background: var(--bg); color: var(--ink);
    font: 16px/1.4 ui-sans-serif, -apple-system, "Segoe UI", sans-serif;
  }
  #banner {
    display: none; margin-bottom: 16px; padding: 12px 16px;
    border: 1px solid var(--bad); border-radius: 10px; color: var(--bad);
  }
  #banner.on { display: block; }
  section { margin: 0 auto 28px; max-width: 1100px; }
  h1 { font-size: 20px; margin: 0; }
  .line { color: var(--dim); margin: 2px 0 12px; min-height: 22px; }
  .line.bad { color: var(--bad); }
  .buttons {
    display: grid; gap: 12px;
    grid-template-columns: repeat(auto-fit, minmax(150px, 1fr));
  }
  button {
    font: inherit; color: var(--ink); background: var(--panel);
    border: 2px solid var(--line); border-radius: 12px; cursor: pointer;
    touch-action: manipulation;
  }
  .buttons button {
    min-height: 110px; padding: 12px; font-size: 20px; font-weight: 600;
    overflow-wrap: anywhere;
  }
  .buttons button small {
    display: block; margin-top: 4px; font-size: 13px; font-weight: 400;
    color: var(--dim);
  }
  .buttons button.on { background: #1d3524; border-color: var(--live); }
  .buttons button.on small { color: var(--live); }
  .buttons button.off { border-style: dashed; color: var(--dim); }
  .buttons button:active, .buttons button.busy { border-color: var(--accent); }
  details { margin-top: 12px; color: var(--dim); }
  summary { cursor: pointer; padding: 8px 0; }
  details button {
    display: block; width: 100%; margin-top: 6px; padding: 12px;
    text-align: left; border-width: 1px; overflow-wrap: anywhere;
  }
</style>
</head>
<body>
<div id="banner" role="alert"></div>
<div id="routers"></div>

<script>
"use strict";

var token = new URLSearchParams(location.search).get("token");
var drawn = "";
var refusedUntil = 0;

function h(text) {
  return String(text == null ? "" : text).replace(/[&<>"]/g, function (c) {
    return { "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c];
  });
}

function call(path, body) {
  var options = { headers: {} };
  if (token) options.headers.Authorization = "Bearer " + token;
  if (body) {
    options.method = "POST";
    options.headers["Content-Type"] = "application/json";
    options.body = JSON.stringify(body);
  }
  return fetch(path, options);
}

function banner(text) {
  var el = document.getElementById("banner");
  el.textContent = text;
  el.className = text ? "on" : "";
}

function lineFor(r) {
  if (!r.available) return [r.unavailable, true];
  if (r.waitingFor) return ["Waiting for " + r.waitingFor, true];
  if (!r.source) return ["Nothing on the screens", false];
  if (!r.present) return [r.source + " has gone from the network", true];
  return [
    r.source + ", " + r.connections +
      (r.connections === 1 ? " receiver" : " receivers"),
    false
  ];
}

function draw(state) {
  var html = state.routers.map(function (r) {
    var line = lineFor(r);
    var out = "<section><h1>" + h(r.name) + '</h1><p class="line' +
      (line[1] ? " bad" : "") + '">' + h(line[0]) + '</p><div class="buttons">';
    r.inputs.forEach(function (i) {
      var cls = i.active ? "on" : i.ready ? "" : "off";
      // "On screens" is a claim about the far end, so it needs a receiver.
      var note = !i.ready ? (i.active ? "Selected, no signal" : "Not available")
        : !i.active ? "" : r.connections ? "On screens" : "Selected";
      out += '<button class="' + cls + '" aria-pressed="' + i.active +
        '" title="' + h(i.reason) + '" data-router="' + h(r.id) +
        '" data-input="' + h(i.id) + '">' + h(i.label) +
        "<small>" + note + "</small></button>";
    });
    out += '</div><details data-key="' + h(r.id) +
      '"><summary>Other NDI sources</summary>';
    state.sources.forEach(function (s) {
      out += '<button data-router="' + h(r.id) + '" data-source="' + h(s) +
        '">' + h(s) + "</button>";
    });
    return out + '<button data-router="' + h(r.id) +
      '" data-input="">Nothing (disconnect the screens)</button>' +
      "</details></section>";
  }).join("");
  if (state.routers.length === 0) {
    html = "<section><h1>No routers</h1><p class=\"line\">" +
      "Add a \"routers\" section to the config file.</p></section>";
  }

  // Redrawn only when something changed, so a refresh landing mid-press does
  // not swallow the press or close an open list.
  if (html === drawn) return;
  drawn = html;
  var open = {};
  document.querySelectorAll("details[open]").forEach(function (d) {
    open[d.getAttribute("data-key")] = true;
  });
  document.getElementById("routers").innerHTML = html;
  document.querySelectorAll("details").forEach(function (d) {
    d.open = !!open[d.getAttribute("data-key")];
  });
}

function refresh() {
  return call("/api/routers")
    .then(function (r) {
      if (!r.ok) throw new Error("status " + r.status);
      return r.json();
    })
    .then(function (state) {
      draw(state);
      if (Date.now() > refusedUntil) banner("");
    })
    .catch(function () {
      refusedUntil = 0;
      banner("Lost contact with Frame Ferret. The buttons may not work.");
    });
}

document.getElementById("routers").addEventListener("click", function (event) {
  var button = event.target.closest("button");
  if (!button) return;
  var body = { router: button.getAttribute("data-router") };
  if (button.hasAttribute("data-source")) {
    body.source = button.getAttribute("data-source");
  } else {
    body.input = button.getAttribute("data-input");
  }
  button.classList.add("busy");
  call("/api/router", body)
    .then(function (r) {
      return r.json().then(function (reply) {
        if (r.ok) {
          refusedUntil = 0;
          banner("");
        } else {
          refusedUntil = Date.now() + 6000;
          banner("Not switched: " + (reply.error || "refused"));
        }
      });
    })
    .catch(function () {})
    .then(function () {
      button.classList.remove("busy");
      return refresh();
    });
});

refresh();
setInterval(refresh, 500);
</script>
</body>
</html>
)HTML";

}  // namespace ferret
