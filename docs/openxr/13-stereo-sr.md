# `stereo:sr` — glasses-free 3D on a LeiaSR panel (Samsung Odyssey 3D G90XF)

Status: **design (Phase A), standalone helper (Phase B), compositor integration (Phase C, §13),
self-gates only while weaving + failure notification (`sr-gates`, §5.4, §7, §13.3a).**
Phase C is built and tested headless; the first live run on the panel is the user's (§13.4). Where
the design sections below differ from what was built, an "As built" note says so. §14 is the user
guide. Background research, the Windows stack, the EULA position and the hardware facts are in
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
   *As built:* no weave and no extra pass, and since the `sr-gates` work the self-gates are
   released in 2D too: hardware cursor, direct scanout, tearing and VRR as configured (§5.4).
4. The compositor process never loads closed code. All Leia libraries live in a separate helper,
   `hypxr-srweave`, that the compositor spawns.
5. Robust degradation: helper missing, crashed, slow, or the display not valid → plain 2D, lens off,
   one clear log line, optional notification, respawn with backoff. *As built:* the notification is
   always on and rate-limited (§7 as built).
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

### 2.1 View size: the runtime's recommendation (3840x1080 weave input)

*As built (Phase C), replacing the original default below.* The weave input is
`2·PW x PH`, where the per-eye pane `PW x PH` is:

1. `stereo_sr:view_scale` > 0: the panel size × that scale (capped at 1, so never more than native);
2. otherwise the runtime's recommendation: `srDisplayGetRecommendedTextureSize` (both views side by
   side), which the helper reports in `STATUS.recTexWidth/Height` once the display is valid and the
   compositor logs (`weave input 3840x1080 (1920x1080 per eye, the runtime's recommendation)`);
3. otherwise half the panel width at full height.

The result is rounded to even and clamped to [64, panel] (`SrWeave::paneSizeFor`, gtested).

Why the recommendation is the default. The input size does not change the weave cost: §12 measured
the 4K weave at ≈1.8–2.2 ms whatever the input. It also does not change the composite cost, because
the compositor renders both composites at the monitor's size either way (the renderer has no
per-pane render scale). What it does change:
- the pack: two scaled blits into a 66 MB (7680x2160) versus 17 MB (3840x1080) buffer;
- the helper's read bandwidth;
- the ring memory: 3 inputs of 66 MB each versus 17 MB each.

On a shared-memory iGPU at up to 165 Hz, the pack and the extra memory traffic are what the default
can save. Quality: a two-view lenticular resolves about half the panel per eye in each axis, which
is why Leia recommends 1920x1080 per view. The pre-filter that the downscale adds is close to what
the optics do anyway. Fine text in stereo content is the case to judge on the panel. If it is soft,
`stereo_sr:view_scale = 1` restores full-resolution views.

The real cost the coordinator flagged is two full 4K composites per frame. They are paid only on a
frame that weaves, which means only while stereo content is visible: a 2D frame on a `stereo:sr`
monitor is a single composite. The levers left for that are in §11 item 4.

Original Phase A text, kept for the reasoning:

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

*As built (Phase C):* C1. One difference from the text below: a weaving frame always re-renders the
panes. The monitor is fully damaged every vblank while weaving, so there is no "re-weave the last
input without re-compositing" shortcut yet; it is the cheapest of the §11 item 4 levers. The present
step is `renderTexturePrimitive` of the woven dma-buf over the whole output, inside the normal
`end()`, after waiting on the helper's release fence. The controller only presents an output slot
whose fence has signalled (it polls it), so nothing blocks. Screencopy of a weaving monitor therefore
sees the **woven** image, not pane 0: the capture-is-one-eye rule below does not hold in v1 (§13.5).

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
  or broken). The sr output is **software-cursor locked** while it weaves (reuses
  `CMonitor::updateStereoCursorLock`). The cursor is drawn into both panes at zero disparity (the
  existing stereo cursor rule) and is woven like any 2D pixel.
- **VRR** is forced off on the output while the weave path is active (the weaver's prediction and our
  target time assume a fixed refresh) and restored in bypass.
- **Tearing** is refused while weaving.
- **Direct scanout of clients** stays blocked while weaving (`DS_BLOCK_STEREO`) and works as usual in
  bypass — a fullscreen 2D game on the SR monitor in bypass is a stock monitor.

*As built (`sr-gates`, replacing Phase C's "for the whole life of the rule").* The four gates (cursor, scanout, tearing,
VRR) are one **gate set** of three fields (`SrWeave::SGateSet`: `softwareCursor`, `noScanout`, `noVRR`), a pure function of the
weave state (`SrWeave::gatesFor`, gtested in `tests/output/SrWeaveState.cpp`, `SrWeaveGates.*`).
`noScanout` sets the existing `SC_STEREO` (no solitary fast path, and so no tearing, which needs a
solitary candidate) and `DS_BLOCK_STEREO`. `stereo:sbs` is unchanged: its gates are the rule
(`CMonitor::stereoHoldsSoftwareCursor/stereoBlocksScanout` return `isStereo()` for it), and it never
touched VRR.

| gate | engaged | released |
|---|---|---|
| software cursor, no scanout/solitary/tearing | from the **first frame that wants 3D** (stereo content visible, output on, unlocked) while the helper can weave, i.e. at the start of the 250 ms on delay; while weaving; while the lens request stands | once the lens request is withdrawn (the 2D frame that sends `SET_LENS OFF` was presented) **and** `lens_off_delay_ms` has passed since 3D was last wanted |
| VRR off | same as above | `max(lens_off_delay_ms, 10 s)` after 3D was last wanted |

Why it is glitch-free:
- **Rising edge.** The weave decision (`CWeaveController::beginFrame`) now runs at the top of
  `renderMonitor`, before tearing and the direct-scanout attempt. The gate edge is applied right
  there, before the frame is begun: the software-cursor lock is taken and `recheckSolitary()` drops
  the solitary candidate, so the same frame composites, and `attemptDirectScanout` fails on
  `DS_BLOCK_STEREO` and runs the stock `handleDSleave`. The lens on delay then runs on composited
  frames with the software cursor, so the first woven frame never follows a scanout frame or a HW
  cursor. A fullscreen game in direct scanout that becomes stereo content (a tagged game, an mpv
  that tags itself at runtime) hits exactly this path: its next commit renders a frame, that frame
  wants 3D, and scanout ends on that frame.
- **Falling edge.** Weaving stops after the off delay; the next frame is a composited 2D frame
  (the lens request still stands, so the gates still hold); once it is presented, `SET_LENS OFF` goes
  out and the gate release is queued from the event loop (never inside the render pass). The
  release unlocks the cursor (the stock unlock: the HW cursor takes over and the software cursor's
  last box is damaged) and damages the monitor once, so a fullscreen client can scan out again from
  its next commit. A non-woven frame looks the same with either cursor, so the moment of the swap is
  invisible.
- **No flapping.** Because the release also waits `lens_off_delay_ms` after the last want, a rise
  that is cancelled inside the on delay (alt-tab, a workspace swipe) and a 10 Hz toggle keep the
  gates engaged instead of flipping the cursor plane and scanout. A hold that runs out with no frame
  to notice it (an idle 2D desktop) is released by a timer (`nextGateChangeAtMs`).
- **What does not count.** A helper that is starting, backing off or cannot weave (mode, rings) does
  not engage the gates: stereo content on an SR monitor without a working helper is a plain monitor.
  A helper lost while weaving keeps the gates for the off delay (the immediate respawn usually comes
  back within it), then releases them. One exception, for consistency: a stereo-declared window is
  never scanned out directly on an SR monitor, even in 2D, because the composited 2D picture is its
  left eye (the per-eye crop) and the raw buffer is the side-by-side pair.

**VRR decision.** VRR is not toggled on every 2D↔3D transition. A VRR change on a mode-1 (`vrr = 1`)
output is a commit of its own, and some drivers and panels hiccup or change brightness on it. So VRR
goes off at the start of the on delay — the commit lands on a 2D frame, before the first woven frame
— and comes back only 10 s (`SWeavePolicy::vrrHoldMs`, not an option) after stereo content was last
wanted. Watching a 3D film with short 2D interludes therefore never flips adaptive sync; leaving 3D
for good restores the user's VRR setting (`misc:vrr` or the rule's `vrr`) 10 s later. The
`ensureVRR` call is queued on the event loop, never made from the render path. With `vrr = 0` none of
this does anything.

`hyprctl monitors` shows the applied set as `srGates` (`none`, `vrr`, `cursor+scanout+vrr`) and the
`sr:` text line as `gates …`; `solitaryBlockedBy` and `directScanoutBlockedBy` show `STEREO` exactly
while the cursor/scanout gates hold.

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
of its own, implemented compositor-side as a pure state machine (`SrWeave::CWeaveState`,
`src/output/srweave/WeaveState.cpp`, gtested in `tests/output/SrWeaveState.cpp`) and executed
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
  *As built:* stricter. `SET_LENS ON` is sent only after a woven frame has actually been presented,
  and `SET_LENS OFF` only after a 2D frame has (`CWeaveState::endFrame`). With C1 the first woven
  frame is one refresh after weaving starts, so the lens follows the image by about one refresh in
  both directions.
- **Truth.** The helper reports the actual state from `SR_EVENT_TYPE_LENS_ON/OFF` system events in
  `STATUS.lens`; the compositor never polls (`srLensIsEnabled` costs ~10 ms per call — LeiaSR-Runtime
  issue #4). `hyprctl monitors` shows `sr: {state, lens, tracking, weaving, horizonUs}`.
- **Exit.** On `SHUTDOWN`, EOF or SIGTERM the helper calls `srLensDisable` before destroying the lens
  (the runtime does not withdraw a request on `srDestroyLens`). If the helper is killed, the request
  dies with its SR instance (research §7 item 5 — to verify, test plan T7). *As built*, the release
  guarantee has these layers:
  1. **The helper's clean exits.** SHUTDOWN (monitor disabled or removed, rule changed), socket EOF
     (compositor closed it or died), SIGTERM, and `PR_SET_PDEATHSIG(SIGTERM)` (compositor crash) all
     end in `srLensDisable` + `srDestroyLens`.
  2. **A lost helper is terminated, not abandoned.** The compositor sends SIGTERM through the pidfd
     (so it withdraws as in 1), then SIGKILL 2 s later if it is still there. A stalled weave (1 s
     without `WEAVE_DONE`), a `FAILED` status, EOF and process exit all count as losses.
  3. **A crash.** A helper that dies without running its exit path (SIGKILL, segfault) relies on the
     SR service dropping a dead client's request with its connection (`sr_lens.h`: requests are
     votes that stand "until the instance is destroyed").
  4. **The respawned helper withdraws first.** The first loss respawns at once. The new helper
     creates its lens handle and calls `srLensDisable` right after `srInitialize`, before anything
     else. Two seconds later it reads `srLensIsEnabledByPreference`, logs
     `lens preference check: the service wants the lens OFF/ON`, and if the service still wants it
     ON with no request of its own, reports that in `STATUS.message` and logs it as a warning.
     Item 3 is the unverified one. Its `sr_lens.h` semantics mean a new instance cannot cancel a
     dead instance's vote, which is why that log line exists. §13.4 says how to check it live.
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

*As built (Phase C)*, where it differs from the table:
- **Helper missing.** Logged once, then retried with the same backoff as a crash, so installing it
  later is picked up.
- **Desktop notification.** One toast (the compositor's own notification overlay, the one `hyprctl
  notify` and the monitor-mode warnings use; not the config-error bar, which would stay up, and keep
  direct scanout off, until the next reload; like any toast it blocks the solitary path only for its
  10 s) when the helper cannot be started or keeps failing: on the
  **second loss in a row** (the immediate respawn did not help), once per run of failures (a helper
  READY for 60 s ends a run), and at most once every 5 minutes; also once when a protocol mismatch
  disables `stereo:sr`. A single loss that the respawn fixes never notifies, and clean exits (the
  helper ending on `SHUTDOWN` because the rule or the output went away) are not losses at all. The
  text names the monitor and the last reason (`cannot start …: No such file or directory`, `the
  helper failed: …`, `no WEAVE_DONE for 1000 ms`). The policy is `CWeaveState::takeFailureNotice`
  (gtested, `SrWeaveNotice.*`); each notice is also logged as `stereo:sr <output>: notification: …`.
- **Wrong panel / other GPU.** There is no connector check: a sleeping panel reports none (§12
  finding 1). The output is identified by the `stereo:sr` rule plus native mode. Weaving needs the
  output's pixel size to equal `STATUS.panelWidth x panelHeight`, transform 0, not a mirror; otherwise
  the output stays 2D with one warning. The helper is always started on the compositor's render node
  (`--render-node`), so it cannot pick another GPU.
- **Crash / EOF / exit.** Detected through socket EOF and the pidfd. Backoff: the first loss
  respawns at once, then 1, 2, 4 … capped at 30 s; the count resets after 60 s of stable READY.
  There is no "give up" state except a protocol version mismatch, which disables `stereo:sr` until
  the next restart.
- **Stall.** 1 s without `WEAVE_DONE` counts as a loss (SIGTERM, then SIGKILL 2 s later); there is
  no separate bypass-then-crash stage.
- **Display gone while READY** (helper reports not READY). The output goes 2D; the helper and its
  rings stay.
- **DPMS off.** A dark output renders no frames, so the debounce cannot run. The controller listens
  for `dpmsChanged` and sends `SET_LENS OFF` at once (`CWeaveState::suspend`). When the output comes
  back on, the full on-delay applies again. The helper stays up.
- **Session lock.** The lock screen still renders, and want3D is false, so the off delay runs and the
  lens goes off.

## 8. Config surface

New monitor value (no change to any existing option or value):

```lua
hl.monitor({ output = "DP-4", mode = "3840x2160@60", position = "2560x0", scale = 1.5, stereo = "sr" })
-- legacy token form, same parser: monitor = DP-4, 3840x2160@60, 2560x0, 1.5, stereo:sr
```

New options, section `stereo_sr` (`MS<…>("stereo_sr:…")` in `ConfigValues.cpp`, read on the main
thread into atomics — no string reads on a hot path):

*As built (Phase C)*: four options. The delays are read every frame and apply live. `view_scale`
applies when the rings are next built (helper restart, or the monitor disabled and re-enabled), and
`helper` at the next spawn.

| option | type | default | meaning |
|---|---|---|---|
| `helper` | string | `""` | helper binary. Empty = `${CMAKE_INSTALL_FULL_LIBEXECDIR}/hypxrland/hypxr-srweave` (compiled in), else `<dir of the running Hyprland>/tools/hypxr-srweave/hypxr-srweave` (a build tree) |
| `lens_on_delay_ms` | int | 250 (0–10000) | hysteresis, §6 |
| `lens_off_delay_ms` | int | 1500 (0–60000) | hysteresis, §6 |
| `view_scale` | float | 0.0 (0–1) | per-eye view size as a fraction of the panel; 0 = the runtime's recommendation (§2.1) |

Designed, not built yet: `contrast` (`srWeaverSetContrast`), `phase_adjust`
(`srWeaverSetPhaseCenterAdjust`, 0.5 swaps the eyes), `notify` (the failure notification is built,
always on and rate-limited; there is no option to turn it off).

A separate **wiki PR** is needed for `stereo = "sr"` and the `stereo_sr` section (AGENTS.md review
rule). *As built*, `hyprctl monitors` shows these for sr monitors only, as flat fields after the
`stereo*` fields rather than an `sr` object:
- JSON: `srHelper` (stopped/starting/ready/backoff/disabled), `srHelperPid`, `srHelperState` (the
  helper's own state), `srWeaving`, `srLensRequested`, `srLens` (what the helper reports),
  `srTracking`, `srPane`, `srPanel`, `srLosses`, `srGates` (§5.4 as built);
- text: one `sr:` line with the same information plus the last loss reason.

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
Measured result: §12.

## 10. Test plan

Unit (gtest, `tests/`, safe on the host):
- T1 `tests/output/SrWeaveProtocol.cpp`: every message round-trips (including max plane / modifier
  counts and long strings); every malformed input is rejected — short header, bad magic, wrong major,
  size ≠ packet length, truncated payload, oversized counts, fd count ≠ declared, unknown type
  skipped with its fds closed, trailing bytes ignored; real `socketpair` round trips with memfd fds
  (SCM_RIGHTS, CLOEXEC on receipt, `MSG_CTRUNC` handling, EOF, would-block).
- T2 (Phase C, **done**: `tests/output/SrWeaveState.cpp`) `CWeaveState`: hysteresis timings, immediate off on failure, edge ordering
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
- T6 (**done**, as `stereoSrFakeHelperLifecycle` with `tools/hypxr-srweave/fake`; §13.3) hyprtester (nested, headless backend, no Leia): `stereo:sr` with the helper absent degrades to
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
   levers. GPU timings for the weave itself are in §12. *After Phase C*, the levers in order of
   payoff:
   - (a) re-weave without re-compositing when nothing is damaged. The eyes move every frame, but the
     desktop mostly does not, so the last input slot can be woven again.
   - (b) a direct pack from a solitary fullscreen SBS client buffer into the weave input, skipping
     both composites. This is the game and mpv case.
   - (c) C2: present by direct scanout of the woven buffer.
   - (d) a per-pane render scale in the renderer.
5. **HW cursor in bypass.** Locked to software in v1 to avoid flips at lens transitions. *Resolved
   by `sr-gates`* (§5.4 as built): the gates follow the weave, with the off delay as hysteresis.
6. **Multiple SR panels / hotplug of the panel to another connector.** v1: one panel. *As built*, the
   connector is not checked (§7 as built); two `stereo:sr` rules would spawn two helpers, which is
   untested.
7. **Calibration/scaler quirks.** Whether the runtime flips the scaler's 3D mode itself (research §7
   item 6) shows only on the live panel (T7 image quality).
8. **The camera autosuspend wedge** (research §0 item 4) is outside this feature: if tracking never
   starts, AC power-cycle the monitor first.

## 12. Phase B results

Measured 2026-12-25 on the development box (Radeon 890M / RADV, renderD129; LeiaSR runtime
1.39.2+0.498e2c9156; Odyssey 3D on DP-4 over HDMI at 60 Hz). Both outputs were asleep (DPMS off)
during the runs, which turned up finding 1. Command:
`build-debug/tools/hypxr-srweave/hypxr-srweave-selftest [--input WxH] [--linear] [--tracked] --frames 300 --tag NAME`;
artefacts (`input-*.png`, `woven-*.png`, `woven-zoom-*.png`, `report-*.txt`, `helper-*.log`) in
`~/.cache/hypxrland-logs/odyssey3d/srweave-test/`.

Findings that change the design:

1. **`srInitialize` must come before display readiness, and readiness must not require a
   location.** An instance that has not called `srInitialize` never reports a valid display (which is
   why Leia's own `vulkan_weaving_linux` printed "SR display not ready after 2 s" on this box). The
   helper now calls it right after creating the system monitor; creating the weaver afterwards works.
   With every output in DPMS off, the display is valid (native 3840x2160, 59.7x33.6 cm) but
   `srDisplayGetLocation` is empty and `srEnumerateDisplays` returns no displays, so product code and
   connector are empty too. Under external routing the location is only a cross-check, so the helper
   accepts "valid, no location" after a 2 s grace period and logs it. **Phase C consequence:** the
   compositor cannot rely on `STATUS.connector` to identify the SR output while it is asleep; match on
   the monitor rule (`stereo:sr`) plus native resolution, and treat a later connector report that
   disagrees as an error.
2. **Tracking loss = left view, automatically.** With no simulated viewer and nobody tracked
   (tracking `LOST`), the weaver's default loss mode writes the left view unwoven (test block 100 %
   pure red). That is the right 2D fallback for a desktop, and it means the helper never has to
   special-case tracking loss. Keep the default loss mode (not `MANUAL`).
3. **`srWeaverSetTargetTime` is unavailable on Linux** (as the headers say): `CAP_TARGET_TIME` is
   off and the helper uses per-frame `srWeaverSetLatency`. `srWeaverGetLatency` then reports the
   horizon set (≈16.6 ms for a +16.7 ms target), so the fallback works. Late latching
   (`srWeaverWeaveSubmittedVulkan`) is on.

Self-test results (300 frames each, 60 Hz pacing, one frame in flight, simulated viewer at
(0, 0, 700) mm, IPD 63 mm, output 3840x2160 XRGB8888):

| input | modifier | send→WEAVE_DONE p50 / p95 / max | send→release fence p50 / p95 / max | helper CPU p50 / p95 |
| --- | --- | --- | --- | --- |
| 7680x2160 | AMD tiled `0x0200000010437b04` (3 planes) | 247 / 853 / 1945 µs | 1903 / 2708 / 3417 µs | 137 / 403 µs |
| 7680x2160 | LINEAR | 325 / 756 / 1603 µs | 2207 / 3994 / 4583 µs | 190 / 375 µs |
| 3840x2160 | tiled | 229 / 757 / 2876 µs | 1752 / 2196 / 4371 µs | 119 / 411 µs |
| 3840x2160 | LINEAR | 262 / 692 / 1340 µs | 1908 / 2594 / 3222 µs | 143 / 331 µs |
| 3840x1080 | tiled | 245 / 720 / 1771 µs | 1855 / 2694 / 3104 µs | 138 / 378 µs |
| 3840x1080 | LINEAR | 259 / 907 / 1239 µs | 1958 / 2749 / 3201 µs | 140 / 455 µs |

- **Woven, verified:** every simulated-viewer run classifies the pure red/blue block as 12 % red-only,
  12 % blue-only, 40.6 % red+blue, 33 % dark: a slanted per-subpixel interleave (see
  `woven-zoom-first.png`). A passthrough would be 100 % red (finding 2 is exactly that).
- **Cost:** the GPU weave of a 4K panel is ≈1.8–2.2 ms end to end on the 890M, almost independent of
  the input size (the weaver samples the input once per output subpixel). The input size is a
  quality decision, not a cost one: the full-resolution 7680x2160 pack costs ≈0.15 ms more than
  3840x1080. Tiled vs LINEAR is a wash for the weave itself; tiled stays preferred for the
  compositor's own pack/composite passes. All three AMD-modifier imports used 3 planes (DCC), so
  multi-plane import from one dma-buf works.
- **IPC:** a WEAVE round trip (sendmsg → helper → WEAVE_DONE with an exported sync_file) is
  ≈0.25 ms p50, under 1 ms p95; the compositor never waits on it in the C1 design.
- **sync_file:** RADV imports the acquire fence as a temporary semaphore and exports the release
  semaphore (`CAP_SYNC_FD_IMPORT|EXPORT`); every frame carried a release fence that signalled.
- **NVIDIA guard: clean.** Neither the helper nor the self-test mapped any NVIDIA library or opened
  `/dev/nvidia*`, `renderD128` or `card1` (`VK_LOADER_DRIVERS_SELECT=*radeon*` set by the helper).
  The dGPU's `runtime_status` read `active` before and after every run, as it already did before
  Phase B, so it cannot prove "not woken"; the maps/fd check is the real evidence.
- **Lens:** untouched. The helper ran without `--allow-lens` (no lens handle exists), and lens state
  stays `UNKNOWN` without a lens handle because no LENS events arrived. `--lens` (SET_LENS) is
  implemented but was not exercised: the panel was asleep and the task forbids toggling it
  unattended. That and the crash-releases-lens question (§11 item 2) remain for T7.
- **Failure paths checked:** a non-SEQPACKET `--fd` and a non-DRM `--render-node` are refused with
  exit 64 before any Vulkan or SR call. While the display is not valid the helper reports
  `WAITING_FOR_DISPLAY` and, after 5 s, logs the XDG_CACHE_HOME/device-store hint.
- **Not measured:** weave cost at 165 Hz over DP; panel image quality with the lens on (T7).

## 13. Phase C: compositor integration

### 13.1 What was built

| piece | where |
|---|---|
| `stereo:sr` monitor mode (`STEREO_SR`: mono geometry, two panes, packed offscreen, damage never folded) | `MonitorRule.hpp`, `monitor/Parser.cpp` (classic and Lua share it), `output/StereoPacking.hpp` (`weavesOffscreen`) |
| `stereo_sr:*` options (§8 as built) | `config/values/ConfigValues.cpp` |
| lens hysteresis, helper lifecycle and backoff, stall detection, pane-size rule | `output/srweave/WeaveState.{hpp,cpp}` (pure, gtested) |
| the controller: spawn and supervision (posix_spawn, pidfd, socket EOF, stderr into the log), rings, protocol, fences, lens commands, `describe()` for hyprctl | `output/srweave/WeaveController.{hpp,cpp}`, owned by `CMonitor::m_srWeave`, created and destroyed by `CMonitor::updateSrWeave()` on both rule-apply paths and on disconnect |
| per-frame decision: only a weaving frame draws the second composite; continuous full damage while weaving or while a debounce runs | `render/Renderer.cpp` (`renderMonitor`) |
| the pack (both panes scaled into the weave input), the present (newest woven output or pane 0), the EGL fence handed to the helper | `render/OpenGL.cpp` (`end()`, the `weavesOffscreen` branch ahead of the SBS pack) |
| SR sanitization: rotated output → `stereo off` with an error; no stereo scale warning or auto-scale pin | `output/Monitor.cpp` |
| the self-gates (`sr-gates`, §5.4 as built): software cursor, no direct scanout/solitary/tearing, VRR off — only while weaving or about to, released after the lens is withdrawn; the weave decision before direct scanout | `WeaveState` (`gatesFor`, `SGateSet`), `CWeaveController::updateGates`, `CMonitor::stereoHoldsSoftwareCursor/stereoBlocksScanout/stereoBlocksVRR`, `MonitorRuleManager::ensureVRR`, `renderMonitor` |
| the failure notification (`sr-gates`, §7 as built) | `CWeaveState::takeFailureNotice`, `CWeaveController::notifyIfDue` |
| hyprctl fields (§8 as built) | `ipc/s1/Commands.cpp` |
| helper install path compiled in (`HYPXR_SRWEAVE_INSTALL_PATH`) | root `CMakeLists.txt` |
| helper: withdraw the lens first thing, `lens preference check` after 2 s, die with the parent | `tools/hypxr-srweave/Helper.cpp`, `main.cpp` |
| fake helper (protocol only, no SR, no GPU) + hyprtester case | `tools/hypxr-srweave/fake/`, `hyprtester/src/tests/main/stereo.cpp` (`stereoSrFakeHelperLifecycle`) |

One frame on a `stereo:sr` monitor:
1. `renderMonitor` asks `CWeaveState::beginFrame(want3D, canWeave)`. want3D is stereo content
   visible, DPMS on and the session unlocked. canWeave is: the helper is READY, its rings are
   imported, and the output is the panel's native size, unrotated, not a mirror.
2. **Not weaving** (the common case): one composite, presented as a `stereo:off` frame.
3. **Weaving**: two composites, the stock pane loop with stereo windows cropped per eye.
4. `end()` packs pane 0 and pane 1 side by side into a free input slot at the pane size. It then
   draws into the scanout buffer either the newest output slot the helper has finished and whose
   release fence has signalled, or pane 0 if there is none yet.
5. A native fence is created after that draw, so it also covers this frame's read of the output
   slot, and `WEAVE{input, free output, fence, target = now + 2 refreshes}` goes to the helper.
6. `framePresented(woven)` turns the lens debounce into `SET_LENS` commands (§6 as built).

### 13.2 Code review notes folded in

- **Output identification:** by rule plus native mode, never by connector (§7 as built).
- **Pane size:** the runtime's recommendation, logged, capped at native, with the `view_scale`
  override (§2.1).
- **Reuse of the stereo:sbs path:** the pane loop, the per-window crop, the cursor lock and the
  solitary/tearing/DS self-gates are reused. SR changes where the panes go, when a second one is
  drawn, and (since `sr-gates`) when the self-gates hold.
- **`--allow-lens`:** passed only by the compositor's spawn.
- **Lens release:** the four layers in §6 "Exit".
- **clang-tidy:** the real issues in the new code are fixed:
  - `encodeVariant` overload ranking;
  - unused declarations;
  - `std::cmp_*` comparisons;
  - trailing commas;
  - `no-automatic-move`;
  - exception escape from the controller's destructor.

  Unscoped `enum eX : type` is kept (codebase style). The real build is warning-free in the new files.

### 13.3 Test results (2026-12-25)

- **gtests, host:** `build-debug/hyprland_gtests` passes 1952/1952. The new ones are:
  - SrWeaveProtocol: 17;
  - SrWeaveState: 14 (hysteresis, edge ordering, backoff, stall, the 10 Hz flap, DPMS suspend);
  - SrWeavePaneSize: 2;
  - StereoPacking SR: 3 (geometry bit-identical to off, two panes with no scanout pack, damage
    not folded);
  - MonitorParser: `sr` accepted, `SR`/`leia` rejected.
- **hyprtester, in the container** (`HYPXR_CTR_SUFFIX=-srw scripts/xr-container.sh test --full --build
  stereoSrFakeHelperLifecycle …`; headless labwc nest, AMD render node; never on the host session):
  `stereoSrFakeHelperLifecycle` **passes** (36 assertions):
  - the rule spawns the fake helper (pid verified through `/proc/PID/exe`);
  - mono 1920 geometry;
  - not weaving without content;
  - a `stereo sbs always` window turns on weaving, the lens request, and the lens the helper
    reports;
  - SIGKILL of the helper gives an immediate respawn (`srLosses 1`) and weaving again;
  - a second SIGKILL gives `backoff` with 2D, then a respawn;
  - closing the window holds the lens for ≥ 600 ms of the 800 ms off delay, then 2D and lens off;
  - removing the output makes the helper exit.

  In the same run, `stereoContentSecondComposite`, `stereoSbsOneLogicalMonitor` and
  `stereoAutoScaleStaysAtOne` (stereo:sbs regressions) pass. **Full non-XR suite, branch versus base**
  (`b59b8e99b`, the same container and image):
  - Neither run completes. Both abort in `centerMasterColumnResize` (a `stod`/`stoi` in the harness)
    after about 131 passes, with a similar set of order-dependent layout, focus and group failures
    before that: 14 on the branch, 16 on the base.
  - The two that failed only on the branch (`posPreserve`,
    `ruleConfinedWindowFocusRestoredAfterEmptyWorkspace`) pass when rerun.
  - The 158 cases after the abort point, run separately on the branch: 155 pass, including all 16
    `stereo*` cases (sbs, depth, and the SR case).
  - The 3 failures (`scroll_DEFAULT_HANDLED_posAndSizeSyncWhileFS`,
    `windowFocusOnFullscreenConflict`, `windowRuleFocusOnActivate`) fail identically on the base.

  No regression is attributable to this branch. The container suite on the 0.57.2 image has its own
  baseline problems, worth a separate look.
- **Not testable headless:** anything the LeiaSR runtime does. That covers the weave image, real
  lens switching, whether a SIGKILLed helper's lens vote is dropped, tracking, and the cost at
  60/165 Hz. All of it is §13.4.

### 13.3a Test results, `sr-gates` (2026-12-25)

- **gtests, host:** 1963/1963 (11 new):
  - `SrWeaveGates.*` (7): the pure gate function; plain until the helper can weave; gated from the
    first want, before the first woven frame; released only after the lens is withdrawn; a
    cancelled rise holds and is released by the deadline; no flapping under a 10 Hz toggle; a lost
    helper holds only for the off delay;
  - `SrWeaveNotice.*` (4): no notice for a first recovered loss; one per run of failures and rate
    limited over ten minutes of retries; the interval holds across runs; disabled is said once.
- **hyprtester, in the container** (`HYPXR_CTR_SUFFIX=-srg scripts/xr-container.sh test --full
  --build --gpu amd <all stereo* cases>`): 16 of 17 pass.
  - `stereoSrFakeHelperLifecycle`, extended: in 2D `srGates none`, no `STEREO` in
    `solitaryBlockedBy`/`directScanoutBlockedBy`, `hardwareCursorsInUse true`; weaving: `srGates
    cursor+scanout+vrr`, both `STEREO`, `hardwareCursorsInUse false`; no toast after one crash, one
    after two; after the lens is withdrawn `srGates vrr` (cursor and scanout back), then `none`
    after the 10 s VRR hold.
  - `stereoSrMissingHelperNotifiesOnce` (new): a helper path that does not exist, four failed
    starts inside 3 s, `srGates none`, no stereo block on direct scanout, exactly one toast naming
    `cannot start`.
  - The one failure, `stereoTaggedWindowSamplesOneHalfPerPane` (`stereoContent` stays `false` with
    a declared and an undeclared window side by side, step 5), **fails identically on the base**
    (`origin/hypxrland-0.57.2`, same container, same image) and passed in a later branch run: a
    flaky `stereo:sbs` case that none of this touches.
- **Full non-XR suite, in the container:** as on the base, the run does not complete: the harness
  aborts (a `stoi` in `masterDropAtCursor`; the base aborts the same way one case earlier, in
  `centerMasterColumnResize`) after 134 passes and 13 order-dependent layout/focus/group failures.
  The 157 cases after the abort point plus the 13 failures, run as one batch: 165 of 170 pass,
  including all 17 `stereo*` cases. The 5 failures:
  - `scroll_DEFAULT_HANDLED_posAndSizeSyncWhileFS`, `windowFocusOnFullscreenConflict`,
    `windowRuleFocusOnActivate`: the three that fail identically on the base (§13.3);
  - `windows`: passes when rerun (the known kitty remembered-size flake);
  - `xdgInteractive` (the client never gets a button serial after a synthetic click): fails alone
    too, and fails identically on the base in the same image (a separate build volume).
  Nothing in this change runs for a monitor that is not `stereo:sr`.

### 13.4 Live test plan (user present, on the panel)

Deploy:
1. Integrate the `stereo-sr` commits onto `hypxrland-0.57.2` (the fishfood track), then in the
   fishfood worktree run `~/code/hypxrland/scripts/fishfood.sh update`.
2. `fishfood.sh update` builds only `Hyprland` and `hyprctl`, so build the helper once more:
   `flock -w 7200 /tmp/hypxrland-build.lock cmake --build ~/code/hypxrland/build --target hypxr-srweave -j8`.
   srSDK is found system-wide at `/usr/lib/cmake/srSDK`. The compositor finds the helper next to its
   binary at `~/code/hypxrland/build/tools/hypxr-srweave/hypxr-srweave`, so there is nothing to
   install and no `stereo_sr:helper` to set.
3. Close any other SR application first (Leia's samples, the cube): their lens votes count too.
4. Config: on the existing DP-4 rule, add `stereo = "sr"`, keeping the native mode:
   `hl.monitor({ output = "DP-4", mode = "3840x2160@60", position = "2560x0", scale = 1.5, stereo = "sr" })`
   (classic form: `monitor = DP-4, 3840x2160@60, 2560x0, 1.5, stereo:sr`). A reload is enough, no
   relog needed for the rule itself; the fishfood binary needs the relog in step 1.

Check:
5. `hyprctl monitors` on DP-4 should show `stereo: sr (scanout 3840x2160, …)` and a line
   `sr: helper ready (pid N, ready), weaving no, lens requested off (panel reports off), pane 1920x1080 of 3840x2160, gates none, losses 0`.
   In the log, look for `stereo:sr DP-4: started …` and `helper ready: panel 3840x2160, recommended
   texture 3840x1080 …`, then `weave input 3840x1080 …` and `weave rings imported`. Also look for
   the helper's `lens preference check: the service wants the lens OFF`.
6. Open stereo content on DP-4: an mpv SBS clip with `contrib/mpv-hypxr-stereo.lua`, or a game
   with its existing `stereo sbs`/`hsbs` window rule. After about 250 ms the panel should switch to
   3D and fuse. `hyprctl monitors` then shows `weaving yes, lens requested on (panel reports on)`,
   and the log shows `lens ON (a woven frame on screen)`. Things to judge: depth is correct (not
   swapped), 2D UI on the same screen is readable, the cursor is usable, and motion is smooth.
   `stereo_sr:view_scale = 1` is the A/B for text sharpness. It applies at the next helper start:
toggle the rule to `stereo = "off"` and back.
7. Close or move the content off DP-4: after about 1.5 s you should see 2D and the lens off, with
   `lens OFF (a 2D frame on screen)` in the log, then `self-gates cursor+scanout+vrr -> vrr` and,
   10 s later, `self-gates vrr -> none`.

The self-gates in 2D (`sr-gates`, §5.4 as built; nothing here needs the lens):
7a. **Hardware cursor in 2D.** With nothing stereo on DP-4, `hyprctl monitors` shows `gates none`
    and DP-4's `hardwareCursorsInUse` is `true` (`hyprctl -j monitors`). If it is `false`, check
    `cursor:no_hardware_cursors` first. While 3D is on it must be `false` (`gates
    cursor+scanout+vrr`), and the cursor must look single and sharp in 3D, not split between the eyes.
7b. **Direct scanout in 2D.** Run a fullscreen game (with `render:direct_scanout = 2` only
    content type `game` scans out; `1` takes any fullscreen client) on DP-4 with no stereo rule:
    `hyprctl -j monitors` should show DP-4's `directScanoutTo` set to the window and
    `directScanoutBlockedBy` without `STEREO`. `debug:overlay`, or `Left a direct scanout.` in the
    log, shows the transitions.
7c. **A fullscreen game that becomes 3D.** The same game with its `stereo sbs`/`hsbs always` rule, or
    an mpv SBS clip fullscreen: the log shows `self-gates none -> cursor+scanout+vrr` and `Left a
    direct scanout.` within about a frame of the content appearing, then the 3D switch 250 ms later.
    **Watch for a flash** at that moment (a black frame, a frame of the raw side-by-side image, a
    cursor jump). There should be none: the 250 ms before 3D are composited 2D frames.
7d. **Leaving 3D.** Close the stereo content or tab away to a 2D fullscreen game: 3D holds 1.5 s, the
    panel goes 2D, and only then does scanout come back and the cursor return to the hardware plane.
    Again, no flash and no cursor jump. Alt-tab quickly in and out of the stereo window several
    times: the lens must not toggle, and the log must show no `self-gates` lines during it.
7e. **VRR** (only if VRR is on for DP-4 in the config): `hyprctl -j monitors` `vrr` goes `false` on
    entering 3D, stays `false` for 10 s after leaving it, then returns to `true`. Note any visible
    hiccup at either flip.
7f. **The failure notification.** Without touching the lens: set `stereo_sr:helper` to a path that
    does not exist and reload. One notification (`Glasses-free 3D on DP-4: the weave helper keeps
    failing (cannot start …)`) should appear once, not every retry. Set it back (`""`) and reload.

Lens release on a helper crash (the one thing only the live panel can show):
8. With 3D on (step 6), read the PID from the `sr:` line of `hyprctl monitors` (or `srHelperPid` in
   `hyprctl -j monitors`). Check it is the helper: `readlink /proc/PID/exe` must end in
   `tools/hypxr-srweave/hypxr-srweave`. Then `kill -9 PID`. Kill nothing else, and nothing by name.
9. Expected:
   - the image goes 2D within a frame;
   - the log shows `weave helper (pid PID) lost: …`;
   - a new helper starts at once (new PID in `hyprctl monitors`, `losses 1`);
   - **the lens switches off within about a second**;
   - about 2 s later the new helper logs `lens preference check: the service wants the lens OFF`;
   - because the content is still visible, it then goes back to 3D through the normal on-delay.
10. If instead the lens stays on in 2D, and the new helper logs `lens preference check: the service
    STILL WANTS 3D although this helper withdrew its request: …` (logged as a warning), the service
    does not drop a dead client's vote. Report it: the fallback design is a helper-side watchdog
    process that owns the lens handle on its own, and the runtime issue would go to Leia. Restarting
    the SR service clears it, but that is the user's call (`/var/lib/leiasr` is not ours).
11. Also check:
    - DPMS off/on with 3D on: lens off, then back;
    - lock screen with 3D on: lens off while locked;
    - disable the DP-4 rule (`stereo = "off"`): the helper exits (`SHUTDOWN` in the log) and the
      lens goes off;
    - relog: no helper left over (`pgrep -a hypxr-srweave` lists only the new one).

### 13.5 Known limitations

- **The second composite is paid on every weaving frame**, even an undamaged one. A weaving monitor
  repaints every vblank: weave results depend on eye position. See §11 item 4 for the levers; the
  first to take is re-weaving the last input.
- **The self-gates** (software cursor, no direct scanout or tearing, VRR off) hold only while the
  monitor weaves, from the start of the on delay until the lens is withdrawn and the off delay has
  passed; VRR comes back 10 s after stereo content was last wanted (§5.4 as built). In 2D the monitor
  is a plain monitor. Not verified on the panel yet (§13.4 steps 7a–7e). The VRR hold is fixed, not
  an option.
- **A stereo-declared window is never scanned out directly** on an SR monitor, even in 2D, because
  its 2D picture is the left eye.
- **Screencopy and screen sharing of a weaving SR monitor capture the woven image**, not one eye.
  2D frames capture normally.
- **Only the native mode, unrotated, can weave.** Any other mode stays 2D with one warning, and a
  rotated output drops to `stereo off`.
- **Depth tiers never render on an SR monitor.** The lens is for stereo content, and a depth
  desktop would hold it on.
- **One SR panel:** no connector check, and two `stereo:sr` rules are untested.
- **Notifications:** one toast per run of helper failures, at most every 5 minutes, with no option to
  turn it off. No `contrast`/`phase_adjust` options yet.
- **A SIGKILLed helper relies on the SR service** to drop its lens vote (§13.4 step 10).

## 14. User guide: glasses-free 3D on the Odyssey 3D

**What it does.** With `stereo = "sr"` on the Odyssey's monitor rule, the monitor is an ordinary 4K
desktop. When a window that declares stereo content is visible on it, the panel switches to
glasses-free 3D for that content, and back to 2D a moment after the content is gone. Nothing has to
be SR-aware: content that works as side-by-side 3D on the XREAL works here unchanged.

**Requirements.**
- Leia's LeiaSR Runtime installed and running (the user-installed v1.39.2 Linux runtime, EULA
  accepted).
- HypXRland built with the LeiaSR SDK present, so `hypxr-srweave` is built.
- The monitor at its native mode (3840x2160), unrotated.

**Enable it.** On the monitor rule:

```lua
hl.monitor({ output = "DP-4", mode = "3840x2160@60", position = "2560x0", scale = 1.5, stereo = "sr" })
```

The classic form is `monitor = DP-4, 3840x2160@60, 2560x0, 1.5, stereo:sr`. Any scale works; layout
is the same as without `stereo`.

**Tag windows.** Use exactly the tags `stereo:sbs` uses:
- a window rule `stereo = "sbs"` (full-width side by side) or `stereo = "hsbs"` (half-width), with
  `always` to bypass the fullscreen gate;
- or the client's own `xdg-toplevel-tag`;
- mpv: `contrib/mpv-hypxr-stereo.lua`.

```lua
hl.window_rule({ match = { class = "^(mpv)$" }, stereo = "sbs" })
```

**Options** (`stereo_sr` section, all optional):

| option | default | |
|---|---|---|
| `lens_on_delay_ms` | 250 | how long stereo content must be visible before the panel switches to 3D |
| `lens_off_delay_ms` | 1500 | how long it must be gone before the panel switches back |
| `view_scale` | 0 | per-eye resolution as a fraction of the panel; 0 = Leia's recommendation (1920x1080 per eye). Try 1 if stereo text looks soft |
| `helper` | "" | path to `hypxr-srweave` if it is not installed or next to the Hyprland binary |

**See what it is doing.** `hyprctl monitors` shows an `sr:` line: helper state and PID, whether it
is weaving, the lens state, the per-eye size, and which gates hold (`gates none` in 2D).

**In 2D it is an ordinary monitor.** Hardware cursor, direct scanout of fullscreen games and video,
tearing and VRR all work as configured. While 3D is on, and from the moment stereo content appears
(a quarter second before the panel switches), the monitor uses a software cursor and composites
every frame; VRR is off from then until 10 seconds after the stereo content is gone, so short 2D
breaks in a 3D film do not flip it.

**If the helper fails**, the monitor stays 2D and one notification says so (it retries in the
background; the details are in the Hyprland log and the `sr:` line).

**Known limitations.** See §13.5. In short:
- 3D costs a second full composite per frame while stereo content is visible;
- a window tagged as stereo content is never scanned out directly on that monitor;
- screenshots of the monitor in 3D show the woven image.

The wiki PR documenting `stereo = "sr"` and the `stereo_sr` section is still to be written
(AGENTS.md config rule). It goes with the existing `stereo:sbs` wiki PR.
