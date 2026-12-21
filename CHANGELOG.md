# kamiOS release log

Each entry describes changes since the previous published release, reconstructed
from the public tagged source and merged changes. These notes do not claim new
hardware testing. [Release downloads](https://github.com/Origami-Computing/origami-firmware-public/releases).

The published history starts at v1.0.1. Versions v1.0.6 and v1.0.7 were qualification
builds, not published updates; their changes are included under v1.0.8.

## v1.1.1

Unreleased.

Changes since v1.1.0.

- Allow automatic battery sleep when a phone holds an idle background Bluetooth connection, preventing overnight battery drain while preserving fast wake reconnection.
- Keep Kami awake during active phone operations (hotspot, app installs, Wi-Fi join, account link, active photo/voice transfers) and cap idle foreground phone visits at 6 minutes.

## v1.1.0

Unreleased.

Changes since v1.0.18.

- Upgrade the firmware runtime to Hybrid ESP-IDF 5.4.2 and Arduino 3.2.1 with a six-actor static kernel for higher free internal DRAM and stability.
- Add the Stopwatch app with a Home timekeeping readout, emoji reactions during agent turns, consistent 4-row menus, and updated Agent UI styling.
- Move the eight built-in games into standalone `.kapp` packages backed by `/kami/assets.kres`; OTA updates fall back cleanly until games are installed via the Kami app.
- Improve Bluetooth phone-link reliability with a permanent NimBLE controller, BLE recovery retries without rebooting, and preserved BLE agent relay.
- Improve Camera, audio, onboarding, and power reliability, including 3 MP frame recovery, TLV320 PLL tuning, deep-sleep RTC retention, and Home lessons.

## v1.0.18

Unreleased.

Changes since v1.0.17.

- Sign Kami out of its account from Settings; Wi-Fi setup keeps the existing account, and nothing uploads while signed out.
- Photos, videos and voice recordings remember the account that captured them and never upload to a different account on their own; after signing in to another account, Home offers once to sync files from the previous one.
- Uploads wait until the signed-in account is confirmed, and a failed SD read of an upload receipt no longer reassigns a file to the current account.
- Photos upload on their own after using Camera, without a reboot; when memory is short, uploads wait 2 s up to 60 s instead of restarting background tasks.
- The sync icon shows blue with a count while uploads progress, red when queued work is blocked, and a grey cloud with a struck-through person when no account is linked.
- Update Firmware is one list screen: Version and Channel above Check for update and Exit, with Install now on a blue New row when an update is found.
- Menus snap the highlight to the new row instead of stretching; the Photos action sheet ends with an Exit row.
- Remove headphone static between sounds, stop video recording overrunning its audio buffer at start, and skip existing names for new photos.

## v1.0.17

Unreleased.

Changes since v1.0.15.

- Set up Kami with the Kami app: Kami shows a setup QR, pairs with your phone over Bluetooth, and the app guides Wi-Fi, account, controls, talking and a first photo.
- Join Wi-Fi and install apps from the Kami app as well as by QR code or audio.
- Show photos and videos full screen with EXIF capture dates (now recorded in Camera photos when the clock is known), on-demand controls, a video title card and upload progress.
- Redesign voice turns around Kami's eyes with new sounds; A+B tap starts agent mode, hold is push-to-talk, and releasing late keeps the reply.
- Refine menus with consistent four-row lists, typography and smoother 220 ms transitions that redraw only the rows that change.
- Upload large photo backlogs steadily beyond the 20-slot queue, keep uploads running through Camera, and explain video upload failures.
- Show an animated Camera opening screen, return idle Camera home after 60 seconds, fix a camera task crash, and light the screen first when waking.
- Keep installed apps in internal flash on Kamis with this partition table; Kamis updated from an older table keep using the SD card.

## v1.0.16

Unreleased.

Changes since v1.0.15.

- Add the trusted capture date and UTC offset to Camera photos' EXIF data, so downloaded originals retain when the photo was taken.
- Leave EXIF capture dates absent when the device clock is unknown, avoiding an incorrect timestamp.

## v1.0.15

Unreleased.

Changes since v1.0.14.

- Open Photos faster in large mixed photo/video libraries by reading each file’s metadata once while preserving gallery ordering.
- Start video recording faster by reusing the live camera sensor and waiting for fresh frames instead of a fixed settling delay.
- Play recorded shutter and recording start/stop sounds in sync with capture feedback.
- Use the same Camera workflow for tutorial photos, preserving automatic uploads for normal captures and upload confirmation during the tutorial.

## v1.0.14

Unreleased.

Changes since v1.0.12.

- Start automatic sleep’s inactivity interval when external power is removed, so time spent charging cannot cause immediate sleep after unplugging.
- Fix automatic Camera photo uploads so saved photos are queued for delivery without a manual upload action.
- Let the onboarding wheel lesson complete by turning C in either direction, with matching control illustrations and feedback.
- Add a hold-C sleep/wake lesson that saves its checkpoint before sleep and resumes after the normal wake greeting.
- Keep existing tutorial replay exit confirmation while adding the new control and sleep lessons.
- Show remaining transfers in a cloud badge, with directional dots that finish on a full upload or download arrow.
- Keep a red count on a closed cloud when Wi-Fi disconnects or transfers fail; clear the indicator when the queue is empty.
- Show waiting, sending and failed counts together in Upload Queue, with selected-file retry actions and clearer account errors.

## v1.0.13

Unreleased.

Changes since v1.0.12.

- Fix automatic Camera photo uploads so saved photos are queued for delivery without a manual upload action.
- Let the onboarding wheel lesson complete by turning C in either direction, with matching control illustrations and feedback.
- Add a hold-C sleep/wake lesson that saves its checkpoint before sleep and resumes after the normal wake greeting.
- Keep existing tutorial replay exit confirmation while adding the new control and sleep lessons.

## v1.0.12

Published: 2026-11-16 at 06:59 PM PST.

Changes since v1.0.11.

- Keep public firmware on the Public update channel, including devices with a saved private or staging preference.
- Combine still photos and video recording in the Camera viewfinder: tap B for a photo or hold B to start a clip.
- Add camera film looks and manual image controls, with settings restored after recording a clip.
- Improve full-resolution photo previews in Photos and wrap gallery navigation at the first and last item.
- Adjust display refresh timing during video playback to give full-frame transfers time to complete.

## v1.0.11

Published: 2026-11-16 at 03:09 PM PST.

Changes since v1.0.10.

- Add an A+B exit confirmation when replaying the tutorial, allowing users to leave the replay without completing every lesson.
- Offer Resume or Exit and pause tutorial timing while the exit confirmation is open.

## v1.0.10

Published: 2026-11-16 at 12:18 PM PST.

Changes since v1.0.9.

- Raise quiet microphone-recording playback with bounded gain while retaining the speaker volume limit.
- Retry motion-sensor initialization when entering a motion game if the sensor was missed during startup.

## v1.0.9

Published: 2026-11-13 at 05:07 PM PST.

Changes since v1.0.8.

- Show photo and video upload progress using transferred bytes, with sizes displayed in megabytes.
- Hide the gallery Upload action only when a saved receipt matches the current file and account, so changed or unconfirmed files can be uploaded again.
- Remove manual and automatic bulk app sync from Custom Apps; individual App Store installation remains available.

## v1.0.8

Published: 2026-11-13 at 03:03 PM PST.

Changes since v1.0.5.

- Rework onboarding and tutorial progress, add Wi-Fi setup by sound, and simplify setup instructions and practice screens.
- Add signed native App Store installs by QR or code, production stock apps and local multiplayer support; fix duplicate installs, cached app lists, installer timing and loading screens.
- Add motion-sensor calibration and a Haptics toggle; preserve time through deep sleep, support alarm wake and speed up return to Home.
- Automatically queue saved videos, including clips finalized when leaving Camera; retain failed uploads for retry and report queue/save failures instead of silently dropping work.
- Improve Camera, Bluetooth and network memory handling; bound TLS handshakes and drain active network sessions before forgetting a saved Wi-Fi network.
- Fix video start/resume skipping to the final frame and bound camera JPEG frames correctly when microphone and SD activity overlap.
- Keep cleaned shipping devices free of new telemetry until unlock and correct manufacturing acceptance of signed Public firmware.
- Remove unused demos, store-game sources, the brightness diagnostic and private station tooling from the public distribution; correct legacy Staging recovery manifest compatibility.

## v1.0.5

Published: 2026-10-31 at 08:56 PM PDT.

Changes since v1.0.4.

- Allow Public firmware updates without an OTA enrollment key, while keeping Private and Staging access restricted.
- Retain HTTPS, signed manifests, firmware hashes, hardware/layout checks and confirmation before installation.

## v1.0.4

Published: 2026-10-30 at 05:53 PM PDT.

Changes since v1.0.3.

- Add on-device video recording, including microphone audio, and local video playback.
- Include saved videos alongside still photos in Photos so clips can be browsed and opened from the gallery.

## v1.0.3

Published: 2026-10-30 at 05:16 PM PDT.

Changes since v1.0.2.

- Fix MP3 startup when a file contains large ID3 metadata, including embedded artwork.
- Calculate duration and seek positions from audio data rather than including the metadata block; handle seeks in very short tracks safely.
- Reject invalid or unreadable metadata cleanly instead of starting playback from an incorrect position.

## v1.0.2

Published: 2026-10-30 at 04:54 PM PDT.

Changes since v1.0.1.

- Add structured device-usage reporting with buffered, batched delivery and retry-safe persistence.
- Default upgraded devices to the Public update channel while retaining explicit developer channel selection.
- Publish the security reporting policy and vulnerability-reporting contact.

## v1.0.1

Published: 2026-10-27 at 09:18 PM PDT.

Initial published release.

- Establish the kamiOS 1.0 application release for rev-4 ESP32-S3 N16R8 devices, with corresponding source and dependency notices.
- Resume interrupted signed OTA downloads from the unwritten portion, validating the complete image before activation.
- Defer acceptance of newly installed firmware until the runtime boot-health check, instead of accepting it during Arduino startup.
- Harden TLS transcript-failure handling and retain signed update, hardware and partition-layout verification.
