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
#ifndef _TESTTIMESYNC_H_
#define _TESTTIMESYNC_H_

#include <unistd.h>
#include "itimesrc.h"
#include <fcntl.h>
#include <fstream>
#include <cerrno>
#include <sys/stat.h>
#include "irdklog.h"

using namespace std;
class TestTimeSync: public ITimeSync
{
	private:
		string m_path;
		int openWriteTarget() {
			if (m_path.empty()) {
				errno = EINVAL;
				return -1;
			}
			int dirfd = open(m_path[0] == '/' ? "/" : ".",
				O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
			if (dirfd < 0)
				return -1;
			size_t start = m_path[0] == '/' ? 1 : 0;
			for (;;) {
				size_t end = m_path.find('/', start);
				string component = m_path.substr(start, end == string::npos ? end : end - start);
				if (component.empty() || component == "." || component == "..") {
					close(dirfd);
					errno = EINVAL;
					return -1;
				}
				// Pin each directory before resolving the next component.
				int fd = openat(dirfd, component.c_str(), end == string::npos
					? O_WRONLY | O_CREAT | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC
					: O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0600);
				int savedErrno = errno;
				close(dirfd);
				if (fd < 0) {
					errno = savedErrno;
					return -1;
				}
				if (end == string::npos)
					return fd;
				dirfd = fd;
				start = end + 1;
			}
		}
	public: 
		TestTimeSync(string path):ITimeSync(),m_path(std::move(path)) {}
		~TestTimeSync(){}
		void  updateTime(long long locTime) {
			RDK_LOG(RDK_LOG_DEBUG,LOG_SYSTIME,"[%s:%d]:Updating time \n",__FUNCTION__,__LINE__);
			int fd = openWriteTarget();
			if (fd < 0) {
				RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Cannot safely open %s: errno=%d\n",
					__FUNCTION__,__LINE__,m_path.c_str(),errno);
				return;
			}
			struct stat st;
			if (fstat(fd, &st) != 0) {
				RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Cannot stat %s: errno=%d\n",
					__FUNCTION__,__LINE__,m_path.c_str(),errno);
				close(fd);
				return;
			}
			if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
				st.st_nlink != 1 || (st.st_mode & (S_IWGRP | S_IWOTH))) {
				RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Rejecting unsafe time-sync target %s\n",
					__FUNCTION__,__LINE__,m_path.c_str());
				close(fd);
				return;
			}
			string value = to_string(locTime) + "\n";
			if (ftruncate(fd, 0) != 0) {
				RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Cannot truncate %s: errno=%d\n",
					__FUNCTION__,__LINE__,m_path.c_str(),errno);
				close(fd);
				return;
			}
			size_t offset = 0;
			while (offset < value.size()) {
				ssize_t written = write(fd, value.data() + offset, value.size() - offset);
				if (written < 0 && errno == EINTR)
					continue;
				if (written <= 0) {
					RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Cannot write %s: errno=%d\n",
						__FUNCTION__,__LINE__,m_path.c_str(),written < 0 ? errno : EIO);
					break;
				}
				offset += static_cast<size_t>(written);
			}
			if (close(fd) != 0)
				RDK_LOG(RDK_LOG_ERROR,LOG_SYSTIME,"[%s:%d]:Cannot close %s: errno=%d\n",
					__FUNCTION__,__LINE__,m_path.c_str(),errno);
		}

		long long getTime() {
			long long ret = 0;
			fstream myfile(m_path.c_str(), std::ios_base::in);
			myfile>>ret;
			RDK_LOG(RDK_LOG_DEBUG,LOG_SYSTIME,"[%s:%d]:Time Returning = %lld \n",__FUNCTION__,__LINE__,ret);
			return ret;
		}
};

#endif// _TESTTIMESYNC_H_
