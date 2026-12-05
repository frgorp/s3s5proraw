# s3s5proraw — Project Architecture & Maintenance Context

This document captures the technical architecture, Fujifilm `.RAF` sensor invariants, performance design, and build/verification workflows needed to safely maintain and extend `s3s5proraw`.

---

## 1. Repository Layout

| Path | Role |
|---|---|
| `CMakeLists.txt` | Top-level CMake build defining `s3s5proraw_core`, `s3s5proraw` (FLTK GUI), `s3s5proraw-cli` (headless CLI), and `s3s5proraw_test` (host unit tests). |
| `cmake/mingw-w64-x86_64.cmake` | MinGW-w64 cross-compilation toolchain file for standalone Windows x64 binaries. |
| `src/core/ExifParser.h`, `ExifParser.cpp` | Portable C++17 EXIF / TIFF IFD & Fujifilm MakerNote parser and digest formatter. |
| `src/core/RawEngine.h`, `RawEngine.cpp` | Portable C++17 `.RAF` loader, 24 FinePix camera profiles, SuperCCD HR/SR/EXR & Bayer demosaicing, 7 SR blend modes, preset I/O, and TIFF/PSD/JPEG writers. |
| `src/fltk/s3s5proraw_fltk.cpp` | Cross-platform FLTK 1.4 GUI (preview canvas, histogram, 4x magnifier, WB/Tone/SR/EXIF tabs, batch convert). |
| `src/fltk/s3s5proraw_win.rc` | Windows PE version resource for `s3s5proraw.exe`. |
| `src/cli/s3s5proraw_cli.cpp` | Headless CLI (`s3s5proraw-cli`) linking only `s3s5proraw_core` (zero FLTK GUI dependency). |
| `tests/test_engine.cpp` | Self-contained unit test suite & S5 Pro development benchmark. |
| `docs/screenshot.png` | Live GUI screenshot embedded in `README.md`. |
| `LICENSE` | Restrictive All Rights Reserved license (personal/educational non-commercial use only; FLTK 1.4.x separately under LGPLv2 + static linking exception). |

---

## 2. Critical Fujifilm `.RAF` & SuperCCD Invariants

These details are non-obvious and easy to regress when modifying `RawEngine.cpp`:

### 2.1 RAF Header Offsets (Big-Endian)
- `0x00..0x0F`: Magic `"FUJIFILMCCD-RAW "`
- `0x18..0x1B`: 4-byte model/DR ID (`"2001"` S3Pro Wide DR, `"2002"` S3Pro Std, `"2101"` S5Pro Wide DR, `"2103"` S5Pro Std)
- `0x1C..0x3B`: Camera model name (32 bytes, space/null padded)
- `0x54 / 0x58`: Embedded JPEG offset / length (contains EXIF APP1 + MakerNotes)
- `0x5C / 0x60`: CFA metadata table offset / length
- `0x64 / 0x68`: Primary CFA (S-frame) offset / length
- `0x80 / 0x84`: Optional secondary CFA (R-frame) offset / length

### 2.2 S3 Pro / S5 Pro Dual-Frame SR Handling
- **`hdr->cfaLength` quirk**: On FinePix S5 Pro RAF files, `hdr->cfaLength` (`0x68`) frequently records **only** the S-frame size (`2176 * 1444 * 4 = 12,568,576` bytes), while the R-frame immediately follows in the file (or is referenced at `0x80`/`0x84`). Always pass `availFromCfa = buf.size() - cfaOff` into `UnpackAndDemosaicSuperCCD()` — **never** truncate to `hdr->cfaLength`.
- **Short R-frame height**: The R-frame may omit the trailing `bottomSkip` rows, so R-frame presence checks require only `strideW * (topSkip + activeH) * 4` bytes (`minRFrameBytes`).
- **S5 Pro 100% DR fallback**: When `id == "2101"`, `cfa2Len == 0`, and the file holds only a single frame, synthesize `R = S >> 4`.

### 2.3 Optical-Black Margins & Edge Interpolation
- Every camera entry in `DetectCameraModel()` (`CamSpec::width`, `CamSpec::fixedHeight`) specifies the **full sensor stride** *including* optical-black margins. Active image dimensions are always **subtracted**:
  - `activeW = strideW - leftSkip - rightSkip` (e.g., S5 Pro: `2176 - 16 - 18 = 2142`; F700: `1472 - 16 - 16 = 1440`)
  - `activeH = totalH - topSkip - bottomSkip` (e.g., S5 Pro: `1444 - 2 - 2 = 1440`)
- Black level is measured from the skipped left margin (`bx = 2 .. leftSkip - 3`), with fallback to `min` / `defaultBlack`.
- Border pixels in `InterpolateSuperCCDFrame()` **must** average only in-bounds orthogonal neighbors. Clamping out-of-bounds coordinates back to `(x, y)` reads the wrong color channel on the 1px border and produces a visible pink/magenta frame when WB gains are applied.

### 2.4 SuperCCD Pixel Layout & Checkerboard Polarity
- Each SuperCCD site `(x, y)` stores a 16-bit little-endian `(R/B, G)` pair:
  - **Interleaved** (`2 * strideW` uint16/row): used when `tag0100W == 2 * m_rawWidth`, or on S2Pro/S3Pro/S5Pro.
  - **Row-pair**: full `R/B` row followed by full `G` row.
  - **Row-interleaved SR** (F700/F710/S20Pro): 4 sub-rows per output row (`S_RB`, `R_RB`, `S_G`, `R_G`).
- **Color polarity**:
  - Every `(x, y)` has a true `G` sample (`channel 1`).
  - `((x + y) & 1) == 0` has true `R` (`channel 0`) and interpolates `B` (`channel 2`).
  - `((x + y) & 1) == 1` has true `B` (`channel 2`) and interpolates `R` (`channel 0`).
- **Thread safety**: Because every pixel writes only its missing R/B channel while reading orthogonal neighbors' *true* (unmodified) R/B and G channels, `InterpolateSuperCCDFrame()` is completely data-race-free across parallel row bands.

### 2.5 RAF White Balance Tags (`0x2000..0x2FF0`)
- Each 8-byte WB tag contains 4 big-endian `uint16_t` words: `[G1, R, G2, B]`.
- Multipliers relative to green are **`R / G_avg`** and **`B / G_avg`** (not `G / R`).
- 14-bit sensors have white level `16383` (`0x4000` ceiling); do not bit-shift raw 14-bit samples `<< 4`.

---

## 3. Performance Architecture

Interactive preview development on an S5 Pro dual-frame image (`2142×1440`, `SR_TYPE1`) runs in **~4–6 ms** (down from ~2000 ms naive `pow()` and ~44 ms single-threaded):

1. **Cached LUTs**:
   - `BuildPowTable()` caches `(gamma, sensitize, contrast, brightness, gammaLog, freeCurve, FNV1a(freeToneCurve))` and populates both `m_powTable16[65536]` and `m_powTable8[65536]`. Dragging WB, saturation, rotation, or SR sliders skips all 65,536 `pow()` calls.
   - `BuildSRLuts()` caches `m_srGammaLut[65536]` (pre-scaled to `[0, 65535.0f]` to avoid per-channel divides/multiplies in inner loops) and `m_srLumPowLut[4096]`.
2. **Zero-Allocation Single-Pass Preview**:
   - `DevelopPreview()` writes directly into `m_rgb8` via `m_powTable8` and accumulates lock-free per-thread histograms (`4 KB` stack-local per worker) in the same pass, avoiding temporary 18.5 MB `uint16_t` buffers.
3. **Specialized & Parallel Row Kernels**:
   - `DevelopBand<SRMode, DoSat, ToRGB8>()` hoists SR blend mode, saturation toggle, and rotation stride (`sStep`) out of the inner pixel loop.
   - WB gains use 16.12 fixed-point integer math (`wrFix` clamped `<= 15.99 * 4096` so `uint32_t` multiplication cannot overflow).
   - `RunParallelRows()` fans out horizontal bands across up to 8 `std::thread` workers (main thread executes the final band; single-threaded for small images `< 200,000` pixels).
4. **Demosaicing & UI Optimizations**:
   - `InterpolateSuperCCDFrame()` and `UnpackAndDemosaicBayer()` normalize via a 65,536-entry `normLut` and split interior loops (branch-free, constant divisor) from border handlers.
   - `PreviewCanvas::draw()` caches horizontal source byte-offset arrays (`m_x0Off`, `m_xMOff`) per resize to eliminate integer divisions in the downscale loop.
   - `MagnifierWidget::draw()` reuses a persistent `m_patchBuf`.
   - `chSRMode` escapes `/` as `\/` when calling `Fl_Choice::add()` so formulas containing `1/g` do not create FLTK submenus.

---

## 4. Building & Cross-Compiling

### Prerequisites
- **Linux host**: `cmake >= 3.16`, `g++` (C++17), X11/Xft/Xrender dev headers (for FLTK).
- **Windows x64 cross-compile**: `g++-mingw-w64-x86-64-posix` (POSIX threads model is required for `std::thread` static linking) and `x86_64-w64-mingw32-windres`.
- **FLTK 1.4.2** extracted to `third_party/fltk-1.4.2/` and built statically (with bundled `fltk_jpeg`, `fltk_png`, `fltk_z`):

```bash
# Build FLTK 1.4.2 for Linux
cmake -S third_party/fltk-1.4.2 -B third_party/fltk-build-linux \
  -DCMAKE_BUILD_TYPE=Release \
  -DFLTK_BUILD_TEST=OFF -DFLTK_BUILD_EXAMPLES=OFF -DFLTK_BUILD_FLUID=OFF \
  -DFLTK_USE_SYSTEM_LIBJPEG=OFF -DFLTK_USE_SYSTEM_LIBPNG=OFF -DFLTK_USE_SYSTEM_ZLIB=OFF
cmake --build third_party/fltk-build-linux -j

# Build FLTK 1.4.2 for Windows x64 (MinGW-w64)
cmake -S third_party/fltk-1.4.2 -B third_party/fltk-build-win64 \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake \
  -DFLTK_BUILD_TEST=OFF -DFLTK_BUILD_EXAMPLES=OFF -DFLTK_BUILD_FLUID=OFF \
  -DFLTK_USE_SYSTEM_LIBJPEG=OFF -DFLTK_USE_SYSTEM_LIBPNG=OFF -DFLTK_USE_SYSTEM_ZLIB=OFF
cmake --build third_party/fltk-build-win64 -j
```

### Build `s3s5proraw` & `s3s5proraw-cli`

```bash
# Linux
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux -j
strip --strip-unneeded build-linux/s3s5proraw build-linux/s3s5proraw-cli

# Windows x64 (standalone, zero external DLLs)
cmake -S . -B build-win64 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake
cmake --build build-win64 -j
x86_64-w64-mingw32-strip --strip-unneeded build-win64/s3s5proraw.exe build-win64/s3s5proraw-cli.exe
```

---

## 5. Verification Checklist Before Committing

1. **Run unit tests** (note: `tests/test_engine.cpp` uses a custom `REQUIRE()` macro because Release builds pass `-DNDEBUG`, which would strip `assert()`):
   ```bash
   ./build-linux/s3s5proraw_test
   ```
   Expected invariants:
   - Neutral gray card RGB = `(135, 135, 135)` (tolerance `<= 2` across R/G/B)
   - F700 SR: active area `1440×1084`, edge matches interior, `S-only=204`, `R-only=98`, `Simple=186`
   - S5 Pro SR: active area `2142×1440` even when `hdr->cfaLength` is S-frame-only, `S-only=214`, `R-only=99`, all 7 SR modes + 90° rotations pass, `SR_TYPE1` develop `~4–8 ms`
   - Valid TIFF, PSD, and JPEG magic headers exported
2. **Verify standalone Windows DLL imports**:
   ```bash
   x86_64-w64-mingw32-objdump -p build-win64/s3s5proraw.exe | grep "DLL Name:"
   x86_64-w64-mingw32-objdump -p build-win64/s3s5proraw-cli.exe | grep "DLL Name:"
   ```
   Neither binary should import `libstdc++-6.dll`, `libgcc_s_seh-1.dll`, or `libwinpthread-1.dll` (`s3s5proraw-cli.exe` should import only `KERNEL32.dll` and `msvcrt.dll`).
3. **CLI smoke test**:
   ```bash
   ./build-linux/s3s5proraw-cli --help
   ```
4. **Keep `third_party/`, `build-*/`, and binaries untracked** (handled by `.gitignore`).
