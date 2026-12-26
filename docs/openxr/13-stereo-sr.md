# `stereo:sr` — glasses-free 3D on a LeiaSR panel (Samsung Odyssey 3D G90XF)

Status: **design (Phase A), standalone helper (Phase B), compositor integration (Phase C, §13),
captures (§13.6), same-frame present and re-weave (§13.7), self-gates only while weaving and a
failure notification (§5.4, §7, §13.3a), weave thread scheduling (§15), VRR kept on in 3D
(§5.6, §13.3b).** Phase C is built and
tested headless; the first live run on the panel is the user's (§13.4). Where the design sections
below differ from what was built, an "As built" note says so. §14 is the user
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

1. `monitor = desc:Samsung Electric Company Odyssey G90XF, 3840x2160@60, …, stereo:sr` (Lua `stereo = "sr"`) turns an SR panel into a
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
can save. Quality: each eye gets about half of the panel's pixels in total, and the slanted lens
spreads that loss over both axes. So 1920x1080 per view, a quarter of the panel's pixels, is below
what an eye can receive, and the downscale costs some sharpness (an earlier version of this section
said half the panel in each axis, and that the downscale costs nothing; both were wrong).
`stereo_sr:view_scale = 1` restores full-resolution views, live (§5.9).

**On the panel (2026-12-25, 3840x2160@60 over HDMI):** the user found `view_scale = 1` noticeably
sharper than the recommended 0.5 for text beside 3D content. The default stays at the runtime's
recommendation: the GPU cost of 1 has not been measured on a quiet machine.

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
application that *renders a 3D scene* and wants to save fill rate: each eye gets about half of the
panel's pixels in total, with the loss spread over both axes by the slanted lens. It saves nothing
here, where the views exist anyway. The cost of the full-size input is memory and helper bandwidth: 66 MB per input slot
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
| version | u16 | protocol major (wire format), 1 |
| type | u16 | message type |
| size | u32 | payload bytes after the header (= packet length − 16) |
| seq | u32 | sender's sequence number (diagnostics only) |

then a payload serialized field by field, little-endian, no padding (never a `memcpy` of a struct;
the code is `src/output/srweave/SrWeaveProtocol.{hpp,cpp}`, shared verbatim by both processes and
unit-tested in `tests/output/SrWeaveProtocol.cpp`). Strings are u16 length + bytes, capped at 256.

Compatibility rules: a major version mismatch is refused (the helper sends `STATUS{FAILED,
VERSION_MISMATCH}` and closes). *As built (§13.7):* features within the major are a **revision**,
negotiated once: `HELLO.protoMin..protoMax` is the range of revisions the client speaks,
`STATUS.protocol` is the one the helper picked (the highest both speak, `negotiateRevision`), and
a range with nothing in common is the mismatch. Revision 1 is the Phase C protocol; revision 2 adds
`WEAVE_INPUT_UNCHANGED`. A revision-2 compositor works with a revision-1 helper (it just never sets
the flag), so a helper binary that was not rebuilt keeps working. Revision 3 adds `SET_ACT` and
`ACT_STATE` (§5.8). They are new message types rather than longer old ones, because a longer
`STATUS` or `SET_PARAMS` would make the other side's shorter one "truncated". Neither side sends them
below revision 3, so old and new binaries work together both ways: only the overrides are missing. Within a major version a payload may grow at the end: decoders read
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
| 7 `WEAVE` | C→H | frameId u64, inputId u32, outputId u32, layerId u32 (0 = none), flags u32 (`HAS_ACQUIRE_FENCE`, `LAYER_UNCHANGED`, rev 2: `INPUT_UNCHANGED`), originX/Y i32, targetPresentNs u64 (`CLOCK_MONOTONIC`, 0 = none) | acquire sync_file iff `HAS_ACQUIRE_FENCE` |
| 8 `WEAVE_DONE` | H→C | frameId u64, outputId u32, status i32, flags u32 (`HAS_RELEASE_FENCE`, `WOVEN`), cpuUs u32, horizonUs u32, tracking u16 | release sync_file iff `HAS_RELEASE_FENCE` |
| 9 `SET_LENS` | C→H | want u16 (`OFF`, `ON`) | 0 |
| 10 `SET_PARAMS` | C→H | mask u32, contrast f32, actMode u32, phaseAdjust f32, simulated viewer: enabled u16 + left/right xyz f32 | 0 |
| 11 `SHUTDOWN` | C→H | — | 0 |
| 12 `SET_ACT` (rev 3) | C→H | mask u32 (`MODE`, `STATIC`, `DYNAMIC`), mode u32 (`SrACTMode`), static f32, dynamic f32. The whole set: a clear bit means the runtime's own value | 0 |
| 13 `ACT_STATE` (rev 3) | H→C | known u32, refused u32 (same bits), in effect: mode u32, static f32, dynamic f32; the runtime's own: mode u32, static f32, dynamic f32. Sent once `READY` and when a value changes | 0 |

Session: `HELLO` → `STATUS` (repeated whenever state, lens or tracking changes) → one `FORMATS` per
supported (role, fourcc) once `READY` → `IMPORT_BUFFER`/`IMPORT_RESULT` for the rings → steady-state
`WEAVE`/`WEAVE_DONE` → `SHUTDOWN` or EOF. `caps` bits: `EXTERNAL_ROUTING`, `TARGET_TIME`,
`LATE_LATCH`, `COMPOSE`, `SYNC_FD_IMPORT`, `SYNC_FD_EXPORT`, `SIMULATED_VIEWER`, `LENS` (lens control
allowed by the command line — the compositor passes `--allow-lens`, the self-test does not).

The compositor never waits for a reply on the main thread. Each request it sends is bounded by the
rings (at most one outstanding `WEAVE` per output slot); replies are handled when the socket becomes
readable. *As built (§13.7):* one exception, bounded: a weaving frame waits up to
`stereo_sr:present_wait_us` for its own `WEAVE_DONE`, and stops waiting while the helper is late. The helper may block (it is single-purpose and single-threaded), but answers every `WEAVE`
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
whose fence has signalled (it polls it), so nothing blocks. Captures never read the scanout: every
monitor capture and mirror reads the monitor's mirror buffer, which a weaving frame fills with the
left eye by default (§13.6).

*As built (§13.7), replacing C1:* **same frame, by blit**, and **re-weave**. A weaving frame sends
its `WEAVE` right after the pack, waits (bounded) for the `WEAVE_DONE`, and draws the woven output
into the scanout buffer behind the helper's release fence as a **GPU** wait (`eglWaitSyncKHR` on the
imported sync_file). The frame's own render fence, which is the output's KMS in-fence, therefore
covers the weave, and the woven frame of tick N is on the panel at vblank N+1. A late helper means
the previous weave is shown (C1's behaviour, one refresh behind), and after three late answers in a
row the frame stops waiting until an answer arrives in time again. An undamaged weaving frame
composites nothing: it re-weaves the last packed input for the eyes' new position
(`WEAVE_INPUT_UNCHANGED`). C2's direct scanout of the woven buffer is not needed for the latency;
it would only save the 4K present blit.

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
"capture is one eye" rule. *As built:* yes, by default; `stereo_sr:capture` can also hand out both
eyes side by side or the woven image (§13.6).

### 5.4 Cursor, VRR, tearing, direct scanout

- **Cursor.** A HW cursor plane sits above the woven image and is split between the eyes (seen double
  or broken). The sr output is **software-cursor locked** while it weaves (reuses
  `CMonitor::updateStereoCursorLock`). The cursor is drawn into both panes at zero disparity (the
  existing stereo cursor rule) and is woven like any 2D pixel.
- **VRR** is forced off on the output while the weave path is active (the weaver's prediction and our
  target time assume a fixed refresh) and restored in bypass. *As built (`sr-vrr`, §5.6):* only
  with `stereo_sr:vrr_in_3d = false`, or on a monitor without VRR configured. By default VRR stays
  as configured in 3D and the weave is paced for it.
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
| VRR off | same as above, but only without VRR in 3D (§5.6) | `max(lens_off_delay_ms, 10 s)` after 3D was last wanted |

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
- **With the same-frame present and re-weave (§13.7).** The decision is two calls:
  `CWeaveController::beginFrame(want3D)` before tearing and direct scanout (whether the frame
  weaves, and the gate edge), then `frameKind(sceneChanged)` after `beginRender`, which turns a
  weaving frame into a full one or a re-weave. The gates read only the weave state (weaving, the
  lens request, the time of the last want), never the damage, so a re-weave frame, which clears its
  damage, holds them exactly as long as a full frame would and no longer. Weaving frames are
  scheduled every vblank instead of being damaged; that does not touch the release paths: the
  falling edge is queued from the lens-off frame's `framePresented`, and an idle hold runs out on
  the gate timer.

**VRR decision.** *As built (`sr-vrr`):* this paragraph is now the fallback. With VRR configured
for the monitor and `stereo_sr:vrr_in_3d` on (the default), VRR is never toggled at a 3D
transition at all (§5.6); what follows applies with `vrr_in_3d = false`, and on a monitor with VRR
off, where it changes nothing. VRR is not toggled on every 2D↔3D transition. A VRR change on a mode-1 (`vrr = 1`)
output is a commit of its own, and some drivers and panels hiccup or change brightness on it. So VRR
goes off at the start of the on delay — the commit lands on a 2D frame, before the first woven frame
— and comes back only 10 s (`SWeavePolicy::vrrHoldMs`, not an option) after stereo content was last
wanted. Watching a 3D film with short 2D interludes therefore never flips adaptive sync; leaving 3D
for good restores the user's VRR setting (`misc:vrr` or the rule's `vrr`) 10 s later. The
`ensureVRR` call is queued on the event loop, never made from the render path. With `vrr = 0` none of
this does anything.

`hyprctl monitors` shows the applied set as `srGates` (`none`, `vrr`, `cursor+scanout+vrr`, and
under VRR in 3D `cursor+scanout`) and the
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
  estimate). What we know better is the start of scanout; the adaptive horizon also covers the time
  the frame is lit, which ours leaves to `stereo_sr:predict_offset_us` (§5.7).

*As built (`sr-vrr`):* under VRR there is no vblank grid to predict from; §5.6 says how the target
is computed then. The helper side is unchanged and already per weave: `setTarget` runs
immediately before every `srWeaverWeave`, and `srWeaverSetLatency` switches the weaver's adaptive
horizon off (`sr_weaver.h`: the adaptive path, `srWeaverSetLatencyInFrames`, derives the horizon
from the application's own mean frame interval plus one refresh, and stays off until
`srWeaverSetLatencyInFrames` is called again, which nothing does). So a horizon that changes every
frame reaches the weaver as it is (§13.3b measures it).

Late latching stays enabled (runtime default) and `srWeaverWeaveSubmittedVulkan` is always called, so
queued frames re-sample the eyes. `WEAVE_DONE.horizonUs` reports `srWeaverGetLatency` so the
compositor log can show the horizon actually used.

### 5.6 VRR in 3D (`sr-vrr`, as built)

Before this, a weaving monitor forced VRR off. A weave follows the viewer's eyes, so the monitor
presented every vblank, and under VRR that would pin the panel at its maximum refresh anyway. Now,
when VRR is enabled for the monitor (the rule's `vrr`, else `misc:vrr`; `CMonitor::configuredVRR`)
and `stereo_sr:vrr_in_3d` is on (the default), VRR stays as the user configured it in 3D, and the
weave is paced for VRR:

1. **Content frames present at once.** A frame with damage (a game or video frame, a cursor move,
   an animation) composites both eyes, packs, weaves and presents right away, exactly as at a
   fixed refresh (§13.7). Under VRR the scanout follows that commit, so the panel's refresh follows
   the content.
2. **A re-weave only after a gap.** When no frame came for `1 / stereo_sr:vrr_min_hz` seconds
   (default 60 Hz, 16.7 ms), the monitor schedules a frame without damage, which is §13.7's
   re-weave of the last composite for the eyes' new position. The eye-tracking camera runs at
   60 fps, so re-weaving faster than that adds little. The rate is capped at the mode's refresh.
   It would also be raised to the panel's minimum VRR refresh, but the compositor does not know
   that: aquamarine reports only `vrr_capable` (the DRM connector property) and parses no range
   from the EDID (the display range limits descriptor or a DisplayID adaptive-sync block), and the
   kernel exposes amdgpu's `vrr_range` only in debugfs. So the clamp is to the mode's refresh only
   (`SrWeave::vrrWeaveHz` takes the minimum as an optional, for when it becomes known). Below the
   panel's minimum the panel repeats the last weave itself, which is harmless.
3. **Cost of a re-weave right before a content frame.** A re-weave that commits just before a
   content frame is ready makes that frame wait for the re-weave's scanout to start and for the
   panel's minimum frame interval: at most one interval at the mode's refresh (6.1 ms at 165 Hz,
   16.7 ms at 60 Hz). That is accepted. With the default 60 Hz minimum on a 60 Hz mode, every gap
   longer than a refresh is re-woven, so VRR there mostly removes the vblank quantization of
   content frames; on a 165 Hz mode it lets the panel run anywhere between 60 Hz and 165 Hz.

**Scheduling** (`CWeaveController::scheduleNextFrame`, called at `renderMonitor`'s tail where the
old per-vblank `scheduleFrame` was). While the output wants continuous frames (weaving or a
debounce running):
- at a fixed refresh, or when adaptive sync is not actually on (the driver refused it, a mode-2
  `vrr` monitor with nothing fullscreen, `vrr_in_3d = false`), it schedules a frame every vblank, as
  before;
- under VRR it schedules nothing for damage (damage schedules its own frame, as on any monitor)
  and arms one timer if it is idle. The timer reads the deadline when it fires: the start of the
  last frame (`beginFrame`) plus the interval. If a frame came in between it re-arms for the
  remaining time; if not, it schedules one frame and re-arms itself for one interval as a
  backstop (so a frame that never reaches the tail cannot stop the weave). One timer, never more
  than one scheduled frame, and nothing is re-armed per frame. A frame scheduled while one is in
  flight coalesces in aquamarine as before.

"VRR is on" is the output's committed `adaptiveSync`, or, for an output the user created
(headless, nested), Hyprland's own `m_vrrActive`, which is always true there; that is what lets the
container test pin the pacing. The gate timer, the lens-off frame and a lost helper are untouched:
they never depended on per-vblank frames (§5.4), the debounce frames are paced by the same timer,
and a lost helper ends `wantsContinuousFrames`, so the timer just stops re-arming. Captures keep
their rule (§13.6): while a copy buffer is needed every weaving frame composites, so the paced
frames are full ones. Nothing here waits on the CPU; the bounded `present_wait_us` wait is
unchanged, and no new work runs inside a `CScopedNormalPolicy` section (§15).

**Prediction.** The Linux runtime has no absolute target time (`srWeaverSetTargetTime` and
`srGetTimeUs` answer FUNCTION_UNSUPPORTED), so the helper turns `targetPresentNs` into
`srWeaverSetLatency(target − now)` right before each weave (§5.5). Under VRR "last vblank + one
refresh" means nothing: scanout starts as soon as the commit's GPU work is done, once the panel's
minimum frame interval has passed since the last scanout. So the target of a same-frame weave is
`max(now + L, lastScanout + 1/modeHz)` (`SrWeave::vrrTargetPresentNs`), where L is the measured
commit-to-scanout time: the time from a same-frame weave's send to the presentation timestamp of
its frame, averaged (1/8 weight, samples over 50 ms dropped, a frame that never presents measures
nothing). Until the first sample L is 0. A frame that shows the previous weave (the helper was
late) aims one re-weave interval later. `hyprctl monitors` shows L as `srVrrLatencyUs`.

**Gates.** `SWeavePolicy::vrrIn3D` makes `gatesFor` leave `noVRR` false, so `ensureVRR` applies the
user's setting throughout, weaving included, and the 10 s hold never starts; the gate set while
weaving is `cursor+scanout`. A live change of `vrr_in_3d` or `misc:vrr` is a gate edge like any
other: the next frame's `updateGates` queues `ensureVRR`.

**Fallback.** `stereo_sr:vrr_in_3d = false` restores the old behaviour exactly: VRR off from the
first frame that wants 3D until 10 s after the last, every-vblank pacing, the vblank-grid target.
It is the switch to use if the panel's firmware drops VRR, flickers or misbehaves while the lens
is on (unknown until tested on the panel, §13.4). Monitors with VRR off never see any of this.

Status: `hyprctl monitors` adds `srPacing` (`vblank` or `vrr`), `srVrrMinHz` (the clamped rate) and
`srVrrLatencyUs`; the `sr frames:` text line ends with `pacing vblank` or `pacing vrr (re-weave at
60 Hz or more, commit to scanout N us)`.

### 5.7 The prediction offset (`stereo_sr:predict_offset_us`)

**What it does.** The compositor aims each weave at the instant its scanout **starts**
(`CWeaveController::scanoutNs`: the next vblank at a fixed refresh, one refresh later when a frame
shows the previous weave, §5.6's estimate under VRR). `predict_offset_us` (signed µs, default 0,
−50000 to 100000) is added to that instant, in all of those cases, to give `targetPresentNs`
(`SrWeave::predictTargetNs`). The result is never earlier than now: a large negative offset is a
zero horizon. It is read per weave, so a change applies to the next one without restarting the
helper. It moves the prediction only. Pacing, the re-weave timer and `srVrrLatencyUs` do not use it.

**What the SDK says** (`/opt/leiasr/include/sr/sr_weaver.h`, 1.39.2):
- *Measured to.* `srWeaverSetLatency`: "how far into the future to predict the viewer's eye positions
  so that the interlaced image is correct at photon-emission time rather than at the time of the API
  call". The adaptive horizon (`srWeaverSetLatencyInFrames`) is the frame interval times the pipeline
  depth plus one refresh, which "accounts for half a frame of ready-to-presented delay plus half a
  frame for the average viewer position while the frame is lit". So the end point is the middle of
  the time the frame is lit, not the start of its scanout.
- *Measured from.* The API call; more exactly "a duration measured from an unspecified 'now'",
  because "the SDK samples its clock further down the weave". It is not the tracker sample's time.
- *Not consistent.* `srWeaverSetTargetTime` (not available on Linux) is described as the time the
  frame "reaches the panel", built from a "weave-to-scanout residual", which reads as scanout start.
  It also says that without a target time the two predictors (the lens one, and the one behind
  `srWeaverGetPredictedEyePositions`) differ "by a fixed 8.33 ms". It does not say which one is
  later. If the lens predictor already adds those 8.33 ms, the right offset is that much smaller
  than below.

**What theory predicts.** The offset from scanout start to the light the viewer sees:

| | 60 Hz | 120 Hz |
| --- | --- | --- |
| half a refresh: the SDK's "while the frame is lit" term alone | 8300 µs | 4200 µs |
| one refresh: scanout reaches mid-screen (about half a refresh), then the middle of the hold (half) | 16700 µs | 8300 µs |

LCD response and the monitor's own processing delay add to both and are not known. One refresh also
brings a weave sent right after a vblank to the horizon Leia's adaptive path would use (about 33 ms
at 60 Hz). An offset cannot remove everything: the top and bottom of the screen are lit about one
refresh apart, and the picture is held for a whole refresh while the eyes move on. Both errors
halve at 120 Hz. The offset is a time, not a fraction of a refresh, so tune it again after changing
the refresh rate.

**Tuning by eye.** In 3D, with the head tracked:
1. Show a **static, high-contrast 3D image** (white shapes on black, clear depth) full screen. Check
   that `srReweaves` rises, so the picture is only being re-woven. At a fixed refresh and offset 0,
   `srHorizonUs` should also stay close to one refresh from sample to sample. If it jumps between
   about 0 and about 16600 at 60 Hz, the vblank prediction itself is off by a refresh on some
   frames; that shimmers too and no offset fixes it, so report it instead.
2. Move the head side to side **steadily**, about 10 cm each way, one sweep a second. Keep the same
   motion for every value.
3. Set the offset live and compare 0, 8000, 16000 and 24000:

   ```sh
   hyprctl eval 'hl.config({ stereo_sr = { predict_offset_us = 8000 } })'
   ```

4. Too little: the image shimmers or doubles while the head moves, as if the 3D lags behind it. Too
   much: it overshoots, worst when the head stops or turns around, and it may tremble with the head
   still, because a longer prediction also amplifies tracker noise. Take the smallest value that
   removes the shimmer, then refine in steps of 2000.
5. Confirm with `hyprctl monitors`: `sr prediction: horizon N us, offset +8000 us`. The horizon
   should rise by the offset.
6. The value lasts until the next config reload. To keep it, put it in the config:

   ```lua
   if hl.features and hl.features.stereo_sr_predict then
       hl.config({ stereo_sr = { predict_offset_us = 8000 } })
   end
   ```

If no value helps, the horizon is not the cause of the shimmer.

**Status.** `srPredictOffsetUs` is the configured offset. `srHorizonUs` is the horizon of the latest
finished weave as the helper reports it (`srWeaverGetLatency` after the weave). **The result on the
panel is pending:** nobody has tuned this by eye yet, so the default stays 0.

### 5.8 Anti-crosstalk (`stereo_sr:act_mode`, `act_static`, `act_dynamic`)

**What it does.** Some of each eye's image leaks to the other eye and shows as a faint ghost, most
visible at hard edges with a large disparity. The weaver's anti-crosstalk filter (ACT) subtracts an
estimate of that leak. Three options override the runtime's settings; each defaults to "leave the
runtime's own value alone", and then nothing is ever set.

| option | default | range | meaning |
| --- | --- | --- | --- |
| `act_mode` | `"default"` | `"default"`, `"off"`, `"static"`, `"dynamic"` | `static`: the same correction everywhere; `dynamic`: also follows the tracked eyes |
| `act_static` | −1 | 0–0.5, negative = the runtime's own | the part of the leak that does not depend on the viewer; used in `static` and `dynamic` |
| `act_dynamic` | −1 | 0–0.5, negative = the runtime's own | the part that grows with viewing angle and distance, added to `act_static`; used in `dynamic` only |

The coefficients are fractions: 0.025 cancels 2.5%. The maximum, 0.5, is where each eye would get as
much of the other image as of its own, so there is nothing left to correct; useful values are far
below it. A coefficient does nothing while the mode in effect does not use it.

**What the SDK says** (`/opt/leiasr/include/sr/sr_weaver.h`, 1.39.2):
- "A configuration reload overrides whatever was set here. [...] an application that does customise
  it is expected to call this every frame." So the helper sets an overridden coefficient again before
  every weave (`CActControl::apply`). The mode has no such note; it is read before every weave and set
  only when it differs.
- The setters may return `SR_ERROR_FEATURE_NOT_SUPPORTED` "if the runtime's weaver does not expose the
  anti-crosstalk settings". A refusal is logged once, shown as `refused: ...`, and not tried again
  until the value changes. Weaving goes on.
- There is no setter for "the configured value". The helper reads each value right before it first
  overrides it, and sets that back when the option returns to its default. If the runtime reloads its
  configuration while an override is on, the value put back is the older one; restarting the helper
  (disable and enable the monitor) picks up the new one.

**Why `contrast` is not an option.** `srWeaverSetContrast` "adjusts the sharpness of the view
separation [...] 1.0 produces maximum view separation; 0.0 produces a flat (blended) image". By that
description, lowering it mixes the two views, which adds crosstalk. The header does not offer it as
headroom for the filter's clipping at black and white, so it is not exposed as a remedy for that.

**Live.** The options are read before every weave and sent ahead of it on the same socket, so a change
is in the next weave, without a helper restart, and a still picture shows it too (it is re-woven all
the time). While nothing on the monitor is in 3D there are no weaves, and a change waits for the next
one.

**Tuning by eye.** A third-party player's author reports that on their unit the ghost went away only
at 3 to 5 times the shipped correction (oku3d.com/testing; one unit). So try well above the default.

1. Use a mode that carries full RGB. 3840x2160 at 120 Hz through a DP 1.4-fed HDMI adapter was seen to
   add strong ghosting of its own, probably because it falls back to 4:2:0 chroma, which smears the
   weave's subpixels. No coefficient fixes that, and one tuned there is wrong elsewhere. Use 60 Hz
   on such a link.
2. Show a **3D still with hard edges and a large disparity**, bright on dark as well as dark on
   bright, full screen. Sit at the normal distance, in the middle, and keep the head **still**.
3. Read the runtime's own values from `hyprctl monitors`:
   `sr anti-crosstalk: mode dynamic (requested default, runtime's own dynamic), static 0.0250 (...)`.
   If the mode in effect is `off`, set `act_mode = "dynamic"` first.
4. Raise `act_static` in steps of the runtime's own value (2x, 3x, 4x, 5x), looking at the same edge:

   ```sh
   hyprctl eval 'hl.config({ stereo_sr = { act_static = 0.05 } })'
   hyprctl eval 'hl.config({ stereo_sr = { act_static = 0.075 } })'
   hyprctl eval 'hl.config({ stereo_sr = { act_static = 0.1 } })'
   hyprctl eval 'hl.config({ stereo_sr = { act_static = 0.125 } })'
   ```

   Stop where the ghost vanishes. Too much gives a **dark or inverted ghost** in its place, or crushed
   blacks and washed-out highlights: the filter cannot subtract below black. A ghost over pure black
   can stay for the same reason, so judge on mid-grey as well. Then refine in steps of 0.005.
5. Move to the side and further back. If the ghost returns there, raise `act_dynamic` the same way:

   ```sh
   hyprctl eval 'hl.config({ stereo_sr = { act_mode = "dynamic", act_dynamic = 0.03 } })'
   ```

6. To compare, turn the filter off, and go back to the runtime's own values:

   ```sh
   hyprctl eval 'hl.config({ stereo_sr = { act_mode = "off" } })'
   hyprctl eval 'hl.config({ stereo_sr = { act_mode = "default", act_static = -1, act_dynamic = -1 } })'
   ```

7. A value set this way lasts until the next config reload. To keep it:

   ```lua
   if hl.features and hl.features.stereo_sr_act then
       hl.config({ stereo_sr = { act_static = 0.1 } })
   end
   ```

If `off` and a high coefficient look the same, the runtime is not applying the values: report that
together with the `sr anti-crosstalk:` line.

**Status.** For each value `hyprctl monitors` shows what is in effect (from the runtime's getters),
what is requested, and the runtime's own. The line ends in `ok`, `unknown` (nothing reported yet),
`refused: ...`, or `helper too old` (a helper from before revision 3: rebuild it). **The result on the
panel is pending:** nobody has tuned this by eye yet, and the calls into Leia's runtime have only been
compiled, not run.

### 5.9 Changing the view size live (`stereo_sr:view_scale`)

Until 2026-12-26 the option was read only when the rings were built, so a change showed only after
the helper restarted. Now it applies live, under the same helper process.

Only the three **inputs** depend on it. The woven outputs are the panel's size and stay, so the last
woven frame keeps showing during the switch.

1. At the start of every frame, and when the config was refreshed (an idle 2D output renders no
   frames), the controller compares the pane size the option implies with the one in use. The same
   size, for example after a reload, builds nothing.
2. A new size allocates and imports three new inputs next to the old ones. Weaving goes on from the
   old ones meanwhile.
3. The first frame after the last `IMPORT_RESULT` weaves from the new ones. They hold no picture yet,
   so that frame composites both eyes, even over a still scene: it never re-weaves the old input.
4. An old input is released (`RELEASE_BUFFER`) once the helper has answered the weave that reads it
   and that weave's fence has signalled.

At most one set is in flight. A run of changes builds the first size, drops it if another is wanted
by the time it is imported, and then builds the last. Memory peaks at two sets of inputs.

If the new inputs cannot be allocated or imported, the panel stays in 3D at the previous size, with a
warning in the log (`the helper cannot use … per eye, staying at …`). That size is not tried again
until another one was wanted, and a helper started in the meantime gets the size that worked.

The decision is `SrWeave::CPaneSwitch` (gtested). There is no protocol change: `IMPORT_BUFFER` and
`RELEASE_BUFFER` exist since revision 1 and every weave names its input, so an older helper works too.

```sh
hyprctl eval 'hl.config({ stereo_sr = { view_scale = 1 } })'   # full resolution per eye
hyprctl eval 'hl.config({ stereo_sr = { view_scale = 0 } })'   # the runtime's recommendation
hyprctl monitors | grep 'pane'                                 # "pane 3840x2160 of 3840x2160"
```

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
  both directions. With the same-frame present (§13.7) the first weaving frame normally shows its
  own weave, so the lens request goes out one refresh earlier.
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
- **Import fails.** The rings are rebuilt once as LINEAR. Aquamarine allocates LINEAR only for a
  buffer marked both `multigpu` and `scanout` (it then leaves `GBM_BO_USE_SCANOUT` off). The first
  version set `multigpu` alone, so its retry allocated the same tiled buffers again; fixed with the
  capture work (§13.6), whose test depends on the retry. Inputs that fail to import during a live
  `view_scale` change are dropped instead, and the previous size stays (§5.9).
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
hl.monitor({ output = "desc:Samsung Electric Company Odyssey G90XF", mode = "3840x2160@60", position = "2560x0", scale = 1.5, stereo = "sr" })
-- legacy token form, same parser: monitor = desc:Samsung Electric Company Odyssey G90XF, 3840x2160@60, 2560x0, 1.5, stereo:sr
```

New options, section `stereo_sr` (`MS<…>("stereo_sr:…")` in `ConfigValues.cpp`, read on the main
thread into atomics — no string reads on a hot path):

*As built*: thirteen options. The delays, `capture` (§13.6), `present_wait_us` and `reweave`
(§13.7), `vrr_in_3d` and `vrr_min_hz` (§5.6), `predict_offset_us` (§5.7), `act_*` (§5.8) and
`view_scale` (§5.9) are read every frame and apply live; `helper` applies at the next spawn.

| option | type | default | meaning |
|---|---|---|---|
| `helper` | string | `""` | helper binary. Empty = `${CMAKE_INSTALL_FULL_LIBEXECDIR}/hypxrland/hypxr-srweave` (compiled in), else `<dir of the running Hyprland>/tools/hypxr-srweave/hypxr-srweave` (a build tree) |
| `lens_on_delay_ms` | int | 250 (0–10000) | hysteresis, §6 |
| `lens_off_delay_ms` | int | 1500 (0–60000) | hysteresis, §6 |
| `view_scale` | float | 0.0 (0–1) | per-eye view size as a fraction of the panel; 0 = the runtime's recommendation (§2.1). Applies live (§5.9) |
| `capture` | `2d` \| `sbs` \| `woven` | `2d` | what screenshots, screen sharing and mirrors of the panel get while it weaves (§13.6) |
| `present_wait_us` | int | 4000 (0–16000) | how long a weaving frame waits for its own weave before it shows the previous one; 0 = always the previous one (C1, one refresh behind) (§13.7) |
| `reweave` | bool | true | an undamaged weaving frame re-weaves the last composite instead of compositing both eyes again; false = the Phase C behaviour (§13.7) |
| `vrr_in_3d` | bool | true | with VRR enabled for the monitor, keep it on in 3D and pace the weave by content plus `vrr_min_hz`; false = VRR off in 3D and for 10 s after (§5.6) |
| `vrr_min_hz` | int | 60 (1–1000) | with VRR on in 3D, re-weave when no frame came for 1/this seconds; capped at the mode's refresh (§5.6) |
| `predict_offset_us` | int | 0 (−50000–100000) | added to the instant the weave predicts the eyes for, which is otherwise the start of scanout (§5.7) |
| `act_mode` | `default` \| `off` \| `static` \| `dynamic` | `default` | the weaver's anti-crosstalk mode; `default` = the runtime's own (§5.8) |
| `act_static` | float | −1 (−1–0.5) | the viewer-independent anti-crosstalk coefficient, a fraction; negative = the runtime's own (§5.8) |
| `act_dynamic` | float | −1 (−1–0.5) | the viewer-dependent anti-crosstalk coefficient, a fraction; negative = the runtime's own (§5.8) |

Designed, not built yet: `contrast` (`srWeaverSetContrast`; §5.8 says why not), `phase_adjust`
(`srWeaverSetPhaseCenterAdjust`, 0.5 swaps the eyes), `notify` (the failure notification is built,
always on and rate-limited; there is no option to turn it off).

A separate **wiki PR** is needed for `stereo = "sr"` and the `stereo_sr` section (AGENTS.md review
rule). *As built*, `hyprctl monitors` shows these for sr monitors only, as flat fields after the
`stereo*` fields rather than an `sr` object:
- JSON: `srHelper` (stopped/starting/ready/backoff/disabled), `srHelperPid`, `srHelperState` (the
  helper's own state), `srWeaving`, `srLensRequested`, `srLens` (what the helper reports),
  `srTracking`, `srPane`, `srPanel`, `srLosses`, `srGates` (§5.4 as built); since §13.7 also
  `srProtocol` (the negotiated revision), `srFramesWoven`, `srSameFrame`, `srReweaves` (counters
  since the monitor came up), `srLateStreak` and `srRttUs` (the latest `WEAVE` → `WEAVE_DONE`); since
  §15 `srHelperSched` (the helper's live scheduling); since §5.6 `srPacing`, `srVrrMinHz` and
  `srVrrLatencyUs`; since §5.7 `srPredictOffsetUs` and `srHorizonUs`; since §5.8 `srActStatus` and,
  for each of `srActMode`, `srActStatic` and `srActDynamic`, the value in effect, `...Requested` and
  `...Own` (`null` or `unknown` where there is none);
- text: one `sr:` line with the same information plus the last loss reason, an `sr frames:` line
  with the counters, and an `sr prediction:` line with the horizon and the offset, and an `sr anti-crosstalk:`
  line (§5.8).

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
     desktop mostly does not, so the last input slot can be woven again. **Done (§13.7).**
   - (b) a direct pack from a solitary fullscreen SBS client buffer into the weave input, skipping
     both composites. This is the game and mpv case.
   - (c) C2: present by direct scanout of the woven buffer. The latency half is done without it
     (§13.7: same frame by blit); what is left is the 4K blit.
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
| VRR in 3D (§5.6): the VRR-less gate set, content-paced scheduling with the minimum-rate timer, the VRR target time | `WeaveState` (`vrrWeaveHz`, `vrrReweaveWaitUs`, `vrrTargetPresentNs`, `vrrUpdateLatencyNs`), `CWeaveController::scheduleNextFrame/onPacingTimer`, `CMonitor::configuredVRR`, `stereoSrVrrIn3D` |
| captures of a weaving monitor (§13.6): `stereo_sr:capture`, the mirror copy of a two-eye frame | `render/OpenGL.cpp` (`saveStereoSrMirror`), `output/srweave/WeaveState.{hpp,cpp}` (`captureModeFor`), the fake's `pattern` mode, `stereoSrCaptureIsNotWoven` |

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

§13.7 changed steps 3–5; the frame as built now is in §13.7.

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
- **Captures (§13.6), 2026-12-25, branch `sr-capture`:** gtests 1954/1954 (new: SrWeaveCapture, 2).
  In the container (`HYPXR_CTR_SUFFIX=-srcap scripts/xr-container.sh test --full --build --gpu amd
  stereo…`), all 17 `stereo*` cases pass, including the new `stereoSrCaptureIsNotWoven`. Its probes
  over wlr-screencopy, with the fake in `pattern` mode and a window painted red/green over
  blue/yellow (left/right halves):
  - 2D reference: the left eye, red/red over blue/blue, flat;
  - weaving, `capture = "woven"`: the fake's magenta/green columns, which shows the woven image
    really was on screen;
  - weaving, `2d`: red/red over blue/blue again, flat, 1920x1080;
  - weaving, `sbs`: red in the left half, green (the right eye) in the right half;
  - a 2D frame straight after a woven capture: the reference again, no stripes.

  The same probe on the base commit, with only the fake's pattern mode and the LINEAR-retry fix
  added, captured green/green over yellow/yellow while weaving: the right eye, with no stripes. That
  is the finding of §13.6 (the capture was never the woven image). The `pattern` mode also found
  the dead LINEAR retry (§7 as built).
- **Integration of captures (§13.6) with the same-frame present and re-weave (§13.7), 2026-12-25,
  branch `sr-integrate`:** the capture copy moved after the GPU wait on the helper's release fence
  (§13.6 as built). gtests 1963/1963. Real-helper selftest on the AMD node (headless, no lens):
  7680x2160 input, 299 re-weaves after one fresh frame, `WEAVE_DONE` p50/p95 464/877 µs, release
  fence 1969/3419 µs, 299/300 in a 4 ms budget; 3840x1080 alternating, 421/544 µs fresh and
  423/554 µs re-weave, 300/300 in budget; woven classification as in §12. In the container (`-sri`,
  `--gpu amd`), 17 of the 18 `stereo*` cases pass. `stereoTaggedWindowSamplesOneHalfPerPane` case 5
  fails, both after the other stereo cases and run first on its own, so it is not order-dependent;
  it runs no SR code. `stereoSrSameFrameAndReweave` gained a mirror of the weaving monitor (a copy
  buffer every frame, as a capture needs): 120/120 same-frame, 0 re-weaves. The case used to fail
  when run first in a fresh compositor: the "started without start-hyprland" toast damaged the
  monitor every frame, so nothing re-wove; it now dismisses notifications first. The full non-XR
  suite on a rebuilt 0.57.2 image aborts in the master cases (`masterDropAtCursor`, a `stoi` on a
  missing `at:`) on the base commit as well (there at `centerMasterColumnResize`); its failures are
  layout and focus cases that also fail or flip on the base, and none involves an SR monitor.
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

### 13.3b Test results, `sr-vrr` (2026-12-25)

- **gtests, host:** 1997/1997 (7 new):
  - `SrWeaveVrrGates.*` (2): the gate set under VRR in 3D is `cursor+scanout` while weaving and
    `none` right after the off delay, with no VRR deadline; with `vrrIn3D` false it is the old set;
  - `SrWeaveVrr.*` (4): the rate clamp (mode cap, a known panel minimum raises it, an unknown one
    does not), the re-weave deadline from the last frame (a frame in between moves it; due within
    250 µs), the VRR target time (commit + latency, never before last scanout + one mode period),
    the latency average (first sample, 1/8 weight, outliers dropped);
  - `ConfigLuaFeatures.stereoSrVrrIsAdvertised`: the documented guard sets both new options.
- **Real-helper selftest** (`hypxr-srweave-selftest --render-node /dev/dri/renderD129 --input
  3840x1080 --frames 300 --horizons-us 3000,6060,12000,16667,33333`; real weaver, headless, no lens,
  simulated viewer, NVIDIA guard clean). Each weave asked for a different horizon, as VRR pacing
  does; the horizon the weaver reported using (`srWeaverGetLatency`, in `WEAVE_DONE.horizonUs`)
  followed every request, 300/300 within 1 ms below it, which is the IPC time between the send and
  the helper's `setTarget`:

  | requested µs | weaver used, p50 / min / max µs |
  | --- | --- |
  | 3000 | 2780 / 2680 / 2947 |
  | 6060 | 5905 / 5730 / 6016 |
  | 12000 | 11831 / 11675 / 11966 |
  | 16667 | 16494 / 16346 / 16623 |
  | 33333 | 33140 / 33002 / 33281 |

  `WEAVE_DONE` p50/p95 465/737 µs, release fence 1821/2242 µs, output classified woven. So the
  per-weave latency reaches the weaver unchanged and nothing adaptive overrides it.
- **hyprtester, in the container** (`HYPXR_CTR_SUFFIX=-srv scripts/xr-container.sh test --full
  --build --gpu amd`, all 19 `stereo*` cases plus `realtimeSchedulingStatus` and
  `processSpawning`): 21/21 pass, `stereoTaggedWindowSamplesOneHalfPerPane` included this time.
  The new `stereoSrVrrIn3D` (headless 1920x1080@60 SR output, fake helper, one still `stereo sbs
  always` window, `misc:vrr = 1`, `vrr_min_hz = 30`) measured, over 2 s each:

  | configuration | woven frames/s | re-weaves | `srPacing` | `srGates` |
  | --- | --- | --- | --- | --- |
  | VRR in 3D, still scene | 30.0 | 58 of 60 | `vrr` | `cursor+scanout` |
  | VRR in 3D, cursor moving (damage) | 59.6 | — | `vrr` | `cursor+scanout` |
  | VRR in 3D, mirrored (a copy buffer every frame) | 30.0 | 0 | `vrr` | `cursor+scanout` |
  | `vrr_in_3d = false` | 60.0 | 120 of 120 | `vblank` | `cursor+scanout+vrr` |
  | `misc:vrr = 0` | 60.0 | 119 of 120 | `vblank` | `cursor+scanout+vrr` |

  `vrr_min_hz = 500` reads back as `srVrrMinHz 60.00` (the mode cap). Leaving 3D under VRR goes to
  `srGates none` within the off delay, with no 10 s VRR stage. The headless output has no adaptive
  sync of its own and still waits for its 60 Hz tick after a scheduled frame, so a minimum rate
  that is not a divisor of 60 Hz rounds down to one there (45 Hz would show as 30); on a real VRR
  panel the scanout follows the commit. The headless outputs count as VRR through Hyprland's
  `m_vrrActive` (§5.6), so the real `adaptiveSync` commit path and `hyprctl monitors`' `vrr: true`
  are for the live test.
- **Not testable here:** whether the Odyssey keeps VRR with the lens on, the panel's real refresh
  under the pacing, the measured commit-to-scanout time on DRM, and how games feel. All of it is
  §13.4 step 7e.

### 13.3c Test results, `sr-predict` (2026-12-25)

- **gtests, host:** 2000/2000 (3 new): `SrWeavePredict.*` (2: the offset is signed microseconds, 0
  changes nothing, never before now, applies on top of the VRR target) and
  `ConfigLuaFeatures.stereoSrPredictIsAdvertised`, which also runs §5.7's tuning command through the
  `eval` that `hyprctl eval` uses.
- **hyprtester, in the container** (`HYPXR_CTR_SUFFIX=-srp`, `--gpu amd`): the 20 `stereo*` cases,
  19 pass; `stereoTaggedWindowSamplesOneHalfPerPane` failed (the known flake, §13.3a) and passed in a
  second run with the two extended cases. The fake helper now reports target minus arrival time as
  its horizon, sampled 12 times per row:

  | path (60 Hz headless) | offset 0 | +40000 µs | −50000 µs |
  | --- | --- | --- | --- |
  | same frame | 0–16408 | 39935–56092 | 0 |
  | one behind | 16671–33231 | 56640–73189 | — |
  | VRR, 30 Hz minimum | 270–466 | 40259–40542 | — |

  The helper PID does not change. Under VRR the re-weave rate (30.0/s and 29.5/s) and
  `srVrrLatencyUs` (458 and 467 µs) are the same with and without the offset. The wide fixed-refresh
  range is the headless output: its frames start at about the moment it calls a vblank, so "the next
  vblank" is either now or a refresh away.
- `hyprctl eval` from the command line, against the nested compositor: `ok`, and both `hyprctl
  monitors` forms show the new offset. 200000 is refused with the maximum in the message.
- **Not testable here:** what the offset looks like on the panel (§5.7).

### 13.3d Test results, `sr-act` (2026-12-26)

- **gtests, host:** 2011/2011 (11 new): `SrWeaveAct.*` (8: clamping, the negative and non-finite
  cases, set again on every weave, restore, a runtime that refuses, the `hyprctl` text),
  `SrWeaveProtocol.ActMessagesRoundTrip` and `OlderMessagesKeepTheirRevision2Layout`, and
  `ConfigLuaFeatures.stereoSrActIsAdvertised`.
- **hyprtester, in the container** (`HYPXR_CTR_SUFFIX=-sract`, AMD): the 20 `stereo*` cases, 19 pass.
  `stereoTagDispatch` failed once (a `hyprctl` read of the active window came back empty) and passed
  three times out of three on its own. The new `stereoSrAntiCrosstalk` passed all four runs. Its fake
  helper runs the same `CActControl` as the real one, over a pretend runtime that drops the
  coefficients every 30 weaves.
- **Old and new binaries together**, in a nested compositor with a stereo window, both built from
  source at 6f1119492 and at this change:

  | compositor | helper | revision | result |
  | --- | --- | --- | --- |
  | new | old | 2 | weaves at 60 Hz, no loss, same PID throughout; `helper too old` |
  | old | new | 2 | weaves at 60 Hz, no loss, same PID throughout; the options do not exist |

- §5.8's commands were run with `hyprctl eval` against the nested compositor: all `ok`, each value
  shown in effect, and the last one back at the runtime's own values.
- **Not testable here:** the calls into Leia's runtime (compiled only) and what they look like.

### 13.3e Test results, live `view_scale` (2026-12-26)

- **gtests, host:** 2016/2016 (5 new, `SrWeavePaneSwitch.*`).
- **hyprtester, in the container** (`HYPXR_CTR_SUFFIX=-sract`, AMD): the new `stereoSrViewScaleLive`
  passed all 10 runs. On a 1920x1080 fake panel the pane goes 960x540 → 1920x1080 → 960x540 on a
  still scene, with the same helper PID, no loss and the lens on; also in 2D, over 41 changes in a
  row, while an earlier import is in flight, and with a size the helper refuses. The main sequence
  runs with a revision-2 helper as well. The fake helper exits on a weave that names a released
  buffer and on a leaked set, so the unchanged PID covers both.
- The other `stereo*` cases, one run: 20 of 21 pass. `stereoWindowRules` is flaky: a new kitty window
  sometimes opens maximized. The base ca381a852 fails it in the same way in the same container.
- **In a nested compositor at 3840x2160@60**, fake helper, 12 switches between 0.5 and 1 per helper:
  the longest gap between two woven frames was 18–29 ms (17–18 ms without a switch; 48 ms for the
  very first switch), and the new size was in use 9–28 ms after the command (68 ms for the first).
  The compositor's dma-buf count was the same after every switch. A fake helper built from 6f1119492
  (revision 2) did the same with no change to it.
- **Not testable here:** the real helper's Vulkan import of the new inputs, whether Leia's weaver
  takes the size change without a visible glitch, and the GPU cost of `view_scale = 1`.

### 13.4 Live test plan (user present, on the panel)

**Passed on the panel, 2026-12-25**, build 6f1119492 at 3840x2160@60 over HDMI:
- 3D full screen and in a tiled window, and two 3D windows;
- the cursor and a menu over 3D: each appears once;
- `grim` capture;
- lock and unlock;
- moving a 3D window between outputs;
- USB unplug and replug, with the same helper PID;
- five helper kills in a row: the first recovery took 0.6 s, then the backoff of 1, 2, 4 and 8 s.

**Not tested yet:** DPMS off/on, a screen share across 2D/3D switches, a game under load, VRR, and the
live `view_scale` change (§5.9), which came after that build.

Deploy:
1. Integrate the `stereo-sr` commits onto `hypxrland-0.57.2` (the fishfood track), then in the
   fishfood worktree run `~/code/hypxrland/scripts/fishfood.sh update`.
2. `fishfood.sh update` builds only `Hyprland` and `hyprctl`, so build the helper once more:
   `flock -w 7200 /tmp/hypxrland-build.lock cmake --build ~/code/hypxrland/build --target hypxr-srweave -j8`.
   srSDK is found system-wide at `/usr/lib/cmake/srSDK`. The compositor finds the helper next to its
   binary at `~/code/hypxrland/build/tools/hypxr-srweave/hypxr-srweave`, so there is nothing to
   install and no `stereo_sr:helper` to set.
3. Close any other SR application first (Leia's samples, the cube): their lens votes count too.
4. Config: on the Odyssey's rule, matched by its description rather than its port (§14), add
   `stereo = "sr"`, keeping the native mode:
   `hl.monitor({ output = "desc:Samsung Electric Company Odyssey G90XF", mode = "3840x2160@60", position = "2560x0", scale = 1.5, stereo = "sr" })`
   (classic form: `monitor = desc:Samsung Electric Company Odyssey G90XF, 3840x2160@60, 2560x0, 1.5, stereo:sr`).
   A reload is enough, no relog needed for the rule itself; the fishfood binary needs the relog in
   step 1. The monitor still shows up as `DP-4` in `hyprctl monitors` and the log below.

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
   `stereo_sr:view_scale = 1` versus `0` is the A/B for text sharpness. It applies live (§5.9): the
   picture should change sharpness with no flash, no lens toggle and the same PID in `hyprctl monitors`.
7. Close or move the content off DP-4: after about 1.5 s you should see 2D and the lens off, with
   `lens OFF (a 2D frame on screen)` in the log, then `self-gates cursor+scanout -> none` when VRR
   is on for DP-4 (VRR in 3D, §5.6). With VRR off for DP-4, or `stereo_sr:vrr_in_3d = false`, it is
   `self-gates cursor+scanout+vrr -> vrr` and, 10 s later, `self-gates vrr -> none`.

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
7e. **VRR in 3D** (§5.6; needs VRR on for the Odyssey: `misc:vrr = 1`, or `vrr = 1` on its rule).
    1. With 3D on, `hyprctl -j monitors` on DP-4 shows `"vrr": true`, `"srGates": "cursor+scanout"`
       and `"srPacing": "vrr"`. The log shows no `self-gates` line with `vrr` in it: VRR is not
       touched at the lens switch.
    2. Idle weave rate: with the desktop still and 3D on, read `srFramesWoven` twice 10 s apart
       (`hyprctl -j monitors | grep srFramesWoven`). The difference should be about 600 (60 Hz, the
       default `vrr_min_hz`), not the mode's refresh × 10 (1650 at 165 Hz). At a 60 Hz mode both are
       600; compare with `vrr_min_hz = 30` (about 300). The panel's OSD refresh counter, if the
       Odyssey has one, should drop to about the same rate. Also note `srVrrLatencyUs` (the measured
       commit-to-scanout time; expect a few ms).
    3. A game below 60 fps (cap it at 45 with MangoHud or the game's limiter) and one above (90 or
       120 at a 165 Hz mode), both with their `stereo` rule, so they are woven. Both should feel as
       smooth in 3D as in 2D with VRR, with no judder and no flicker. Eye motion (move your head
       sideways) should not look steppy during slow content; that is the 60 Hz re-weave.
    4. Watch for the panel dropping VRR, flickering or blanking when the lens switches on with VRR
       on. If it does, set `hl.config({ stereo_sr = { vrr_in_3d = false } })`: that is the old path
       (`vrr` goes `false` on entering 3D, stays `false` for 10 s after leaving it, then returns to
       `true`; `srPacing` `vblank`). Report which behaviour the panel needs.
7f. **The failure notification.** Without touching the lens: set `stereo_sr:helper` to a path that
    does not exist and reload. One notification (`Glasses-free 3D on DP-4: the weave helper keeps
    failing (cannot start …)`) should appear once, not every retry. Set it back (`""`) and reload.

Same-frame present and re-weave (§13.7):
- With 3D on and the desktop still, `hyprctl monitors` shows the `sr frames:` line with `woven`
  and `same frame` rising together at the refresh rate and `re-weaves` close to them, and
  `last answer` about 300 µs. Moving the mouse or playing a video drops the re-weave rate (those
  frames composite).
- Judge latency against Phase C by moving a stereo window or the cursor quickly with
  `stereo_sr:present_wait_us = 4000` versus `0` (0 is the old one-refresh-behind path), and with
  `stereo_sr:reweave = false` (always composite). The weave's prediction horizon is now about one
  refresh, not two; the helper log's `horizon` should show about 16 ms at 60 Hz.
- If the 3D shimmers while the head moves over a still picture, tune `stereo_sr:predict_offset_us`
  as in §5.7 and report the value that looks best and the refresh rate.
- If a still 3D picture shows faint ghosts of the other eye's image with the head still, tune the
  anti-crosstalk as in §5.8 and report the values, the runtime's own ones and the video mode.
- Watch for anything stale or torn under head motion with the desktop still (a re-weave shows the
  last composite for the new eye position; nothing else should move).
- At 165 Hz over DP, if the helper misses the 4 ms budget, `late in a row` appears on the
  `sr frames:` line and the frames fall back to one behind. Report the `last answer` figure.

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
    - disable 3D on the Odyssey's rule (`stereo = "off"`): the helper exits (`SHUTDOWN` in the log) and the
      lens goes off;
    - relog: no helper left over (`pgrep -a hypxr-srweave` lists only the new one).

Captures while 3D is on (§13.6; keep the stereo content on DP-4 and the lens on throughout):
12. Screenshot the panel: `grim -o DP-4 ~/sr-2d.png` (or Omarchy's screenshot of that output).
    Expected: an ordinary 2D image of the desktop at 3840x2160, the stereo window as its **left eye**
    only. No fine stripes or moiré anywhere. Also try a region (`grim -g "$(slurp)"`) that covers the
    window.
13. Screen-share the panel: share DP-4 from a browser (for example a Meet/Jitsi test call, or
    `https://webrtc.github.io/samples/src/content/getusermedia/getdisplaymedia/`) through XDPH, and
    look at the preview. Expected: the same 2D image, live. Then close the stereo window while
    sharing. After the 1.5 s off delay the panel goes 2D, and the shared image must not jump (it
    was the left eye all along) or keep any stripes.
14. `hl.config({ stereo_sr = { capture = "sbs" } })`, then repeat step 12. Expected: the same size
    image with the left eye in the left half and the right eye in the right half, both squeezed
    horizontally (half-SBS). A 3D player in hSBS mode should play a recording of it in depth.
15. `capture = "woven"`, then repeat step 12. Expected: the lenticular stripes, as the panel scans
    them out (only useful for debugging the weave). Put `capture` back to `"2d"` afterwards.
16. Color picker: `hyprpicker` on DP-4 shows its frozen 2D screenshot over the panel and picks from
    it. It covers the stereo window, so the lens goes off after the off delay; that is expected.

### 13.5 Known limitations

- ~~**The second composite is paid on every weaving frame**, even an undamaged one.~~ Fixed in
  §13.7: an undamaged weaving frame re-weaves the last composite. A damaged weaving frame still
  composites both eyes in full (the pack copies whole panes), so a playing video or a game pays two
  composites every frame; that is §11 item 4 (b) and (d).
- ~~**The woven output is one refresh behind.**~~ Fixed in §13.7: a weaving frame shows its own
  weave, unless the helper misses `stereo_sr:present_wait_us`.
- **A weaving frame waits on the CPU for the helper's answer** (§13.7: about 0.3 ms, bounded by
  `present_wait_us`, and skipped while the helper is late). It is the one place the compositor
  waits for the helper.
- **The woven frame is still blitted** into the scanout buffer (a 4K copy per weaving frame), not
  scanned out directly (C2, §11 item 4 (c)).
- **The weave now sits inside the frame's GPU time** (about 1.7 ms at 4K on the 890M): the flip
  waits for it. That is fine at 60 Hz, but tight at 165 Hz on a frame that also composites both
  eyes. `present_wait_us = 0` restores the pipelined Phase C timing.
- **No re-weave while the output is mirrored or captured through a copy FB** (`needsACopyFB`).
  Every frame composites both eyes then, so the capture stays fresh.
- **The same-frame path needs `EGL_ANDROID_native_fence_sync`.** Without it, frames are shown one
  refresh behind, as in Phase C. It has not been verified on NVIDIA (§13.7).
- **The self-gates** (software cursor, no direct scanout or tearing) hold only while the monitor
  weaves, from the start of the on delay until the lens is withdrawn and the off delay has passed
  (§5.4 as built). In 2D the monitor is a plain monitor. Not verified on the panel yet (§13.4 steps
  7a–7e).
- **VRR in 3D** (§5.6) is on by default where VRR is configured. Not verified on the panel: whether
  the Odyssey keeps VRR with the lens on is unknown, hence the `stereo_sr:vrr_in_3d = false`
  fallback, with which VRR is off in 3D and comes back 10 s after stereo content was last wanted
  (the hold is fixed, not an option). The minimum weave rate is clamped to the mode's refresh only:
  the panel's VRR range is not known to the compositor. A re-weave just before a content frame can
  delay that frame by up to one refresh interval of the mode. Moving the cursor is damage, so it
  presents at up to the mode's refresh, as on any monitor.
- **A stereo-declared window is never scanned out directly** on an SR monitor, even in 2D, because
  its 2D picture is the left eye.
- **Captures of a weaving SR monitor are one eye by default** (the left), not the 3D picture. Set
  `stereo_sr:capture = "sbs"` to record both eyes as half side-by-side (§13.6). Window captures
  always show the window's left eye.
- **Only the native mode, unrotated, can weave.** Any other mode stays 2D with one warning, and a
  rotated output drops to `stereo off`.
- **Depth tiers never render on an SR monitor.** The lens is for stereo content, and a depth
  desktop would hold it on.
- **`view_scale` cannot fix everything:** each eye still gets only about half of the panel's pixels
  (§2.1), so text in 3D stays softer than in 2D at any scale.
- **One SR panel:** no connector check, and two `stereo:sr` rules are untested.
- **Notifications:** one toast per run of helper failures, at most every 5 minutes, with no option to
  turn it off. No `contrast`/`phase_adjust` options yet.
- **A SIGKILLed helper relies on the SR service** to drop its lens vote (§13.4 step 10).

### 13.6 Captures of a weaving monitor (`stereo_sr:capture`)

**The pictures a weaving frame has.** A frame that weaves composites the desktop twice, at the
monitor's full pixel size (the renderer has no per-pane scale):
1. **pane 0**, the left eye, kept in `stereoPaneFBs[0]`. Everything 2D is identical in both eyes, so
   this is the full-resolution 2D desktop. Stereo windows show their left half, through the per-window
   crop. It is also exactly what a *2D* frame of the same monitor shows: a render outside the pane loop
   crops stereo windows to eye 0.
2. **pane 1**, the right eye, the composite still in `currentFB` when `end()` runs. This is the
   "second composite" of §13.5.
3. **the weave input**, both panes scaled side by side into `2·PW x PH` (3840x1080 by default). It is
   a GBM dma-buf the compositor renders into but never samples.
4. **the woven output slot** from the helper, panel-sized, blitted into the scanout.

So a full-resolution 2D composite already exists on every weaving frame: pane 0. Capturing it costs
nothing extra. That is the first choice in the preference order, and the default.

**What captures read.** No capture path reads the scanout. Every monitor and region capture goes
through `CScreenshareFrame::renderMonitor`, which draws the monitor's **mirror buffer**
(`CMonitorResources::mirrorFB`, monitor pixel size and format). That covers wlr-screencopy (grim,
grim + slurp, hyprpicker), ext-image-copy-capture output sources, and XDPH screen sharing through
either. `mirror` rules of other monitors (`renderMirrored`) read the same buffer. `end()` fills it
(`saveBufferForMirror`) only while something needs it (`needsACopyFB`: a capture session or a
mirror). Window captures (hyprland-toplevel-export, ext-image-copy-capture toplevel sources) and
workspace captures render the window or workspace again. They never touch the mirror or the
scanout, and the stereo crop gives them the window's left eye. The hyprshare plugin only redirects
which window or monitor is shared; it reads no pixels.

**Before this change.** The mirror copy of a weaving frame came from `currentFB`, which is **pane
1, the right eye**. It was not the woven image, as §5.3 and §13.5 used to say: the scanout is never
read. A recording therefore switched eyes when the lens switched (the content jumped by its
disparity), and nothing could capture 3D. Container check on the base commit 3447e797d: a weaving
frame's capture was the right eye (§13.3).

**As built.** A frame that composited both eyes (`weavesOffscreen` and `stereoPaneFBs` not empty)
skips the stock copy. The SR branch of `end()` calls `CHyprOpenGLImpl::saveStereoSrMirror` after
`takePresent` and its GPU wait on the helper's release fence (§13.7), and before the present blit.
A `woven` capture therefore reads the output this frame presents, finished, and the same-frame
present is unaffected by a capture. The read of that output slot is ordered exactly like the
present blit's: the fence of the later frame that hands the slot back to the helper covers both.
(Before the same-frame present, the copy ran before the frame's own acquire fence, which covered it
the same way.) `stereo_sr:capture` picks the picture; `SrWeave::captureModeFor` is gtested:

| value | the capture | cost while capturing |
|---|---|---|
| `2d` (default) | pane 0: the left eye, the same picture 2D frames give, so a recording does not jump at lens switches | one copy, damage-tracked as the stock copy is (none extra) |
| `sbs` | half side-by-side at the monitor's size: pane 0 squeezed into the left half, pane 1 into the right half. This is the format SBS players and 3D TVs take | two scaled copies of the whole frame |
| `woven` | the woven image exactly as presented. Pane 0 when the helper has not finished one yet, which is also what the screen shows then | one copy of the whole frame |

Nothing is rendered when nobody captures, and 2D frames are untouched (the stock copy).

- **Size, format, transform:** the mirror buffer stays at the monitor's pixel size and format, and
  SR outputs are always unrotated. So the buffer constraints a client negotiated before the lens
  switched stay valid in every mode; `sbs` is half-SBS, not a 2W-wide buffer.
- **Damage:** `2d` copies the frame's damage (the union over both panes, as the pack does). `sbs`
  and `woven` copy the whole frame and then mark the mirror for a full refresh
  (`markMirrorFBStale`). The next frame, typically the first 2D one after the lens goes off,
  therefore rewrites it whole rather than leaving stripes outside its damage. The damage clients
  see is already the full frame on every capture (the `ScreenshareFrame` "damage ring" TODO), so
  screencopy-with-damage clients are unaffected.
- **Unmodified copy:** if the monitor keeps an unmodified copy (`render:keep_unmodified_copy`, the
  HDR SDR-mods MRT), `finishStereoPane` leaves it on pane 0 for `stereo:sr`. `2d` captures read it
  and `sbs` uses it for the left half. This edge is untested: it needs SDR modifications on an HDR
  output (SR is SDR-only, §1) or `keep_unmodified_copy = 1`.
- **Re-weave (§13.7):** captures hold the most recent composite. While a capture or a mirror
  needs the copy buffer (`needsACopyFB`), every weaving frame counts as changed, so it composites
  both eyes and never re-weaves; the copy is never left behind a re-woven frame. Under
  `sbs`/`woven` the full-refresh mark also adds full damage to the next frame. That is wanted for
  `woven` (the weave changes every frame) and harmless for `sbs`.

Tests: `stereoSrCaptureIsNotWoven` (§13.3), with the fake helper in `pattern` mode. That mode
refuses non-LINEAR outputs, so the rings fall back to LINEAR, and paints every output it accepts
with 1-pixel magenta/green columns, which no 2D picture contains.

### 13.7 Same-frame present and re-weave (2026-12-25)

Two §13.5 limitations, fixed on branch `sr-latency`.

**Why Phase C was one refresh behind.** §4 said the compositor never waits for the helper, and C1
presented only output slots whose release fence the CPU had already seen signalled. A frame's own
weave cannot meet that rule: its `WEAVE_DONE` arrives about 0.3 ms after the send, and its fence
signals about 1.7 ms after that. So C1 always showed the previous tick's weave, aimed at
`now + 2 refreshes`. Neither half of the reason holds up against the Phase B numbers:
- the CPU half is a bounded wait for an answer that takes 0.28 ms p50, 0.53 ms p95 (selftest
  below);
- the GPU half needs no CPU wait at all. GL can wait for a sync_file on the GPU (`eglWaitSyncKHR` on
  an `EGL_SYNC_NATIVE_FENCE_ANDROID` sync imported from the fd).

That wait goes into the same GL stream as the present blit. The frame's render fence, which
`endRender` already hands to aquamarine as the KMS in-fence (`setExplicitInFence`), therefore covers
the weave. Nothing in the commit path changes, and C2's direct scanout is not needed for the
latency.

**The frame as built now** (replaces §13.1 steps 3–5):
1. `renderMonitor` reads, before `beginRender` takes the damage, whether anything changed: pending
   damage, a forced full frame, damage blink, zoom, damage tracking off, or a mirror/capture copy FB
   (no re-weave then, so captures stay fresh). `CWeaveController::beginFrame(want3D, changed)`
   answers `WEAVE_FRAME_NONE` (2D), `FULL` or `REWEAVE` (`weaveFrameKind`, gtested).
2. **FULL**: both panes are composited in full (a forced full frame), packed into a free input,
   and handed over behind an EGL fence. **REWEAVE**: the damage is cleared and nothing is
   composited. Frame callbacks still go out, as on any idle frame. The `WEAVE` names the last
   packed input with `WEAVE_INPUT_UNCHANGED` (revision ≥ 2), plus the same kind of fence, which
   still guards the output slot's earlier GL read. The re-weave source is the input the last FULL
   frame packed. It is dropped when a frame stops weaving, when a FULL frame cannot pack or send,
   and on any ring rebuild or loss. A re-weave never stacks a second reader on an input whose weave
   is unanswered: that frame just shows the newest weave.
3. `takePresent` waits up to `stereo_sr:present_wait_us` (4 ms) for this frame's `WEAVE_DONE`
   (`ppoll` on the socket; anything else that arrives is handled as the event loop would). It then
   picks the newest woven output, normally this frame's. The draw waits for that output's release
   fence on the GPU and blits it over the whole output. A capture's mirror copy (§13.6) is drawn
   between that wait and the blit.
4. Three late answers in a row (`CWeaveState::onWeaveAnswered`, gtested) and frames stop waiting:
   they show the newest finished weave, one refresh behind, until an answer arrives in time again.
   A helper that is slow but alive therefore costs nothing per frame and is never treated as lost.
   Stalls are still caught by the 1 s stall rule.
5. `targetPresentNs` is the next vblank on the output's own clock (`m_events.presented`), plus one
   refresh only when the frame is not waiting.
6. Damage bookkeeping: weaving frames are scheduled every vblank, not damaged (the old
   `damageMonitor` per frame is gone). The first 2D frame after weaving, or after a loss while
   weaving, forces `DAMAGE_RING_PREVIOUS_LEN + 1` full frames, because every swapchain buffer holds
   a woven image the damage ring knows nothing about (`CWeaveState::stoppedWeaving`, kept across a
   loss).

**Vendor neutrality.** The only capability the same-frame path needs is
`EGL_ANDROID_native_fence_sync` (exposed by Mesa radeonsi/iris and by the NVIDIA EGL driver). The
renderer passes it to `takePresent(gpuWait)`. Without it, the controller neither waits nor
GPU-waits, and shows only outputs whose fence the CPU has seen signalled: Phase C's one-behind
path. A sync import that fails at run time falls back to a 4 ms CPU poll, and then 2D for that one
frame. Nothing is gated on the vendor.

**Protocol.** Revision 2 (§4 as built). `WEAVE_INPUT_UNCHANGED` changes nothing in the real helper's
weave. It is the client's statement that the input was not written, and the helper counts it
(`exiting after N weaves, M of them re-weaves`) and checks it against the input it last wove
(`--verbose`). The fake helper does the same check and logs a `[sr error]` line on a mismatch.

**Measurements.**
- Real helper, `hypxr-srweave-selftest --frames 300` (4K output, 890M/RADV, simulated viewer,
  lens untouched, NVIDIA guard clean):
  - 7680x2160 input, 299 re-weaves after one fresh frame: `WEAVE_DONE` p50/p95/max
    282/529/755 µs, release fence 1711/2017/2988 µs;
  - 3840x1080 input, alternating fresh and re-weave: 400/504 µs (fresh), 382/519 µs (re-weave),
    release fence about 1.78 ms for both;
  - a 4 ms budget was met by 300/300 answers in both runs;
  - the re-woven output classifies as woven (12/12/40.6/33 %, as in §12).

  The weave costs the same for a fresh input and an unchanged one.
- Compositor, in the container (`stereoSrSameFrameAndReweave`: headless 1920x1080@60 SR output,
  fake helper, one static `stereo sbs always` window, debug build, shared AMD iGPU; CPU is
  utime+stime of the compositor process, GPU is its `drm-engine-gfx` from fdinfo, both per woven
  frame over 2 s; two runs, the second in brackets):

  | configuration | same-frame | re-weaves | CPU ms/frame | GPU ms/frame |
  | --- | --- | --- | --- | --- |
  | default (`present_wait_us = 4000`, `reweave = true`) | 120/120 | 120 (118) | 0.83 (0.92) | 0.23 (0.26) |
  | `reweave = false` | 120/120 | 0 | 2.25 (2.33) | 1.25 (1.21) |
  | `present_wait_us = 0`, `reweave = false` (the Phase C path) | 0/120 | 0 | 2.17 (2.00) | 1.21 (1.17) |
  | fake helper 30 ms per weave | 0/120 | 120 (117) | 0.50 (1.00) | 0.23 (0.24) |

  An undamaged weaving frame costs about a fifth of the compositor GPU time and about 40 % of its
  CPU time (CPU is coarse: 10 ms ticks over 2 s). What is left is the 1080p present blit and bookkeeping. On the 4K panel the saved
  composites are four times the pixels, so the gap widens.

  The same-frame wait costs the compositor at most about 0.1–0.3 ms CPU per frame here, within the
  tick noise. The fake answers only
  after a CPU wait on the pack fence; the real helper answers after the submit.

  With the cursor moving, every frame composites (40 woven, 0 re-weaves). The slow helper never
  lost the output (`srLosses 0`, `srLateStreak 3`). Container numbers carry the shared-GPU caveat.
- **Latency, frame timeline.** Phase C: tick N's scene was woven for `now + 2 refreshes` and shown
  at vblank N+2. Now: woven for the next vblank and shown at N+1. That is one refresh less
  scene-to-photon (16.7 ms at 60 Hz, 6.1 ms at 165 Hz), and half the eye-prediction horizon (about
  16.6 ms instead of 33 ms at 60 Hz), so less prediction error under head motion.

  The cost is on the GPU timeline: the frame's in-fence now also waits for the weave (about 1.7 ms at
  4K on the 890M). At 60 Hz that fits easily. At 165 Hz, two 4K composites, the pack, the weave
  and the blit must fit 6 ms on a damaged frame. A miss shows as a late flip, not a stall. If it
  happens, `present_wait_us = 0` gives the old pipelined timing back.

**Tests.**
- gtests: 1957/1957 on the host (5 new: `RevisionNegotiation`, `ReweaveFlagRoundTrips`,
  `ReweaveOnlyAnUnchangedSceneWithASource`, `StoppedWeavingIsOneFrameAndSurvivesALoss`,
  `PresentWaitFallsBackAfterLateAnswers`).
- hyprtester in the container (`--gpu amd`): the new `stereoSrSameFrameAndReweave` passes, and so do
  15 of the other 16 `stereo*` cases. `stereoTaggedWindowSamplesOneHalfPerPane` case 5
  (`stereoContent` after a second, plain window opens) fails in this environment. It fails the same
  way, 3 of 3, on the unchanged base `3447e797d`, and that case runs no SR code.

**To verify on the NVIDIA desktop** (RTX 5090 as the compositor's GPU, so the helper runs on
NVIDIA too). None of this could be tested here, where NVIDIA nodes are off limits:
1. The compositor log has no `Your GPU does not support explicit sync` and no
   `waitForFenceOnGPU: eglCreateSyncKHR failed`. Then `srSameFrame` follows `srFramesWoven` in
   `hyprctl -j monitors`. If `srSameFrame` stays 0, the one-behind fallback is in use, and the log
   line says why.
2. `hypxr-srweave-selftest --render-node /dev/dri/renderD<nvidia>`:
   - the caps line shows `sync_import=true sync_export=true`;
   - the imports succeed, with the tiled modifiers or the LINEAR retry;
   - `send->WEAVE_DONE` stays well under 4 ms;
   - the output is classified woven.
3. The nvidia-drm commit takes the in-fence: no `Monitor state commit failed` with 3D on, and a woven
   frame that follows the eyes without tearing. aquamarine sets `IN_FENCE_FD` through the same
   `setExplicitInFence` the rest of the desktop uses, so nothing SR-specific is expected here.
4. VRR in 3D (§5.6): with VRR on for the Odyssey, `hyprctl -j monitors` shows `"vrr": true` and
   `"srPacing": "vrr"` with 3D on; if `vrr` is `false`, nvidia-drm refused adaptive sync on the
   connector (the `Pending output … does not accept VRR` log line) and the weave falls back to
   every-vblank pacing by itself. `srVrrLatencyUs` (commit to scanout) should be a few ms; much more
   means the presentation timestamps are not what the prediction assumes, which would show as a
   weave that lags head motion. Nothing in the pacing is vendor-specific: it reads only the
   committed adaptive-sync state and the presentation timestamps.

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

**Enable it.** On the monitor rule, matched by the monitor's description so it follows the panel
whichever port it is on:

```lua
hl.monitor({ output = "desc:Samsung Electric Company Odyssey G90XF", mode = "3840x2160@60", position = "2560x0", scale = 1.5, stereo = "sr" })
```

The classic form is `monitor = desc:Samsung Electric Company Odyssey G90XF, 3840x2160@60, 2560x0, 1.5, stereo:sr`.
`desc:` is a prefix match on the description Hyprland reports (`hyprctl monitors`, the
`description:` line), which for this panel is `Samsung Electric Company Odyssey G90XF` followed by
its serial number; leaving the serial out keeps the rule valid for any G90XF. Any scale works;
layout is the same as without `stereo`.

**Guarding a shared config.** Every HypXRland build reports the same `hl.version()`, and an older
one given `stereo = "sr"` reports a config error and adds the rule without it. A config shared with
older builds tests `hl.features` instead (`nil` on builds older than the table itself):

```lua
if hl.features and hl.features.stereo_sr then
    hl.monitor({ output = "desc:Samsung Electric Company Odyssey G90XF", stereo = "sr" })
end
```

The `stereo_sr` key covers both the monitor field and the `stereo_sr` options below, except the
ones that came later and have a key of their own: `capture` (`hl.features.stereo_sr_capture`),
`present_wait_us` with `reweave` (`hl.features.stereo_sr_present`), and `vrr_in_3d` with
`vrr_min_hz` (`hl.features.stereo_sr_vrr`), and `predict_offset_us` (`hl.features.stereo_sr_predict`),
and `act_mode` with `act_static` and `act_dynamic` (`hl.features.stereo_sr_act`).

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
| `view_scale` | 0 | per-eye resolution as a fraction of the panel; 0 = Leia's recommendation (1920x1080 per eye). Try 1 if text looks soft in 3D: it was noticeably sharper on the Odyssey, at a GPU cost not measured yet. Applies live |
| `capture` | `"2d"` | what screenshots and screen sharing of the monitor show while it is in 3D: `"2d"` the left eye (what a normal screen shows), `"sbs"` both eyes as half side-by-side (to record 3D), `"woven"` the raw lenticular image |
| `present_wait_us` | 4000 | how long a 3D frame waits for its own weave before it shows the previous one. 0 = always the previous one (one refresh more latency, never waits) |
| `reweave` | true | when nothing on the monitor changed, weave the last picture again for your new eye position instead of drawing both eyes again |
| `vrr_in_3d` | true | if VRR is on for the monitor (`misc:vrr` or the rule's `vrr`), keep it on in 3D: new frames show as soon as they are ready. `false` turns VRR off while 3D is on (and for 10 s after); use it if the monitor misbehaves with VRR and 3D together |
| `vrr_min_hz` | 60 | with VRR on in 3D, how often at least the 3D image is updated for your eye position when nothing on screen changes (at most the monitor's refresh rate) |
| `predict_offset_us` | 0 | predict your eye position this many microseconds further ahead. Raise it if the 3D shimmers while you move your head, lower it if it overshoots; §5.7 has a tuning procedure |
| `act_mode` | `"default"` | ghost reduction: `"off"`, `"static"`, `"dynamic"` (follows your eyes), or Leia's own setting |
| `act_static` | -1 | how much of the other eye's image to cancel, as a fraction (0.05 = 5%); -1 = Leia's own. Raise it if you see ghosts with your head still, lower it if they turn dark; §5.8 has a tuning procedure |
| `act_dynamic` | -1 | how much more to cancel as you move to the side or back; -1 = Leia's own |
| `helper` | "" | path to `hypxr-srweave` if it is not installed or next to the Hyprland binary |

**See what it is doing.** `hyprctl monitors` shows an `sr:` line: helper state and PID, whether it
is weaving, the lens state, the per-eye size, and which gates hold (`gates none` in 2D).

**In 2D it is an ordinary monitor.** Hardware cursor, direct scanout of fullscreen games and video,
tearing and VRR all work as configured. While 3D is on, and from the moment stereo content appears
(a quarter second before the panel switches), the monitor uses a software cursor and composites
every frame. VRR stays on in 3D if it is on for the monitor: a game or video sets the refresh rate,
and when nothing changes the 3D image is still updated `vrr_min_hz` times a second for your eye
position. With `vrr_in_3d = false` (or VRR off for the monitor) VRR is off from the moment stereo
content appears until 10 seconds after it is gone, so short 2D breaks in a 3D film do not flip it,
and the 3D image is updated at every refresh.

**If the helper fails**, the monitor stays 2D and one notification says so (it retries in the
background; the details are in the Hyprland log and the `sr:` line).

**Known limitations.** See §13.5. In short:
- 3D costs a second full composite per frame while stereo content on the monitor is changing (a
  still desktop costs only the weave);
- a window tagged as stereo content is never scanned out directly on that monitor;
- screenshots and screen sharing of the monitor in 3D show the left eye in 2D (or, with
  `capture = "sbs"`, both eyes side by side).

The wiki PR documenting `stereo = "sr"` and the `stereo_sr` section (now including `capture`,
`present_wait_us`, `reweave`, `vrr_in_3d`, `vrr_min_hz`, `predict_offset_us` and `act_*`) is still to be written (AGENTS.md
config rule). It goes with the
existing `stereo:sbs` wiki PR.

## 15. Weave thread scheduling and GPU queue priority

The helper's only thread is its weave thread (protocol I/O and every weave). It uses the same
shared code as the compositor, `src/helpers/realtime/` (`docs/openxr/14-realtime-scheduling.md`):

- **CPU.** At the top of `CHelper::run()`, before any weave, the thread is promoted to realtime
  priority 11 (`SCHED_FIFO` with `RLIMIT_RTPRIO`, else `SCHED_RR` via rtkit, which the compositor
  itself no longer uses: doc 14 §1a), over nice -15, with
  `SCHED_RESET_ON_FORK` so the LeiaSR runtime's own threads start ordinary. The one-off bring-up
  (`startup()`: Vulkan device, SR instance, lens) and the weaver creation run at `SCHED_OTHER`
  inside `Realtime::CScopedNormalPolicy` and are timed in the log. The RLIMIT_RTTIME safety net
  (SIGXCPU demotes, backoff re-promotes from the poll loop) is the same as the compositor's, but
  rtkit adds a hard limit: one kernel call over 200 ms gets the helper SIGKILLed. That costs a moment
  of 2D; after two losses the helper is started at nice -15 only.
- **Mode.** `--realtime 0|1|2`, which the compositor passes from `misc:realtime_scheduling` (only
  when it is not the default 2). 0 also skips the GPU priority request.
- **GPU.** `CVulkanContext::init()` asks for a global queue priority through `VK_KHR_global_priority`
  (else `VK_EXT_global_priority`): realtime, then high, stepping down on `VK_ERROR_NOT_PERMITTED`
  or `VK_ERROR_INITIALIZATION_FAILED`, else the default (medium). The weaver submits on this queue
  (`SrWeaverCreateInfoVulkan.graphicsQueue` is ours), so the priority covers the whole weave. The
  log says what the driver accepted: `GPU queue priority: high (granted via VK_KHR_global_priority)`
  or `medium (default; refused realtime: not permitted, high: not permitted)`. Only the Vulkan
  result decides; nothing is vendor-specific.
- **Status.** `hyprctl monitors`: the `sr:` line carries the helper's live policy, read from the
  kernel by PID (JSON `srHelperSched`). `hypxr-srweave-selftest` reports it and the GPU priority.

**Known limitation: GPU priority on AMD.** amdgpu grants a context priority above normal only to a
process with `CAP_SYS_NICE` or to the DRM master. The helper has neither (and must not get
`CAP_SYS_NICE` by `setcap`: secure-exec makes the Vulkan loader ignore `VK_LOADER_DRIVERS_SELECT`,
which pins it off the NVIDIA dGPU). So on this laptop (RADV) the queue stays medium; the
compositor's own GL context is high because it is DRM master. A way around it, not built: amdgpu's
`AMDGPU_SCHED` ioctl lets the DRM master raise another process's contexts, but it needs the DRM fd
the helper's Vulkan driver opened, which Vulkan does not expose.

**To check on NVIDIA** (the RTX 5090 desktop; not testable on this laptop, where the helper must
never open the dGPU): whether the proprietary driver offers `VK_KHR_global_priority` or only the
EXT, which level it grants an unprivileged process (it may accept high, or answer
`NOT_PERMITTED`), and that the selftest's `GPU queue priority` line reports it. Also whether a
granted priority changes the weave's send→release-fence time while a game loads the GPU.
