# Frame Ferret — agent onboarding

A software virtual capture card: NDI / OMT / SRT / ST 2110 endpoint in both
directions over a chosen NIC, screen capture in, and a UVC camera, shared GPU
surface, DeckLink output or HTML overlay out. C++20, CMake. Public MIT repo —
"commit" means commit **and** push.

Read [docs/01-architecture.md](docs/01-architecture.md) first. It is short and
it is the whole mental model.

## What is genuinely verified vs assumed

This section is the most important one in the file. Keep it honest, and never
upgrade "compiles" to "works".

**Built, tested and run on this machine** — 1121 checks across 19 binaries (run 2027-01-01; the
interfaces suite's count depends on the machine, 73 here):

- The crosspoint `Router` and its plan-every-sink invariant — 36 checks.
- Exact rational rates, tick deadlines and the drift property — 40 checks,
  including a pin on the specific unsigned-promotion bug that cost oxbow a day.
- The pixel format model, strides and packing-group rounding — 33 checks.
- Pixel conversion between BGRA/RGBA/UYVY/YUY2/v210 — 113 checks, including a
  75% colour-bar round trip verified by pixel readback (within 2 code values),
  an explicit channel-swap check, and legal-black behaviour.
- The `Engine` frame loop — 95 checks, driven through a real running engine
  rather than through `Router::plan()` alone.
- Config parsing and its rejections — 57 checks.
- The ffmpeg subprocess, POSIX and Windows — 46 checks against the test binary
  re-run as its own child: argument quoting, a 6 MB round trip, exit codes,
  stderr, a record that has started being finished, and a later child not
  holding an earlier child's pipes (proven to fail without close-on-exec).
- Choosing an H.264 encoder — 57 checks, against a fake ffmpeg whose
  `h264_nvenc` and `h264_qsv` are listed but fail the way they do on a machine
  with no GPU, and against the real ffmpeg when there is one.
- Interface enumeration and selector resolution — 81 checks (count is
  machine-dependent; the suite walks real interfaces). The `interfaces` command
  has been run and checked against `ifconfig`, including confirming a Wi-Fi
  interface reports unknown link speed rather than a fabricated one.
- **The whole application, end to end.** `frame-ferret run` generates colour
  bars, routes them, converts, and serves a live control page. One 9049-tick
  run gave 4507 frames + 4542 black = 9049 exactly — one action per sink per
  tick — at 49.99 fps with zero late ticks. The crosspoint has been clicked in
  a real browser and the resulting route verified against the REST API.

- **NDI, both directions, verified against a separate codebase.** oxbow
  discovers `MAC (FerretTest)` and decodes all eight bars in the right order;
  Frame Ferret receives oxbow's stream at 59.97 fps as a UYVY copy. Runtime
  loaded, never linked. 40 checks on the ABI and the no-runtime path.

- **OMT, both directions, verified against two things that are not this code.**
  macOS's own `dns-sd` browses `_omt._tcp` and lists `MAC (FerretOMT)`; oxbow
  receives at `omt://127.0.0.1:6400` and decodes all eight bars within 2 code
  values. Receiving is a round trip at 50 fps.
- **SRT's transport layer**, proven by a real loopback listener/caller pair
  carrying bytes. The SRT node built on it is below.

**SRT receive is verified end to end**, against `tools/srtsend` — ~50 lines on
**srt-tokio**, the pure-Rust SRT stack srt-router uses, and a completely
different implementation from the libsrt this binds. 129,156 bytes received
byte-for-byte, decoded through an external ffmpeg, all seven SMPTE bars correct.

Nothing already installed could act as that sender, and the reasons are worth
knowing before trying again: **Homebrew's ffmpeg has no SRT protocol**
(`-protocols` shows only `srtp`); **`srt-file-transmit` speaks SRT's stream
API** and a live-mode receiver correctly rejects it with
"MessageAPI/StreamAPI collision"; **`srt-live-transmit` only bridges UDP↔SRT**
and refuses `file://` at both ends. See `tools/srtsend/README.md`.

**SRT send is verified too**: encoded with `h264_videotoolbox`, muxed to
MPEG-TS, pulled off with `srt-live-transmit` and decoded by ffmpeg — all eight
bars within 2 code values through a lossy H.264 round trip.

**SRT on Windows has run on winlab, both ways** (2026-11-27; in no release
yet). One GPU-less VM, loopback only, ffmpeg n8.1's own libsrt at both ends:
ffmpeg sent a 720p30 counter card into a listener; Frame Ferret decoded it and
sent it on over NDI to `vdbench probe` in a separate process, and over a second
listener encoded with `libx264`, recorded by ffmpeg and judged afterwards with
vdbench's rules. Two 40 s runs. Received: 1201 frames at 30.0 fps each, 1147
and 906 new pictures. Sent: 889 and 886 frames of the card, 839 and 666 new.
Both ways, both runs: counter never backwards, upright, bars within 1 level.
The send link: 9837 packets, 0 lost, 0 retransmitted, 0 dropped. Every repeat
is matched by a skip, so frames arrived but not one per tick; why the second run
had more is not known. The encoder pick skipped `h264_nvenc` ("Cannot load
nvcuda.dll") and `h264_qsv` ("Error creating a MFX session: -9.") and chose
`libx264`. **Never run between two machines, or on a machine with a GPU.**

Note SRT **can** bind to a chosen interface — `srt_bind()` takes a real address
and there is SRTO_BINDTODEVICE — which makes it the first transport here where
the `interface` setting does something. NDI and OMT can only warn.

**DeckLink output has been run on a real Duo 2**: 1920x1080p50 as v210 on
connector 1, with the card's own completion callback reporting **2531 frames,
0 late, 0 dropped** over ~50 seconds. **The pixels on the wire are still
unverified** — that needs an SDI cable looping an output back to an input, and
there was none. Do not upgrade "the card accepted and displayed every frame" to
"the picture is correct".

Two things about the sink worth keeping:
- **It advertises v210 and UYVY only, never BGRA.** The router treats any
  accepted format as a copy, so advertising BGRA means a BGRA source *gets*
  BGRA — and a Duo 2 will not carry 1080p50 as 8-bit BGRA at all, so the whole
  output fails having never tried the format it can do.
- The card enumerates only in the **2-sub-device half-duplex (2dhd)** profile;
  `oxbow/build/dl_profile` shows and sets it. Optional at build time via
`-DDECKLINK_SDK_DIR`; the version guard rejects anything below 11.0 and is
proven to reject the 10.11 copy inside the NDI SDK's examples.

- **Syphon output (macOS), verified against Resolume's Syphon 5** — a
  different implementation from the vendored Syphon 6 sources — from a process
  started *after* Frame Ferret, which is the exact case the main-thread trap
  breaks. Frame received, colours and channel order correct.

- **ST 2110-20, both directions, verified against GStreamer's RFC 4175
  payloader and depayloader** — 1 and 2 code values respectively. 2110-20 is
  RFC 4175 with constraints, so GStreamer is a genuine independent check.
  `st2110_rtp.*` is deliberately socket-free so the packetiser can be tested
  exhaustively; `st2110.cpp` holds the UDP and multicast side.

  It is a **wide-profile sender**, system-clocked, and says so in its SDP
  (`a=TP=2110TPW`). Frames are never marked `ptpLocked`. Do not upgrade that
  claim without hardware transmit pacing and a real PTP servo.

- **Audio routed through the crosspoint**, with a 1 kHz tone in the test
  pattern to drive it. 63 checks on the engine at the time. Verified across NDI as a
  Frame Ferret round trip through libndi — **not** against an independent
  receiver, because oxbow's probe has no audio support at all. Do not claim
  more than that.
- **The vendored `diag` module, wired up and run.** A log at
  `~/Library/Logs/FrameFerret/`, a crash report proven by sending a real SIGSEGV
  to a running engine (15 backtrace frames, the effective config, the log tail),
  and a bundle carrying that crash report — reached from `frame-ferret
  diagnostics` and from three control-API routes. See
  [docs/diagnostics.md](docs/diagnostics.md).

  It was dead code until then: compiled into the binary and called from
  nowhere, `git grep diag::` returning only its own definition. That is worth
  knowing because the fleet's issue-template sync detects the module by reading
  the source, not by asking whether anything calls it — so a vendored-and-
  unreachable module makes the bug form tell reporters to press a button that
  does not exist. **Vendoring a fleet module is half the job; the other half is
  a call site.**

  `setLevel`, `writeReport`, `levelFromString`, `trace` and `debug` are still
  unreached here. WebLinked hangs the first three off control-API routes —
  raising the log level from the page while the fault is happening, rather than
  restarting the show to reproduce it, is the one worth lifting next.

- **Display, window, application and ROI capture (macOS), run on this
  machine.** ScreenCaptureKit. A display gave 175 frames of real content, a
  named window 136 with zero black, and two different regions captured as
  genuinely different pictures — which is the check that proves the crop is
  applied rather than silently ignored.

- **Virtual display (macOS, private API, experimental), run on this machine.**
  Resolume Arena's Advanced Output on the virtual display, routed to an OMT
  sink, read back by an independent receiver decoding a frame counter: 601
  frames in 10 s, counter +600, nothing out of order, bars within 3 levels.
  `docs/03-os-extensions.md` has the run and the NSApplicationLoad trap.
  Also run from the **signed, notarised v0.3.0 release CLI** as downloaded:
  the display came up at 1920x1080 @ 60 Hz and fed OMT, NDI, Syphon and a
  preview for 732 ticks, 2928 frames, 0 black, 1 late, with macOS's own
  `dns-sd` listing the OMT sender.

- **Display capture and the virtual display (Windows, experimental), run on
  winlab** — a GPU-less Windows 11 VM, in the signed-in session, never on real
  hardware. The node drives VirtualDrivers' signed VDD driver (installed by
  `tools/winlab/vdd-install.ps1`, removed by `vdd-remove.ps1`) and captures it
  with Desktop Duplication. 1080p60 to an NDI sender, judged by `vdbench probe`
  in a separate process: 60.1 fps, 26.9 new pictures a second (the VM's
  ceiling: raw duplication gets 29.6), 0 out of order, bars within 1 level. A
  mode VDD lacked was added, VDD reloaded and the renumbered display followed.
  Fractional rates are not possible on VDD. `docs/03-os-extensions.md` has the
  run, the numbers and the traps; `tools/winlab/*.cmd` reproduce it.

- **NDI, OMT and SRT, both directions, between winlab and a Mac over a LAN
  (2026-11-27)**, the v0.5.0 Windows release as downloaded, every leg judged on
  the Mac by code that isn't this: omttest's 1080p60 counter card, oxbow for
  NDI, `srt-live-transmit` and ffmpeg for SRT. OMT round trip 51.2 fps, 0 out
  of order, bars 2.0 (56.0 fps by name, ~9 s to first picture). NDI round trip
  57.2 fps, 0 out of order, bars 16 — oxbow's NDI round trip on the Mac alone
  is 13, so Windows adds ~3. SRT in: NDI copy 30.0 fps, bars 2.0. SRT out
  (`libx264`) recorded on the Mac: 0 out of order, bars 1.0, 12487 packets over
  Wi-Fi, 2 lost and resent. winlab is a Public network and needed a temporary
  inbound rule for the Mac's address, removed after. An earlier OMT run through
  SSH tunnels (2026-11-26) got the same bars at 16.6 fps.

- **The signed macOS builds load NDI and OMT — from v0.3.0's re-sign on.**
  Every earlier signed Mac build, CLI and launcher alike, could not: see the
  library-validation trap below.

- **NDI routers, switched under a live receiver (2027-01-01).** One Mac, NDI
  6.3.2. `tools/ndi_route_probe.c` (real SDK headers, linked to libndi, none of
  this code) held one connection to the virtual source while it moved between a
  sender in another process and this process's own: gaps of 9 to 20 ms at 50
  fps, no black, two runs. Killing the remote sender and starting it again
  brought the picture back with no press, about 3.2 s after the last frame.
  **Never run with a hardware decoder**, and built but not run on Windows.

- **The looping file player (`file`), sound included (2027-01-01).** On one Mac
  with ffmpeg 8.1.2, received by `tools/ndi_av_probe.c` (NDI's own SDK, none of
  this code) from a clip that flashes and beeps together: 50 fps, 60 s, 15
  loops, sound 0.1 s longer than the picture, beep within 0.1 ms of the flash
  throughout and flashes 997.5 to 1002.6 ms apart; 59.94 fps, 40 s, within
  4.4 ms. SMPTE bars within 3 levels from HD tagged 709, HD untagged, HD tagged
  601 and interlaced anamorphic SD. A 7-minute soak (about 105 loops) kept the
  beep within 0.3 ms with memory, open files and process count flat; that run
  had 56 late ticks and one 73 ms gap. Side by side with a plain `test` source
  for 8 minutes it was 3 late ticks against 4, so those were put down to the
  machine, which was busy. Not run: Windows or Linux with a real file, hours on
  end, 4K, HDR (warned about, not converted).
- **Camera input on macOS (`uvc-in`), with one virtual device (2027-01-01).**
  OBS's virtual camera (BGRA, 1080p60, its still placeholder) into a preview
  and an NDI sender: the picture upright and whole, 402 frames in 8 s received
  by `ndi_route_probe`, no gap over 60 ms. With the named device missing it
  sent black with the reason and did not open the laptop's camera.
  **Never run with real hardware**: not an ATEM, not any MJPEG or YCbCr device,
  not an unplug and replug, and colour has not been measured.

**Not written at all.** ST 2110-30 audio and -40 ancillary, DeckLink *capture*,
Spout, the HTML output, both virtual cameras, and window and application
capture on Windows. Do not describe any of it as working. The tray launcher is built: it shipped in v0.1.1 (ba8856f).

**Windows and Linux: built and self-tested by CI**, all three platforms green.
Because the CI `selftest` step drives the whole frame path — generator, router,
conversion, pacing — they have genuinely *run* it, not merely compiled. On Windows, display capture,
the virtual display, OMT and SRT have also run interactively on winlab (above);
nothing else has on either, neither has a GPU path, and no hardware backend
exists on any platform. Treat "the synthetic path runs on all three" as the claim for
everything else.

## Nodes can be added and removed while running

`Engine::addSource/addSink/removeNode` are safe on a running engine. They
**queue**, and `applyPending()` drains the queue at the top of a tick, before
any source is polled — so a tick always sees one consistent set of nodes and
"when does this take effect" has an answer: the next frame, never half-way
through one.

Queued rather than locked on purpose: the frame loop walks those vectors every
tick, and a mutex there would be held across serving every sink.

Two things that follow, both pinned by tests:

- **Removing a source clears every route pointing at it**, so the sinks it fed
  go black *with a reason* on the next tick. A reconfiguration is just another
  way for a source to go away, and the invariant holds across it.
- **Indices are rebuilt for the whole batch, never patched.** Positions shift
  on any insert or erase, so erasing a sink from the middle would otherwise
  send the next sink's frames to the wrong object.

`knows(id)` counts queued nodes, so a caller that adds one and immediately asks
is not told it does not exist.

## The invariant everything rests on

`Router::plan()` returns **exactly one action per sink, every tick**, whatever
the routing, the connection state or the global mute say. Unrouted,
disconnected and muted all produce a `black` action, never an absent one.

A UVC device that stops delivering is dropped by Zoom and does not come back
without the host app restarting; an SDI output that stops has to be re-locked;
a Syphon server that stops disappears from every consumer's menu. Black is
recoverable, silence is not.

Every `black` carries a `reason` string, and it is surfaced verbatim. Do not
add a code path that produces black without one.

## Traps already known, before writing the code

Carried forward from the fleet, because these will be hit again here.

- **Pixel formats travel with frames; do not add a BGRA normalisation step.**
  It is the one architectural difference from oxbow and WebLinked and it exists
  so the 2110 and DeckLink paths keep their 10 bits. See the architecture doc.
- **The RTP marker bit ends a frame.** Get it wrong and every frame arrives one
  frame late — the picture is perfect and the latency is not.
- **RFC 4175 line numbers and pixel offsets are 1-based and in PIXELS**, while
  everything internal is 0-based and in bytes. Both conversions are in
  `st2110_rtp.cpp` and both are covered by round-trip tests at awkward widths.
- **Lost 2110 packets must tear a frame, never discard it.** A receiver that
  drops a whole frame for one missing packet produces a black flash, which is
  far more visible than a torn line.
- **v210 and the 2110-20 pgroup are different 10-bit packings** — 6 px/16 B
  little-endian versus 2 px/5 B big-endian. Confusing them gives correct
  geometry and wrong colour, which survives a long time before anyone notices.
- **Never `period * n` for a deadline.** Test pins this.
- **Cast to signed before multiplying a duration.** oxbow's card emitted valid
  black for 585 years because `uint64_t * nanoseconds` promotes the duration's
  representation to unsigned.
- **`IFM_TYPE` must be checked before `IFM_SUBTYPE`** on macOS — media subtypes
  are numbered per media type, so a Wi-Fi modulation and 10baseT can be the
  same integer. Already handled in `net/interfaces.cpp`; do not simplify it
  away.
- **libomt embeds .NET, which replaces SIGINT/SIGTERM handlers at runtime
  init.** Install signal handlers *after* creating the first OMT sender or
  receiver, or Ctrl-C is swallowed and the process lingers holding port 6400 —
  and the next sender then announces while the zombie owns the port, so
  receivers connect to a source that never sends. .NET takes SIGSEGV and SIGBUS
  too, for its own null checks, so `diag`'s crash handler is installed at
  startup *and* re-installed alongside those two — first one so a crash while
  nodes are being built is still reported, second one because by then it may no
  longer be ours.
- **NDI's `BGRX_BGRA_flipped` receive format is Windows-only.** Elsewhere
  normalise rows at ingest.
- **`Source::takeAudio()` is destructive.** Take it ONCE per source per tick in
  the poll loop and share it with every routed sink — calling it per sink gives
  the audio to whichever sink is served first and silence to the rest, which on
  a two-output show is a fault nobody thinks to look for. Pinned by
  `audioReachesEverySinkOnOneSource`.
- **Audio is not sent on a `black` action, and that is deliberate.** Video going
  quiet is a fault downstream equipment must recover from, which is why black
  frames are still emitted; audio going quiet *is* silence and needs no filler.
- **Screen Recording permission failing is INVISIBLE.** Without it SCStream
  starts successfully and delivers black frames forever — no error, no
  callback, no log line. `ScreenCapture::permitted()` checks up front by asking
  for shareable content, and the node fails to build with the permission named.
  Never remove that check on the grounds that the capture "starts fine".
- **Call `initialiseWindowServer()` (NSApplicationLoad) before CoreGraphics.**
  A plain C++ CLI has no Cocoa init, and *window* capture asserts with
  `CGS_REQUIRE_INIT` while *display* capture works — only the window path
  reaches that code, so this looks like a window-capture bug and is not.
- **Windows display work needs the signed-in session.** Session 0 (ssh, a
  service) has no displays: every display API answers empty and
  DuplicateOutput fails. Run benches through `tools/winlab/s1run.ps1`, which
  wraps a command in an Interactive-logon scheduled task.
- **Map the duplicated frame before ReleaseFrame, and keep `timeBeginPeriod(1)`.**
  With both wrong, the node took 16 new pictures a second on winlab where raw
  duplication took 30 (fixed together, so neither is pinned down alone), and
  without the 1 ms timer every `sleep_until` lands on 15.6 ms steps.
- **VDD renumbers its displays on every reload.** Hold a VDD display by the
  `UIDnnn` connector in its device path, never by `\\.\DISPLAYn`.
- **ScreenCaptureKit sends idle samples with no image** when the screen has not
  changed. Check `SCStreamFrameInfoStatus` for `SCFrameStatusComplete`, or a
  static desktop reads as a live source delivering at full rate.
- **A Syphon server must be created on the main thread**, and **every
  main-thread wait must go through `waitServicingMainLoop`** (app/main_loop.h).
  On a private run loop the server is well-formed, announces itself, and is
  invisible to every consumer — and a plain `sleep_for` on the main thread
  deadlocks the frame thread's `dispatch_sync` on its first Syphon frame.
  `cmdRun` waits correctly; do not "simplify" it back to sleep_for.
- **Two DeckLink SDKs exist on this Mac** — 10.11 inside the NDI SDK's
  examples, 12.2 inside Unreal's BlackmagicMedia — and first-hit order picks
  the wrong one. Below 11.0 there is no `IDeckLinkProfileAttributes`.
- **A Duo 2's sub-device pairs each have their own profile manager**, and a
  pair in `1dfd` leaves its second sub-device refusing both input and output
  while still listing a full set of display modes. Reads as broken hardware.
- **A listed encoder proves nothing.** ffmpeg lists `h264_nvenc` and
  `h264_qsv` on a machine with no GPU behind them (winlab lists both and opens
  neither), so a pick that trusts the listing chooses one that cannot open. `Ffmpeg::pickH264Encoder`
  trial-encodes one black frame with the sink's own arguments to `-f null -`;
  exit 0 is the proof. An explicit `"encoder"` is never fallen back from.
- **`readExactly` finishes a record it has started.** It used to give up at its
  deadline partway through a frame and drop what it had read, which put the
  stream out of step: one rolled picture (256 rows, 655,360 bytes),
  then a silent realignment at the next gap. The deadline is for a record to
  BEGIN; a begun one gets two seconds more. Shared by both platforms, seen only
  on winlab. Pinned by `aRecordThatHasStartedIsFinished`.
- **No child may inherit another child's pipe ends.** A later ffmpeg holding an
  earlier one's stdin write end means the earlier one never sees EOF. Windows
  passes only the child's own three handles (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`);
  POSIX marks every pipe fd `FD_CLOEXEC` under a spawn mutex. Pinned by
  `aLaterChildDoesNotHoldAnEarlierChildsPipes`.
- **On Windows, shut libsrt down before the process exits.** Without
  `srt_cleanup()` (an `atexit` in `srt_socket.cpp`) `test_srt` passed all its
  checks and then died with 0xC0000409 on the way out.
- **Never link NDI at build time.** Runtime-load it. A cross-compiled target
  otherwise ships with NDI silently disabled, which is what happened to
  openstage for every release until someone checked.
- **A signed build needs library validation off to load NDI or OMT.** The
  hardened runtime only maps libraries signed by the process's own team; the
  NDI runtime is Vizrt-signed and libomt is ad hoc, so dlopen fails with
  "mapping process and mapped file (non-platform) have different Team IDs"
  and the node reports the runtime "not installed". Every signed Mac build up
  to v0.3.0 shipped that way while the same binary unsigned loaded both — a
  dev build never shows it. The fleet's post-hoc signer now gives
  `com.apple.security.cs.disable-library-validation` to any executable that
  names libndi or libomt (stoatworks-backend f578f205). Check a release by
  running the DOWNLOADED binary's `sources --protocol omt`, never a local build.
- **NDI's audio FourCC is `FLTp`, with a LOWERCASE p**, despite every document
  writing "FLTP". Assume the obvious spelling and the SDK treats every audio
  frame as an unknown format: video works perfectly and audio silently never
  arrives. Pinned in `tests/test_ndi_abi.cpp`.
- **Mirror every SDK constant from a probe, never from memory or from reading.**
  `tools/{ndi,omt,srt}_abi.c` compile against the real headers and print sizes,
  offsets and enum values. All three have already caught something: NDI's audio
  struct is 64 bytes not 56, NDI's audio FourCC is `FLTp` not `FLTP`, and
  libsrt's SRTO_SNDTIMEO/SRTO_RCVTIMEO are 13/14 not the 38/37 written from
  memory — while SRTO_STREAMID has no explicit value in the header at all, so
  no amount of reading finds it. A wrong option number does not fail; it sets a
  different option.
- **`convert()` normalises quantisation RANGE, and its `outRange` must be
  applied to the frame.** An RGB source becomes narrow YCbCr, because every
  transport here carries narrow by convention; an RGB destination is full. Drop
  the relabelling and the receiver expands the range a second time — green came
  back at 240 instead of 191 over SRT, with hues and bar order perfect.
- **rawvideo has no colorimetry and ffmpeg guesses BT.601 below 720 lines.**
  Always tag `-colorspace`/`-color_primaries`/`-color_trc`/`-color_range` on
  BOTH the input and the output. Untagged 709 data at 640x360 encodes as 601:
  white and black stay exact while every saturated colour skews.
- **Conversion is on the critical path and must stay integer.** It was `double`
  with `std::lround` per component and cost 29.7 ms for a 1280x720 UYVY->BGRA
  frame — a 33.6 fps ceiling that showed up as an OMT receiver at 19 fps. Now
  fixed-point, 9.3 ms. Do not "simplify" it back to floating point.
- **Do not allocate per frame.** `PreviewSink` allocated 3.7 MB twice per frame
  and that cost more than the conversion did. Both the engine and the preview
  hold reusable scratch buffers; keep it that way.
- **NDI has no interface binding of any kind.** Not on send, receive or
  discovery — `grep -i interface` across the whole SDK header set returns
  nothing. `"interface"` on an NDI node therefore produces a *warning*, not a
  silent no-op; binding is done through the NDI runtime's own
  `ndi-config.v1.json`. `warnings` exists in the factory precisely for this.
- **Never gate `poll()` on `connected()` in the engine.** A network receiver
  only becomes connected as a *result* of being polled, so gating deadlocks it:
  never polls, never connects, never polls. Invisible to synthetic sources,
  which report connected from construction. Pinned by
  `aSourceThatConnectsOnlyWhenPolledStillWorks`.
- **`NDIlib_find_wait_for_sources` returns at the FIRST change, not after its
  timeout**, and the first change is this machine's own senders. One wait then
  a pick misses every source on another machine whenever a local one exists —
  3 runs in 5 on winlab (its own NDI output was the local one), every run on a
  Mac with NDI Tools' AV Output up. `waitForDiscovery` (core/discovery.h)
  listens until the source appears or the window closes; pinned by
  test_discovery. libomt's discovery has the same shape.
- **A killed NDI sender's name outlives it on the Mac for up to 75 minutes.**
  `taskkill /f` sends no mDNS goodbye, mDNSResponder keeps the PTR (TTL 4500 s),
  and libndi lists one name per ip:port, so the NEXT sender on that port shows
  under the dead one's name. `dns-sd -B _ndi._tcp` shows the truth.
- **Never loop a file with ffmpeg's `-stream_loop` in two processes.** Sound
  and picture are rarely the same length, so each loop adds the difference.
  `sources/video_file.cpp` runs one pair of processes per pass, counts the
  sound out by the frame, and starts the next pair while the last is playing.
- **swscale takes untagged YCbCr for BT.601 at any size**, and plenty of HD
  exports are untagged. The file player asks ffmpeg what the file says and
  passes `in_color_matrix` itself when it says nothing.
- **An NDI router is not a sink and is not on the crosspoint.** No frame passes
  through it: libndi redirects the receivers. It sits beside the engine in
  `app/ndi_router`, and its rule is that a press which cannot work changes
  nothing, so the screens keep the picture they have.
- **A camera request is judged by the app that started the engine.** Under a
  process with no camera usage string or entitlement, macOS answers at once,
  shows nobody a prompt and leaves the status undecided. It is not a denial
  and not an unanswered prompt, and `CameraInput::requestPermission` says so.
  The signed engine is a loose binary inside the launcher, and the fleet signer
  gives those the library-validation exception only, not the camera
  entitlement, so **a signed release cannot be assumed to open a camera**.
- **Inside a `Source`, `id` is the method, not the Objective-C type.** `(id)x`
  in a class body fails with "expected ']'".
- **A transport node's direction comes from the routes, not its kind.** `ndi`
  can be either, so the control API asks the engine which it was actually built
  as; inferring from the kind renders an NDI receiver as a sink too.

## Where the reusable code already is

| Need | Best existing implementation |
|---|---|
| NDI send + receive + discovery | `srt-router/crates/ndi-io/src/sys.rs` — the fullest in the fleet |
| NDI / OMT C++ runtime loading | `oxbow/src/io/ndi.cpp`, `omt.cpp` |
| Syphon server | `oxbow/src/io/syphon.mm` + its vendored subset |
| Spout server | `oxbow/src/io/spout.cpp` |
| DeckLink output, verified on a Duo 2 | `oxbow/src/io/decklink.cpp` |
| DeckLink capture | `weblinked/tools/dl_scan.mm` |
| HTTP control server + embedded page | `oxbow/src/control/` (already lifted) |
| SRT | `srt-router` |
| Tray launcher | `av-launcher`, driven by one `launcher.toml` |

## Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug && cmake --build build -j8
cd build && ctest --output-on-failure
```

Anything decision-shaped goes in `ferret_core`, which has no I/O and no SDK
dependency, because that is the part a cheap test can reach. WebLinked shipped
an OSC bug that dropped a quarter of all messages precisely because the decoder
sat in a target no test could link against.

## Notes

`docs/NOTES.md` carries this repo's working notes — current status, decisions
already made, and the traps that have actually bitten. Read it before changing
anything non-obvious. Cross-cutting fleet knowledge lives in
[fleet-notes](https://github.com/stoatworks-labs/fleet-notes).
