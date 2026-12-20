#include "ui/kami_reply_renderer.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "config/ui_theme.h"
#include "hal/hal_display.h"
#include "ui/agent_conversation.h"
#include "ui/proportional_text.h"
#include "ui/scrollbar_layout.h"

namespace ui {
namespace {

constexpr int kReplyFontPx      = 18;
constexpr int kDocLinePitch     = 22;
constexpr int kDocHeaderHeight  = 68;
constexpr int kDocFooterHeight  = 38;
constexpr int kCardHeaderHeight = 26;
constexpr int kCardMinHeight    = 88;
constexpr uint16_t kCardBorder  = 0xC618;

uint32_t fnv1aPrefix(const char* text, size_t len) {
    uint32_t h = 2166136261u;
    if (!text) return h;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(text[i]);
        h *= 16777619u;
    }
    return h;
}

int countWrappedLines(const char* text, int width, int fontPx = kReplyFontPx) {
    if (!text || !text[0] || width <= 0) return 0;
    int lines = 0;
    const char* p = text;
    while (*p) {
        const auto l = proportional::line(p, width, fontPx);
        if (!l.next) break;
        p += l.next;
        ++lines;
    }
    return lines;
}

const char* skipWrappedLines(const char* text, int lines, int width, int fontPx = kReplyFontPx) {
    if (!text || width <= 0) return "";
    const char* p = text;
    while (*p && lines-- > 0) {
        const auto l = proportional::line(p, width, fontPx);
        if (!l.next) break;
        p += l.next;
    }
    return p;
}

// Returns the 0-based wrapped line index containing `byteOffset` (inclusive of line end).
int lineIndexForOffset(const char* text, size_t byteOffset, int width, int fontPx = kReplyFontPx) {
    if (!text || !text[0] || width <= 0 || byteOffset == 0) return 0;
    int lineIdx = 0;
    size_t consumed = 0;
    const char* p = text;
    while (*p) {
        const auto l = proportional::line(p, width, fontPx);
        if (!l.next) break;
        const size_t nextConsumed = consumed + l.next;
        if (byteOffset <= nextConsumed) return lineIdx;
        consumed = nextConsumed;
        p += l.next;
        ++lineIdx;
    }
    return lineIdx > 0 ? lineIdx - 1 : 0;
}

void drawScrollbarIfNeeded(TFT_eSPI& target, int x, int y, int w, int rows,
                           int totalLines, int scroll) {
    if (totalLines <= rows) return;
    const int railX  = std::min(266, x + w + 10);
    const int trackY = y - 4;
    const int trackH = rows * agent_conversation::pitch;
    const auto thumb = scrollbarThumb(trackY, trackH, rows, totalLines, scroll);
    target.fillRect(railX, trackY, 3, trackH, kUiScrollTrack);
    target.fillRect(railX, thumb.y, 3, thumb.height, kUiScrollThumb);
}

ReplyArtifactHook s_artifactHook{};

class KamiReplyRenderer final : public IReplyRenderer {
public:
    int16_t measureHeight(const ReplyModel& model, int16_t maxWidth) const override {
        if (maxWidth <= 0) return 0;
        const char* body = model.bodyText ? model.bodyText : "";

        switch (model.kind) {
            case ReplyKind::Answer: {
                if (!body[0]) return 0;
                if (maxWidth >= agent_conversation::width &&
                    agent_conversation::answerPx(body) > 0) {
                    return 32;
                }
                const int lines = countWrappedLines(body, maxWidth, kReplyFontPx);
                const int px = lines * agent_conversation::pitch;
                return static_cast<int16_t>(px > 32767 ? 32767 : px);
            }
            case ReplyKind::Streaming: {
                if (!body[0]) return 0;
                const int lines = countWrappedLines(body, maxWidth, kReplyFontPx);
                const int px = lines * agent_conversation::pitch;
                return static_cast<int16_t>(px > 32767 ? 32767 : px);
            }
            case ReplyKind::Document: {
                const int bodyW = std::min<int>(maxWidth, agent_conversation::width);
                const int lines = countWrappedLines(body, bodyW, kReplyFontPx);
                const int footerH = (model.footerText && model.footerText[0]) ? kDocFooterHeight : 0;
                const int px = kDocHeaderHeight + lines * kDocLinePitch + footerH;
                return static_cast<int16_t>(px > 32767 ? 32767 : px);
            }
            case ReplyKind::InlineLuaArtifactCard: {
                if (s_artifactHook.measureHeight) {
                    return s_artifactHook.measureHeight(model, maxWidth, s_artifactHook.ctx);
                }
                const int innerW = std::max(40, static_cast<int>(maxWidth) - 16);
                const int lines = std::max(1, countWrappedLines(body, innerW, 14));
                const int footerH = (model.footerText && model.footerText[0]) ? 18 : 0;
                const int px = std::max(kCardMinHeight, kCardHeaderHeight + 16 + lines * 18 + footerH);
                return static_cast<int16_t>(px > 32767 ? 32767 : px);
            }
        }
        return 0;
    }

    bool render(const ReplyModel& model,
                int16_t x,
                int16_t y,
                int16_t w,
                int16_t h) override {
        if (w <= 0 || h <= 0) return false;
        TFT_eSPI* target = model.surface ? static_cast<TFT_eSPI*>(model.surface)
                                         : &hal::display::tft();
        if (!target) return false;

        activeKind_ = model.kind;
        metrics_.lastHookInvoked = false;

        switch (model.kind) {
            case ReplyKind::Answer:
                return renderAnswer(*target, model, x, y, w, h);
            case ReplyKind::Streaming:
                return renderStreaming(*target, model, x, y, w, h);
            case ReplyKind::Document:
                return renderDocument(*target, model, x, y, w, h);
            case ReplyKind::InlineLuaArtifactCard:
                return renderArtifactCard(*target, model, x, y, w, h);
        }
        return false;
    }

    bool handleScroll(int16_t delta) override {
        if (activeKind_ == ReplyKind::InlineLuaArtifactCard && s_artifactHook.handleScroll) {
            return s_artifactHook.handleScroll(delta, s_artifactHook.ctx);
        }
        const int32_t candidate = static_cast<int32_t>(metrics_.scrollPos) +
                                  static_cast<int32_t>(delta);
        const int16_t clamped = candidate < 0
            ? 0
            : (candidate > metrics_.maxScrollPos ? metrics_.maxScrollPos
                                                 : static_cast<int16_t>(candidate));
        if (clamped == metrics_.scrollPos) return false;
        metrics_.scrollPos = clamped;
        return true;
    }

    const char* name() const override { return "kami_reply_renderer"; }

    ReplyRenderMetrics metrics() const { return metrics_; }

    void resetState() {
        activeKind_       = ReplyKind::Answer;
        streamValid_      = false;
        streamLen_        = 0;
        streamPrefixHash_ = 0;
        streamTotalLines_ = 0;
        streamEndRow_     = 0;
        streamScrollY_    = 0;
        streamRevision_   = 0;
        streamX_ = streamY_ = streamW_ = streamH_ = 0;
        streamPageIndex_  = 0;
        streamPageCount_  = 1;
        metrics_          = ReplyRenderMetrics{};
    }

private:
    bool renderAnswer(TFT_eSPI& target, const ReplyModel& model,
                      int16_t x, int16_t y, int16_t w, int16_t h) {
        streamValid_ = false;
        const char* body = model.bodyText ? model.bodyText : "";

        // Compact single-line big answer slot (under large listening-size eyes).
        if (h <= 40) {
            const int ansPx = agent_conversation::answerPx(body);
            if (ansPx > 0) {
                agent_conversation::answer(target, body, ansPx, y + 24);
                if (model.pageCount > 1) {
                    agent_conversation::pageMarker(target, model.pageIndex, model.pageCount);
                }
                metrics_.scrollPos       = 0;
                metrics_.maxScrollPos    = 0;
                metrics_.lastDirtyY      = y;
                metrics_.lastDirtyH      = h;
                metrics_.lastIncremental = false;
                hal::display::markDirty(y, h);
                return true;
            }
        }

        const int rows = std::max(1, static_cast<int>(h) / agent_conversation::pitch);
        const int totalLines = countWrappedLines(body, w, kReplyFontPx);
        const int maxScroll  = std::max(0, totalLines - rows);
        const int scroll     = std::max(0, std::min(maxScroll, static_cast<int>(model.scrollY)));

        agent_conversation::centeredRows(target, skipWrappedLines(body, scroll, w, kReplyFontPx),
                                         x, y, w, rows, kReplyFontPx, agent_conversation::pitch);
        drawScrollbarIfNeeded(target, x, y, w, rows, totalLines, scroll);
        if (model.pageCount > 1) {
            agent_conversation::pageMarker(target, model.pageIndex, model.pageCount);
        }

        metrics_.scrollPos       = static_cast<int16_t>(scroll);
        metrics_.maxScrollPos    = static_cast<int16_t>(maxScroll);
        metrics_.lastDirtyY      = y;
        metrics_.lastDirtyH      = h;
        metrics_.lastIncremental = false;
        hal::display::markDirty(y, h);
        return true;
    }

    bool renderStreaming(TFT_eSPI& target, const ReplyModel& model,
                         int16_t x, int16_t y, int16_t w, int16_t h) {
        const char* body = model.bodyText ? model.bodyText : "";
        const size_t bodyLen = std::strlen(body);
        const int pitch      = agent_conversation::pitch;
        const int rows       = std::max(1, static_cast<int>(h) / pitch);
        const int totalLines = countWrappedLines(body, w, kReplyFontPx);
        const int maxScroll  = std::max(0, totalLines - rows);
        const int scroll     = std::max(0, std::min(maxScroll, static_cast<int>(model.scrollY)));
        const int endLine    = totalLines > 0 ? totalLines - 1 : 0;
        const int endRow     = endLine - scroll;

        const bool sameFrame = !model.dirty && streamValid_ &&
                               x == streamX_ && y == streamY_ &&
                               w == streamW_ && h == streamH_ &&
                               scroll == streamScrollY_ &&
                               model.pageIndex == streamPageIndex_ &&
                               model.pageCount == streamPageCount_;

        if (sameFrame) {
            const uint32_t prefixHash = bodyLen >= streamLen_
                ? fnv1aPrefix(body, streamLen_) : 0u;
            if (bodyLen == streamLen_ && prefixHash == streamPrefixHash_ &&
                model.revision == streamRevision_) {
                metrics_.scrollPos       = static_cast<int16_t>(scroll);
                metrics_.maxScrollPos    = static_cast<int16_t>(maxScroll);
                metrics_.lastDirtyY      = y;
                metrics_.lastDirtyH      = 0;
                metrics_.lastIncremental = true;
                return false;
            }
            if (bodyLen > streamLen_ && prefixHash == streamPrefixHash_) {
                const int appendLine = lineIndexForOffset(body, streamLen_, w, kReplyFontPx);
                const int appendRow  = appendLine - scroll;
                const int startRow   = std::max(0, std::min(appendRow, streamEndRow_));
                if (startRow >= rows) {
                    const bool barChanged = totalLines != streamTotalLines_ && totalLines > rows;
                    if (barChanged) {
                        drawScrollbarIfNeeded(target, x, y, w, rows, totalLines, scroll);
                        hal::display::markDirty(y - 4, rows * pitch);
                    }
                    cacheStreamState(body, bodyLen, totalLines, endRow, scroll, model, x, y, w, h);
                    metrics_.scrollPos       = static_cast<int16_t>(scroll);
                    metrics_.maxScrollPos    = static_cast<int16_t>(maxScroll);
                    metrics_.lastDirtyY      = static_cast<int16_t>(barChanged ? (y - 4) : y);
                    metrics_.lastDirtyH      = static_cast<int16_t>(barChanged ? (rows * pitch) : 0);
                    metrics_.lastIncremental = true;
                    return barChanged;
                }

                const int visibleLines = std::min(rows, std::max(0, totalLines - scroll));
                const int dirtyRows    = std::max(1, visibleLines - startRow);
                const int dirtyY       = y + startRow * pitch;
                const int dirtyH       = dirtyRows * pitch;

                target.fillRect(x, dirtyY, w, dirtyH, kUiBg);
                // Lines are centred, so a growing line is repainted whole.
                agent_conversation::centeredRows(target,
                                                 skipWrappedLines(body, scroll + startRow, w, kReplyFontPx),
                                                 x, dirtyY, w, dirtyRows, kReplyFontPx, pitch);
                if (totalLines > rows) {
                    drawScrollbarIfNeeded(target, x, y, w, rows, totalLines, scroll);
                }
                hal::display::markDirty(dirtyY, dirtyH);
                cacheStreamState(body, bodyLen, totalLines, endRow, scroll, model, x, y, w, h);
                metrics_.scrollPos       = static_cast<int16_t>(scroll);
                metrics_.maxScrollPos    = static_cast<int16_t>(maxScroll);
                metrics_.lastDirtyY      = static_cast<int16_t>(dirtyY);
                metrics_.lastDirtyH      = static_cast<int16_t>(dirtyH);
                metrics_.lastIncremental = true;
                return true;
            }
        }

        // Full reply-region paint (first frame, dirty canvas, scroll change, or replaced prefix).
        target.fillRect(x, y, w, h, kUiBg);
        agent_conversation::centeredRows(target, skipWrappedLines(body, scroll, w, kReplyFontPx),
                                         x, y, w, rows, kReplyFontPx, pitch);
        drawScrollbarIfNeeded(target, x, y, w, rows, totalLines, scroll);
        if (model.pageCount > 1) {
            agent_conversation::pageMarker(target, model.pageIndex, model.pageCount);
        }
        hal::display::markDirty(y, h);
        cacheStreamState(body, bodyLen, totalLines, endRow, scroll, model, x, y, w, h);
        metrics_.scrollPos       = static_cast<int16_t>(scroll);
        metrics_.maxScrollPos    = static_cast<int16_t>(maxScroll);
        metrics_.lastDirtyY      = y;
        metrics_.lastDirtyH      = h;
        metrics_.lastIncremental = false;
        return true;
    }

    bool renderDocument(TFT_eSPI& target, const ReplyModel& model,
                        int16_t /*x*/, int16_t y, int16_t /*w*/, int16_t h) {
        streamValid_ = false;
        const char* title  = (model.title && model.title[0]) ? model.title : "Note";
        const char* body   = model.bodyText ? model.bodyText : "";
        const char* footer = (model.footerText && model.footerText[0]) ? model.footerText : nullptr;
        const int visibleRows = agent_conversation::documentRows(footer != nullptr);
        const int totalLines  = countWrappedLines(body, agent_conversation::width, kReplyFontPx);
        const int maxScroll   = std::max(0, totalLines - visibleRows);
        const int scroll      = std::max(0, std::min(maxScroll, static_cast<int>(model.scrollY)));

        agent_conversation::document(target, title, body, scroll,
                                     model.truncated, footer, model.streamingActive);
        metrics_.scrollPos       = static_cast<int16_t>(scroll);
        metrics_.maxScrollPos    = static_cast<int16_t>(maxScroll);
        metrics_.lastDirtyY      = y;
        metrics_.lastDirtyH      = h;
        metrics_.lastIncremental = false;
        hal::display::markDirty(y, h);
        return true;
    }

    bool renderArtifactCard(TFT_eSPI& target, const ReplyModel& model,
                            int16_t x, int16_t y, int16_t w, int16_t h) {
        streamValid_ = false;
        target.fillRect(x, y, w, h, kUiBg);
        target.drawRect(x, y, w, h, kCardBorder);

        const char* title = (model.title && model.title[0]) ? model.title : "Artifact Card";
        if (w > 16 && h > 16) {
            proportional::paragraph(target, title, x + 8, y + 4, w - 16, 1, 14, 18,
                                    kUiFg, kUiBg);
        }
        if (w > 16 && h > kCardHeaderHeight) {
            target.fillRect(x + 8, y + kCardHeaderHeight - 2, w - 16, 1, kCardBorder);
        }

        const int16_t innerX = static_cast<int16_t>(x + 8);
        const int16_t innerY = static_cast<int16_t>(y + kCardHeaderHeight + 2);
        const int16_t innerW = static_cast<int16_t>(w > 16 ? w - 16 : 0);
        const int16_t innerH = static_cast<int16_t>(h > kCardHeaderHeight + 6
                                                    ? h - kCardHeaderHeight - 6 : 0);

        bool hookRendered = false;
        if (s_artifactHook.render && innerW > 0 && innerH > 0) {
            hookRendered = s_artifactHook.render(model, innerX, innerY, innerW, innerH,
                                                 s_artifactHook.ctx);
        }

        if (!hookRendered && innerW > 0 && innerH > 0) {
            const int bodyRows = std::max(1, static_cast<int>(innerH) / 18);
            if (model.bodyText && model.bodyText[0]) {
                proportional::paragraph(target, model.bodyText, innerX, innerY, innerW,
                                        bodyRows, 14, 18, kUiFg, kUiBg);
            } else {
                char summary[64];
                std::snprintf(summary, sizeof(summary), "Artifact #%lu (%lu B)",
                              static_cast<unsigned long>(model.artifactId),
                              static_cast<unsigned long>(model.luaPayloadBytes));
                proportional::paragraph(target, summary, innerX, innerY, innerW,
                                        1, 14, 18, agent_conversation::kInterim, kUiBg);
            }
            if (model.footerText && model.footerText[0] && innerH >= 36) {
                proportional::paragraph(target, model.footerText, innerX,
                                        innerY + innerH - 16, innerW, 1, 12, 16,
                                        agent_conversation::kInterim, kUiBg);
            }
        }

        const int16_t maxScroll = model.maxScrollY > 0 ? model.maxScrollY : 0;
        const int16_t clampedScroll = model.scrollY < 0
            ? 0 : (model.scrollY > maxScroll ? maxScroll : model.scrollY);
        metrics_.scrollPos       = clampedScroll;
        metrics_.maxScrollPos    = maxScroll;
        metrics_.lastDirtyY      = y;
        metrics_.lastDirtyH      = h;
        metrics_.lastIncremental = false;
        metrics_.lastHookInvoked = hookRendered;
        hal::display::markDirty(y, h);
        return true;
    }

    void cacheStreamState(const char* body, size_t bodyLen, int totalLines, int endRow,
                          int scroll, const ReplyModel& model,
                          int16_t x, int16_t y, int16_t w, int16_t h) {
        streamValid_      = true;
        streamLen_        = bodyLen;
        streamPrefixHash_ = fnv1aPrefix(body, bodyLen);
        streamTotalLines_ = totalLines;
        streamEndRow_     = endRow < 0 ? 0 : endRow;
        streamScrollY_    = scroll;
        streamRevision_   = model.revision;
        streamX_          = x;
        streamY_          = y;
        streamW_          = w;
        streamH_          = h;
        streamPageIndex_  = model.pageIndex;
        streamPageCount_  = model.pageCount;
    }

    ReplyKind          activeKind_       = ReplyKind::Answer;
    bool               streamValid_      = false;
    size_t             streamLen_        = 0;
    uint32_t           streamPrefixHash_ = 0;
    int                streamTotalLines_ = 0;
    int                streamEndRow_     = 0;
    int                streamScrollY_    = 0;
    uint32_t           streamRevision_   = 0;
    int16_t            streamX_          = 0;
    int16_t            streamY_          = 0;
    int16_t            streamW_          = 0;
    int16_t            streamH_          = 0;
    uint16_t           streamPageIndex_  = 0;
    uint16_t           streamPageCount_  = 1;
    ReplyRenderMetrics metrics_{};
};

KamiReplyRenderer s_defaultReplyRenderer;
IReplyRenderer*   s_activeReplyRenderer = &s_defaultReplyRenderer;

}  // namespace

void setReplyArtifactHook(const ReplyArtifactHook* hook) {
    s_artifactHook = hook ? *hook : ReplyArtifactHook{};
}

ReplyArtifactHook replyArtifactHook() {
    return s_artifactHook;
}

IReplyRenderer& defaultReplyRenderer() {
    return s_defaultReplyRenderer;
}

void setReplyRenderer(IReplyRenderer* renderer) {
    s_activeReplyRenderer = renderer ? renderer : &s_defaultReplyRenderer;
}

IReplyRenderer* replyRenderer() {
    return s_activeReplyRenderer ? s_activeReplyRenderer : &s_defaultReplyRenderer;
}

ReplyRenderMetrics replyRenderMetrics() {
    return s_defaultReplyRenderer.metrics();
}

void resetReplyRenderState() {
    s_defaultReplyRenderer.resetState();
}

}  // namespace ui
