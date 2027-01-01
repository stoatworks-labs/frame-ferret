# Roadmap

Ordered by what unblocks the most, not by what is most interesting.

## Phase 0 — the spine ✅ done

Node model, crosspoint router, exact rational timing, pixel format model,
interface enumeration, CLI.

## Phase 1 — a running application ✅ done

A synthetic route proven through the whole program.

- Pixel conversion between BGRA/RGBA/UYVY/YUY2/v210, verified by pixel readback
- The frame loop: tick from the rational, poll sources, execute the plan
- Config loading, and the factory that builds nodes from it
- A test-pattern source and a preview sink
- The HTTP control API and the crosspoint web page
- `run --config <file>` and a `selftest` that fails on a frozen or black output

416 checks. Measured: 9049 ticks at 49.99 fps, zero late, one action per sink
per tick. Still **no real video** — the only source is synthetic.

## Phase 1b — the first real stream ✅ done

**NDI in and out**, runtime-loaded, verified against oxbow in both directions.
456 checks.

Two things this phase settled, both of which were assumptions in the plan:

- **NDI cannot be bound to an interface.** Its C API has no such parameter, on
  send, receive or discovery. The roadmap said "bound to a chosen interface";
  that is not achievable through the SDK, so the setting now produces a warning
  and binding is the NDI runtime's own `ndi-config.v1.json`. Every other
  transport still gets real interface binding.
- **Audio is plumbed but unproven.** `AudioFrame` crosses the receiver and the
  sender, but nothing has yet carried audio end to end, and the router does not
  route it separately from video. Do not claim NDI audio works.
  Since then (85cdcbf) audio follows the video routes through the crosspoint
  and has crossed NDI between two Frame Ferrets, 287 frames back through
  libndi. Both ends are this codebase, so it still isn't independently
  verified.

Still to do here: a ten-minute soak, and audio actually verified.

## Phase 2 — the rest of the transports

- **OMT ✅ done.** Both directions, verified against oxbow and macOS `dns-sd`.
- **SRT ✅ done**, transport layer first and then the codec layer. `srt_socket.*`
  does caller/listener, real interface binding, latency, passphrase and stream
  id, and is proven over loopback. What was missing was that **SRT carries
  compressed MPEG-TS, not frames**: a source must demux and decode, a sink must
  encode and mux. Until that existed there was deliberately no SRT node.

  Sequenced the same way as 2110, and for the same reason — receiving is far
  more forgiving than sending:
  1. TS demux + H.264 decode, so SRT can be a *source*. "Receive an SRT
     contribution feed and present it as a UVC camera" is the useful case.
  2. H.264 encode + TS mux, so SRT can be a *sink*. Needs rate control,
     keyframe interval and PCR handling to be right.

  **Resolved: ffmpeg runs as a subprocess, not as a library.** The operator
  points at an install they already have (node `"ffmpeg"` setting,
  `$FERRET_FFMPEG`, `$PATH`, then the usual locations). That avoids the ABI
  fragility of mirroring AVCodecContext, keeps ffmpeg's GPL in a separate
  process, and leaves CI with nothing to detect. `core/subprocess.*` and
  `transports/ffmpeg.*` are built and verified on macOS and have run on Windows
  (winlab). A hardware encoder is preferred, but only one that opens a
  one-frame trial encode; a node's `"encoder"` setting overrides the choice.

  **Both directions done and verified.** Receive against `tools/srtsend` (built
  on srt-tokio, an independent SRT stack); send by pulling the stream with
  `srt-live-transmit` and decoding it with ffmpeg — all eight bars within 2
  code values through H.264.

- **DeckLink out ✅ written**, optional behind `-DDECKLINK_SDK_DIR`. Lifted from
  oxbow's Duo 2-verified sequence, prefers v210. Since run on a real Duo 2
  (1e181f4): 1080p50 in v210, 2531 frames with 0 late and 0 dropped by the
  card's own count. The pixels on the wire are still unchecked.
- **Syphon out ✅ done and verified** against Resolume's Syphon 5, from a
  process started afterwards.
- DeckLink capture; Spout out (Windows)

## Phase 3 — capture sources

- Display and region-of-interest capture ✅ done: ScreenCaptureKit on macOS,
  and Desktop Duplication on Windows since v0.4.0
- Window and application capture ✅ done on macOS — **do these before the
  virtual display**, as they may absorb most of what it is wanted for. Not
  written for Windows, where they need Windows.Graphics.Capture
- Syphon / Spout client input
- Cameras and USB capture (`uvc-in`) on macOS: run with a virtual
  camera, not yet with a real device. Then its sound, and Media Foundation on Windows
- A looping video file as a source, with its sound ✅ done on macOS, not yet
  run on Windows or Linux with a real file
- A compressed stream remuxed to SRT without decoding it. The standard NDI SDK
  only hands over decoded pictures, even from an HX camera (compressed
  passthrough is the separately licensed Advanced SDK), so the input would be
  the camera's own RTSP or SRT

## Phase 4 — control

- HTTP control server and the embedded crosspoint page, WebLinked's model ✅ done
- NDI routers and the `/show` page ✅ done, not yet run with a hardware decoder
- OSC, with the padding bug from WebLinked already covered by a test
- The av-launcher tray shell and `launcher.toml` ✅ done, shipped in v0.1.1

## Phase 5 — ST 2110  (video done)

Sequenced by what the platform can actually support — see
[02-st2110.md](02-st2110.md).

1. 2110-30 audio and 2110-40 ancillary, macOS. Low bitrate, tolerant of a
   software-timestamped clock, and useful on their own.
2. 2110-20 **receive**. Far more forgiving than sending: no pacing obligation
   and the media clock arrives on the wire. A Mac that receives 2110-20 and
   presents it as a UVC camera is probably the most useful single thing in this
   application.
3. 2110-20 **send**, wide profile, labelled as such in the UI and the SDP.
4. SDP generation and parsing; NMOS IS-04 / IS-05 if a real plant needs it.

## Phase 6 — the OS extensions

Full detail in [03-os-extensions.md](03-os-extensions.md). There is **no Apple
application to make** — the System Extension capability is a checkbox on an App
ID. The prerequisite is instead a provisioning profile, which the fleet's
release harness has never produced.

1. Windows virtual camera (MFVirtualCamera) — cheapest of the four
2. Provisioning-profile support in `release-lib.sh` — fleet infrastructure, and
   the gate on everything below
3. macOS virtual camera (CMIOExtension)
4. Windows virtual display ✅ **released in v0.4.0**, experimental. Not an IddCx
   driver of our own, which would need Microsoft's attestation signing: the
   node drives VirtualDrivers' signed Virtual Display Driver, which the
   operator installs once. See 03-os-extensions.md
5. macOS virtual display ✅ **released in v0.3.0** — private API, off by default,
   experimental, and only if phase 3 leaves a real gap. Built ahead of the rest
   of this phase: software that only outputs to a display (Resolume's Advanced
   Output) was the gap. See 03-os-extensions.md

## Unresolved, and needing a decision before the installer is designed

The macOS system extension must be activated from an app in `/Applications`.
The fleet's usual trick — unpacking into Application Support on first run, which
is how WebLinked dodges the Gatekeeper nested-helper kill — is incompatible with
that. These two pull in opposite directions and one of them has to give.
