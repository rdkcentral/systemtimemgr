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


#include "systimemgr.h"
#include <stdlib.h>
#include <vector>
#include <sstream>
#include <fstream>
#include <iomanip>
#include <exception>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
#include "timerfactory.h"
#include <memory>
#include <sys/inotify.h>
#include <limits.h>
#include "irdklog.h"
#include "itimermsg.h"
#include <chrono>
#include "secure_wrapper.h"
#if !defined(MILESTONE_SUPPORT_DISABLED)
#include "rdk_logger_milestone.h"
#endif

#if defined(GTEST_ENABLE) || defined(__LOCAL_TEST_)
#include "systimerfactory/unittest/mocks/libchronyctl.h"
#else
#include "libchronyctl.h"
#endif

#include "systimerfactory/networkstatussrc.h"
#include <sys/timex.h>
#include <fcntl.h>
#include <pwd.h>


#ifdef T2_EVENT_ENABLED
#include <telemetry_busmessage_sender.h>
#endif
using namespace std::chrono;

static void format_local_time(char* buf, size_t size, time_t t)
{
	struct tm tmv;
	if (localtime_r(&t, &tmv) == NULL || strftime(buf, size, "%A %c", &tmv) == 0) {
		snprintf(buf, size, "Invalid time (%lld)", (long long)t);
	}
}


SysTimeMgr* SysTimeMgr::pInstance = NULL;
recursive_mutex SysTimeMgr::g_state_mutex;
mutex SysTimeMgr::g_instance_mutex;

SysTimeMgr* SysTimeMgr::get_instance()
{
    std::lock_guard<std::mutex> guard(g_instance_mutex);
    if(!pInstance)
    {
        pInstance = new SysTimeMgr;
        RDK_LOG(RDK_LOG_DEBUG,LOG_SYSTIME,"[%s:%d]:Created New Instance \n",__FUNCTION__,__LINE__);
     }
    
    return pInstance;
}

SysTimeMgr::SysTimeMgr (string cfgfile):m_state(eSYSMGR_STATE_INIT),
	                  m_event(eSYSMGR_EVENT_UNKNOWN),
			  m_timerInterval(600000),
			  m_timequality(eTIMEQUALILTY_UNKNOWN),
                          m_publish(NULL),
			  m_subscriber(NULL),
			  m_tmrsubscriber(NULL),
			  m_timersrc("Last Known"),
			  m_cfgfile(std::move(cfgfile)),
              m_chronyRfcEnabled(access("/opt/secure/RFC/chrony/chronyd_enabled", F_OK) == 0)

{
}

SysTimeMgr::~SysTimeMgr()
{
	if (m_chronyRfcEnabled) {
	    chronyctl_cleanup();
	}
}
void SysTimeMgr::initialize()
{
    std::lock_guard<std::recursive_mutex> guard(g_state_mutex);

    #ifdef T2_EVENT_ENABLED
    t2_init((char *)  "sysTimeMgr");
    #endif
	
    //Create Timer Src and Syncs.
    ifstream cfgFile(m_cfgfile.c_str());

    if (cfgFile.is_open())
    {
	    string category,type,objargs;
	    while(cfgFile>>category>>type>>objargs)
	    {
	            RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:Initializing Src and Syncs. Category = %s, Type = %s, Args = %s.\n",__FUNCTION__,__LINE__,category.c_str(),type.c_str(),objargs.c_str());
				if (objargs.empty() || objargs[0] != '/' || objargs.find("..") != string::npos || objargs.find("//") != string::npos)
                {
                    RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Rejecting unsafe config args: %s\n",__FUNCTION__,__LINE__,objargs.c_str());
                    continue;
                }
			// Time sources may only use the known NTP, DTT, and DRM marker files.
			if (category == "timesrc" &&
			    objargs != "/ntp" && objargs != "/dtt" && objargs != "/drm")
			{
				RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
					"[%s:%d]:Rejecting unsupported time-source argument: %s\n",
					__FUNCTION__, __LINE__, objargs.c_str());
				continue;
			}
			if (category == "timesrc")
			    {
			    auto* source = createTimeSrc(type, m_directory + objargs);
			    if (source != nullptr)
			    {
				    m_timerSrc.push_back(source);
			    }
			    else
			    {
				    RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
					    "Unsupported or unavailable time source: %s\n", type.c_str());
			    }
		    }
		    else if (category == "timesync")
		    {
			    auto* sync = createTimeSync(type, m_directory + objargs);
			    if (sync != nullptr)
			    {
				    m_timerSync.push_back(sync);
			    }
			    else
			    {
				    RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
						    "Unsupported or unavailable time sync: %s\n", type.c_str());
			    }
		    }

	    }
	    cfgFile.close();
    }
    else
    {
	    RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Failed to open Config file: %s , will run in degraded mode.\n",__FUNCTION__,__LINE__,m_cfgfile.c_str());
    }
    if(m_chronyRfcEnabled) {
	    RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:[ChronyCTL] Initialize ChronyCTL library\n",__FUNCTION__,__LINE__);
       int chronyctl_ret = chronyctl_init();
	   if (chronyctl_ret != CHRONYCTL_SUCCESS) {
           RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME, "[ChronyCTL] Initialization failed: rc=%d, error=%s\n",
                chronyctl_ret, chronyctl_strerror(chronyctl_ret));
       }
    }
    //m_timerSrc.push_back(createTimeSrc("regular","/tmp/clock.txt"));
    //m_timerSync.push_back(createTimeSync("test","/tmp/clock1.txt"));
#if !defined(IARM_SUPPORT_DISABLED)
    m_publish = createPublish("iarm",IARM_BUS_SYSTIME_MGR_NAME);
    RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:createSubscriber IARM_BUS_SYSTIME_MGR_NAME TIMER_STATUS_MSG Invoke\n",__FUNCTION__,__LINE__);
    m_tmrsubscriber  = createSubscriber("iarm",IARM_BUS_SYSTIME_MGR_NAME,TIMER_STATUS_MSG);
    RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:createSubscriber IARM_BUS_SYSTIME_MGR_NAME POWER_CHANGE_MSG Invoke\n",__FUNCTION__,__LINE__);
    m_subscriber      = createSubscriber("iarm",IARM_BUS_SYSTIME_MGR_NAME,POWER_CHANGE_MSG);
    RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:IarmTimerStatusSubscriber Invoke \n",__FUNCTION__,__LINE__);
    bool timerSubscribed = m_tmrsubscriber->subscribe(TIMER_STATUS_MSG,SysTimeMgr::getTimeStatus);
    if (!timerSubscribed) {
        RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Failed to subscribe to timer status event\n",__FUNCTION__,__LINE__);
    }
    RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:IpowerControllerSubscriber or IarmPowerSubscriber Invoke \n",__FUNCTION__,__LINE__);
    bool powerSubscribed = m_subscriber->subscribe(POWER_CHANGE_MSG,SysTimeMgr::powerhandler);
    if (!powerSubscribed) {
        RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Failed to subscribe to power change event\n",__FUNCTION__,__LINE__);
    }
#else    
    m_publish = createPublish("test",IARM_BUS_SYSTIME_MGR_NAME);
    RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:createSubscriber IARM_BUS_SYSTIME_MGR_NAME TIMER_STATUS_MSG Invoke\n",__FUNCTION__,__LINE__);
    m_tmrsubscriber  = createSubscriber("test",IARM_BUS_SYSTIME_MGR_NAME,TIMER_STATUS_MSG);
    RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:createSubscriber IARM_BUS_SYSTIME_MGR_NAME POWER_CHANGE_MSG Invoke\n",__FUNCTION__,__LINE__);
    m_subscriber      = createSubscriber("test",IARM_BUS_SYSTIME_MGR_NAME,POWER_CHANGE_MSG);
    RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:IarmTimerStatusSubscriber Invoke \n",__FUNCTION__,__LINE__);
    bool timerSubscribed = m_tmrsubscriber->subscribe(TIMER_STATUS_MSG,SysTimeMgr::getTimeStatus);
    if (!timerSubscribed) {
        RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Failed to subscribe to timer status event\n",__FUNCTION__,__LINE__);
    }
    RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:IpowerControllerSubscriber or IarmPowerSubscriber Invoke \n",__FUNCTION__,__LINE__);
    bool powerSubscribed = m_subscriber->subscribe(POWER_CHANGE_MSG,SysTimeMgr::powerhandler);
    if (!powerSubscribed) {
        RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Failed to subscribe to power change event\n",__FUNCTION__,__LINE__);
    }
#endif
    
    //Initialize Path Event Map
    m_pathEventMap.insert(pair<string,sysTimeMgrEvent>("ntp",eSYSMGR_EVENT_NTP_AVAILABLE));
    //Keeping the NTP available event for stt as well. Source is different but no need to have separate event.
    m_pathEventMap.insert(pair<string,sysTimeMgrEvent>("stt",eSYSMGR_EVENT_NTP_AVAILABLE));
    m_pathEventMap.insert(pair<string,sysTimeMgrEvent>("drm",eSYSMGR_EVENT_SECURE_TIME_AVAILABLE));
    m_pathEventMap.insert(pair<string,sysTimeMgrEvent>("dtt",eSYSMGR_EVENT_DTT_TIME_AVAILABLE));

    //Initialize time from the sync.
    setInitialTime();
    //Initialize state machine.
    stateMachine[eSYSMGR_STATE_RUNNING][eSYSMGR_EVENT_TIMER_EXPIRY] = &SysTimeMgr::timerExpiry;
    stateMachine[eSYSMGR_STATE_NTP_WAIT][eSYSMGR_EVENT_TIMER_EXPIRY] = &SysTimeMgr::ntpFailed;
    stateMachine[eSYSMGR_STATE_NTP_WAIT][eSYSMGR_EVENT_NTP_AVAILABLE] = &SysTimeMgr::ntpAquired;
    stateMachine[eSYSMGR_STATE_NTP_WAIT][eSYSMGR_EVENT_SECURE_TIME_AVAILABLE] = &SysTimeMgr::secureTimeAcquired;
    stateMachine[eSYSMGR_STATE_NTP_ACQUIRED][eSYSMGR_EVENT_SECURE_TIME_AVAILABLE] = &SysTimeMgr::updateSecureTime;
    stateMachine[eSYSMGR_STATE_NTP_ACQUIRED][eSYSMGR_EVENT_TIMER_EXPIRY] = &SysTimeMgr::updateTime;
    stateMachine[eSYSMGR_STATE_NTP_FAIL][eSYSMGR_EVENT_DTT_TIME_AVAILABLE] = &SysTimeMgr::dttAquired;
    stateMachine[eSYSMGR_STATE_NTP_FAIL][eSYSMGR_EVENT_TIMER_EXPIRY] = &SysTimeMgr::updateTime;
    stateMachine[eSYSMGR_STATE_NTP_FAIL][eSYSMGR_EVENT_NTP_AVAILABLE] = &SysTimeMgr::ntpAquired;
    stateMachine[eSYSMGR_STATE_NTP_FAIL][eSYSMGR_EVENT_SECURE_TIME_AVAILABLE] = &SysTimeMgr::secureTimeAcquired;
    stateMachine[eSYSMGR_STATE_DTT_ACQUIRED][eSYSMGR_EVENT_TIMER_EXPIRY] = &SysTimeMgr::updateClockRealTime;
    stateMachine[eSYSMGR_STATE_DTT_ACQUIRED][eSYSMGR_EVENT_SECURE_TIME_AVAILABLE] = &SysTimeMgr::secureTimeAcquired;
    stateMachine[eSYSMGR_STATE_DTT_ACQUIRED][eSYSMGR_EVENT_NTP_AVAILABLE] = &SysTimeMgr::ntpAquired;
    stateMachine[eSYSMGR_STATE_SECURE_TIME_ACQUIRED][eSYSMGR_EVENT_NTP_AVAILABLE] = &SysTimeMgr::updateSecureTime;
    stateMachine[eSYSMGR_STATE_SECURE_TIME_ACQUIRED][eSYSMGR_EVENT_TIMER_EXPIRY] = &SysTimeMgr::updateTime;
    m_state = eSYSMGR_STATE_NTP_WAIT;

}
void SysTimeMgr::runStateMachine(sysTimeMgrEvent event,void* args)
{
    RDK_LOG(RDK_LOG_DEBUG,LOG_SYSTIME,"[%s:%d]:Entered State Machine: Event = %d \n",__FUNCTION__,__LINE__,event);
    std::lock_guard<std::recursive_mutex> guard(g_state_mutex);
    map<sysTimeMgrState,map<sysTimeMgrEvent,memfunc> >::const_iterator iter = stateMachine.find(m_state);
    if ((iter != stateMachine.end()) && (iter->second.find(event) != iter->second.end()))
    {
       m_event = event;
       (this->*stateMachine[m_state][event])(args);
    }
    else
    {
       RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:There is no Event Processing available in this state. State = %d, Event = %d \n",__FUNCTION__,__LINE__,m_state,event);
    }

}

void SysTimeMgr::run(bool forever)
{
   //1. create thread
   //2. if selected to run forever wait till thread dies.
   
   std::thread processThrd(SysTimeMgr::processThr,this);
   std::thread timerThrd(SysTimeMgr::timerThr,this);
   std::thread pathMonitorThrd(SysTimeMgr::pathThr,this);
   RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:RFC chronyd_enabled file %s\n",
           __FUNCTION__,__LINE__,
           m_chronyRfcEnabled ? "found, starting network event threads"
                            : "not found, skipping network event threads");
   std::thread nwEventProcessThrd;
   std::thread nwEventSubscribeThrd;
   std::thread ntpSyncMonitorThrd;
   if (m_chronyRfcEnabled) {
       /* nwEventProcessThrd must start before nwEventSubscribeThrd so the
        * processing thread is ready before any event can arrive. */
       nwEventProcessThrd = std::thread(SysTimeMgr::nwEventProcessThr, this);
       nwEventSubscribeThrd = std::thread(SysTimeMgr::nwEventSubscribeThr, this);
	   ntpSyncMonitorThrd = std::thread(SysTimeMgr::ntpSyncMonitorThr,this);
   }
	
   if (forever)
   {
       ofstream pidfile("/run/systimemgr.pid",ios::out);
       if (pidfile.is_open())
       {
           pidfile<<getpid()<<"\n";
           pidfile.close();
       }
       processThrd.join();
       timerThrd.join();
       pathMonitorThrd.join();
       if (nwEventProcessThrd.joinable()) {
           nwEventProcessThrd.join();
	   }
       if (nwEventSubscribeThrd.joinable()) {
           nwEventSubscribeThrd.join();
	   }
	   if (ntpSyncMonitorThrd.joinable()) {
		   ntpSyncMonitorThrd.join();
	   }
	   
   }
   else
   {
       processThrd.detach();
       timerThrd.detach();
       pathMonitorThrd.detach();
       if (nwEventProcessThrd.joinable()) {
           nwEventProcessThrd.detach();
	   }
       if (nwEventSubscribeThrd.joinable()) {
           nwEventSubscribeThrd.detach();
	   }
	   if (ntpSyncMonitorThrd.joinable()) {
		   ntpSyncMonitorThrd.detach();
	   }
   }
}

void SysTimeMgr::processThr(SysTimeMgr* instance)
{
	if (instance)
	{
		instance->processMsg();
	}
}
void SysTimeMgr::timerThr(SysTimeMgr* instance)
{
	if (instance)
	{
		instance->runTimer();
	}
}

void SysTimeMgr::pathThr(SysTimeMgr* instance)
{
	if (instance)
	{
		instance->runPathMonitor();
	}
}

/* nwEventSubscribeThr: subscribes to NetworkManager events (retries until success). */
void SysTimeMgr::nwEventSubscribeThr(SysTimeMgr* instance)
{
    if (instance)
        instance->runNetworkStatusMonitor();
}

/* nwEventProcessThr: waits for internet-up signals and runs chrony sync commands. */
void SysTimeMgr::nwEventProcessThr(SysTimeMgr* instance)
{
    if (instance)
        instance->runNWEventProcessing();
}

void SysTimeMgr::ntpSyncMonitorThr(SysTimeMgr* instance)
{
    if (instance)
        instance->runNTPSyncMonitor();
}

/*
 * runNTPSyncMonitor: polls adjtimex() once per second until the kernel clock is
 * synchronised with NTP (STA_UNSYNC flag cleared).  On success it logs the
 * event, creates /tmp/clock-event and /run/systimemgr/ntp, then returns.
 * The primary purpose is to capture the NTP convergence time.
 */
void SysTimeMgr::runNTPSyncMonitor()
{
    RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
            "[%s:%d]: CHRONY: NTP sync monitor thread started\n", __FUNCTION__, __LINE__);

    while (1)
    {
        struct timex tx;
        memset(&tx, 0, sizeof(tx));

        /* Capture adjtimex() return value: TIME_ERROR means the kernel clock
         * is not disciplined, which is treated the same as STA_UNSYNC. */
        int adjtimex_state = adjtimex(&tx);
        if (adjtimex_state < 0)
        {
            RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                    "[%s:%d]: CHRONY: adjtimex() failed, retrying\n", __FUNCTION__, __LINE__);
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        if (adjtimex_state == TIME_ERROR || (tx.status & STA_UNSYNC))
        {
            /* Clock not yet synchronised — keep polling. */
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        /* NTP synchronisation achieved. */
        RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                "[%s:%d]: CHRONY: NTP synchronised\n", __FUNCTION__, __LINE__);

        /* Create /run/systimemgr/ntp and update its timestamps via futimens()
         * so that the inotify IN_ATTRIB event fires and the path monitor thread
         * reliably dispatches eSYSMGR_EVENT_NTP_AVAILABLE into the state machine.
         * O_NOFOLLOW|O_CLOEXEC guard against symlink attacks. O_NONBLOCK makes a planted FIFO fail with ENXIO instead of hanging. */
        {
            int fd = open((m_directory + "/ntp").c_str(),
                          O_CREAT | O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY | O_NONBLOCK, 0644);
            if (fd >= 0)
            {
                struct timespec ts[2];
                timespec_get(&ts[0], TIME_UTC);
                ts[1] = ts[0];
                if (futimens(fd, ts) != 0)
                    RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                            "[%s:%d]: futimens() failed for %s/ntp\n",
                            __FUNCTION__, __LINE__, m_directory.c_str());
                close(fd);
            }
            else
                RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                        "[%s:%d]: Failed to create %s/ntp\n",
                        __FUNCTION__, __LINE__, m_directory.c_str());
        }

        /* Create /tmp/clock-event — O_NOFOLLOW|O_CLOEXEC guard against
         * symlink/hardlink attacks when running with elevated privileges. */
        {
            int fd = open("/tmp/clock-event",
                          O_CREAT | O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0644);
            if (fd >= 0)
                close(fd);
            else
                RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                        "[%s:%d]: Failed to create /tmp/clock-event\n",
                        __FUNCTION__, __LINE__);
        }

        /* Write NTP sync status to /tmp/ntp_status — O_NOFOLLOW|O_CLOEXEC
         * guards against symlink attacks; write() return value is checked.
		 * O_NONBLOCK makes a planted FIFO fail with ENXIO instead of hanging. 
		 */
        {
            int fd = open("/tmp/ntp_status",
                          O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0644);
            if (fd >= 0)
            {
                const char* status = "Synchronized\n";
                ssize_t written = write(fd, status, strlen(status));
                if (written < 0)
                    RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                            "[%s:%d]: Failed to write to /tmp/ntp_status\n",
                            __FUNCTION__, __LINE__);
                close(fd);
            }
            else
            {
                RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                        "[%s:%d]: Failed to create /tmp/ntp_status\n",
                        __FUNCTION__, __LINE__);
            }
        }

		double offset = 0.0;
        int ret = chronyctl_get_offset(&offset);
        if (ret == CHRONYCTL_SUCCESS) {
			 char offset_str[16];
            RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME, "[ChronyCTL] Offset: %f seconds\n", offset);
			snprintf(offset_str, sizeof(offset_str), "%.3f", offset);
			#ifdef T2_EVENT_ENABLED
            t2ValNotify((char *) "SYST_INFO_NTP_DELTA_split",offset_str);
			#endif
		}  else {
            RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME, "[ChronyCTL] Error fetching offset: %s\n", chronyctl_strerror(ret));
        }
        /* Synchronisation captured — stop polling. */
        break;
    }

	
    RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
            "[%s:%d]: CHRONY: NTP sync monitor thread exiting\n", __FUNCTION__, __LINE__);
}


void SysTimeMgr::processMsg()
{
	while (1)
	{
		unique_lock<std::mutex> lk(m_queue_mutex);
		while (m_queue.empty())
		{
			m_cond_var.wait(lk); // release lock and go join the waiting thread queue
		}
		//sysTimeMsg*  val = m_queue.front();
		unique_ptr<sysTimeMsg> val = move(m_queue.front());
		m_queue.pop();
		runStateMachine(val->m_event,val->m_args);
		//delete val;
	}
}
void SysTimeMgr::runTimer()
{
	while (1)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(m_timerInterval));
		if (m_chronyRfcEnabled)
		{
			double offset = 0.0;
			int ret = chronyctl_get_offset(&offset);
			if (ret == CHRONYCTL_SUCCESS) {
				char offset_str[16];
				RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME, "[ChronyCTL] Offset: %f seconds\n", offset);
				snprintf(offset_str, sizeof(offset_str), "%.3f", offset);
				#ifdef T2_EVENT_ENABLED
				t2ValNotify((char *) "SYST_INFO_NTP_DELTA_split",offset_str);
				#endif
			} else {
				RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME, "[ChronyCTL] Error fetching offset: %s\n", chronyctl_strerror(ret));
			}
		}
		sendMessage(eSYSMGR_EVENT_TIMER_EXPIRY,NULL);
	}
}

// Users allowed to own marker files. Add entries here if other users need to create markers.
static const std::vector<std::string> g_trustedMarkerUsers = { "root", "systemd-timesync" };

static bool isTrustedMarker(const string& path)
{
    struct stat st;
    if (lstat(path.c_str(), &st) != 0)
    {
        return false;
    }
    if (!S_ISREG(st.st_mode))
    {
        return false;
    }
    for (const auto& user : g_trustedMarkerUsers)
    {
        struct passwd* pw = getpwnam(user.c_str());
        if (pw != NULL && pw->pw_uid == st.st_uid)
        {
            return true;
        }
    }
    return false;
}
void SysTimeMgr::runPathMonitor()
{

	// Replay existing trusted markers first so notifications created before a
	// restart are not lost; then watch for new marker updates.

	for (auto iter = m_pathEventMap.begin();iter != m_pathEventMap.end();++iter)
	{
		string fname = m_directory + "/" + iter->first;
		if (isTrustedMarker(fname))
		{
			sendMessage(iter->second,NULL);
		}
	}
	int inotifyFd, wd; 
	inotifyFd = inotify_init();
	if (inotifyFd == -1)
	{
		RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]: Unable to create inotifyfd. Exiting thread \n",__FUNCTION__,__LINE__);
		return;
	}
	
	wd = inotify_add_watch(inotifyFd, m_directory.c_str(), IN_DELETE|IN_MODIFY|IN_ATTRIB);
	if (wd == -1)
	{
		RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Unable to create Watchi descriptor. Exiting thread \n",__FUNCTION__,__LINE__);
		return;
	}
	alignas(struct inotify_event) char buffer[sizeof(struct inotify_event) + NAME_MAX + 1];
	while (1)
	{
		const ssize_t count = read(inotifyFd, buffer, sizeof(buffer));
		if (count < 0)
		{
			RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Failed to read. Exiting \n",__FUNCTION__,__LINE__);
			return;
		}
		size_t offset = 0,eventCount=0;
		
		const size_t bytesRead = static_cast<size_t>(count);
		
		// A read can contain multiple variable-length inotify records. Walk each
		// record by its reported name length, rejecting truncated records.
		
		while (offset + sizeof(struct inotify_event) <= bytesRead)
		{
			struct inotify_event * pevent = reinterpret_cast<struct inotify_event *>(buffer + offset);
			const size_t headerSize = sizeof(struct inotify_event);

                         const size_t nameBytes = static_cast<size_t>(pevent->len);
                         const size_t bytesAfterHeader = bytesRead - offset - headerSize;
			if (nameBytes > bytesAfterHeader)
			{
				RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Incomplete inotify event record. Exiting \n",__FUNCTION__,__LINE__);
				return;
			}
			const size_t eventSize = headerSize + nameBytes;
			++eventCount;
			RDK_LOG(RDK_LOG_DEBUG,LOG_SYSTIME,"[%s:%d]:inotify record=%zu, total event size=%zu, name length=%zu\n",__FUNCTION__,__LINE__,eventCount,eventSize,nameBytes);
			if ((pevent->mask & IN_ATTRIB) && (nameBytes > 0))
			{
				const size_t nameOffset = offset + headerSize;
				if (nameOffset >= bytesRead)
				{
					RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Ignoring inotify event with invalid name offset\n",__FUNCTION__,__LINE__);
					offset += eventSize;
					continue;
				}
                const size_t availableNameBytes = bytesRead - nameOffset;
                const size_t scanLength = nameBytes < availableNameBytes ? nameBytes : availableNameBytes;
                
                  const char* eventName = buffer + nameOffset;
                  const char* nameEnd = static_cast<const char*>(
                    memchr(eventName, '\0', scanLength));

                 if (nameEnd == NULL)
                {
                    RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                        "[%s:%d]: Ignoring inotify event with an unterminated name\n",
                        __FUNCTION__, __LINE__);
                    offset += eventSize;
                    continue;
                }

                   const size_t nameLength = static_cast<size_t>(nameEnd - eventName);
                    
	            string fName(eventName, nameLength);
		        RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:File created/modified = %s \n",__FUNCTION__,__LINE__,fName.c_str());
				auto iter = m_pathEventMap.find(fName);
				if (iter != m_pathEventMap.end())
				{
					string path = m_directory + "/" + fName;
					
					// Recheck ownership and file type at dispatch time; the marker
					// may have changed since the notification was queued.
					
					if (!isTrustedMarker(path))
					{
						RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Ignoring untrusted marker %s (not a regular file owned by daemon user) \n",__FUNCTION__,__LINE__,fName.c_str());
					}
					else
					{
						RDK_LOG(RDK_LOG_DEBUG,LOG_SYSTIME,"[%s:%d]:FOUND EVENT = %d \n",__FUNCTION__,__LINE__,iter->second);
						sendMessage(iter->second,NULL);
					}
				}
			}
			offset += eventSize;
		}
		RDK_LOG(RDK_LOG_DEBUG,LOG_SYSTIME,"[%s:%d]:inotify read bytes=%zu, event header size=%zu, buffer size=%zu, records=%zu\n",__FUNCTION__,__LINE__,bytesRead,sizeof(struct inotify_event),sizeof(buffer),eventCount);
	}
}

static NetworkStatusSrc networkStatusMonitor;

void SysTimeMgr::runNetworkStatusMonitor()
{
    RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:CHRONY: Starting network status subscription thread\n",__FUNCTION__,__LINE__);
    networkStatusMonitor.subscribeInternetStatusEvent();
}

void SysTimeMgr::runNWEventProcessing()
{
    /* This function runs on nwEventProcessThrd — call runEventProcessingLoop()
     * directly, it blocks until shutdown. No inner thread needed. */
    RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:CHRONY: Network event processing thread running\n",__FUNCTION__,__LINE__);
    networkStatusMonitor.runEventProcessingLoop();
}

void SysTimeMgr::updateTime(void* args)
{
	updateTimeSync(0);
	for (auto const& it : m_timerSrc)
	{
		it->checkTime();
	}
}
void SysTimeMgr::ntpFailed(void* args)
{
	updateTimeSync(0);
	m_state = eSYSMGR_STATE_NTP_FAIL;
        publishStatus(ePUBLISH_NTP_FAIL,"Poor");
}
void SysTimeMgr::ntpAquired(void* args)
{
	updateTimeSync(0);
	
	//Publish NTP AVAILABLE Notification.
	m_timequality = eTIMEQUALILTY_GOOD;
	m_state = eSYSMGR_STATE_NTP_ACQUIRED;
	m_timersrc = "NTP";
	publishStatus(ePUBLISH_NTP_SUCCESS,"Good");
}
bool SysTimeMgr::verifySecureTime(ITimeSrc*& secureSource, long long& secureTime)
{
	secureSource = nullptr;
	secureTime = 0;

	// Keep the source and its validated sample together so timerExpiry can use
	// this exact value instead of making a second, potentially different query.
	
	for (auto const& it : m_timerSrc)
	{
		if (it && it->isSecureTimeSource())
		{
			try
			{
				long long time = it->getTimeSec();
				if (time > 0)
				{
					secureSource = it;
					secureTime = time;
					return true;
				}
			}
			catch (const std::exception& e)
			{
				RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Secure time verification failed: %s\n",__FUNCTION__,__LINE__,e.what());
			}
		}
	}
	return false;
}

void SysTimeMgr::updateSecureTime(void* args)
{
	timerExpiry(args);
}
void SysTimeMgr::secureTimeAcquired(void* args)
{
	ITimeSrc* secureSource = nullptr;
	long long secureTime = 0;
	
	// A marker only signals availability; enter this state only if DRM can
	// currently provide a usable secure timestamp.
	
	if (!verifySecureTime(secureSource, secureTime))
	{
		RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Secure time event ignored: no secure time source returned a valid time\n",__FUNCTION__,__LINE__);
		return;
	}
	updateTimeSync(0);
	m_timequality = eTIMEQUALILTY_GOOD;
	m_state = eSYSMGR_STATE_SECURE_TIME_ACQUIRED;
}

void SysTimeMgr::dttAquired(void* args)
{
	updateTimeSync(0);
	m_timequality = eTIMEQUALILTY_GOOD;
	m_state = eSYSMGR_STATE_DTT_ACQUIRED;
	m_timersrc = "DTT";

	publishStatus(ePUBLISH_DTT_SUCCESS,"Good");
}
void SysTimeMgr::timerExpiry(void* args)
{
	RDK_LOG(RDK_LOG_DEBUG,LOG_SYSTIME,"[%s:%d]:Entered Function \n",__FUNCTION__,__LINE__);
	long long reftime = 0,filetime = 0,updateTime =0;

	// Secure time is promoted only for the two cross-source transitions. A
	// normal timer tick must not be mistaken for a secure-time acquisition.
	
	const bool secureTimeUpgrade =
		(m_state == eSYSMGR_STATE_NTP_ACQUIRED && m_event == eSYSMGR_EVENT_SECURE_TIME_AVAILABLE) ||
		(m_state == eSYSMGR_STATE_SECURE_TIME_ACQUIRED && m_event == eSYSMGR_EVENT_NTP_AVAILABLE);
	ITimeSrc* verifiedSecureSource = nullptr;
	long long verifiedSecureTime = 0;
	if (secureTimeUpgrade && !verifySecureTime(verifiedSecureSource, verifiedSecureTime))
	{
		RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Secure time event ignored: no secure time source returned a valid time\n",__FUNCTION__,__LINE__);
		if (m_state == eSYSMGR_STATE_SECURE_TIME_ACQUIRED && m_event == eSYSMGR_EVENT_NTP_AVAILABLE)
		{
			ntpAquired(args);
		}
		return;
	}

	for (auto const& it : m_timerSrc)
	{
		if (it->isreference())
		{
			reftime = (it == verifiedSecureSource) ? verifiedSecureTime : it->getTimeSec();
		}
		else
		{
			long long tempTime = (it == verifiedSecureSource) ? verifiedSecureTime : it->getTimeSec();
			if (tempTime != 0)
			{
				filetime = tempTime;
			}
			else
			{
				RDK_LOG(RDK_LOG_DEBUG,LOG_SYSTIME,"[%s:%d]:TimeSrc Returned Zero! \n",__FUNCTION__,__LINE__);
			}
		}
	}

	// Only synchronize when the reference and candidate clock agree within ten
	// minutes; a successful secure-time transition is published after syncing.
	
	if (llabs(reftime - filetime) <= 600)
	{
		updateTime = reftime;
	}
	
	updateTimeSync(updateTime);
	if (secureTimeUpgrade)
	{
		m_state = eSYSMGR_STATE_RUNNING;
		m_timequality = eTIMEQUALILTY_SECURE;
		publishStatus(ePUBLISH_SECURE_TIME_SUCCESS,"Secure");
	}
}
void SysTimeMgr::updateTimeSync(long long updateTime)
{
	for (auto const& i : m_timerSync)
	{
		i->updateTime(updateTime);
	}
}
void SysTimeMgr::sendMessage(sysTimeMgrEvent event, void* args)
{
	unique_ptr<sysTimeMsg> ptr(new sysTimeMsg(event,args));
    {
	   unique_lock<std::mutex> lk(m_queue_mutex);
	   m_queue.push(move(ptr));
    }
	m_cond_var.notify_one();
}

void SysTimeMgr::setInitialTime()
{
	long long locTime = 0;
	struct timespec stime;
	string filepath = "/tmp/systimeset";
	for (auto const& i : m_timerSync)
	{
		locTime = i->getTime();
	}

    // O_NOFOLLOW prevents a pre-planted symlink at /tmp/systimeset from redirecting the write
    int fd = open(filepath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0)
    {
        RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Failed to create file(%s): %s\n",__FUNCTION__,__LINE__,filepath.c_str(),strerror(errno));
    }
    else
    {
        close(fd);
        RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:Successfully created file (%s) to trigger systime-set target\n",__FUNCTION__,__LINE__,filepath.c_str());
    }
	if (locTime == 0)
	{
		RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Returning from Setting initial time since localtime returned from timersync is zero \n",__FUNCTION__,__LINE__);
		return;
	}
        struct timespec ts;
        long long currenttime = 0;
	m_timequality = eTIMEQUALILTY_POOR;
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0) 
        {
            auto duration = seconds{ts.tv_sec} + nanoseconds{ts.tv_nsec};
            currenttime = static_cast<long long>(system_clock::to_time_t(time_point<system_clock, seconds>(duration_cast<seconds>(duration))));
            RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]: Clock_gettime Call succeeded with REAL time.\n",__FUNCTION__,__LINE__);
            if (currenttime > locTime)
            {
                RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]: Clock Time is greater that time provided by Timesync, leaving it alone.\n",__FUNCTION__,__LINE__);
                publishStatus(ePUBLISH_TIME_INITIAL,"Poor");
                return;
            }
        }
	stime.tv_sec = locTime;
	stime.tv_nsec = 0;
	if (clock_settime( CLOCK_REALTIME, &stime) != 0)
	{
		RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Failed to set time \n",__FUNCTION__,__LINE__);
		#ifdef T2_EVENT_ENABLED
		t2CountNotify((char *) "SYST_ERROR_SYSTIME_FAIL",1);
		#endif
	}
	else
	{
		char str[32];
                struct timespec uptime;
                unsigned long long uptimems;
		
		RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:Successfully to set time \n",__FUNCTION__,__LINE__);
#if !defined(MILESTONE_SUPPORT_DISABLED)		
		logMilestone("SYSTEM_TIME_SET");
#endif		
		if (clock_gettime(CLOCK_REALTIME, &uptime) == 0) {
                    uptimems = (unsigned long long)uptime.tv_sec * 1000 + uptime.tv_nsec / 1000000;
	            snprintf(str, sizeof(str), "%llu", uptimems);
		    #ifdef T2_EVENT_ENABLED
	            t2ValNotify((char *) "SYST_INFO_SETSYSTIME_split",str);
		    #endif
	        }
	}
	publishStatus(ePUBLISH_TIME_INITIAL,"Poor");
}
void SysTimeMgr::publishStatus(publishEvent event,string message)
{
	TimerMsg msg;
	memset(&msg, 0, sizeof(msg));
	msg.event = event;
	msg.quality = m_timequality;
        memset(msg.message,'\0',cTIMER_STATUS_MESSAGE_LENGTH);
	snprintf(msg.message, cTIMER_STATUS_MESSAGE_LENGTH, "%s", message.c_str());        //CID:277715  Buffer not null terminated                  
	snprintf(msg.timerSrc, cTIMER_STATUS_MESSAGE_LENGTH, "%s", m_timersrc.c_str());    //CID:277715  Buffer not null terminated
	using namespace std::chrono;
	//time_t timeinSec = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
	time_t timeinSec = time(NULL);
	struct timespec ts;
	if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
		auto duration = std::chrono::seconds{ts.tv_sec} + std::chrono::nanoseconds{ts.tv_nsec};
		timeinSec = system_clock::to_time_t(time_point<system_clock, seconds>(duration_cast<seconds>(duration)));
		RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]: clock_gettime Call succeeded with REAL time.\n",__FUNCTION__,__LINE__);
	}

	time_t monotimeinSec = time(NULL);
	char timeStr[100] = {0};
	char monotimeStr[100] = {0};
	format_local_time(timeStr, sizeof(timeStr), timeinSec);
	format_local_time(monotimeStr, sizeof(monotimeStr), monotimeinSec);
	RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:TIME Published = %ld, Converted Real Time(included in published time): %s, Converted Monotonic Time = %s \n",__FUNCTION__,__LINE__,timeinSec,timeStr,monotimeStr); 
	snprintf(msg.currentTime, cTIMER_STATUS_MESSAGE_LENGTH, "%s", std::to_string(timeinSec).c_str());   //CID:277715  Buffer not null terminated
	m_publish->publish(cTIMER_STATUS_UPDATE,&msg);
}
int SysTimeMgr::getTimeStatus(void* args)
{
	TimerMsg* pMsg = reinterpret_cast<TimerMsg*>(args);
	SysTimeMgr* pInstance = get_instance();

	if (pInstance != NULL)
	{
		pInstance->getTimeStatus(pMsg);
	}

	return 0;
}

void SysTimeMgr::getTimeStatus(TimerMsg* pMsg)
{
	std::lock_guard<std::recursive_mutex> guard(g_state_mutex);
	memset(pMsg, 0, sizeof(*pMsg));
	pMsg->quality = m_timequality;
	memset(pMsg->message,'\0',cTIMER_STATUS_MESSAGE_LENGTH);
	string populatedString;

	switch (m_timequality)
	{
		case  eTIMEQUALILTY_POOR:
		{
			populatedString = "Poor";
			break;
		}
		case eTIMEQUALILTY_GOOD:
		{
			populatedString = "Good";
			break;
		}
		case eTIMEQUALILTY_SECURE:
		{
			populatedString = "Secure";
			break;
		}
		default:
		{
			populatedString = "Unknown";
			break;
		}
	}
                      
	snprintf(pMsg->message, cTIMER_STATUS_MESSAGE_LENGTH, "%s", populatedString.c_str());      //CID:277708 Buffer not null terminated                   
        snprintf(pMsg->timerSrc, cTIMER_STATUS_MESSAGE_LENGTH, "%s", m_timersrc.c_str());          //CID:277708 Buffer not null terminated
	using namespace std::chrono;
	//time_t timeinSec = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
	time_t timeinSec = time(NULL);
	struct timespec ts;
	if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
		auto duration = seconds{ts.tv_sec} + nanoseconds{ts.tv_nsec};
		timeinSec = system_clock::to_time_t(time_point<system_clock, seconds>(duration_cast<seconds>(duration)));
		RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]: Clock_gettime Call succeeded with REAL time.\n",__FUNCTION__,__LINE__);
	}
	time_t monotimeinSec = time(NULL);
	char timeStr[100] = {0};
	char monotimeStr[100] = {0};
	format_local_time(timeStr, sizeof(timeStr), timeinSec);
	format_local_time(monotimeStr, sizeof(monotimeStr), monotimeinSec);
	RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:TIME Returning for Query = %ld, Converted Real Time(included in TimeMsg): %s, Converted Monotonic Time = %s \n",__FUNCTION__,__LINE__,timeinSec,timeStr,monotimeStr); 
	snprintf(pMsg->currentTime, cTIMER_STATUS_MESSAGE_LENGTH, "%s", std::to_string(timeinSec).c_str());   //CID:277708 Buffer not null terminated
}
int SysTimeMgr::powerhandler(void* args)
{
	RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:Entering Power Change Event \n",__FUNCTION__,__LINE__);
	string* message = reinterpret_cast<string*>(args);
	SysTimeMgr* pInstance = get_instance();

	if (pInstance == NULL) {
		return 0;
	}
	if (*message == "DEEP_SLEEP_ON") {
		pInstance->deepsleepon();
	}

	if (*message == "DEEP_SLEEP_OFF") {
		pInstance->deepsleepoff();
	}

	return 1;
}
void SysTimeMgr::deepsleepoff()
{
	//Reset State Machine
	RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:Deep Sleep is Turned off. Resetting State Machine and restarting ntp service. \n",__FUNCTION__,__LINE__);

	std::string message; 
    { 
	std::lock_guard<std::recursive_mutex> guard(g_state_mutex);
	if (m_timequality == eTIMEQUALILTY_SECURE) {
		m_timequality = eTIMEQUALILTY_GOOD;
	        m_state = eSYSMGR_STATE_NTP_ACQUIRED;
	}
	string message;
        m_timersrc = "Last Known";
  
	switch (m_timequality)
	{
		case  eTIMEQUALILTY_POOR:
		{
			message = "Poor";
			break;
		}
		case eTIMEQUALILTY_GOOD:
		{
			message = "Good";
			break;
		}
		case eTIMEQUALILTY_SECURE:
		{
			message = "Secure";
			break;
		}
		default:
		{
			message = "Unknown";
			break;
		}
	}

	publishStatus(ePUBLISH_DEEP_SLEEP_ON,std::move(message));
	}
	//Turn on the NTP time sync.

	int ret = v_secure_system("/bin/systemctl is-active --quiet systemd-timesyncd.service");
    if (ret == 0) {
        // timesyncd is running
        RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:systemd-timesyncd is active, restarting service\n",__FUNCTION__,__LINE__);
        v_secure_system("/bin/systemctl reset-failed systemd-timesyncd.service");
        v_secure_system("/bin/systemctl restart systemd-timesyncd.service");
    } else {
        // timesyncd not active, check chronyd
        ret = v_secure_system("/bin/systemctl is-active --quiet chronyd.service");
		if (ret == 0) {
            // chronyd is running
			RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:chronyd is active, performing chronyctl_burst\n",__FUNCTION__,__LINE__);
			ret = chronyctl_burst(NULL, NULL, 4, 6);
			if (ret == CHRONYCTL_SUCCESS) {
                  RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]: [ChronyCTL] burst succeeded\n",__FUNCTION__,__LINE__);
            } else {
                RDK_LOG(RDK_LOG_WARN,LOG_SYSTIME,"[%s:%d]:[ChronyCTL] burst failed: %s\n",__FUNCTION__,__LINE__, chronyctl_strerror(ret));
            }
            // Wait for chronyd to synchronize with at least 1 source, for up to 20 tries.
			RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:chronyd is active, waiting for source selection\n",__FUNCTION__,__LINE__);
            ret = chronyctl_waitsync(20,1);
            if (ret != CHRONYCTL_SUCCESS) {
                RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:[ChronyCTL] waitsync failed: %s\n",__FUNCTION__,__LINE__, chronyctl_strerror(ret));
            }

			RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:chronyd is active, performing chronyctl_makestep\n",__FUNCTION__,__LINE__);
            ret = chronyctl_makestep();
            if (ret == CHRONYCTL_SUCCESS) {
		        RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME, "[%s:%d]: [ChronyCTL] makestep succeeded\n", __FUNCTION__, __LINE__);
            } else {
		        RDK_LOG(RDK_LOG_WARN, LOG_SYSTIME, "[%s:%d]: [ChronyCTL] makestep failed: ret=%d, error=%s\n", __FUNCTION__, __LINE__, ret, chronyctl_strerror(ret));
            }
        } else {
            RDK_LOG(RDK_LOG_WARN,LOG_SYSTIME,"[%s:%d]:Neither systemd-timesyncd nor chronyd is running, skipping time sync actions.\n",__FUNCTION__,__LINE__);
        }
	}
}

void SysTimeMgr::deepsleepon()
{
	//Turn on the NTP time sync.
	RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:Deep Sleep is turned on.\n",__FUNCTION__,__LINE__);
}

void SysTimeMgr::updateClockRealTime(void* args)
{
	long long locTime = 0;
	struct timespec stime;

	bool clock_acquired = false;

	for (auto const& i : m_timerSrc)
	{
		if (i->isclockProvider() && !clock_acquired) {
			locTime = i->getTimeSec();
			clock_acquired = true;
		}
		i->checkTime();
	}

	if (locTime != 0) {
		stime.tv_sec = locTime;
		stime.tv_nsec = 0;
		if (clock_settime( CLOCK_REALTIME, &stime) != 0) {
			RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Failed to  set time \n",__FUNCTION__,__LINE__);
		}
		else {
			RDK_LOG(RDK_LOG_INFO,LOG_SYSTIME,"[%s:%d]:Successfully to  set time \n",__FUNCTION__,__LINE__);
		}
	}
	else {
		RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Time is not available to Set. Skipping Clock_settime. \n",__FUNCTION__,__LINE__);
	}
	updateTimeSync(0);
}
