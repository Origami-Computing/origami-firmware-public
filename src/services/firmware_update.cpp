#include "services/firmware_update.h"
#include "services/background_network.h"
#include "services/agent_coordination.h"
#include "services/net_actor.h"
#include "services/ota_client.h"
#include "core/memory.h"
#include "core/board_time.h"
#include "core/watchdog.h"
#include "hal/hal_wifi.h"
#include <Arduino.h>
#include <atomic>

namespace services { namespace firmware_update {
namespace {
enum class NoticeState { Idle, Pending, Running, Complete };
std::atomic<NoticeState> noticeState{NoticeState::Idle};
bool noticeValid=false;
unsigned reservations=0;
uint32_t checkedMs=0;
ota_client::ReleaseChannel noticeChannel=ota_client::ReleaseChannel::Production;
ota_client::ReleaseInfo noticeRelease{};
void performNoticeCheck() {
    ota_client::ReleaseInfo result{};
    const bool ok=hal::wifi::connected() && ota_client::fetchLatestRelease(noticeChannel,&result);
    noticeRelease=result;noticeValid=ok;
    Serial.printf("[ota-notice] checked channel=%s ok=%d newer=%d\n",ota_client::releaseChannelName(noticeChannel),ok,
        ok && ota_client::isReleaseNewer(noticeChannel,result.tag));
}
}
void pollSettingsNotice() {
    // Acquire publishes the worker's release metadata to the UI task.
    if (noticeState.load(std::memory_order_acquire)==NoticeState::Complete)
        noticeState.store(NoticeState::Idle);
}
bool noticeInFlight(){return noticeState.load(std::memory_order_acquire)==NoticeState::Running;}
bool noticePending(){return noticeState.load(std::memory_order_acquire)==NoticeState::Pending;}
bool noticeBusy(){pollSettingsNotice();return noticeState.load(std::memory_order_acquire)!=NoticeState::Idle;}
bool cancelPendingNotice() {
    auto expected=NoticeState::Pending;
    if(!noticeState.compare_exchange_strong(expected,NoticeState::Idle,std::memory_order_acq_rel)) {
        return false;
    }
    checkedMs=0;
    return true;
}
void invalidateSettingsNotice(){
    if(!noticeBusy()) { noticeValid=false;checkedMs=0; }
}
bool stepNotice() {
    auto expected=NoticeState::Pending;
    if(!noticeState.compare_exchange_strong(expected,NoticeState::Running,std::memory_order_acq_rel)) {
        return false;
    }
    background_network::PeriodicWork periodic;
    if(!periodic.tryEnter()) {
        noticeState.store(NoticeState::Idle,std::memory_order_release);
        return false;
    }
    agent_coordination::BackgroundIoScope bgIoScope;
    core::watchdog::feed();
    performNoticeCheck();
    core::watchdog::feed();
    periodic.release();
    noticeState.store(NoticeState::Complete,std::memory_order_release);
    return true;
}
bool settingsUpdateAvailable(){return !noticeBusy() && noticeValid &&
    noticeChannel==ota_client::releaseChannel() && ota_client::isReleaseNewer(noticeChannel,noticeRelease.tag);}
bool copySettingsRelease(ota_client::ReleaseInfo* out){if(!out || !settingsUpdateAvailable())return false;*out=noticeRelease;return true;}
void checkSettingsNotice() {
    pollSettingsNotice();
    if(noticeState.load()!=NoticeState::Idle || reservations || !hal::wifi::connected() || !core::time::isSynced())return;
    const auto channel=ota_client::releaseChannel();const uint32_t now=millis();
    if(checkedMs && channel==noticeChannel && now-checkedMs<(noticeValid?300000u:30000u))return;
    const auto admission=background_network::admissionState();
    if(admission.paused || admission.audio || admission.install || !background_network::PeriodicWork::hasTlsDmaFloor()) return;
    checkedMs=now;noticeChannel=channel;
    noticeState.store(NoticeState::Pending,std::memory_order_release);
    services::net_actor::wake();
}
Session::Result Session::reserveNetwork() {
    for (;;) {
        const auto result = pollNetwork();
        if (result != Result::Waiting) return result;
        core::watchdog::feed();
        delay(10);
    }
}

Session::Result Session::pollNetwork() {
    if (reserved_) return Result::Ready;
    if (!requested_) {
        (void)cancelPendingNotice();
        requestedMs_ = millis();
        requested_ = true;
        ++reservations;
        background_network::requestPeripheralIo();
    }
    // Keep the same pause across ticks so a new upload cannot take the next slot.
    const bool drained = !noticeBusy() && background_network::peripheralIoReady();
    if (!drained || !agentPause_.pollAcquire()) {
        if (uint32_t(millis() - requestedMs_) < 15000u) return Result::Waiting;
        if (!drained) background_network::printPeripheralBlockers();
        releaseNetwork();
        return drained ? Result::AgentBusy : Result::BackgroundBusy;
    }
    reserved_ = true;
    core::memory::logSnapshot("ota.network.reserved");
    return Result::Ready;
}

void Session::cancel() { services::ota_client::abortFlash(); }

void Session::close() {
    cancel(); // abortFlash waits for the download worker to finish its cleanup.
    releaseNetwork();
}

void Session::releaseNetwork() {
    if (!requested_) return;
    requested_ = false;
    agentPause_.release();
    background_network::resumeAfterPeripheralIo();
    reserved_ = false;
    --reservations;
}
} }
