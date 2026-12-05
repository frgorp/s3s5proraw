// s3s5proraw_cli.cpp : Cross-platform headless CLI for Fujifilm FinePix S3 Pro / S5 Pro .RAF conversion
#include "../core/RawEngine.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

static std::string ToLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static bool ParseInt(const char* s, int& out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    long v = std::strtol(s, &end, 10);
    if (end == s || *end != '\0') return false;
    out = static_cast<int>(v);
    return true;
}

static bool ParseFloat(const char* s, float& out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    float v = std::strtof(s, &end);
    if (end == s || *end != '\0') return false;
    out = v;
    return true;
}

static bool ParseWBMode(const std::string& raw, int& outMode) {
    int num = 0;
    if (ParseInt(raw.c_str(), num) && num >= 0 && num <= 12) {
        outMode = num;
        return true;
    }
    std::string k = ToLower(raw);
    if (k == "asshot" || k == "as-shot")            { outMode = 0;  return true; }
    if (k == "daylight")                            { outMode = 1;  return true; }
    if (k == "shade")                               { outMode = 2;  return true; }
    if (k == "fl-daylight" || k == "fluorescent1")  { outMode = 3;  return true; }
    if (k == "fl-warm" || k == "fluorescent2")      { outMode = 4;  return true; }
    if (k == "fl-cool" || k == "fluorescent3")      { outMode = 5;  return true; }
    if (k == "incandescent" || k == "tungsten")     { outMode = 6;  return true; }
    if (k == "auto")                                { outMode = 7;  return true; }
    if (k == "custom1")                             { outMode = 8;  return true; }
    if (k == "custom2")                             { outMode = 9;  return true; }
    if (k == "average" || k == "avg")               { outMode = 10; return true; }
    if (k == "spot")                                { outMode = 11; return true; }
    if (k == "temp" || k == "kelvin")               { outMode = 12; return true; }
    return false;
}

static bool ParseSRMode(const std::string& raw, int& outMode) {
    int num = 0;
    if (ParseInt(raw.c_str(), num) && num >= 0 && num <= 6) {
        outMode = num;
        return true;
    }
    std::string k = ToLower(raw);
    if (k == "s" || k == "s-only")   { outMode = s3s5proraw::SR_S_ONLY; return true; }
    if (k == "r" || k == "r-only")   { outMode = s3s5proraw::SR_R_ONLY; return true; }
    if (k == "simple")               { outMode = s3s5proraw::SR_SIMPLE; return true; }
    if (k == "type1")                { outMode = s3s5proraw::SR_TYPE1;  return true; }
    if (k == "type2")                { outMode = s3s5proraw::SR_TYPE2;  return true; }
    if (k == "easy")                 { outMode = s3s5proraw::SR_EASY;   return true; }
    if (k == "linear")               { outMode = s3s5proraw::SR_LINEAR; return true; }
    return false;
}

static bool ParseOutputFormat(const std::string& raw, s3s5proraw::OutputFormat& outFmt) {
    std::string k = ToLower(raw);
    if (k == "tiff16" || k == "tif16" || k == "tiff" || k == "tif") { outFmt = s3s5proraw::OUT_TIFF_16; return true; }
    if (k == "tiff8"  || k == "tif8")                               { outFmt = s3s5proraw::OUT_TIFF_8;  return true; }
    if (k == "psd16"  || k == "psd")                                { outFmt = s3s5proraw::OUT_PSD_16;  return true; }
    if (k == "psd8")                                                { outFmt = s3s5proraw::OUT_PSD_8;   return true; }
    if (k == "jpeg"   || k == "jpg")                                { outFmt = s3s5proraw::OUT_JPEG;    return true; }
    return false;
}

static const char* FormatExtension(s3s5proraw::OutputFormat fmt) {
    switch (fmt) {
        case s3s5proraw::OUT_PSD_16:
        case s3s5proraw::OUT_PSD_8:   return ".psd";
        case s3s5proraw::OUT_TIFF_16:
        case s3s5proraw::OUT_TIFF_8:  return ".tif";
        case s3s5proraw::OUT_JPEG:    return ".jpg";
    }
    return ".tif";
}

static std::string DefaultOutputPath(const std::string& inPath,
                                     const std::string& outDir,
                                     s3s5proraw::OutputFormat fmt) {
    size_t slash = inPath.find_last_of("/\\");
    std::string fname = (slash == std::string::npos) ? inPath : inPath.substr(slash + 1);
    size_t dot = fname.find_last_of('.');
    std::string stem = (dot == std::string::npos) ? fname : fname.substr(0, dot);
    std::string dir = outDir;
    if (dir.empty()) {
        dir = (slash == std::string::npos) ? "." : inPath.substr(0, slash);
    } else if (dir.back() == '/' || dir.back() == '\\') {
        dir.pop_back();
    }
    return dir + "/" + stem + FormatExtension(fmt);
}

static void PrintUsage(const char* prog) {
    std::cout
        << "s3s5proraw-cli - Headless Fujifilm FinePix S3 Pro / S5 Pro SuperCCD SR RAW Converter\n\n"
        << "Usage:\n"
        << "  " << prog << " [options] <input.raf> [input2.raf ...]\n\n"
        << "Output options:\n"
        << "  -o, --output <path>       Output file (single input) or output directory (batch)\n"
        << "  -f, --format <fmt>        tiff16 (default), tiff8, psd16, psd8, jpeg\n"
        << "  -q, --quality <1-100>     JPEG quality (default: 95)\n"
        << "      --progressive         Enable progressive JPEG encoding\n"
        << "      --crop <x0,y0,x1,y1>  Crop rectangle in output coordinates\n"
        << "      --rotate <deg>        Rotate: 0, 90 (right), 270 or -90 (left)\n\n"
        << "White balance & tone options:\n"
        << "      --wb <mode>           asshot, daylight, shade, fl-daylight, fl-warm, fl-cool,\n"
        << "                            incandescent, auto, custom1, custom2, average, spot, temp (or 0..12)\n"
        << "      --temp <K>            Color temperature in Kelvin (2000..12000, sets --wb temp)\n"
        << "      --wb-tune <R,G,B>     White balance fine-tune multipliers (e.g. 1.05,1.0,0.95)\n"
        << "      --spot-wb <x,y>       Sample spot white balance from pixel (x,y)\n"
        << "  -e, --exposure <EV>       Exposure compensation in EV (-3.0..3.0, default: 0.0)\n"
        << "  -g, --gamma <val>         Tone curve gamma (0.4..4.0, default: 2.2)\n"
        << "      --gamma-log           Use logarithmic gamma curve\n"
        << "      --contrast <val>      Contrast (0.2..2.5, default: 1.0)\n"
        << "      --brightness <val>    Brightness (-0.5..0.5, default: 0.0)\n"
        << "      --saturation <val>    Saturation (0.0..2.5, default: 1.0)\n\n"
        << "SuperCCD SR options:\n"
        << "      --sr <mode>           s, r, simple, type1, type2, easy (default), linear (or 0..6)\n"
        << "      --sr-mix <val>        SR mix m (0.0..1.0, default: 0.5)\n"
        << "      --sr-gamma <val>      SR gamma g (0.5..4.0, default: 2.2)\n"
        << "      --sr-pow <val>        SR power n (0.1..4.0, default: 1.0)\n\n"
        << "Presets & inspection:\n"
        << "      --preset <file.ini>   Load parameter preset before applying CLI overrides\n"
        << "      --save-preset <file>  Save effective parameters to an .ini preset file\n"
        << "      --info                Print camera/sensor/EXIF summary (skips export unless -o given)\n"
        << "      --exif-all            Print all EXIF tags (implies --info)\n"
        << "  -v, --verbose             Print timing and RAF diagnostics\n"
        << "  -h, --help                Show this help message\n";
}

struct CliConfig {
    std::vector<std::string> inputs;
    std::string output;
    std::string presetIn;
    std::string presetOut;
    s3s5proraw::OutputFormat format = s3s5proraw::OUT_TIFF_16;
    bool formatExplicit = false;
    int jpegQuality = 95;
    bool jpegProgressive = false;

    bool hasWB = false;          int wbMode = 0;
    bool hasTemp = false;        int wbTemp = 5500;
    bool hasWbTune = false;      float wbR = 1.0f, wbG = 1.0f, wbB = 1.0f;
    bool hasSpotWB = false;      int spotX = 0, spotY = 0;
    bool hasExposure = false;    float exposure = 0.0f;
    bool hasGamma = false;       float gamma = 2.2f;
    bool hasGammaLog = false;    bool gammaLog = false;
    bool hasContrast = false;    float contrast = 1.0f;
    bool hasBrightness = false;  float brightness = 0.0f;
    bool hasSaturation = false;  float saturation = 1.0f;
    bool hasRotate = false;      int rotate = 0;

    bool hasSR = false;          int srMode = s3s5proraw::SR_EASY;
    bool hasSRMix = false;       float srMix = 0.5f;
    bool hasSRGamma = false;     float srGamma = 2.2f;
    bool hasSRPow = false;       float srPow = 1.0f;

    bool hasCrop = false;        s3s5proraw::CropRect crop;
    bool infoOnly = false;
    bool exifAll = false;
    bool verbose = false;
};

static void ApplyOverrides(const CliConfig& cfg, s3s5proraw::RawParams& p) {
    if (cfg.hasWB)         p.whiteBalance = cfg.wbMode;
    if (cfg.hasTemp)       { p.wbTemp = cfg.wbTemp; p.whiteBalance = 12; }
    if (cfg.hasWbTune)     { p.wbFineTuneR = cfg.wbR; p.wbFineTuneG = cfg.wbG; p.wbFineTuneB = cfg.wbB; }
    if (cfg.hasExposure)   p.sensitize = cfg.exposure;
    if (cfg.hasGamma)      p.gamma = cfg.gamma;
    if (cfg.hasGammaLog)   p.gammaLog = cfg.gammaLog;
    if (cfg.hasContrast)   p.contrast = cfg.contrast;
    if (cfg.hasBrightness) p.brightness = cfg.brightness;
    if (cfg.hasSaturation) p.saturation = cfg.saturation;
    if (cfg.hasRotate)     p.rotate = cfg.rotate;
    if (cfg.hasSR)         p.typeSR = cfg.srMode;
    if (cfg.hasSRMix)      p.mixSR = cfg.srMix;
    if (cfg.hasSRGamma)    p.gammaSR = cfg.srGamma;
    if (cfg.hasSRPow)      p.gammaSR2 = cfg.srPow;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        PrintUsage(argv[0]);
        return 1;
    }

    CliConfig cfg;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto needVal = [&](const char* opt) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "Error: missing value for " << opt << "\n";
                std::exit(2);
            }
            return argv[++i];
        };

        if (arg == "-h" || arg == "--help") {
            PrintUsage(argv[0]);
            return 0;
        } else if (arg == "-o" || arg == "--output") {
            cfg.output = needVal(arg.c_str());
        } else if (arg == "-f" || arg == "--format") {
            const char* v = needVal(arg.c_str());
            if (!ParseOutputFormat(v, cfg.format)) {
                std::cerr << "Error: invalid format '" << v << "'\n";
                return 2;
            }
            cfg.formatExplicit = true;
        } else if (arg == "-q" || arg == "--quality") {
            const char* v = needVal(arg.c_str());
            if (!ParseInt(v, cfg.jpegQuality) || cfg.jpegQuality < 1 || cfg.jpegQuality > 100) {
                std::cerr << "Error: --quality must be 1..100\n";
                return 2;
            }
        } else if (arg == "--progressive") {
            cfg.jpegProgressive = true;
        } else if (arg == "--preset") {
            cfg.presetIn = needVal(arg.c_str());
        } else if (arg == "--save-preset") {
            cfg.presetOut = needVal(arg.c_str());
        } else if (arg == "--wb") {
            const char* v = needVal(arg.c_str());
            if (!ParseWBMode(v, cfg.wbMode)) {
                std::cerr << "Error: invalid --wb mode '" << v << "'\n";
                return 2;
            }
            cfg.hasWB = true;
        } else if (arg == "--temp") {
            const char* v = needVal(arg.c_str());
            if (!ParseInt(v, cfg.wbTemp) || cfg.wbTemp < 2000 || cfg.wbTemp > 12000) {
                std::cerr << "Error: --temp must be 2000..12000\n";
                return 2;
            }
            cfg.hasTemp = true;
        } else if (arg == "--wb-tune") {
            const char* v = needVal(arg.c_str());
            if (std::sscanf(v, "%f,%f,%f", &cfg.wbR, &cfg.wbG, &cfg.wbB) != 3) {
                std::cerr << "Error: --wb-tune expects R,G,B (e.g. 1.05,1.0,0.95)\n";
                return 2;
            }
            cfg.hasWbTune = true;
        } else if (arg == "--spot-wb") {
            const char* v = needVal(arg.c_str());
            if (std::sscanf(v, "%d,%d", &cfg.spotX, &cfg.spotY) != 2) {
                std::cerr << "Error: --spot-wb expects x,y\n";
                return 2;
            }
            cfg.hasSpotWB = true;
        } else if (arg == "-e" || arg == "--exposure") {
            const char* v = needVal(arg.c_str());
            if (!ParseFloat(v, cfg.exposure)) { std::cerr << "Error: invalid --exposure\n"; return 2; }
            cfg.hasExposure = true;
        } else if (arg == "-g" || arg == "--gamma") {
            const char* v = needVal(arg.c_str());
            if (!ParseFloat(v, cfg.gamma) || cfg.gamma <= 0.05f) { std::cerr << "Error: invalid --gamma\n"; return 2; }
            cfg.hasGamma = true;
        } else if (arg == "--gamma-log") {
            cfg.hasGammaLog = true;
            cfg.gammaLog = true;
        } else if (arg == "--contrast") {
            const char* v = needVal(arg.c_str());
            if (!ParseFloat(v, cfg.contrast)) { std::cerr << "Error: invalid --contrast\n"; return 2; }
            cfg.hasContrast = true;
        } else if (arg == "--brightness") {
            const char* v = needVal(arg.c_str());
            if (!ParseFloat(v, cfg.brightness)) { std::cerr << "Error: invalid --brightness\n"; return 2; }
            cfg.hasBrightness = true;
        } else if (arg == "--saturation") {
            const char* v = needVal(arg.c_str());
            if (!ParseFloat(v, cfg.saturation)) { std::cerr << "Error: invalid --saturation\n"; return 2; }
            cfg.hasSaturation = true;
        } else if (arg == "--rotate") {
            const char* v = needVal(arg.c_str());
            int deg = 0;
            if (!ParseInt(v, deg)) { std::cerr << "Error: invalid --rotate\n"; return 2; }
            if (deg == 0) cfg.rotate = 0;
            else if (deg == 90) cfg.rotate = 1;
            else if (deg == 270 || deg == -90) cfg.rotate = 2;
            else { std::cerr << "Error: --rotate must be 0, 90, 270, or -90\n"; return 2; }
            cfg.hasRotate = true;
        } else if (arg == "--sr") {
            const char* v = needVal(arg.c_str());
            if (!ParseSRMode(v, cfg.srMode)) { std::cerr << "Error: invalid --sr mode '" << v << "'\n"; return 2; }
            cfg.hasSR = true;
        } else if (arg == "--sr-mix") {
            const char* v = needVal(arg.c_str());
            if (!ParseFloat(v, cfg.srMix)) { std::cerr << "Error: invalid --sr-mix\n"; return 2; }
            cfg.hasSRMix = true;
        } else if (arg == "--sr-gamma") {
            const char* v = needVal(arg.c_str());
            if (!ParseFloat(v, cfg.srGamma) || cfg.srGamma <= 0.05f) { std::cerr << "Error: invalid --sr-gamma\n"; return 2; }
            cfg.hasSRGamma = true;
        } else if (arg == "--sr-pow") {
            const char* v = needVal(arg.c_str());
            if (!ParseFloat(v, cfg.srPow)) { std::cerr << "Error: invalid --sr-pow\n"; return 2; }
            cfg.hasSRPow = true;
        } else if (arg == "--crop") {
            const char* v = needVal(arg.c_str());
            if (std::sscanf(v, "%d,%d,%d,%d", &cfg.crop.x0, &cfg.crop.y0, &cfg.crop.x1, &cfg.crop.y1) != 4 ||
                !cfg.crop.Valid()) {
                std::cerr << "Error: --crop expects x0,y0,x1,y1 with x1>x0 and y1>y0\n";
                return 2;
            }
            cfg.hasCrop = true;
        } else if (arg == "--info") {
            cfg.infoOnly = true;
        } else if (arg == "--exif-all") {
            cfg.infoOnly = true;
            cfg.exifAll = true;
        } else if (arg == "-v" || arg == "--verbose") {
            cfg.verbose = true;
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "Error: unknown option '" << arg << "'\n";
            return 2;
        } else {
            cfg.inputs.push_back(arg);
        }
    }

    if (cfg.inputs.empty()) {
        std::cerr << "Error: no input .RAF file(s) specified.\n";
        return 2;
    }

    // Infer output format from single-file -o extension when -f is not explicitly passed
    if (!cfg.formatExplicit && cfg.inputs.size() == 1 && !cfg.output.empty()) {
        size_t dot = cfg.output.find_last_of('.');
        if (dot != std::string::npos) {
            std::string ext = ToLower(cfg.output.substr(dot));
            if (ext == ".jpg" || ext == ".jpeg")      cfg.format = s3s5proraw::OUT_JPEG;
            else if (ext == ".psd")                   cfg.format = s3s5proraw::OUT_PSD_16;
            else if (ext == ".tif" || ext == ".tiff") cfg.format = s3s5proraw::OUT_TIFF_16;
        }
    }

    const bool doExport = (!cfg.infoOnly || !cfg.output.empty());
    int failures = 0;

    for (size_t idx = 0; idx < cfg.inputs.size(); ++idx) {
        const std::string& inPath = cfg.inputs[idx];
        auto t0 = std::chrono::steady_clock::now();

        s3s5proraw::RawEngine eng;
        if (!cfg.presetIn.empty() && !eng.LoadPreset(cfg.presetIn)) {
            std::cerr << "Error: failed to load preset '" << cfg.presetIn << "'\n";
            return 2;
        }
        ApplyOverrides(cfg, eng.params);

        std::string err;
        if (!eng.LoadRawFile(inPath, &err)) {
            std::cerr << "Error [" << inPath << "]: " << err << "\n";
            failures++;
            continue;
        }

        if (cfg.hasSpotWB) {
            if (!eng.PickSpotWB(cfg.spotX, cfg.spotY)) {
                std::cerr << "Warning [" << inPath << "]: --spot-wb (" << cfg.spotX << "," << cfg.spotY
                          << ") out of bounds (" << eng.PreviewWidth() << "x" << eng.PreviewHeight() << ")\n";
            }
        }

        if (!cfg.presetOut.empty() && idx == 0) {
            if (!eng.SavePreset(cfg.presetOut)) {
                std::cerr << "Warning: failed to save preset '" << cfg.presetOut << "'\n";
            }
        }

        if (cfg.infoOnly || cfg.verbose) {
            std::cout << "File:   " << inPath << "\n"
                      << "Camera: " << eng.CameraName() << "\n"
                      << "Output: " << eng.PreviewWidth() << " x " << eng.PreviewHeight()
                      << " (raw stride " << eng.RawWidth() << " x " << eng.RawHeight() << ")\n"
                      << "SR:     " << (eng.HasSRData() ? "ACTIVE (S + R frames)" : "S only") << "\n";
            if (cfg.verbose && !eng.Diagnostics().empty()) {
                std::cout << eng.Diagnostics();
            }
            if (cfg.infoOnly) {
                std::string exifTxt = eng.Exif().BuildExifText(!cfg.exifAll);
                if (!exifTxt.empty()) std::cout << "\n" << exifTxt;
            }
        }

        if (doExport) {
            std::string outPath = (cfg.inputs.size() == 1 && !cfg.output.empty())
                                ? cfg.output
                                : DefaultOutputPath(inPath, cfg.output, cfg.format);
            const s3s5proraw::CropRect* cropPtr = cfg.hasCrop ? &cfg.crop : nullptr;
            if (!eng.ExportImage(outPath, cfg.format, cfg.jpegQuality, cfg.jpegProgressive, cropPtr)) {
                std::cerr << "Error [" << inPath << "]: failed to write '" << outPath << "'\n";
                failures++;
                continue;
            }
            auto t1 = std::chrono::steady_clock::now();
            double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            if (cfg.verbose || cfg.inputs.size() > 1) {
                std::cout << "Wrote " << outPath << " (" << static_cast<int>(ms + 0.5) << " ms)\n";
            }
        }
    }

    return failures == 0 ? 0 : 1;
}
