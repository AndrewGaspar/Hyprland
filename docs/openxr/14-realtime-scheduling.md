# Realtime scheduling for the compositor, the OpenXR frame thread and the SR weave helper

> **The rule: we never keep a thread of the compositor process realtime while a finite hard
> `RLIMIT_RTTIME` applies.** rtkit insists on such a limit, so the compositor never uses rtkit for
> realtime. It is realtime only through `RLIMIT_RTPRIO` (§4), and at nice -15 otherwise. The reason
> is a lost session: §1a.

Status: built on branch `rt-sched` (2026-12-25). Code: `src/helpers/realtime/` (shared by the
compositor and `hypxr-srweave`), `src/managers/SchedulingManager.cpp` (compositor glue),
`tools/hypxr-rtcheck/` (a standalone proof of the safety net). The helper side is in
`docs/openxr/13-stereo-sr.md` §15.

## 1. Goal

A game or a busy app must never be able to starve the threads that put frames on screen. Where that
is safe, those threads run at a realtime CPU priority, above every ordinary thread on the machine:

| thread | priority | why |
|---|---|---|
| compositor main thread | `SCHED_FIFO` 10 | renders every desktop monitor and does the KMS commits (KWin does the same: main thread `SCHED_RR` with reset-on-fork) |
| OpenXR frame thread | 12 | hard per-frame deadlines in the headset |
| `hypxr-srweave` weave thread | 11 | the compositor waits on it for the same-frame present on a `stereo:sr` monitor |

All three stay below PipeWire's data thread (it asks rtkit for 88 and gets rtkit's maximum, 20), so
audio still preempts us. The worker pools (shader, GL, disk, trace) are left alone.

No file capabilities and no sudo are involved. `setcap` would make the binaries secure-exec, and
the Vulkan loader then ignores `VK_LOADER_DRIVERS_SELECT`, which is what keeps the helper (and, via
`setcap` on monado-service, once broke GPU selection) off the NVIDIA dGPU.

## 1a. The incident of 2026-12-25, and the mechanism

At 23:22:41 `start-hyprland` logged `Hyprland terminated by signal 9` and the session was gone: no
core, no crash report, no OOM message. The compositor's last log line is from 23:22:40.31. Its main
thread was `SCHED_RR` 10 through rtkit, under `RLIMIT_RTTIME` soft 50 ms / hard 200 ms. The machine
was loaded (a parallel test run, and a game being launched again and again); the safety net had
already demoted the thread at 23:20:57 and 23:21:56, and it had been realtime again since 23:21:58.

Nothing recorded who sent the SIGKILL: the kernel names it only with
`kernel.print-fatal-signals=1` (`RT Watchdog Timeout (hard): Hyprland[pid]`), which is off by
default. So the cause is inferred, but the mechanism is certain and was reproduced in a throwaway
process: a realtime process with these limits and a demoting SIGXCPU handler survives a busy loop in
user space and is SIGKILLed by one long system call (a large `write()` to a memfd).

Why the handler cannot help (checked in the 7.3.6 source):

- The scheduler tick counts a realtime thread's CPU time (`rt.timeout`), in the kernel as well as in
  user space, and past the soft limit it only *queues* the check. With
  `CONFIG_POSIX_CPU_TIMERS_TASK_WORK=y` (x86) that check runs when the thread returns to user mode.
- The check (`check_thread_timers()`) looks at the **hard** limit first and stops there. So a kernel
  call that takes a thread from under 50 ms to over 200 ms ends in SIGKILL, with no SIGXCPU at all.
  DRM commits, mode sets, buffer validation and memory reclaim are such calls.
- Handling SIGXCPU on another thread does not help either: with it blocked on the busy thread and a
  dedicated thread waiting for it, the process was killed all the same (3 of 3 runs).

Why rtkit cannot be used without this risk:

- rtkit refuses a realtime request (`verify_process_rttime()`, before and after the grant) unless the
  process's hard `RLIMIT_RTTIME` is at most its `RTTimeUSecMax`, 200 ms.
- The limit cannot be raised again after the grant: raising a hard limit takes `CAP_SYS_RESOURCE`
  (tried: `EPERM`). It belongs to the process, not the thread, and every child inherits it.
- `MakeThreadHighPriority` (nice) has no such check and needs no limit.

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
   policy, so a demotion lands at nice -15, not at nice 0. rtkit allows a user 25 requests in 20 s,
   all programs together, so a denied request is repeated up to 5 times, 30 s apart.
3. **Realtime**, with `misc:realtime_scheduling = 2`, decided by `choosePath()`
   (`RealtimePolicy.cpp`) from the kind of process:
   - the compositor is `PROCESS_ESSENTIAL` (the default). With a finite hard `RLIMIT_RTTIME` it does
     not go realtime at all, whoever set the limit. Otherwise it calls
     `sched_setscheduler(SCHED_FIFO | SCHED_RESET_ON_FORK)` directly when `RLIMIT_RTPRIO` allows the
     priority, and stays at nice -15 when it does not;
   - `hypxr-srweave` is `PROCESS_DISPOSABLE`: directly when allowed, else rtkit
     `MakeThreadRealtime(tid, prio)` (clamped to `MaxRealtimePriority`), which grants
     `SCHED_RR | SCHED_RESET_ON_FORK`. rtkit refuses unless the process's hard `RLIMIT_RTTIME` is
     finite and at most its `RTTimeUSecMax` (200 ms by default), so that is set first (§3).
4. One log line says what was obtained, e.g.
   `realtime: compositor main (tid 1234): SCHED_FIFO 10, nice -15, reset-on-fork — realtime via direct, RLIMIT_RTTIME soft 50 ms / hard unlimited; nice via rtkit`,
   or why it was not taken (`realtime not taken (refused for safety: ...)`) and how to allow it.

**Why the helper may use rtkit.** Killing it costs a moment of 2D on one monitor, not the session: the
compositor sees its socket close, shows 2D and respawns it. Realtime is worth it there: under load it
cut the weave's p95 round trip about 9 times (§6). It cannot loop: after two losses in the lifetime of
the monitor's weave controller (whatever the cause; the count is never reset), the helper is started
with `--realtime 1` (`helperMode()`), so nothing can kill it that way again.

rtkit is reached over the system bus with GDBus (gio is already a compositor dependency). The
compositor promotes its main thread in `CCompositor::startCompositor()`, right before the event
loop runs, after every startup burst. The OpenXR frame thread *announces* its tid at its start
(`Realtime::CThreadAnnouncement`: atomics, raw syscalls, an eventfd poke; no refcounts, no config
reads) and the main thread promotes it by tid on its next loop iteration; the announcement is
withdrawn before the thread exits, so a stale tid is never acted on.

## 3. The safety net (RLIMIT_RTTIME)

A realtime thread that never sleeps would starve everything below it. So:

- `RLIMIT_RTTIME` soft **50 ms**. The hard limit, which is **SIGKILL**, is left alone on the direct
  path (always, in the compositor) and is **200 ms** only in a helper that went through rtkit.
  These count CPU time a realtime thread uses without blocking; any sleep of a realtime thread
  resets the count (`enqueue_task_rt()` zeroes `rt.timeout` on wakeup).
- With the soft limit alone, a runaway in user space is demoted after 50 ms. A long kernel call is
  demoted when it returns; until then it holds its CPU, but nothing is killed.
- **The count survives a demotion.** Only a wakeup *as a realtime thread* zeroes it: not a change of
  policy, and not a sleep at `SCHED_OTHER`. Measured: a thread re-promoted while it was running got
  its next SIGXCPU after 26 ms instead of 50; promoted while asleep, after 55 ms. After a demotion by
  the net it would be over the limit at once, and a few of those would use up the backoff. So a
  thread that promotes itself directly sleeps 100 µs right after (through rtkit, waiting for the
  D-Bus reply does the same), and another thread is re-promoted after a demotion only while it is
  asleep (tried again every 25 ms).
- **The hard limit is watched.** If anything in the compositor process lowers it later (a library
  asking rtkit for its own thread has to), the compositor's threads leave realtime at the next check,
  at most 10 s later.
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
  with (`pthread_atfork`), so they never see our 50 ms SIGXCPU. The compositor never changes its
  hard limit, so they get exactly the limits it was started with.
  `posix_spawn` and `popen` skip atfork handlers: `hypxr-srweave` sets its own limits, and the
  short-lived `popen` helpers (`lspci` for systeminfo, ...) keep the 50 ms soft limit, which only
  matters to a process that goes realtime itself.
- Nothing else in the tree touched `RLIMIT_RTTIME` or `SIGXCPU` before this.

**Known long bursts run at `SCHED_OTHER` instead.** `Realtime::CScopedNormalPolicy` demotes the
calling thread (nice kept) for a section, logs the section's CPU and wall time, and leaves the
re-promotion to the next `service()` — the end of the loop iteration — so several sections in one
iteration cost one re-promotion (in the helper, an rtkit round trip of ~4 ms). It acts
only on the thread that services the scheduler (the compositor's main thread, the helper's weave
thread); elsewhere (the OpenXR frame thread) it is a no-op. It wraps:
- the config reload (Lua, plugin loads, rule rebuilds);
- GL shader setup and every lazy shader-variant compile. Found live: a nested compositor's first
  frames compile `surface.frag` and `passthru.frag` variants, which tripped the safety net at
  startup (one SIGXCPU 50 ms in) before this guard;
- in the helper, its startup and the weaver creation.

Anything else that runs long trips the safety net, which is the designed fallback. Frequent calls
(`hyprctl eval`, ...) are not wrapped, so they do not pay for a re-promotion each.

Burst measurements and the choice of 50 ms: §6.

## 4. Configuration

```lua
hl.config({ misc = { realtime_scheduling = 2 } }) -- 0 off, 1 nice -15 only, 2 realtime where safe (default)
```

**What 2 gives.** On a stock install `RLIMIT_RTPRIO` is 0: the compositor's threads run at nice -15,
and the helper is realtime through rtkit. Nice -15 is weaker than it sounds: with systemd's CPU
controller on, nice only ranks threads inside one cgroup branch. Between the compositor
(`session.slice`) and apps (`app.slice`) the slices' `CPUWeight` decides (500 to 100 on the Omarchy
laptop). That still favours the compositor, but unlike realtime it is a share, not a guarantee.

### Allowing realtime safely

Two conditions, both visible in `/proc/$(pidof Hyprland)/limits`: `Max realtime priority` at least 12
(20 suggested), and `Max realtime timeout` with a hard limit of `unlimited` (the default). As root:

```
# /etc/security/limits.d/50-hypxrland-realtime.conf
<user>  -  rtprio  20
```

Then **reboot**. Logging out is not always enough, because of how a session gets its limits:

- With uwsm, the compositor is a service of the systemd **user manager** (`user@<uid>.service`), so
  it has that manager's limits, not those of the login shell or the display manager. The manager
  opens the PAM session `systemd-user`, which on Arch includes `system-auth` and so `pam_limits`;
  systemd applies its own `Limit*=` settings first, so `pam_limits` wins. The line above therefore
  reaches the compositor, but only in a user manager started after the change. The manager outlives a
  logout while another session is open or lingering is on.
- On a distribution whose `systemd-user` PAM stack has no `pam_limits`, use a drop-in for the system
  unit instead: `/etc/systemd/system/user@.service.d/realtime.conf` with `[Service]` and
  `LimitRTPRIO=20`. It applies to every user.
- `LimitRTPRIO=` in a *user* unit (`wayland-wm@.service`) cannot grant it: an unprivileged manager
  cannot go above its own hard limit (tried: it stays 0, without an error).
- A compositor started from a tty or a display manager without uwsm gets the login session's limits,
  through the same `limits.d` line.
- Do not set `rttime` in `limits.d` or `LimitRTTIME=`: a finite hard limit makes the compositor
  refuse realtime.

**What it means.** Every process of that user may then use realtime priorities up to 20, without
asking rtkit. A runaway one can hold a CPU against everything ordinary, except for the share the
kernel's fair server keeps for ordinary threads (50 ms of each second). Ours are guarded by the soft
limit; other programs guard themselves or not. That is the usual trade-off of an audio workstation
(Arch's `realtime-privileges` package grants its `realtime` group the same thing, up to 98). Never
use `setcap` instead (§1).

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
- When realtime was refused, the `Scheduling` block and the log say why and how to allow it.
- The log has a `realtime:` line for each change of what a thread obtained, each demotion and each
  guarded section (a routine re-promotion after a guarded section is silent).

## 6. Tests and measurements (2026-12-25, Framework laptop: AMD iGPU + NVIDIA dGPU, kernel 7.3)

**After the incident** (this box, `RLIMIT_RTPRIO` 0):
- gtests: the decision (`choosePath`: rtkit only, direct, finite hard limit, helper), the helper's
  downgrade, and two that run the scheduler in a fresh process: its hard limit must stay as it was
  and one 1.2 GiB `write()` must not kill it; under an inherited 200 ms hard limit it must refuse.
- `hypxr-rtcheck` (the compositor's rule): not realtime, nice -15, limits untouched here and in a
  child, one 554 ms kernel call survived. `hypxr-rtcheck --disposable` (the helper's rule, through
  rtkit): two busy loops demoted by SIGXCPU, and a full budget (64.7 ms) after a guarded section
  entered with 35 ms spent.
- `build-debug/Hyprland` nested in a headless labwc: main thread `SCHED_OTHER`, nice -15, hard
  `RLIMIT_RTTIME` unlimited for it and for an `exec`'d child; started under a 200 ms hard limit it
  refuses realtime for that reason. hyprtester's `realtimeSchedulingStatus` checks the same.
- **Not tested: the direct path in a real process.** Nothing unprivileged can be given
  `RLIMIT_RTPRIO` here. `hypxr-rtcheck` covers it once it is granted: run it before relying on it.


The rest of this section was measured before the incident, when the compositor still used rtkit. The
helper's numbers still hold; the compositor's realtime ones describe a path it no longer takes.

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

1. `hyprctl systeminfo | sed -n '/^Scheduling/,/^$/p'` — without the grant of §4, expect
   `compositor main (tid N): SCHED_OTHER, nice -15, reset-on-fork; realtime none, nice rtkit (refused
   for safety: ...)` and the hint. With it: `SCHED_FIFO 10, ...; realtime direct` and `RLIMIT_RTTIME
   soft 50 ms / hard unlimited`. **Never a finite hard limit**: `grep 'realtime timeout'
   /proc/$(pidof Hyprland)/limits` must end in `unlimited`.
2. `grep 'realtime:' "$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/hyprland.log"` — one line at
   start saying what was obtained, or why not; no `DEMOTED` lines in normal use.
3. Spawn anything (`SUPER+Return`), then `chrt -p <its pid>` — `SCHED_OTHER`, and `ps -o ni -p` 0.
4. `hyprctl reload` a few times, then step 1 again: `SCHED_OTHER sections: last config reload X ms
   CPU` gives the real config's reload cost; the main thread is back at what step 1 showed.
5. With OpenXR: the block gains an `openxr frame (tid M)` line while a session runs (`SCHED_FIFO 12`
   with the grant).
6. With the Odyssey 3D in `stereo:sr`: `hyprctl monitors` — the `sr:` line shows the helper at
   `SCHED_RR 11, nice -15, reset-on-fork`; its log line `GPU queue priority: ...`.
7. Feel, with the grant: a game or a `make -j$(nproc)` running should no longer stutter the cursor/desktop; in VR
   the headset should not judder from CPU load.
8. To rule it out when debugging: `hl.config({ misc = { realtime_scheduling = 0 } })` (live).

## 8. Known limitations

- The GPU side: the compositor's own EGL context is already high priority (it is DRM master). The
  helper's Vulkan queue asks for realtime/high global priority, which amdgpu grants only with
  `CAP_SYS_NICE` or DRM master: on this laptop it gets medium (doc 13 §15).
- `SIGXCPU` is also what `RLIMIT_CPU` sends; once the handler is installed it swallows that too.
  Nothing in a desktop session sets `RLIMIT_CPU`.
- A library that makes its *own* thread realtime inside the compositor process (rtkit, with the hard
  limit that needs) is outside our control: ours then step down, but that thread can still get the
  process killed. Nothing the compositor loads today does this.
- The helper, when realtime through rtkit, can still be killed by one long kernel call (§1a, §2).
- On the direct path a kernel call that never sleeps holds its CPU at realtime priority until it
  returns. Nothing is killed, but whatever else waits for that CPU waits too.
- `posix_spawn` and `popen` children of a compositor on the direct path keep the 50 ms soft limit
  (§3); it matters only to one that goes realtime without setting its own.
