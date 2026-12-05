// test_engine.cpp : End-to-end verification of SuperCCD RAF parsing, EXIF, WB neutrality, and export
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

// Construct a realistic SuperCCD HR .RAF in interleaved (R/B, G) 14-bit format
static bool CreateSuperCcdRaf(const std::string& path) {
    const int W = 64, H = 48;

    std::vector<uint8_t> jpeg;
    jpeg.insert(jpeg.end(), { 0xFF, 0xD8, 0xFF, 0xE1, 0x00, 0x80 });
    const char exifHdr[6] = { 'E', 'x', 'i', 'f', 0, 0 };
    jpeg.insert(jpeg.end(), exifHdr, exifHdr + 6);
    jpeg.insert(jpeg.end(), { 'I', 'I', 42, 0, 8, 0, 0, 0 });
    WriteLE16(jpeg, 2);
    WriteLE16(jpeg, 0x0110); WriteLE16(jpeg, 2); WriteLE32(jpeg, 14); WriteLE32(jpeg, 38);
    WriteLE16(jpeg, 0x8827); WriteLE16(jpeg, 3); WriteLE32(jpeg, 1);  WriteLE32(jpeg, 200);
    WriteLE32(jpeg, 0);
    const char modelStr[14] = "FinePix S9999";
    jpeg.insert(jpeg.end(), modelStr, modelStr + 14);

    // tag 0x0100: H=48, W=128 (interleaved SuperCCD: 2 * 64)
    // tag 0x2FF0: G1=300, R=600 (R_gain=2.0), G2=300, B=450 (B_gain=1.5)
    std::vector<uint8_t> meta;
    WriteBE32(meta, 2);
    WriteBE16(meta, 0x0100); WriteBE16(meta, 4); WriteBE16(meta, H); WriteBE16(meta, W * 2);
    WriteBE16(meta, 0x2FF0); WriteBE16(meta, 8);
    WriteBE16(meta, 300); WriteBE16(meta, 600); WriteBE16(meta, 300); WriteBE16(meta, 450);

    // Raw 14-bit interleaved SuperCCD payload:
    //   (0,0) = black (64), (1,0) = highlight (12000 -> forces 14-bit white point 16383)
    //   interior = mid-gray card: G=4064 (4000 above black), R=2064 (2000*2.0=4000), B=2731 (2667*1.5=4000)
    std::vector<uint8_t> cfa;
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            uint16_t black = 64;
            uint16_t rRaw = static_cast<uint16_t>(black + 2000);
            uint16_t gRaw = static_cast<uint16_t>(black + 4000);
            uint16_t bRaw = static_cast<uint16_t>(black + 2667);
            if (x == 0 && y == 0)      { rRaw = gRaw = bRaw = black; }
            else if (x == 1 && y == 0) { rRaw = gRaw = bRaw = 12000; }
            uint16_t rbVal = ((x + y) & 1) ? bRaw : rRaw;
            WriteLE16(cfa, rbVal);
            WriteLE16(cfa, gRaw);
        }
    }

    const uint32_t hdrLen  = 108;
    const uint32_t jpegOff = hdrLen;
    const uint32_t metaOff = jpegOff + static_cast<uint32_t>(jpeg.size());
    const uint32_t cfaOff  = metaOff + static_cast<uint32_t>(meta.size());

    std::vector<uint8_t> raf;
    const char magic[16] = "FUJIFILMCCD-RAW";
    raf.insert(raf.end(), magic, magic + 16);
    const char ver[4] = { '0', '2', '0', '1' };
    raf.insert(raf.end(), ver, ver + 4);
    raf.insert(raf.end(), 8, '0');
    char cam[32] = {};
    std::strcpy(cam, "FinePix S9999");
    raf.insert(raf.end(), cam, cam + 32);
    raf.insert(raf.end(), 24, 0);
    WriteBE32(raf, jpegOff); WriteBE32(raf, static_cast<uint32_t>(jpeg.size()));
    WriteBE32(raf, metaOff); WriteBE32(raf, static_cast<uint32_t>(meta.size()));
    WriteBE32(raf, cfaOff);  WriteBE32(raf, static_cast<uint32_t>(cfa.size()));
    if (raf.size() != hdrLen) return false;

    raf.insert(raf.end(), jpeg.begin(), jpeg.end());
    raf.insert(raf.end(), meta.begin(), meta.end());
    raf.insert(raf.end(), cfa.begin(), cfa.end());

    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(raf.data()), static_cast<std::streamsize>(raf.size()));
    return out.good();
}

static bool CheckMagic(const std::string& path, const uint8_t* magic, size_t n) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::vector<uint8_t> buf(n);
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(n));
    return in.gcount() == static_cast<std::streamsize>(n) && std::memcmp(buf.data(), magic, n) == 0;
}

int main() {
    const std::string rafPath = "/tmp/s3s5proraw_unit_test.raf";
    REQUIRE(CreateSuperCcdRaf(rafPath));

    s3s5proraw::RawEngine eng;
    std::string err;
    REQUIRE(eng.LoadRawFile(rafPath, &err));
    REQUIRE(eng.HasImage());
    REQUIRE(eng.PreviewWidth() == 64 && eng.PreviewHeight() == 48);
    REQUIRE(eng.Exif().isoSpeed == 200.0f);

    // Verify mid-gray neutrality (linear ~4000/16319 = 0.245, gamma 2.2 -> ~0.527 -> ~134)
    uint8_t r = 0, g = 0, b = 0;
    REQUIRE(eng.SamplePixel(32, 24, r, g, b));
    std::cout << "Center mid-gray card RGB = (" << int(r) << ", " << int(g) << ", " << int(b) << ")\n";
    REQUIRE(r >= 120 && r <= 150);
    REQUIRE(std::abs(int(r) - int(g)) <= 2);
    REQUIRE(std::abs(int(b) - int(g)) <= 2);

    s3s5proraw::CropRect crop{ 4, 4, 44, 40 };
    s3s5proraw::RawEngine::ConstrainCropAspect(crop, s3s5proraw::ASPECT_4_3, 64, 48);
    REQUIRE(crop.Width() == 40 && crop.Height() == 30);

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

    // Also verify SR dual-sensor (F700 row-interleaved SR with 16px optical-black borders)
    {
        const int strideW = 1472, H = 1084;
        std::vector<uint8_t> cfa(static_cast<size_t>(strideW) * H * 8, 0);
        // Fill optical black border with 64, active interior with S=10000 (bright), R=2000 (highlight detail)
        for (int y = 0; y < H; ++y) {
            uint8_t* base = cfa.data() + static_cast<size_t>(y) * strideW * 8;
            for (int x = 0; x < strideW; ++x) {
                bool isBorder = (x < 16 || x >= strideW - 16);
                uint16_t sV = isBorder ? 64 : 10064;
                uint16_t rV = isBorder ? 64 : 2064;
                auto w16 = [](uint8_t* p, uint16_t v) { p[0] = v & 0xFF; p[1] = v >> 8; };
                w16(base + 0 * strideW * 2 + x * 2, sV); // S_RB
                w16(base + 1 * strideW * 2 + x * 2, rV); // R_RB
                w16(base + 2 * strideW * 2 + x * 2, sV); // S_G
                w16(base + 3 * strideW * 2 + x * 2, rV); // R_G
            }
        }
        std::vector<uint8_t> raf;
        const char magic[16] = "FUJIFILMCCD-RAW";
        raf.insert(raf.end(), magic, magic + 16);
        raf.insert(raf.end(), { '0','2','0','1' });
        raf.insert(raf.end(), 8, '0');
        char cam[32] = {}; std::strcpy(cam, "FinePix F700 ");
        raf.insert(raf.end(), cam, cam + 32);
        raf.insert(raf.end(), 24, 0);
        WriteBE32(raf, 108); WriteBE32(raf, 0);
        WriteBE32(raf, 108); WriteBE32(raf, 0);
        WriteBE32(raf, 108); WriteBE32(raf, static_cast<uint32_t>(cfa.size()));
        raf.insert(raf.end(), cfa.begin(), cfa.end());
        std::ofstream out("/tmp/s3s5proraw_sr_test.raf", std::ios::binary);
        out.write(reinterpret_cast<const char*>(raf.data()), static_cast<std::streamsize>(raf.size()));
        out.close();

        s3s5proraw::RawEngine srEng;
        REQUIRE(srEng.LoadRawFile("/tmp/s3s5proraw_sr_test.raf"));
        REQUIRE(srEng.HasSRData());
        // Active area MUST be cropped to 1472 - 16 - 16 = 1440 x 1084 (optical black border removed!)
        REQUIRE(srEng.PreviewWidth() == 1440 && srEng.PreviewHeight() == 1084);

        uint8_t rs, gs, bs, rr, gr, br, re, ge, be;
        srEng.params.typeSR = s3s5proraw::SR_S_ONLY; srEng.DevelopPreview();
        REQUIRE(srEng.SamplePixel(720, 540, rs, gs, bs));
        // Edge pixel (0, 540) must match interior (no pink band!)
        uint8_t rEdge, gEdge, bEdge;
        REQUIRE(srEng.SamplePixel(0, 540, rEdge, gEdge, bEdge));
        REQUIRE(std::abs(int(rEdge) - int(rs)) <= 2 && std::abs(int(bEdge) - int(bs)) <= 2);

        srEng.params.typeSR = s3s5proraw::SR_R_ONLY; srEng.DevelopPreview();
        REQUIRE(srEng.SamplePixel(720, 540, rr, gr, br));
        srEng.params.typeSR = s3s5proraw::SR_SIMPLE; srEng.params.mixSR = 0.5f; srEng.DevelopPreview();
        REQUIRE(srEng.SamplePixel(720, 540, re, ge, be));
        std::cout << "F700 SR test: S-only=" << int(gs) << ", R-only=" << int(gr) << ", Simple=" << int(ge) << "\n";
        REQUIRE(gs > gr + 40);
        REQUIRE(ge != gs && ge != gr);
    }

    // Also verify S5 Pro dual-frame SR (where hdr->cfaLength is only 12.5MB S-frame and R-frame follows)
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
        // Exercise all SR modes, saturation, and 90-degree rotations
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
    }

    std::cout << "ALL TESTS PASSED: SuperCCD HR/SR (F700 + S5Pro) + Margins + Neutral WB + Export\n";
    return 0;
}
