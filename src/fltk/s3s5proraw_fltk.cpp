// s3s5proraw_fltk.cpp : Lightweight cross-platform FLTK 1.4 GUI for s3s5proraw
// Builds identically for Windows (MinGW-w64), Linux (X11), and macOS (Cocoa).
#include "../core/RawEngine.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Double_Window.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Menu_Bar.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>
#include <FL/Fl_Value_Slider.H>
#include <FL/fl_ask.H>
#include <FL/fl_draw.H>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

enum ToolMode {
    TOOL_MAGNIFIER = 0,
    TOOL_SPOT_WB   = 1,
    TOOL_CROP      = 2,
};

struct AppState;

// ---------------------------------------------------------------------------
// Custom Widget: Live RGB + Luminosity Histogram
// ---------------------------------------------------------------------------
class HistogramWidget : public Fl_Widget {
public:
    HistogramWidget(int X, int Y, int W, int H, s3s5proraw::RawEngine* eng)
        : Fl_Widget(X, Y, W, H), m_eng(eng) {}

    bool showR = true, showG = true, showB = true, showLum = true;

protected:
    void draw() override {
        fl_draw_box(FL_DOWN_BOX, x(), y(), w(), h(), fl_rgb_color(28, 28, 32));
        if (!m_eng || !m_eng->HasImage()) return;

        const auto& hist = m_eng->Histograms();
        uint32_t maxVal = 1;
        for (int i = 1; i < 255; ++i) {
            if (showR)   maxVal = std::max(maxVal, hist[0][i]);
            if (showG)   maxVal = std::max(maxVal, hist[1][i]);
            if (showB)   maxVal = std::max(maxVal, hist[2][i]);
            if (showLum) maxVal = std::max(maxVal, hist[3][i]);
        }

        const int ix = x() + 2, iy = y() + 2, iw = w() - 4, ih = h() - 4;
        auto drawChannel = [&](int ch, Fl_Color col) {
            fl_color(col);
            for (int px = 0; px < iw; ++px) {
                int bin = (px * 255) / std::max(1, iw - 1);
                double frac = std::min(1.0, static_cast<double>(hist[ch][bin]) / static_cast<double>(maxVal));
                int barH = static_cast<int>(frac * ih);
                if (barH > 0) fl_line(ix + px, iy + ih - 1, ix + px, iy + ih - 1 - barH);
            }
        };

        if (showLum) drawChannel(3, fl_rgb_color(120, 120, 130));
        if (showR)   drawChannel(0, fl_rgb_color(220, 60, 60));
        if (showG)   drawChannel(1, fl_rgb_color(60, 210, 80));
        if (showB)   drawChannel(2, fl_rgb_color(70, 130, 240));
    }

private:
    s3s5proraw::RawEngine*    m_eng;
    std::vector<uint8_t> m_patchBuf;
};

// ---------------------------------------------------------------------------
// Custom Widget: Live Pixel Magnifier (4x zoom + RGB/HSI readout)
// ---------------------------------------------------------------------------
class MagnifierWidget : public Fl_Widget {
public:
    MagnifierWidget(int X, int Y, int W, int H, s3s5proraw::RawEngine* eng)
        : Fl_Widget(X, Y, W, H), m_eng(eng) {}

    int centerX = 0;
    int centerY = 0;
    int zoom = 4;

protected:
    void draw() override {
        fl_draw_box(FL_DOWN_BOX, x(), y(), w(), h(), fl_rgb_color(24, 24, 28));
        if (!m_eng || !m_eng->HasImage()) {
            fl_color(FL_GRAY);
            fl_font(FL_HELVETICA, 11);
            fl_draw("Click preview to magnify", x(), y(), w(), h(), FL_ALIGN_CENTER);
            return;
        }

        const int ix = x() + 2, iy = y() + 2, iw = w() - 4, ih = h() - 22;
        if (iw <= 4 || ih <= 4) return;

        const size_t patchBytes = static_cast<size_t>(iw) * ih * 3;
        if (m_patchBuf.size() != patchBytes) m_patchBuf.resize(patchBytes);
        std::fill(m_patchBuf.begin(), m_patchBuf.end(), static_cast<uint8_t>(24));
        const int halfW = iw / (2 * zoom);
        const int halfH = ih / (2 * zoom);
        const int imgW = m_eng->PreviewWidth();
        const int imgH = m_eng->PreviewHeight();
        const uint8_t* src = m_eng->PreviewRGB8().data();

        for (int py = 0; py < ih; ++py) {
            int sy = centerY - halfH + py / zoom;
            if (sy < 0 || sy >= imgH) continue;
            const uint8_t* srcRow = src + static_cast<size_t>(sy) * imgW * 3;
            uint8_t* dstRow = m_patchBuf.data() + static_cast<size_t>(py) * iw * 3;
            for (int px = 0; px < iw; ++px) {
                int sx = centerX - halfW + px / zoom;
                if (sx < 0 || sx >= imgW) continue;
                const uint8_t* sp = srcRow + static_cast<size_t>(sx) * 3;
                uint8_t* dp = dstRow + static_cast<size_t>(px) * 3;
                dp[0] = sp[0];
                dp[1] = sp[1];
                dp[2] = sp[2];
            }
        }
        fl_draw_image(m_patchBuf.data(), ix, iy, iw, ih, 3);

        // Crosshair at center
        fl_color(FL_YELLOW);
        fl_line(ix + iw / 2 - 6, iy + ih / 2, ix + iw / 2 + 6, iy + ih / 2);
        fl_line(ix + iw / 2, iy + ih / 2 - 6, ix + iw / 2, iy + ih / 2 + 6);

        // RGB & HSI readout
        uint8_t r = 0, g = 0, b = 0;
        m_eng->SamplePixel(centerX, centerY, r, g, b);
        float rf = r / 255.0f, gf = g / 255.0f, bf = b / 255.0f;
        float mx = std::max({ rf, gf, bf }), mn = std::min({ rf, gf, bf });
        float I = (rf + gf + bf) / 3.0f;
        float S = (I > 1e-4f) ? (1.0f - mn / I) : 0.0f;
        float H = 0.0f;
        if (mx - mn > 1e-4f) {
            if (mx == rf)      H = std::fmod((gf - bf) / (mx - mn), 6.0f);
            else if (mx == gf) H = (bf - rf) / (mx - mn) + 2.0f;
            else               H = (rf - gf) / (mx - mn) + 4.0f;
            H /= 6.0f;
            if (H < 0.0f) H += 1.0f;
        }
        char buf[96];
        std::snprintf(buf, sizeof(buf), "R:%03d G:%03d B:%03d  H:%1.2f S:%1.2f I:%1.2f", r, g, b, H, S, I);
        fl_color(fl_rgb_color(220, 220, 225));
        fl_font(FL_COURIER, 10);
        fl_draw(buf, ix + 2, iy + ih + 2, iw - 4, 16, FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    }

private:
    s3s5proraw::RawEngine*    m_eng;
    std::vector<uint8_t> m_patchBuf;
};

// ---------------------------------------------------------------------------
// Custom Widget: Interactive RAW Preview Canvas (Zoom, Grid, Crop, Spot WB, DnD)
// ---------------------------------------------------------------------------
class PreviewCanvas : public Fl_Widget {
public:
    PreviewCanvas(int X, int Y, int W, int H, AppState* st)
        : Fl_Widget(X, Y, W, H), m_state(st) {}

    bool fitToWindow = true;
    bool showGrid = false;
    ToolMode toolMode = TOOL_MAGNIFIER;
    s3s5proraw::CropAspect cropAspect = s3s5proraw::ASPECT_FREE;
    s3s5proraw::CropRect cropRect;
    s3s5proraw::CropRect lastCropRect;

    void InvalidateScaled() { m_scaledW = m_scaledH = 0; redraw(); }

protected:
    void draw() override;
    int  handle(int event) override;

private:
    bool WidgetToImage(int wx, int wy, int& ix, int& iy) const;
    void ImageToWidget(int ix, int iy, int& wx, int& wy) const;

    AppState*            m_state;
    std::vector<uint8_t> m_scaledBuf;
    std::vector<size_t>  m_x0Off;
    std::vector<size_t>  m_xMOff;
    int                  m_lutDrawW = 0;
    int                  m_lutImgW = 0;
    int                  m_scaledW = 0;
    int                  m_scaledH = 0;
    int                  m_drawX = 0;
    int                  m_drawY = 0;
    int                  m_drawW = 0;
    int                  m_drawH = 0;
    bool                 m_dragging = false;
    int                  m_dragStartX = 0;
    int                  m_dragStartY = 0;
};

// ---------------------------------------------------------------------------
// Application State
// ---------------------------------------------------------------------------
struct AppState {
    s3s5proraw::RawEngine engine;
    s3s5proraw::OutputFormat outputFmt = s3s5proraw::OUT_TIFF_16;
    int  jpegQuality = 95;
    bool jpegProgressive = false;
    bool exifAll = false;

    Fl_Double_Window* win = nullptr;
    Fl_Menu_Bar*      menu = nullptr;
    PreviewCanvas*    canvas = nullptr;
    HistogramWidget*  histo = nullptr;
    MagnifierWidget*  mag = nullptr;
    Fl_Box*           statusBar = nullptr;

    // Controls
    Fl_Choice*        chRotate = nullptr;
    Fl_Choice*        chWB = nullptr;
    Fl_Value_Slider*  slTemp = nullptr;
    Fl_Value_Slider*  slWbR = nullptr;
    Fl_Value_Slider*  slWbG = nullptr;
    Fl_Value_Slider*  slWbB = nullptr;

    Fl_Value_Slider*  slExp = nullptr;
    Fl_Value_Slider*  slGamma = nullptr;
    Fl_Check_Button*  cbGammaLog = nullptr;
    Fl_Value_Slider*  slContrast = nullptr;
    Fl_Value_Slider*  slBright = nullptr;
    Fl_Value_Slider*  slSat = nullptr;

    Fl_Box*           lblSRStatus = nullptr;
    Fl_Choice*        chSRMode = nullptr;
    Fl_Value_Slider*  slSRMix = nullptr;
    Fl_Value_Slider*  slSRGamma = nullptr;
    Fl_Value_Slider*  slSRPow = nullptr;

    Fl_Choice*        chOutFmt = nullptr;
    Fl_Value_Slider*  slJpegQ = nullptr;
    Fl_Check_Button*  cbJpegProg = nullptr;

    Fl_Text_Buffer*   exifBuf = nullptr;
    Fl_Check_Button*  cbExifAll = nullptr;

    void SyncWidgetsFromEngine() {
        const auto& p = engine.params;
        chRotate->value(p.rotate);
        chWB->value(p.whiteBalance);
        slTemp->value(p.wbTemp);
        slWbR->value(p.wbFineTuneR);
        slWbG->value(p.wbFineTuneG);
        slWbB->value(p.wbFineTuneB);
        slExp->value(p.sensitize);
        slGamma->value(p.gamma);
        cbGammaLog->value(p.gammaLog ? 1 : 0);
        slContrast->value(p.contrast);
        slBright->value(p.brightness);
        slSat->value(p.saturation);
        chSRMode->value(p.typeSR);
        slSRMix->value(p.mixSR);
        slSRGamma->value(p.gammaSR);
        slSRPow->value(p.gammaSR2);
        if (lblSRStatus) {
            if (!engine.HasImage())
                lblSRStatus->label("SR Sensor: (no image loaded)");
            else if (engine.HasSRData())
                lblSRStatus->label("SR Dual-Sensor: ACTIVE (S + R frames)");
            else
                lblSRStatus->label("SR Dual-Sensor: Not present (S only)");
            lblSRStatus->redraw();
        }
        chOutFmt->value(static_cast<int>(outputFmt));
        slJpegQ->value(jpegQuality);
        cbJpegProg->value(jpegProgressive ? 1 : 0);
    }

    void RefreshExif() {
        std::string txt = engine.Exif().BuildExifText(!exifAll);
        if (txt.empty()) {
            txt = "Camera: " + engine.CameraName() + "\n"
                  "Raw Size: " + std::to_string(engine.RawWidth()) + " x " + std::to_string(engine.RawHeight()) + "\n"
                  "(No EXIF APP1 metadata in current image)\n";
        }
        if (!engine.Diagnostics().empty()) {
            txt += "\n--- RAF Diagnostics ---\n" + engine.Diagnostics();
        }
        exifBuf->text(txt.c_str());
    }

    void UpdateStatus(const std::string& extra = "") {
        char buf[256];
        const char* toolNames[] = { "Magnifier", "Spot WB", "Crop" };
        if (!engine.HasImage()) {
            std::snprintf(buf, sizeof(buf), "Ready. Open a Fujifilm .RAF file or File -> Load Synthetic Test RAW.");
        } else {
            std::string cropStr;
            if (canvas->cropRect.Valid()) {
                char cb[48];
                std::snprintf(cb, sizeof(cb), " | Crop: %dx%d", canvas->cropRect.Width(), canvas->cropRect.Height());
                cropStr = cb;
            }
            std::snprintf(buf, sizeof(buf), " %s (%dx%d) | Tool: %s%s | (%.2fsec.) %s",
                          engine.CameraName().c_str(),
                          engine.PreviewWidth(), engine.PreviewHeight(),
                          toolNames[canvas->toolMode],
                          cropStr.c_str(),
                          engine.LastDevelopSeconds(),
                          extra.c_str());
        }
        statusBar->copy_label(buf);
        statusBar->redraw();
    }

    void ReDevelop() {
        if (!engine.HasImage()) return;
        engine.DevelopPreview();
        canvas->InvalidateScaled();
        histo->redraw();
        mag->redraw();
        UpdateStatus();
    }

    void OpenPath(const std::string& path) {
        size_t dot = path.find_last_of('.');
        std::string ext = (dot != std::string::npos) ? path.substr(dot) : "";
        for (auto& c : ext) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (ext == ".INI") {
            if (engine.LoadPreset(path)) {
                SyncWidgetsFromEngine();
                canvas->InvalidateScaled();
                histo->redraw();
                mag->redraw();
                UpdateStatus("Loaded Preset");
            } else {
                fl_alert("Failed to load parameter file:\n%s", path.c_str());
            }
            return;
        }
        if (ext == ".WB") {
            if (engine.LoadWB(path)) {
                SyncWidgetsFromEngine();
                canvas->InvalidateScaled();
                histo->redraw();
                UpdateStatus("Loaded WB");
            }
            return;
        }
        std::string err;
        if (engine.LoadRawFile(path, &err)) {
            canvas->cropRect.Clear();
            mag->centerX = engine.PreviewWidth() / 2;
            mag->centerY = engine.PreviewHeight() / 2;
            SyncWidgetsFromEngine();
            RefreshExif();
            canvas->InvalidateScaled();
            histo->redraw();
            mag->redraw();
            std::string title = "s3s5proraw - " + path;
            win->copy_label(title.c_str());
            UpdateStatus();
        } else {
            fl_alert("Could not open RAW file:\n%s", err.c_str());
        }
    }
};

// ---------------------------------------------------------------------------
// PreviewCanvas implementation
// ---------------------------------------------------------------------------
bool PreviewCanvas::WidgetToImage(int wx, int wy, int& ix, int& iy) const {
    if (!m_state->engine.HasImage() || m_drawW <= 0 || m_drawH <= 0) return false;
    if (wx < m_drawX || wy < m_drawY || wx >= m_drawX + m_drawW || wy >= m_drawY + m_drawH) return false;
    ix = ((wx - m_drawX) * m_state->engine.PreviewWidth()) / m_drawW;
    iy = ((wy - m_drawY) * m_state->engine.PreviewHeight()) / m_drawH;
    ix = std::clamp(ix, 0, m_state->engine.PreviewWidth() - 1);
    iy = std::clamp(iy, 0, m_state->engine.PreviewHeight() - 1);
    return true;
}

void PreviewCanvas::ImageToWidget(int ix, int iy, int& wx, int& wy) const {
    int iw = std::max(1, m_state->engine.PreviewWidth());
    int ih = std::max(1, m_state->engine.PreviewHeight());
    wx = m_drawX + (ix * m_drawW) / iw;
    wy = m_drawY + (iy * m_drawH) / ih;
}

void PreviewCanvas::draw() {
    fl_draw_box(FL_FLAT_BOX, x(), y(), w(), h(), fl_rgb_color(48, 48, 52));
    if (!m_state->engine.HasImage()) {
        fl_color(fl_rgb_color(185, 185, 195));
        fl_font(FL_HELVETICA, 14);
        fl_draw("Drop a Fujifilm .RAF file here,\nor use File -> Open / Load Synthetic Test RAW",
                x(), y(), w(), h(), FL_ALIGN_CENTER);
        return;
    }

    const int imgW = m_state->engine.PreviewWidth();
    const int imgH = m_state->engine.PreviewHeight();
    const int pad = 8;
    const int availW = std::max(16, w() - pad * 2);
    const int availH = std::max(16, h() - pad * 2);

    if (fitToWindow) {
        double scale = std::min(static_cast<double>(availW) / imgW, static_cast<double>(availH) / imgH);
        m_drawW = std::max(1, static_cast<int>(imgW * scale));
        m_drawH = std::max(1, static_cast<int>(imgH * scale));
    } else {
        m_drawW = std::min(availW, imgW);
        m_drawH = std::min(availH, imgH);
    }
    m_drawX = x() + (w() - m_drawW) / 2;
    m_drawY = y() + (h() - m_drawH) / 2;

    if (m_scaledW != m_drawW || m_scaledH != m_drawH) {
        m_scaledW = m_drawW;
        m_scaledH = m_drawH;
        m_scaledBuf.resize(static_cast<size_t>(m_drawW) * m_drawH * 3);
        if (m_lutDrawW != m_drawW || m_lutImgW != imgW) {
            m_lutDrawW = m_drawW;
            m_lutImgW = imgW;
            m_x0Off.resize(static_cast<size_t>(m_drawW));
            m_xMOff.resize(static_cast<size_t>(m_drawW));
            for (int dx = 0; dx < m_drawW; ++dx) {
                int sx0 = (dx * imgW) / m_drawW;
                int sx1 = std::min(imgW - 1, ((dx + 1) * imgW) / m_drawW);
                int sxM = (sx0 + sx1) >> 1;
                m_x0Off[dx] = static_cast<size_t>(sx0) * 3;
                m_xMOff[dx] = static_cast<size_t>(sxM) * 3;
            }
        }
        const uint8_t* src = m_state->engine.PreviewRGB8().data();
        const size_t srcRowBytes = static_cast<size_t>(imgW) * 3;
        const size_t* x0Off = m_x0Off.data();
        const size_t* xMOff = m_xMOff.data();
        uint8_t* dst = m_scaledBuf.data();
        for (int dy = 0; dy < m_drawH; ++dy) {
            int sy0 = (dy * imgH) / m_drawH;
            int sy1 = std::min(imgH - 1, ((dy + 1) * imgH) / m_drawH);
            int syM = (sy0 + sy1) >> 1;
            const uint8_t* row0 = src + static_cast<size_t>(sy0) * srcRowBytes;
            const uint8_t* rowM = src + static_cast<size_t>(syM) * srcRowBytes;
            for (int dx = 0; dx < m_drawW; ++dx, dst += 3) {
                const uint8_t* p00 = row0 + x0Off[dx];
                const uint8_t* p10 = row0 + xMOff[dx];
                const uint8_t* p01 = rowM + x0Off[dx];
                const uint8_t* p11 = rowM + xMOff[dx];
                dst[0] = static_cast<uint8_t>((p00[0] + p10[0] + p01[0] + p11[0]) >> 2);
                dst[1] = static_cast<uint8_t>((p00[1] + p10[1] + p01[1] + p11[1]) >> 2);
                dst[2] = static_cast<uint8_t>((p00[2] + p10[2] + p01[2] + p11[2]) >> 2);
            }
        }
    }

    fl_draw_image(m_scaledBuf.data(), m_drawX, m_drawY, m_drawW, m_drawH, 3);

    if (showGrid) {
        fl_color(fl_rgb_color(200, 200, 200));
        fl_line_style(FL_DOT);
        for (int i = 1; i <= 2; ++i) {
            fl_line(m_drawX + (m_drawW * i) / 3, m_drawY, m_drawX + (m_drawW * i) / 3, m_drawY + m_drawH);
            fl_line(m_drawX, m_drawY + (m_drawH * i) / 3, m_drawX + m_drawW, m_drawY + (m_drawH * i) / 3);
        }
        fl_line_style(0);
    }

    if (cropRect.Valid()) {
        int x0, y0, x1, y1;
        ImageToWidget(cropRect.x0, cropRect.y0, x0, y0);
        ImageToWidget(cropRect.x1, cropRect.y1, x1, y1);
        fl_color(FL_YELLOW);
        fl_line_style(FL_DASH, 2);
        fl_rect(x0, y0, x1 - x0, y1 - y0);
        fl_line_style(0);
    }
}

int PreviewCanvas::handle(int event) {
    switch (event) {
    case FL_DND_ENTER:
    case FL_DND_DRAG:
    case FL_DND_RELEASE:
        return 1;
    case FL_PASTE: {
        std::string txt(Fl::event_text() ? Fl::event_text() : "");
        size_t nl = txt.find_first_of("\r\n");
        if (nl != std::string::npos) txt = txt.substr(0, nl);
        if (txt.rfind("file://", 0) == 0) txt = txt.substr(7);
        if (!txt.empty()) m_state->OpenPath(txt);
        return 1;
    }
    case FL_PUSH: {
        int ix = 0, iy = 0;
        if (!WidgetToImage(Fl::event_x(), Fl::event_y(), ix, iy)) return 0;
        if (Fl::event_button() == FL_RIGHT_MOUSE || toolMode == TOOL_SPOT_WB) {
            m_state->engine.PickSpotWB(ix, iy);
            m_state->SyncWidgetsFromEngine();
            InvalidateScaled();
            m_state->histo->redraw();
            m_state->mag->redraw();
            m_state->UpdateStatus("Spot WB captured");
            return 1;
        }
        if (toolMode == TOOL_MAGNIFIER) {
            m_state->mag->centerX = ix;
            m_state->mag->centerY = iy;
            m_state->mag->redraw();
            return 1;
        }
        if (toolMode == TOOL_CROP) {
            m_dragging = true;
            m_dragStartX = ix;
            m_dragStartY = iy;
            cropRect = { ix, iy, ix + 1, iy + 1 };
            redraw();
            return 1;
        }
        return 1;
    }
    case FL_DRAG: {
        if (m_dragging && toolMode == TOOL_CROP) {
            int ix = 0, iy = 0;
            if (!WidgetToImage(Fl::event_x(), Fl::event_y(), ix, iy)) return 1;
            cropRect.x0 = std::min(m_dragStartX, ix);
            cropRect.y0 = std::min(m_dragStartY, iy);
            cropRect.x1 = std::max(m_dragStartX, ix);
            cropRect.y1 = std::max(m_dragStartY, iy);
            s3s5proraw::RawEngine::ConstrainCropAspect(cropRect, cropAspect,
                m_state->engine.PreviewWidth(), m_state->engine.PreviewHeight());
            redraw();
            m_state->UpdateStatus();
            return 1;
        }
        if (toolMode == TOOL_MAGNIFIER) {
            int ix = 0, iy = 0;
            if (WidgetToImage(Fl::event_x(), Fl::event_y(), ix, iy)) {
                m_state->mag->centerX = ix;
                m_state->mag->centerY = iy;
                m_state->mag->redraw();
            }
            return 1;
        }
        return 0;
    }
    case FL_RELEASE:
        if (m_dragging) {
            m_dragging = false;
            if (cropRect.Valid()) lastCropRect = cropRect;
            m_state->UpdateStatus();
            return 1;
        }
        return 0;
    default:
        return Fl_Widget::handle(event);
    }
}

// ---------------------------------------------------------------------------
// Dialogs: Batch Convert & About
// ---------------------------------------------------------------------------
void ShowBatchDialog(AppState* st) {
    Fl_Double_Window dlg(520, 340, "Batch Convert");
    dlg.set_modal();

    Fl_Hold_Browser list(10, 28, 370, 210, "Files to convert (.RAF):");
    list.align(FL_ALIGN_TOP_LEFT);

    Fl_Button btnAdd(390, 28, 120, 26, "&Add Files...");
    Fl_Button btnRem(390, 60, 120, 26, "&Remove");
    Fl_Button btnClr(390, 92, 120, 26, "Remove &All");
    Fl_Button btnStart(390, 140, 120, 28, "&Start");
    Fl_Button btnClose(390, 176, 120, 28, "&Close");

    Fl_Input inpOutDir(90, 250, 320, 24, "Output Dir:");
    Fl_Button btnDir(416, 250, 94, 24, "Browse...");
    Fl_Progress prog(10, 290, 500, 24);
    prog.minimum(0);
    prog.maximum(100);
    prog.color(FL_DARK2);
    prog.selection_color(fl_rgb_color(60, 150, 220));
    prog.label("Idle");

    struct BatchCtx {
        AppState* st;
        Fl_Hold_Browser* list;
        Fl_Input* outDir;
        Fl_Progress* prog;
        Fl_Double_Window* dlg;
    } ctx{ st, &list, &inpOutDir, &prog, &dlg };

    btnAdd.callback([](Fl_Widget*, void* ud) {
        auto* c = static_cast<BatchCtx*>(ud);
        Fl_Native_File_Chooser fc;
        fc.title("Add Fujifilm RAF Files");
        fc.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        fc.filter("Fujifilm CCD-RAW\t*.{raf,RAF}\nAll Files\t*");
        if (fc.show() == 0) {
            for (int i = 0; i < fc.count(); ++i) c->list->add(fc.filename(i));
        }
    }, &ctx);

    btnRem.callback([](Fl_Widget*, void* ud) {
        auto* c = static_cast<BatchCtx*>(ud);
        int sel = c->list->value();
        if (sel > 0) c->list->remove(sel);
    }, &ctx);

    btnClr.callback([](Fl_Widget*, void* ud) {
        static_cast<BatchCtx*>(ud)->list->clear();
    }, &ctx);

    btnDir.callback([](Fl_Widget*, void* ud) {
        auto* c = static_cast<BatchCtx*>(ud);
        Fl_Native_File_Chooser fc;
        fc.title("Select Output Directory");
        fc.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
        if (fc.show() == 0) c->outDir->value(fc.filename());
    }, &ctx);

    btnStart.callback([](Fl_Widget*, void* ud) {
        auto* c = static_cast<BatchCtx*>(ud);
        int n = c->list->size();
        if (n <= 0) return;
        static const char* kExts[] = { ".psd", ".psd", ".tif", ".tif", ".jpg" };
        std::string outDir = c->outDir->value();
        int okCount = 0;
        for (int i = 1; i <= n; ++i) {
            std::string inPath = c->list->text(i);
            char lbl[64];
            std::snprintf(lbl, sizeof(lbl), "Processing %d / %d", i, n);
            c->prog->copy_label(lbl);
            c->prog->value(static_cast<float>(i - 1) * 100.0f / static_cast<float>(n));
            Fl::check();

            s3s5proraw::RawEngine worker;
            worker.params = c->st->engine.params;
            if (worker.LoadRawFile(inPath)) {
                size_t slash = inPath.find_last_of("/\\");
                std::string fname = (slash == std::string::npos) ? inPath : inPath.substr(slash + 1);
                size_t dot = fname.find_last_of('.');
                std::string stem = (dot == std::string::npos) ? fname : fname.substr(0, dot);
                std::string dir = outDir.empty()
                    ? ((slash == std::string::npos) ? "." : inPath.substr(0, slash))
                    : outDir;
                std::string outPath = dir + "/" + stem + kExts[c->st->outputFmt];
                if (worker.ExportImage(outPath, c->st->outputFmt, c->st->jpegQuality, c->st->jpegProgressive))
                    okCount++;
            }
        }
        c->prog->value(100.0f);
        char done[64];
        std::snprintf(done, sizeof(done), "Done (%d / %d converted)", okCount, n);
        c->prog->copy_label(done);
    }, &ctx);

    btnClose.callback([](Fl_Widget*, void* ud) {
        static_cast<BatchCtx*>(ud)->dlg->hide();
    }, &ctx);

    dlg.end();
    dlg.show();
    while (dlg.shown()) Fl::wait();
}

void DoSaveAs(AppState* st) {
    if (!st->engine.HasImage()) {
        fl_alert("No image loaded.");
        return;
    }
    Fl_Native_File_Chooser fc;
    fc.title("Export Developed Image");
    fc.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    fc.options(Fl_Native_File_Chooser::SAVEAS_CONFIRM);
    fc.filter("TIFF 16-bit\t*.tif\nTIFF 8-bit\t*.tif\nPSD 16-bit\t*.psd\nPSD 8-bit\t*.psd\nJPEG\t*.jpg");
    if (fc.show() != 0) return;

    std::string path = fc.filename();
    s3s5proraw::OutputFormat fmt = st->outputFmt;
    switch (fc.filter_value()) {
        case 0: fmt = s3s5proraw::OUT_TIFF_16; break;
        case 1: fmt = s3s5proraw::OUT_TIFF_8;  break;
        case 2: fmt = s3s5proraw::OUT_PSD_16;  break;
        case 3: fmt = s3s5proraw::OUT_PSD_8;   break;
        case 4: fmt = s3s5proraw::OUT_JPEG;    break;
    }
    const s3s5proraw::CropRect* crop = st->canvas->cropRect.Valid() ? &st->canvas->cropRect : nullptr;
    if (st->engine.ExportImage(path, fmt, st->jpegQuality, st->jpegProgressive, crop)) {
        st->UpdateStatus("Saved: " + path);
    } else {
        fl_alert("Failed to write output file:\n%s", path.c_str());
    }
}

void DoQuickSave(AppState* st) {
    if (!st->engine.HasImage()) return;
    static const char* kExts[] = { ".psd", ".psd", ".tif", ".tif", ".jpg" };
    std::string base = st->engine.FilePath();
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    std::string outPath = base + kExts[st->outputFmt];
    const s3s5proraw::CropRect* crop = st->canvas->cropRect.Valid() ? &st->canvas->cropRect : nullptr;
    if (st->engine.ExportImage(outPath, st->outputFmt, st->jpegQuality, st->jpegProgressive, crop)) {
        st->UpdateStatus("Saved: " + outPath);
    } else {
        fl_alert("Failed to save:\n%s", outPath.c_str());
    }
}

} // namespace

int main(int argc, char** argv) {
    Fl::scheme("gtk+");
    Fl::background(56, 56, 62);
    Fl::background2(42, 42, 48);
    Fl::foreground(235, 235, 240);

    static AppState st;

    const int W = 1120, H = 740;
    const int menuH = 26, statusH = 24, sideW = 300;
    st.win = new Fl_Double_Window(W, H, "s3s5proraw (Fujifilm SuperCCD RAW Converter)");
    st.win->size_range(860, 580);

    // Menu bar
    st.menu = new Fl_Menu_Bar(0, 0, W, menuH);
    st.menu->add("&File/&Open...", FL_CTRL + 'o', [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud);
        Fl_Native_File_Chooser fc;
        fc.title("Open Fujifilm RAW or Parameter Preset");
        fc.type(Fl_Native_File_Chooser::BROWSE_FILE);
        fc.filter("RAF & Presets\t*.{raf,RAF,ini,INI}\nFujifilm RAF\t*.{raf,RAF}\nPresets\t*.{ini,INI}\nAll Files\t*");
        if (fc.show() == 0) s->OpenPath(fc.filename());
    }, &st);
    st.menu->add("&File/Load Synthetic Test RAW", FL_CTRL + 't', [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud);
        s->engine.LoadSyntheticTestImage(960, 640);
        s->canvas->cropRect.Clear();
        s->mag->centerX = 480; s->mag->centerY = 320;
        s->SyncWidgetsFromEngine();
        s->RefreshExif();
        s->canvas->InvalidateScaled();
        s->histo->redraw();
        s->mag->redraw();
        s->UpdateStatus("Synthetic test RAW loaded");
    }, &st);
    st.menu->add("&File/&Save", FL_CTRL + 's', [](Fl_Widget*, void* ud) { DoQuickSave(static_cast<AppState*>(ud)); }, &st);
    st.menu->add("&File/Save &As...", FL_CTRL + FL_SHIFT + 's', [](Fl_Widget*, void* ud) { DoSaveAs(static_cast<AppState*>(ud)); }, &st, FL_MENU_DIVIDER);
    st.menu->add("&File/&Batch Convert...", 0, [](Fl_Widget*, void* ud) { ShowBatchDialog(static_cast<AppState*>(ud)); }, &st, FL_MENU_DIVIDER);
    st.menu->add("&File/Load Parameters (.ini)...", 0, [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud);
        Fl_Native_File_Chooser fc;
        fc.title("Load Parameter Preset");
        fc.filter("Preset Params\t*.{ini,INI}");
        if (fc.show() == 0) s->OpenPath(fc.filename());
    }, &st);
    st.menu->add("&File/Save Parameters (.ini)...", 0, [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud);
        Fl_Native_File_Chooser fc;
        fc.title("Save Parameter Preset");
        fc.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        fc.filter("Preset Params\t*.ini");
        if (fc.show() == 0 && s->engine.SavePreset(fc.filename())) s->UpdateStatus("Saved Preset");
    }, &st, FL_MENU_DIVIDER);
    st.menu->add("&File/E&xit", FL_CTRL + 'q', [](Fl_Widget*, void* ud) { static_cast<AppState*>(ud)->win->hide(); }, &st);

    // Edit / Tools menu
    st.menu->add("&Edit/Tool: &Magnifier", '1', [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud); s->canvas->toolMode = TOOL_MAGNIFIER; s->UpdateStatus();
    }, &st);
    st.menu->add("&Edit/Tool: &Spot WB Picker", '2', [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud); s->canvas->toolMode = TOOL_SPOT_WB; s->UpdateStatus();
    }, &st);
    st.menu->add("&Edit/Tool: &Crop Tool", '3', [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud); s->canvas->toolMode = TOOL_CROP; s->UpdateStatus();
    }, &st, FL_MENU_DIVIDER);
    for (int i = 0; i < 8; ++i) {
        std::string item = std::string("&Edit/Crop Aspect/") + s3s5proraw::kCropAspectLabels[i];
        st.menu->add(item.c_str(), 0, [](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            auto* mb = static_cast<Fl_Menu_Bar*>(w);
            const char* lbl = mb->mvalue()->label();
            for (int k = 0; k < 8; ++k) {
                if (std::strcmp(lbl, s3s5proraw::kCropAspectLabels[k]) == 0) {
                    s->canvas->cropAspect = static_cast<s3s5proraw::CropAspect>(k);
                    if (s->canvas->cropRect.Valid()) {
                        s3s5proraw::RawEngine::ConstrainCropAspect(s->canvas->cropRect, s->canvas->cropAspect,
                            s->engine.PreviewWidth(), s->engine.PreviewHeight());
                        s->canvas->redraw();
                    }
                    s->UpdateStatus();
                    break;
                }
            }
        }, &st);
    }
    st.menu->add("&Edit/Crop: &Center", 0, [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud);
        if (!s->canvas->cropRect.Valid()) return;
        int cw = s->canvas->cropRect.Width(), ch = s->canvas->cropRect.Height();
        int x0 = (s->engine.PreviewWidth() - cw) / 2;
        int y0 = (s->engine.PreviewHeight() - ch) / 2;
        s->canvas->cropRect = { x0, y0, x0 + cw, y0 + ch };
        s->canvas->redraw();
    }, &st);
    st.menu->add("&Edit/Crop: &Clear", 0, [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud);
        s->canvas->cropRect.Clear();
        s->canvas->redraw();
        s->UpdateStatus();
    }, &st, FL_MENU_DIVIDER);
    st.menu->add("&Edit/Copy &Exif Info", 0, [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud);
        std::string txt = s->engine.Exif().BuildExifText(false);
        if (!txt.empty()) {
            Fl::copy(txt.c_str(), static_cast<int>(txt.size()), 1);
            s->UpdateStatus("EXIF copied to clipboard");
        }
    }, &st);

    // View menu
    st.menu->add("&View/&Fit to Window", 'f', [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud);
        s->canvas->fitToWindow = !s->canvas->fitToWindow;
        s->canvas->InvalidateScaled();
    }, &st, FL_MENU_TOGGLE | FL_MENU_VALUE);
    st.menu->add("&View/&Grid Overlay", 'g', [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud);
        s->canvas->showGrid = !s->canvas->showGrid;
        s->canvas->redraw();
    }, &st, FL_MENU_TOGGLE | FL_MENU_DIVIDER);
    st.menu->add("&View/&Reset All Parameters", 0, [](Fl_Widget*, void* ud) {
        auto* s = static_cast<AppState*>(ud);
        s->engine.ResetParameters();
        s->SyncWidgetsFromEngine();
        s->ReDevelop();
    }, &st);

    // Help menu
    st.menu->add("&Help/&About s3s5proraw...", 0, [](Fl_Widget*, void*) {
        fl_message(
            "s3s5proraw (Cross-Platform FLTK 1.4)\n\n"
            "Fujifilm SuperCCD HR / SR / EXR RAW Converter\n"
            "Supports 24 FinePix models (including S3 Pro / S5 Pro dual-sensor SR),\n"
            "EXIF + Fuji MakerNotes, 7 SR blend modes, and 8/16-bit TIFF, PSD & JPEG export.");
    }, nullptr);

    // Main Preview Canvas (left/center, resizable)
    st.canvas = new PreviewCanvas(0, menuH, W - sideW, H - menuH - statusH, &st);

    // Right Sidebar
    Fl_Group* sidebar = new Fl_Group(W - sideW, menuH, sideW, H - menuH - statusH);
    sidebar->box(FL_FLAT_BOX);
    int sx = W - sideW + 8;
    int sw = sideW - 16;
    int sy = menuH + 6;

    st.histo = new HistogramWidget(sx, sy, sw, 92, &st.engine);
    sy += 96;

    // Histogram channel toggles
    auto* cbHR = new Fl_Check_Button(sx,       sy, 40, 18, "R");   cbHR->value(1);
    auto* cbHG = new Fl_Check_Button(sx + 44,  sy, 40, 18, "G");   cbHG->value(1);
    auto* cbHB = new Fl_Check_Button(sx + 88,  sy, 40, 18, "B");   cbHB->value(1);
    auto* cbHL = new Fl_Check_Button(sx + 132, sy, 68, 18, "Lum"); cbHL->value(1);
    cbHR->callback([](Fl_Widget* w, void* ud) { auto* s = static_cast<AppState*>(ud); s->histo->showR = static_cast<Fl_Check_Button*>(w)->value() != 0; s->histo->redraw(); }, &st);
    cbHG->callback([](Fl_Widget* w, void* ud) { auto* s = static_cast<AppState*>(ud); s->histo->showG = static_cast<Fl_Check_Button*>(w)->value() != 0; s->histo->redraw(); }, &st);
    cbHB->callback([](Fl_Widget* w, void* ud) { auto* s = static_cast<AppState*>(ud); s->histo->showB = static_cast<Fl_Check_Button*>(w)->value() != 0; s->histo->redraw(); }, &st);
    cbHL->callback([](Fl_Widget* w, void* ud) { auto* s = static_cast<AppState*>(ud); s->histo->showLum = static_cast<Fl_Check_Button*>(w)->value() != 0; s->histo->redraw(); }, &st);
    sy += 24;

    st.mag = new MagnifierWidget(sx, sy, sw, 118, &st.engine);
    sy += 126;

    // Parameter Tabs
    int tabH = (H - statusH) - sy - 6;
    Fl_Tabs* tabs = new Fl_Tabs(sx, sy, sw, tabH);

    // Tab 1: Basic & WB
    {
        Fl_Group* g = new Fl_Group(sx, sy + 24, sw, tabH - 24, "WB");
        int ty = sy + 36, tx = sx + 8, tw = sw - 16;

        st.chRotate = new Fl_Choice(tx + 72, ty, tw - 72, 24, "Rotate:");
        st.chRotate->add("None|Right 90|Left 90");
        st.chRotate->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.rotate = static_cast<Fl_Choice*>(w)->value();
            s->ReDevelop();
        }, &st);
        ty += 32;

        st.chWB = new Fl_Choice(tx + 72, ty, tw - 72, 24, "WB Mode:");
        for (int i = 0; i < 13; ++i) st.chWB->add(s3s5proraw::kWhiteBalanceLabels[i]);
        st.chWB->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.whiteBalance = static_cast<Fl_Choice*>(w)->value();
            s->ReDevelop();
        }, &st);
        ty += 36;

        auto makeSlider = [&](const char* lbl, double mn, double mx, double step, double val) {
            auto* sl = new Fl_Value_Slider(tx, ty + 14, tw, 20, lbl);
            sl->type(FL_HOR_NICE_SLIDER);
            sl->align(FL_ALIGN_TOP_LEFT);
            sl->bounds(mn, mx);
            sl->step(step);
            sl->value(val);
            ty += 42;
            return sl;
        };

        st.slTemp = makeSlider("Color Temperature (K)", 2000, 12000, 100, 5500);
        st.slTemp->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.wbTemp = static_cast<int>(static_cast<Fl_Value_Slider*>(w)->value());
            s->engine.params.whiteBalance = 12;
            s->chWB->value(12);
            s->ReDevelop();
        }, &st);

        st.slWbR = makeSlider("WB Fine Tune R", 0.5, 1.8, 0.01, 1.0);
        st.slWbR->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.wbFineTuneR = static_cast<float>(static_cast<Fl_Value_Slider*>(w)->value());
            s->ReDevelop();
        }, &st);

        st.slWbG = makeSlider("WB Fine Tune G", 0.5, 1.8, 0.01, 1.0);
        st.slWbG->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.wbFineTuneG = static_cast<float>(static_cast<Fl_Value_Slider*>(w)->value());
            s->ReDevelop();
        }, &st);

        st.slWbB = makeSlider("WB Fine Tune B", 0.5, 1.8, 0.01, 1.0);
        st.slWbB->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.wbFineTuneB = static_cast<float>(static_cast<Fl_Value_Slider*>(w)->value());
            s->ReDevelop();
        }, &st);

        auto* btnReset = new Fl_Button(tx, ty + 6, tw, 26, "Reset All Parameters");
        btnReset->callback([](Fl_Widget*, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.ResetParameters();
            s->SyncWidgetsFromEngine();
            s->ReDevelop();
        }, &st);

        g->end();
    }

    // Tab 2: Tone & Color
    {
        Fl_Group* g = new Fl_Group(sx, sy + 24, sw, tabH - 24, "Tone");
        int ty = sy + 36, tx = sx + 8, tw = sw - 16;

        auto makeSlider = [&](const char* lbl, double mn, double mx, double step, double val) {
            auto* sl = new Fl_Value_Slider(tx, ty + 14, tw, 20, lbl);
            sl->type(FL_HOR_NICE_SLIDER);
            sl->align(FL_ALIGN_TOP_LEFT);
            sl->bounds(mn, mx);
            sl->step(step);
            sl->value(val);
            ty += 42;
            return sl;
        };

        st.slExp = makeSlider("Exposure / Sensitize (EV)", -3.0, 3.0, 0.05, 0.0);
        st.slExp->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.sensitize = static_cast<float>(static_cast<Fl_Value_Slider*>(w)->value());
            s->ReDevelop();
        }, &st);

        st.slGamma = makeSlider("Gamma", 0.4, 4.0, 0.05, 2.2);
        st.slGamma->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.gamma = static_cast<float>(static_cast<Fl_Value_Slider*>(w)->value());
            s->ReDevelop();
        }, &st);

        st.cbGammaLog = new Fl_Check_Button(tx, ty - 4, tw, 20, "Logarithmic Gamma Curve");
        st.cbGammaLog->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.gammaLog = static_cast<Fl_Check_Button*>(w)->value() != 0;
            s->ReDevelop();
        }, &st);
        ty += 24;

        st.slContrast = makeSlider("Contrast", 0.2, 2.5, 0.02, 1.0);
        st.slContrast->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.contrast = static_cast<float>(static_cast<Fl_Value_Slider*>(w)->value());
            s->ReDevelop();
        }, &st);

        st.slBright = makeSlider("Brightness", -0.5, 0.5, 0.01, 0.0);
        st.slBright->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.brightness = static_cast<float>(static_cast<Fl_Value_Slider*>(w)->value());
            s->ReDevelop();
        }, &st);

        st.slSat = makeSlider("Saturation", 0.0, 2.5, 0.02, 1.0);
        st.slSat->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.saturation = static_cast<float>(static_cast<Fl_Value_Slider*>(w)->value());
            s->ReDevelop();
        }, &st);

        g->end();
    }

    // Tab 3: SuperCCD SR & Output
    {
        Fl_Group* g = new Fl_Group(sx, sy + 24, sw, tabH - 24, "SR / Out");
        int ty = sy + 30, tx = sx + 8, tw = sw - 16;

        st.lblSRStatus = new Fl_Box(tx, ty, tw, 18, "SR Sensor: (no image)");
        st.lblSRStatus->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        st.lblSRStatus->labelsize(11);
        st.lblSRStatus->labelcolor(fl_rgb_color(170, 215, 255));
        ty += 22;

        st.chSRMode = new Fl_Choice(tx, ty + 14, tw, 24, "SuperCCD SR Blend Formula:");
        st.chSRMode->align(FL_ALIGN_TOP_LEFT);
        // Escape '/' as '\/' so FLTK does not interpret '1/g' as a submenu separator!
        for (int i = 0; i < 7; ++i) {
            std::string escaped;
            for (const char* p = s3s5proraw::kSRFormulaLabels[i]; *p; ++p) {
                if (*p == '/') escaped += "\\/";
                else escaped += *p;
            }
            st.chSRMode->add(escaped.c_str());
        }
        st.chSRMode->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.typeSR = static_cast<Fl_Choice*>(w)->value();
            s->ReDevelop();
        }, &st);
        ty += 44;

        auto makeSlider = [&](const char* lbl, double mn, double mx, double step, double val) {
            auto* sl = new Fl_Value_Slider(tx, ty + 13, tw, 18, lbl);
            sl->type(FL_HOR_NICE_SLIDER);
            sl->align(FL_ALIGN_TOP_LEFT);
            sl->bounds(mn, mx);
            sl->step(step);
            sl->value(val);
            ty += 36;
            return sl;
        };

        st.slSRMix = makeSlider("SR Mix (m)", 0.0, 1.0, 0.02, 0.5);
        st.slSRMix->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.mixSR = static_cast<float>(static_cast<Fl_Value_Slider*>(w)->value());
            s->ReDevelop();
        }, &st);

        st.slSRGamma = makeSlider("SR Gamma (g)", 0.5, 4.0, 0.05, 2.2);
        st.slSRGamma->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.gammaSR = static_cast<float>(static_cast<Fl_Value_Slider*>(w)->value());
            s->ReDevelop();
        }, &st);

        st.slSRPow = makeSlider("SR Power (n)", 0.1, 4.0, 0.05, 1.0);
        st.slSRPow->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->engine.params.gammaSR2 = static_cast<float>(static_cast<Fl_Value_Slider*>(w)->value());
            s->ReDevelop();
        }, &st);

        ty += 6;
        st.chOutFmt = new Fl_Choice(tx, ty + 14, tw, 24, "Default Save Format:");
        st.chOutFmt->align(FL_ALIGN_TOP_LEFT);
        st.chOutFmt->add("16-bit PSD|8-bit PSD|16-bit TIFF|8-bit TIFF|JPEG");
        st.chOutFmt->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->outputFmt = static_cast<s3s5proraw::OutputFormat>(static_cast<Fl_Choice*>(w)->value());
        }, &st);
        ty += 46;

        st.slJpegQ = makeSlider("JPEG Quality", 10, 100, 1, 95);
        st.slJpegQ->callback([](Fl_Widget* w, void* ud) {
            static_cast<AppState*>(ud)->jpegQuality = static_cast<int>(static_cast<Fl_Value_Slider*>(w)->value());
        }, &st);

        st.cbJpegProg = new Fl_Check_Button(tx, ty - 4, tw, 20, "Progressive JPEG");
        st.cbJpegProg->callback([](Fl_Widget* w, void* ud) {
            static_cast<AppState*>(ud)->jpegProgressive = static_cast<Fl_Check_Button*>(w)->value() != 0;
        }, &st);

        g->end();
    }

    // Tab 4: EXIF
    {
        Fl_Group* g = new Fl_Group(sx, sy + 24, sw, tabH - 24, "EXIF");
        st.cbExifAll = new Fl_Check_Button(sx + 8, sy + 30, 120, 20, "Show All Tags");
        st.cbExifAll->callback([](Fl_Widget* w, void* ud) {
            auto* s = static_cast<AppState*>(ud);
            s->exifAll = static_cast<Fl_Check_Button*>(w)->value() != 0;
            s->RefreshExif();
        }, &st);

        st.exifBuf = new Fl_Text_Buffer();
        auto* disp = new Fl_Text_Display(sx + 6, sy + 54, sw - 12, tabH - 60);
        disp->buffer(st.exifBuf);
        disp->textfont(FL_COURIER);
        disp->textsize(11);
        g->end();
    }

    tabs->end();
    sidebar->end();

    // Bottom Status Bar
    st.statusBar = new Fl_Box(0, H - statusH, W, statusH);
    st.statusBar->box(FL_THIN_DOWN_BOX);
    st.statusBar->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    st.statusBar->labelsize(11);

    st.win->resizable(st.canvas);
    st.win->end();

    st.SyncWidgetsFromEngine();
    if (argc > 1) {
        st.OpenPath(argv[1]);
    } else {
        st.RefreshExif();
        st.UpdateStatus();
    }

    st.win->show(argc, argv);
    return Fl::run();
}
