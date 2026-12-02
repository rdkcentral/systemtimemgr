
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

#include "rdkdefaulttimesync.h"
#include "irdklog.h"

#include <string.h>
#include <chrono>
#include <climits>
#include <cerrno>
#include <cstdio>
#include <ctime>

#ifdef T2_EVENT_ENABLED
#include <telemetry_busmessage_sender.h>
#endif

#ifdef T2_EVENT_ENABLED
void t2CountNotify(char *marker, int val)
{
    t2_event_d(marker, val);
}

void t2ValNotify(char *marker, char *val)
{
    t2_event_s(marker, val);
}
#endif

static bool safe_strftime(char* buf, size_t bufsize, long long time_val)
{
    time_t safe_time = static_cast<time_t>(time_val);

    if (static_cast<long long>(safe_time) != time_val)
    {
        snprintf(buf, bufsize, "Invalid time (%lld)", time_val);
        RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                "[%s:%d]:time_t conversion failed for time_val=%lld\n",
                __FUNCTION__, __LINE__, time_val);
        return false;
    }

    struct tm tm_result {};

    errno = 0;
    if (localtime_r(&safe_time, &tm_result) == nullptr)
    {
        int error = errno;
        snprintf(buf, bufsize, "Invalid time (%lld)", time_val);
        RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                "[%s:%d]:localtime_r() failed for time_val=%lld (errno=%d)\n",
                __FUNCTION__, __LINE__, time_val, error);
        return false;
    }

    if (strftime(buf, bufsize, "%A %c", &tm_result) == 0)
    {
        snprintf(buf, bufsize, "Format error (%lld)", time_val);
        RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                "[%s:%d]:strftime() failed for time_val=%lld\n",
                __FUNCTION__, __LINE__, time_val);
        return false;
    }

    return true;
}

using namespace std::chrono;

map<string, string> RdkDefaultTimeSync::tokenize(string const& s, string token)
{
    map<string, string> m;

    string::size_type key_pos = 0;
    string::size_type key_end;
    string::size_type val_pos;
    string::size_type val_end;

    while ((key_end = s.find(token.c_str(), key_pos)) != std::string::npos)
    {
        if ((val_pos = s.find_first_not_of(token.c_str(), key_end)) == std::string::npos)
            break;

        val_end = s.find('\n', val_pos);
        m.emplace(s.substr(key_pos, key_end - key_pos),
                  s.substr(val_pos, val_end - val_pos));

        key_pos = val_end;
        if (key_pos != std::string::npos)
            ++key_pos;
    }

    return m;
}

long long RdkDefaultTimeSync::buildtime()
{
    long long ver_time = 0;

    ifstream verfile("/version.txt");
    if (verfile.is_open())
    {
        std::string str((std::istreambuf_iterator<char>(verfile)),
                        std::istreambuf_iterator<char>());

        auto tokens = tokenize(str, "=");
        std::string timestr = tokens["BUILD_TIME"];
        timestr.erase(std::remove(timestr.begin(), timestr.end(), '"'), timestr.end());

        struct tm tm {};

        if (strptime(timestr.c_str(), "%Y-%m-%d %H:%M:%S", &tm) != NULL)
        {
            ver_time = timegm(&tm);
        }
    }

    return ver_time;
}

long long RdkDefaultTimeSync::getTime()
{
    // Brief Algorithm:
    // 1. Look at file (clockTime) located in path.
    // 2. Extract time from file if it is present.
    // 3. Extract build time from /version.txt.
    // 4. If clocktime < buildtime, return build time.
    // 5. Otherwise, return clock time.
    // 6. Update current time with the returned value.

    long long clock_time = 0;
    long long ver_time = 0;

    fstream myfile(m_path.c_str(), std::ios_base::in);
    if (myfile.is_open())
    {
        if (!(myfile >> clock_time))
        {
            RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                    "[%s:%d]:Failed to read clock_time from file\n",
                    __FUNCTION__, __LINE__);
            clock_time = 0;
        }
    }

    ver_time = buildtime();

    if (clock_time > ver_time)
    {
        char timeStr[100] = {0};
        safe_strftime(timeStr, sizeof(timeStr), clock_time);

        RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                "[%s:%d]:Returning Last Known Good Time, time = %s\n",
                __FUNCTION__, __LINE__, timeStr);

#ifdef T2_EVENT_ENABLED
        t2ValNotify((char *)"SYST_INFO_SYSLKG_split", timeStr);
#endif

        m_currentTime = clock_time;
        return clock_time;
    }

    m_currentTime = ver_time;

    char timeStr[100] = {0};
    safe_strftime(timeStr, sizeof(timeStr), ver_time);

    RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
            "[%s:%d]:Returning build time, Time = %s\n",
            __FUNCTION__, __LINE__, timeStr);

#ifdef T2_EVENT_ENABLED
    t2CountNotify("SYST_INFO_SYSBUILD", 1);
#endif

    return ver_time;
}

void RdkDefaultTimeSync::updateTime(long long locTime)
{
    // Brief Algorithm:
    // 1. If called with 0, obtain the current system time.
    // 2. If the new time is earlier than the stored time, advance by 10 minutes.
    // 3. If called with a non-zero time, use that time when it is not earlier.

    long long updatetime = locTime;
    char timeStr[100] = {0};

    if (!safe_strftime(timeStr, sizeof(timeStr), locTime))
    {
        RDK_LOG(RDK_LOG_WARN, LOG_SYSTIME,
                "[%s:%d]:Failed to format input time %lld\n",
                __FUNCTION__, __LINE__, locTime);
    }
    else
    {
        RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                "[%s:%d]:Updating Time. Converted Time: %s, Actual value passed: %lld\n",
                __FUNCTION__, __LINE__, timeStr, locTime);
    }

    if (updatetime == 0)
    {
        // Since time is not secure yet, try to obtain the current time.
        updatetime = static_cast<long long>(time(NULL));

        struct timespec ts;
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0)
        {
            auto duration = seconds{ts.tv_sec} + nanoseconds{ts.tv_nsec};
            updatetime = static_cast<long long>(
                system_clock::to_time_t(
                    time_point<system_clock, seconds>(duration_cast<seconds>(duration))));
        }
        else
        {
            RDK_LOG(RDK_LOG_WARN, LOG_SYSTIME,
                    "[%s:%d]:Clock_gettime failed, using time()\n",
                    __FUNCTION__, __LINE__);
        }
    }

    // Validate and update m_currentTime.
    if (updatetime >= m_currentTime)
    {
        m_currentTime = updatetime;
    }
    else
    {
        // Preserve existing behavior: increment by 10 minutes.
        m_currentTime += 10 * 60;
    }

    memset(timeStr, 0, sizeof(timeStr));

    if (!safe_strftime(timeStr, sizeof(timeStr), m_currentTime))
    {
        RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                "[%s:%d]:Failed to format time for file update. m_currentTime=%lld\n",
                __FUNCTION__, __LINE__, m_currentTime);
    }
    else
    {
        RDK_LOG(RDK_LOG_INFO, LOG_SYSTIME,
                "[%s:%d]:Updating Time in file. Converted Time: %s, Actual value: %lld\n",
                __FUNCTION__, __LINE__, timeStr, m_currentTime);
    }

    ofstream timefile(m_path.c_str(), ios::out);
    if (timefile.is_open())
    {
        timefile << updatetime << "\n";
        timefile.close();

        if (timefile.fail())
        {
            RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                    "[%s:%d]:Failed to write time to file at %s\n",
                    __FUNCTION__, __LINE__, m_path.c_str());
        }
    }
    else
    {
        RDK_LOG(RDK_LOG_ERROR, LOG_SYSTIME,
                "[%s:%d]:Failed to open file for writing at %s\n",
                __FUNCTION__, __LINE__, m_path.c_str());
    }
}
