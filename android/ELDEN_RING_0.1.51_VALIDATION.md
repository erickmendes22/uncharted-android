# 0.1.51 — Qualcomm 891.14 startup regression

Actual 0.1.49 capture (20261211-161215), shader 57357312: guest data=2, number=0, written=1, atomic=0, table=0; emitted storage image sampled=2 format=0. Vulkan pipeline creation returned ErrorUnknown even after regular-descriptor/no-cache retry. The previous typed storage path only selected RGBA32F (data=14, Float). It did not apply to the observed R16_UNORM descriptor.

Select R16 explicitly when the device supports R16_UNORM storage and extended formats, with the existing resource guards. Preserve capability 49 for R16, omit formatless read/write requirements only for proven typed images, and distinguish R16 from RGBA32F in shader specialization and persistent cache. No shader bypass, fake pipeline or skipped dispatch. Also repair 0.1.50 diagnostic lambda capturing a static local.

CI tests use the exact observed format values and a synthetic Vulkan compute dispatch with two storage buffers and one R16 image; the latter checks every 16-bit pixel and buffer output with formatless storage features disabled. The original guest compute shader and Qualcomm proprietary compiler are not available in CI. Actual startup remains unconfirmed until an APK is tested on 891.14. The added initialization diagnostics distinguish unsupported formats, depth views, and selected SPIR-V format. Do not claim an FPS gain from this compatibility fix.
