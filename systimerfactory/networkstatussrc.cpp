/*
 * Copyright 2023 Comcast Cable Communications Management, LLC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string>
#include <algorithm>
#include <thread>
#include <chrono>
#include <cctype>
#include <unistd.h>

#include "networkstatussrc.h"
#include "secure_wrapper.h"

#if defined(GTEST_ENABLE) || defined(__LOCAL_TEST_)
#include "unittest/mocks/libchronyctl.h"
#else 
#include "libchronyctl.h"
#endif

#include <cmath>
#include <cstdio>
#include <cstring>

#include <mutex>
#include <condition_variable>

/* Test builds include unittest/mocks/thunder/WPEFrameworkMock.h to avoid a
 * full Thunder/WPEFramework installation. For GTEST_ENABLE (L1 unit tests),
 * WPEFrameworkMock.h provides printf-based RDK_LOG stubs and does not include
 * irdklog.h. For __LOCAL_TEST_ (L2 functional tests), WPEFrameworkMock.h
 * includes the real irdklog.h, so logging uses the real rdklogger backend and
 * writes to /opt/logs. In production builds, the real Thunder headers and
 * libraries are used directly. */
#if defined(GTEST_ENABLE) || defined(__LOCAL_TEST_)
#  include "unittest/mocks/thunder/WPEFrameworkMock.h"
using namespace WPEFramework;
#else 
#  include "irdklog.h"
#include "core/SystemInfo.h"
#include "websocket/JSONRPCLink.h"
using namespace WPEFramework;
#endif


using namespace std;
static std::string lastStatus;

/* Offset threshold in seconds above which makestep is triggered even if
 * chrony already has a selectable source (natural slewing would be too slow). */
static constexpr double OFFSET_STEP_THRESHOLD_S = 1.0;

const unsigned int ACTIVATION_RETRY_INTERVAL_MS = 1000;

const char* NETWORK_MANAGER_CALLSIGN = "org.rdk.NetworkManager";

static WPEFramework::JSONRPC::SmartLinkType<WPEFramework::Core::JSON::IElement>* thunder_client = nullptr;
static bool m_networkeventsubscribed = false;

/* Shared state between the Thunder callback (ResourceMonitor I/O thread) and
 * the network event processing thread.  All fields guarded by state.mutex.
 *
 * Using the "construct on first use" idiom (function-local static) instead of
 * plain file-scope globals eliminates the Coverity GLOBAL_INIT_ORDER (CWE-908)
 * defect.  The static 'NetworkSharedState' object is initialised the first time
 * sharedState() is called — which happens inside the NetworkStatusSrc
 * constructor below.  Because C++ destroys all static-duration objects in
 * reverse initialisation order, sharedState() is guaranteed to outlive every
 * NetworkStatusSrc instance and the destructor can safely use the mutex and
 * condition variable regardless of how many translation units are linked. */
struct NetworkSharedState {
    bool                   internetUpPending = false;
    std::mutex             mutex;
    std::condition_variable cv;
    bool                   stopProcessing = false;
    std::chrono::steady_clock::time_point lastProcessedTime;
    std::chrono::steady_clock::time_point lastTransitionTime;
    static constexpr int RATE_LIMIT_MS = 60000;  /* 60 second rate limit */
    static constexpr int DEBOUNCE_MS = 5000;     /* 5 second debounce for state transitions */
};

static NetworkSharedState& sharedState()
{
    static NetworkSharedState s;
    return s;
}

/* Calling sharedState() here ensures the NetworkSharedState singleton is
 * initialised before any NetworkStatusSrc object (including the file-scope
 * 'networkStatusMonitor' in systimemgr.cpp).  It will therefore be destroyed
 * after the last NetworkStatusSrc destructor runs. */
NetworkStatusSrc::NetworkStatusSrc()
{
    (void)sharedState(); /* force initialisation — return value intentionally unused */
}


/* Runs on the systimemgr event processing thread — safe to block here.
 * Called only when a new fully_connected transition is confirmed by the callback.
 * Runs all chrony sync commands away from Thunder's I/O thread. */
static void processInternetOnline()
{
   RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]: CHRONY: Processing internet fully_connected event\n",
           __FUNCTION__,__LINE__);

   bool firstSyncDone = (access("/tmp/clock-event", F_OK) == 0);

   if (!firstSyncDone) {
         /* /tmp/clock-event is absent — NTP has never successfully synced on
          * this boot.  Three sub-cases:
          *
          *  A) chronyd not yet started: internet is already up; chronyd will
          *     reach its servers immediately via iburst on startup.  Nothing to do.
          *
          *  B) chronyd running, sources visible (any state, including '^?'):
          *     iburst is in progress or DNS resolved and polling has started.
          *     Let chronyd finish naturally; 'makestep 1.0 4' in chrony.conf
          *     handles the initial step correction.
          *
          *  C) chronyd running, NO source entries: sources are completely
          *     offline (device booted without internet and DNS may not have
          *     resolved yet).  Next natural poll could be many minutes away.
          *     Call chronyctl_online() to mark sources reachable and trigger
          *     iburst immediately.
          *
          * Discriminators:
          *   1. 'systemctl is-active chronyd' — non-zero → Case A.
          *   2. chronyctl_get_source_count() → count > 0 → Case B;
          *      count == 0 → Case C. */
         int chronyActive = v_secure_system("/bin/systemctl is-active --quiet chronyd.service");
         if (chronyActive != 0) {
            /* Case A */
            RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                    "[%s:%d]: CHRONY: First sync pending — chronyd not yet started."
                    " Internet is up; will sync via iburst on startup.\n",
                    __FUNCTION__, __LINE__);
         } else {
            /* chronyd is running — check how many sources it has */
            int srcCount = 0;
            int srcCountRet = chronyctl_get_source_count(&srcCount);

            if (srcCountRet != CHRONYCTL_SUCCESS) {
               RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                       "[%s:%d]: [ChronyCTL] Failed to get source count (%s)."
                       " Falling back safely and not calling chronyctl_online.\n",
                       __FUNCTION__, __LINE__, chronyctl_strerror(srcCountRet));
            } else if (srcCount > 0) {
               /* Case B: at least one source entry visible (iburst running or
                * polling started).  Let chronyd complete the sync on its own. */
               RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                       "[%s:%d]: [ChronyCTL] First sync pending — %d source(s) present"
                       " (iburst/polling in progress). No action needed.\n",
                       __FUNCTION__, __LINE__, srcCount);
            } else {
               /* Case C: no source entries — sources are offline; next poll
                * could be delayed by many minutes without intervention. */
               RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                       "[%s:%d]: [ChronyCTL] First sync pending — no sources found."
                       " Device likely booted without internet. Calling chronyctl_online.\n",
                       __FUNCTION__, __LINE__);
               int ret = chronyctl_online(NULL, NULL);
               if (ret == CHRONYCTL_SUCCESS) {
                  RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                          "[%s:%d]: [ChronyCTL] chronyctl_online succeeded."
                          " iburst will fire automatically.\n",
                          __FUNCTION__, __LINE__);
               } else {
                  RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                          "[%s:%d]: [ChronyCTL] chronyctl_online failed (%s)."
                          " chronyd will sync on its own schedule.\n",
                          __FUNCTION__, __LINE__, chronyctl_strerror(ret));
               }
            }
         }
   } else {
         /* Check whether chrony already has a selectable (selected '*' or
          * combined '+') source using the library API. */
         int hasSelectable = 0;
         int selRet = chronyctl_has_selectable_source(&hasSelectable);
         bool hasSelectableSource = (selRet == CHRONYCTL_SUCCESS && hasSelectable != 0);

         if (!hasSelectableSource) {
            /* No selectable source — issue burst to gather fresh samples, then
             * wait up to 10 s for chrony to select one before stepping the clock.
             * makestep MUST NOT run if waitsync times out — chrony has no synced
             * reference at that point and makestep will fail/produce garbage. */
            RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,
                    "[%s:%d]: [ChronyCTL] No selectable source found, issuing burst 3/4\n",
                    __FUNCTION__,__LINE__);
            int burstRet = chronyctl_burst(NULL, NULL, 4, 6);
            if (burstRet != CHRONYCTL_SUCCESS) {
               RDK_LOG(RDK_LOG_WARN,LOG_SYSTIME,
                       "[%s:%d]: [ChronyCTL] chronyctl_burst failed: %s\n",
                       __FUNCTION__,__LINE__, chronyctl_strerror(burstRet));
            } else {
               RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,
                       "[%s:%d]: [ChronyCTL] burst triggered, waiting for source selection\n",
                       __FUNCTION__,__LINE__);
            }

            /* Poll every 1 s, up to 20 tries (~20 s). */
            RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,
                    "[%s:%d]: [ChronyCTL] Waiting for source selection (max 10s)\n",
                    __FUNCTION__,__LINE__);
            int waitRet = chronyctl_waitsync(20, 1);
            if (waitRet != CHRONYCTL_SUCCESS) {
               RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,
                       "[%s:%d]: [ChronyCTL] waitsync timed out (%s), no synced source available."
                       " Skipping makestep.\n",
                       __FUNCTION__,__LINE__, chronyctl_strerror(waitRet));
            } else {
               RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,
                       "[%s:%d]: [ChronyCTL] waitsync completed, source selected. Proceeding to Makestep.\n",
                       __FUNCTION__,__LINE__);
               int stepRet = chronyctl_makestep();
               if (stepRet != CHRONYCTL_SUCCESS) {
                  RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,
                              "[%s:%d]: [ChronyCTL] Makestep failed: %s\n",
                          __FUNCTION__,__LINE__, chronyctl_strerror(stepRet));
               } else {
                  RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,
                          "[%s:%d]: [ChronyCTL] Makestep completed successfully\n",
                          __FUNCTION__,__LINE__);
               }
            }
         } else {
            /* Selectable source already present.
             * Only step the clock if the current offset exceeds the threshold;
             * smaller offsets are handled faster and safer by chrony's natural
             * frequency-slewing, so an explicit makestep is unnecessary. */
            double offset = 0.0;
            int offRet = chronyctl_get_system_time_offset(&offset);
            if (offRet != CHRONYCTL_SUCCESS) {
               RDK_LOG(RDK_LOG_WARN, LOG_SYSTIME,
                       "[%s:%d]: [ChronyCTL] chronyctl_get_system_time_offset failed: %s. "
                       "Falling back to offset = 0.0 and allowing natural slew\n",
                       __FUNCTION__, __LINE__, chronyctl_strerror(offRet));
               offset = 0.0;  /* safe default — allow natural slew on error */
            }
            double absOffset = std::fabs(offset);
            RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                    "[%s:%d]: [ChronyCTL] Selectable source present, current offset = %.6f s"
                    " (threshold = %.1f s)\n",
                    __FUNCTION__, __LINE__, offset, OFFSET_STEP_THRESHOLD_S);

            if (absOffset > OFFSET_STEP_THRESHOLD_S) {
               RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                       "[%s:%d]: [ChronyCTL] Offset exceeds threshold, issuing makestep\n",
                       __FUNCTION__, __LINE__);
               int stepRet = chronyctl_makestep();
               if (stepRet != CHRONYCTL_SUCCESS) {
                  RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                          "[%s:%d]: [ChronyCTL] Makestep failed: %s\n",
                          __FUNCTION__, __LINE__, chronyctl_strerror(stepRet));
               } else {
                  RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                          "[%s:%d]: [ChronyCTL] Makestep completed successfully\n",
                          __FUNCTION__, __LINE__);
               }
            } else {
               RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                           "[%s:%d]: [ChronyCTL] Offset (%.6f s) within threshold — allowing"
                       " natural slew, no makestep needed\n",
                       __FUNCTION__, __LINE__, offset);
            }
         }   /* end if (!hasSelectableSource) */
   }   /* end else (firstSyncDone) */
}


/* Thunder event callback — runs on the ResourceMonitor I/O thread.
 * MUST return immediately: only updates state and signals the processing thread.
 *
 * lastStatus is always updated here so that an up→down→up sequence is never
 * lost: we track the down event so the next up is not seen as a duplicate.
 *
 * ADDED: Rate-limit internet-up processing to prevent flapping attacks.
 * - Minimum 60s between processInternetOnline() invocations (rate limit)
 * - Ignore rapid down→up transitions within 5s of last state change (debounce)
 * - Log all throttled/rejected events for security monitoring */
void handle_internetStatusChange(const JsonObject& params)
{
    std::string status;
    if (params.HasLabel("status"))
        status = params["status"].String();
    else if (params.HasLabel("internetStatus"))
        status = params["internetStatus"].String();

    std::string normalizedStatus(std::move(status));
    std::transform(normalizedStatus.begin(), normalizedStatus.end(), normalizedStatus.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

    std::lock_guard<std::mutex> lock(sharedState().mutex);
    std::string prev = lastStatus;
    lastStatus = normalizedStatus;

    auto now = std::chrono::steady_clock::now();
    bool isFullyConnected = (normalizedStatus == "fully_connected");
    bool stateChanged = (normalizedStatus != prev);

    if (!isFullyConnected) {
        /* Transitioning away from fully_connected */
        if (stateChanged) {
            sharedState().lastTransitionTime = now;
            RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                    "[%s:%d]: CHRONY: Internet status=%s (prev=%s) — no action needed\n",
                    __FUNCTION__, __LINE__, normalizedStatus.c_str(), prev.c_str());
        }
        return;
    }

    if (!stateChanged) {
        /* Duplicate fully_connected — ignore */
        RDK_LOG(RDK_LOG_DEBUG, LOG_SYSTIME,
                "[%s:%d]: CHRONY: Duplicate fully_connected — ignoring\n",
                __FUNCTION__, __LINE__);
        return;
    }

    /* New fully_connected transition. Apply debounce and rate-limit checks. */

    /* Check debounce: reject rapid down→up transitions within 5s */
    auto timeSinceTransition = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - sharedState().lastTransitionTime);
    if (timeSinceTransition.count() < NetworkSharedState::DEBOUNCE_MS) {
        RDK_LOG(RDK_LOG_WARN, LOG_SYSTIME,
                "[%s:%d]: CHRONY: Rapid state transition detected (%.0f ms since last change) — "
                "debounce threshold %.0f ms — IGNORING event (potential flapping attack)\n",
                __FUNCTION__, __LINE__, static_cast<double>(timeSinceTransition.count()),
                static_cast<double>(NetworkSharedState::DEBOUNCE_MS));
        return;
    }

    /* Check rate limit: enforce minimum 60s between processInternetOnline() calls */
    auto timeSinceProcessed = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - sharedState().lastProcessedTime);
    if (timeSinceProcessed.count() < NetworkSharedState::RATE_LIMIT_MS) {
        RDK_LOG(RDK_LOG_WARN, LOG_SYSTIME,
                "[%s:%d]: CHRONY: Rate-limit active (%.0f ms since last processing) — "
                "threshold %.0f ms — THROTTLING event (potential DoS attack)\n",
                __FUNCTION__, __LINE__, static_cast<double>(timeSinceProcessed.count()),
                static_cast<double>(NetworkSharedState::RATE_LIMIT_MS));
        return;
    }

    /* Passed all checks — allow processing */
    sharedState().lastTransitionTime = now;
    sharedState().lastProcessedTime = now;

    RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
            "[%s:%d]: CHRONY: Internet status changed to fully_connected — signalling processing thread\n",
            __FUNCTION__, __LINE__);

    sharedState().internetUpPending = true;
    sharedState().cv.notify_one();
}

/* runEventProcessingLoop — runs on systimemgr's dedicated nwEventProcessThrd.
 * Sleeps waiting for fully_connected signals from handle_internetStatusChange,
 * then runs all chrony sync commands. Safe to block here.
 *
 * Rapid events (multiple up or up→down→up): the g_internetUpPending flag is a
 * single-slot latch. If the thread is busy in processInternetOnline() when a
 * new event arrives, the flag is set to true. When the thread returns to wait(),
 * the predicate is immediately true so it processes again — no events are lost
 * and no stale intermediate states are queued. */
void NetworkStatusSrc::runEventProcessingLoop()
{
    RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
            "[%s:%d]: CHRONY: Network event processing thread started\n", __FUNCTION__, __LINE__);

    while (true) {
        {
            std::unique_lock<std::mutex> lock(sharedState().mutex);
            /* Expand the predicate lambda into an explicit while-loop so that
             * every read of internetUpPending and stopProcessing is visibly
             * performed while lock is held (fixes Coverity MISSING_LOCK). The
             * behaviour is identical to the two-argument wait(lock, pred) form:
             * spurious wake-ups are handled by re-checking the condition, and
             * the mutex is always held when the shared flags are read. */
            while (!sharedState().internetUpPending && !sharedState().stopProcessing) {
                sharedState().cv.wait(lock);
            }
            if (sharedState().stopProcessing)
                break;
            sharedState().internetUpPending = false;  /* clear — we are about to handle it */
        }
        processInternetOnline();
    }

    RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
            "[%s:%d]: CHRONY: Network event processing thread exiting\n", __FUNCTION__, __LINE__);
}



static void subscribeToInternetEvent()
{
    unsigned int attempt = 0;
    while (!m_networkeventsubscribed) {
        /* Check stop flag before each attempt so that a shutdown request issued
         * while a Subscribe() call was in flight is honoured at the top of the
         * next iteration without waiting a full retry interval. */
        {
            std::unique_lock<std::mutex> lock(sharedState().mutex);
            if (sharedState().stopProcessing) {
                RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                        "[%s:%d]: CHRONY: Subscription retry loop exiting — shutdown requested\n",
                        __FUNCTION__, __LINE__);
                return;
            }
        }
        attempt++;
        if (!thunder_client)
            thunder_client = new WPEFramework::JSONRPC::SmartLinkType<Core::JSON::IElement>(NETWORK_MANAGER_CALLSIGN, "");

        if (thunder_client) {
            int32_t ret = thunder_client->Subscribe<JsonObject>(5000, "onInternetStatusChange", &handle_internetStatusChange);
            if (ret == Core::ERROR_NONE) {
                RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]: CHRONY: Successfully subscribed to onInternetStatusChange (attempt %u)\n", __FUNCTION__,__LINE__,attempt);
                m_networkeventsubscribed = true;
                return;
            }
            RDK_LOG(RDK_LOG_WARN,LOG_SYSTIME,"[%s:%d]: CHRONY: Subscribe to onInternetStatusChange failed (%d), attempt %u\n",__FUNCTION__,__LINE__,ret,attempt);
            delete thunder_client; thunder_client = nullptr;
        }
        /* Sleep interruptibly: the destructor sets stopProcessing and calls
         * cv.notify_all(), which wakes this wait early at shutdown instead of
         * always blocking for the full ACTIVATION_RETRY_INTERVAL_MS. */
        {
            std::unique_lock<std::mutex> lock(sharedState().mutex);
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(ACTIVATION_RETRY_INTERVAL_MS);
            while (!sharedState().stopProcessing) {
                if (sharedState().cv.wait_until(lock, deadline) == std::cv_status::timeout)
                    break; /* interval elapsed — proceed to next attempt */
            }
            if (sharedState().stopProcessing) {
                RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                        "[%s:%d]: CHRONY: Subscription retry loop interrupted by shutdown"
                        " after attempt %u\n", __FUNCTION__, __LINE__, attempt);
                return;
            }
        }
    }
}

void NetworkStatusSrc::subscribeInternetStatusEvent()
{
    Core::SystemInfo::SetEnvironment("THUNDER_ACCESS", "127.0.0.1:9998");
    subscribeToInternetEvent();
}

NetworkStatusSrc::~NetworkStatusSrc()
{
    /* Set the stop flag and wake both the event processing thread and the
     * subscription retry thread:
     *  - runEventProcessingLoop() sleeps on cv.wait() — notify_all() makes it
     *    check stopProcessing and exit cleanly.
     *  - subscribeToInternetEvent() sleeps on cv.wait_for() between retries —
     *    notify_all() wakes it early so nwEventSubscribeThrd.join() does not
     *    hang for up to ACTIVATION_RETRY_INTERVAL_MS when shutting down while
     *    Thunder/NetworkManager is unavailable.
     * notify_all() is used (not notify_one()) because both threads may be
     * sleeping concurrently and all waiters must be unblocked. */
    {
        std::lock_guard<std::mutex> lock(sharedState().mutex);
        sharedState().stopProcessing = true;
    }
     sharedState().cv.notify_all();

    if (thunder_client) {
        thunder_client->Unsubscribe(5000, "onInternetStatusChange");
        delete thunder_client;
        thunder_client = nullptr;
    }
  
}
