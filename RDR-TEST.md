# RDR.exe station hang on GeForce MX250

## One-run descriptor write check for the MX250

At 1920 × 1080 the 10 ms overlap run hung with DIRECT at 6209 waiting for 6210. Across the 303 complete transitions after the load, the next CPU submission was recorded after the preceding DIRECT completion, yet Present routinely returned earlier. An earlier 720p test showed similar ordering. This experiment targets the interval when the game can change state while prior work is still in flight.

Close the game. Back up the current pair outside the game directory and place the matching x64 DLLs from this build beside `RDR.exe`. Leave VSync and triple buffering off, keep 1920 × 1080 and the same prefix and Proton. Use only these test variables in Faugus.

```text
PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=2 VKD3D_RDR_MODE=probe VKD3D_RDR_PACE=submit VKD3D_RDR_GUARD=1 VKD3D_DEBUG=info VKD3D_LOG_FILE=C:/rdr-guard.log
```

Play normally for about a minute after loading or until the first freeze. If it hangs, allow 6 seconds for the ordinary stall dump. Only `drive_c/rdr-guard.log` is needed. No JSON, manual timestamps or timing sweep. Back up this log before another launch. To revert, remove the experimental pair, restore any original game-local DLLs and use `PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=1`.

- Check for `RDRQ guard enabled` and `RDRQ pace mode=submit`. The latter waits for the submission handoff. No predictive deadline or per-frame render wait is added. Only the default non-mutable descriptor-buffer path in probe mode on RDR.exe / MX250 is instrumented.
- The recording collects finite, explicitly bound graphics table ranges on ordinary draws. Successful single-list DIRECT submissions publish a copy of the slot maps keyed by heap identity and the device-owned timeline. The CPU create and copy paths look for a destination intersecting published ranges. The latest matching target per timeline is checked without holding the guard mutex. A pending match gets a wait with a 250 ms timeout. A query or wait error disables further protection and lets the original write proceed. The original fence worker still requires actual completion.
- `tracked` counts submissions with ranges. `missing` counts submissions without a usable recording, including multi-list submissions. `dropped` counts unavailable flight slots or targets. `skipped` counts omitted ranges. Storage covers eight submissions, four heaps per recording and a combined capacity of two 1M-slot heaps plus two 4096-slot heaps. Ranges larger than 4096 or outside the heap are omitted.
- `writes` counts intercepted shader-visible destination spans. `active` counts those checked with a published submission. `matches` counts matching timelines, `retired` those already complete at query time, `waits` pending matches, `completed` successful extra waits and `wait_us` their cumulative CPU cost including any timeouts. `errors` and `disabled` invalidate a protection claim. Stats are device totals. In each block of 60 Present intervals, divide 60000000 by `total_us` for the application rate. The log also shows nearest-rank p95 and intervals over 50 ms.
- The shader may never read a matching slot or may have finished reading it. Rewrites may have identical contents. This is a conservative test of timing and destination ranges. Directly indexed heaps, root views, mapped upload data, compute/indirect work and writes before publication are outside its scope. A pass alone cannot establish cause.

## Previous test — leave time for CPU preparation on the 1080p station route

With VSync and triple buffering off at 1920 × 1080, the geometry run passed the station but released Present only about 4 ms before observed DIRECT completion. Across the first 38 comparable intervals the next CPU submission followed that completion by a median 9.37 ms. Without pacing it led completion by 18.38 ms and the run stalled. This tests an intermediate lead. The ordering is a correlation and a timestamp on the host does not identify a bad shader or resource.

Close the game, back up any DLLs being replaced and put the two x64 DLLs from the same package beside `RDR.exe`. Keep both settings off, use the same prefix and route, disable external frame caps and overlays, and replace the entire Faugus environment line.

```text
PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=2 VKD3D_RDR_MODE=diag VKD3D_RDR_PACE=overlap VKD3D_RDR_LEAD_MS=10 VKD3D_DEBUG=info VKD3D_LOG_FILE=C:/rdr-1080p-overlap.log VKD3D_QUEUE_PROFILE=C:/rdr-1080p-overlap.json
```

Play for 40–60 seconds beyond the station if possible. If it hangs, wait 6–10 seconds before closing. Save both files from `drive_c` before repeating. Remove the experimental DLLs, restore the previous pair and return to `PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=1` for the one-frame workaround.

- `overlap` is opt-in for RDR.exe, MX250, diag and latency 2. At 1920 × 1080 with sync interval zero the caller estimates the time remaining after the normal latency wait. The wait thread publishes the preceding frame number and time only after its post-present semaphore wait succeeds on the path without a present ID. A missing, stale or outlying sample falls back to the full extra render wait. Other sizes and nonzero sync intervals also use this fallback in this mode.
- The estimate rises immediately with longer work and decays by one quarter of the difference on shorter frames. The time outside Present adapts in the opposite direction. Requested lead is the smallest of the configured ceiling (integer 1–12 ms, default 10), one third of the work estimate and the estimated CPU interval less 2.5 ms. This is a prediction, not a bound on actual overlap. Work outside 12–50 ms or CPU time outside (2.5, 50] ms resets the estimates.
- Only the caller's optional wait may end on this short deadline. The normal latency wait, fence worker and allocator lifetime rules are unchanged. No draw instrumentation or FPS limiter is required.
- Check `RDRQ pace mode=overlap` and `RDRQ overlap` on the gameplay chain. `estimate_us` and `budget_us` are the current estimate and wait budget. `prev_lead_us` measures the previous return to the wait thread's completion observation, clamped to zero. `late` counts usable samples whose completion was observed after the next Present entry. `eligible` counts timed attempts and `hits` counts expired short waits out of all samples on this chain. These are CPU observations. Check for `Disabling` and compare the queue trace before interpreting the result. A lower lead ceiling is a more conservative test.

## Previous test — can the CPU start the next frame after the 1080p geometry pass?

On the MX250 the station route has passed at latency 1 and with the extra pre-blit wait at latency 2, both with poor frame times at 1920 × 1080. Waiting only for submission still reproduces the hang. The last available timestamps in several stalled runs were near draws using three color attachments and depth. This is a timing experiment. The pass and the shaders have not been established as the cause.

Close the game, back up any DLLs you are replacing and put both x64 DLLs from this build beside `RDR.exe`. Select 1920 × 1080 before the test and keep the same settings, prefix, Proton and route out of Armadillo. Replace the entire Faugus environment line. Leave frame caps, validation, shader overrides, overlays and dense tracing off.

```text
PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=2 VKD3D_RDR_MODE=probe VKD3D_RDR_PACE=geometry VKD3D_DEBUG=info VKD3D_LOG_FILE=C:/rdr-1080p-geometry.log VKD3D_QUEUE_PROFILE=C:/rdr-1080p-geometry.json
```

Save the log and profile from `drive_c`. Play for at least 40 seconds past the station if possible. If it freezes, leave the game open for 6 to 10 seconds for the automatic timeout dump.

- In probe mode, `geometry` replaces periodic and per-draw samples with timestamps at list boundaries and after the first tracked draw, dispatch or indirect command outside each group of 1920 × 1080 draws with three color attachments and depth. Only the last such transition in a large, single-use, single-list Execute is eligible. A later unclosed group invalidates it.
- At latency 2, Present still waits for the normal latency handle and the submission thread. It can stop the extra render wait if the matching timestamp is available while Execute is still pending. Missing or ambiguous markers, skipped samples or exhausted polling fall back to the full pre-blit wait. No fence or allocator is released by this test. No resolution, shader or FPS setting is changed.
- Check `RDRQ pace mode=geometry` and `RDRQ geometry` on the gameplay swapchain. `execute` is the matched timeline target, `draw` the marker's draw count and `early` the decision for that frame. `eligible` counts frames where a candidate was actually polled. `hits` counts early returns out of all samples on this chain. Zero hits cannot show that earlier overlap is stable. A `Disabling` message means pacing failed.
- Remove the test DLLs, restore the original pair and use `PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=1` to return to the stock workaround.

## Previous test — does returning from Present earlier matter?

The five dense probes stopped at different draw numbers. In the fifth run both shader pairs around the boundary changed. The previous gate delayed the submission worker while the game could still prepare the next frame. This experiment delays the caller of Present on the same route at latency 2.

Close the game. Back up any existing DLLs and put this build's x64 `d3d12.dll` and `d3d12core.dll` beside `RDR.exe`. Keep the same prefix, Proton version, graphics settings and route out of Armadillo. Replace the entire Faugus environment line. Leave shader quirks, cache overrides, validation layers, MangoHud and external frame caps off.

Start with the stronger test. Save `drive_c/rdr-render.log`. If the image stops updating, leave the game open for 6 to 10 seconds for the automatic samples.

```text
PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=2 VKD3D_RDR_MODE=probe VKD3D_RDR_FOCUS=all VKD3D_RDR_PACE=render VKD3D_DEBUG=info VKD3D_LOG_FILE=C:/rdr-render.log
```

If that passes, try this control with the same DLLs and route.

```text
PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=2 VKD3D_RDR_MODE=probe VKD3D_RDR_FOCUS=all VKD3D_RDR_PACE=submit VKD3D_DEBUG=info VKD3D_LOG_FILE=C:/rdr-submit.log
```

- Both modes preserve the normal latency wait. The submission worker publishes its latest DIRECT timeline target at callback entry, after flushing queued waits and before submitting the swapchain blit. The caller waits for this handoff. Only `render` also waits for the GPU to reach that target if still pending. The target can belong to a flush following Execute. The worker continues independently. Neither mode explicitly waits for the current frame to appear on screen.
- Check `RDRQ pace mode=` for each swapchain. `before` is the timeline counter sampled by the caller. `pending` counts samples with outstanding work out of all successful samples. `wait_us` covers the extra handoff and any extra GPU wait for the logged frame. If pending stays zero the two tests do not distinguish GPU waiting. Each extra wait has a two-second timeout. Handoff failure, a Vulkan error or timeout disables pacing on that swapchain. Check for `Disabling` even after a successful run.
- A pass can reflect less CPU/GPU overlap or lower throughput. Repeat any positive result with `VKD3D_RDR_MODE=diag` and no `VKD3D_RDR_FOCUS` to remove timestamp overhead. Pacing is opt-in for RDR.exe DIRECT queues on MX250 at latency 2 in probe or diag mode. Leave `VKD3D_RDR_PACE` unset for the previous behavior.

For regular play, remove the test pair, restore the original files and use `PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=1`.

## Previous test — follow the stall across different draw numbers

The second probe reached the post-present signal for Present 899. Two samples about two seconds apart showed 7712/7713 and the same 100 available timestamps out of 270. The last available marker followed draw 3136 and the next marker followed draw 3168 in a 4606-draw list. The previous window started at 4544. All 32 indexed draws in the new interval fit their recorded index views by byte count. These checks do not cover the index values or vertex data.

Close the game. Replace the two test DLLs beside `RDR.exe` with this build's x64 pair. Preserve any original files. Keep the same prefix, version of Proton, graphics settings and route out of Armadillo. Use only these Faugus variables, without additional Vulkan layers, an external frame cap or MangoHud.

```text
PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=2 VKD3D_RDR_MODE=probe VKD3D_RDR_FOCUS=all VKD3D_DEBUG=info VKD3D_LOG_FILE=C:/rdr-all.log
```

Allow 6 to 10 seconds after a freeze for two samples. Save `drive_c/rdr-all.log` before restarting. For normal play, remove the test pair, restore any previous files and return to the working one-frame setting.

- Look for `all=1`, `step=1` and `skipped=0`. In this mode, `focus=0` is expected. The first 8192 regular draws of each eligible DIRECT list get paired timestamps. There are up to 16896 timestamps per recording including boundaries, dispatches and indirect calls. Multiview, allocation failures and the query budget can leave gaps.
- Check the last available and first unavailable marker in each sample. A gap within a pair narrows the interval to the work bracketed by the two timestamps. A gap between pairs also includes setup and other commands. Availability can lag execution. Check for non-contiguous results and a changing prefix before drawing conclusions.
- `RDRQ reference` reports the latest successfully completed eligible single-list submission on the same queue with complete metadata for 1024 to 8192 draws. It may be from a different frame or pass. Zero draws means no reference was available. `RDRQ compare` counts matches in that reference. `pair` compares VS/PS hashes. `args_area` additionally checks the draw kind, arguments, predication fallback, render extent, color attachment count and depth attachment presence. `bindings` also compares vertex slot 0 and, for indexed calls, the index view by handle, offset, size and stride. `first_match` is the first draw with matching bindings or zero. Buffer contents, descriptors and other slots are not compared. Handles may be reused.
- These timestamps can perturb timing. If the freeze disappears or performance drops too far, save the first log and try adding `VKD3D_RDR_STEP=8` to sample draw 1 and every eighth draw. A successful instrumented run alone cannot establish a fix.

## Previous test — narrow the interval between draws 4608 and 4640

The first probe on GE-Proton11-19, MX250 and NVIDIA 580.196.7 reached the signal after Present 808. The next DIRECT submission timed out at 7377/7378. Queries 0 through 145 of 165 were available. The last was after draw 4608 and the next was after draw 4640. This brackets 32 regular draws and intervening work in a 5190-draw list. The last shader printed does not identify a fault.

With the game closed, replace both test DLLs beside `RDR.exe` with this build's x64 pair. Leave Proton's files alone. Keep the same graphics settings and take the same route out of Armadillo. Use just these Faugus variables, without additional Vulkan layers, an external frame cap or MangoHud.

```text
PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=2 VKD3D_RDR_MODE=probe VKD3D_RDR_FOCUS=4624 VKD3D_DEBUG=info VKD3D_LOG_FILE=C:/rdr-focus.log
```

If the picture freezes, allow 6 to 10 seconds for two samples and save `drive_c/rdr-focus.log` before restarting. For normal play, remove the test pair, restore any previous files and use the working one-frame setting.

- Set `VKD3D_RDR_FOCUS` to a draw number from 1 to 8192. At 4624 the probe brackets each regular draw from 4544 through 4703 with timestamps. The normal sparse intervals continue outside this window. Leave `VKD3D_RDR_STEP` unset. A step of 1 would use up the 510 interior slots near the start of the list.
- On the first timeout, look for `stalled=1`, `focus=4624` and `RDRQ marker`. For an originally infinite wait a second two-second wait returns immediately on completion. If it times out too, compare the prefix and timeline at the same target after `RDRQ recheck`. The original indefinite wait then continues. A change in the prefix shows progress. Identical samples alone cannot prove a permanent hang.
- `before-indexed` or `before-draw` and the matching `indexed` or `draw` bracket a draw. A gap between one draw and the next pre-draw marker also includes state setup and other commands. Availability can lag execution. Check for skipped or non-contiguous results.
- `RDRQ recorded` is CPU metadata for nearby draws, even outside the dense window. It covers up to 8192 draws per recording and reads no buffer contents. The area is the render area. For indexed calls, `ib_required` is (first index + count) times the index stride, relative to the bound view. A stride of zero means the comparison is unavailable. These lines do not establish which commands finished on the GPU.

## Previous test — GPU progress at latency 2

With GE-Proton11-18 and NVIDIA 580.196.7 the image still froze in both earlier runs. In `diag` the DIRECT timeline was at 7470 when waiting for 7471. In `gate` it was at 7421 when waiting for 7422. Both missing values belonged to accepted single-list submissions with two command buffers and no explicit wait semaphores. The preceding blit reached its timeline value. A separate post-present signal was never sampled. This leaves both earlier queue work and the contents of the command list to investigate.

Copy the matching x64 DLLs as described below, then make one run from the station on the same route with this Faugus environment.

```text
PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=2 VKD3D_RDR_MODE=probe VKD3D_DEBUG=info VKD3D_LOG_FILE=C:/rdr-probe.log
```

Check for `RDRQ mode=probe`, `Ensure maximum latency of 2 frames` and `RDRQ probe target=`. Wait at least five seconds if the image freezes. Save the prefix's `drive_c/rdr-probe.log` before restarting. No validation layer, gate or external frame limit is needed. Leave the mode unset to disable the experiment.

- On MX250 this mode records timestamps at the beginning and end of DIRECT lists, after the first and then every 32nd regular draw, and after dispatches and ordinary ExecuteIndirect calls. It skips multiview samples. The timestamps may change timing. If the freeze disappears, adding `VKD3D_RDR_STEP=0` keeps only the two boundary markers. A successful instrumented run alone cannot establish a fix.
- A single-list submission retains its recording through the allocator reference held by its fence. Up to eight pools per allocator and 512 timestamps per recording are used. No pool is recycled while pending. Replays, multiple-list submissions, unsupported timestamp features and the tiler suspend/resume path may yield no usable sample.
- The fence worker samples the first and every 1000th subsequent completed probe for comparison. On timeout it logs the most recent live post-present semaphore before reading query availability without a query wait. Match `RDRQ post-present counter` to the `present` signal handle in the history. It measures queue progress, not scanout. A line with `recording=0` means the wait has no matching GPU sample. This is different from zero available timestamps.
- For `stalled=1`, `prefix` is the length of the initial run of available queries. `ready` counts all available queries. If they differ, progress is non-contiguous. Marker indices start at zero. Zero available queries cannot distinguish an earlier stall from delayed reporting. A complete prefix through the end leaves later work and signalling to investigate. A partial prefix can narrow down the region, but a shader hash identifies the sampled pipeline only. Intermediate commands can also be involved.

## Previous tests — queue history and submission gating

This branch tests whether delaying a DIRECT submission until the previous swapchain blit completes helps at two frames of latency. It does not change the default latency. Leave `VKD3D_RDR_MODE` unset for stock queue behavior.

### Reproduce and compare

Use the same graphics settings, game files, prefix, Proton version and route out of Armadillo station. Disable external FPS caps, MangoHud, extra Vulkan layers, queue profiling and `VKD3D_CONFIG` overrides for this comparison.

1. Close the game. From the Actions **Artifacts (Package)** ZIP, copy only `x64/d3d12.dll` and `x64/d3d12core.dll` alongside `RDR.exe`. Move aside any existing copies first, including differently capitalized names. Leave Proton and the prefix's system DLLs alone.
2. Run A and B separately with the following Faugus environment variables. Wait at least five seconds after a freeze before terminating the game. Keep both logs. Each new run with the same log filename overwrites it.
3. For each run, check for `RDRQ mode=` and `Ensure maximum latency of 2 frames`. For B, also check for `RDRQ gate_count=1`. Without that line the extra wait has not been verified. Check whether the image freezes while audio continues. Repeat a successful B run, then compare frame times on the same route with the working one-frame setting.

### A — diagnostics

```text
PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=2 VKD3D_RDR_MODE=diag VKD3D_DEBUG=info VKD3D_LOG_FILE=C:/rdr-diag.log
```

### B — diagnostics and a bounded wait

```text
PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=2 VKD3D_RDR_MODE=gate VKD3D_DEBUG=info VKD3D_LOG_FILE=C:/rdr-gate.log
```

Logs are under the game's Wine prefix in `drive_c/`. If the marker is missing, verify which DLLs were loaded in the Proton log. To roll back, remove both test DLLs, restore any previous files and return to `PROTON_NO_NTSYNC=1 VKD3D_SWAPCHAIN_LATENCY_FRAMES=1`.

## Reading RDRQ

- All three modes track the last 12 instrumented DIRECT submissions per queue. The first stall dumps the history. Each entry has a per-queue sequence number, latest present count, execute sequence, list and buffer counts, and up to 12 signal/wait pairs. The present count restarts on a new swapchain. The execute sequence is independent of the queue profiler's global numbering.
- `returned=0` means the submission's return had not been recorded when sampled. Ignore `vr` for that entry. With `returned=1`, `vr=0` indicates a successful submission. GPU completion is a separate event. The history covers execute batches, wait flushes, blits and present completion signals. Other queues and some interop operations may be absent.
- `stall` includes the live wait object and target. `vr=2` means a timeout. Counter samples with `query_vr=0` are valid at their individual query times. Historical handles are never queried. A wait with value zero may be binary. A signal in the history does not rule out an unmet dependency or a driver stall.
- On a two-second diagnostic timeout, the original unlimited wait resumes. Finite fault/breadcrumb deadlines keep their original behavior. A process blocked elsewhere might never produce a stall dump.
- B only enables the extra wait on MX250 at latency 2. The submission thread uses the existing queue timeline signal from the second blit batch, before acquiring the Vulkan queue for the next execute. This permits CPU recording in parallel and does not wait for scanout. A failed extra wait disables gating for the rest of that queue's lifetime. Look for `RDRQ disabling gate`. A successful run only tests this ordering change and does not identify which component caused the hang.
