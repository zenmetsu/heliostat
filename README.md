# heliostat

Align full-disk solar images on the limb. heliostat takes a timelapse from
an H-alpha (or any full-disk) telescope that drifts from frame to frame,
centres the disk in every frame, crops to the area all frames share, and
writes the aligned frames plus a looping GIF.

![Before and after: refraction and illumination correction](light-1_heliostat_imppg_cmp.gif)

*One frame before and after heliostat with `--flatten`: the etalon's
bright spot is evened out across the disk, and the limb's flattening from
atmospheric refraction is corrected.*

## Features

- **Limb-based alignment.** The disk centre comes from a fit to the limb,
  not the brightness centroid, so a disk clipped by the frame edge still
  gives its true centre. Prominences and gradients across the disk are
  rejected from the fit.
- **Refraction correction.** Near the horizon, atmospheric refraction
  squashes the disk vertically. heliostat measures the flattening and the
  direction of the minor axis in every frame, logs them, and stretches the
  disk round again.
- **Field rotation.** Rotation between frames (alt-az mounts, or a
  sequence spanning hours) is measured by correlating the disk's surface
  detail against a reference frame, and corrected.
- **Common crop.** Output is cropped to the area every frame covers
  instead of growing the canvas, with the disk centre exactly in the
  middle.
- **Illumination flattening** (`--flatten`). Large-scale brightness
  variations such as an etalon sweet spot or flat-field residue are
  modelled and divided out, while filaments, plage and other small
  features are left alone.
- **Single images work too.** Refraction correction and flattening can be
  applied to one frame. No GIF is made in that case.
- **Formats.**
  - Input: PNG, TIFF (8/16/32-bit integer, 32/64-bit float) and FITS.
    Colour is converted to grey.
  - Output: PNG at the input's bit depth by default. With `--native`, each
    frame is written in its input's own format and sample type, and FITS
    files keep their header.

## Building

heliostat is a single C++20 file. It needs libpng, libtiff and cfitsio.

| Distribution | Packages |
|---|---|
| Gentoo | `media-libs/libpng media-libs/tiff sci-libs/cfitsio` |
| Debian/Ubuntu | `libpng-dev libtiff-dev libcfitsio-dev pkg-config` |

```sh
make
```

## Usage

```sh
heliostat [OPTIONS] INPUT...
```

`INPUT` is either a directory of images or a list of files. Frames are
processed in file-name order.

```sh
# Align a directory of frames; output goes to <dir>/aligned/
heliostat captures/

# Even out the disk's illumination, and slow the GIF down
heliostat --flatten --delay 200 captures/

# Keep 32-bit stacked TIFF/FITS data at full depth
heliostat --native stacked/

# Correct a single image
heliostat --flatten light-1.png
```

| Option | Description |
|---|---|
| `-o, --out DIR` | Output directory, relative to the inputs' directory (default `aligned`) |
| `--gif NAME` | GIF file name (default `sequence.gif`) |
| `--delay MS` | Delay between GIF frames in ms (default 100) |
| `--gif-scale F` | Scale the GIF; aligned frames stay full size (default 1.0) |
| `--no-rotate` | Translation only; don't correct field rotation |
| `--no-refraction` | Measure and log the limb's flattening but don't correct it |
| `--flatten` | Even out large-scale brightness across the disk |
| `--flatten-degree N` | Polynomial degree of the brightness model, 1–8 (default 6) |
| `--reference N` | Frame whose orientation the others are rotated to (default: middle frame) |
| `--no-normalize` | Don't equalise disk brightness between GIF frames |
| `--native` | Write aligned frames in each input's format and sample type instead of PNG |

## Output

The output directory holds three kinds of file:

- **Aligned frames.** Each has the same name as its input, with a `.png`
  extension, or the input's own extension with `--native`.
- **`sequence.gif`**, which loops forever.
- **`heliostat.csv`**, with one row per frame:
  - The disk centre, plus the major and minor radii.
  - The flattening as a percentage, and the minor-axis angle in degrees
    counter-clockwise from +x.
  - Limb-fit quality: RMS residual and number of points used.
  - The field rotation, with its correlation strength.
  - With `--flatten`, the brightness model's range.

The same table is printed to the terminal. Warnings flag frames whose disk
is clipped at full scale, and frames whose radius disagrees with the rest
(usually a bad limb fit).

## Notes

- A single frame can't separate refraction from elongation caused by the
  optics or camera. Over a sequence, the refraction part changes as the
  Sun's altitude changes, and a fixed instrumental part doesn't.
- `--flatten` can't restore detail where the data is clipped.
- Float data is assumed to be on a 0–1 scale (Siril) or a 0–65535 scale
  (DSS and others). Any other range is scaled by the frame's maximum.
- Not supported: tiled TIFF, compressed `.fz` FITS, and 64-bit integer
  FITS.
