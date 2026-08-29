# Resource benchmark, 2026-08-29 — every mode, measured on the real pair

Method: each scenario driven from the dashboard, 10-15 one-second samples of
`\Process(SuperCloneServer)\% Processor Time` (normalized to 8 cores),
per-pid GPU engine counters, process working set, and `top` on the tablet
(single-core %, RSS). The Zoom scenario holds the DirectShow camera with an
ffmpeg consumer. The machine was running Omar's normal desktop load
(system CPU 50-70% throughout), so server-attributed numbers are the story,
not system totals.

## Results

| Scenario | Srv CPU avg/max | GPU 3D | GPU enc | RAM (WS) | Tablet CPU | Tablet RSS |
|---|---|---|---|---|---|---|
| Forward Sharp (2456x1600) | 2.9% / 4.4% | 46% | - | 165 MB | 36% | 139M |
| Forward Balanced | 2.5% / 3.1% | 44% | - | 248 MB | 33% | 139M |
| Forward Smooth | 2.7% / 3.3% | 42% | - | 317 MB | 31% | 141M |
| Back camera + preview | 2.8% / 3.3% | 26% | 7.4% | 540 MB | 19% | 145M |
| Back camera, preview hidden | 1.8% / 2.7% | 22% | 0% | 543 MB | 23% | 144M |
| Back camera -> vcam consumer (Zoom case) | 2.8% / 5.2% | 25% | 2.4% | 565 MB | 21% | 143M |
| Reverse screen mirror | 2.5% / 3.5% | 35% | 5.5% | 639 MB | 4% | 134M |
| Forward again (after 7 switches) | 2.0% / 3.6% | 22% | 3.7% | **703 MB** | 4% | 133M |

## The good news

- **CPU is a non-story**: the server never averaged above 2.9% of this
  8-core machine in any mode, Zoom consumer included. Quick Sync carries the
  encode; the CPU carries bookkeeping.
- The tablet is equally clean: 19-36% of one core while decoding/encoding,
  under 5% in screen-mirror mode, RSS stable at 133-145MB across every
  switch - no growth, no leak on the Android side.
- Hiding the preview measurably drops the server (2.8->1.8% CPU, encode
  engine to zero) on top of the already-measured fps doubling.

## The bad news: the server leaks on every pipeline rebuild

Working set marched 165 -> 248 -> 317 -> 540 -> 543 -> 565 -> 639 -> 703 MB
across seven mode/profile switches and never came back down. Private bytes
told the same story (1.73 -> 2.53 GB committed), which rules out mere cache
growth. Roughly 60-90 MB is retained per rebuild - a day of normal switching
would balloon the process into the gigabytes.

Suspects, in order: the encoder/capture teardown on `[settings] rebuilding
pipeline` (D3D textures or MFT instances not released), the reverse
decoder's per-session allocations, and the virtual camera's RGB buffer
recreation. Not investigated yet - this document is the measurement, the
fix is its own task.
