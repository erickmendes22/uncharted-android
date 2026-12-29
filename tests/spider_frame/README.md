# ARM64 frame comparison for Spider-Man Daedalus

Run the CPU-only workflow on the port branch using a commit message that
includes `[cpu-only]`. This bypasses Android packaging. The comparison uses
the FEX revision and Android port patches pinned by the 0.2.81 build.
Both executables link the same port call adapter. The second replaces only
objects changed by `jit.patch`. The Android build applies that same patch
after the generic FEX patches. The optimization can be turned off in the
launcher. Changing it requires restarting the guest.

## What the comparison measures

A freestanding x86-64 kernel updates linked node transforms, culls objects and
publishes synthetic render packets. Two independent FEX contexts execute it
concurrently. A third worker copies approximately 21.7 MiB per frame while
consuming the published packet ranges. The timed interval starts before
releasing the workers and ends after the final barrier. No per-thread times
are added to estimate total elapsed time.

There are no game instructions, GPU commands or Android drivers in this test.
A prior 720p session supplies the scale of the workload only. In the heavy
window the game took 28.5 ms per frame. Main and Render used 26.77 and
27.67 ms of CPU concurrently at about 1801 draws. The background linear
readback worker spent 8.39 ms waiting, but the corresponding guest fence
waits measured 0.00 ms. These 8.39 ms are excluded from the expected gain.

The fixed control uses 1801 draws and 613/618 visits per draw on all machines.
For the other tests only the reference sets the work count, twice, before
any timed pairs. Each pair then executes identical work on the same executor.
The medium test uses 1136 draws and CPU budgets of 22.41/26.72 ms. Keep the
fixed test, the heap model, and the shared anonymous page model separate.
The latter approximates the port's shared mappings. It does not reproduce
its aliasing or actual page contents.

Read each summary as Main and Render p50, followed by total p50/p95/p99
and the reference-minus-candidate difference of p50 for each pair, in ms.
The headline measure is the median of these paired differences. It can
differ from subtracting the two medians. A decrease in this model does
not imply the same decrease in an Android game or any change to AOT.

## Correctness checks

The first frame checks every node and packet against the same source
compiled for native ARM64. At the end, both roles' return values and all
final node and packet words feed checksums compared between runs. The
worker checks packet publication and staging bytes. Small and unbalanced
cases cover incomplete batches, fallback translation and shared mappings.
Keep SVE disabled and TSO enabled in both arms. Worker CPU pinning is local
to the Linux test executable. No affinity changes are made to the app.

## Release validation for 0.2.82

[CPU-only run 318](https://github.com/erickmendes22/uncharted-android/actions/runs/52559765363)
used two Neoverse N2 runners, 10 warmup frames and six alternating pairs
of 64 measured frames per calibrated case. Numbers in the table are ms.

| Model | Reference p50 | Candidate p50 | Paired reduction | Reference p95 | Candidate p95 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Shared heavy 1 | 28.202 | 24.041 | 4.122 | 28.576 | 24.284 |
| Shared heavy 2 | 27.674 | 23.483 | 4.048 | 27.826 | 23.700 |
| Shared medium 1 | 26.277 | 22.384 | 3.904 | 26.602 | 22.561 |
| Shared medium 2 | 26.855 | 22.858 | 4.008 | 27.102 | 23.001 |
| Heap heavy 1 | 27.566 | 25.533 | 2.081 | 27.970 | 25.837 |
| Heap heavy 2 | 27.598 | 25.550 | 2.019 | 27.773 | 25.685 |

Seven of the twelve shared heavy pairs reached 4 ms. The fixed controls had
medians of 2.300 and 2.026 ms over three shorter pairs. The first control
had one regression of 9.526 ms. Keep this outlier and the heap results in
mind when comparing against Android. Neither the phone nor the actual GPU
is measured here.
