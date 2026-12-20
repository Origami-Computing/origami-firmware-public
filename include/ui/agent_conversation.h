#pragma once
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include "config/ui_theme.h"
#include "ui/pixel_dialogue_frame.h"
#include "ui/proportional_text.h"
#include "ui/eye_rig_raster.h"
#include "ui/scrollbar_layout.h"
#include "ui/shoulder_icons.h"

// Shared painter for the Kami voice conversation (see docs/voice-turns.md).
// Full-panel geometry: the status bar is hidden outside Home. Two eye sizes
// only: the Home eyes (listening, thinking, one-line answers, notices) and the
// small eyes (replies, documents, onboarding). Your words sit on one line under
// the Home eyes and slide left, fading at the left edge, once they outgrow it.
// Reply and document text is centred; anything longer than its rows gets the
// shared scroll bar.
// Pure drawing: no app state, I/O or owned surface. UI task only.
namespace ui { namespace agent_conversation {

constexpr int x = 24, width = 232;          // reply text column
constexpr int replyY = 84, pitch = 24, replyRows = 5;
// The one small eye size (replies, documents, onboarding): the last frame of the
// cached Home travel path.
constexpr float kTravelEnd = .75f;
constexpr float kSmallNominal = 88.f + (16.f / 2.2f - 88.f) * kTravelEnd;
constexpr float kSmallSpacing = .9f + .1f * kTravelEnd;
constexpr float kSmallCenterY = 46.f;
constexpr int onboardingReplyRows = 4;
constexpr int onboardingFooterY = 204, onboardingFooterH = 32;
constexpr int onboardingBadgeW = 21, onboardingBadgeH = 18, onboardingBadgeY = 208;
constexpr int onboardingNoticeX = 22, onboardingNoticeY = 78, onboardingNoticeW = 236, onboardingNoticeH = 122;
constexpr int onboardingNoticeTextX = 36, onboardingNoticeTextY = 92, onboardingNoticeTextW = 208, onboardingNoticeRows = 4;
constexpr int lineBaseline = 216;           // your one line / hints, below the Home eye band (≤194)
constexpr int answerBaseline = 194;         // one-line answer, clear of the row beneath it
constexpr int answerLift = -22;             // its large eyes rise by the same amount
constexpr int bottomTop = 200, bottomH = 40; // the line / button row, the only text that animates
constexpr int fadeFrom = 16, fadeTo = 72;   // left-edge fade of an overflowing line
constexpr uint16_t kInterim = 0x8C71;       // interim and sent words
constexpr uint16_t kLive = 0xF945;          // Kami red: agent-mode microphone marker

inline int replyRowsFor(bool onboardingTalk, bool handsFree = false) {
    return onboardingTalk ? onboardingReplyRows : (handsFree ? replyRows - 1 : replyRows);
}

inline const char* skip(const char* text, int lines) {
    while (*text && lines-- > 0) { auto l = proportional::line(text, width, 18); if (!l.next) break; text += l.next; }
    return text;
}
inline int count(const char* text) {
    int n = 0; while (*text) { auto l = proportional::line(text, width, 18); if (!l.next) break; text += l.next; ++n; } return n;
}

// Eye geometry between the listening size (t=0) and the reply size (t=1).
struct EyeFrame { float t = 0, open = 1, offsetX = 0, offsetY = 0; };
inline float lerp(float a, float b, float t) { return a + (b - a) * t; }
inline float eyeNominal(float t) { return lerp(64.f, 26.f, t); }
inline float eyeCenterY(float t) { return lerp(98.f, 40.f, t); }

template<class C> void clear(C& c) { c.fillRect(0, 0, 280, 240, kUiBg); }

// Wrapped text with every line centred in [left, left+w): rows from top y.
// Returns the number of lines drawn.
template<class C> int centeredRows(C& c, const char* s, int left, int y, int w, int rows, int px, int rowPitch,
                                   uint16_t ink = kUiFg) {
    int n = 0;
    while (s && *s && n < rows) {
        auto l = proportional::line(s, w, px); if (!l.next) break;
        char value[160]; const unsigned bytes = std::min<unsigned>(l.bytes, sizeof(value) - 1);
        memcpy(value, s, bytes); value[bytes] = 0;
        const int lw = proportional::width(value, px);
        proportional::text(c, value, left + (w - lw) / 2, y + n * rowPitch, px, ink, kUiBg);
        s += l.next; ++n;
    }
    return n;
}

// The shared scroll bar beside a block of `rows` rows starting at y.
template<class C> void scrollBar(C& c, int y, int rows, int total, int scroll, int rowPitch = pitch, int barX = 266) {
    if (total <= rows) return;
    const int trackY = y - 4, trackH = rows * rowPitch;
    const auto thumb = scrollbarThumb(trackY, trackH, rows, total, scroll);
    c.fillRect(barX, trackY, 3, trackH, kUiScrollTrack);
    c.fillRect(barX, thumb.y, 3, thumb.height, kUiScrollThumb);
}

// The small eyes, clearing the band above the reply text.
template<class C> void smallEyes(C& c, const eye_rig::Pose& pose, float open = 1, float dx = 0, float dy = 0) {
    const int h = (int)(kSmallNominal * 91.f / 67.f * 1.3f) + 8;
    const int top = std::max(0, (int)kSmallCenterY - h / 2);
    c.fillRect(0, 0, 280, replyY - 4, kUiBg);
    eye_rig::drawRaster(c, 0, top, 280, std::min(h, replyY - 4 - top), pose, open, kUiBg, kSmallNominal,
                        dx, dy, false, 255, 0, -1, kSmallSpacing, 1);
}

template<class C> void eyes(C& c, const eye_rig::Pose& pose, const EyeFrame& f) {
    const float nominal = eyeNominal(f.t);
    const int h = (int)(nominal * 91.f / 67.f * 1.3f) + 8;
    const int top = (int)eyeCenterY(f.t) - h / 2;
    eye_rig::drawRaster(c, 0, top, 280, h, pose, f.open, kUiBg, nominal, f.offsetX, f.offsetY,
                        false, 255, 0, -1, eye_rig::kHomeSpacing, 1);
}

// One line at the line baseline with per-pixel ink: inkAt(character, x) picks the
// colour. With fade, pixels left of fadeTo fade into the background.
template<class C, class Ink> void fadedRun(C& c, const char* s, int left, int px, bool fade, Ink inkAt) {
    const auto& f = proportional::font(px);
    unsigned advance = 0;
    for (const char* p = s; *p; ++p) {
        const unsigned char ch = (unsigned char)*p < 32 ? ' ' : (unsigned char)*p;
        const auto& g = proportional::glyph(ch, px);
        const int gx = left + int((advance + 32) / 64) + g.x;
        advance += g.advance;
        if (gx + g.w <= 0 || ch == ' ') continue;
        if (gx >= 280) break;
        for (int col = 0; col < g.w; ++col) {
            const int px0 = gx + col;
            if (px0 < 0 || px0 >= 280 || (fade && px0 <= fadeFrom)) continue;
            const uint16_t color = inkAt(p, px0);
            for (int row = 0; row < g.h; ++row) {
                unsigned a = f.pixels[g.offset + row * g.w + col];
                if (a && fade && px0 < fadeTo) a = a * unsigned(px0 - fadeFrom) / unsigned(fadeTo - fadeFrom);
                if (a) c.fillRect(px0, lineBaseline + g.y + row, 1, 1, proportional::blend(color, kUiBg, a));
            }
        }
    }
}

// Your words: centred while they fit, then anchored right and faded at the left.
template<class C, class Ink> void words(C& c, const char* text, Ink inkAt) {
    const int w = proportional::width(text, 18);
    const bool fits = w <= width;
    fadedRun(c, text, fits ? 140 - w / 2 : x + width - w, 18, !fits, inkAt);
}
// interim=true shows the last (still changing) word in grey.
template<class C> void line(C& c, const char* text, bool interim) {
    if (!text || !*text) return;
    const char* greyFrom = nullptr;
    if (interim) { const char* sp = strrchr(text, ' '); greyFrom = sp ? sp + 1 : text; }
    words(c, text, [greyFrom](const char* p, int) { return greyFrom && p >= greyFrom ? kInterim : kUiFg; });
}

// Kami is reading your words: they turn grey and a soft light crosses them,
// entering left of the line and leaving past its right end every kSheenMs.
constexpr uint32_t kSheenMs = 2400;
constexpr uint16_t kSheen = 0xE71C;
inline uint16_t sheenInk(int column, uint32_t ageMs) {
    constexpr float kBand = 90.f, kFrom = -110.f, kTo = 300.f;
    const float u = (column + .5f - kFrom - (kTo - kFrom) * (ageMs % kSheenMs) / kSheenMs) / kBand;
    if (u <= 0 || u >= 1) return kInterim;
    return proportional::blend(kSheen, kInterim, unsigned((u < .5f ? u : 1 - u) * 510.f));
}
template<class C> void readingLine(C& c, const char* text, uint32_t ageMs) {
    words(c, text && *text ? text : "Thinking...", [ageMs](const char*, int column) { return sheenInk(column, ageMs); });
}

// A short answer that fits one line stays big under the listening-size eyes.
constexpr int kAnswerPx = 24, kAnswerFallbackPx = 20;
inline int answerPx(const char* text) {
    if (!text || !*text || strchr(text, '\n')) return 0;
    if (proportional::width(text, kAnswerPx) <= width) return kAnswerPx;
    if (proportional::width(text, kAnswerFallbackPx) <= width) return kAnswerFallbackPx;
    return 0;
}
template<class C> void answer(C& c, const char* text, int px, int baseline = answerBaseline) {
    const int w = proportional::width(text, px);
    proportional::atBaseline(c, text, 140 - w / 2, baseline, px, kUiFg, kUiBg);
}

template<class C> void hint(C& c, const char* text) {
    const int w = proportional::width(text, 16);
    proportional::atBaseline(c, text, 140 - w / 2, lineBaseline, 16, kInterim, kUiBg);
}

// Onboarding Talk replies only: "2 of 3" in the top-right corner.
template<class C> void pageMarker(C& c, int index, int total) {
    if (total < 2) return;
    char label[16]; snprintf(label, sizeof(label), "%d of %d", index + 1, total);
    const int w = proportional::width(label, 12);
    proportional::atBaseline(c, label, 256 - w, 22, 12, kInterim, kUiBg);
}

// Antialiased disc; the centre is a point between pixels, as in the vector design.
template<class C> void disc(C& c, float cx, float cy, float r, uint16_t ink, float opacity = 1) {
    const int x0 = std::max(0, (int)floorf(cx - r)), x1 = std::min(280, (int)ceilf(cx + r));
    const int y0 = std::max(0, (int)floorf(cy - r)), y1 = std::min(240, (int)ceilf(cy + r));
    for (int py = y0; py < y1; ++py) for (int px = x0; px < x1; ++px) {
        int inside = 0;
        for (int s = 0; s < 16; ++s) {
            const float dx = px + (s % 4 + .5f) / 4.f - cx, dy = py + (s / 4 + .5f) / 4.f - cy;
            inside += dx * dx + dy * dy <= r * r;
        }
        const unsigned a = unsigned(inside * 255 / 16 * opacity + .5f);
        if (a) c.fillRect(px, py, 1, 1, proportional::blend(ink, kUiBg, a));
    }
}

// ── Button rows ──────────────────────────────────────────────────────────────
// Every label says what its button does right now; no label, no action.
struct Footer {
    const char* a = nullptr;            // left shoulder: "Exit" / "Back"
    const char* b = nullptr;            // right shoulder: "Next" / "Exit"
    int page = 0, pages = 0;            // dots for several pages, a count past kMaxDots
};
constexpr int footerBaseline = 222, footerIconY = 207;
constexpr int kMaxDots = 5;             // a sixth would crowd "Back"
template<class C> void footer(C& c, const Footer& f) {
    using shoulder_icons::Side;
    if (f.a) {
        shoulder_icons::draw(c, Side::A, 24, footerIconY);
        proportional::atBaseline(c, f.a, 54, footerBaseline, 18, kInterim, kUiBg);
    }
    if (f.b) {
        proportional::atBaseline(c, f.b, 226 - proportional::width(f.b, 18), footerBaseline, 18, kUiFg, kUiBg);
        shoulder_icons::draw(c, Side::B, 232, footerIconY);
    }
    if (f.pages > kMaxDots) {
        char label[16]; snprintf(label, sizeof(label), "%d of %d", f.page + 1, f.pages);
        proportional::atBaseline(c, label, 135 - proportional::width(label, 12) / 2, 220, 12, kInterim, kUiBg);  // ink centred under the dots
    } else if (f.pages > 1) {
        for (int i = 0; i < f.pages; ++i)
            disc(c, 140 + (i - (f.pages - 1) * .5f) * 13, 216, 3.2f, i <= f.page ? kUiFg : kUiScrollTrack);
    }
}

// Hands-free: how to stop on the left, that it is locked on the right.
constexpr int kPadlockW = 10, kPadlockH = 13;
constexpr uint8_t kPadlock[kPadlockW * kPadlockH] = {
    0, 0, 26, 168, 244, 244, 168, 26, 0, 0,
    0, 11, 217, 251, 176, 176, 251, 217, 11, 0,
    0, 107, 255, 94, 0, 0, 94, 255, 107, 0,
    0, 153, 255, 4, 0, 0, 4, 255, 153, 0,
    0, 159, 255, 0, 0, 0, 0, 255, 159, 0,
    84, 229, 255, 207, 207, 207, 207, 255, 229, 84,
    241, 255, 255, 255, 255, 255, 255, 255, 255, 241,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    227, 255, 255, 255, 255, 255, 255, 255, 255, 227,
    48, 150, 159, 159, 159, 159, 159, 159, 150, 48,
};
template<class C> void handsFreeRow(C& c) {
    shoulder_icons::draw(c, shoulder_icons::Side::A, 28, 10);
    proportional::atBaseline(c, "Stop", 57, 22, 12, kInterim, kUiBg);
    const int left = 256 - proportional::width("Hands-free", 12);
    proportional::atBaseline(c, "Hands-free", left, 22, 12, kInterim, kUiBg);
    for (int row = 0; row < kPadlockH; ++row) for (int col = 0; col < kPadlockW; ++col)
        if (const unsigned a = kPadlock[row * kPadlockW + col])
            c.fillRect(left - 15 + col, 10 + row, 1, 1, proportional::blend(kInterim, kUiBg, a));
}

// Hands-free: the microphone is open. A ring grows out of the dot and fades,
// fast at first, every kRingMs.
constexpr uint32_t kRingMs = 1900;
template<class C> void liveDot(C& c, uint32_t ageMs) {
    const float p = eye_rig::bezier((ageMs % kRingMs) / float(kRingMs), .2f, .6f, .35f, 1);
    disc(c, 14, 210, lerp(4, 10.8f, p), kLive, .55f * (1 - p));
    disc(c, 14, 210, 4, kLive);
}

// Kami's reply: measured lines from `scroll`, with the shared scrollbar geometry.
template<class C> void reply(C& c, const char* text, int scroll, int rows) {
    centeredRows(c, skip(text, scroll), x, replyY, width, rows, 18, pitch);
    scrollBar(c, replyY, rows, count(text), scroll);
}

// Shared onboarding Talk exit footer: A-button badge + "Press A to continue"
// centered inside display_safe_area::kProfile {3, 5, 1, 1, 39, 2} (x >= 40, w <= 200, y = 204..236).
template<class C> void onboardingTalkFooter(C& c, uint16_t bg = kUiBg) {
    c.fillRect(40, onboardingFooterY, 200, onboardingFooterH, bg);
    const char* label = "Press A to continue";
    constexpr int kTextPx = 16;
    constexpr int kGap = 6;
    constexpr int kRadius = 5;
    const int labelW = proportional::width(label, kTextPx);
    const int totalW = onboardingBadgeW + kGap + labelW;
    const int startX = (280 - totalW) / 2;
    const int badgeX = startX;
    const int badgeY = onboardingBadgeY;

    // 4x supersampled rounded A-button badge in Kami red with centered white 'A'.
    for (int row = 0; row < onboardingBadgeH; ++row) {
        int runStart = -1;
        uint16_t lastInk = bg;
        for (int col = 0; col <= onboardingBadgeW; ++col) {
            uint16_t ink = bg;
            if (col < onboardingBadgeW) {
                unsigned cov = 0;
                for (int sy = 0; sy < 4; ++sy) for (int sx = 0; sx < 4; ++sx) {
                    const float px = col + (sx + 0.5f) / 4.f;
                    const float py = row + (sy + 0.5f) / 4.f;
                    const float cx = std::max(float(kRadius), std::min(float(onboardingBadgeW - kRadius), px));
                    const float cy = std::max(float(kRadius), std::min(float(onboardingBadgeH - kRadius), py));
                    const float dx = px - cx, dy = py - cy;
                    if (dx * dx + dy * dy <= float(kRadius * kRadius)) ++cov;
                }
                if (cov) ink = proportional::blend(kLive, bg, cov * 255u / 16u);
            }
            if (runStart >= 0 && (ink != lastInk || col == onboardingBadgeW)) {
                c.fillRect(badgeX + runStart, badgeY + row, col - runStart, 1, lastInk);
                runStart = -1;
            }
            if (col < onboardingBadgeW && ink != bg && runStart < 0) runStart = col;
            lastInk = ink;
        }
    }
    const int glyphAW = proportional::width("A", 12);
    proportional::atBaseline(c, "A", badgeX + (onboardingBadgeW - glyphAW) / 2,
                             proportional::rowBaseline(badgeY, onboardingBadgeH, 12), 12, kUiBg, kLive);
    proportional::atBaseline(c, label, badgeX + onboardingBadgeW + kGap,
                             proportional::rowBaseline(badgeY, onboardingBadgeH, kTextPx), kTextPx, kUiFg, bg);
}

// Shared Screen Studio / host preview of onboarding Talk Stage::Reply.
template<class C> void onboardingTalkReplyScene(C& c, const char* text, int scroll = 0, int page = 0, int pages = 1) {
    clear(c);
    const int eyeH = (int)(kSmallNominal * 91.f / 67.f * 1.3f) + 8;
    eye_rig::RectSurface<C> eyesSurface{c, kUiBg};
    eye_rig::drawRaster(eyesSurface, 0, (int)kSmallCenterY - eyeH / 2, 280, eyeH,
                        eye_rig::kPresets[0].pose, 1.0f, kUiBg, kSmallNominal,
                        0.0f, 0.0f, false, 255, 0, -1, kSmallSpacing, 1.0f);
    const int totalLines = count(text ? text : "");
    const int maxScroll = std::max(0, totalLines - onboardingReplyRows);
    const int clampedScroll = std::max(0, std::min(maxScroll, scroll));
    reply(c, text ? text : "", clampedScroll, onboardingReplyRows);
    pageMarker(c, page, pages);
    onboardingTalkFooter(c, kUiBg);
}

// Shared onboarding Talk notice text + footer (unboxed, centered; used by both firmware and Screen Studio).
template<class C> void onboardingTalkNoticeBox(C& c, const char* message) {
    const char* src = message ? message : "";
    int lines = 0;
    for (const char* p = src; *p && lines < onboardingNoticeRows; ) {
        auto l = proportional::line(p, onboardingNoticeTextW, 18);
        if (!l.next) break;
        ++lines;
        p += l.next;
    }
    const int textH = lines > 0 ? (lines - 1) * pitch + proportional::height("Ag", 18) : 0;
    const int startY = onboardingNoticeY + std::max(0, (onboardingNoticeH - textH) / 2);
    int row = 0;
    for (const char* p = src; *p && row < onboardingNoticeRows; ++row) {
        auto l = proportional::line(p, onboardingNoticeTextW, 18);
        if (!l.next) break;
        char buf[160];
        const unsigned n = std::min<unsigned>(l.bytes, sizeof(buf) - 1);
        memcpy(buf, p, n);
        buf[n] = '\0';
        const int w = proportional::width(buf, 18);
        proportional::atBaseline(c, buf, (280 - w) / 2,
                                 startY + row * pitch - proportional::top("Ag", 18),
                                 18, kUiFg, kUiBg);
        p += l.next;
    }
    onboardingTalkFooter(c, kUiBg);
}

// Documents: the small eyes above, then the document inside the standard
// dialogue border (ui/pixel_dialogue_frame.h): centred title, status and body,
// with the scroll bar inside the border's rails.
constexpr int docBoxX = 6, docBoxY = 78, docBoxW = 268, docBoxH = 160;
constexpr int docX = 28, docWidth = 224, docBarX = 255;
constexpr int docTitleY = 88, docStatusY = 110, docBodyY = 130;
inline int documentRows(bool footer) { return footer ? 2 : 4; }
template<class C> void document(C& canvas,const char* title,const char* value,int scroll,bool truncated,const char* footer=nullptr,bool preview=false) {
    canvas.fillRect(0, docBoxY, 280, 240 - docBoxY, kUiBg);
    pixel_dialogue::draw(canvas, safe_area::Box{docBoxX, docBoxY, docBoxW, docBoxH}, kUiDialogueBorder, kUiDialogueFill);
    centeredRows(canvas, title ? title : "", docX, docTitleY, docWidth, 1, 18, 22);
    centeredRows(canvas, preview ? "Writing..." : truncated ? "Saved - more below" : "Saved", docX, docStatusY, docWidth, 1, 12, 16, kInterim);
    const int rows = documentRows(footer != nullptr);
    centeredRows(canvas, skip(value, scroll), docX, docBodyY, docWidth, rows, 18, pitch);
    scrollBar(canvas, docBodyY, rows, count(value), scroll, pitch, docBarX);
    if (footer) centeredRows(canvas, footer, docX, docBodyY + rows * pitch + 4, docWidth, 2, 14, 18, kInterim);
}
template<class C> void documentEyes(C& canvas,const eye_rig::Pose& pose,float open=1) {
    smallEyes(canvas, pose, open);
}

// Notices (no Wi-Fi, mic, timeout, ...): under the Home-size eyes. An error
// has a short title in Kami red and one line of help; connection progress has
// no title and up to two lines. Then the button hint, small and grey. The
// caller draws the eyes (the Home renderer on the device, worried for errors).
// The Home eyes end at ~y=188; two 14 px rows and the hint fit below.
constexpr int noticeTextTop = 191;
template<class C> void noticeText(C& c, const char* title, const char* message, const char* hintText) {
    constexpr int top = noticeTextTop;
    c.fillRect(0, top, 280, 240 - top, kUiBg);
    const bool titled = title && *title;
    if (titled) centeredRows(c, title, x, top, width, 1, 14, 15, kLive);
    centeredRows(c, message ? message : "", x, titled ? top + 15 : top, width, titled ? 1 : 2, 14, 15);
    if (hintText && *hintText) {
        const int w = proportional::width(hintText, 12);
        proportional::atBaseline(c, hintText, 140 - w / 2, 238, 12, kInterim, kUiBg);
    }
}
}}
