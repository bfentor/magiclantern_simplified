Photo crop
==========

Shoot stills in other shapes: 1:1, 16:9, 2.39:1, 65:24 and so on.

Shows a frame in LiveView, and crops the photos after they are taken.

JPEG: the photo is replaced by the crop, without recompression, a few
seconds after you take it. What is outside the frame is lost.

RAW (CR2): the crop is written to a small XMP file next to the photo,
for programs such as Lightroom. The CR2 itself is not changed.

If you turn the camera off too early, the rest is done next time.

For 1:1, 4:3 and 16:9, Canon's own Aspect ratio setting (LiveView) is
instant. Photos that Canon already cropped are left alone.

:Author: bfentor, with Claude (AI)
:License: GPL
:Summary: Shoot stills in other aspect ratios (1:1, 16:9, 2.39:1...)
