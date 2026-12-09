# FMV overlay profiling experiment

This branch adds opt-in timing around the Xbox NV2A video-overlay path in
`hw/xbox/hle/pb/pbdraw.c`. It does not change synchronization or rendering.

## Build

Follow [android/README.md](android/README.md) for the full native-core and APK
build. The important detail is to rebuild `hakuxcore`, run
`bash tools/native/app-libs.sh`, and then assemble the APK; otherwise Gradle
will package the previous native library.

Build from branch `fmv-overlay-profiling`.

## Capture

Install and launch the experimental APK on the Retroid Pocket Mini V2. With
ADB connected:

```sh
adb shell setprop debug.hakux.fmvprof 1
adb logcat -c
adb logcat -v threadtime -s hakuX-fmv-prof
```

Start the same prerendered cutscene in KOTOR or the Mafia 1 Xbox port and let
it play for 10-20 seconds. The profiler emits up to 600 samples, each with:

- `wait`: time spent in `coh_pend_wait` waiting for pending GPU copies to
  land in guest memory.
- `upload`: total time spent in `hle_draw_overlay_upload`.
- `cpu_yuv`: time spent in the scalar BT.601 YUY2/UYVY-to-RGBA conversion
  inside that upload. The difference between `upload` and `cpu_yuv` is the
  remaining descriptor, arena allocation and wrapper work.
- input/output dimensions and source pitch.

Stop the log capture with Ctrl+C, then disable the property:

```sh
adb shell setprop debug.hakux.fmvprof 0
```

## Interpreting results

- Consistently high `wait` with low `upload`: investigate the coherence
  dependency and whether the wait is necessary for every frame.
- Low `wait` with high `cpu_yuv`: optimize the CPU YUV converter first.
- High `upload` but low `cpu_yuv`: inspect arena allocation, memory copies,
  and the Vulkan upload path.
- Neither is high, or no samples appear: this overlay path is not the
  demonstrated bottleneck; next trace the movie's guest decoder and its
  presentation path instead. No samples may also mean the game does not use
  the modeled NV2A overlay.

Do not remove or bypass `coh_pend_wait` based on intuition alone. It protects
correctness when the GPU has pending writes to the video surface.
