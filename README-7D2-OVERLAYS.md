# 7D Mark II overlays and raw playback (experimental)

This is an unofficial fork of
[magiclantern_simplified](https://github.com/reticulatedpines/magiclantern_simplified),
the official Magic Lantern repository. The branch `7d2-overlays` adds features
for the **Canon EOS 7D Mark II, Canon firmware 1.1.2**. The branch `dev` is
unmodified.

Please don't report problems with this fork to the Magic Lantern team.

## Read this first

- **The changes were written by an AI model (Claude).** The official project
  [doesn't accept substantial LLM generated code](LLM_POLICY.md), so this is
  not meant to be merged there.
- **Tested on one camera only, for a short time.** Magic Lantern is not
  supported by Canon and can harm your camera. Use it at your own risk.
- Only use it with firmware 1.1.2.

## What is added

| Feature | State |
|---|---|
| Focus peaking, with a "Soft edges" filter | used on camera |
| Raw video playback (`mlv_play`) | used on camera |
| Correct frame rate in raw video files | confirmed on camera |
| No false error message after raw recording | used on camera |
| Zebras, false colour, spotmeter, histogram, waveform, vectorscope | enabled, barely tested, off by default |
| Photo crop: stills in other shapes (see below) | used on camera |
| Overlays no longer vanish when Canon redraws its display | not yet tested on camera |

Not possible with this build: 4K, cropped raw modes, compressed raw, sound in
raw video, frame rate override.

## Install

1. Back up the card, then copy the contents of the release zip to its root.
2. If Magic Lantern isn't installed on the camera yet, run Canon's firmware
   update from the menu. It starts the Magic Lantern installer.
3. To go back to plain Canon firmware for a session, use a card without
   Magic Lantern.

In the raw player, the trash button and the "Del" item **permanently delete
the clip** on the second press.

## Photo crop

The `imgcrop` module (Modules menu) shoots stills in other shapes: 1:1, 16:9,
2.39:1, 65:24 and so on. It shows the frame in LiveView and crops each photo
after it is taken:

- **JPEG:** the photo is replaced by the crop, without recompression, a few
  seconds after it is taken. What is outside the frame is lost. The camera's
  own viewer can keep showing the uncropped photo until the camera is
  restarted.
- **RAW (CR2):** the crop goes into a small XMP file next to the photo, for
  programs such as Lightroom. The CR2 is not changed.

For 1:1, 4:3 and 16:9, Canon's own Aspect ratio setting (LiveView) is instant
and is the better choice. Photos Canon already cropped are left alone.

## Converting raw clips

[tools/mlv2mp4/mlv2mp4.py](tools/mlv2mp4/mlv2mp4.py) converts the raw clips of
this camera to MP4 or ProRes. Run it with `--help` for the options.

## Build

Needs an `arm-none-eabi` GCC; 13.3 was used.

    cd modules && make clean
    cd ../platform/7D2.112 && make clean && make -j8

`make clean` in `modules` is important, otherwise old modules end up in the zip.

## License

GPLv2, like Magic Lantern. See [COPYING](COPYING).
