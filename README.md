# s3s5proraw

Lightweight, cross-platform Fujifilm **FinePix S3 Pro / S5 Pro** SuperCCD SR `.RAF` RAW converter written in C++17 with an FLTK 1.4 GUI and headless CLI.

![s3s5proraw GUI](docs/screenshot.png)

## Features
- Dedicated native `.RAF` decoding for **FinePix S3 Pro** and **FinePix S5 Pro** dual-sensor SuperCCD SR (14-bit interleaved S + R frames, plus S5 Pro 100% DR R-synthesis).
- Automatic optical-black margin cropping and G-guided SuperCCD color-difference demosaicing.
- All 7 SuperCCD SR dynamic-range blend formulas (`S only`, `R only`, `simple`, `type 1`, `type 2`, `easy`, `linear`) with cached LUTs and multi-threaded (`std::thread`) preview & export.
- EXIF / TIFF IFD & Fujifilm MakerNote parser.
- Cross-platform **FLTK 1.4 GUI** (`s3s5proraw`) with live RGB + luminance histogram, 4x pixel magnifier with RGB/HSI readout, spot white balance, aspect-constrained cropping, rotation, and batch conversion.
- Headless **CLI tool** (`s3s5proraw-cli`, no GUI dependency) for scripted & batch conversion.
- 8/16-bit TIFF, 8/16-bit PSD, and JPEG (with EXIF APP1) export.

## Binary Sizes (Stripped Release Builds)

| Binary | Linux x86-64 | Windows x64 (Standalone, zero external DLLs) |
|---|---|---|
| `s3s5proraw` (FLTK GUI) | ~1.5 MB | ~2.1 MB |
| `s3s5proraw-cli` (Headless CLI) | ~347 KB | ~1.3 MB (static `libstdc++` + `winpthread` + `libjpeg`) |

## CLI Examples
```bash
# Inspect camera, SR sensor status, and EXIF metadata
./s3s5proraw-cli --info photo.raf

# Convert S5 Pro RAF with SR Type 1 highlight recovery to 16-bit TIFF
./s3s5proraw-cli --sr type1 --sr-mix 0.5 --gamma 2.2 -f tiff16 -o out.tif photo.raf

# Batch convert a folder of RAFs to JPEG quality 92
./s3s5proraw-cli -f jpeg -q 92 --sr easy -o ./out_jpg *.raf
```

## Building

Requires CMake 3.16+, a C++17 compiler, and **FLTK 1.4.2** (built in `third_party/fltk-build-linux` or `third_party/fltk-build-win64`, or pass `-DFLTK_BUILD_DIR=/path/to/fltk-build`).

### Linux
```bash
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux -j
./build-linux/s3s5proraw_test
./build-linux/s3s5proraw-cli --help
./build-linux/s3s5proraw
```

### Windows x64 (MinGW-w64 cross-compile from Linux)
```bash
cmake -S . -B build-win64 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake
cmake --build build-win64 -j
```
Produces standalone `build-win64/s3s5proraw.exe` (GUI) and `build-win64/s3s5proraw-cli.exe` (CLI) with zero external DLL dependencies.

## AI Assistance Disclaimer
Portions of this codebase, documentation, and test suite were generated, ported, and optimized with the assistance of AI coding tools. While verified against automated unit tests and real FinePix S3 Pro / S5 Pro `.RAF` workflows, please review the source code and test thoroughly on backups of your files before relying on it.

## License
See [LICENSE](LICENSE).
