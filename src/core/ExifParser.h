// ExifParser.h : Cross-platform EXIF / TIFF IFD & Fujifilm MakerNote parser
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace s3s5proraw {

struct ExifEntry {
    uint16_t    tag = 0;
    uint16_t    type = 0;
    uint32_t    count = 0;
    uint32_t    valueOffset = 0;
    float       numericVal = 0.0f;
    std::string formatted;
    bool        isMakerNote = false;
};

class ExifParser {
public:
    ExifParser() = default;

    void Clear();
    bool ParseFromBuffer(const uint8_t* data, size_t size);
    bool ParseFromFile(const std::string& path);

    const ExifEntry* FindTag(uint16_t tag, bool makerNote = false) const;
    float GetTagFloat(uint16_t tag, float defaultVal = 0.0f, bool makerNote = false) const;

    std::string BuildExifText(bool digestOnly, const std::string& customDigestFilter = "") const;

    const std::vector<uint8_t>& RawExifBlock() const { return m_rawExif; }
    const std::vector<ExifEntry>& Entries() const { return m_entries; }

    std::string make;
    std::string model;
    std::string dateTime;
    float       focalLength = 0.0f;
    float       isoSpeed = 0.0f;
    int         orientation = 1;
    bool        isS5Pro = false;

private:
    uint16_t ReadU16(const uint8_t* p) const;
    uint32_t ReadU32(const uint8_t* p) const;
    double   ReadRational(const uint8_t* base, size_t len, uint32_t off, bool isSigned) const;

    void ParseIFD(const uint8_t* tiff, size_t len, uint32_t ifdOffset,
                  bool makerNote, const char* blockTitle);
    std::string FormatStandardTag(uint16_t tag, uint16_t type, uint32_t count,
                                  uint32_t voff, const uint8_t* tiff, size_t len,
                                  float& outNumeric);
    std::string FormatFujiMakerTag(uint16_t tag, uint16_t type, uint32_t count,
                                   uint32_t voff, const uint8_t* tiff, size_t len,
                                   float& outNumeric);

    bool                   m_bigEndian = false;
    std::vector<ExifEntry> m_entries;
    std::vector<uint8_t>   m_rawExif;
};

} // namespace s3s5proraw
