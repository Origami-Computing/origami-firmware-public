#pragma once

namespace services { namespace net_poll { namespace lifecycle {
// Internal step guard for single-actor net_task execution.
bool enabled();
class StepScope {
public:
    StepScope();
    ~StepScope();
    explicit operator bool() const { return entered_; }
    StepScope(const StepScope&) = delete;
    StepScope& operator=(const StepScope&) = delete;
private:
    bool entered_ = false;
};
} } }
