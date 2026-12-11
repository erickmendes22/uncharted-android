# Elden Ring Daedalus 0.1.50 — validation notes

Source workload: Elden-Ring-Daedalus-20261211-130512.log.txt, installed 0.1.46, Turnip Gen8 V39 patched, 1024x576. CPU windows near lines 1014, 1120, 1217 and nearby GPU profile windows. This is a heavy-load reference, not a clean 0.1.48 vs 0.1.50 matched A/B. Some shader compilation remains. Only aggregate counts are available; no exact sequence of pipelines, fragment invocations, driver bind cost or eligible depth draw count.

The standalone replay runs the actual GraphicsBindMemo, checks that the bound pipeline remains identical and models a 1024x576 grid of 2x2 fragment groups. It does not execute guest shaders or measure Adreno. It also does not claim the synthetic host clock result is renderer time.

Assumptions (low / middle / high): repeat probability 20/50/80%; bind CPU cost 0.25/0.60/1.00 us; fraction of elapsed texture-bind cost removed 15/30/50%; fragment share of listed hot shader time 40/60/80%; occupied pixels per 2x2 group 2/3/4; other-depth time removable 0/10/25%. Depth removal is experimental, disabled by default. VRS must be enabled and supported for VRS savings. Shadow savings are not assigned without evidence. CPU and texture timings are not a measured critical path.

| Scenario | Synthetic redundant binds/frame | Conditional CPU work hypothesis (ms/frame) | Conditional GPU hypothesis (ms/sample) |
|---|---:|---:|---:|
| Low | 241–246 | 0.365–0.455 | 1.048–1.200 |
| Middle | 596–599 | 0.964–1.147 | 2.223–2.512 |
| High | 953–994 | 1.965–2.276 | 3.462–3.881 |

The CPU estimate includes potential elapsed texture-bind savings, not guaranteed on-CPU savings. The GPU middle estimate is below the ~3 ms goal. The high estimate is not a prediction. Actual net gains can be zero or negative. GPU top shader times include vertex, synchronization and other costs; the assumed fragment fractions reflect that. Missing data should be measured with compact telemetry in the test APK: draw coverage by group and actual VRS flags (including four historically costly hashes); depth first blocker, candidate and skipped totals; graphics bind attempted/candidate/skipped and 1/64 thread CPU samples; exact texture-set hits and generation misses; GPU valid sample count, drops, discarded samples and tail of the top labels. GPU reporting defaults to 10 top labels and two idle gaps, preserving grouped totals and aggregating every G-buffer segment label for the four costly PS hashes (even when not in the top ten); use BB_ELDEN_GPU_PROFILE_VERBOSE=1 for full detail. Counts refer to presented-frame windows and GPU times to sampled display intervals, so exact alignment must not be assumed.

Build on GitHub Actions before real Adreno A/B. Compare the same driver, resolution, VRS setting, camera/workload, thermal conditions and warm cache; identify actual CPU/GPU changes, startup and rendering correctness separately. The new binary cache generation requires warming the cache before comparison.
