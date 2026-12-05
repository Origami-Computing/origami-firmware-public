# Media sync ownership and discovery (spec)

Status: implemented on `sync-icon-blocked-state` (2026-12-02), except the server
`account_id` (deferred; see "Stable account ID"). Device proof:
`artifacts/sync-icon-phase1/`, `artifacts/sync-ownership-phase2-4/`,
`artifacts/voice-and-capture-cost/`.

## Problem

Today a photo counts as synced only if its gallery receipt matches the account
signed in now, and a receipt records only one account. That causes three bugs:

1. **Signed out:** no account fingerprint exists, so every photo looks unsynced.
   Discovery queues up to 20 of them and the worker retries them every 5 s; the sync
   icon shows a red count.
2. **Signed back in:** photos queued while signed out are re-sent in full. The server
   recognises each one (`device-media.ts` content hash) and returns a duplicate
   receipt, so no duplicates appear, but the device spends Wi-Fi, time and battery.
3. **Different account:** if Cole signs out and Alex signs in, all of Cole's photos
   upload to Alex without asking, because the device never records who took a photo.

## Terms

- **Media:** a photo (`/photos/*.jpg`), video (`/videos/*.avi`) or voice recording
  (`/recordings/REC_*.wav`) on the SD card. All three follow this spec and all upload
  through the queue. Voice recordings keep uploading as timeline-only
  (`agentMode=timeline_only`), so adopting them never triggers the agent.
- **Account fingerprint:** SHA-256 of a fixed domain string, the backend URL and a
  stable account ID from the server, written as 64 hex characters. It identifies an
  account without storing the key or the ID in plain form on the SD card. Before this
  spec it was derived from the API key (`video_upload::binding`); see "Stable account
  ID" for how both are handled.
- **Receipt:** one small text file per piece of media, `/upload_queue/p-<name>.receipt`
  (photos), `v-<name>.receipt` (videos) or `r-<name>.receipt` (voice recordings; the
  prefix is the folder's first letter, as the existing code derives it). Today only
  photos and videos have one, and only after an upload. In this design **every piece
  of media, voice recordings included, gets a receipt when it is saved.**
- **Owner:** the account that was signed in when the media was saved, or none.
- **Sent line:** proof that the server confirmed this exact file for one account.

The receipt belongs to the media file, not to a queue item. Queue items are
temporary; receipts are durable.

## Receipt format (v2)

```
v2
owner <fingerprint>            (or "owner -" when there is no owner)
sent <fingerprint> <size> <modified>
sent <fingerprint> <size> <modified>
declined <fingerprint>         (this account chose not to adopt this file)
...
```

- One `owner` line; zero or more `sent` lines, one per distinct account; zero or
  more `declined` lines, one per account that answered the adoption prompt with
  "No". Adopting a file removes that account's `declined` line.
- Append a `sent` line only after the server returns a valid receipt
  (`uploaded: true`, matching `kind`, UUID `id`).
- Never add a second line for an account already listed. If the media's size or
  modified time no longer matches a line, replace that line instead of appending.
- No product cap on accounts. A safety ceiling of 64 `sent` lines exists only to stop a
  bug from growing a file without bound.
- Readers parse line by line with a fixed ~128-byte buffer, so RAM is constant
  regardless of file length. Up to about five accounts fit in one 512-byte SD sector.
- Writes go to `<receipt>.tmp`, then `hal::sd::replaceFile` swaps it in. That helper
  removes the old file before renaming, so a power cut in between can leave only
  the `.tmp` file: readers use `<receipt>.tmp` when the receipt is missing, and the
  next write cleans it up. Readers also ignore a malformed last line; at worst that
  costs one re-upload, which the server deduplicates.
- Existing markers keep their meaning: `.receipt.hold` (user cancelled this
  upload) and `p-<name>.review` (tutorial photo held from automatic upload).

### Compatibility

The new firmware must read both formats:

| File on SD | Interpreted as |
|---|---|
| `v1 <fp> <size> <modified>` (current format) | owner = `fp`; sent = [`fp`] |
| `v2` file | as written |
| No receipt | no owner, never sent |

A v1 receipt is upgraded to v2 the first time discovery reads it and it matches the
current account (one small write per file, once), or when it next changes (claim,
upload). There is no bulk conversion at boot. Existing receipts stay valid and
nothing is re-uploaded after the update (see "Stable account ID").

Rollback to older firmware is accepted: old firmware reads only the single `v1`
line, so v2 receipts look unsynced and those photos re-upload. The server
deduplicates them, so the only cost is the extra uploads.

## Stable account ID

**Why:** the backend keeps one API key per user (`profiles.api_key_hash`). Every
device that user links receives that same key, so it is normally stable. It changes
when the user rotates it (`POST /api/device/credentials/rotate`, for example after
losing a device) and for legacy accounts that must replace a hash-only key. A key
change today makes every receipt look unsent to that same user, so everything is
re-sent (the server deduplicates, so no duplicate entries, but the bytes travel).

**Interim (until the server change lands):** the firmware derives the ID tag from
`/api/profile` `id` (the raw user UUID): `SHA-256(binding of backend URL and
"user:<id>")`, and records which key tags belong to it
(`/upload_queue/accounts/<key tag>.owner`). This does **not** meet the security
requirement below (the UUID appears elsewhere, so tags on a card can be matched to
a candidate user). When the server returns `account_id`, the firmware must treat
these interim tags like key tags (recognise as this account and rewrite to the new
ID tag), or the account's own media would look like another account's.

**How:**

1. **Server:** `GET /api/profile` (already polled by `account_info`) also returns
   `account_id`, an opaque value that never changes for a user and never reveals the
   database ID (for example HMAC of the user ID with a server secret). Key rotation
   does not change it.
2. **Device:** stores `account_id` next to the API key when it learns it, and clears it
   on sign-out or when the key changes to a different account.
3. **Fingerprint:** `SHA-256(domain v2, backend URL, account_id)`. The backend URL stays
   in it so staging and production remain separate.

**Compatibility:** existing receipts hold key fingerprints. While the device knows
`account_id` it computes two tags, the **ID tag** and the **key tag** (from the API
key it holds now), and checks every `owner`, `sent` and `declined` line in this order:

1. **Equals the ID tag:** it refers to this account.
2. **Otherwise, equals the key tag:** it also refers to this account. The line is
   rewritten with the ID tag (one small write per file, once). After that, rotating
   the key changes nothing for this file.
3. **Equals neither:** it refers to some other account. For a `sent` line this means
   the media looks unsent to this account. If the key was rotated before the line
   was upgraded, the media re-uploads once; the server recognises the same user and
   bytes and returns the existing entry (no duplicate), and an ID-tag `sent` line is
   written.

Before the profile check confirms `account_id` for the current key (for example just
after signing in again), the device uses the owner it verified earlier for this exact
key (backend URL + key), if it has one. Otherwise (old backend, or a new key before
its first profile fetch) it uses only the key tag, new lines are written with the key
tag, and media whose lines name neither this key nor a decline by it is **undecided**:
it is not counted as another account's, not offered in the prompt, and not uploaded
or withdrawn until the identity is known. (Device run 2026-12-02: without this rule,
32 of the account's own files were briefly counted as another account's.)

The first time the device learns `account_id`, discovery runs one background pass
over all receipts and upgrades matching key-tag lines (4 files per service tick, as
discovery already paces itself). This keeps the step-3 window short; key rotation is
rare and user-initiated.

The pending upload index (`media_upload_index` records) also stores an account tag
for each pending request. It follows the same order and upgrade, so a pending voice
recording is never stranded by a key rotation.

Resumable video uploads keep using the key-based `video_upload::binding` for their
in-progress transfer state. Receipts use a separate account-tag function, so this
change never restarts a video upload that is already in progress.

**Security:**

- `account_id` is a name, not a credential. The server must never accept it for
  authentication; uploads keep using the API key.
- It must be random-looking and unguessable (HMAC of the user ID with a server secret,
  or a random 128-bit value). A guessable ID (sequential, or the raw user UUID that
  appears elsewhere) would let someone holding an SD card compute tags for candidate
  accounts and learn whose photos they are.
- The SD card stores only the tag (hash of domain, URL and ID), never the ID or the key.
  The tag is not reversible and cannot be used to sign in.
- Trade-off: a key-based tag changes when the key rotates; an ID-based tag does not.
  Tags on a lost card therefore keep identifying "the same account" after the user
  rotates their key. The photos on that card are readable anyway, so this adds little,
  but it is a deliberate choice.
- Only the authenticated device receives `account_id` (in `/api/profile`). It is never
  added to uploads, EXIF, logs or analytics, and it is cleared on sign-out.
- Editing receipts on the card can make the device skip or claim files. That needs
  physical access to the card, which already exposes the media, and is unchanged
  from key-based tags.

## Capture

When a photo, video or voice recording is saved, create its receipt with
`owner <current tag>`, or `owner -` if signed out. When signed in, the media is also
queued as today. Videos get their receipt when the recording is finalized (never for
an unfinished `.part` file). One extra small-file write per save (estimated 5–20 ms
against a measured 94 ms JPEG write).

**Measured on device (2026-12-02, COM35, `artifacts/voice-and-capture-cost/`):**
the receipt write at save takes **118–182 ms** (photo median 147 ms, voice 171–182
ms), not 5–20 ms. It runs on the saving task after the file is closed, so it adds
to the time before the app shows "saved", but it does not touch the media file.
Breakdown (dev timing): account lookup under 0.2 ms; reading the (missing) receipt
33–45 ms; writing `.tmp` then renaming it **~140 ms**. A bench (`sd bench`) shows
FAT directory operations get slower as `/upload_queue` grows (70 entries there: write +
rename 103–130 ms, vs 31–46 ms in an empty folder; one lookup 12–31 ms even in an
empty folder). So the cost grows with the number of receipts. Voice recordings also
create the receipt twice (recorder, then queue): the second call finds it already
there and costs one read (~33–46 ms). Possible fixes (not done): write the receipt
from the service task after save, keep receipts in subfolders, and drop the second
call.

## Discovery

Discovery runs only while an account is linked. It scans `/photos` and `/videos`;
a user's own videos upload automatically like photos. Voice recordings are not
scanned (see "Voice recordings"). For each file:

1. **Signed out:** do nothing. Do not scan, queue or retry; show the no-account
   icon. Uploads already queued stay paused.
2. **Sent to this account** (a `sent` line matches the current fingerprint and the
   file's size/time): synced; not counted.
3. **No owner:** the current account claims it (writes `owner <current>`). This
   covers media saved while signed out and media from firmware without owner lines.
   Continue as owned by this account. "No owner" means the receipt is known to be
   absent or says `owner -`. A receipt that cannot be read (SD or bus error, short
   read) is **unavailable**: nothing is claimed, queued, counted or written, and the
   next scan decides. The automatic claim re-reads the receipt under the receipt lock
   and only claims media that is still unowned. (Found 2026-12-02: right after a
   device was paired with a second account, a failed read made one of the first
   account's delivered photos look unowned; it was claimed and uploaded to the second
   account. Proof: `artifacts/account-switch-cole-to-second/`.)
4. **Owned by this account, not sent to it:** queue automatically and count on the badge.
5. **Owned by another account and declined by this one** (a `declined` line
   matches): skip silently. Not queued, counted or prompted.
6. **Owned by another account, not sent to this one, not declined:** add to this
   account's **pending-adoption list**. Do not queue it and do not count it on the badge.

### Adoption prompt (one time per file)

Only after a **full** scan completes, if the pending-adoption list is not empty,
show one **bottom sheet on Home** for the whole list, never per file. It appears the
next time Home is idle, never over another app, and the eyes stay visible above it
(`design-library/sync-badge-fit/adoption_prompt_final.png`):

> N files found captured by another account. Sync these files to [account]?

[account] is the account's display name from the profile (name, else email, else
phone number). If the profile has not loaded yet when the sheet opens, it says
"this account" and switches to the name as soon as it arrives.
>
> **Yes, sync** · **No**

- **Yes, sync:** each listed file is claimed (owner becomes the current account),
  then queued as in step 4.
- **No:** append `declined <current tag>` to each listed file's receipt. Those files
  stay on the device and the sheet never returns for them on its own; the Settings
  action below can find them again. Files from another account that appear later
  (for example after another sign-in on this device) have no `declined` line and
  produce a new prompt for just those files.
- Leaving the sheet without answering is not a decision. If nobody touches the
  device for 60 seconds, the normal idle return closes the sheet and the device then
  idles and sleeps as usual; Back closes it too. It is not re-offered on a timer
  (that would keep the device awake). It returns the next time the device is used
  after being idle (for example woken from sleep), or after Home is left and
  re-entered. (Decided 2026-12-02.)
- Drawing (decided 2026-12-02): Home draws the sheet itself, over its own live eyes.
  It is not a separate screen, so the eyes keep blinking, gazing and reacting
  exactly as without it; they simply stop at the sheet's top edge (row 140), which
  is drawn above them. The sheet colour is `0xD69A`, darker than the Home
  background so it reads as a separate surface. While it is open the wheel and
  buttons go to the sheet. It closes unanswered on Back, after 60 s without input,
  when Home is left, or when the device sleeps. Cost on device: about 0.13 ms per
  frame (only the rows the eyes repainted are restored from a cached copy of the
  sheet), and about 13 ms once when the sheet's contents change.
  From Settings the sheet still opens as its own screen.

### Finding declined photos again

Settings → Upload Queue has a fifth action, **Search for unsynced photos** (shown at
the small text size: the wording is 279 px at the normal size and the row is 212 px).
It uses the latest completed scan (discovery rescans every minute and after every
change), counting files of other accounts including ones declined by the current
account, and shows the same bottom sheet, or "No unsynced photos found".
**Yes, sync** claims them and removes the `declined` lines; **No** leaves them declined.

A manual send (for example "Upload" in the Photos app) counts as consent for that
file: it is claimed by the current account and queued, for every media type.

### Voice recordings

**Every voice recording gets a receipt** (`r-<name>.receipt`): the owner line when it
is saved and a `sent` line when its upload is confirmed, exactly like photos and
videos. Today recordings have no receipt; adding one is part of this work.

Recordings are not scanned by discovery. They are queued when recorded, and the
queue's durable pending index (`media_upload_index`) keeps the request across
reboots and while the 20 queue slots are full, as today. The worker re-check reads
their receipt like any other, so an account switch never sends one to the wrong account.

- Recorded while signed out: saved with `owner -`; the pending request is kept but
  not uploaded. At sign-in the first account claims it and it uploads.
- Owned by another account at upload time: the worker drops the queue item without
  sending; the recording stays on the device. Without discovery it is not offered in
  the adoption prompt.
- Lost pending request (power cut before the index write commits): the recording
  stays on the device but never uploads automatically. A manual send still works.

## Upload worker (agreed)

Immediately before sending, the worker re-reads the item's receipt (one small SD
read). Not queueing while signed out removes the original re-upload at its source;
this check is the guarantee for queues that already exist when something changes:
an account switch with items queued, items left queued by older firmware, and the
same file queued twice.

- Already sent to the current account: retire the item without sending (fixes re-send
  after signing back in).
- Owned by another account and not adopted: retire the item without sending (covers
  an account switch while items are still queued).
- No account linked: do not start (no 5 s retry loop while signed out).

## Sync icon

| State | Icon |
|---|---|
| Nothing outstanding | Hidden |
| Work can progress | Blue capsule with count; animated arrow while transferring |
| Work outstanding, none can progress (offline, or every item failed or retrying) | Red capsule, closed cloud, no arrow |
| No account linked | **G4:** 50% grey closed cloud, grey person badge (r7) with a 2 px red strike and white keylines on both sides; no count, arrow or meter |

The count capsule is 15 px tall, grows right from the one-digit circle position,
centres digits on their ink with 5 px padding each side, and shows up to 999, then
"1k+" ("999+" would run into the clock). The red state appears only when the queue cannot make progress (built
and proven on device, `artifacts/sync-icon-phase1/`). Pixel references:
`design-library/sync-badge-fit/`.

## Implementation checklist

1. Receipt v2 reader/writer with v1 compatibility, line dedupe, atomic rewrite,
   safety ceiling (`services/gallery_receipt`).
2. Owner write at save for photos, videos and voice recordings
   (`services/photo_storage`, video recorder, `voice_recorder_app`); receipts for
   audio in the queue worker; discovery scans `/videos` too (not `/recordings`).
2a. `account_id` from `/api/profile`; a new account-tag function (ID tag, key-tag
   fallback) separate from `video_upload::binding`; ordered matching and one-time
   background upgrade for receipts and `media_upload_index` records.
3. Gate discovery, the backlog count and the upload worker on a linked account
   (`services/photo_upload_backlog`, `services/uploads`, `upload_queue`).
4. Discovery classification: synced, claim, auto, pending adoption.
5. Home bottom-sheet adoption prompt, `declined` lines, and Settings → Uploads
   "Search for unsynced photos".
6. Receipt re-check in the worker before every upload.
7. G4 icon in the status bar for the no-account state.
8. Tests: v1/v2 parsing, claim, adoption yes/no, worker re-check, signed-out
   gating, and the Cole → sign out → Cole and Cole → Alex sequences on a device.

## Decided

- Prompt: bottom sheet on Home, shown only after a full scan, one time per file, with
  the copy above. "No" writes `declined` lines; Settings → Uploads can find those
  files again.
- Upload worker re-checks the receipt before every upload.
- Voice recordings, photos and videos share one receipt format and one queue;
  a manual send claims the file for every media type.
- Stable account ID from the server, with key-tag fallback, ordered matching (ID tag,
  then key tag with rewrite, else another account) and a one-time background upgrade.
- Discovery uploads a user's own videos automatically, like photos.
- Voice recordings are not scanned by discovery; they rely on the pending index.

## Open questions

- **Server `account_id`** (HMAC of the user ID with a server secret): deferred by the
  owner on 2026-12-02. Until then the interim UUID-based tag is used (see "Stable
  account ID").

## Resolved before implementation

- **Base branch:** sign-out exists only on `remove-account` (not merged to staging,
  with uncommitted changes). This spec depends on the signed-out state, while the
  sync-icon work is on `sync-icon-blocked-state` (from staging).
- **Backend `account_id`:** needs an owner in `kami2`. The firmware works without it
  (key tags only) and switches to ID tags when the field appears, so the firmware
  does not have to wait.
- **Phasing:** proposed as separate changes:
  1. Sync icon (capsule, red rule, G4), signed-out gating, worker re-check.
  2. Receipt v2, owner at capture, discovery classification, video discovery,
     voice recording receipts.
  3. Home bottom sheet and the Settings action.
  4. `account_id` support (with the backend change).
- **Device testing:** the Cole → Alex sequence needs a second test account on the
  backend the device uses, and uploads real test media to both accounts.
