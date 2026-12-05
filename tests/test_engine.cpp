// test_engine.cpp : End-to-end verification of FinePix S3 Pro / S5 Pro SuperCCD SR parsing, EXIF, WB, and export
#include "RawEngine.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <vector>

#define REQUIRE(cond) do { \
    if (!(cond)) { \
        std::cerr << "TEST FAILED at line " << __LINE__ << ": " #cond << "\n"; \
        return 1; \
    } \
} while (0)

static void WriteBE16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v >> 8));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}
static void WriteBE32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}
static void WriteLE16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>(v >> 8));
}
static void WriteLE32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

static bool CheckMagic(const std::string& path, const uint8_t* magic, size_t n) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::vector<uint8_t> buf(n);
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(n));
    return in.gcount() == static_cast<std::streamsize>(n) && std::memcmp(buf.data(), magic, n) == 0;
}

// Construct a realistic FinePix S3 Pro .RAF (2176x1444 stride, L=16 R=18 T=2 B=2 -> 2142x1440 active)
// with neutral mid-gray card + EXIF + WB tag 0x2FF0 (R_gain=2.0, B_gain=1.5)
static bool CreateS3ProNeutralRaf(const std::string& path) {
    const int strideW = 2176, H = 1444;
    const uint16_t black = 64;

    std::vector<uint8_t> jpeg;
    jpeg.insert(jpeg.end(), { 0xFF, 0xD8, 0xFF, 0xE1, 0x00, 0x80 });
    const char exifHdr[6] = { 'E', 'x', 'i', 'f', 0, 0 };
    jpeg.insert(jpeg.end(), exifHdr, exifHdr + 6);
    jpeg.insert(jpeg.end(), { 'I', 'I', 42, 0, 8, 0, 0, 0 });
    WriteLE16(jpeg, 2);
    WriteLE16(jpeg, 0x0110); WriteLE16(jpeg, 2); WriteLE32(jpeg, 14); WriteLE32(jpeg, 38);
    WriteLE16(jpeg, 0x8827); WriteLE16(jpeg, 3); WriteLE32(jpeg, 1);  WriteLE32(jpeg, 200);
    WriteLE32(jpeg, 0);
    const char modelStr[14] = "FinePix S3Pro";
    jpeg.insert(jpeg.end(), modelStr, modelStr + 14);

    // tag 0x0100: H=1444, W=4352 (interleaved 2 * 2176)
    // tag 0x2FF0: G1=300, R=600 (R_gain=2.0), G2=300, B=450 (B_gain=1.5)
    std::vector<uint8_t> meta;
    WriteBE32(meta, 2);
    WriteBE16(meta, 0x0100); WriteBE16(meta, 4); WriteBE16(meta, H); WriteBE16(meta, strideW * 2);
    WriteBE16(meta, 0x2FF0); WriteBE16(meta, 8);
    WriteBE16(meta, 300); WriteBE16(meta, 600); WriteBE16(meta, 300); WriteBE16(meta, 450);

    const size_t singleBytes = static_cast<size_t>(strideW) * H * 4;
    std::vector<uint8_t> cfa(singleBytes * 2, 0);
    auto fillNeutral = [&](uint8_t* ptr, uint16_t rDelta, uint16_t gDelta, uint16_t bDelta) {
        for (int y = 0; y < H; ++y) {
            uint8_t* row = ptr + static_cast<size_t>(y) * strideW * 4;
            const bool borderY = (y < 2 || y >= H - 2);
            for (int x = 0; x < strideW; ++x) {
                bool isBorder = borderY || (x < 16 || x >= strideW - 18);
                uint16_t rRaw = isBorder ? black : static_cast<uint16_t>(black + rDelta);
                uint16_t gRaw = isBorder ? black : static_cast<uint16_t>(black + gDelta);
                uint16_t bRaw = isBorder ? black : static_cast<uint16_t>(black + bDelta);
                if (x == 17 && y == 2) { rRaw = gRaw = bRaw = 12000; } // ensures 14-bit white point (16383)
                int ax = x - 16, ay = y - 2;
                uint16_t rbVal = ((ax + ay) & 1) ? bRaw : rRaw;
                row[x * 4 + 0] = rbVal & 0xFF; row[x * 4 + 1] = rbVal >> 8;
                row[x * 4 + 2] = gRaw  & 0xFF; row[x * 4 + 3] = gRaw  >> 8;
            }
        }
    };
    fillNeutral(cfa.data(), 2000, 4000, 2667);                // S-frame mid-gray
    fillNeutral(cfa.data() + singleBytes, 500, 1000, 667);    // R-frame (1/4 sensitivity)

    const uint32_t hdrLen  = 0x90;
    const uint32_t jpegOff = hdrLen;
    const uint32_t metaOff = jpegOff + static_cast<uint32_t>(jpeg.size());
    const uint32_t cfaOff  = metaOff + static_cast<uint32_t>(meta.size());

    std::vector<uint8_t> raf(hdrLen, 0);
    std::memcpy(raf.data(), "FUJIFILMCCD-RAW ", 16);
    std::memcpy(raf.data() + 0x10, "0201", 4);
    std::memcpy(raf.data() + 0x18, "2001", 4);
    std::memcpy(raf.data() + 0x1C, "FinePix S3Pro", 13);
    auto wbe32 = [&](size_t o, uint32_t v) {
        raf[o+0] = (v >> 24) & 0xFF; raf[o+1] = (v >> 16) & 0xFF;
        raf[o+2] = (v >> 8) & 0xFF;  raf[o+3] = v & 0xFF;
    };
    wbe32(0x54, jpegOff); wbe32(0x58, static_cast<uint32_t>(jpeg.size()));
    wbe32(0x5C, metaOff); wbe32(0x60, static_cast<uint32_t>(meta.size()));
    wbe32(0x64, cfaOff);  wbe32(0x68, static_cast<uint32_t>(cfa.size()));

    raf.insert(raf.end(), jpeg.begin(), jpeg.end());
    raf.insert(raf.end(), meta.begin(), meta.end());
    raf.insert(raf.end(), cfa.begin(), cfa.end());

    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(raf.data()), static_cast<std::streamsize>(raf.size()));
    return out.good();
}

int main() {
    // 1. FinePix S3 Pro dual-frame SR: neutrality, optical-black crop, EXIF, presets, export
    {
        const std::string rafPath = "/tmp/s3s5proraw_s3pro_test.raf";
        REQUIRE(CreateS3ProNeutralRaf(rafPath));

        s3s5proraw::RawEngine eng;
        std::string err;
        REQUIRE(eng.LoadRawFile(rafPath, &err));
        REQUIRE(eng.HasImage());
        REQUIRE(eng.HasSRData());
        REQUIRE(eng.GetCameraModel() == s3s5proraw::CAM_S3PRO);
        REQUIRE(eng.PreviewWidth() == 2142 && eng.PreviewHeight() == 1440);
        REQUIRE(eng.Exif().isoSpeed == 200.0f);

        // Verify mid-gray neutrality (S-only: linear 4000/16319 = 0.245 -> gamma 2.2 -> ~135)
        eng.params.typeSR = s3s5proraw::SR_S_ONLY;
        eng.DevelopPreview();
        uint8_t r = 0, g = 0, b = 0;
        REQUIRE(eng.SamplePixel(1070, 720, r, g, b));
        std::cout << "S3Pro center mid-gray card RGB = (" << int(r) << ", " << int(g) << ", " << int(b) << ")\n";
        REQUIRE(r >= 120 && r <= 150);
        REQUIRE(std::abs(int(r) - int(g)) <= 2);
        REQUIRE(std::abs(int(b) - int(g)) <= 2);

        // Edge pixel (0, 720) must match interior (no pink/magenta border artifact!)
        uint8_t rEdge = 0, gEdge = 0, bEdge = 0;
        REQUIRE(eng.SamplePixel(0, 720, rEdge, gEdge, bEdge));
        REQUIRE(std::abs(int(rEdge) - int(r)) <= 2 && std::abs(int(bEdge) - int(b)) <= 2);

        s3s5proraw::CropRect crop{ 100, 100, 500, 460 };
        s3s5proraw::RawEngine::ConstrainCropAspect(crop, s3s5proraw::ASPECT_4_3, 2142, 1440);
        REQUIRE(crop.Width() == 400 && crop.Height() == 300);

        eng.params.gamma = 1.8f;
        eng.params.sensitize = 0.5f;
        REQUIRE(eng.SavePreset("/tmp/s3s5proraw_unit_test.ini"));
        eng.ResetParameters();
        REQUIRE(eng.LoadPreset("/tmp/s3s5proraw_unit_test.ini"));
        REQUIRE(eng.params.gamma > 1.79f && eng.params.gamma < 1.81f);

        REQUIRE(eng.ExportImage("/tmp/s3s5proraw_unit_test.tif", s3s5proraw::OUT_TIFF_16, 95, false, &crop));
        REQUIRE(eng.ExportImage("/tmp/s3s5proraw_unit_test.psd", s3s5proraw::OUT_PSD_16,  95, false, &crop));
        REQUIRE(eng.ExportImage("/tmp/s3s5proraw_unit_test.jpg", s3s5proraw::OUT_JPEG,    92, true,  &crop));

        const uint8_t tiffMagic[4] = { 'I', 'I', 42, 0 };
        const uint8_t psdMagic[4]  = { '8', 'B', 'P', 'S' };
        const uint8_t jpgMagic[3]  = { 0xFF, 0xD8, 0xFF };
        REQUIRE(CheckMagic("/tmp/s3s5proraw_unit_test.tif", tiffMagic, 4));
        REQUIRE(CheckMagic("/tmp/s3s5proraw_unit_test.psd", psdMagic, 4));
        REQUIRE(CheckMagic("/tmp/s3s5proraw_unit_test.jpg", jpgMagic, 3));
    }

    // 2. FinePix S5 Pro dual-frame SR (hdr->cfaLength records S-frame only while R-frame follows)
    {
        const int strideW = 2176, H = 1444;
        const size_t singleBytes = static_cast<size_t>(strideW) * H * 4;
        std::vector<uint8_t> cfa(singleBytes * 2, 0);
        auto fillFrame = [&](uint8_t* ptr, uint16_t val) {
            for (int y = 0; y < H; ++y) {
                uint8_t* row = ptr + static_cast<size_t>(y) * strideW * 4;
                for (int x = 0; x < strideW; ++x) {
                    bool isBorder = (x < 16 || x >= strideW - 18 || y < 2 || y >= H - 2);
                    uint16_t v = isBorder ? 220 : val;
                    row[x * 4 + 0] = v & 0xFF; row[x * 4 + 1] = v >> 8;
                    row[x * 4 + 2] = v & 0xFF; row[x * 4 + 3] = v >> 8;
                }
            }
        };
        fillFrame(cfa.data(), 11220);
        fillFrame(cfa.data() + singleBytes, 2220);

        const uint32_t hdrLen = 0x90;
        std::vector<uint8_t> raf(hdrLen, 0);
        std::memcpy(raf.data(), "FUJIFILMCCD-RAW ", 16);
        std::memcpy(raf.data() + 0x10, "0201", 4);
        std::memcpy(raf.data() + 0x18, "2101", 4);
        std::memcpy(raf.data() + 0x1C, "FinePix S5Pro", 13);
        auto wbe32 = [&](size_t o, uint32_t v) {
            raf[o+0] = (v >> 24) & 0xFF; raf[o+1] = (v >> 16) & 0xFF;
            raf[o+2] = (v >> 8) & 0xFF;  raf[o+3] = v & 0xFF;
        };
        wbe32(0x54, hdrLen); wbe32(0x58, 0);
        wbe32(0x5C, hdrLen); wbe32(0x60, 0);
        wbe32(0x64, hdrLen); wbe32(0x68, static_cast<uint32_t>(singleBytes)); // ONLY S-frame length!
        raf.insert(raf.end(), cfa.begin(), cfa.end());
        std::ofstream out("/tmp/s3s5proraw_s5pro_test.raf", std::ios::binary);
        out.write(reinterpret_cast<const char*>(raf.data()), static_cast<std::streamsize>(raf.size()));
        out.close();

        s3s5proraw::RawEngine s5;
        REQUIRE(s5.LoadRawFile("/tmp/s3s5proraw_s5pro_test.raf"));
        REQUIRE(s5.GetCameraModel() == s3s5proraw::CAM_S5PRO);
        REQUIRE(s5.HasSRData());
        REQUIRE(s5.PreviewWidth() == 2142 && s5.PreviewHeight() == 1440);
        uint8_t rs, gs, bs, rr, gr, br;
        s5.params.typeSR = s3s5proraw::SR_S_ONLY; s5.DevelopPreview();
        REQUIRE(s5.SamplePixel(1000, 700, rs, gs, bs));
        s5.params.typeSR = s3s5proraw::SR_R_ONLY; s5.DevelopPreview();
        REQUIRE(s5.SamplePixel(1000, 700, rr, gr, br));
        s5.params.typeSR = s3s5proraw::SR_TYPE1; s5.params.mixSR = 0.5f; s5.DevelopPreview();
        double tSR1 = s5.LastDevelopSeconds() * 1000.0;
        s5.params.mixSR = 0.6f; s5.DevelopPreview();
        double tSR2 = s5.LastDevelopSeconds() * 1000.0;

        // Exercise all 7 SR modes, saturation, and 90-degree rotations
        for (int m = 0; m < 7; ++m) {
            s5.params.typeSR = m;
            s5.DevelopPreview();
            uint8_t mr = 0, mg = 0, mb = 0;
            REQUIRE(s5.SamplePixel(1000, 700, mr, mg, mb));
        }
        s5.params.typeSR = s3s5proraw::SR_EASY;
        s5.params.saturation = 1.4f;
        s5.params.rotate = 1;
        s5.DevelopPreview();
        REQUIRE(s5.PreviewWidth() == 1440 && s5.PreviewHeight() == 2142);
        s5.params.rotate = 2;
        s5.DevelopPreview();
        REQUIRE(s5.PreviewWidth() == 1440 && s5.PreviewHeight() == 2142);
        std::cout << "S5Pro SR test: 2142x1440"
                  << " S-only=" << int(gs) << ", R-only=" << int(gr)
                  << " (SR_TYPE1 develop=" << tSR1 << "ms / " << tSR2 << "ms)\n";
        REQUIRE(gs > gr + 50);

        // 3. S5 Pro 100% DR single-frame R-synthesis ("2101", 1 frame -> R = S >> 4)
        std::ofstream out100("/tmp/s3s5proraw_s5pro_100dr.raf", std::ios::binary);
        out100.write(reinterpret_cast<const char*>(raf.data()),
                     static_cast<std::streamsize>(hdrLen + singleBytes));
        out100.close();
        s3s5proraw::RawEngine s5_100;
        REQUIRE(s5_100.LoadRawFile("/tmp/s3s5proraw_s5pro_100dr.raf"));
        REQUIRE(s5_100.HasSRData());
        REQUIRE(s5_100.PreviewWidth() == 2142 && s5_100.PreviewHeight() == 1440);
    }

    // 4. Reject non-S3/S5 Pro camera RAFs cleanly
    {
        std::vector<uint8_t> other(0x90 + 1024, 0);
        std::memcpy(other.data(), "FUJIFILMCCD-RAW ", 16);
        std::memcpy(other.data() + 0x10, "0201", 4);
        std::memcpy(other.data() + 0x18, "9999", 4);
        std::memcpy(other.data() + 0x1C, "FinePix X100", 12);
        other[0x67] = 0x90;
        std::ofstream out("/tmp/s3s5proraw_other.raf", std::ios::binary);
        out.write(reinterpret_cast<const char*>(other.data()), static_cast<std::streamsize>(other.size()));
        out.close();

        s3s5proraw::RawEngine rej;
        std::string err;
        REQUIRE(!rej.LoadRawFile("/tmp/s3s5proraw_other.raf", &err));
        REQUIRE(err.find("Unsupported camera model") != std::string::npos);
    }

    std::cout << "ALL TESTS PASSED: FinePix S3 Pro + S5 Pro SuperCCD SR + Margins + Neutral WB + Export\n";
    return 0;
}
