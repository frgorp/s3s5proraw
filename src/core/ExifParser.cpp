// ExifParser.cpp : Cross-platform EXIF / TIFF IFD & Fujifilm MakerNote parser
#include "ExifParser.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace s3s5proraw {

static const char* kDefaultDigestExif =
    "Model|DateTime|ExposureBiasValue|ExposureTime|FNumber|ExposureProgram|"
    "ISOSpeedRatings|MeteringMode|FocalLength|White Balance|Focus mode|"
    "Picture Mode|Flash Mode|Lens|EXR mode|D-RANGE VALUE|D-RANGE|D-RANGE Mode||";

static const char* kExposureProgramChars = " MPASshpl";

static const char* kOrientationNames[8] = {
    "1 top left ",     "2 top right ",  "3 bottom right ", "4 bottom left ",
    "5 left top ",     "6 right top ",  "7 right bottom",  "8 left bottom",
};

static const char* kResolutionUnits[3] = { "none", "inch", "cm" };

static std::string Fmt(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return std::string(buf);
}

static std::string ReadAsciiField(const uint8_t* tiff, size_t len, uint32_t cnt, uint32_t voff) {
    if (cnt == 0) return {};
    std::string s;
    if (cnt <= 4) {
        char tmp[5] = {};
        std::memcpy(tmp, &voff, cnt);
        s.assign(tmp, cnt);
    } else {
        if (static_cast<size_t>(voff) + cnt > len) return {};
        s.assign(reinterpret_cast<const char*>(tiff + voff), cnt);
    }
    while (!s.empty() && (s.back() == '\0' || s.back() == ' ')) s.pop_back();
    return s;
}

void ExifParser::Clear() {
    m_entries.clear();
    m_rawExif.clear();
    make.clear();
    model.clear();
    dateTime.clear();
    focalLength = 0.0f;
    isoSpeed = 0.0f;
    orientation = 1;
    isS5Pro = false;
    m_bigEndian = false;
}

uint16_t ExifParser::ReadU16(const uint8_t* p) const {
    return m_bigEndian
        ? static_cast<uint16_t>((p[0] << 8) | p[1])
        : static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t ExifParser::ReadU32(const uint8_t* p) const {
    if (m_bigEndian) {
        return (static_cast<uint32_t>(p[0]) << 24) |
               (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8)  |
                static_cast<uint32_t>(p[3]);
    }
    return  static_cast<uint32_t>(p[0])        |
           (static_cast<uint32_t>(p[1]) << 8)  |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

double ExifParser::ReadRational(const uint8_t* base, size_t len, uint32_t off, bool isSigned) const {
    if (static_cast<size_t>(off) + 8 > len) return 0.0;
    uint32_t num = ReadU32(base + off);
    uint32_t den = ReadU32(base + off + 4);
    if (den == 0) return 0.0;
    return isSigned
        ? static_cast<double>(static_cast<int32_t>(num)) / static_cast<double>(static_cast<int32_t>(den))
        : static_cast<double>(num) / static_cast<double>(den);
}

bool ExifParser::ParseFromFile(const std::string& path) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz <= 0) { std::fclose(fp); return false; }
    size_t readLen = static_cast<size_t>(std::min<long>(sz, 256L * 1024L));
    std::vector<uint8_t> buf(readLen);
    std::fread(buf.data(), 1, readLen, fp);
    std::fclose(fp);
    return ParseFromBuffer(buf.data(), buf.size());
}

bool ExifParser::ParseFromBuffer(const uint8_t* data, size_t size) {
    Clear();
    if (!data || size < 16) return false;

    const uint8_t* pExif = nullptr;
    for (size_t i = 0; i + 14 < size; ++i) {
        if (std::memcmp(data + i, "Exif\0\0", 6) == 0) {
            pExif = data + i;
            break;
        }
    }
    if (!pExif) return false;

    size_t remain = size - static_cast<size_t>(pExif - data);
    size_t keep = std::min<size_t>(remain, 65500);
    m_rawExif.assign(pExif, pExif + keep);

    const uint8_t* tiff = pExif + 6;
    size_t tiffLen = remain - 6;
    if (tiffLen < 8) return false;

    if (tiff[0] == 'I' && tiff[1] == 'I')      m_bigEndian = false;
    else if (tiff[0] == 'M' && tiff[1] == 'M') m_bigEndian = true;
    else return false;

    if (ReadU16(tiff + 2) != 0x002A) return false;
    uint32_t ifd0 = ReadU32(tiff + 4);
    ParseIFD(tiff, tiffLen, ifd0, false, nullptr);
    return !m_entries.empty();
}

void ExifParser::ParseIFD(const uint8_t* tiff, size_t len, uint32_t ifdOffset,
                          bool makerNote, const char* blockTitle) {
    if (static_cast<size_t>(ifdOffset) + 2 > len) return;
    if (blockTitle) {
        ExifEntry hdr;
        hdr.formatted = blockTitle;
        hdr.isMakerNote = makerNote;
        m_entries.push_back(std::move(hdr));
    }

    uint16_t count = ReadU16(tiff + ifdOffset);
    size_t pos = ifdOffset + 2;
    for (uint16_t i = 0; i < count; ++i) {
        if (pos + 12 > len) break;
        uint16_t tag  = ReadU16(tiff + pos);
        uint16_t type = ReadU16(tiff + pos + 2);
        uint32_t cnt  = ReadU32(tiff + pos + 4);
        uint32_t voff = ReadU32(tiff + pos + 8);
        pos += 12;

        if (!makerNote && tag == 0x8769) {
            ParseIFD(tiff, len, voff, false, "__sub info block__");
            continue;
        }
        if (!makerNote && tag == 0xA005) {
            ParseIFD(tiff, len, voff, false, "__Interoperability block__");
            continue;
        }
        if (!makerNote && tag == 0x927C) {
            if (static_cast<size_t>(voff) + 12 < len && std::memcmp(tiff + voff, "FUJIFILM", 8) == 0) {
                bool savedBE = m_bigEndian;
                m_bigEndian = false;
                uint32_t mnOff = ReadU32(tiff + voff + 8);
                ParseIFD(tiff + voff, len - voff, mnOff, true, "__Maker note block__");
                m_bigEndian = savedBE;
            }
            continue;
        }

        ExifEntry ent;
        ent.tag = tag;
        ent.type = type;
        ent.count = cnt;
        ent.valueOffset = voff;
        ent.isMakerNote = makerNote;
        ent.formatted = makerNote
            ? FormatFujiMakerTag(tag, type, cnt, voff, tiff, len, ent.numericVal)
            : FormatStandardTag(tag, type, cnt, voff, tiff, len, ent.numericVal);
        m_entries.push_back(std::move(ent));
    }
}

std::string ExifParser::FormatStandardTag(uint16_t tag, uint16_t type, uint32_t count,
                                          uint32_t voff, const uint8_t* tiff, size_t len,
                                          float& outNumeric) {
    uint32_t val = (type == 3 && m_bigEndian) ? (voff >> 16) : (type == 3 ? (voff & 0xFFFFu) : voff);
    outNumeric = static_cast<float>(val);

    switch (tag) {
    case 0x0100: return Fmt("ImageWidth:%u", val);
    case 0x0101: return Fmt("ImageLength:%u", val);
    case 0x0102: return Fmt("BitsPerSample:%u", val);
    case 0x0103: return Fmt("Compression:%s", val == 6 ? "JPEG" : "none");
    case 0x010E: return "ImageDescription:" + ReadAsciiField(tiff, len, count, voff);
    case 0x010F:
        make = ReadAsciiField(tiff, len, count, voff);
        return "Make:" + make;
    case 0x0110:
        model = ReadAsciiField(tiff, len, count, voff);
        if (model.find("S5Pro") != std::string::npos) isS5Pro = true;
        return "Model:" + model;
    case 0x0112:
        orientation = static_cast<int>(val);
        return Fmt("Orientation:%s", (val >= 1 && val <= 8) ? kOrientationNames[val - 1] : "unknown");
    case 0x011A: return Fmt("XResolution:%d", static_cast<int>(ReadRational(tiff, len, voff, false)));
    case 0x011B: return Fmt("YResolution:%d", static_cast<int>(ReadRational(tiff, len, voff, false)));
    case 0x0128: return Fmt("ResolutionUnit:%s", (val >= 1 && val <= 3) ? kResolutionUnits[val - 1] : "none");
    case 0x0131: return "Software:" + ReadAsciiField(tiff, len, count, voff);
    case 0x0132:
        dateTime = ReadAsciiField(tiff, len, count, voff);
        return "DateTime:" + dateTime;
    case 0x0201: return Fmt("JpegInterchangeFormat:%x", val);
    case 0x0202: return Fmt("JpegInterchangeFormatLength:%x", val);
    case 0x0213: return Fmt("YCbCrPositioning:%u", val);
    case 0x8298: return "Copyright:" + ReadAsciiField(tiff, len, count, voff);
    case 0x829A: {
        double t = ReadRational(tiff, len, voff, false);
        outNumeric = static_cast<float>(t);
        if (t > 0.0 && t < 1.0)
            return Fmt("ExposureTime:1/%dsec", static_cast<int>(1.0 / t + 0.5));
        return Fmt("ExposureTime:%.2fsec", t);
    }
    case 0x829D: {
        double f = ReadRational(tiff, len, voff, false);
        outNumeric = static_cast<float>(f);
        return Fmt("FNumber:F%.1f", f);
    }
    case 0x8822: return Fmt("ExposureProgram:%c", val < 9 ? kExposureProgramChars[val] : ' ');
    case 0x8827:
        isoSpeed = static_cast<float>(val);
        outNumeric = isoSpeed;
        return Fmt("ISOSpeedRatings:%u", val);
    case 0x9000: return "ExifVersion:" + ReadAsciiField(tiff, len, count, voff);
    case 0x9003: return "DateTimeOriginal:" + ReadAsciiField(tiff, len, count, voff);
    case 0x9004: return "DateTimeDigitized:" + ReadAsciiField(tiff, len, count, voff);
    case 0x9201: {
        double tv = ReadRational(tiff, len, voff, true);
        double sec = std::pow(2.0, -tv);
        if (sec < 1.0 && sec > 0.0) return Fmt("ShutterSpeedValue:1/%.0fsec", 1.0 / sec);
        return Fmt("ShutterSpeedValue:%.2fsec", sec);
    }
    case 0x9202: return Fmt("ApertureValue:F%.1f", std::pow(2.0, ReadRational(tiff, len, voff, false) * 0.5));
    case 0x9203: return Fmt("BrightnessValue:%.1f", ReadRational(tiff, len, voff, true));
    case 0x9204: return Fmt("ExposureBiasValue:%+.1f", ReadRational(tiff, len, voff, true));
    case 0x9205: return Fmt("MaxApertureValue:F%.1f", std::pow(2.0, ReadRational(tiff, len, voff, false) * 0.5));
    case 0x9206: return Fmt("SubjectDistance:%.1f", ReadRational(tiff, len, voff, false));
    case 0x9207: {
        static const char* kMetering[] = { "Unknown", "Average", "Center", "Spot", "Multi spot", "Multi segment", "Part" };
        return Fmt("MeteringMode:%s", val < 7 ? kMetering[val] : "Other");
    }
    case 0x920A: {
        double fl = ReadRational(tiff, len, voff, false);
        focalLength = static_cast<float>(fl);
        outNumeric = focalLength;
        return Fmt("FocalLength:%.2fmm", fl);
    }
    case 0xA001: return Fmt("ColorSpace:%s", val == 1 ? "sRGB" : "Uncalibrated");
    case 0xA002: return Fmt("ExifImageWidth:%u", val);
    case 0xA003: return Fmt("ExifImageHeight:%u", val);
    case 0xA402: {
        static const char* kExpMode[] = { "Auto exposure", "Manual exposure", "Auto bracket" };
        return Fmt("ExposureMode:%s", val < 3 ? kExpMode[val] : "Unknown");
    }
    case 0xA405: return Fmt("FocalLength in 135:%umm", val);
    case 0xA406: {
        static const char* kScene[] = { "Standard", "Landscape", "Portrait", "Night scene" };
        return Fmt("SceneCaptureType:%s", val < 4 ? kScene[val] : "Unknown");
    }
    default:
        return Fmt("Unknown(%04x %04x %08x %08x)", tag, type, count, voff);
    }
}

std::string ExifParser::FormatFujiMakerTag(uint16_t tag, uint16_t type, uint32_t count,
                                           uint32_t voff, const uint8_t* tiff, size_t len,
                                           float& outNumeric) {
    uint32_t val = (type == 3) ? (voff & 0xFFFFu) : voff;
    outNumeric = static_cast<float>(val);

    switch (tag) {
    case 0x0010: return "InternalSerialNumber:" + ReadAsciiField(tiff, len, count, voff);
    case 0x1000: return "Quality:" + ReadAsciiField(tiff, len, count, voff);
    case 0x1001: {
        const char* s = "Normal";
        if      (val == 1)      s = "Soft";
        else if (val == 2)      s = "Soft2";
        else if (val == 3)      s = "Normal";
        else if (val == 4)      s = "Hard";
        else if (val == 5)      s = "Hard2";
        else if (val == 0x82)   s = "Mediam Soft";
        else if (val == 0x84)   s = "Mediam Hard";
        else if (val == 0x8000) s = "FILM-SIM";
        return std::string("Sharpness:") + s;
    }
    case 0x1002: {
        const char* s = "unknown";
        switch (val) {
            case 0x0000: s = "Auto"; break;
            case 0x0100: s = "Daylight"; break;
            case 0x0200: s = "Shade"; break;
            case 0x0300: s = "'Daylight' fluorescent"; break;
            case 0x0301: s = "'Daylight White' fluorescent"; break;
            case 0x0302: s = "'Cool White' fluorescent"; break;
            case 0x0303: s = "'Warm White' fluorescent"; break;
            case 0x0304: s = "'Living Room Warm White' fluorescent"; break;
            case 0x0400: s = "incandescent"; break;
            case 0x0500: s = "flash"; break;
            case 0x0F00: case 0x0F01: case 0x0F02: case 0x0F03: case 0x0F04:
                return Fmt("White Balance:custom%u", val - 0x0EFF);
            case 0x0FF0: s = "color temp"; break;
            case 0x4080: s = "gray point"; break;
        }
        return std::string("White Balance:") + s;
    }
    case 0x1003: {
        const char* s = "unknown";
        if      (val == 0x0000) s = "normal";
        else if (val == 0x0080) s = "medium high";
        else if (val == 0x0100) s = "high";
        else if (val == 0x0180) s = "medium low";
        else if (val == 0x0200) s = "low";
        else if (val == 0x0300) s = "black & white";
        else if (val == 0x8000) s = "FILM-SIM";
        return std::string("Color:") + s;
    }
    case 0x1004: {
        const char* s = "unknown";
        if      (val == 0x0000) s = "normal";
        else if (val == 0x0080) s = "medium high";
        else if (val == 0x0100) s = "high";
        else if (val == 0x0180) s = "medium low";
        else if (val == 0x0200) s = "low";
        else if (val == 0x8000) s = "FILM-SIM";
        return std::string("Tone:") + s;
    }
    case 0x1005: return Fmt("Color temperature:%u", val);
    case 0x100A: return Fmt("Fine tune White Balance:%d", static_cast<int32_t>(voff));
    case 0x100B: return Fmt("Noise reduction:%s", val == 0x40 ? "ORG" : (val == 0x80 ? "STD" : "HIGH"));
    case 0x1010: {
        static const char* kFlash[] = { "auto", "force on", "disable", "red eye" };
        return Fmt("Flash Mode:%s", val < 4 ? kFlash[val] : "unknown");
    }
    case 0x1011: return Fmt("Flash Strength:%.2f", ReadRational(tiff, len, voff, true));
    case 0x1020: return Fmt("Macro:%s", val ? "On" : "Off");
    case 0x1021: return Fmt("Focus mode:%s", val ? "manual" : "auto");
    case 0x1030: return Fmt("SlowSync:%s", val ? "On" : "Off");
    case 0x1031: return Fmt("Picture Mode:%u", val);
    case 0x1034: return Fmt("EXR mode:%s", val == 0 ? "Auto" : "Manual");
    case 0x1100: return Fmt("ContTake/Bracket:%u", val);
    case 0x1101: return Fmt("ContTakeNo.:%u", val);
    case 0x1210: return Fmt("FinePixColor:%s", val == 0x10 ? "CHROME" : "STD");
    case 0x1300: return Fmt("Blur warning:%s", val ? "Yes" : "No");
    case 0x1301: return Fmt("Focus warning:%s", val ? "Yes" : "No");
    case 0x1302: return Fmt("AE warning:%s", val ? "Yes" : "No");
    case 0x1400: return Fmt("D-RANGE:%s", val == 3 ? "WIDE" : "STANDARD");
    case 0x1401: {
        const char* s = "Standard";
        switch (val) {
            case 0x0100: s = "F1:Studio Portrait/PRONEGA"; break;
            case 0x0110: s = "F1a:Professional Portrait"; break;
            case 0x0120: s = "F1b:Professional Portrait/ASTIA"; break;
            case 0x0130: s = "F1c:Professional Portrait/PORTRAIT"; break;
            case 0x0200: s = "F2:FUJICHROME/Velvia"; break;
            case 0x0300: s = "F3:Studio Portrait Ex"; break;
        }
        return std::string("FilmMode:") + s;
    }
    case 0x1402: {
        const char* s = "AUTO";
        if (val == 0x0001) s = "MANUAL";
        else if (val == 0x0100) s = "WIDE1(230%)";
        else if (val == 0x0200) s = "WIDE2(400%)";
        return std::string("D-RANGE Mode:") + s;
    }
    case 0x1403:
    case 0x140B: return Fmt("D-RANGE VALUE:%u", val);
    default:     return Fmt("Unknown(%04x %04x %08x %08x)", tag, type, count, voff);
    }
}

const ExifEntry* ExifParser::FindTag(uint16_t tag, bool makerNote) const {
    for (const auto& e : m_entries) {
        if (e.tag == tag && e.isMakerNote == makerNote) return &e;
    }
    return nullptr;
}

float ExifParser::GetTagFloat(uint16_t tag, float defaultVal, bool makerNote) const {
    const ExifEntry* e = FindTag(tag, makerNote);
    return e ? e->numericVal : defaultVal;
}

std::string ExifParser::BuildExifText(bool digestOnly, const std::string& customDigestFilter) const {
    const std::string& filter = customDigestFilter.empty() ? std::string(kDefaultDigestExif) : customDigestFilter;
    std::string out;
    for (const auto& e : m_entries) {
        if (e.formatted.empty()) continue;
        if (digestOnly) {
            size_t colon = e.formatted.find(':');
            if (colon == std::string::npos || colon == 0) continue;
            std::string key = e.formatted.substr(0, colon) + "|";
            if (filter.find(key) == std::string::npos) continue;
        }
        out += e.formatted;
        out += "\n";
    }
    return out;
}

} // namespace s3s5proraw
