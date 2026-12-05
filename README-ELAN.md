# elan-fingerprint

An **experimental** fork of [libfprint](https://gitlab.freedesktop.org/libfprint/libfprint)
that tries to make the ELAN `04f3:0c4f` fingerprint reader enroll and verify
reliably. Status: **experimental, not upstreamable, no warranty.** Read the
[known issues](#known-issues) before installing it anywhere.

The original libfprint README is in [README.md](README.md); licensing is
LGPL-2.1-or-later like libfprint (see `COPYING`).

## The problem

The stock `elan` driver treats the `04f3:0c4f` as a swipe sensor, stitches the
swipe frames into one image, extracts minutiae with NBIS and matches them with
Bozorth3. On this sensor that almost never works: enrollment succeeds, but
verification does not match your own finger.

What we found from recorded frames and offline replays:

- The sensor is fine. Raw frames (80x50 px, about 4.4 mm wide) have clear ridges.
- The stock stitcher forces a minimum motion between frames (so repeated frames
  produce fake motion), normalises every frame's brightness separately, and
  picks arbitrary sideways shifts where ridges run along the swipe. The result
  is blocky, smeared strips.
- Even with correct stitching, a strip from this narrow sensor contains only a
  handful of real minutiae (about 4 away from the strip edge), far too few for
  NBIS. Most NBIS minutiae were false ones on the strip boundary.
- Local-feature matching (SIFT-style keypoints plus a geometric consistency
  check) separates genuine from impostor swipes much better, because the
  strips show distinctive landmarks (core, creases, scars) that minutiae miss.

## What this fork changes

- `libfprint/drivers/elan_stitch.h`: new stitcher. Registers consecutive frames
  with masked zero-mean normalised cross-correlation on high-passed frames,
  allows zero motion (duplicate frames), penalises sideways jumps, drops frames
  where the finger only partly covers the sensor, and averages registered frames.
- `libfprint/elan_sift.[ch]`: small, dependency-free SIFT-style extractor and
  matcher for fingerprint strips (fixed scale, rotation and translation only).
- Core hook (`fpi-image-device.[ch]`, `fp-image-device.c`, `fpi-print.c`): image
  drivers may now supply their own feature extraction and matching instead of
  NBIS. Templates are stored as `RAW` prints, which fprintd already serialises.
- `libfprint/drivers/elan.[ch]`: uses the new stitcher and matcher; swipes are
  allowed to be longer (max 100 frames), strips shorter than 120x60 px are
  rejected with a "swipe too short, retry" error, and enrollment takes 10 swipes.
- `tools/`: data collection (`elan_collect.py`, `elan_gui.py`), offline replay
  and evaluation tools (see below).

## Measured results (offline, honest version)

Recorded on one laptop: 35 swipes of one finger (genuine) and 47 swipes of two
other fingers of the same person (impostor). Evaluated with `elan-enroll-sim`,
which runs the driver's own stitch, extract, serialise and match code:

| threshold (inliers) | genuine accepted | impostor accepted |
|---|---|---|
| 6  | 88 % | 0 % |
| 8  | 73 % | 0 % |
| 10 (default) | 67 % | 0 % |
| 12 | 58 % | 0 % |

(Mean over 200 random 10-swipe enrollments.) Important caveats:

- **Only 21 of the 35 genuine swipes (about 60 %) pass the swipe/strip length
  gates.** The percentages above are over those swipes. The others would just
  produce "swipe longer" retries. End to end, first-try acceptance at threshold 8
  is roughly 44 %.
- Enrolling on the first 10 swipes in time order and testing on the rest is much
  worse (55 / 45 / 45 / 36 % at the same thresholds), so the random-draw numbers
  are optimistic.
- The impostor set is tiny: 34 usable swipes from two other fingers of the same
  person. The highest impostor score seen was 5 inliers, but that is a tail
  statistic of a small sample. **The real false-accept rate is unknown**; do not
  trust it for anything security-critical. Do not use a threshold below 8-9
  without data from other people's fingers.
- A parameter sweep suggests max rotation 0.35 rad, match ratio 0.90 and
  threshold 9 would be better (about 84 % vs 73 % at the same safety margin).
  This is **not** applied to the code defaults.
- **Not tested on the live sensor through fprintd yet.** All numbers come from
  recorded frames.

## Building

Requires the usual libfprint build dependencies (meson, ninja, glib, libusb,
gusb, nss, pixman, ...). No OpenCV or other new dependency.

```
meson setup build -Ddoc=false -Dgtk-examples=false -Dinstalled-tests=false
ninja -C build
```

Do not install this over a distribution's libfprint casually: prints enrolled
with the old NBIS matcher stop working (see known issues).

## Collecting data and testing

Raw frames can be recorded by setting `ELAN_DUMP_DIR` (see below). Two helpers
drive the sensor interactively:

```
# guided collector: swipes, enrollment and verification, with logs (needs root
# for raw USB access; it re-runs itself under sudo)
cd build && python3 ../tools/elan_collect.py

# pygame front end that tells you when to swipe (needs pygame)
mkdir -p sessions && cd sessions && python3 ../tools/elan_gui.py --label "RIGHT INDEX" --captures 40 --skip-enroll
```

Offline tools (build targets in `tests/meson.build`): `elan-replay`,
`elan-sift-eval`, `elan-enroll-sim`, `elan-dump-strips`. `tools/dataset_eval.py`,
`tools/make_strips.sh` and the other scripts in `tools/` were used for the
analysis.

### Privacy warning: fingerprint data

Recorded frames, stitched strips and enrolled templates are **biometric data**.
**Never publish or commit them.** The `dataset/` and `sessions/` directories and
`*.pgm` / `*.u16` files are in `.gitignore` for that reason, and no recorded
data is part of this repository. Do not set `ELAN_DUMP_DIR` for a system
service such as fprintd.

## Environment variables

- `ELAN_DUMP_DIR=<dir>`: write every background-subtracted raw frame to `<dir>`
  (mode 0600) for offline analysis. Debug only, biometric data.
- `ELAN_MATCH_THRESHOLD=<n>`: minimum number of consistent keypoint matches to
  accept (default 10).
- `ELAN_OLD_STITCH=1`: use the stock stitcher instead of the new one.

## Known issues

- **Protocol errors:** about 6 of 40 swipes in one recorded session failed with
  "The driver encountered a protocol error with the device". All come from the
  1-byte "wait for finger" reply not being the expected value. A defensive
  retry was added, but it is untested on hardware and the root cause is not
  confirmed (the recorded logs were empty).
- **Calibration failures** can still occur occasionally.
- **NBIS-enrolled prints are incompatible:** prints enrolled with the stock
  matcher will not verify and the user must re-enroll.
- **The hooks apply to every ELAN device** handled by the `elan` driver, not just
  `04f3:0c4f` (frame limits, strip gates, 10 enroll stages, `RAW` prints). Gate
  by device ID before using this with other ELAN readers.
- Feature extraction runs on the default main context, not in a thread, and is
  scheduled with `g_idle_add`; applications that use a thread-default main
  context may not see it complete.
- Stitched strips of a narrow sensor depend heavily on swipe coverage: short or
  off-centre swipes often do not overlap an enrolled swipe. Longer swipes and more
  enrolled swipes help a lot.

## Credits and prior art

- [libfprint](https://gitlab.freedesktop.org/libfprint/libfprint), maintained by
  Benjamin Berg and Marco Trevisan, and all its contributors; the original ELAN
  driver is by Igor Filatov.
- Base tree: [dje4321/elanmoc2](https://github.com/dje4321/elanmoc2).
- The idea of SIFT-based matching for small, low-resolution sensors follows
  [SIGFM](https://github.com/goodix-fp-linux-dev/sigfm) ("SIFT Is Good For
  Matching") by the Goodix Fingerprint Linux Development group.
- Written with the help of Claude (Anthropic).
