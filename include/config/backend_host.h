#pragma once
#include "core/release_policy.h"

// Build-channel destinations. Credentials remain per-account NVS data.
// Official CI derives ORIGAMI_STAGING_BUILD / ORIGAMI_ALLOW_STAGING_SERVER from the publishing branch.
#ifndef KAMI_PRODUCTION_API_URL
#define KAMI_PRODUCTION_API_URL "https://api.kami.so"
#endif
#ifndef KAMI_STAGING_API_URL
#define KAMI_STAGING_API_URL "https://kami2-staging.up.railway.app"
#endif
#define KAMI_PRODUCTION_ONBOARDING_WEB_URL "https://kami.so/device/manage"
#define KAMI_STAGING_ONBOARDING_WEB_URL "https://vivacious-courtesy-staging.up.railway.app/device/manage"
#define KAMI_PRODUCTION_ONBOARDING_HOST_LABEL "kami.so"
#define KAMI_STAGING_ONBOARDING_HOST_LABEL "vivacious-courtesy-staging.up.railway.app"
#define KAMI_PRODUCTION_PHONE_SETUP_URL "https://kami.so/start"
#define KAMI_STAGING_PHONE_SETUP_URL "https://vivacious-courtesy-staging.up.railway.app/start"
// Package bytes are pinned by signature and hash; the store only resolves codes.
#define KAMI_PRODUCTION_APP_STORE_URL "https://kami-device-store-production-production.up.railway.app"
#define KAMI_STAGING_APP_STORE_URL "https://kami-app-store-staging.up.railway.app"
#if ORIGAMI_STAGING_BUILD
#define KAMI_HOSTED_API_URL KAMI_STAGING_API_URL
#define KAMI_ONBOARDING_WEB_URL KAMI_STAGING_ONBOARDING_WEB_URL
#define KAMI_ONBOARDING_HOST_LABEL KAMI_STAGING_ONBOARDING_HOST_LABEL
#define KAMI_APP_STORE_URL KAMI_STAGING_APP_STORE_URL
// Phone-led setup entry (QR on the unpaired first-boot page).
#define KAMI_PHONE_SETUP_URL KAMI_STAGING_PHONE_SETUP_URL
#else
#define KAMI_HOSTED_API_URL KAMI_PRODUCTION_API_URL
#define KAMI_ONBOARDING_WEB_URL KAMI_PRODUCTION_ONBOARDING_WEB_URL
#define KAMI_ONBOARDING_HOST_LABEL KAMI_PRODUCTION_ONBOARDING_HOST_LABEL
#define KAMI_PHONE_SETUP_URL KAMI_PRODUCTION_PHONE_SETUP_URL
#define KAMI_APP_STORE_URL KAMI_PRODUCTION_APP_STORE_URL
#endif
