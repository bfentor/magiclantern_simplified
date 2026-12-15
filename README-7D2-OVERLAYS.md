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
| Sound with raw video: Canon's own video (with sound) is recorded alongside, see below | used on camera |
| Black border left out of raw video: less data, so more height at the same card speed | used on camera |
| Raw recording ends cleanly when the card is full, and the clip still plays | tested on a computer only |

Not possible with this build: 4K, cropped raw modes, compressed raw, 10/12-bit
raw, sound inside the raw file, frame rate override.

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

## Sound with raw video

Raw files can't hold sound on this camera, so Canon records its normal video
(with sound, from the built-in or an external microphone) at the same time,
and the sound is added when converting.

1. RAW video menu: turn on **H.264 proxy** (one of the advanced items).
2. Canon's menu: Sound recording on, movie format **MOV** (uncompressed
   sound), and IPB rather than ALL-I, so Canon's video takes less card speed.
3. Press REC as usual. Canon starts, the raw clip starts with it (about 0.2 s
   later), and REC again stops both. The raw clip gets the same name as
   Canon's video, e.g. `IMG_1234.MLV` and `IMG_1234.MOV`.
4. Convert with `mlv2mp4.py IMG_1234.MLV --audio IMG_1234.MOV`. The sound is
   lined up by matching the two pictures; `--audio-start` sets it by hand.

Both recordings share one SD card, so leave some headroom in card speed.
What happened is written to `ML/LOGS/PROXY.LOG`. If Canon stops by itself
(card full, time limit), the raw clip stops too.

## Raw video size

In normal 1080p, the 7D2 reads the sensor with 3 pixels combined into one,
which gives 1832 real pixels across (Canon's 1920 wide video is scaled up from
the same readout) and up to 1048 lines. The height follows the aspect ratio
set in the RAW video menu; what limits it is the card's write speed:

| Aspect ratio | Picture | Data at 23.976 fps |
|---|---|---|
| 2.35:1 | 1832 x 790 | about 62 MB/s |
| 16:9 | 1832 x 1044 | about 81 MB/s |

The recorded frames are 1856 wide: 16 black columns on the left and 8 on the
right are left in, so that every row can be copied with aligned DMA.
`mlv2mp4.py` removes them.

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
