// RawEngine.h : Cross-platform Fujifilm SuperCCD / EXR / Bayer RAW engine & writers
#pragma once

#include "ExifParser.h"

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace s3s5proraw {

enum CameraModel {
    CAM_UNKNOWN = 0,
    CAM_S2PRO, CAM_S3PRO, CAM_S5PRO,
    CAM_F700, CAM_F710, CAM_S20PRO,
    CAM_S5000, CAM_S5100, CAM_S5200, CAM_S5500, CAM_S5600,
    CAM_E550, CAM_F810, CAM_IS1, CAM_E900,
    CAM_S9000, CAM_S9100, CAM_S9500, CAM_S9600,
    CAM_S6000, CAM_S6500, CAM_S7000,
    CAM_S100FS, CAM_S200EXR,
};

enum SensorType {
    SENSOR_SUPERCCD_HR  = 0,  // W x H grid of (R/B, G) pairs
    SENSOR_SUPERCCD_SR  = 1,  // Dual S-frame + R-frame of (R/B, G) pairs
    SENSOR_SUPERCCD_EXR = 2,  // SuperCCD EXR
    SENSOR_BAYER        = 3,  // Standard 2D Bayer CFA (S5100/S5500 or modern Fuji RAF)
};

enum OutputFormat {
    OUT_PSD_16  = 0,
    OUT_PSD_8   = 1,
    OUT_TIFF_16 = 2,
    OUT_TIFF_8  = 3,
    OUT_JPEG    = 4,
};

enum OutputSize {
    SIZE_FULL    = 0,
    SIZE_9_16    = 1,
    SIZE_QUARTER = 2,
    SIZE_PREVIEW = 3,
};

enum SRBlendMode {
    SR_S_ONLY = 0,
    SR_R_ONLY = 1,
    SR_SIMPLE = 2,
    SR_TYPE1  = 3,
    SR_TYPE2  = 4,
    SR_EASY   = 5,
    SR_LINEAR = 6,
};

enum CropAspect {
    ASPECT_FREE  = 0,
    ASPECT_4_3   = 1,
    ASPECT_3_2   = 2,
    ASPECT_16_9  = 3,
    ASPECT_16_10 = 4,
    ASPECT_1_1   = 5,
    ASPECT_14_10 = 6,
    ASPECT_10_8  = 7,
};

struct RawParams {
    int   version = 47;
    int   whiteBalance = 0;     // 0:as shot, 1:daylight..11:spot, 12:color temp
    float gamma = 2.2f;
    float contrast = 1.0f;
    float brightness = 0.0f;
    float saturation = 1.0f;
    int   sharpness = 1;
    int   rotate = 0;           // 0:None, 1:Right 90, 2:Left 90
    float spotWB[3] = { 1.0f, 1.0f, 1.0f };
    int   wbTemp = 5500;
    float sensitize = 0.0f;     // Exposure EV
    float gammaSR = 2.2f;
    float gammaSR2 = 1.0f;
    float mixSR = 0.5f;
    int   typeSR = SR_EASY;
    float linearSR = 0.5f;
    int   enhColor = 0;
    int   enhGreen = 0;
    int   colorNR = 0;
    float wbFineTuneR = 1.0f;
    float wbFineTuneG = 1.0f;
    float wbFineTuneB = 1.0f;
    bool  gammaLog = false;
    bool  freeCurve = false;
    bool  moireCancel = false;
    bool  selectiveColor = false;
    bool  lensCorrection = false;
    float distortion = 0.0f;
};

struct CropRect {
    int x0 = -1, y0 = -1, x1 = -1, y1 = -1;
    bool Valid() const { return x0 >= 0 && y0 >= 0 && x1 > x0 && y1 > y0; }
    void Clear() { x0 = y0 = x1 = y1 = -1; }
    int Width() const { return Valid() ? (x1 - x0) : 0; }
    int Height() const { return Valid() ? (y1 - y0) : 0; }
};

extern const char* const kSRFormulaLabels[7];
extern const char* const kWhiteBalanceLabels[13];
extern const char* const kCropAspectLabels[8];

using ProgressCallback = std::function<void(const char* stage, int percent)>;

class RawEngine {
public:
    RawEngine();

    void ResetParameters();
    void SetProgressCallback(ProgressCallback cb) { m_progressCb = std::move(cb); }

    bool LoadRawFile(const std::string& path, std::string* errOut = nullptr);
    void LoadSyntheticTestImage(int width = 960, int height = 640);

    void DevelopPreview();

    bool PickSpotWB(int px, int py);
    bool SamplePixel(int px, int py, uint8_t& r, uint8_t& g, uint8_t& b) const;

    static void ConstrainCropAspect(CropRect& rc, CropAspect aspect, int maxW, int maxH);

    bool LoadPreset(const std::string& path);
    bool SavePreset(const std::string& path) const;
    bool LoadWB(const std::string& path);
    bool SaveWB(const std::string& path) const;
    bool LoadCrop(const std::string& path, CropRect& outCrop) const;
    bool SaveCrop(const std::string& path, const CropRect& crop) const;

    bool WriteTIFF(const std::string& path, int bpp, const CropRect* crop = nullptr) const;
    bool WritePSD(const std::string& path, int bpp, const CropRect* crop = nullptr) const;
    bool WriteJPEG(const std::string& path, int quality, bool progressive, const CropRect* crop = nullptr) const;
    bool ExportImage(const std::string& path, OutputFormat fmt, int jpegQuality, bool jpegProgressive,
                     const CropRect* crop = nullptr) const;

    bool HasImage() const { return m_imgWidth > 0 && m_imgHeight > 0 && !m_rgb8.empty(); }
    bool HasSRData() const { return !m_linearRgb16R.empty() && m_linearRgb16R.size() == m_linearRgb16.size(); }
    int PreviewWidth() const { return m_outWidth; }
    int PreviewHeight() const { return m_outHeight; }
    const std::vector<uint8_t>& PreviewRGB8() const { return m_rgb8; }
    const std::array<std::array<uint32_t, 256>, 4>& Histograms() const { return m_hist; }
    const ExifParser& Exif() const { return m_exif; }
    const std::string& CameraName() const { return m_cameraName; }
    const std::string& FilePath() const { return m_filePath; }
    const std::string& Diagnostics() const { return m_diagInfo; }
    SensorType GetSensorType() const { return m_sensorType; }
    int RawWidth() const { return m_rawWidth; }
    int RawHeight() const { return m_rawHeight; }
    double LastDevelopSeconds() const { return m_lastDevelopSec; }

    RawParams params;
    uint16_t  freeToneCurve[256];

private:
    void Notify(const char* stage, int pct);
    void DetectCameraModel(const char* modelName, uint32_t cfaLen);
    void ParseRafMetadata(const uint8_t* meta, size_t metaLen);
    bool ParseTiffCfaHeader(const uint8_t* cfa, size_t cfaLen,
                            uint32_t& outDataOff, uint32_t& outDataLen,
                            int& outW, int& outH, int& outBps, int& outBlack);
    bool UnpackAndDemosaicSuperCCD(const uint8_t* rawS, size_t availBytesFromS,
                                   const uint8_t* rawR, size_t availBytesR,
                                   bool synthRFromS);
    bool UnpackAndDemosaicBayer(const uint8_t* raw, size_t rawLen, int w, int h, int bps, int black);
    void InterpolateSuperCCDFrame(std::vector<uint16_t>& rgb, int w, int h, uint16_t black, uint16_t maxVal);
    void BuildPowTable();
    void BuildSRLuts();
    void ComputeWBMultipliers(float& wr, float& wg, float& wb) const;
    void ExtractDevelopedRGB16(std::vector<uint16_t>& outRgb, int& outW, int& outH,
                               const CropRect* crop) const;

    CameraModel m_cameraModel = CAM_UNKNOWN;
    SensorType  m_sensorType  = SENSOR_SUPERCCD_HR;
    std::string m_cameraName;
    std::string m_filePath;
    std::string m_diagInfo;
    float       m_cropFactor = 1.0f;

    // Sensor geometry fields
    int         m_rawWidth = 0;         // SuperCCD grid width (or Bayer full width)
    int         m_rawHeight = 0;        // SuperCCD grid height (or Bayer full height)
    int         m_tag0100W = 0;         // Raw tag 0x0100 width
    int         m_tag0100H = 0;         // Raw tag 0x0100 height
    int         m_leftMargin = 0;       // Optical black / border margins
    int         m_rightMargin = 0;
    int         m_topMargin = 0;
    int         m_bottomMargin = 0;
    bool        m_interleaved = false;    // true when tag0100W == 2 * m_rawWidth (or S2Pro/S3Pro/S5Pro)
    bool        m_srFrameSeq = false;     // S3Pro/S5Pro (full S frame then full R frame, interleaved)
    bool        m_srRowInterleaved = false; // F700/F710/S20Pro (4 sub-rows per row: S_RB, R_RB, S_G, R_G)
    uint16_t    m_sensorMaxVal = 16384;   // 0x4000 (14-bit) or 0x1000 (12-bit)
    uint16_t    m_defaultBlack = 64;

    float       m_rafWB[12][3] = {};
    bool        m_hasRafWB[12] = {};

    std::vector<uint16_t> m_linearRgb16;  // primary S-pixel demosaiced 16-bit RGB (m_imgWidth x m_imgHeight)
    std::vector<uint16_t> m_linearRgb16R; // secondary R-pixel demosaiced 16-bit RGB (for SuperCCD SR)
    int                   m_imgWidth = 0;
    int                   m_imgHeight = 0;

    std::vector<uint8_t>  m_rgb8;         // developed + rotated preview RGB8 (m_outWidth x m_outHeight)
    int                   m_outWidth = 0;
    int                   m_outHeight = 0;
    uint16_t              m_powTable16[65536];
    uint8_t               m_powTable8[65536];
    float                 m_srGammaLut[65536];
    float                 m_srLumPowLut[4096];
    bool                  m_powValid = false;
    float                 m_cachedGamma = -1.0f;
    float                 m_cachedSensitize = 0.0f;
    float                 m_cachedContrast = -1.0f;
    float                 m_cachedBright = 0.0f;
    bool                  m_cachedGammaLog = false;
    bool                  m_cachedFreeCurve = false;
    uint64_t              m_cachedFreeCurveHash = 0;
    float                 m_cachedSRGamma = -1.0f;
    float                 m_cachedSRPow = -1.0f;
    std::array<std::array<uint32_t, 256>, 4> m_hist{};
    double                m_lastDevelopSec = 0.0;

    ExifParser            m_exif;
    ProgressCallback      m_progressCb;
};

} // namespace s3s5proraw
