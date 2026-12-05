// RawEngine.cpp : Cross-platform Fujifilm SuperCCD / EXR / Bayer RAW engine & writers
#include "RawEngine.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <thread>

extern "C" {
#include <jpeglib.h>
}

namespace s3s5proraw {

const char* const kSRFormulaLabels[7] = {
    "S only:V=Vs",
    "R only:V=Vr",
    "simple:V=(1-m)*Vs+m*Vr^(1/g)",
    "type 1:V=(1-2m*L^n)*Vs+(8m*L^n)Vr^(1/g)",
    "type 2:V=(1-m)*Vs+Vr^(1/g)*n",
    "easy:(modified type 1)",
    "linear:V=(Vs<m)?Vs:Vr*16*n",
};

const char* const kWhiteBalanceLabels[13] = {
    "0: As Shot",
    "1: Daylight",
    "2: Shade",
    "3: 'Daylight' Fluorescent",
    "4: 'Warm White' Fluorescent",
    "5: 'Cool White' Fluorescent",
    "6: Incandescent",
    "7: Auto",
    "8: Custom 1",
    "9: Custom 2",
    "a: Average",
    "b: Spot",
    "c: Color Temperature",
};

const char* const kCropAspectLabels[8] = {
    "Free", "4:3", "3:2", "16:9", "16:10", "1:1", "14:10", "10:8",
};

#pragma pack(push, 1)
struct RafHeader {
    char     magic[16];          // 0x00: "FUJIFILMCCD-RAW "
    char     formatVer[4];       // 0x10: "0201"
    char     cameraId[8];        // 0x14
    char     cameraName[32];     // 0x1C: model string
    char     dirVer[4];          // 0x3C
    char     reserved[20];       // 0x40
    uint32_t jpegOffset;         // 0x54 (BE)
    uint32_t jpegLength;         // 0x58 (BE)
    uint32_t cfaHeaderOffset;    // 0x5C (BE)
    uint32_t cfaHeaderLength;    // 0x60 (BE)
    uint32_t cfaOffset;          // 0x64 (BE)
    uint32_t cfaLength;          // 0x68 (BE)
};
#pragma pack(pop)

static inline uint16_t Swap16(uint16_t v) {
    return static_cast<uint16_t>((v << 8) | (v >> 8));
}

static inline uint32_t Swap32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8)  | ((v & 0xFF000000u) >> 24);
}

static inline uint16_t ReadU16LE(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

static inline uint16_t ReadU16BE(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

static inline uint32_t ReadU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

static inline uint32_t ReadU32BE(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

static inline float Clamp01(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static inline int ClampU16F(float v) {
    return v <= 0.0f ? 0 : (v >= 65535.0f ? 65535 : static_cast<int>(v));
}

static inline int ClampU8I(int v) {
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static inline int ClampU16I(int v) {
    return v < 0 ? 0 : (v > 65535 ? 65535 : v);
}

static inline int ChooseThreadCount(size_t workItems, int maxRows) {
    if (workItems < 200000 || maxRows < 64) return 1;
    unsigned hw = std::thread::hardware_concurrency();
    int n = hw ? static_cast<int>(hw) : 4;
    return std::clamp(n, 1, std::min(8, maxRows / 32));
}

template <typename Fn>
static void RunParallelRows(int totalRows, size_t workItems, Fn&& fn) {
    int nThreads = ChooseThreadCount(workItems, totalRows);
    if (nThreads <= 1) {
        fn(0, 0, totalRows);
        return;
    }
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(nThreads - 1));
    int rowsPer = (totalRows + nThreads - 1) / nThreads;
    for (int t = 0; t < nThreads - 1; ++t) {
        int y0 = t * rowsPer;
        int y1 = std::min(totalRows, y0 + rowsPer);
        if (y0 >= y1) break;
        workers.emplace_back([&, t, y0, y1]() { fn(t, y0, y1); });
    }
    int lastStart = (nThreads - 1) * rowsPer;
    if (lastStart < totalRows) {
        fn(nThreads - 1, lastStart, totalRows);
    }
    for (auto& w : workers) w.join();
}

static uint64_t HashToneCurve(const uint16_t curve[256]) {
    uint64_t h = 14695981039346656037ULL;
    for (int i = 0; i < 256; ++i) {
        h ^= curve[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static std::map<std::string, std::string> ReadIniFile(const std::string& path) {
    std::map<std::string, std::string> kv;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '[' || line[0] == ';' || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq != std::string::npos) {
            kv[line.substr(0, eq)] = line.substr(eq + 1);
        }
    }
    return kv;
}

RawEngine::RawEngine() {
    for (int i = 0; i < 12; ++i) {
        m_rafWB[i][0] = m_rafWB[i][1] = m_rafWB[i][2] = 1.0f;
        m_hasRafWB[i] = false;
    }
    ResetParameters();
}

void RawEngine::ResetParameters() {
    params = RawParams{};
    for (int i = 0; i < 256; ++i) {
        freeToneCurve[i] = static_cast<uint16_t>(i * 257);
    }
    m_powValid = false;
}

void RawEngine::Notify(const char* stage, int pct) {
    if (m_progressCb) m_progressCb(stage, pct);
}

// Camera profiles & optical-black margins for Fujifilm FinePix SuperCCD / Bayer sensors
void RawEngine::DetectCameraModel(const char* pszModel, uint32_t cfaLen) {
    struct CamSpec {
        const char* name;
        CameraModel model;
        SensorType  sensor;
        float       cropFactor;
        int         width;        // Full sensor stride width (includes left+right margins)
        int         fixedHeight;  // Full sensor height (includes top+bottom margins), 0 => derive
        uint16_t    maxVal;       // 0x4000 (14-bit) or 0x1000 (12-bit)
        uint16_t    blackLvl;
        int         leftSkip, rightSkip, topSkip, bottomSkip;
        bool        forceInterleaved;
        bool        srFrameSeq;
        bool        srRowInterleaved;
    };

    static const CamSpec kCameras[] = {
        // S7000, E550, F810 (0x800 = 2048, no extra margins)
        { "FinePix S7000",   CAM_S7000,   SENSOR_SUPERCCD_HR,  4.5000f,   2048,    0, 0x4000,  64,  0,  0,  0,  0, false, false, false },
        { "FinePix E550",    CAM_E550,    SENSOR_SUPERCCD_HR,  4.5000f,   2048,    0, 0x4000,  64,  0,  0,  0,  0, false, false, false },
        { "FinePix F810",    CAM_F810,    SENSOR_SUPERCCD_HR,  4.5000f,   2048,    0, 0x4000,  64,  0,  0,  0,  0, false, false, false },
        // S6000 / S6500 (0x840 = 2112, left=32 right=32)
        { "FinePix S6000",   CAM_S6000,   SENSOR_SUPERCCD_HR,  4.5000f,   2112,    0, 0x4000,  64, 32, 32,  0,  0, false, false, false },
        { "FinePix S6500",   CAM_S6500,   SENSOR_SUPERCCD_HR,  4.5000f,   2112,    0, 0x4000,  64, 32, 32,  0,  0, false, false, false },
        // S9000 / S9100 / S9500 / S9600 / E900 / IS-1 (0x9d0 = 2512, left=32 right=32)
        { "FinePix S9000",   CAM_S9000,   SENSOR_SUPERCCD_HR,  4.5000f,   2512,    0, 0x4000,  64, 32, 32,  0,  0, false, false, false },
        { "FinePix S9100",   CAM_S9100,   SENSOR_SUPERCCD_HR,  4.5000f,   2512,    0, 0x4000,  64, 32, 32,  0,  0, false, false, false },
        { "FinePix S9500",   CAM_S9500,   SENSOR_SUPERCCD_HR,  4.5000f,   2512,    0, 0x4000,  64, 32, 32,  0,  0, false, false, false },
        { "FinePix S9600",   CAM_S9600,   SENSOR_SUPERCCD_HR,  4.5000f,   2512,    0, 0x4000,  64, 32, 32,  0,  0, false, false, false },
        { "FinePix E900",    CAM_E900,    SENSOR_SUPERCCD_HR,  4.5000f,   2512,    0, 0x4000,  64, 32, 32,  0,  0, false, false, false },
        { "IS-1",            CAM_IS1,     SENSOR_SUPERCCD_HR,  4.5000f,   2512,    0, 0x4000,  64, 32, 32,  0,  0, false, false, false },
        // S5200 / S5600 (0x770 = 1904, left=30 right=30)
        { "FinePix S5200",   CAM_S5200,   SENSOR_SUPERCCD_HR,  6.0000f,   1904,    0, 0x4000,  64, 30, 30,  0,  0, false, false, false },
        { "FinePix S5600",   CAM_S5600,   SENSOR_SUPERCCD_HR,  6.0000f,   1904,    0, 0x4000,  64, 30, 30,  0,  0, false, false, false },
        // S5000 (0x5c0 = 1472, left=24 right=24 top=2 bottom=2)
        { "FinePix S5000",   CAM_S5000,   SENSOR_SUPERCCD_HR,  6.5000f,   1472,    0, 0x4000,  64, 24, 24,  2,  2, false, false, false },
        // S5100 / S5500 (0x900 = 2304, Bayer, left=1 right=1 top=6)
        { "FinePix S5100",   CAM_S5100,   SENSOR_BAYER,        6.4912f,   2304,    0, 0x4000,  64,  1,  1,  6,  0, false, false, false },
        { "FinePix S5500",   CAM_S5500,   SENSOR_BAYER,        6.4912f,   2304,    0, 0x4000,  64,  1,  1,  6,  0, false, false, false },
        // F700 / F710 / S20Pro (SuperCCD SR, 0x5c0 x 0x43c = 1472 x 1084, left=16 right=16, row-interleaved SR!)
        { "FinePix F700",    CAM_F700,    SENSOR_SUPERCCD_SR,  4.5000f,   1472, 1084, 0x4000,  64, 16, 16,  0,  0, false, false, true  },
        { "FinePix F710",    CAM_F710,    SENSOR_SUPERCCD_SR,  4.5000f,   1472, 1084, 0x4000,  64, 16, 16,  0,  0, false, false, true  },
        { "FinePix S20Pro",  CAM_S20PRO,  SENSOR_SUPERCCD_SR,  4.5000f,   1472, 1084, 0x4000,  64, 16, 16,  0,  0, false, false, true  },
        // S2Pro (SuperCCD HR, 0x890 x 0x5c0 = 2192 x 1472, 12-bit, left=24 right=24 top=16 bottom=16, interleaved)
        { "FinePixS2Pro",    CAM_S2PRO,   SENSOR_SUPERCCD_HR,  1.5000f,   2192, 1472, 0x1000,  64, 24, 24, 16, 16, true,  false, false },
        // S3Pro / S5Pro (SuperCCD SR, 0x880 x 0x5a4 = 2176 x 1444, left=16 right=18 top=2 bottom=2, frame-seq interleaved!)
        { "FinePix S3Pro",   CAM_S3PRO,   SENSOR_SUPERCCD_SR,  1.5000f,   2176, 1444, 0x4000,  64, 16, 18,  2,  2, true,  true,  false },
        { "FinePix S5Pro",   CAM_S5PRO,   SENSOR_SUPERCCD_SR,  1.5000f,   2176, 1444, 0x4000, 220, 16, 18,  2,  2, true,  true,  false },
        { "S5Pro",           CAM_S5PRO,   SENSOR_SUPERCCD_SR,  1.5000f,   2176, 1444, 0x4000, 220, 16, 18,  2,  2, true,  true,  false },
        { "S5 Pro",          CAM_S5PRO,   SENSOR_SUPERCCD_SR,  1.5000f,   2176, 1444, 0x4000, 220, 16, 18,  2,  2, true,  true,  false },
        { "S3Pro",           CAM_S3PRO,   SENSOR_SUPERCCD_SR,  1.5000f,   2176, 1444, 0x4000,  64, 16, 18,  2,  2, true,  true,  false },
        // S100FS (SuperCCD HR, 0xaf0 = 2800, left=32 right=32)
        { "FinePix S100FS",  CAM_S100FS,  SENSOR_SUPERCCD_HR,  3.940887f, 2800,    0, 0x4000,  64, 32, 32,  0,  0, false, false, false },
        // S200EXR (SuperCCD EXR, 0xb40 = 2880, left=30 right=30 top=1 bottom=1)
        { "FinePix S200EXR", CAM_S200EXR, SENSOR_SUPERCCD_EXR, 4.295775f, 2880,    0, 0x4000, 256, 30, 30,  1,  1, false, false, false },
    };

    m_cameraModel      = CAM_UNKNOWN;
    m_sensorType       = SENSOR_SUPERCCD_HR;
    m_cameraName       = pszModel ? pszModel : "Unknown";
    while (!m_cameraName.empty() && m_cameraName.back() == ' ') m_cameraName.pop_back();
    m_rawWidth = m_rawHeight = 0;
    m_leftMargin = m_rightMargin = m_topMargin = m_bottomMargin = 0;
    m_interleaved = false;
    m_srFrameSeq = false;
    m_srRowInterleaved = false;
    m_sensorMaxVal = 0x4000;
    m_defaultBlack = 64;

    for (const auto& c : kCameras) {
        if (pszModel && std::strstr(pszModel, c.name) != nullptr) {
            m_cameraModel      = c.model;
            m_sensorType       = c.sensor;
            m_cropFactor       = c.cropFactor;
            m_rawWidth         = c.width;
            m_sensorMaxVal     = c.maxVal;
            m_defaultBlack     = c.blackLvl;
            m_leftMargin       = c.leftSkip;
            m_rightMargin      = c.rightSkip;
            m_topMargin        = c.topSkip;
            m_bottomMargin     = c.bottomSkip;
            m_interleaved      = c.forceInterleaved;
            m_srFrameSeq       = c.srFrameSeq;
            m_srRowInterleaved = c.srRowInterleaved;
            if (c.fixedHeight > 0) {
                m_rawHeight = c.fixedHeight;
            } else if (c.sensor == SENSOR_BAYER) {
                m_rawHeight = static_cast<int>(cfaLen / (static_cast<uint32_t>(c.width) * 2u));
            } else if (c.srRowInterleaved) {
                m_rawHeight = static_cast<int>(cfaLen / (static_cast<uint32_t>(c.width) * 8u));
            } else {
                m_rawHeight = static_cast<int>(cfaLen / (static_cast<uint32_t>(c.width) * 4u));
            }
            return;
        }
    }
}

// RAF CFA metadata parser
void RawEngine::ParseRafMetadata(const uint8_t* meta, size_t metaLen) {
    m_tag0100W = m_tag0100H = 0;
    for (int i = 0; i < 12; ++i) {
        m_rafWB[i][0] = m_rafWB[i][1] = m_rafWB[i][2] = 1.0f;
        m_hasRafWB[i] = false;
    }
    if (!meta || metaLen < 4) return;

    uint32_t count = ReadU32BE(meta);
    size_t pos = 4;
    for (uint32_t i = 0; i < count && pos + 4 <= metaLen; ++i) {
        uint16_t tag = ReadU16BE(meta + pos);
        uint16_t len = ReadU16BE(meta + pos + 2);
        pos += 4;
        if (pos + len > metaLen) break;

        if (tag == 0x0100 && len >= 4) {
            m_tag0100H = ReadU16BE(meta + pos);
            m_tag0100W = ReadU16BE(meta + pos + 2);
            // Interleaved layout when tag0100W == 2 * m_rawWidth
            if (m_rawWidth > 0 && m_tag0100W == m_rawWidth * 2) {
                m_interleaved = true;
            }
        } else if (tag == 0x0130 && len >= 1) {
            // Fuji layout tag: 0x00 = standard Bayer/X-Trans, non-zero (e.g. 0x0C) = SuperCCD
            if (m_cameraModel == CAM_UNKNOWN && meta[pos] == 0) {
                m_sensorType = SENSOR_BAYER;
            }
        } else if (tag >= 0x2000 && tag <= 0x2FF0 && len >= 8) {
            // RAF WB table word layout:
            //   word[0] = G1, word[1] = R, word[2] = G2, word[3] = B  (big-endian)
            //   Gains relative to G: R_gain = R / G, G_gain = 1.0, B_gain = B / G
            uint16_t g1 = ReadU16BE(meta + pos + 0);
            uint16_t r  = ReadU16BE(meta + pos + 2);
            uint16_t g2 = ReadU16BE(meta + pos + 4);
            uint16_t b  = ReadU16BE(meta + pos + 6);
            float gAvg = (g2 > 0) ? 0.5f * (static_cast<float>(g1) + static_cast<float>(g2))
                                  : static_cast<float>(g1);
            if (gAvg > 1.0f && r > 1 && b > 1) {
                int slot = -1;
                if      (tag == 0x2FF0) slot = 0; // As shot ("adopted")
                else if (tag == 0x2100) slot = 1; // Daylight
                else if (tag == 0x2200) slot = 2; // Shade
                else if (tag == 0x2300) slot = 3; // Daylight Fluorescent
                else if (tag == 0x2301) slot = 4; // Warm White Fluorescent
                else if (tag == 0x2302) slot = 5; // Cool White Fluorescent
                else if (tag == 0x2400) slot = 6; // Incandescent
                else if (tag == 0x2000) slot = 7; // Auto
                if (slot >= 0) {
                    m_rafWB[slot][0] = std::clamp(static_cast<float>(r) / gAvg, 0.3f, 4.5f);
                    m_rafWB[slot][1] = 1.0f;
                    m_rafWB[slot][2] = std::clamp(static_cast<float>(b) / gAvg, 0.3f, 4.5f);
                    m_hasRafWB[slot] = true;
                }
            }
        }
        pos += len;
    }
    // Fallback: if tag 0x2FF0 wasn't present, use Daylight (slot 1) or Auto (slot 7) for slot 0
    if (!m_hasRafWB[0]) {
        int src = m_hasRafWB[7] ? 7 : (m_hasRafWB[1] ? 1 : -1);
        if (src >= 0) {
            m_rafWB[0][0] = m_rafWB[src][0];
            m_rafWB[0][1] = m_rafWB[src][1];
            m_rafWB[0][2] = m_rafWB[src][2];
            m_hasRafWB[0] = true;
        }
    }
}

// Parse optional TIFF CFA container header inside cfaOffset (used by newer Fuji RAFs)
bool RawEngine::ParseTiffCfaHeader(const uint8_t* cfa, size_t cfaLen,
                                   uint32_t& outDataOff, uint32_t& outDataLen,
                                   int& outW, int& outH, int& outBps, int& outBlack) {
    if (cfaLen < 16) return false;
    bool be = false;
    if (cfa[0] == 'I' && cfa[1] == 'I' && cfa[2] == 42 && cfa[3] == 0) be = false;
    else if (cfa[0] == 'M' && cfa[1] == 'M' && cfa[2] == 0 && cfa[3] == 42) be = true;
    else return false;

    auto r16 = [&](size_t o) { return be ? ReadU16BE(cfa + o) : ReadU16LE(cfa + o); };
    auto r32 = [&](size_t o) { return be ? ReadU32BE(cfa + o) : ReadU32LE(cfa + o); };

    outDataOff = 0;
    outDataLen = 0;
    outW = outH = 0;
    outBps = 14;
    outBlack = 0;

    auto parseIfd = [&](uint32_t off, auto& self) -> void {
        if (static_cast<size_t>(off) + 2 > cfaLen) return;
        uint16_t cnt = r16(off);
        size_t p = off + 2;
        for (uint16_t i = 0; i < cnt && p + 12 <= cfaLen; ++i, p += 12) {
            uint16_t tag  = r16(p);
            uint16_t type = r16(p + 2);
            uint32_t n    = r32(p + 4);
            uint32_t v    = r32(p + 8);
            uint32_t v16  = (type == 3 && be) ? (v >> 16) : (type == 3 ? (v & 0xFFFFu) : v);

            if (tag == 0xF000) {
                self(v, self); // Fuji RAW SubIFD
            } else if (tag == 0xF001 || tag == 0x0100) {
                outW = static_cast<int>(v16);
            } else if (tag == 0xF002 || tag == 0x0101) {
                outH = static_cast<int>(v16);
            } else if (tag == 0xF003 || tag == 0x0102) {
                outBps = static_cast<int>(v16);
            } else if (tag == 0xF007 || tag == 0x0111) {
                outDataOff = v;
            } else if (tag == 0xF008 || tag == 0x0117) {
                outDataLen = v;
            } else if (tag == 0xF00A && n >= 1 && static_cast<size_t>(v) + 4 <= cfaLen) {
                outBlack = static_cast<int>(r32(v));
            } else if (tag == 0xF00E && n >= 3 && static_cast<size_t>(v) + 12 <= cfaLen) {
                uint32_t g = r32(v + 0);
                uint32_t r = r32(v + 4);
                uint32_t b = r32(v + 8);
                if (g > 0 && r > 0 && b > 0 && !m_hasRafWB[0]) {
                    m_rafWB[0][0] = std::clamp(static_cast<float>(r) / static_cast<float>(g), 0.3f, 4.5f);
                    m_rafWB[0][1] = 1.0f;
                    m_rafWB[0][2] = std::clamp(static_cast<float>(b) / static_cast<float>(g), 0.3f, 4.5f);
                    m_hasRafWB[0] = true;
                }
            }
        }
    };

    uint32_t ifd0 = r32(4);
    parseIfd(ifd0, parseIfd);
    return (outDataOff > 0 && outDataOff < cfaLen && outW > 0 && outH > 0);
}

bool RawEngine::LoadRawFile(const std::string& path, std::string* errOut) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        if (errOut) *errOut = "Cannot open file: " + path;
        return false;
    }
    std::fseek(fp, 0, SEEK_END);
    long fileSize = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (fileSize < static_cast<long>(sizeof(RafHeader))) {
        std::fclose(fp);
        if (errOut) *errOut = "File too small to be a Fujifilm RAF.";
        return false;
    }

    Notify("Loading", 5);
    std::vector<uint8_t> buf(static_cast<size_t>(fileSize));
    std::fread(buf.data(), 1, buf.size(), fp);
    std::fclose(fp);

    if (std::memcmp(buf.data(), "RAW FILE COMPRESSOR", 19) == 0) {
        if (errOut) *errOut = "BZ2-compressed RAF archives require libbz2 support.";
        return false;
    }
    if (std::memcmp(buf.data(), "FUJIFILMCCD-RAW", 15) != 0) {
        if (errOut) *errOut = "Not a FUJIFILMCCD-RAW (.RAF) file.";
        return false;
    }

    const auto* hdr = reinterpret_cast<const RafHeader*>(buf.data());
    uint32_t jpegOff = Swap32(hdr->jpegOffset);
    uint32_t jpegLen = Swap32(hdr->jpegLength);
    uint32_t metaOff = Swap32(hdr->cfaHeaderOffset);
    uint32_t metaLen = Swap32(hdr->cfaHeaderLength);
    uint32_t cfaOff  = Swap32(hdr->cfaOffset);
    uint32_t cfaLen  = Swap32(hdr->cfaLength);

    // Optional second CFA directory entry at RAF header 0x80/0x84 (used by S5Pro/S3Pro for R-frame!)
    uint32_t cfa2Off = (buf.size() >= 0x88) ? ReadU32BE(buf.data() + 0x80) : 0;
    uint32_t cfa2Len = (buf.size() >= 0x88) ? ReadU32BE(buf.data() + 0x84) : 0;

    if (static_cast<size_t>(cfaOff) >= buf.size()) {
        if (errOut) *errOut = "Invalid CFA offset in RAF header.";
        return false;
    }
    const size_t availFromCfa = buf.size() - static_cast<size_t>(cfaOff);
    if (cfaLen == 0 || static_cast<size_t>(cfaLen) > availFromCfa) {
        cfaLen = static_cast<uint32_t>(availFromCfa);
    }

    char modelBuf[33] = {};
    std::memcpy(modelBuf, hdr->cameraName, 32);
    char idCodeDbg[5] = {};
    std::memcpy(idCodeDbg, buf.data() + 0x18, 4);
    {
        char hbuf[256];
        std::snprintf(hbuf, sizeof(hbuf),
                      "RAF Header: id='%s' file=%zu cfaOff=%u cfaLen=%u cfa2Off=%u cfa2Len=%u\n",
                      idCodeDbg, buf.size(), cfaOff, cfaLen, cfa2Off, cfa2Len);
        m_diagInfo = hbuf;
    }
    DetectCameraModel(modelBuf, cfaLen);

    if (static_cast<size_t>(jpegOff) + jpegLen <= buf.size()) {
        m_exif.ParseFromBuffer(buf.data() + jpegOff, jpegLen);
        if (m_cameraModel == CAM_UNKNOWN && !m_exif.model.empty()) {
            DetectCameraModel(m_exif.model.c_str(), cfaLen);
        }
    }
    if (static_cast<size_t>(metaOff) + metaLen <= buf.size()) {
        ParseRafMetadata(buf.data() + metaOff, metaLen);
    }

    // S3Pro / S5Pro DR-mode header tag at offset 0x18..0x1b:
    //   "2001" = S3Pro Wide DR, "2002" = S3Pro Std, "2101" = S5Pro Wide DR, "2103" = S5Pro Std
    bool synthRFromS = false;
    if (m_cameraModel == CAM_S5PRO || m_cameraModel == CAM_S3PRO) {
        char idCode[5] = {};
        std::memcpy(idCode, buf.data() + 0x18, 4);
        if (std::strcmp(idCode, "2101") == 0 && cfa2Len == 0) {
            // Check if file really only has 1 frame (S5Pro 100% DR): synthesize R = S >> 4
            size_t singleBytes = static_cast<size_t>(m_rawWidth) * static_cast<size_t>(m_rawHeight) * 4;
            if (availFromCfa < singleBytes * 2) {
                synthRFromS = true;
            }
        }
    }

    const uint8_t* cfaPtr = buf.data() + cfaOff;
    size_t cfaSize = cfaLen;

    // Case 1: Modern Fuji RAF with TIFF CFA sub-header at cfaOffset ("II*\0" or "MM\0*")
    uint32_t subOff = 0, subLen = 0;
    int tW = 0, tH = 0, tBps = 14, tBlack = 0;
    if (ParseTiffCfaHeader(cfaPtr, cfaSize, subOff, subLen, tW, tH, tBps, tBlack)) {
        const uint8_t* rawPtr = cfaPtr + subOff;
        size_t rawBytes = (subLen > 0 && subOff + subLen <= cfaSize) ? subLen : (cfaSize - subOff);
        m_rawWidth = tW;
        m_rawHeight = tH;
        m_sensorType = SENSOR_BAYER;
        m_filePath = path;
        if (!UnpackAndDemosaicBayer(rawPtr, rawBytes, tW, tH, tBps, tBlack)) {
            if (errOut) *errOut = "Unsupported compressed or packed TIFF-CFA RAW format.";
            return false;
        }
        DevelopPreview();
        return true;
    }

    // Case 2: Classic Fujifilm RAF (no TIFF sub-header at cfaOffset)
    if (m_rawWidth <= 0 || m_rawHeight <= 0) {
        if (m_tag0100W > 0 && m_tag0100H > 0) {
            size_t totalWords = cfaSize / 2;
            if (m_sensorType != SENSOR_BAYER && m_tag0100W > m_tag0100H * 2) {
                m_rawWidth = m_tag0100W / 2;
                m_rawHeight = m_tag0100H;
                m_interleaved = true;
            } else if (m_sensorType != SENSOR_BAYER && m_tag0100H > m_tag0100W) {
                m_rawWidth = m_tag0100W;
                m_rawHeight = m_tag0100H / 2;
                m_interleaved = false;
            } else if (totalWords == static_cast<size_t>(m_tag0100W) * m_tag0100H) {
                m_rawWidth = m_tag0100W;
                m_rawHeight = m_tag0100H;
                m_sensorType = SENSOR_BAYER;
            } else {
                m_rawWidth = m_tag0100W;
                m_rawHeight = static_cast<int>(cfaSize / (static_cast<size_t>(m_rawWidth) * 4));
            }
        }
    }

    if (m_rawWidth <= 0 || m_rawHeight <= 0) {
        if (errOut) *errOut = "Unable to determine RAW sensor dimensions for: " + m_cameraName;
        return false;
    }

    // Locate optional explicit second CFA frame (R-frame) if RAF header 0x80/0x84 points inside file
    const uint8_t* rawRPtr = nullptr;
    size_t rawRBytes = 0;
    if (cfa2Off > 0 && cfa2Len > 0 && static_cast<size_t>(cfa2Off) < buf.size()) {
        rawRPtr = buf.data() + cfa2Off;
        rawRBytes = std::min<size_t>(cfa2Len, buf.size() - static_cast<size_t>(cfa2Off));
    }

    m_filePath = path;
    bool ok = false;
    if (m_sensorType == SENSOR_BAYER) {
        int bps = (m_sensorMaxVal <= 4096) ? 12 : 14;
        ok = UnpackAndDemosaicBayer(cfaPtr, cfaSize, m_rawWidth, m_rawHeight, bps, m_defaultBlack);
    } else {
        // IMPORTANT: Pass availFromCfa (full remaining file bytes, NOT just cfaLen!) so dual-frame SR
        // files (like S5Pro where hdr->cfaLength may be only 12.5MB while the R-frame follows immediately)
        // can read both the S-frame and the R-frame!
        ok = UnpackAndDemosaicSuperCCD(cfaPtr, availFromCfa, rawRPtr, rawRBytes, synthRFromS);
    }

    if (!ok) {
        if (errOut) *errOut = "Failed to unpack sensor data (file size mismatch).";
        return false;
    }

    DevelopPreview();
    return true;
}

// ---------------------------------------------------------------------------
// SuperCCD HR / SR / EXR Unpacking & G-Guided Demosaicing
//   activeW = strideW - leftSkip - rightSkip, activeH = totalH - topSkip - bottomSkip
//   S3Pro/S5Pro: frame-sequential interleaved (S frame then R frame)
//   F700/F710/S20Pro: row-interleaved SR (S_RB, R_RB, S_G, R_G per row)
//   Single-frame interleaved: 2*strideW u16 per row
//   Single-frame row-pair: R/B row then G row
// ---------------------------------------------------------------------------
bool RawEngine::UnpackAndDemosaicSuperCCD(const uint8_t* raw, size_t rawLen,
                                          const uint8_t* rawRPtr, size_t rawRBytes,
                                          bool synthRFromS) {
    Notify("Loading", 20);
    const int strideW = m_rawWidth;
    int totalH        = m_rawHeight;
    if (strideW <= 0 || totalH <= 0) return false;

    const int leftSkip   = std::max(0, m_leftMargin);
    const int rightSkip  = std::max(0, m_rightMargin);
    const int topSkip    = std::max(0, m_topMargin);
    const int bottomSkip = std::max(0, m_bottomMargin);

    const size_t singleFrameBytes = static_cast<size_t>(strideW) * static_cast<size_t>(totalH) * 4;
    const int W = strideW - leftSkip - rightSkip;
    int H       = totalH  - topSkip  - bottomSkip;
    if (W < 8 || H < 8) return false;

    // R-frame may omit trailing bottomSkip rows (only topSkip + H rows required)
    const size_t minRFrameBytes = static_cast<size_t>(strideW) * static_cast<size_t>(topSkip + H) * 4;
    const bool hasExplicitR     = (rawRPtr != nullptr && rawRBytes >= minRFrameBytes);
    const bool hasAdjacentR     = (m_sensorType == SENSOR_SUPERCCD_SR &&
                                   rawLen >= singleFrameBytes + minRFrameBytes);
    bool hasSR = hasExplicitR || hasAdjacentR || synthRFromS;

    if (!hasSR && rawLen < singleFrameBytes) {
        totalH = static_cast<int>(rawLen / (static_cast<size_t>(strideW) * 4));
        H = totalH - topSkip - bottomSkip;
        if (H < 8) return false;
    }

    {
        char dbuf[256];
        std::snprintf(dbuf, sizeof(dbuf),
                      "RAF Debug: model='%s' stride=%dx%d margins=(L%d,R%d,T%d,B%d) active=%dx%d "
                      "avail=%zu single=%zu sr=(exp:%d adj:%d syn:%d) interleaved=%d\n",
                      m_cameraName.c_str(), strideW, totalH, leftSkip, rightSkip, topSkip, bottomSkip,
                      W, H, rawLen, singleFrameBytes, hasExplicitR ? 1 : 0, hasAdjacentR ? 1 : 0,
                      synthRFromS ? 1 : 0, m_interleaved ? 1 : 0);
        m_diagInfo += dbuf;
    }

    const size_t nSamples = static_cast<size_t>(W) * H * 3;
    m_linearRgb16.resize(nSamples);
    m_linearRgb16R.clear();
    if (hasSR) m_linearRgb16R.resize(nSamples);

    uint16_t minS = 65535, maxS = 0;
    uint16_t minR = 65535, maxR = 0;

    uint64_t borderSumS = 0, borderCntS = 0;
    uint64_t borderSumR = 0, borderCntR = 0;

    auto unpackFrame = [&](const uint8_t* framePtr, bool interleaved,
                           std::vector<uint16_t>& dst, uint16_t& fMin, uint16_t& fMax,
                           uint64_t& bSum, uint64_t& bCnt) {
        const size_t rowBytes = static_cast<size_t>(strideW) * 4;
        const size_t subRowBytes = static_cast<size_t>(strideW) * 2;
        uint16_t lMin = fMin, lMax = fMax;
        uint16_t* dstBase = dst.data();
        if (interleaved) {
            for (int y = 0; y < H; ++y) {
                const uint8_t* rowPtr = framePtr + static_cast<size_t>(y + topSkip) * rowBytes;
                if (leftSkip >= 4) {
                    for (int bx = 2; bx < leftSkip - 2; ++bx) {
                        bSum += ReadU16LE(rowPtr + bx * 4);
                        bCnt++;
                    }
                }
                const uint8_t* p = rowPtr + static_cast<size_t>(leftSkip) * 4;
                uint16_t* d = dstBase + static_cast<size_t>(y) * W * 3;
                for (int x = 0; x < W; ++x, p += 4, d += 3) {
                    uint16_t rbVal = ReadU16LE(p);
                    uint16_t gVal  = ReadU16LE(p + 2);
                    d[0] = rbVal;
                    d[1] = gVal;
                    d[2] = rbVal;
                    if (rbVal < lMin) lMin = rbVal;
                    if (rbVal > lMax) lMax = rbVal;
                    if (gVal < lMin)  lMin = gVal;
                    if (gVal > lMax)  lMax = gVal;
                }
            }
        } else {
            for (int y = 0; y < H; ++y) {
                const uint8_t* rowPtr = framePtr + static_cast<size_t>(y + topSkip) * rowBytes;
                if (leftSkip >= 4) {
                    for (int bx = 2; bx < leftSkip - 2; ++bx) {
                        bSum += ReadU16LE(rowPtr + bx * 2);
                        bCnt++;
                    }
                }
                const uint8_t* pRB = rowPtr + static_cast<size_t>(leftSkip) * 2;
                const uint8_t* pG  = rowPtr + subRowBytes + static_cast<size_t>(leftSkip) * 2;
                uint16_t* d = dstBase + static_cast<size_t>(y) * W * 3;
                for (int x = 0; x < W; ++x, pRB += 2, pG += 2, d += 3) {
                    uint16_t rbVal = ReadU16LE(pRB);
                    uint16_t gVal  = ReadU16LE(pG);
                    d[0] = rbVal;
                    d[1] = gVal;
                    d[2] = rbVal;
                    if (rbVal < lMin) lMin = rbVal;
                    if (rbVal > lMax) lMax = rbVal;
                    if (gVal < lMin)  lMin = gVal;
                    if (gVal > lMax)  lMax = gVal;
                }
            }
        }
        fMin = lMin;
        fMax = lMax;
    };

    if (hasAdjacentR && m_srRowInterleaved) {
        const size_t rowBytes = static_cast<size_t>(strideW) * 8;
        const size_t subRow   = static_cast<size_t>(strideW) * 2;
        uint16_t* dstS = m_linearRgb16.data();
        uint16_t* dstR = m_linearRgb16R.data();
        for (int y = 0; y < H; ++y) {
            const uint8_t* base = raw + static_cast<size_t>(y + topSkip) * rowBytes;
            const uint8_t* pSRB = base + 0 * subRow;
            const uint8_t* pRRB = base + 1 * subRow;
            const uint8_t* pSG  = base + 2 * subRow;
            const uint8_t* pRG  = base + 3 * subRow;
            if (leftSkip >= 4) {
                for (int bx = 2; bx < leftSkip - 2; ++bx) {
                    borderSumS += ReadU16LE(pSRB + bx * 2); borderCntS++;
                    borderSumR += ReadU16LE(pRRB + bx * 2); borderCntR++;
                }
            }
            pSRB += static_cast<size_t>(leftSkip) * 2;
            pRRB += static_cast<size_t>(leftSkip) * 2;
            pSG  += static_cast<size_t>(leftSkip) * 2;
            pRG  += static_cast<size_t>(leftSkip) * 2;
            uint16_t* dS = dstS + static_cast<size_t>(y) * W * 3;
            uint16_t* dR = dstR + static_cast<size_t>(y) * W * 3;
            for (int x = 0; x < W; ++x, pSRB += 2, pRRB += 2, pSG += 2, pRG += 2, dS += 3, dR += 3) {
                uint16_t sRB = ReadU16LE(pSRB);
                uint16_t sG  = ReadU16LE(pSG);
                uint16_t rRB = ReadU16LE(pRRB);
                uint16_t rG  = ReadU16LE(pRG);
                dS[0] = sRB; dS[1] = sG; dS[2] = sRB;
                dR[0] = rRB; dR[1] = rG; dR[2] = rRB;
                if (sRB < minS) minS = sRB;
                if (sRB > maxS) maxS = sRB;
                if (sG  < minS) minS = sG;
                if (sG  > maxS) maxS = sG;
                if (rRB < minR) minR = rRB;
                if (rRB > maxR) maxR = rRB;
                if (rG  < minR) minR = rG;
                if (rG  > maxR) maxR = rG;
            }
        }
    } else if (m_srFrameSeq) {
        // S3Pro / S5Pro:
        // Interleaved S-frame, followed by interleaved R-frame (either at explicit cfa2Off,
        // immediately after S-frame at raw + singleFrameBytes, or synthesized R = S >> 4 for 100% DR S5Pro)
        unpackFrame(raw, true, m_linearRgb16, minS, maxS, borderSumS, borderCntS);
        if (hasExplicitR) {
            unpackFrame(rawRPtr, true, m_linearRgb16R, minR, maxR, borderSumR, borderCntR);
        } else if (hasAdjacentR) {
            unpackFrame(raw + singleFrameBytes, true, m_linearRgb16R, minR, maxR, borderSumR, borderCntR);
        } else if (synthRFromS) {
            for (size_t i = 0; i < m_linearRgb16.size(); ++i) {
                uint16_t v = static_cast<uint16_t>(m_linearRgb16[i] >> 4);
                m_linearRgb16R[i] = v;
                minR = std::min(minR, v);
                maxR = std::max(maxR, v);
            }
        }
    } else {
        unpackFrame(raw, m_interleaved, m_linearRgb16, minS, maxS, borderSumS, borderCntS);
        if (hasExplicitR) {
            unpackFrame(rawRPtr, m_interleaved, m_linearRgb16R, minR, maxR, borderSumR, borderCntR);
        } else if (hasAdjacentR) {
            unpackFrame(raw + singleFrameBytes, m_interleaved, m_linearRgb16R, minR, maxR, borderSumR, borderCntR);
        }
    }

    // Choose accurate white point without blowing out 14-bit sensors
    uint16_t whiteMax = m_sensorMaxVal;
    if (maxS > 0) {
        if (maxS <= 4095 && whiteMax > 4096) whiteMax = 4095;
        else if (maxS > 16384)               whiteMax = 65535;
        else if (maxS > 4095)                whiteMax = 16383;
    }

    auto chooseBlack = [&](uint64_t bSum, uint64_t bCnt, uint16_t fMin) -> uint16_t {
        if (bCnt > 0) {
            uint64_t avg = bSum / bCnt;
            if (avg < static_cast<uint64_t>(whiteMax / 6)) return static_cast<uint16_t>(avg);
        }
        return (fMin < whiteMax / 4) ? fMin : std::min<uint16_t>(m_defaultBlack, whiteMax / 8);
    };

    uint16_t blackS = chooseBlack(borderSumS, borderCntS, minS);
    m_imgWidth  = W;
    m_imgHeight = H;
    InterpolateSuperCCDFrame(m_linearRgb16, W, H, blackS, whiteMax);

    if (hasSR) {
        uint16_t blackR = chooseBlack(borderSumR, borderCntR, minR);
        InterpolateSuperCCDFrame(m_linearRgb16R, W, H, blackR, whiteMax);
    }
    return true;
}

// SuperCCD black subtraction + G-guided color difference interpolation
void RawEngine::InterpolateSuperCCDFrame(std::vector<uint16_t>& rgb, int w, int h,
                                         uint16_t black, uint16_t maxVal) {
    Notify("Adjusting black level", 35);
    const float scale = (maxVal > black) ? (65535.0f / static_cast<float>(maxVal - black)) : 1.0f;

    uint16_t normLut[65536];
    for (int i = 0; i < 65536; ++i) {
        if (i <= black) {
            normLut[i] = 0;
        } else {
            int scaled = static_cast<int>((i - black) * scale + 0.5f);
            normLut[i] = static_cast<uint16_t>(scaled >= 65535 ? 65535 : scaled);
        }
    }

    uint16_t* data = rgb.data();
    const size_t rowStride = static_cast<size_t>(w) * 3;
    const size_t totalPix  = static_cast<size_t>(w) * static_cast<size_t>(h);

    RunParallelRows(h, totalPix, [&](int /*tid*/, int yStart, int yEnd) {
        uint16_t* p = data + static_cast<size_t>(yStart) * rowStride;
        const size_t cnt = static_cast<size_t>(yEnd - yStart) * rowStride;
        for (size_t i = 0; i < cnt; ++i) {
            p[i] = normLut[p[i]];
        }
    });

    Notify("Interpolate", 50);
    auto interpBorderPixel = [&](int x, int y) {
        uint16_t* cur = data + static_cast<size_t>(y) * rowStride + static_cast<size_t>(x) * 3;
        const int gC = cur[1];
        const int cM = ((x + y) & 1) ? 0 : 2;
        int sumDiff = 0, cnt = 0;
        if (x > 0)     { sumDiff += static_cast<int>(cur[-3 + cM]) - static_cast<int>(cur[-2]); cnt++; }
        if (x + 1 < w) { sumDiff += static_cast<int>(cur[+3 + cM]) - static_cast<int>(cur[+4]); cnt++; }
        if (y > 0)     {
            const uint16_t* up = cur - rowStride;
            sumDiff += static_cast<int>(up[cM]) - static_cast<int>(up[1]); cnt++;
        }
        if (y + 1 < h) {
            const uint16_t* dn = cur + rowStride;
            sumDiff += static_cast<int>(dn[cM]) - static_cast<int>(dn[1]); cnt++;
        }
        cur[cM] = static_cast<uint16_t>(ClampU16I(gC + (cnt ? (sumDiff / cnt) : 0)));
    };

    // Each pixel writes only its missing R/B channel while reading orthogonal neighbors' true R/B & G,
    // so horizontal bands are completely data-race-free.
    RunParallelRows(h, totalPix, [&](int /*tid*/, int yStart, int yEnd) {
        for (int y = yStart; y < yEnd; ++y) {
            if (y == 0 || y == h - 1 || w < 3) {
                for (int x = 0; x < w; ++x) interpBorderPixel(x, y);
                continue;
            }
            interpBorderPixel(0, y);
            uint16_t* row = data + static_cast<size_t>(y) * rowStride;
            const uint16_t* upRow = row - rowStride;
            const uint16_t* dnRow = row + rowStride;
            // Branch-free interior loop: alternate cM = 0 and cM = 2 every pixel
            int cM = ((1 + y) & 1) ? 0 : 2;
            for (int x = 1; x < w - 1; ++x) {
                const size_t o = static_cast<size_t>(x) * 3;
                const uint16_t* cur = row + o;
                const uint16_t* up  = upRow + o;
                const uint16_t* dn  = dnRow + o;
                int sumDiff = (static_cast<int>(cur[-3 + cM]) - static_cast<int>(cur[-2]))
                            + (static_cast<int>(cur[+3 + cM]) - static_cast<int>(cur[+4]))
                            + (static_cast<int>(up[cM])       - static_cast<int>(up[1]))
                            + (static_cast<int>(dn[cM])       - static_cast<int>(dn[1]));
                row[o + cM] = static_cast<uint16_t>(ClampU16I(static_cast<int>(cur[1]) + (sumDiff / 4)));
                cM ^= 2;
            }
            interpBorderPixel(w - 1, y);
        }
    });
}

// Standard 2D Bayer CFA unpacking & demosaicing (S5100/S5500 and modern TIFF-CFA Fuji RAFs)
bool RawEngine::UnpackAndDemosaicBayer(const uint8_t* raw, size_t rawLen,
                                       int w, int h, int bps, int black) {
    Notify("Loading", 20);
    const size_t npix = static_cast<size_t>(w) * static_cast<size_t>(h);
    std::vector<uint16_t> cfa(npix, 0);

    if (rawLen >= npix * 2) {
        // 16-bit unpacked (little-endian)
        for (size_t i = 0; i < npix; ++i) {
            cfa[i] = ReadU16LE(raw + i * 2);
        }
    } else if (bps == 14 && rawLen >= (npix * 14) / 8) {
        // 14-bit tightly packed (4 pixels = 7 bytes, LSB-first)
        size_t bi = 0;
        for (size_t i = 0; i + 3 < npix && bi + 6 < rawLen; i += 4, bi += 7) {
            uint64_t v = 0;
            for (int k = 0; k < 7; ++k) v |= static_cast<uint64_t>(raw[bi + k]) << (k * 8);
            cfa[i + 0] = static_cast<uint16_t>((v >>  0) & 0x3FFF);
            cfa[i + 1] = static_cast<uint16_t>((v >> 14) & 0x3FFF);
            cfa[i + 2] = static_cast<uint16_t>((v >> 28) & 0x3FFF);
            cfa[i + 3] = static_cast<uint16_t>((v >> 42) & 0x3FFF);
        }
    } else if (bps == 12 && rawLen >= (npix * 12) / 8) {
        // 12-bit tightly packed (2 pixels = 3 bytes)
        size_t bi = 0;
        for (size_t i = 0; i + 1 < npix && bi + 2 < rawLen; i += 2, bi += 3) {
            cfa[i + 0] = static_cast<uint16_t>((raw[bi] << 4) | (raw[bi + 1] >> 4));
            cfa[i + 1] = static_cast<uint16_t>(((raw[bi + 1] & 0x0F) << 8) | raw[bi + 2]);
        }
    } else {
        return false;
    }

    uint16_t minV = 65535, maxV = 0;
    for (uint16_t v : cfa) {
        if (v < minV) minV = v;
        if (v > maxV) maxV = v;
    }
    uint16_t whiteMax = (maxV > 16383) ? 65535 : ((maxV > 4095) ? 16383 : 4095);
    uint16_t blk = (black > 0 && black < whiteMax / 2) ? static_cast<uint16_t>(black)
                                                       : ((minV < whiteMax / 4) ? minV : 0);
    float scale = (whiteMax > blk) ? (65535.0f / static_cast<float>(whiteMax - blk)) : 1.0f;
    uint16_t normLut[65536];
    for (int i = 0; i < 65536; ++i) {
        int s = (i <= blk) ? 0 : static_cast<int>((i - blk) * scale + 0.5f);
        normLut[i] = static_cast<uint16_t>(s >= 65535 ? 65535 : s);
    }
    for (auto& v : cfa) v = normLut[v];

    Notify("Interpolate", 50);
    m_imgWidth = w;
    m_imgHeight = h;
    m_linearRgb16.resize(npix * 3);
    m_linearRgb16R.clear();

    const uint16_t* cfaPtr = cfa.data();
    uint16_t* dstPtr = m_linearRgb16.data();
    auto S = [&](int x, int y) -> int {
        x = std::clamp(x, 0, w - 1);
        y = std::clamp(y, 0, h - 1);
        return static_cast<int>(cfaPtr[static_cast<size_t>(y) * w + x]);
    };

    RunParallelRows(h, npix, [&](int /*tid*/, int yStart, int yEnd) {
        for (int y = yStart; y < yEnd; ++y) {
            uint16_t* dstRow = dstPtr + static_cast<size_t>(y) * w * 3;
            const bool isBorderY = (y == 0 || y == h - 1);
            const uint16_t* rowU = cfaPtr + static_cast<size_t>(std::max(0, y - 1)) * w;
            const uint16_t* rowC = cfaPtr + static_cast<size_t>(y) * w;
            const uint16_t* rowD = cfaPtr + static_cast<size_t>(std::min(h - 1, y + 1)) * w;
            const int yPar = (y & 1) << 1;
            for (int x = 0; x < w; ++x) {
                int c, hAvg, vAvg, dAvg;
                if (isBorderY || x == 0 || x == w - 1) {
                    c = S(x, y);
                    hAvg = (S(x - 1, y) + S(x + 1, y)) >> 1;
                    vAvg = (S(x, y - 1) + S(x, y + 1)) >> 1;
                    dAvg = (S(x - 1, y - 1) + S(x + 1, y - 1) + S(x - 1, y + 1) + S(x + 1, y + 1)) >> 2;
                } else {
                    c = rowC[x];
                    hAvg = (rowC[x - 1] + rowC[x + 1]) >> 1;
                    vAvg = (rowU[x] + rowD[x]) >> 1;
                    dAvg = (rowU[x - 1] + rowU[x + 1] + rowD[x - 1] + rowD[x + 1]) >> 2;
                }
                int r = 0, g = 0, b = 0;
                switch (yPar | (x & 1)) {
                    case 0: r = c; g = (hAvg + vAvg) >> 1; b = dAvg; break;
                    case 1: r = hAvg; g = c; b = vAvg; break;
                    case 2: r = vAvg; g = c; b = hAvg; break;
                    case 3: r = dAvg; g = (hAvg + vAvg) >> 1; b = c; break;
                }
                dstRow[x * 3 + 0] = static_cast<uint16_t>(r);
                dstRow[x * 3 + 1] = static_cast<uint16_t>(g);
                dstRow[x * 3 + 2] = static_cast<uint16_t>(b);
            }
        }
    });
    return true;
}

void RawEngine::LoadSyntheticTestImage(int width, int height) {
    m_cameraModel = CAM_S7000;
    m_sensorType  = SENSOR_SUPERCCD_SR;
    m_cameraName  = "FinePix S7000 (Synthetic Test RAW)";
    m_filePath    = "synthetic_test.raf";
    m_rawWidth    = width;
    m_rawHeight   = height;
    m_exif.Clear();

    for (int i = 0; i < 12; ++i) {
        m_rafWB[i][0] = m_rafWB[i][1] = m_rafWB[i][2] = 1.0f;
        m_hasRafWB[i] = true;
    }
    m_rafWB[1][0] = 1.05f; m_rafWB[1][2] = 0.95f;
    m_rafWB[2][0] = 1.18f; m_rafWB[2][2] = 0.85f;
    m_rafWB[6][0] = 0.78f; m_rafWB[6][2] = 1.35f;

    m_imgWidth  = width;
    m_imgHeight = height;
    size_t npix = static_cast<size_t>(width) * static_cast<size_t>(height);
    m_linearRgb16.resize(npix * 3);
    m_linearRgb16R.resize(npix * 3);

    for (int y = 0; y < height; ++y) {
        float fy = static_cast<float>(y) / static_cast<float>(height - 1);
        for (int x = 0; x < width; ++x) {
            float fx = static_cast<float>(x) / static_cast<float>(width - 1);
            float r = 0.0f, g = 0.0f, b = 0.0f;
            if (y < height * 2 / 3) {
                r = 0.12f + 0.75f * fy;
                g = 0.25f + 0.55f * (1.0f - std::fabs(fx - 0.5f));
                b = 0.80f - 0.55f * fy;
                float dx = fx - 0.72f, dy = fy - 0.25f;
                float dist = std::sqrt(dx * dx + dy * dy);
                if (dist < 0.16f) {
                    float glow = (1.0f - dist / 0.16f);
                    r += glow * 0.9f; g += glow * 0.85f; b += glow * 0.6f;
                }
            } else {
                int patch = static_cast<int>(fx * 6.0f);
                switch (patch) {
                    case 0: r = 0.75f; g = 0.15f; b = 0.15f; break;
                    case 1: r = 0.15f; g = 0.70f; b = 0.18f; break;
                    case 2: r = 0.15f; g = 0.25f; b = 0.78f; break;
                    case 3: r = 0.85f; g = 0.78f; b = 0.15f; break;
                    case 4: r = 0.18f; g = 0.72f; b = 0.78f; break;
                    default: r = 0.50f; g = 0.50f; b = 0.50f; break;
                }
            }
            size_t idx = (static_cast<size_t>(y) * width + x) * 3;
            m_linearRgb16[idx + 0] = static_cast<uint16_t>(Clamp01(r) * 65535.0f);
            m_linearRgb16[idx + 1] = static_cast<uint16_t>(Clamp01(g) * 65535.0f);
            m_linearRgb16[idx + 2] = static_cast<uint16_t>(Clamp01(b) * 65535.0f);
            m_linearRgb16R[idx + 0] = static_cast<uint16_t>(Clamp01(r * 0.65f) * 65535.0f);
            m_linearRgb16R[idx + 1] = static_cast<uint16_t>(Clamp01(g * 0.65f) * 65535.0f);
            m_linearRgb16R[idx + 2] = static_cast<uint16_t>(Clamp01(b * 0.65f) * 65535.0f);
        }
    }
    DevelopPreview();
}

void RawEngine::BuildPowTable() {
    uint64_t curveHash = params.freeCurve ? HashToneCurve(freeToneCurve) : 0;
    if (m_powValid &&
        std::fabs(params.gamma - m_cachedGamma) <= 1e-5f &&
        std::fabs(params.sensitize - m_cachedSensitize) <= 1e-5f &&
        std::fabs(params.contrast - m_cachedContrast) <= 1e-5f &&
        std::fabs(params.brightness - m_cachedBright) <= 1e-5f &&
        params.gammaLog == m_cachedGammaLog &&
        params.freeCurve == m_cachedFreeCurve &&
        curveHash == m_cachedFreeCurveHash) {
        return;
    }

    m_powValid = true;
    m_cachedGamma = params.gamma;
    m_cachedSensitize = params.sensitize;
    m_cachedContrast = params.contrast;
    m_cachedBright = params.brightness;
    m_cachedGammaLog = params.gammaLog;
    m_cachedFreeCurve = params.freeCurve;
    m_cachedFreeCurveHash = curveHash;

    const float invGamma = (params.gamma > 0.05f) ? (1.0f / params.gamma) : 1.0f;
    const float expScale = std::pow(2.0f, params.sensitize) / 65535.0f;
    const float contrast = params.contrast;
    const float brightOffset = 0.5f + params.brightness;
    const bool  gammaLog = params.gammaLog;
    const bool  freeCurve = params.freeCurve;
    const float logK = std::max(0.05f, params.gamma);
    const float logScale = std::exp(logK) - 1.0f;
    const float invLogK = 1.0f / logK;

    for (int i = 0; i < 65536; ++i) {
        float v = Clamp01(static_cast<float>(i) * expScale);
        if (gammaLog) {
            v = std::log1p(v * logScale) * invLogK;
        } else {
            v = std::pow(v, invGamma);
        }
        v = Clamp01((v - 0.5f) * contrast + brightOffset);
        if (freeCurve) {
            int idx = std::min(255, static_cast<int>(v * 255.0f + 0.5f));
            v = static_cast<float>(freeToneCurve[idx]) / 65535.0f;
        }
        uint16_t out16 = static_cast<uint16_t>(Clamp01(v) * 65535.0f + 0.5f);
        m_powTable16[i] = out16;
        m_powTable8[i]  = static_cast<uint8_t>(out16 >> 8);
    }
}

void RawEngine::BuildSRLuts() {
    if (std::fabs(params.gammaSR - m_cachedSRGamma) > 1e-5f) {
        m_cachedSRGamma = params.gammaSR;
        float g = (params.gammaSR > 0.05f) ? (1.0f / params.gammaSR) : 1.0f;
        m_srGammaLut[0] = 0.0f;
        // Pre-scaled to [0, 65535.0f] so inner SR blend loops avoid per-channel 65535 divides/multiplies
        for (int i = 1; i < 65536; ++i) {
            m_srGammaLut[i] = std::pow(static_cast<float>(i) / 65535.0f, g) * 65535.0f;
        }
    }
    if (std::fabs(params.gammaSR2 - m_cachedSRPow) > 1e-5f) {
        m_cachedSRPow = params.gammaSR2;
        float n = params.gammaSR2;
        m_srLumPowLut[0] = (n <= 0.0f) ? 1.0f : 0.0f;
        for (int i = 1; i < 4096; ++i) {
            m_srLumPowLut[i] = std::pow(static_cast<float>(i) / 4095.0f, n);
        }
    }
}

void RawEngine::ComputeWBMultipliers(float& wr, float& wg, float& wb) const {
    int mode = params.whiteBalance;
    if (mode == 11) {
        wr = params.spotWB[0];
        wg = params.spotWB[1];
        wb = params.spotWB[2];
    } else if (mode == 12) {
        float t = static_cast<float>(std::clamp(params.wbTemp, 2000, 12000));
        float shift = (t - 5500.0f) / 4500.0f;
        wr = std::clamp(1.0f + 0.35f * shift, 0.4f, 2.5f);
        wg = 1.0f;
        wb = std::clamp(1.0f - 0.35f * shift, 0.4f, 2.5f);
    } else {
        int slot = std::clamp(mode, 0, 11);
        wr = m_rafWB[slot][0];
        wg = m_rafWB[slot][1];
        wb = m_rafWB[slot][2];
    }
    wr *= params.wbFineTuneR;
    wg *= params.wbFineTuneG;
    wb *= params.wbFineTuneB;
}

namespace {

struct DevelopContext {
    const uint16_t* srcS;
    const uint16_t* srcR;
    const uint16_t* powTable16;
    const uint8_t*  powTable8;
    const float*    srGammaLut;
    const float*    srLumPowLut;
    int             imgW;
    int             imgH;
    int             rot;
    int             x0;
    int             y0;
    int             outW;
    int             outH;
    uint32_t        wrFix;
    uint32_t        wgFix;
    uint32_t        wbFix;
    float           srM;
    float           srN;
    int             satFix;
};

template <int SRMode, bool DoSat, bool ToRGB8>
static void DevelopBand(const DevelopContext& ctx, int dyStart, int dyEnd,
                        void* dstVoid, std::array<std::array<uint32_t, 256>, 4>* histOut) {
    const uint16_t* srcS = ctx.srcS;
    const uint16_t* srcR = ctx.srcR;
    const uint16_t* pow16 = ctx.powTable16;
    const uint8_t*  pow8  = ctx.powTable8;
    const float*    srG   = ctx.srGammaLut;
    const float*    srL   = ctx.srLumPowLut;
    const int       imgW  = ctx.imgW;
    const int       imgH  = ctx.imgH;
    const int       rot   = ctx.rot;
    const int       x0    = ctx.x0;
    const int       y0    = ctx.y0;
    const int       outW  = ctx.outW;
    const uint32_t  wrFix = ctx.wrFix;
    const uint32_t  wgFix = ctx.wgFix;
    const uint32_t  wbFix = ctx.wbFix;
    const float     srM   = ctx.srM;
    const float     srN   = ctx.srN;
    const float     oneMinusM = 1.0f - srM;
    const int       m16   = static_cast<int>(Clamp01(srM) * 65535.0f);
    const uint32_t  rScaleFix = static_cast<uint32_t>(std::max(0.0f, 16.0f * srN) * 256.0f + 0.5f);
    const int       satFix = ctx.satFix;

    std::array<std::array<uint32_t, 256>, 4> localHist{};
    uint32_t* h0 = localHist[0].data();
    uint32_t* h1 = localHist[1].data();
    uint32_t* h2 = localHist[2].data();
    uint32_t* h3 = localHist[3].data();

    const ptrdiff_t sStep = (rot == 0) ? 3
                          : (rot == 1 ? -static_cast<ptrdiff_t>(imgW) * 3
                                      :  static_cast<ptrdiff_t>(imgW) * 3);

    for (int dy = dyStart; dy < dyEnd; ++dy) {
        const int gy = y0 + dy;
        ptrdiff_t sidx;
        if (rot == 0)      sidx = (static_cast<ptrdiff_t>(gy) * imgW + x0) * 3;
        else if (rot == 1) sidx = (static_cast<ptrdiff_t>(imgH - 1 - x0) * imgW + gy) * 3;
        else               sidx = (static_cast<ptrdiff_t>(x0) * imgW + (imgW - 1 - gy)) * 3;

        uint8_t*  dst8  = ToRGB8 ? (static_cast<uint8_t*>(dstVoid)  + static_cast<size_t>(dy) * outW * 3) : nullptr;
        uint16_t* dst16 = ToRGB8 ? nullptr : (static_cast<uint16_t*>(dstVoid) + static_cast<size_t>(dy) * outW * 3);

        for (int dx = 0; dx < outW; ++dx, sidx += sStep) {
            int r, g, b;
            if constexpr (SRMode == SR_R_ONLY) {
                r = static_cast<int>((static_cast<uint32_t>(srcR[sidx + 0]) * wrFix) >> 12);
                g = static_cast<int>((static_cast<uint32_t>(srcR[sidx + 1]) * wgFix) >> 12);
                b = static_cast<int>((static_cast<uint32_t>(srcR[sidx + 2]) * wbFix) >> 12);
                if (r > 65535) r = 65535;
                if (g > 65535) g = 65535;
                if (b > 65535) b = 65535;
            } else {
                r = static_cast<int>((static_cast<uint32_t>(srcS[sidx + 0]) * wrFix) >> 12);
                g = static_cast<int>((static_cast<uint32_t>(srcS[sidx + 1]) * wgFix) >> 12);
                b = static_cast<int>((static_cast<uint32_t>(srcS[sidx + 2]) * wbFix) >> 12);
                if (r > 65535) r = 65535;
                if (g > 65535) g = 65535;
                if (b > 65535) b = 65535;

                if constexpr (SRMode != SR_S_ONLY) {
                    int rR = static_cast<int>((static_cast<uint32_t>(srcR[sidx + 0]) * wrFix) >> 12);
                    int gR = static_cast<int>((static_cast<uint32_t>(srcR[sidx + 1]) * wgFix) >> 12);
                    int bR = static_cast<int>((static_cast<uint32_t>(srcR[sidx + 2]) * wbFix) >> 12);
                    if (rR > 65535) rR = 65535;
                    if (gR > 65535) gR = 65535;
                    if (bR > 65535) bR = 65535;

                    if constexpr (SRMode == SR_SIMPLE) {
                        r = ClampU16F(oneMinusM * r + srM * srG[rR]);
                        g = ClampU16F(oneMinusM * g + srM * srG[gR]);
                        b = ClampU16F(oneMinusM * b + srM * srG[bR]);
                    } else if constexpr (SRMode == SR_TYPE1) {
                        int lum12 = (r * 77 + g * 150 + b * 29) >> 12;
                        if (lum12 > 4095) lum12 = 4095;
                        float mL = srM * srL[lum12];
                        float wS = 1.0f - Clamp01(2.0f * mL);
                        float wR = 8.0f * mL;
                        r = ClampU16F(wS * r + wR * srG[rR]);
                        g = ClampU16F(wS * g + wR * srG[gR]);
                        b = ClampU16F(wS * b + wR * srG[bR]);
                    } else if constexpr (SRMode == SR_TYPE2) {
                        r = ClampU16F(oneMinusM * r + srN * srG[rR]);
                        g = ClampU16F(oneMinusM * g + srN * srG[gR]);
                        b = ClampU16F(oneMinusM * b + srN * srG[bR]);
                    } else if constexpr (SRMode == SR_LINEAR) {
                        if (r >= m16) {
                            int v = static_cast<int>((static_cast<uint32_t>(rR) * rScaleFix) >> 8);
                            r = (v > 65535) ? 65535 : v;
                        }
                        if (g >= m16) {
                            int v = static_cast<int>((static_cast<uint32_t>(gR) * rScaleFix) >> 8);
                            g = (v > 65535) ? 65535 : v;
                        }
                        if (b >= m16) {
                            int v = static_cast<int>((static_cast<uint32_t>(bR) * rScaleFix) >> 8);
                            b = (v > 65535) ? 65535 : v;
                        }
                    } else { // SR_EASY
                        int lum12 = (r * 77 + g * 150 + b * 29) >> 12;
                        if (lum12 > 4095) lum12 = 4095;
                        float w  = Clamp01(2.0f * srM * srL[lum12]);
                        float wS = 1.0f - w;
                        float r2 = srG[rR] * 2.0f; if (r2 > 65535.0f) r2 = 65535.0f;
                        float g2 = srG[gR] * 2.0f; if (g2 > 65535.0f) g2 = 65535.0f;
                        float b2 = srG[bR] * 2.0f; if (b2 > 65535.0f) b2 = 65535.0f;
                        r = ClampU16F(wS * r + w * r2);
                        g = ClampU16F(wS * g + w * g2);
                        b = ClampU16F(wS * b + w * b2);
                    }
                }
            }

            if constexpr (ToRGB8) {
                uint8_t dr = pow8[r];
                uint8_t dg = pow8[g];
                uint8_t db = pow8[b];
                if constexpr (DoSat) {
                    int lum = (dr * 77 + dg * 150 + db * 29) >> 8;
                    dr = static_cast<uint8_t>(ClampU8I(lum + (((static_cast<int>(dr) - lum) * satFix) >> 8)));
                    dg = static_cast<uint8_t>(ClampU8I(lum + (((static_cast<int>(dg) - lum) * satFix) >> 8)));
                    db = static_cast<uint8_t>(ClampU8I(lum + (((static_cast<int>(db) - lum) * satFix) >> 8)));
                }
                dst8[0] = dr; dst8[1] = dg; dst8[2] = db;
                dst8 += 3;
                h0[dr]++; h1[dg]++; h2[db]++;
                h3[(dr * 77 + dg * 150 + db * 29) >> 8]++;
            } else {
                uint16_t dr = pow16[r];
                uint16_t dg = pow16[g];
                uint16_t db = pow16[b];
                if constexpr (DoSat) {
                    int lum = (dr * 77 + dg * 150 + db * 29) >> 8;
                    dr = static_cast<uint16_t>(ClampU16I(lum + (((static_cast<int>(dr) - lum) * satFix) >> 8)));
                    dg = static_cast<uint16_t>(ClampU16I(lum + (((static_cast<int>(dg) - lum) * satFix) >> 8)));
                    db = static_cast<uint16_t>(ClampU16I(lum + (((static_cast<int>(db) - lum) * satFix) >> 8)));
                }
                dst16[0] = dr; dst16[1] = dg; dst16[2] = db;
                dst16 += 3;
            }
        }
    }

    if constexpr (ToRGB8) {
        if (histOut) *histOut = localHist;
    }
}

template <bool DoSat, bool ToRGB8>
static void DispatchDevelopSR(int srMode, const DevelopContext& ctx, void* dstVoid,
                              std::array<std::array<uint32_t, 256>, 4>* mergedHist) {
    const size_t totalPix = static_cast<size_t>(ctx.outW) * static_cast<size_t>(ctx.outH);
    const int nThreads = ChooseThreadCount(totalPix, ctx.outH);
    std::vector<std::array<std::array<uint32_t, 256>, 4>> threadHists;
    if constexpr (ToRGB8) {
        threadHists.resize(static_cast<size_t>(nThreads));
    }

    auto runMode = [&](auto modeTag) {
        constexpr int M = decltype(modeTag)::value;
        RunParallelRows(ctx.outH, totalPix, [&](int tid, int y0, int y1) {
            auto* hPtr = ToRGB8 ? &threadHists[static_cast<size_t>(tid)] : nullptr;
            DevelopBand<M, DoSat, ToRGB8>(ctx, y0, y1, dstVoid, hPtr);
        });
    };

    switch (srMode) {
        case SR_S_ONLY: runMode(std::integral_constant<int, SR_S_ONLY>{}); break;
        case SR_R_ONLY: runMode(std::integral_constant<int, SR_R_ONLY>{}); break;
        case SR_SIMPLE: runMode(std::integral_constant<int, SR_SIMPLE>{}); break;
        case SR_TYPE1:  runMode(std::integral_constant<int, SR_TYPE1>{});  break;
        case SR_TYPE2:  runMode(std::integral_constant<int, SR_TYPE2>{});  break;
        case SR_LINEAR: runMode(std::integral_constant<int, SR_LINEAR>{}); break;
        case SR_EASY:
        default:        runMode(std::integral_constant<int, SR_EASY>{});   break;
    }

    if constexpr (ToRGB8) {
        if (mergedHist) {
            for (auto& ch : *mergedHist) ch.fill(0);
            for (const auto& th : threadHists) {
                for (int c = 0; c < 4; ++c) {
                    for (int i = 0; i < 256; ++i) (*mergedHist)[c][i] += th[c][i];
                }
            }
        }
    }
}

} // namespace

void RawEngine::ExtractDevelopedRGB16(std::vector<uint16_t>& outRgb, int& outW, int& outH,
                                      const CropRect* crop) const {
    if (m_imgWidth <= 0 || m_imgHeight <= 0 || m_linearRgb16.empty()) {
        outRgb.clear(); outW = outH = 0; return;
    }

    int rot = params.rotate;
    int fullW = (rot == 1 || rot == 2) ? m_imgHeight : m_imgWidth;
    int fullH = (rot == 1 || rot == 2) ? m_imgWidth  : m_imgHeight;

    int x0 = 0, y0 = 0, x1 = fullW, y1 = fullH;
    if (crop && crop->Valid()) {
        x0 = std::clamp(crop->x0, 0, fullW - 1);
        y0 = std::clamp(crop->y0, 0, fullH - 1);
        x1 = std::clamp(crop->x1, x0 + 1, fullW);
        y1 = std::clamp(crop->y1, y0 + 1, fullH);
    }

    outW = x1 - x0;
    outH = y1 - y0;
    outRgb.resize(static_cast<size_t>(outW) * outH * 3);

    float wr, wg, wb;
    ComputeWBMultipliers(wr, wg, wb);
    const bool hasSR = (m_sensorType == SENSOR_SUPERCCD_SR &&
                        m_linearRgb16R.size() == m_linearRgb16.size());
    const int srMode = hasSR ? params.typeSR : SR_S_ONLY;
    const bool doSat = (std::fabs(params.saturation - 1.0f) > 0.001f);

    DevelopContext ctx{};
    ctx.srcS       = m_linearRgb16.data();
    ctx.srcR       = hasSR ? m_linearRgb16R.data() : nullptr;
    ctx.powTable16 = m_powTable16;
    ctx.powTable8  = m_powTable8;
    ctx.srGammaLut = m_srGammaLut;
    ctx.srLumPowLut = m_srLumPowLut;
    ctx.imgW       = m_imgWidth;
    ctx.imgH       = m_imgHeight;
    ctx.rot        = rot;
    ctx.x0         = x0;
    ctx.y0         = y0;
    ctx.outW       = outW;
    ctx.outH       = outH;
    ctx.wrFix      = static_cast<uint32_t>(std::clamp(wr, 0.0f, 15.99f) * 4096.0f + 0.5f);
    ctx.wgFix      = static_cast<uint32_t>(std::clamp(wg, 0.0f, 15.99f) * 4096.0f + 0.5f);
    ctx.wbFix      = static_cast<uint32_t>(std::clamp(wb, 0.0f, 15.99f) * 4096.0f + 0.5f);
    ctx.srM        = params.mixSR;
    ctx.srN        = params.gammaSR2;
    ctx.satFix     = static_cast<int>(params.saturation * 256.0f + 0.5f);

    if (doSat) DispatchDevelopSR<true, false>(srMode, ctx, outRgb.data(), nullptr);
    else       DispatchDevelopSR<false, false>(srMode, ctx, outRgb.data(), nullptr);
}

void RawEngine::DevelopPreview() {
    if (m_imgWidth <= 0 || m_imgHeight <= 0 || m_linearRgb16.empty()) return;
    auto t0 = std::chrono::steady_clock::now();
    Notify("Make preview", 70);

    BuildPowTable();
    BuildSRLuts();

    int rot = params.rotate;
    m_outWidth  = (rot == 1 || rot == 2) ? m_imgHeight : m_imgWidth;
    m_outHeight = (rot == 1 || rot == 2) ? m_imgWidth  : m_imgHeight;
    m_rgb8.resize(static_cast<size_t>(m_outWidth) * m_outHeight * 3);

    float wr, wg, wb;
    ComputeWBMultipliers(wr, wg, wb);
    const bool hasSR = (m_sensorType == SENSOR_SUPERCCD_SR &&
                        m_linearRgb16R.size() == m_linearRgb16.size());
    const int srMode = hasSR ? params.typeSR : SR_S_ONLY;
    const bool doSat = (std::fabs(params.saturation - 1.0f) > 0.001f);

    DevelopContext ctx{};
    ctx.srcS       = m_linearRgb16.data();
    ctx.srcR       = hasSR ? m_linearRgb16R.data() : nullptr;
    ctx.powTable16 = m_powTable16;
    ctx.powTable8  = m_powTable8;
    ctx.srGammaLut = m_srGammaLut;
    ctx.srLumPowLut = m_srLumPowLut;
    ctx.imgW       = m_imgWidth;
    ctx.imgH       = m_imgHeight;
    ctx.rot        = rot;
    ctx.x0         = 0;
    ctx.y0         = 0;
    ctx.outW       = m_outWidth;
    ctx.outH       = m_outHeight;
    ctx.wrFix      = static_cast<uint32_t>(std::clamp(wr, 0.0f, 15.99f) * 4096.0f + 0.5f);
    ctx.wgFix      = static_cast<uint32_t>(std::clamp(wg, 0.0f, 15.99f) * 4096.0f + 0.5f);
    ctx.wbFix      = static_cast<uint32_t>(std::clamp(wb, 0.0f, 15.99f) * 4096.0f + 0.5f);
    ctx.srM        = params.mixSR;
    ctx.srN        = params.gammaSR2;
    ctx.satFix     = static_cast<int>(params.saturation * 256.0f + 0.5f);

    if (doSat) DispatchDevelopSR<true, true>(srMode, ctx, m_rgb8.data(), &m_hist);
    else       DispatchDevelopSR<false, true>(srMode, ctx, m_rgb8.data(), &m_hist);

    auto t1 = std::chrono::steady_clock::now();
    m_lastDevelopSec = std::chrono::duration<double>(t1 - t0).count();
    Notify("Ready", 100);
}

bool RawEngine::SamplePixel(int px, int py, uint8_t& r, uint8_t& g, uint8_t& b) const {
    if (px < 0 || py < 0 || px >= m_outWidth || py >= m_outHeight || m_rgb8.empty()) return false;
    size_t idx = (static_cast<size_t>(py) * m_outWidth + px) * 3;
    r = m_rgb8[idx + 0];
    g = m_rgb8[idx + 1];
    b = m_rgb8[idx + 2];
    return true;
}

bool RawEngine::PickSpotWB(int px, int py) {
    if (px < 0 || py < 0 || px >= m_outWidth || py >= m_outHeight || m_linearRgb16.empty()) return false;
    int sx = px, sy = py;
    if (params.rotate == 1)      { sx = py; sy = (m_imgHeight - 1) - px; }
    else if (params.rotate == 2) { sx = (m_imgWidth - 1) - py; sy = px; }
    if (sx < 0 || sy < 0 || sx >= m_imgWidth || sy >= m_imgHeight) return false;

    size_t idx = (static_cast<size_t>(sy) * m_imgWidth + sx) * 3;
    float r = std::max(1.0f, static_cast<float>(m_linearRgb16[idx + 0]));
    float g = std::max(1.0f, static_cast<float>(m_linearRgb16[idx + 1]));
    float b = std::max(1.0f, static_cast<float>(m_linearRgb16[idx + 2]));
    params.spotWB[0] = std::clamp(g / r, 0.25f, 4.5f);
    params.spotWB[1] = 1.0f;
    params.spotWB[2] = std::clamp(g / b, 0.25f, 4.5f);
    params.whiteBalance = 11;
    DevelopPreview();
    return true;
}

void RawEngine::ConstrainCropAspect(CropRect& rc, CropAspect aspect, int maxW, int maxH) {
    if (aspect == ASPECT_FREE || !rc.Valid()) return;
    int w = rc.x1 - rc.x0;
    int h = rc.y1 - rc.y0;
    switch (aspect) {
        case ASPECT_4_3:   h = (w * 3) / 4;   break;
        case ASPECT_3_2:   h = (w * 2) / 3;   break;
        case ASPECT_16_9:  h = (w * 9) / 16;  break;
        case ASPECT_16_10: h = (w * 10) / 16; break;
        case ASPECT_1_1:   h = w;             break;
        case ASPECT_14_10: h = (w * 10) / 14; break;
        case ASPECT_10_8:  h = (w * 8) / 10;  break;
        default: break;
    }
    if (maxH > 0 && rc.y0 + h > maxH) {
        int availH = maxH - rc.y0;
        if (h > 0) w = (availH * w) / h;
        h = availH;
    }
    if (maxW > 0 && rc.x0 + w > maxW) w = maxW - rc.x0;
    rc.x1 = rc.x0 + std::max(1, w);
    rc.y1 = rc.y0 + std::max(1, h);
}

bool RawEngine::SavePreset(const std::string& path) const {
    std::ofstream out(path);
    if (!out) return false;
    out << "[RawPreset]\n"
        << "FileName=" << m_filePath << "\n"
        << "version=" << params.version << "\n"
        << "whiteBalance=" << params.whiteBalance << "\n"
        << "gamma=" << params.gamma << "\n"
        << "contrast=" << params.contrast << "\n"
        << "brightness=" << params.brightness << "\n"
        << "saturation=" << params.saturation << "\n"
        << "sharpness=" << params.sharpness << "\n"
        << "rotate=" << params.rotate << "\n"
        << "wbTempt=" << params.wbTemp << "\n"
        << "sensitize=" << params.sensitize << "\n"
        << "gammaSR=" << params.gammaSR << "\n"
        << "gammaSR2=" << params.gammaSR2 << "\n"
        << "mixSR=" << params.mixSR << "\n"
        << "typeSR=" << params.typeSR << "\n"
        << "WBfineTuneR=" << params.wbFineTuneR << "\n"
        << "WBfineTuneG=" << params.wbFineTuneG << "\n"
        << "WBfineTuneB=" << params.wbFineTuneB << "\n"
        << "bGammaLog=" << (params.gammaLog ? 1 : 0) << "\n"
        << "bFreeCurve=" << (params.freeCurve ? 1 : 0) << "\n";
    return true;
}

bool RawEngine::LoadPreset(const std::string& path) {
    auto kv = ReadIniFile(path);
    if (kv.empty()) return false;
    auto getI = [&](const char* k, int def) { return kv.count(k) ? std::atoi(kv[k].c_str()) : def; };
    auto getF = [&](const char* k, float def) { return kv.count(k) ? static_cast<float>(std::atof(kv[k].c_str())) : def; };

    params.version      = getI("version", 47);
    params.whiteBalance = getI("whiteBalance", 0);
    params.gamma        = getF("gamma", 2.2f);
    params.contrast     = getF("contrast", 1.0f);
    params.brightness   = getF("brightness", 0.0f);
    params.saturation   = getF("saturation", 1.0f);
    params.sharpness    = getI("sharpness", 1);
    params.rotate       = getI("rotate", 0);
    params.wbTemp       = getI("wbTempt", 5500);
    params.sensitize    = getF("sensitize", 0.0f);
    params.gammaSR      = getF("gammaSR", 2.2f);
    params.gammaSR2     = getF("gammaSR2", 1.0f);
    params.mixSR        = getF("mixSR", 0.5f);
    params.typeSR       = getI("typeSR", SR_EASY);
    params.wbFineTuneR  = getF("WBfineTuneR", 1.0f);
    params.wbFineTuneG  = getF("WBfineTuneG", 1.0f);
    params.wbFineTuneB  = getF("WBfineTuneB", 1.0f);
    params.gammaLog     = getI("bGammaLog", 0) != 0;
    params.freeCurve    = getI("bFreeCurve", 0) != 0;
    DevelopPreview();
    return true;
}

bool RawEngine::SaveWB(const std::string& path) const {
    std::ofstream out(path);
    if (!out) return false;
    out << "[WhiteBalance]\nR=" << params.spotWB[0]
        << "\nG=" << params.spotWB[1]
        << "\nB=" << params.spotWB[2] << "\n";
    return true;
}

bool RawEngine::LoadWB(const std::string& path) {
    auto kv = ReadIniFile(path);
    if (kv.empty()) return false;
    if (kv.count("R")) params.spotWB[0] = static_cast<float>(std::atof(kv["R"].c_str()));
    if (kv.count("G")) params.spotWB[1] = static_cast<float>(std::atof(kv["G"].c_str()));
    if (kv.count("B")) params.spotWB[2] = static_cast<float>(std::atof(kv["B"].c_str()));
    params.whiteBalance = 11;
    DevelopPreview();
    return true;
}

bool RawEngine::SaveCrop(const std::string& path, const CropRect& crop) const {
    std::ofstream out(path);
    if (!out) return false;
    out << "[CropFrame]\nCropSelect0=" << crop.x0
        << "\nCropSelect0L=" << crop.y0
        << "\nCropSelect1=" << crop.x1
        << "\nCropSelect1L=" << crop.y1 << "\n";
    return true;
}

bool RawEngine::LoadCrop(const std::string& path, CropRect& outCrop) const {
    auto kv = ReadIniFile(path);
    if (!kv.count("CropSelect0") || !kv.count("CropSelect1")) return false;
    outCrop.x0 = std::atoi(kv["CropSelect0"].c_str());
    outCrop.y0 = std::atoi(kv["CropSelect0L"].c_str());
    outCrop.x1 = std::atoi(kv["CropSelect1"].c_str());
    outCrop.y1 = std::atoi(kv["CropSelect1L"].c_str());
    return outCrop.Valid();
}

bool RawEngine::WriteTIFF(const std::string& path, int bpp, const CropRect* crop) const {
    std::vector<uint16_t> rgb16;
    int w = 0, h = 0;
    ExtractDevelopedRGB16(rgb16, w, h, crop);
    if (w <= 0 || h <= 0) return false;

    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;

    const uint32_t bytesPerSample = (bpp == 16) ? 2 : 1;
    const uint32_t imgBytes = static_cast<uint32_t>(w) * static_cast<uint32_t>(h) * 3 * bytesPerSample;
    const uint8_t hdr[8] = { 'I', 'I', 42, 0, 8, 0, 0, 0 };
    std::fwrite(hdr, 1, 8, fp);

    struct TiffTag { uint16_t tag, type; uint32_t count, val; };
    const uint16_t nTags = 10;
    const uint32_t bpsOff = 8 + 2 + nTags * 12 + 4;
    const uint32_t dataOff = bpsOff + 6;
    const TiffTag tags[10] = {
        { 256, 4, 1, static_cast<uint32_t>(w) },
        { 257, 4, 1, static_cast<uint32_t>(h) },
        { 258, 3, 3, bpsOff },
        { 259, 3, 1, 1 },
        { 262, 3, 1, 2 },
        { 273, 4, 1, dataOff },
        { 277, 3, 1, 3 },
        { 278, 4, 1, static_cast<uint32_t>(h) },
        { 279, 4, 1, imgBytes },
        { 284, 3, 1, 1 },
    };
    std::fwrite(&nTags, 2, 1, fp);
    std::fwrite(tags, sizeof(TiffTag), nTags, fp);
    uint32_t nextIfd = 0;
    std::fwrite(&nextIfd, 4, 1, fp);
    uint16_t bps[3] = { static_cast<uint16_t>(bpp), static_cast<uint16_t>(bpp), static_cast<uint16_t>(bpp) };
    std::fwrite(bps, 2, 3, fp);

    if (bpp == 16) {
        std::fwrite(rgb16.data(), 2, rgb16.size(), fp);
    } else {
        std::vector<uint8_t> rgb8(rgb16.size());
        for (size_t i = 0; i < rgb16.size(); ++i) rgb8[i] = static_cast<uint8_t>(rgb16[i] >> 8);
        std::fwrite(rgb8.data(), 1, rgb8.size(), fp);
    }
    std::fclose(fp);
    return true;
}

bool RawEngine::WritePSD(const std::string& path, int bpp, const CropRect* crop) const {
    std::vector<uint16_t> rgb16;
    int w = 0, h = 0;
    ExtractDevelopedRGB16(rgb16, w, h, crop);
    if (w <= 0 || h <= 0) return false;

    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;

    std::fwrite("8BPS", 1, 4, fp);
    uint16_t ver = Swap16(1);                        std::fwrite(&ver, 2, 1, fp);
    uint8_t zeros[6] = {};                           std::fwrite(zeros, 1, 6, fp);
    uint16_t ch = Swap16(3);                         std::fwrite(&ch, 2, 1, fp);
    uint32_t hBE = Swap32(static_cast<uint32_t>(h)); std::fwrite(&hBE, 4, 1, fp);
    uint32_t wBE = Swap32(static_cast<uint32_t>(w)); std::fwrite(&wBE, 4, 1, fp);
    uint16_t dep = Swap16(static_cast<uint16_t>(bpp)); std::fwrite(&dep, 2, 1, fp);
    uint16_t mod = Swap16(3);                        std::fwrite(&mod, 2, 1, fp);

    uint32_t zero32 = 0;
    std::fwrite(&zero32, 4, 1, fp);
    std::fwrite(&zero32, 4, 1, fp);
    std::fwrite(&zero32, 4, 1, fp);
    uint16_t comp = 0;
    std::fwrite(&comp, 2, 1, fp);

    size_t npix = static_cast<size_t>(w) * h;
    if (bpp == 16) {
        std::vector<uint16_t> plane(npix);
        for (int c = 0; c < 3; ++c) {
            for (size_t i = 0; i < npix; ++i) plane[i] = Swap16(rgb16[i * 3 + c]);
            std::fwrite(plane.data(), 2, npix, fp);
        }
    } else {
        std::vector<uint8_t> plane(npix);
        for (int c = 0; c < 3; ++c) {
            for (size_t i = 0; i < npix; ++i) plane[i] = static_cast<uint8_t>(rgb16[i * 3 + c] >> 8);
            std::fwrite(plane.data(), 1, npix, fp);
        }
    }
    std::fclose(fp);
    return true;
}

bool RawEngine::WriteJPEG(const std::string& path, int quality, bool progressive,
                          const CropRect* crop) const {
    std::vector<uint16_t> rgb16;
    int w = 0, h = 0;
    ExtractDevelopedRGB16(rgb16, w, h, crop);
    if (w <= 0 || h <= 0) return false;

    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;

    jpeg_compress_struct cinfo{};
    jpeg_error_mgr jerr{};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    jpeg_stdio_dest(&cinfo, fp);

    cinfo.image_width      = static_cast<JDIMENSION>(w);
    cinfo.image_height     = static_cast<JDIMENSION>(h);
    cinfo.input_components = 3;
    cinfo.in_color_space   = JCS_RGB;

    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, std::clamp(quality, 1, 100), TRUE);
    if (progressive) jpeg_simple_progression(&cinfo);
    jpeg_start_compress(&cinfo, TRUE);

    const auto& exifRaw = m_exif.RawExifBlock();
    if (!exifRaw.empty() && exifRaw.size() <= 65533) {
        jpeg_write_marker(&cinfo, JPEG_APP0 + 1, exifRaw.data(), static_cast<unsigned int>(exifRaw.size()));
    }

    std::vector<uint8_t> row(static_cast<size_t>(w) * 3);
    for (int y = 0; y < h; ++y) {
        const uint16_t* src = &rgb16[static_cast<size_t>(y) * w * 3];
        for (int i = 0; i < w * 3; ++i) row[i] = static_cast<uint8_t>(src[i] >> 8);
        JSAMPROW rp = row.data();
        jpeg_write_scanlines(&cinfo, &rp, 1);
    }

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    std::fclose(fp);
    return true;
}

bool RawEngine::ExportImage(const std::string& path, OutputFormat fmt, int jpegQuality,
                            bool jpegProgressive, const CropRect* crop) const {
    switch (fmt) {
        case OUT_PSD_16:  return WritePSD(path, 16, crop);
        case OUT_PSD_8:   return WritePSD(path, 8, crop);
        case OUT_TIFF_16: return WriteTIFF(path, 16, crop);
        case OUT_TIFF_8:  return WriteTIFF(path, 8, crop);
        case OUT_JPEG:    return WriteJPEG(path, jpegQuality, jpegProgressive, crop);
    }
    return false;
}

} // namespace s3s5proraw
