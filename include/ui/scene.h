#pragma once

#include <stdint.h>
#include <stddef.h>

#include <TB_TFT_eSPI.h>

#include "ui/draw.h"
#include "ui/layout_metrics.h"

class Print;

namespace ui {
namespace scene {

enum class NodeKind : uint8_t {
    Rect,
    Label,
    ProgressBar,
    Circle,
    Line,
    QrCode,
    TileGrid,
    Bitmap,
    Polyline,
    Image,
    TextBlock,
};

enum class ImageFormat : uint8_t {
    Rgb565   = 0,  ///< Little-endian packed RGB565 (2 bytes/pixel, matches kami.draw.rgb).
    Rgb565Be = 1,  ///< Big-endian packed RGB565 (2 bytes/pixel).
    Jpeg     = 2,  ///< Baseline JPEG stream (decoded via esp_new_jpeg into PSRAM scratch).
};

enum class TextFont : uint8_t {
    Default = 0,   ///< Existing TFT_eSPI bitmap font (font 1/2/4, textSize 1..6).
    Smooth  = 1,   ///< Anti-aliased proportional font (assets::ui_text, smoothPx 12..60).
};

struct Point {
    int16_t x, y;
};

struct TextMetrics {
    int16_t  width;
    int16_t  height;
    uint16_t lineCount;
    uint8_t  linePitch;
};

enum class TextAlign : uint8_t {
    TopLeft,
    TopCenter,
    MiddleCenter,
};

// Rect decoration rendered by the shared pixel-dialogue painter. Speech adds
// the tutorial pointer, extending 10 pixels above the rectangle's top edge.
enum class FrameStyle : uint8_t { Plain, Dialogue, Speech };

enum class EditableType : uint8_t {
    Bool,
    Int,
    UInt,
    Color,
    Text,
};

struct EditableProperty {
    const char* nodeId = nullptr;
    const char* name   = nullptr;
    EditableType type  = EditableType::Int;
    void* value        = nullptr;
    int32_t minValue   = 0;
    int32_t maxValue   = 0;
};

struct Node {
    using Type = NodeKind;

    char id[32] = {};
    NodeKind kind  = NodeKind::Rect;
    uint8_t z      = 0;
    bool visible   = true;

    Rect rect = {0, 0, 0, 0};

    uint16_t fillColor   = 0xFFFF;
    uint16_t strokeColor = 0x0000;
    uint8_t  strokeWidth = 0;
    uint8_t  radius      = 0;
    bool     filled      = true;
    bool smoothFill = false; ///< Rounded Rect fill blends coverage against bgColor.
    FrameStyle frameStyle = FrameStyle::Plain;

    uint16_t fgColor = 0x0000;
    uint16_t bgColor = 0xFFFF;
    uint8_t  font    = 1;
    uint8_t  textSize = 1;
    TextFont textFont = TextFont::Default;
    uint8_t  smoothPx = 18;
    uint8_t  linePitch = 0; // 0 = automatic default pitch for font/size.
    TextAlign align  = TextAlign::TopLeft;
    bool clearTextBg = false;
    bool scrollOnFocus = false; // Full menu caption; registered only during actual rendering.
    char text[160]   = {};
    const char* longText = nullptr; // Scene-owned text for TextBlock exceeding sizeof(text)-1.

    uint32_t value = 0;
    uint32_t max   = 1;
    uint16_t trackColor = 0x0000;
    uint16_t fillValueColor = 0x0000;

    const uint16_t* tileColors = nullptr;
    uint16_t tileCount = 0;
    uint8_t tileCols = 0;
    uint8_t tileRows = 0;
    uint8_t tileGap = 0;
    uint16_t emptyColor = 0x0000;
    // Immutable 1-bit MSB-first or 4-bit high-nibble-first coverage data. Source dimensions stay independent
    // of the destination rect so editor resizing never reads past the source.
    const uint8_t* bitmap = nullptr;
    uint16_t bitmapWidth = 0;
    uint16_t bitmapHeight = 0;
    uint8_t bitmapBpp = 1;
    bool bitmapTransparent = false; // 4-bit masks composite over the canvas.

    // Polyline vertex slice (owned by Scene's lazy PSRAM/heap vertex pool).
    const Point* polyPoints = nullptr;
    uint16_t polyCount = 0;

    // Image payload (RGB565 / RGB565BE / JPEG) + optional source tile crop.
    const uint8_t* imageData = nullptr;
    uint32_t imageBytes = 0;
    uint16_t imageWidth = 0;
    uint16_t imageHeight = 0;
    Rect imageTile = {0, 0, 0, 0};
    ImageFormat imageFormat = ImageFormat::Rgb565;

    // Optional viewport clip rectangle (used by VStack/Scroll containers).
    Rect clipRect = {0, 0, 0, 0};
    bool hasClip = false;
};

class Scene {
public:
    static constexpr uint8_t  kMaxNodes          = 160;
    static constexpr uint16_t kMaxPolylinePoints = 1024;
    static constexpr uint16_t kMaxTextArenaBytes = 4096;

    Scene() = default;
    ~Scene();
    Scene(const Scene& other);
    Scene& operator=(const Scene& other);
    Scene(Scene&& other) noexcept;
    Scene& operator=(Scene&& other) noexcept;

    void clear();

    Node* addRect(const char* id, Rect rect, uint16_t fillColor,
                  uint8_t radius = 0, uint8_t z = 0);
    Node* addLabel(const char* id, Rect rect, const char* text,
                   uint16_t fgColor, uint16_t bgColor,
                   uint8_t textSize = 1,
                   TextAlign align = TextAlign::TopLeft,
                   uint8_t z = 0);
    Node* addSmoothLabel(const char* id, Rect rect, const char* text,
                         uint16_t fgColor, uint16_t bgColor,
                         uint8_t smoothPx = 18,
                         TextAlign align = TextAlign::TopLeft,
                         uint8_t z = 0);
    Node* addProgressBar(const char* id, Rect rect, uint32_t value, uint32_t max,
                         uint16_t trackColor, uint16_t fillColor,
                         uint8_t radius = 3, uint8_t z = 0);
    Node* addCircle(const char* id, int16_t cx, int16_t cy, int16_t radius,
                    uint16_t strokeColor, uint8_t strokeWidth = 1,
                    uint16_t fillColor = 0, bool filled = false,
                    uint8_t z = 0);
    Node* addLine(const char* id, int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                  uint16_t color, uint8_t z = 0);
    Node* addQrCode(const char* id, Rect rect, const char* payload,
                    uint8_t moduleSize, uint16_t fgColor, uint16_t bgColor,
                    uint8_t z = 0);
    Node* addTileGrid(const char* id, Rect rect, const uint16_t* tileColors,
                      uint8_t cols, uint8_t rows, uint8_t gap,
                      uint16_t emptyColor, bool fillEmpty = false,
                      uint8_t z = 0);

    Node* addBitmap(const char* id, Rect rect, const uint8_t* pixels,
                    uint16_t sourceWidth, uint16_t sourceHeight,
                    uint16_t foreground, uint16_t background, uint8_t z = 0,
                    uint8_t bitsPerPixel = 1);

    Node* addPolyline(const char* id, const Point* points, uint16_t pointCount,
                      uint16_t color, uint8_t strokeWidth = 1, uint8_t z = 0);

    Node* addImage(const char* id, Rect rect, const uint8_t* data, size_t byteLen,
                   uint16_t sourceWidth, uint16_t sourceHeight,
                   ImageFormat format = ImageFormat::Rgb565,
                   Rect sourceTile = {0, 0, 0, 0}, uint8_t z = 0);

    Node* addTextBlock(const char* id, Rect rect, const char* text,
                       uint16_t fgColor, uint16_t bgColor,
                       TextFont font = TextFont::Default, uint8_t sizeOrPx = 1,
                       TextAlign align = TextAlign::TopLeft,
                       uint8_t linePitch = 0, uint8_t z = 0);

    void render(TFT_eSPI& surface) const;

    /** Render with every node shifted by (dx, dy) — used to draw a scene
     *  inside a sub-region (e.g. below the system status bar) without the
     *  producer needing to know the offset. */
    void render(TFT_eSPI& surface, int16_t dx, int16_t dy) const;

    uint8_t count() const { return count_; }
    uint16_t polylinePointCount() const { return polyPointCount_; }
    /** An add was refused for capacity since clear(); existing nodes remain valid. */
    bool overflowed() const { return overflowed_; }
    const Node* nodes() const { return nodes_; }
    Node* find(const char* id);
    const Node* find(const char* id) const;

private:
    bool ensureNodes();
    bool ensurePolyPoints();
    bool ensureTextArena();
    void releaseStorage();
    Node* addNode(const char* id, NodeKind kind, Rect rect, uint8_t z);

    // Storage is lazily allocated in PSRAM on ESP32 (heap on host) so Scene
    // stays tiny (< 64 B) on task stacks and out of internal RAM.
    Node* nodes_ = nullptr;
    Point* polyPoints_ = nullptr;
    char* textArena_ = nullptr;
    uint16_t polyPointCount_ = 0;
    uint16_t textArenaUsed_ = 0;
    uint8_t count_ = 0;
    bool overflowed_ = false;
};

/** Smooth proportional font sizing and text measurement helpers. */
bool isSupportedSmoothSize(int px);
uint8_t normalizeSmoothSize(int px);
uint8_t defaultLinePitch(TextFont font, uint8_t sizeOrPx);
TextMetrics measureText(const char* text, TextFont font = TextFont::Smooth,
                        uint8_t sizeOrPx = 18);
TextMetrics measureTextBlock(const char* text, int16_t maxWidth,
                             TextFont font = TextFont::Smooth,
                             uint8_t sizeOrPx = 18,
                             uint8_t linePitch = 0,
                             uint16_t maxLines = 0);

uint8_t editableProperties(Node& node, EditableProperty* out, uint8_t maxProps);

/** Shared frame-build scene. Use only inside one app's onDraw; render before returning. */
Scene& scratchScene();

/** Runtime/editor-facing current scene. Defaults to scratchScene(). */
void setCurrentScene(Scene* scene);
Scene& currentScene();
void renderCurrentScene(TFT_eSPI& surface);

/** Developer/editor hooks for the most recently built scene. Runtime only. */
void dumpCurrentScene(Print& out);
bool setOverrideFromText(const char* nodeId, const char* property, const char* value);
bool clearOverride(const char* nodeId, const char* property);
void clearOverrides();
uint8_t overrideCount();

class Builder {
public:
    Builder(Scene& scene, int16_t width, int16_t height);

    void clearContent(uint16_t color);
    void panelHeader(const char* text);
    void panelHeader(const char* id, const char* text);
    void statusLine(const char* id, const char* text, uint16_t color);
    void bigNumber(const char* id, uint32_t value, const char* caption);
    void bigNumber(const char* id, const char* valueText, const char* caption);
    void clockDisplay(const char* id, int hour, int minute, bool highlightHour, bool highlightMinute);
    void onOffRow(const char* id, const char* label, bool on, bool selected);
    enum class RowStyle : uint8_t { Standard, Compact, Stacked };
    // A selected form row; null value gives the label the full row width.
    void settingRow(const char* id, const char* label, const char* value, bool selected,
                    RowStyle style = RowStyle::Standard);
    void emptyState(const char* id, const char* first, const char* second = nullptr);
    void labelCenterMuted(const char* id, const char* text);
    void progressBar(const char* id, uint32_t value, uint32_t max);
    void footer(const char* id, const char* text);
    void footerHints(const char* id, const char* first, const char* second);
    void footerHints3(const char* id, const char* first, const char* second, const char* third);
    void spacer(int16_t pixels = layout::space(2));

    int16_t curY() const { return curY_; }

private:
    Scene& scene_;
    int16_t width_;
    int16_t height_;
    int16_t curY_;
};

}  // namespace scene
}  // namespace ui
