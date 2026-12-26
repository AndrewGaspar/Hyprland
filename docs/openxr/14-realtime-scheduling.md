# Realtime scheduling for the compositor, the OpenXR frame thread and the SR weave helper

Status: built on branch `rt-sched` (2026-12-25). Code: `src/helpers/realtime/` (shared by the
compositor and `hypxr-srweave`), `src/managers/SchedulingManager.cpp` (compositor glue),
`tools/hypxr-rtcheck/` (a standalone proof of the safety net). The helper side is in
`docs/openxr/13-stereo-sr.md` §15.

## 1. Goal

A game or a busy app must never be able to starve the threads that put frames on screen. Those
threads now run at a realtime CPU priority, above every ordinary thread on the machine:

| thread | priority | why |
|---|---|---|
| compositor main thread | `SCHED_RR`/`FIFO` 10 | renders every desktop monitor and does the KMS commits (KWin does the same: main thread `SCHED_RR` with reset-on-fork) |
| OpenXR frame thread | 12 | hard per-frame deadlines in the headset |
| `hypxr-srweave` weave thread | 11 | the compositor waits on it for the same-frame present on a `stereo:sr` monitor |

All three stay below PipeWire's data thread (it asks rtkit for 88 and gets rtkit's maximum, 20), so
audio still preempts us. The worker pools (shader, GL, disk, trace) are left alone.

No file capabilities and no sudo are involved. `setcap` would make the binaries secure-exec, and
the Vulkan loader then ignores `VK_LOADER_DRIVERS_SELECT`, which is what keeps the helper (and, via
`setcap` on monado-service, once broke GPU selection) off the NVIDIA dGPU.

## 2. How a thread gets promoted

`Realtime::CScheduler::promote()` (`src/helpers/realtime/Realtime.cpp`), per thread, in order:

1. **`SCHED_RESET_ON_FORK` first.** Threads and processes the thread creates from then on start
   `SCHED_OTHER` at nice 0. In the kernel, `copy_process()` calls `sched_fork()` for every clone,
   `CLONE_THREAD` included, and `sched_fork()` turns a reset-on-fork parent's child into
   `SCHED_NORMAL`, nice 0, `rt_priority` 0 (a negative nice is reset too), then clears the flag on
   the child. So every app the compositor `exec`s, Xwayland, the helper itself, and every thread a
   library spawns later (GDBus's worker, the LeiaSR runtime's threads) are ordinary.
2. **Nice -15**: `setpriority()` if `RLIMIT_NICE` allows it, else rtkit `MakeThreadHighPriority`
   (clamped to its `MinNiceLevel`). Every promoted thread holds this underneath its realtime
   policy, so a demotion lands at nice -15, not at nice 0.
3. **Realtime**, with `misc:realtime_scheduling = 2`:
   - `sched_setscheduler(SCHED_FIFO | SCHED_RESET_ON_FORK)` directly when `RLIMIT_RTPRIO` allows
     the priority (a `limits.conf` realtime group);
   - else rtkit `MakeThreadRealtime(tid, prio)` (clamped to `MaxRealtimePriority`), which grants
     `SCHED_RR | SCHED_RESET_ON_FORK`. rtkit refuses unless the process's hard `RLIMIT_RTTIME` is
     finite and at most its `RTTimeUSecMax` (200 ms by default), so that is set first (§3).
4. One log line says what was obtained, e.g.
   `realtime: compositor main (tid 1234): SCHED_RR 10, nice -15, reset-on-fork — realtime via rtkit, RLIMIT_RTTIME soft 50 ms / hard 200 ms; nice via rtkit`.

rtkit is reached over the system bus with GDBus (gio is already a compositor dependency). The
compositor promotes its main thread in `CCompositor::startCompositor()`, right before the event
loop runs, after every startup burst. The OpenXR frame thread *announces* its tid at its start
(`Realtime::CThreadAnnouncement`: atomics, raw syscalls, an eventfd poke; no refcounts, no config
reads) and the main thread promotes it by tid on its next loop iteration; the announcement is
withdrawn before the thread exits, so a stale tid is never acted on.

## 3. The safety net (RLIMIT_RTTIME)

A realtime thread that never sleeps would starve everything below it, and rtkit insists on a hard
`RLIMIT_RTTIME`, which is **SIGKILL** — and SIGKILL of the compositor ends the session. So:

- `RLIMIT_RTTIME` soft **50 ms**, hard **200 ms** (rtkit path) or hard unchanged (direct path: no
  SIGKILL is added where there was none). These count CPU time a realtime thread uses without
  blocking; any sleep resets the count (`enqueue_task_rt()` zeroes `rt.timeout` on wakeup).
- A **SIGXCPU handler** (raw syscalls and lock-free atomics only) demotes every realtime thread
  of ours to `SCHED_OTHER` by tid the moment the soft limit fires — the signal goes to the thread
  group and may land on any thread. It also puts the soft limit back: the kernel raises it by one
  second each time it fires (`check_thread_timers()`), which would otherwise leave only the hard
  limit for the next burst. Then it pokes the eventfd.
- The servicing thread (the compositor's main loop; the helper's poll loop) logs the demotion and
  re-promotes with exponential backoff: 1 s, 2 s, 4 s, ... (cap 120 s). After 5 demotions within
  an hour it gives up on realtime for that thread, which keeps nice -15, until the mode changes.
- The same loop notices a silent demotion (rtkit's starvation watchdog demotes everything without
  a signal) at most once a second and treats it the same way.
- Forked children (`exec`, Xwayland, hyprutils `CProcess`) get the soft limit the process started
  with, within the lowered hard limit (`pthread_atfork`), so they never see our 50 ms SIGXCPU.
  `posix_spawn` and `popen` skip atfork handlers: `hypxr-srweave` sets its own limits, and the
  short-lived `popen` helpers (`lspci` for systeminfo, ...) keep the 50 ms soft limit, which only
  matters to a process that goes realtime itself.
- Nothing else in the tree touched `RLIMIT_RTTIME` or `SIGXCPU` before this.

**Known long bursts run at `SCHED_OTHER` instead.** `Realtime::CScopedNormalPolicy` demotes the
calling thread (nice kept) for a section, logs the section's CPU and wall time, and leaves the
re-promotion to the next `service()` — the end of the loop iteration — so several sections in one
iteration cost one rtkit round trip (~4 ms) and the iteration itself never waits on D-Bus. It acts
only on the thread that services the scheduler (the compositor's main thread, the helper's weave
thread); elsewhere (the OpenXR frame thread) it is a no-op. It wraps:
- the config reload (Lua, plugin loads, rule rebuilds);
- GL shader setup and every lazy shader-variant compile. Found live: a nested compositor's first
  frames compile `surface.frag` and `passthru.frag` variants, which tripped the safety net at
  startup (one SIGXCPU 50 ms in) before this guard;
- in the helper, its startup and the weaver creation.

Anything else that runs long trips the safety net, which is the designed fallback. Frequent calls
(`hyprctl eval`, ...) are not wrapped, so they do not pay a D-Bus round trip each.

Burst measurements and the choice of 50 ms: §6.

## 4. Configuration

```lua
hl.config({ misc = { realtime_scheduling = 2 } }) -- 0 off, 1 nice -15 only, 2 realtime (default)
```

One option for all three threads: the compositor passes it to the helper as `--realtime N` (only
when it is not 2, the helper's default, so a `stereo_sr:helper` older than the flag still starts).
A change applies at once: realtime threads are demoted or promoted, and the backoff is reset.
Setting it to 0 returns the threads to `SCHED_OTHER` nice 0 (the reset-on-fork flag stays; an
unprivileged thread cannot clear it). Configs shared with older builds can guard it with
`if hl.features and hl.features.realtime_scheduling then ... end`.

**A wiki PR is needed** for `misc:realtime_scheduling` (AGENTS.md config rule).

## 5. Status

- `hyprctl systeminfo` has a `Scheduling` block: per thread, the kernel's live view (`chrt`'s),
  how realtime and nice were obtained, demotions, and the `RLIMIT_RTTIME` / SIGXCPU count.
- `hyprctl monitors` on a `stereo:sr` monitor: the `sr:` line (and `srHelperSched` in JSON) shows
  the helper's live policy.
- The log has a `realtime:` line for each change of what a thread obtained, each demotion and each
  guarded section (a routine re-promotion after a guarded section is silent).

## 6. Tests and measurements (2026-12-25, Framework laptop: AMD iGPU + NVIDIA dGPU, kernel 7.3)

The box: `RLIMIT_RTPRIO` 0, so the direct path is unused; rtkit-daemon with `MaxRealtimePriority`
20, `MinNiceLevel` -15, `RTTimeUSecMax` 200000; polkit grants rtkit's actions to active and
inactive sessions. `CONFIG_RT_GROUP_SCHED` is off.

**Unit tests** (`tests/helpers/RealtimePolicy.cpp`, 15): limits for both paths, child limits,
priority and nice clamps, the backoff (doubling, cap, give-up after 5 an hour, forgetting old
demotions), and a `CScheduler` in mode 0 that must leave the thread alone. 1970/1970 gtests pass.

**`hypxr-rtcheck`** (real rtkit, this process only, prio 5; `build-debug/tools/hypxr-rtcheck/hypxr-rtcheck`):
- promotion: `SCHED_RR 5, nice -15, reset-on-fork` via rtkit, `chrt -p` shows
  `SCHED_RR|SCHED_RESET_ON_FORK`; ~22 ms for the first promotion (three property reads, two
  rtkit calls), ~4-5 ms for a re-promotion;
- a forked child and a new thread both start `SCHED_OTHER` nice 0; the child's `RLIMIT_RTTIME` is
  200 ms / 200 ms (not the 50 ms soft limit);
- a second thread that announces itself is promoted by tid from the servicing thread (the OpenXR
  frame thread's path), and its slot is gone after it exits;
- the safety net, two rounds of a ≤150 ms realtime busy loop: SIGXCPU demoted the thread after
  **51.0 ms** and **62.8 ms**, the soft limit was back at 50 ms after each, the backoff re-promoted
  after 1 s and then 2 s; two SIGXCPU, no SIGKILL;
- `--mode 1`: nice -15 only; `--mode 0`: untouched.

**`hypxr-srweave-selftest`** (real Leia weaver, headless, no lens, 120 frames, 7680x2160 in,
3840x2160 out, RADV on the iGPU). The helper reports `SCHED_RR 11, nice -15, reset-on-fork` and
`GPU queue priority medium (default; refused realtime: not permitted, high: not permitted)`.
Startup ran 35.8 ms CPU (87 ms wall) and weaver creation 9.0 ms CPU (78 ms wall) at `SCHED_OTHER`.

| µs | idle, `--realtime 0` | idle, realtime | 24 CPU hogs, `--realtime 0` | 24 CPU hogs, realtime |
|---|---|---|---|---|
| send→WEAVE_DONE p50 / p95 / max | 265 / 592 / 3224 | 262 / 439 / 1751 | 400 / 4315 / 9390 | 338 / 474 / 2299 |
| send→release fence p50 / p95 / max | 1781 / 2640 / 4267 | 1791 / 2738 / 3812 | 1994 / 4317 / 10838 | 2003 / 2198 / 4920 |
| helper CPU per weave p50 / p95 / max | 168 / 309 / 3162 | 161 / 268 / 1706 | 236 / 740 / 6865 | 198 / 268 / 2120 |

The hogs are one `yes > /dev/null` per CPU at nice 0. Under load, realtime cuts the weave's p95
round trip ~9x and its worst case ~4x. The self-test client itself stays `SCHED_OTHER`, so part of
the remaining tail is the client being preempted, not the helper.

**Compositor, on this host** (`build-debug/Hyprland` nested into a headless labwc on the AMD node,
isolated `XDG_RUNTIME_DIR`, OpenXR and Xwayland off; the user's session untouched):
- main thread `SCHED_RR 10, nice -15, reset-on-fork` via rtkit, `chrt -p` agrees; `RLIMIT_RTTIME`
  50 / 200 ms; an `exec`'d child `SCHED_OTHER` nice 0 with 200 / 200 ms;
- `misc:realtime_scheduling = 0` through `hyprctl eval`: `SCHED_OTHER` nice 0 at once; back to 2:
  `SCHED_RR 10` nice -15 again;
- the first run, before shader setup was guarded, took one SIGXCPU 50 ms into startup (shader init
  plus the first lazy variant compiles), was demoted, logged it, and re-promoted after 1 s — the
  safety net doing its job, and the finding that led to the shader guard. With the guard: no
  SIGXCPU; `SCHED_OTHER sections`: shader init **77.2 ms** CPU (78 ms wall), lazy compiles 0.8-6.5
  ms, config reload (small test config) **1.2-1.7 ms**.

**Compositor, in the test container** (no rtkit there, so it covers the fallback): hyprtester's
`realtimeSchedulingStatus` checks that `systeminfo`'s Scheduling block matches the kernel's view of
the main thread (`/proc/<tid>/stat`), an `exec`'d child is `SCHED_OTHER` nice 0,
`misc:realtime_scheduling = 0` applies live, and three `hyprctl reload`s are recorded as
`SCHED_OTHER sections` without changing the main thread's policy. Passes, with
`processSpawning`, `stereoSrFakeHelperLifecycle` and `stereoSbsOneLogicalMonitor`. There, shader
init took 53.5 ms CPU and the hyprtester config's reload 11.8 ms. The same test checks the
realtime path on a host with rtkit.

**Bursts and the 50 ms soft limit.** The main thread's known long bursts (shader setup at 50-80 ms
would trip it on its own; config reloads, which grow with the config and its plugins) are taken off
the realtime budget, so the soft limit only has to sit above ordinary per-frame work (a few ms;
anything near a 16.7 ms frame is already a visible stall) with room for one-off spikes, and below
rtkit's 200 ms hard limit with time to spare: a demotion at 50-63 ms leaves ~140 ms before SIGKILL.
`hyprctl systeminfo` shows the last and the longest guarded section, so the real config's reload
cost is visible (§7 step 4). If a real-session burst trips the net regularly, the log names it and
the fix is a guard around it, not a higher limit.

## 7. Live checks for the user

On the real session (after installing a build with this branch):

1. `hyprctl systeminfo | sed -n '/^Scheduling/,/^$/p'` — expect
   `compositor main (tid N): SCHED_RR 10, nice -15, reset-on-fork; realtime rtkit, nice rtkit` and
   `RLIMIT_RTTIME soft 50 ms / hard 200 ms, SIGXCPU 0`. `chrt -p $(pidof Hyprland)` agrees (read
   only).
2. `grep 'realtime:' "$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/hyprland.log"` — one
   "obtained" line at start; no `DEMOTED` lines in normal use.
3. Spawn anything (`SUPER+Return`), then `chrt -p <its pid>` — `SCHED_OTHER`, and `ps -o ni -p` 0.
4. `hyprctl reload` a few times, then step 1 again: `SCHED_OTHER sections: last config reload X ms
   CPU` gives the real config's reload cost; the main thread is `SCHED_RR 10` again.
5. With OpenXR: the block gains `openxr frame (tid M): SCHED_RR 12, ...` while a session runs.
6. With the Odyssey 3D in `stereo:sr`: `hyprctl monitors` — the `sr:` line shows the helper at
   `SCHED_RR 11, nice -15, reset-on-fork`; its log line `GPU queue priority: ...`.
7. Feel: a game or a `make -j$(nproc)` running should no longer stutter the cursor/desktop; in VR
   the headset should not judder from CPU load.
8. To rule it out when debugging: `hl.config({ misc = { realtime_scheduling = 0 } })` (live).

## 8. Known limitations

- The GPU side: the compositor's own EGL context is already high priority (it is DRM master). The
  helper's Vulkan queue asks for realtime/high global priority, which amdgpu grants only with
  `CAP_SYS_NICE` or DRM master: on this laptop it gets medium (doc 13 §15).
- `SIGXCPU` is also what `RLIMIT_CPU` sends; once the handler is installed it swallows that too.
  Nothing in a desktop session sets `RLIMIT_CPU`.
- A single syscall that spins in the kernel for more than ~150 ms without sleeping cannot be
  interrupted by the handler before the hard limit. That would be a kernel driver bug.
- Children of the compositor inherit the lowered hard `RLIMIT_RTTIME` (200 ms; it cannot be raised
  again without `CAP_SYS_RESOURCE`). Apps that go realtime through rtkit already live under the
  same cap; an app that gets realtime from `limits.conf` and burns more than 200 ms of realtime CPU
  without sleeping would now be killed where it used to run.
