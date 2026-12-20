#pragma once

/**
 * @file kami_reply_renderer.h
 * @brief KamiReplyRenderer default accessor, narrow Lua artifact hook, and diagnostics.
 *
 * Companion to the frozen ui/reply_renderer.h contract. Allows composition code
 * to attach an InlineLuaArtifactCard painter without coupling Agent or ReplyRenderer
 * to Lua VM internals. Zero hardware, service, widget, or app imports. UI task only.
 */

#include "ui/reply_renderer.h"

namespace ui {

/**
 * Narrow UI-task callback hook for ReplyKind::InlineLuaArtifactCard.
 * All callbacks execute synchronously on the UI task; borrowed pointers in
 * `model` remain valid only for the duration of the call.
 */
struct ReplyArtifactHook {
    int16_t (*measureHeight)(const ReplyModel& model, int16_t maxWidth, void* ctx) = nullptr;
    bool    (*render)(const ReplyModel& model,
                      int16_t x, int16_t y, int16_t w, int16_t h,
                      void* ctx) = nullptr;
    bool    (*handleScroll)(int16_t delta, void* ctx) = nullptr;
    void*   ctx = nullptr;
};

/** Register or clear (nullptr) the narrow InlineLuaArtifactCard hook. UI task only. */
void setReplyArtifactHook(const ReplyArtifactHook* hook);
ReplyArtifactHook replyArtifactHook();

/** Canonical default KamiOS reply renderer (always valid; restored by setReplyRenderer(nullptr)). */
IReplyRenderer& defaultReplyRenderer();

/** Last render diagnostics for default KamiReplyRenderer (scroll & minimal dirty repaint). */
struct ReplyRenderMetrics {
    int16_t scrollPos       = 0;
    int16_t maxScrollPos    = 0;
    int16_t lastDirtyY      = 0;
    int16_t lastDirtyH      = 0;
    bool    lastIncremental = false;
    bool    lastHookInvoked = false;
};

ReplyRenderMetrics replyRenderMetrics();
void resetReplyRenderState();

}  // namespace ui
