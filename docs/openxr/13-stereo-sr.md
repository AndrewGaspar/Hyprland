# `stereo:sr` — glasses-free 3D on a LeiaSR panel (Samsung Odyssey 3D G90XF)

Status: **design (Phase A) + standalone helper (Phase B)**. Compositor integration (Phase C) has not
started. Background research, the Windows stack, the EULA position and the hardware facts are in
`~/.cache/hypxrland-logs/odyssey3d/research.md`; this page is the engineering contract.

The G90XF is a 27" 3840x2160 LCD with a switchable, eye-tracked lenticular lens. The panel stays
3840x2160 in 3D mode: it is not an 8K panel and there is no "3D mode" in EDID. 3D comes from
**weaving**: every subpixel is assigned to the left or the right eye according to where the tracked
eyes are, and the lens then steers each subpixel to its eye. Weaving is per-unit calibrated and only
Leia's closed runtime has the calibration (the lens board authenticates the host; see research §9),
so HypXRland drives the panel through Leia's official **LeiaSR Runtime** (v1.39.2 Linux, user-
installed, EULA accepted by the user) and its Apache-2.0 C API, and never through anything else.

## 1. Goals and non-goals

Goals:

1. `monitor = DP-4, 3840x2160@60, …, stereo:sr` (Lua `stereo = "sr"`) turns an SR panel into a
   stereo output that shows everything the existing stereo pipeline already produces — windows
   tagged `stereo sbs|hsbs` (mpv via `contrib/mpv-hypxr-stereo.lua`, game mods that output classic
   SBS, `xdg-toplevel-tag` declarations) and, optionally, depth tiers — **in glasses-free 3D**.
2. Content is unchanged: a game that outputs half- or full-width SBS works exactly as it does on the
   XREAL. Nothing is SR-aware. No look-around parallax (the views are fixed SBS pairs; eye tracking
   only steers the weave).
3. The 2D desktop on that monitor is an ordinary full-resolution 4K desktop (scale 1.5 today). When no
   stereo content is visible the lens is off and the output is **byte-identical to a plain monitor**:
   no weave, no extra GPU pass, direct scanout and HW cursor rules as usual.
4. The compositor process never loads closed code. All Leia libraries live in a separate helper,
   `hypxr-srweave`, that the compositor spawns.
5. Robust degradation: helper missing, crashed, slow, or the display not valid → plain 2D, lens off,
   one clear log line, optional notification, respawn with backoff.
6. The NVIDIA dGPU is never woken by the SR path (its runtime resume drops the XREAL; see
   memory `stereo-output`, 2026-12-23).

Non-goals (v1):

- Head-coupled parallax / Kooima projection from tracked eyes (a later "XR on the panel" phase; the
  helper can publish predicted eyes then).
- Leia's 2D compose layer (`srWeaverSetComposeInputsVulkan`). v1 puts 2D content into both views
  (identical pixels = zero disparity), which is correct but not lens-filtered; see §10 Q3.
- HDR / 10-bit weaving (the weaver supports PQ via `srWeaverSetColorEncoding`, untested here).
- Rotated SR panels, fractional-scale-free requirements (the weave is in device pixels; logical
  scale never reaches the helper), more than one SR panel.
- An OpenXR runtime on the panel (DisplayXR exists for that; research §2.2).

## 2. Geometry: why the SR monitor is NOT an `sbs` monitor

`stereo:sbs` (05-configuration §8.5) treats the mode as a **pack of two panes**: a 3840x1080 XREAL
mode becomes one 1920x1080 logical monitor, and the pack is the scanout. That is right for a display
that physically splits the frame. It is wrong for the SR panel:

- the SR panel shows **each eye's view across the whole panel**; there is no left half;
- a half-width pane (1920x2160 rendered, shown 3840 wide) is a 2:1 anamorphic desktop, and switching
  between it and the full desktop when the lens toggles would relayout every window.

So `stereo:sr` has **mono geometry and a stereo render**:

| | `stereo:off` | `stereo:sbs` | `stereo:sr` |
|---|---|---|---|
| scanout mode | rule | rule (= 2 panes) | rule, MUST be the panel's native mode |
| logical monitor (`m_transformedSize`) | mode | mode / {2,1} | **mode** |
| panes rendered while stereo content is visible | 1 | 2 at pane size | 2 at **full** mode size |
| where the panes go | scanout | packed into the scanout | packed into a 2W×H **weave input** dmabuf |
| what is scanned out | composite | pack | **woven** 3840x2160 buffer from the helper |
| while nothing stereo is visible | — | pack of 2 identical panes | **bypass: exactly `stereo:off`** |

In `StereoPacking.hpp` terms this is a third kind of pack next to the physical one (rule mode = pack)
and the virtual XR one (rule mode = pane, headless mode doubled): an **offscreen** pack. The pane is
the mode (`paneSize == m_pixelSize`, divisor {1,1} for geometry), the pack layout is {2,1}
(`paneDestBox` into a buffer that is `2·W × H`), and the scanout never sees the pack. Every existing
invariant (one logical monitor, damage in pane coordinates, cursor/input in pane space, the per-pane
scene rebuild, the stereo-content crop, depth disparity) holds unchanged because the pane *is* the
monitor.

### 2.1 View size: full-resolution views (7680x2160 weave input)

The helper accepts any SBS input size; the compositor picks. **Default: each eye at full mode size,
input = 7680x2160.** Reasons:

1. The compositor has already rendered both panes at full size (a mono 4K desktop must be full size,
   and the pane loop renders panes at monitor size). Packing them at full size costs the same two
   blits as packing them at half size; downsampling would add a resample the weaver then resamples
   again.
2. The weaver samples each eye's view at its own subpixel positions; full-resolution views are the
   only input with no pre-filter between the compositor and that sampling. Fine 2D content (text,
   UI) in a view loses least.
3. Game hSBS content (each eye 1920 wide) is already stretched to full pane width by the existing
   stereo crop, so nothing is lost for it either way.

The SDK's `srDisplayGetRecommendedViewScale` is 0.5×0.5 (1920x1080 per view). That is advice for an
application that *renders a 3D scene* and wants to save fill rate — a per-eye view on a two-view
lenticular resolves roughly half the panel in each axis. It saves nothing here, where the views
exist anyway. The cost of the full-size input is memory and helper bandwidth: 66 MB per input slot
(7680·2160·4), about 0.5 ms of read bandwidth per weave on the iGPU. §9 records the measured weave
time for 7680x2160 vs 3840x2160 vs 3840x1080 inputs; `stereo_sr:view_scale` (§8) can halve it if a
measurement ever says it matters.

## 3. Components and data flow

```
 HypXRland (GLES, AMD iGPU card2/renderD129)                 hypxr-srweave (Vulkan, same GPU)
 ───────────────────────────────────────────                 ────────────────────────────────
 monitor DP-4 stereo:sr
  lens gate (§6) ──SET_LENS──────────────────────────────▶  SrLens enable/disable
  [bypass]  render 1 composite → scanout (stock path)
  [weaving] render pane L, pane R (existing pane loop)
            pack → input slot k (GBM dmabuf 7680x2160)
            EGL native fence ──WEAVE{k→j, target, origin}──▶ import sync_file → wait semaphore
                                + acquire sync_file           acquire FOREIGN→gfx barriers
                                                              srWeaverSet{Input,Output,Viewport…}
                                                              srWeaverSetTargetTime / SetLatency
                                                              srWeaverWeave → vkQueueSubmit
                                                              srWeaverWeaveSubmittedVulkan
            ◀─────────────WEAVE_DONE{j} + release sync_file── export semaphore as sync_file
            present woven slot j (§5)
 helper supervisor: spawn, socket, pidfd, backoff (§7)        LeiaSR runtime (closed, EULA):
                                                              SRService, SREyeTracker, weaver libs
```

- The compositor allocates **every** buffer (GBM on its own DRM device) and the helper imports them.
  The compositor owns the DRM device and knows the scanout constraints; the helper never opens a
  card node, never needs DRM master, and never allocates shared memory the compositor must trust.
- Input ring: 3 slots (one being rendered, one being woven, one spare). Output ring: 3 slots (one
  being woven, one on screen, one queued).
- Everything on the compositor side runs on the main thread; socket I/O is non-blocking and driven by
  the event loop (`doOnReadable`). No SR or Vulkan call ever happens in the compositor.

## 4. IPC protocol (`hypxr-srweave` v1)

Transport: an `AF_UNIX`, `SOCK_SEQPACKET` socketpair. The compositor creates it, keeps one end and
passes the other to the helper as an inherited fd (`--fd N`). `SEQPACKET` preserves message
boundaries, so a message and the fds attached to it (`SCM_RIGHTS`) always arrive together, and an
EOF is a clean "the peer is gone". The helper also accepts `--socket PATH` (connect) for development.

Framing: one message per packet, ≤ 4096 bytes, ≤ 4 fds. A 16-byte header

| field | type | meaning |
|---|---|---|
| magic | u32 | `0x52535848` (`"HXSR"` little-endian) |
| version | u16 | protocol major, 1 |
| type | u16 | message type |
| size | u32 | payload bytes after the header (= packet length − 16) |
| seq | u32 | sender's sequence number (diagnostics only) |

then a payload serialized field by field, little-endian, no padding (never a `memcpy` of a struct;
the code is `src/output/srweave/SrWeaveProtocol.{hpp,cpp}`, shared verbatim by both processes and
unit-tested in `tests/output/SrWeaveProtocol.cpp`). Strings are u16 length + bytes, capped at 256.

Compatibility rules: a major version mismatch is refused (the helper sends `STATUS{FAILED,
VERSION_MISMATCH}` and closes). Within a major version a payload may grow at the end: decoders read
the fields they know and ignore trailing bytes; a payload *shorter* than the fields the decoder knows
is an error. Unknown message types are skipped (their fds closed). Every fd a message carries is
declared by a flag or a count in that message; an fd count that does not match is a protocol error
and every received fd is closed (`MSG_CMSG_CLOEXEC` is always set, `MSG_CTRUNC` is an error).

Messages (C = compositor/client, H = helper):

| type | dir | payload | fds |
|---|---|---|---|
| 1 `HELLO` | C→H | protoMin u16, protoMax u16, flags u32, clientName str | 0 |
| 2 `STATUS` | H→C | protocol u16, state u16 (`STARTING`, `WAITING_FOR_DISPLAY`, `READY`, `FAILED`), reason u16, caps u32, panelW/H i32, location l/t/r/b i32, recTexW/H i32, viewScaleX/Y f32, displayId u64, productCode str, connector str, renderMajor/Minor u32, deviceUuid 16 B, lens u16 (`UNKNOWN`, `OFF`, `ON`), tracking u16, runtimeVersion str, message str | 0 |
| 3 `FORMATS` | H→C | role u16 (`INPUT`, `OUTPUT`, `LAYER`), fourcc u32, count u16, modifiers u64[count] (≤ 64) | 0 |
| 4 `IMPORT_BUFFER` | C→H | bufferId u32, role u16, width/height u32, fourcc u32, modifier u64, planes u16, {offset u32, stride u32}[planes] (≤ 4) | `planes` dmabuf fds |
| 5 `IMPORT_RESULT` | H→C | bufferId u32, status i32, message str | 0 |
| 6 `RELEASE_BUFFER` | C→H | bufferId u32 | 0 |
| 7 `WEAVE` | C→H | frameId u64, inputId u32, outputId u32, layerId u32 (0 = none), flags u32 (`HAS_ACQUIRE_FENCE`, `LAYER_UNCHANGED`), originX/Y i32, targetPresentNs u64 (`CLOCK_MONOTONIC`, 0 = none) | acquire sync_file iff `HAS_ACQUIRE_FENCE` |
| 8 `WEAVE_DONE` | H→C | frameId u64, outputId u32, status i32, flags u32 (`HAS_RELEASE_FENCE`, `WOVEN`), cpuUs u32, horizonUs u32, tracking u16 | release sync_file iff `HAS_RELEASE_FENCE` |
| 9 `SET_LENS` | C→H | want u16 (`OFF`, `ON`) | 0 |
| 10 `SET_PARAMS` | C→H | mask u32, contrast f32, actMode u32, phaseAdjust f32, simulated viewer: enabled u16 + left/right xyz f32 | 0 |
| 11 `SHUTDOWN` | C→H | — | 0 |

Session: `HELLO` → `STATUS` (repeated whenever state, lens or tracking changes) → one `FORMATS` per
supported (role, fourcc) once `READY` → `IMPORT_BUFFER`/`IMPORT_RESULT` for the rings → steady-state
`WEAVE`/`WEAVE_DONE` → `SHUTDOWN` or EOF. `caps` bits: `EXTERNAL_ROUTING`, `TARGET_TIME`,
`LATE_LATCH`, `COMPOSE`, `SYNC_FD_IMPORT`, `SYNC_FD_EXPORT`, `SIMULATED_VIEWER`, `LENS` (lens control
allowed by the command line — the compositor passes `--allow-lens`, the self-test does not).

The compositor never waits for a reply on the main thread. Each request it sends is bounded by the
rings (at most one outstanding `WEAVE` per output slot); replies are handled when the socket becomes
readable. The helper may block (it is single-purpose and single-threaded), but answers every `WEAVE`
with exactly one `WEAVE_DONE`, an error status included.

## 5. Buffers, formats, synchronization, presentation

### 5.1 Formats and modifiers

| buffer | DRM fourcc | VkFormat | usage |
|---|---|---|---|
| weave input (SBS pack) | `ABGR8888` | `R8G8B8A8_UNORM` | GL renders (compositor), Vulkan samples (helper) |
| weave output | `XRGB8888` (`ARGB8888`) | `B8G8R8A8_UNORM` | Vulkan color attachment (helper), GL samples / KMS scans out (compositor) |
| 2D layer (future) | `ABGR8888` | `R8G8B8A8_UNORM` | premultiplied, sRGB-encoded |

The input format is the one Leia's own example weaves (R8G8B8A8_UNORM view of sRGB-encoded bytes);
the weaver then derives sRGB read=1/write=1 (weave in linear light) from the UNORM formats, which is
what the compositor's 8-bit SDR output needs. Modifiers are negotiated, not assumed: the helper
reports, per role and fourcc, the modifiers whose `VkDrmFormatModifierPropertiesEXT` has the needed
features (`SAMPLED_IMAGE` for input, `COLOR_ATTACHMENT` for output) and single-image import support
(`vkGetPhysicalDeviceImageFormatProperties2` with `VkPhysicalDeviceImageDrmFormatModifierInfoEXT`
and dma-buf external memory). The compositor intersects that with what it can render/sample
(`eglQueryDmaBufModifiersEXT`) and, for direct scanout of the output (§5.3), with the primary plane's
`IN_FORMATS`. Order of preference: the driver's tiled (and DCC) modifiers first, `LINEAR` last.
`LINEAR` always works on AMD and is the self-test's fallback. Images are imported with
`VkImageDrmFormatModifierExplicitCreateInfoEXT` (one memory object per buffer, all planes from the
same dma-buf; disjoint multi-plane imports are refused).

### 5.2 Synchronization

Explicit, sync_file based, in both directions:

- **Acquire.** After the pack, the compositor creates an `EGL_ANDROID_native_fence_sync` fence and
  sends its sync_file with the `WEAVE`. The fence covers every earlier GL command, so it also means
  "the compositor has finished reading output slot j" (its earlier present blit of j) — one fence,
  both hazards. The helper imports it as a *temporary* payload of a binary semaphore
  (`VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT`) and waits on it at
  `FRAGMENT_SHADER | COLOR_ATTACHMENT_OUTPUT`. No CPU wait. (Without semaphore import support the
  helper falls back to a CPU `poll()` on the fence; it reports which in `caps`.)
- **Queue ownership.** Imported dma-buf images are acquired from `VK_QUEUE_FAMILY_FOREIGN_EXT`
  (input: `GENERAL → SHADER_READ_ONLY_OPTIMAL`; output: `UNDEFINED → COLOR_ATTACHMENT_OPTIMAL`, its
  old contents are fully overwritten) and released back to it (`→ GENERAL`) in the same command
  buffer. This is what makes DCC metadata coherent between GL and Vulkan.
- **Release.** The submission signals an exportable binary semaphore; the helper exports it as a
  sync_file (`vkGetSemaphoreFdKHR`) and sends it with `WEAVE_DONE`. It means both "output j is
  written" and "input k is no longer read". The compositor uses it as the in-fence of the present
  (§5.3) and as the reuse gate of input slot k.
- The helper keeps ≤ 3 frames in flight (fence per command buffer); the weaver itself allows 8.

### 5.3 Presentation: how the woven frame reaches the screen

A weaving monitor is a **continuously ticking** monitor: the weave depends on where the eyes are, so
it must be redone every refresh even when no pixel of the desktop changed (the existing scene is
re-woven from the last input slot without re-rendering panes; damage only decides whether the panes
are re-rendered). While the weave path is active the monitor schedules a frame every vblank, the way
an XR monitor does.

Two implementation stages, both non-blocking:

- **C1, pipelined (first).** Tick N: if damaged, render panes into a free input slot; send `WEAVE`
  for (latest input → free output) with `targetPresentNs = predicted vblank N+2`; then present the
  most recent output slot whose `WEAVE_DONE` has arrived (normally tick N−1's) with a full-frame blit
  into the swapchain buffer behind `eglWaitSync(release fence)`, and commit as usual. Costs one
  refresh of latency (16.7 ms at 60 Hz, 6 ms at 165 Hz) and one 4K blit; changes nothing in the
  commit path, screencopy, damage or the swapchain. If the helper is late, the previous woven frame
  is shown again (still a valid stereo image, slightly stale phase); after 250 ms without a
  `WEAVE_DONE` the monitor drops to bypass (§7).
- **C2, same-frame (after C1 is measured).** Tick N renders + sends, and the commit happens from the
  event loop when `WEAVE_DONE` arrives (≈ CPU record time, < 1 ms), presenting output j by **direct
  scanout** of the woven dma-buf (aquamarine `setBuffer` + explicit in-fence = the release
  sync_file) — no blit, no extra frame. Needs the output ring allocated with a scanout-capable
  modifier (intersection with plane `IN_FORMATS`) and a split "render now, commit on fence" path in
  the renderer.

The pack never undergoes scaling, rotation, color transforms, blur, or any shader after the weave:
the woven buffer is presented 1:1 at (0,0) of a native-mode, untransformed output. That is why
`stereo:sr` requires the rule's mode to be the panel's native mode, transform 0, and why the weaver
is told present origin (0,0) once (`srWeaverSetPresentOrigin`, device pixels, panel-relative; the
logical scale 1.5 never reaches the helper). CTM / gamma control / color management on the output
are bypassed or refused while weaving (logged once). Screencopy of the monitor while weaving returns
**pane 0** (the left view: a correct mono image of the desktop), never the woven buffer — the existing
"capture is one eye" rule.

### 5.4 Cursor, VRR, tearing, direct scanout

- **Cursor.** A HW cursor plane sits above the woven image and is split between the eyes (seen double
  or broken). The sr output is **software-cursor locked** whenever `stereo:sr` is configured (reuses
  `CMonitor::updateStereoCursorLock`). The cursor is drawn into both panes at zero disparity (the
  existing stereo cursor rule) and is woven like any 2D pixel. In bypass the lock stays on in v1: a
  cursor-mode flip on every lens transition is a glitch source for little gain (open question Q5).
- **VRR** is forced off on the output while the weave path is active (the weaver's prediction and our
  target time assume a fixed refresh) and restored in bypass. Lens hysteresis (§6) keeps those flips
  rare. **Tearing** is refused while weaving.
- **Direct scanout of clients** stays blocked while weaving (`DS_BLOCK_STEREO`) and works as usual in
  bypass — a fullscreen 2D game on the SR monitor in bypass is a stock monitor.

### 5.5 Timing and prediction

The compositor knows the predicted presentation time of every frame (last presentation timestamp +
refresh interval). It sends the instant the woven frame will be **on the panel** as
`targetPresentNs` on `CLOCK_MONOTONIC` (C1: vblank N+2; C2: vblank N+1). The helper turns that into
the weaver's prediction horizon:

- if the runtime implements `srGetTimeUs` + `srWeaverSetTargetTime` (`caps.TARGET_TIME`), it measures
  the SR-clock − monotonic offset (two reads bracketing a third, min-RTT sample, refreshed every
  second) and sets the absolute target;
- otherwise (the 1.39.2 headers document both as Windows-only "today") it calls
  `srWeaverSetLatency(target − now)` immediately before `srWeaverWeave`, which pins the horizon per
  frame (the adaptive horizon is off, which is what we want: we know better than its frame-interval
  estimate).

Late latching stays enabled (runtime default) and `srWeaverWeaveSubmittedVulkan` is always called, so
queued frames re-sample the eyes. `WEAVE_DONE.horizonUs` reports `srWeaverGetLatency` so the
compositor log can show the horizon actually used.

## 6. Lens policy

The lens is the only part of this feature the user physically notices switching, so it has a policy
of its own, implemented compositor-side as a pure state machine (`CSrLensGate`, gtested) and executed
by the helper (`SET_LENS` → `srLensEnable/Disable` on a lens handle created with `--allow-lens`).

- **want3D** = the monitor is enabled, DPMS on, not session-locked, the helper is `READY` with a valid
  display, and stereo content is visible on it (`stereoContentActive(monitor)`: a stereo-declared
  window intersects the output after the fullscreen gate and occlusion — the same predicate that
  makes `stereo:sbs` render a second pane). Depth tiers alone never turn the lens on; with the lens
  off they are not rendered at all on an sr output.
- **Hysteresis.** Lens ON after want3D has held for `lens_on_delay_ms` (250 ms: alt-tab and workspace
  swipes do not flash the lens); lens OFF after want3D has been false for `lens_off_delay_ms`
  (1500 ms). Any helper failure turns it off immediately.
- **Ordering.** Rising edge: send `SET_LENS ON` and start weaving in the same tick (a woven image
  under a not-yet-switched lens is a brief fine stripe pattern; a 2D image under an active lens would
  be the worse artifact). Falling edge: stop weaving first (present 2D), then `SET_LENS OFF`.
- **Truth.** The helper reports the actual state from `SR_EVENT_TYPE_LENS_ON/OFF` system events in
  `STATUS.lens`; the compositor never polls (`srLensIsEnabled` costs ~10 ms per call — LeiaSR-Runtime
  issue #4). `hyprctl monitors` shows `sr: {state, lens, tracking, weaving, horizonUs}`.
- **Exit.** On `SHUTDOWN`, EOF or SIGTERM the helper calls `srLensDisable` before destroying the lens
  (the runtime does not withdraw a request on `srDestroyLens`). If the helper is killed, the request
  dies with its SR instance (research §7 item 5 — to verify, test plan T7).
- Tracking policy is left at `SR_TRACKING_POLICY_AUTO`, so Leia's own rest gate idles the camera
  20 s after the lens goes off.

## 7. Failure modes

| condition | detection | behaviour |
|---|---|---|
| srSDK not found at build time | CMake | helper not built; `stereo:sr` parses, logs once "hypxr-srweave not installed", output is plain 2D |
| helper binary missing / exec fails | spawn error | plain 2D, lens untouched, one error + notification, no respawn until config reload |
| runtime not installed / service down | `srCreateInstance` fails, or `STATUS{FAILED, RUNTIME}` | plain 2D; helper exits non-zero; respawn with backoff |
| display never valid | helper waits, `STATUS{WAITING_FOR_DISPLAY}`; after 5 s logs the XDG_CACHE_HOME hint | plain 2D until `READY` |
| wrong panel (helper's connector ≠ the rule's output) | `STATUS.connector` | refuse with an error naming both |
| helper on another GPU | `STATUS.renderMajor/Minor` ≠ compositor's render node | refuse (never cross-GPU dma-buf for this) |
| import fails (modifier) | `IMPORT_RESULT.status` | retry once with `LINEAR`; then plain 2D |
| helper crash / EOF / SIGCHLD | socket HUP + pidfd | immediate bypass, lens is withdrawn with the instance; respawn after 1, 2, 4 … 60 s; 5 crashes in 5 min → stop, notify |
| helper stall | no `WEAVE_DONE` for 250 ms | bypass; the stall counts as a crash if it lasts 5 s (SIGTERM, then SIGKILL of the tracked pid) |
| weaver device lost | `WEAVE_DONE.status = DEVICE_LOST` | helper exits; respawn path |
| mode / transform / scale-of-pixels mismatch | rule apply | `stereo:sr` dropped loudly to `off` (the `stereo:sbs` self-gate pattern) |
| monitor DPMS off / disconnect / session lock | compositor events | lens off, weave stops; helper stays up (it reconverges on the same display handle) |

Kill discipline: only the tracked child pid (verified through the pidfd), never by name.

## 8. Config surface

New monitor value (no change to any existing option or value):

```lua
hl.monitor({ output = "DP-4", mode = "3840x2160@60", position = "2560x0", scale = 1.5, stereo = "sr" })
-- legacy token form, same parser: monitor = DP-4, 3840x2160@60, 2560x0, 1.5, stereo:sr
```

New options, section `stereo_sr` (`MS<…>("stereo_sr:…")` in `ConfigValues.cpp`, read on the main
thread into atomics — no string reads on a hot path):

| option | type | default | meaning |
|---|---|---|---|
| `helper` | string | `""` (= `${libexecdir}/hypxrland/hypxr-srweave`) | helper binary |
| `lens_on_delay_ms` | int | 250 | hysteresis, §6 |
| `lens_off_delay_ms` | int | 1500 | hysteresis, §6 |
| `view_scale` | float | 1.0 | per-eye view size relative to the mode (0.5 = 1920x1080 views) |
| `contrast` | float | -1 (runtime default) | `srWeaverSetContrast` |
| `phase_adjust` | float | 0.0 | `srWeaverSetPhaseCenterAdjust` (0.5 swaps the eyes) |
| `notify` | bool | true | desktop notification on helper failure |

A separate **wiki PR** is needed for `stereo = "sr"` and the `stereo_sr` section (AGENTS.md review
rule). `hyprctl monitors` gains an `sr` object for sr monitors only.

## 9. GPU selection — and not waking the NVIDIA dGPU

The helper must create its `VkDevice` on the compositor's GPU (the AMD iGPU, render node
`renderD129`) and must not make the NVIDIA ICD touch its device: the dGPU's runtime resume drops the
XREAL glasses on this machine. The compositor passes `--render-node /dev/dri/renderD129` (its own
render node). Before **any** Vulkan or SR call the helper:

1. reads the node's kernel driver (`/sys/class/drm/renderD129/device/driver` → `amdgpu`) and, unless
   the user set it, sets `VK_LOADER_DRIVERS_SELECT` to that driver's Mesa manifest glob (`amdgpu` →
   `*radeon*`, `i915`/`xe` → `*intel*`), so the Vulkan loader never loads `libGLX_nvidia`'s ICD at
   all (an ICD that is not loaded cannot open `/dev/nvidia*`);
2. leaves `__NV_PRIME_RENDER_OFFLOAD` unset (it enables the NVIDIA Optimus implicit layer) and sets
   `__EGL_VENDOR_LIBRARY_FILENAMES` to Mesa's vendor file in case the runtime opens EGL;
3. picks the physical device whose `VkPhysicalDeviceDrmPropertiesEXT` render major/minor equals
   `stat(render node).st_rdev`, and refuses to run on anything else.

Verification is in the self-test: it lists the helper's `/proc/<pid>/maps` and `/proc/<pid>/fd`
while it runs and fails if any NVIDIA library or `/dev/nvidia*` node is present (it reads only those
files and `/sys/bus/pci/devices/*/power/runtime_status`, never nvidia-smi or `/proc/driver/nvidia`).
Measured result: §11.

## 10. Test plan

Unit (gtest, `tests/`, safe on the host):
- T1 `tests/output/SrWeaveProtocol.cpp`: every message round-trips (including max plane / modifier
  counts and long strings); every malformed input is rejected — short header, bad magic, wrong major,
  size ≠ packet length, truncated payload, oversized counts, fd count ≠ declared, unknown type
  skipped with its fds closed, trailing bytes ignored; real `socketpair` round trips with memfd fds
  (SCM_RIGHTS, CLOEXEC on receipt, `MSG_CTRUNC` handling, EOF, would-block).
- T2 (Phase C) `CSrLensGate`: hysteresis timings, immediate off on failure, edge ordering
  (weave-before-lens / 2D-before-lens-off), no flapping under a 10 Hz want3D toggle.
- T3 (Phase C) `StereoPacking` for the offscreen pack: pane = mode, pack box {i·W, 0, W, H},
  `stereo:sr` refused on non-native mode / transform ≠ 0; stereo:off bit-identity stays pinned.
- T4 (Phase C) parser: `stereo:sr`, Lua `stereo = "sr"`, `stereo = "off"` revert, unknown value
  error text lists `sr`.

Helper self-test (headless, on the real panel, no window, lens untouched by default):
- T5 `hypxr-srweave-selftest` allocates the input/output rings with GBM on the AMD render node, fills
  an SBS pattern (left: red, right: blue, labelled), spawns the helper over a socketpair, imports,
  weaves N frames with a simulated viewer (deterministic eyes, no camera dependence), waits on the
  release fences, and writes `input.png`, `woven.png`, `woven-zoom.png` to
  `~/.cache/hypxrland-logs/odyssey3d/srweave-test/`. It verifies the output is woven (in the pure
  red/blue block both channels occur as subpixel stripes; a passthrough would be all red), reports
  per-frame CPU round trip and fence latency for 7680x2160, 3840x2160 and 3840x1080 inputs, LINEAR and
  tiled modifiers, and checks the NVIDIA guard of §9. `--lens` additionally exercises `SET_LENS`
  (off by default).

Integration (Phase C):
- T6 hyprtester (nested, headless backend, no Leia): `stereo:sr` with the helper absent degrades to
  plain 2D with exactly one error; a fake helper (the protocol library + a CPU "weave" that copies
  the left half) drives the C1 present path so the pipeline, rings, fences, crash/respawn/backoff and
  stall→bypass are tested without hardware. Run only in the container or an isolated
  `XDG_RUNTIME_DIR` (never on the host session).
- T7 live, user present: mpv SBS clip and the Ishimura hSBS rule on DP-4 → lens on, fused 3D; close it
  → lens off after 1.5 s; kill the helper pid with the lens on → 2D within a frame, lens off, respawn;
  DPMS off/on; lock screen; relog.

## 11. Open questions and risks

1. **`srWeaverSetTargetTime` on Linux.** Headers say Windows-only "today"; the helper falls back to
   per-frame `srWeaverSetLatency`. Measured in Phase B (§12).
2. **Lens ownership on helper crash.** Expected: the request dies with the SR instance. Unverified
   (T7) — if it does not, the compositor must keep a tiny "lens off" path (respawned helper sends
   `srLensDisable` first thing, which the design already does on every start).
3. **2D compose layer.** v1 weaves 2D content as identical views; Leia's compose layer filters 2D for
   the lens (less aliasing on text, correct under eye motion). Adopting it means splitting the
   scene into a 2D layer and stereo views — a natural fit for the per-pane rebuild, but a renderer
   change of its own. Decide after seeing v1 text quality with the lens on.
4. **Cost on the iGPU.** Two full 4K composites + pack + weave + present blit per refresh while 3D
   content is visible. Fine at 60 Hz; at 165 Hz (DP) it may not be — `view_scale` and C2 are the
   levers. GPU timings for the weave itself are in §12.
5. **HW cursor in bypass.** Locked to software in v1 to avoid flips at lens transitions.
6. **Multiple SR panels / hotplug of the panel to another connector.** v1: one panel; the helper
   reports the connector and the compositor refuses a mismatch.
7. **Calibration/scaler quirks.** Whether the runtime flips the scaler's 3D mode itself (research §7
   item 6) shows only on the live panel (T7 image quality).
8. **The camera autosuspend wedge** (research §0 item 4) is outside this feature: if tracking never
   starts, AC power-cycle the monitor first.

## 12. Phase B results

Filled in by the Phase B self-test runs (see the commit that adds this section).
