#pragma once

// Release-channel capability is compiled into the image, never read from NVS.
// Developer/staging builds retain their existing configurable behavior.
#ifndef ORIGAMI_PRODUCTION_BUILD
#define ORIGAMI_PRODUCTION_BUILD 0
#endif
#if ORIGAMI_PRODUCTION_BUILD != 0 && ORIGAMI_PRODUCTION_BUILD != 1
#error ORIGAMI_PRODUCTION_BUILD must be 0 or 1
#endif
#ifndef ORIGAMI_STAGING_BUILD
#define ORIGAMI_STAGING_BUILD 0
#endif
#if ORIGAMI_STAGING_BUILD != 0 && ORIGAMI_STAGING_BUILD != 1
#error ORIGAMI_STAGING_BUILD must be 0 or 1
#endif
#if ORIGAMI_STAGING_BUILD && ORIGAMI_PRODUCTION_BUILD
#error A firmware image cannot target both staging and production
#endif

#ifndef ORIGAMI_ALLOW_STAGING_SERVER
#define ORIGAMI_ALLOW_STAGING_SERVER ORIGAMI_STAGING_BUILD
#endif
#if ORIGAMI_ALLOW_STAGING_SERVER != 0 && ORIGAMI_ALLOW_STAGING_SERVER != 1
#error ORIGAMI_ALLOW_STAGING_SERVER must be 0 or 1
#endif
#if ORIGAMI_PRODUCTION_BUILD && ORIGAMI_ALLOW_STAGING_SERVER
#error Production-locked firmware cannot allow staging server selection
#endif

#ifndef ORIGAMI_INTEGRATION_CANDIDATE
#define ORIGAMI_INTEGRATION_CANDIDATE 0
#endif
#if ORIGAMI_INTEGRATION_CANDIDATE && !ORIGAMI_PRODUCTION_BUILD
#error Integration candidates must enforce production policy
#endif

#ifndef KAMI_RELEASE_LOCKDOWN
#define KAMI_RELEASE_LOCKDOWN 0
#endif
#if KAMI_RELEASE_LOCKDOWN != 0 && KAMI_RELEASE_LOCKDOWN != 1
#error KAMI_RELEASE_LOCKDOWN must be 0 or 1
#endif

namespace core { namespace release_policy {
constexpr bool integrationCandidate = ORIGAMI_INTEGRATION_CANDIDATE == 1;
constexpr bool productionOnly = ORIGAMI_PRODUCTION_BUILD == 1;
constexpr bool stagingBuild = ORIGAMI_STAGING_BUILD == 1;
constexpr bool allowStagingServer = ORIGAMI_ALLOW_STAGING_SERVER == 1;
constexpr bool releaseLockdown = KAMI_RELEASE_LOCKDOWN == 1;
}}
