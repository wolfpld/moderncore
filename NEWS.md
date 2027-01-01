# Changelog

## 20270101

### Benchmarks

This release brings substantial improvements in image loading times. Some examples:

- 1920×1080 HDR EXR: 13.4 ms → 9.7 ms (1.38× faster)
- 9504×6336 HDR AVIF: 908 ms → 215 ms (4.22× faster)
- 9504×6336 HDR JPEG XL: 197 ms → 150 ms (1.31× faster)
- 8192x5464 wide gamut JPEG: 536 ms → 86 ms (6.21× faster)
- 6144×8160 HDR JPEG: 478 ms → 106 ms (4.5× faster)
- 8736×5856 SDR HEIF: 1106 ms → 130 ms (8.51× faster)
- 8736×5856 SDR AVIF: 57.9 ms → 19.8 ms (2.92× faster)
- 3024×4032 HDR HEIF: 163 ms -> 130 ms (1.26× faster)

### iv

- Added support for animated images.
  - Animations can be saved and transferred via clipboard as APNG files.
- Initial support for displaying vector images (SVG, PDF). Currently the images are rasterized at load time and are not updated when zooming.
- Images are now uploaded in chunks through a ring buffer instead of being decoded in whole to a large staging buffer. This enables decode and upload at the same time. The host image copy mechanism is used where available to skip copying pixel data to the staging buffer.
- The MIP chain is now generated with GPU compute.
- Implemented tiling engine for images larger than the maximum texture size supported by GPU (typically 16K or 32K).
  - Large images are currently decoded into a RAM-backed full-image-size buffer. There is no chunked upload yet. The buffer serves as L0 tile source.
  - MIP level tiles are generated on GPU and stored LZ4 compressed in RAM.
  - Tiles VRAM residency is governed by a LRU cache that is at least 2 GB and at most a quarter of VRAM.
- Switching between HDR and SDR modes no longer resets the view.
- Image orientation is now handled by GPU geometry, saving time previously needed for orientation normalization. Orientation is preserved when images are saved or transferred via clipboard.
- Fixed various problems with HDR reference white level.
  - Should be 203 nits, was 100 nits in some cases.
  - Sometimes the 2.03 scaling was applied twice.
- Directory listing is now sorted in natural order.
- Added key repeat handling.
- Original image name is provided for clipboard operations via the application/x-kde-suggestedfilename mechanism.
- Window title is updated after saving an image.
- Reduced PNG compression level when copying images (~2.6× speedup) and saving.
- Various Wayland and image saving fixes.

### moderncore

- Added loaders for uncompressed DICOM, animated GIF, Windows icons/cursors (ICO, CUR, ANI), and Xcursor cursors (with animations).
- Implemented animation loading for PNG (APNG), HEIF, AVIF and JPEG XL images.
- Reworked compressed texture support. Texture formats are now independent from the containers they are placed in.
  - KTX1/KTX2 is now supported, including zstd/zlib supercompression.
  - PVR now supports v2 and v3 headers.
  - Proper handling of metadata flags in containers.
  - Uncompressed texture formats are now supported.
  - Block Compression support is now complete: BC1-BC7, BC6H.
  - BC1 c0 ≤ c1 mode now decodes as transparent or black, depending on the container metadata. If no metadata is available, defaults to transparent.
  - BC3 blocks with reversed endpoint order now always use four-color interpolation.
  - Added 2D ASTC decoding including HDR.
  - Added ETC2 RGB8 A1 punchthrough alpha decoding.
  - Added signed EAC R11/RG11 decoding.
- HDR images are now processed and stored in half-float.
- Improved PNG loader.
  - Proper handling of color profiles and metadata.
  - HDR support.
  - Added support for the tRNS transparency mode.
  - Load orientation metadata from eXIf tag.
- Improved JPEG loader.
  - Fixed alternate color space gain maps.
  - Support shared-denominator gain map data.
  - Support per-channel LUTs.
  - Gain map decoding is now chunked and done in parallel with the base image.
  - Invalid gain map values are now clamped.
  - Enabled parallel decoding when the image contains restart markers.
  - Alpha channel handling has been optimized in cases when ICC transforms are active.
  - Single channel gain maps are no longer expanded into RGBA.
  - Gain map is now applied in parallel.
- Improved RAW images loader.
  - HDR white level no longer depends on bit depth.
  - The HDR reference white level is now set at a 0.75 knee after which the highlights are amplified.
  - Pixel conversion is now parallelized.
- Improved JPEG XL loader.
  - Images now have a proper reference white level.
  - Added support for CMYK, grayscale.
  - Built-in CMS is used instead of lcms2.
  - Scaled HDR images are decoded directly into half precision, avoiding a full-frame float32 temporary buffer.
- Improved HEIF / AVIF loader.
  - Fixed identity matrix images decoding as magenta.
  - Enabled parallel decoding.
  - Fixed base / gain map color matrix mismatch.
  - Primaries matrices were applied to PQ/HLG encoded pixels instead of linear light.
  - Input profiles are built from the coded transfer function instead of a fixed 2.2 gamma.
  - Limited-range expansion was done twice.
  - Improved ICC profile handle vs image selection.
  - Fixed normalization of alpha samples.
  - Fixed gain map resize / linearize order.
  - Color conversion is parallelized.
  - Gain-map preparation is parallelized and uses a precomputed half-precision LUT.
- Image row decoding is now overlapping with ICC transforms when chunk streaming in PNG, JPEG, EXR.
- Image file contents are now prefetched in PNG, JPEG, JPEG XL and WebP loaders to make sure decompression doesn't stall waiting for data (was ~60% kernel time paging in cold files).
- ICC color transforms improvements.
  - Common transforms now have fast paths that are orders of magnitude faster than the generic lcms2 approach.
  - Identity transforms are skipped altogether.
  - Transforms are now performed in parallel in PNG, JPEG, EXR and HEIF loaders.
  - Precomputed LUTs are used where applicable.
- Proper handling of premultiplied alpha in various image formats.
- Improved HLG handling by applying BT.2100 OOTF.
- The AgX tonemapper was applying gamma correction twice.
- Various bug fixes and hardenings.

### Build system

- Added `-DBUILD_IV=OFF` option for vv-only builds.
- `BUILD_TESTS` is enabled only for top-level builds.


## 20260308

### iv

- Fix crashes when receiving side of clipboard copy operation closes prematurely.
- Fix invalid selection range when starting selection beyond the bottom or right edge of image.
- Implemented switch between HDR and SDR modes.
  - The main motivation is to fix clipboard copy of wide gamut JPG files. The technicality enabling wide gamut was treating the image data as HDR, and that made the clipboard copy perform incorrect tone mapping – the wide gamut image is not HDR after all. The tradeoffs taken since iv is an image viewer and not an image editor make this hard to do properly.
  - May be toggled with a command-line parameter `-H`, `--hdr`.
  - May be toggled at runtime with the `H` key.
  - Will reload the image, if possible (if the image has been loaded from a file on disk and hasn't been modified).


## 20260222

### iv

- `ENABLE_HDR_WSI` is no longer automatically set by the application. You may set it manually, if you need it.
- **Selection tool**: Interactive selection rectangle with resize handles.
  - Drag to select image regions.
  - Resize selection by dragging corners/edges.
  - Click to cancel.
  - Visual "marching ants" selection indicator.
- **Clipboard support**
  - `Ctrl+C` - Copy selection (or entire image) to clipboard.
  - `Ctrl+X` - Cut selection to clipboard (fills with black).
  - `Ctrl+V` - Paste image from clipboard.
  - Tone mapping support when copying HDR images to clipboard and the clipboard destination does not support HDR.
  - HDR images can be transferred if the clipboard destination supports EXR format.
- **Save functionality**: `Ctrl+S` saves image to file (PNG for SDR, EXR for HDR)

### exrconv

Added a new utility to load a HDR image and save it to disk in EXR format.

### moderncore

- Prefer Vulkan drivers supporting HDR. This may result in choosing software rasterizer over e.g. Nvidia driver if [Vulkan Wayland HDR WSI Layer](https://github.com/Zamundaaa/VK_hdr_layer) is not set up.
- **JPEG gain map**: Ultra HDR and ISO 21496-1 images can be opened with proper HDR data reconstruction.
- **Wide gamut JPEG** are now loaded as HDR.
- Use proper white point value when loading HEIF images.
- Boolean values parser is now case insensitive.

### Build system

- Added CMake presets (`debug`, `release`, `static`, `profile`, `tsan`, `coverage`)
- Added framework for unit testing and coverage analysis.


## 20250421

### iv

- Escape key closes application.
- Added navigation between multiple images in directory.
- Window maximization state is now saved between sessions.

### moderncore

- Image loaders now expect expanded ~ in home paths.
- Significantly improved speed of image format detection.


## 20250323

- Initial release of the iv image viewer.

---

## As vv (https://github.com/wolfpld/vv/)

Before moderncore was made public, parts of it were released in a separate vv repository.

### 3.2 (20250215)

#### JPEG color management

This release correctly applies color profiles to JPEG files.

#### OpenEXR view windows

EXR images with more complex data and display windows are now loaded correctly.

#### AgX tone mapping operator

The tone mapping operator for viewing HDR images can be selected with the new command line option `-t`. In addition to the previously available PBR Neutral operator, the AgX operator is now supported, with two optional looks (golden and punchy).

#### Support for CMYK in JPEG

With this release, vv is now able to load and properly display CMYK JPEG images.

#### JPEG rotation

Image rotation metadata is now properly read and applied to JPEG files.

#### Alpha channel in sixel mode and block mode

Both sixel and block mode do not support transparency, which was not accounted for before. The alpha channel is now replaced by a solid background when these modes are active.

#### Sixel compatibility

Image data emitted in sixel mode is now compatible with a much wider variety of terminal emulators, at the expense of lower image quality. Terminal capability checks have been extended to include more terminals with sixel support.

#### JPEG library compatibility

Previously, vv required libjpeg-turbo to build and run. This release adds support for the classic libjpeg library.

### 3.1 (20241223)

This release introduces a number of optimizations that take advantage of modern hardware capabilities. This includes multi-core processing and SIMD code in three variants:

- SSE4.1 + FMA,
- AVX2,
- AVX512.

Note that FMA is typically provided together with AVX2, so the SSE4.1 code path won't be of much use to anyone (it's still needed to process the data if the number of pixels in the image is not divisible by two, which is an extreme edge case).

Since the x64 baseline only mandates SSE2 support, vv is now built with the `-march=native` option by default. This enables compiler-level support for all the SIMD features your CPU supports. It also makes the resulting executable less portable, which can be a problem in some use cases. You can use the `MARCH_NATIVE` CMake option to turn this off.

The optimizations make loading EXR, HEIF and AVIF files significantly faster. One of the test AVIF HDR image files that took 8+ seconds to load with vv 3.0 now loads in 0.8 seconds on my machine.

This release also introduces a new option, `-w file.png`, which saves the decoded image to a file instead of printing it to the screen.

### 3.0.1 (20241215)

Fix building on gcc.

### 3.0 (20241215)

#### Color management

This release introduces proper handling of color profiles embedded in image files. This is an important feature in today's world where things are no longer exclusively sRGB. Color management is implemented in this release for OpenEXR, JPEG XL, HEIF, and AVIF images.

#### High dynamic range

The HDR tone mapping pipeline previously available for OpenEXR images has been generalized for use with other image types that can carry HDR data. HDR processing currently supports OpenEXR, HEIF, AVIF, JPEG XL, and RGBE images.

#### Animation support

Added playback of animations contained in WebP images. This is generally available on all terminals with the text-only fallback mode. Animation playback via the Kitty graphics protocol has very limited support in terminal emulators at the moment, but is also available. Images displayed via the Kitty protocol will continue to animate even after vv has stopped running.

### 2.1 (20241125)

Fixed loading of muxed (animated) webp images. There is no support for animations.

### 2.0 (20241121)

- Support for vector images: SVG, PDF.
- FreeBSD build fixes.

### 1.1 (20241115)

- Build fixes.
- Support for BC4, BC5 in non-DX10 DDS containers.
- PCX support.
- Ability to set custom background (checkerboard or solid color).

### 1.0 (20241111)

Initial release.