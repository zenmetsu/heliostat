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
- **Prominence boost** (`--prominence-boost [F]`). Brightens everything
  beyond the limb by a fraction F (default 0.2, i.e. 20%) above the sky
  background, from large prominences down to fine spicules. The boost
  fades in following the limb's own brightness profile, so a prominence
  meets the disk without a seam and the disk is left alone.
- **Filament darkening** (`--disk-stretch [F]`). Photospheric bleed-through
  can leave filaments too bright. This applies a tone curve to the disk
  only. Below a knee, set from the disk's own texture (about 0.9 of the
  local background), a pixel at fraction r of its background becomes
  k·(r/k)^(1+F). The default is F = 1.0, and F = 2 is dramatic.
  - Normal texture, plage and prominences are left alone.
  - Each pixel is judged against its local background, so an unevenly lit
    disk still works without `--flatten`.
- **Single images work too.** Refraction correction and flattening can be
  applied to one frame. No GIF is made in that case.
- **Formats.**
  - Input: PNG, TIFF (8/16/32-bit integer, 32/64-bit float) and FITS.
    Colour is converted to grey.
  - Output: PNG at the input's bit depth by default. With `--native`, each
    frame is written in its input's own format and sample type, and FITS
    files keep their header.

## Building

heliostat is a single C++20 file. It needs a C++20 compiler (GCC 11 or
Clang 14 or newer), pkg-config, and the development files for libpng,
libtiff and cfitsio.

**1. Install the dependencies.**

| Platform | Command |
|---|---|
| Debian/Ubuntu/Raspberry Pi OS | `sudo apt install build-essential pkg-config libpng-dev libtiff-dev libcfitsio-dev` |
| Fedora | `sudo dnf install gcc-c++ make pkgconf libpng-devel libtiff-devel cfitsio-devel` |
| Arch | `sudo pacman -S base-devel libpng libtiff cfitsio` |
| Gentoo | `emerge media-libs/libpng media-libs/tiff sci-libs/cfitsio` |
| macOS (Homebrew) | `xcode-select --install`, then `brew install pkg-config libpng libtiff cfitsio` |
| Windows (MSYS2 UCRT64 shell) | `pacman -S make mingw-w64-ucrt-x86_64-{gcc,pkgconf,libpng,libtiff,cfitsio}` |

**2. Build.**

```sh
git clone https://github.com/zenmetsu/heliostat.git
cd heliostat
make
./heliostat --help
```

If a library is missing, `make` names it instead of failing halfway
through the compile.

**3. Install (optional).**

```sh
sudo make install              # to /usr/local/bin
make PREFIX=~/.local install   # or just for you, without sudo
```

**CMake** works too, if you prefer it or want an IDE project. With vcpkg it
should also build with MSVC, though that is untested:

```sh
cmake -B build
cmake --build build
cmake --install build          # optional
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

# Brighten prominences and spicules by 50%
heliostat --prominence-boost 0.5 captures/

# Darken filaments strongly and boost prominences
heliostat --flatten --disk-stretch 2 --prominence-boost captures/

# Keep 32-bit stacked TIFF/FITS data at full depth
heliostat --native stacked/

# Correct a single image
heliostat --flatten light-1.png
```

Options that take a value also accept `--option=value`.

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
| `--prominence-boost [F]` | Brighten features beyond the limb by F above the sky (default 0.2) |
| `--disk-stretch [F]` | Darken filaments with a tone curve on the disk below a texture-based knee (default 1.0) |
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
- `--disk-stretch` fades out about 10 px inside the limb, before the edge
  gets steep enough for small limb-fit errors to look like dark features.
  Filaments right at the limb are therefore left as they are.
- `--prominence-boost` also brightens the seeing-blurred outer edge of the
  disk a little. At large gains (around 1.0) the limb appears about a pixel
  sharper and further out. Limb measurements are made before the boost, so
  they aren't affected.
- Float data is assumed to be on a 0–1 scale (Siril) or a 0–65535 scale
  (DSS and others). Any other range is scaled by the frame's maximum.
- Not supported: tiled TIFF, compressed `.fz` FITS, and 64-bit integer
  FITS.
