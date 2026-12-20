#pragma once

#include <stdint.h>

/**
 * @file net_poll.h
 * @brief Unified periodic-HTTP task (Core 0).
 *
 * One FreeRTOS task that owns ALL small, periodic, non-urgent outbound HTTP so
 * it never runs on the UI core. Consolidating these into a single task with one
 * TLS-sized stack (a) keeps the display pipeline free of blocking network I/O,
 * and (b) serializes TLS sessions so only one handshake's heap footprint exists
 * at a time (important on this RAM-tight board).
 *
 * Jobs (each on its own "due" timer):
 *   - automations GET   — was a blocking GET on ui_task; now here.
 *   - telemetry/crash    — drain the SD-persisted queue and POST  (later phase).
 *   - heartbeat POST     — periodic device health                  (later phase).
 *   - OTA version check  — push the OTA app to ui_task on a hit     (later phase).
 *
 * Heavy / latency-sensitive transports (voice streaming, media upload) keep
 * their own dedicated tasks — they are intentionally NOT folded in here.
 */

class Print;

namespace services {
namespace net_poll {

/** Start or cancel a pending stop. False during creation/retirement: retry later. */
bool start();
/** Coalesce restoration intent; does not start work or cancel an active stop. */
void requestStart();
/** UI-task, nonblocking: arm one bounded registration burst after onboarding
 * Wi-Fi joins, including reconfirmation with an existing bearer token. Worker
 * consumes intent; existing auth/rate-limit cooldowns survive. */
void requestOnboardingRegistration();
/** Step 6b account verification outcome (Core-0 net_poll -> UI task). */
enum class VerifyOutcome : uint8_t {
  Idle,
  Pending,
  Verified,
  Unverified,
  ClockTimeout,
  NetworkError,
};
struct VerifyStatus {
  VerifyOutcome outcome = VerifyOutcome::Idle;
  int httpStatus = 0;
  uint32_t revision = 0;
};
/** UI-task, nonblocking: arm one explicit Step 6b verification check (SNTP sync +
 * GET /api/profile bypassing cooldowns). Returns a monotonic request sequence ID
 * (never 0) stored in VerifyStatus::revision so unrelated credential revision
 * bumps (e.g. device registration completing) cannot invalidate an in-flight check. */
uint32_t requestOnboardingVerification();
/** Any task: inspect the current/last Step 6b verification status. */
VerifyStatus onboardingVerificationStatus();
/** UI-task: clear the Step 6b verification status back to Idle. */
void clearOnboardingVerification();
/** Bounded scheduling hint: defer idle Agent reconnects during confirmation. */
bool onboardingRegistrationPriority();
/** Service tick: consume pending intent and admit startup as one decision.
 * False means no request, busy lifecycle or allocation failure; retry on later
 * ticks. Stop cancels older requests; later requests survive in-flight startup. */
bool startRequested();
/** Cancel pending restoration and request shutdown; wait up to timeoutMs.
 * True observes work quiescence;
 * it does not promise RTOS deletion/stack reclamation or prevent a later start.
 * False means creation, work or retirement remains active. */
bool stop(uint32_t timeoutMs = 1500);
/** Request shutdown; UI callers must not wait for in-flight HTTP. */
void requestStop();
bool running();
// Read-only worker position and elapsed time; does not feed or relax the watchdog.
void printStatus(Print& out);

// Network usability: after each STA join the net task sends one read-only
// HTTPS GET <backend>/health (retried every 15 s until it returns 200).
// Unknown until the first probe after a join; Usable on HTTP 200; Degraded
// otherwise (captive portal, no route, TLS or backend failure). Reporting
// only: no other networking decision reads it yet. Any task.
// True after registration answered 409 device_owned_by_another_account for
// the current account key/backend; cleared when either changes. Registration
// stops retrying, the agent socket stays closed and the phone relay is
// refused. Any task.
bool ownedByAnotherAccount();
enum class NetState : uint8_t { Unknown, Usable, Degraded };
NetState networkState();
// Switch (default KAMI_NET_HEALTH_PROBE=1) and a manual re-probe. Any task.
void setHealthProbe(bool enabled);
bool healthProbe();
void requestHealthProbe();
// False while the joined network is degraded or captive (see networkState):
// background uploads and the agent's Wi-Fi socket wait; BLE routes still work.
bool networkAdmitted();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
// Dev fault injection: probe this URL instead of <backend>/health ("" resets).
void setHealthProbeUrlForTest(const char* url);
#endif
#ifdef ORIGAMI_DEV_SERIAL_INPUT
// Isolated policy check on device; simulated outcomes, no transport/NVS mutation.
void printRegistrationRetryCheck(Print& out);
#endif

/** Publish the latest UI-core health snapshot. Replaces unsent older health. */
void setHealthSnapshot(const char* json);

/** True once stop() has been requested. Long-running jobs (e.g. device_fs file
 *  transfers) poll this and abort promptly so stop() can quiesce within its
 *  timeout. Voice/music request this stop on a best-effort basis; their audio
 *  suspension result reports whether exit completed or remains pending. */
bool stopRequested();
/** TLS boundary: cancel only this worker's handshake after a stop request. */
bool cancelHandshakeForCurrentTask();
/** TLS boundary: identify the registered periodic worker, not another caller. */
bool isCurrentWorker();

// Driven exclusively by the permanent Core-0 `net_task` actor.
bool hasWorkDue(uint32_t nowMs);
bool step(uint32_t nowMs);
uint32_t lastHeartbeatMs();

}  // namespace net_poll
}  // namespace services
