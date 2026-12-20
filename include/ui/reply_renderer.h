#pragma once

/**
 * @file reply_renderer.h
 * @brief Frozen IReplyRenderer contract decoupling Agent reply presentation.
 *
 * Separates Agent reply layout, scrolling, and painting (short answers, live
 * streaming replies, saved documents, and inline Lua artifact cards) from
 * Agent workflow/transport state.
 *
 * UI task only. Zero hardware, service, or app imports.
 */

#include <cstdint>
#include <type_traits>

namespace ui {

/** All 4 supported Agent reply presentation kinds. */
enum class ReplyKind : uint8_t {
    Answer = 0,
    Streaming,
    Document,
    InlineLuaArtifactCard
};

static constexpr uint8_t kReplyKindCount = 4;

constexpr const char* replyKindName(ReplyKind kind) {
    return kind == ReplyKind::Answer                ? "Answer"
         : kind == ReplyKind::Streaming             ? "Streaming"
         : kind == ReplyKind::Document              ? "Document"
         : kind == ReplyKind::InlineLuaArtifactCard ? "InlineLuaArtifactCard"
                                                    : "Unknown";
}

/**
 * Borrowed view model describing the current Agent reply frame.
 * String and Lua payload pointers remain owned by the caller for the duration
 * of measureHeight() / render() on the UI task.
 */
struct ReplyModel {
    ReplyKind   kind            = ReplyKind::Answer;
    bool        streamingActive = false;
    bool        truncated       = false;
    bool        dirty           = true;
    const char* title           = nullptr;
    const char* bodyText        = nullptr;
    const char* footerText      = nullptr;
    int16_t     scrollY         = 0;
    int16_t     maxScrollY      = 0;
    uint16_t    pageIndex       = 0;
    uint16_t    pageCount       = 1;
    uint32_t    revision        = 0;
    uint32_t    artifactId      = 0;
    const char* luaPayload      = nullptr;
    uint32_t    luaPayloadBytes = 0;
    void*       surface         = nullptr;  // Borrowed framebuffer / direct-band target
};

static_assert(std::is_trivially_copyable<ReplyModel>::value,
              "ui::ReplyModel must be trivially copyable");

/**
 * Abstract Agent reply renderer contract.
 * Implementations live under src/ui/ and run synchronously on the UI task.
 */
class IReplyRenderer {
public:
    virtual ~IReplyRenderer() = default;

    /** Measure total rendered content height (px) for `model` within `maxWidth`. */
    virtual int16_t measureHeight(const ReplyModel& model, int16_t maxWidth) const = 0;

    /**
     * Render `model` clipped to the canvas rectangle (x, y, w, h).
     * Returns true if pixels were rendered.
     */
    virtual bool render(const ReplyModel& model,
                        int16_t x,
                        int16_t y,
                        int16_t w,
                        int16_t h) = 0;

    /** Apply a scroll delta (lines or pixels per renderer convention). Returns true if scroll changed. */
    virtual bool handleScroll(int16_t delta) = 0;

    /** Stable renderer implementation name for diagnostics. */
    virtual const char* name() const = 0;
};

/**
 * UI-task reply renderer registry declared cleanly for Step 5B composition.
 */
void setReplyRenderer(IReplyRenderer* renderer);
IReplyRenderer* replyRenderer();

}  // namespace ui
