# RDR.exe station hang on GeForce MX250

This branch tests whether delaying a DIRECT submission until the previous swapchain blit completes helps at two frames of latency. It does not change the default latency. Leave `VKD3D_RDR_MODE` unset for stock queue behavior.

## Reproduce and compare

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

- Both modes track the last 12 instrumented DIRECT submissions per queue. The first stall dumps the history. Each entry has a per-queue sequence number, latest present count, execute sequence, list and buffer counts, and up to 12 signal/wait pairs. The present count restarts on a new swapchain. The execute sequence is independent of the queue profiler's global numbering.
- `returned=0` means the submission's return had not been recorded when sampled. Ignore `vr` for that entry. With `returned=1`, `vr=0` indicates a successful submission. GPU completion is a separate event. The history covers execute batches, wait flushes, blits and present completion signals. Other queues and some interop operations may be absent.
- `stall` includes the live wait object and target. `vr=2` means a timeout. Counter samples with `query_vr=0` are valid at their individual query times. Historical handles are never queried. A wait with value zero may be binary. A signal in the history does not rule out an unmet dependency or a driver stall.
- On a two-second diagnostic timeout, the original unlimited wait resumes. Finite fault/breadcrumb deadlines keep their original behavior. A process blocked elsewhere might never produce a stall dump.
- B only enables the extra wait on MX250 at latency 2. The submission thread uses the existing queue timeline signal from the second blit batch, before acquiring the Vulkan queue for the next execute. This permits CPU recording in parallel and does not wait for scanout. A failed extra wait disables gating for the rest of that queue's lifetime. Look for `RDRQ disabling gate`. A successful run only tests this ordering change and does not identify which component caused the hang.
