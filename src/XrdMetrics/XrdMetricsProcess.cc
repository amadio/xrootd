/******************************************************************************/
/*                                                                            */
/*                 X r d M e t r i c s P r o c e s s . c c                    */
/*                                                                            */
/* This file is part of the XRootD software suite.                            */
/*                                                                            */
/* XRootD is free software: you can redistribute it and/or modify it under    */
/* the terms of the GNU Lesser General Public License as published by the     */
/* Free Software Foundation, either version 3 of the License, or (at your     */
/* option) any later version.                                                 */
/*                                                                            */
/* XRootD is distributed in the hope that it will be useful, but WITHOUT      */
/* ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or      */
/* FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser General Public       */
/* License for more details.                                                  */
/*                                                                            */
/* You should have received a copy of the GNU Lesser General Public License   */
/* along with XRootD in a file called COPYING.LESSER (LGPL license) and file  */
/* COPYING (GPL license).  If not, see <http://www.gnu.org/licenses/>.        */
/******************************************************************************/

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>

#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach.h>
#endif

#ifdef __solaris__
#include <procfs.h>
#include <sys/types.h>
#endif

#include "XrdMetrics/XrdMetricsProcess.hh"
#include "XrdMetrics/XrdMetricsRegistry.hh"

namespace XrdMetrics
{

/******************************************************************************/
/*                 P r o c e s s R e s i d e n t M e m o r y                  */
/******************************************************************************/

std::size_t ProcessResidentMemory()
{
// Platform dispatch follows XrdSysUtils::ExecName(): every branch may fail
// silently, and the fallthrough returns 0 meaning "no reader here".
//
#if defined(__linux__) || defined(__GNU__) || (defined(__FreeBSD_kernel__) && defined(__GLIBC__))
// /proc/self/statm is "size resident shared text lib data dt", in pages. Read
// with open/read rather than <fstream> because this runs at scrape time and
// must not allocate. Note that systemd's ProtectProc=invisible hides *other*
// processes, never /proc/self, so a hardened unit file does not break this.
//
  {char  buff[256];
   int   fd = open("/proc/self/statm", O_RDONLY);
   if (fd < 0) return 0;
   ssize_t n = read(fd, buff, sizeof(buff)-1);
   close(fd);
   if (n <= 0) return 0;
   buff[n] = 0;

   const char *p = strchr(buff, ' ');           // skip field 1 (size)
   if (!p) return 0;
   unsigned long pages = strtoul(p+1, nullptr, 10);

// The OS page size, which is not XrdSys::PageSize -- that constant is the
// fixed 4096-byte pgread/pgwrite protocol unit and would be wrong by 4x on a
// 16 KiB-page arm64 host.
//
   long psz = sysconf(_SC_PAGESIZE);
   if (psz <= 0) return 0;
   return (std::size_t)pages * (std::size_t)psz;
  }
#elif defined(__APPLE__)
  {mach_task_basic_info_data_t info;
   mach_msg_type_number_t      cnt = MACH_TASK_BASIC_INFO_COUNT;
   if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                 (task_info_t)&info, &cnt) != KERN_SUCCESS) return 0;
   return (std::size_t)info.resident_size;
  }
#elif defined(__solaris__)
  {psinfo_t psi;
   int fd = open("/proc/self/psinfo", O_RDONLY);
   if (fd < 0) return 0;
   ssize_t n = read(fd, &psi, sizeof(psi));
   close(fd);
   if (n != (ssize_t)sizeof(psi)) return 0;
   return (std::size_t)psi.pr_rssize * 1024;    // pr_rssize is in KiB
  }
#else
   return 0;
#endif
}

/******************************************************************************/
/*                        P r o c e s s O p e n F d s                         */
/******************************************************************************/

long ProcessOpenFds()
{
// Each open descriptor is an entry of this directory: /proc/self/fd on Linux,
// /dev/fd on macOS and the BSDs. The descriptor of the directory itself is
// one of the entries, so it is not counted.
//
#if defined(__linux__) || defined(__GNU__)
   const char *dir = "/proc/self/fd";
#else
   const char *dir = "/dev/fd";
#endif
   DIR *dp = opendir(dir);
   if (!dp) return -1;

   long n = 0;
   while (struct dirent *de = readdir(dp))
         if (de->d_name[0] != '.') n++;
   closedir(dp);
   return n > 0 ? n - 1 : 0;
}

/******************************************************************************/
/*                  P r o c e s s V i r t u a l M e m o r y                   */
/******************************************************************************/

std::size_t ProcessVirtualMemory()
{
#if defined(__linux__) || defined(__GNU__) || (defined(__FreeBSD_kernel__) && defined(__GLIBC__))
// The first field of /proc/self/statm is the size of the address space, in
// pages (see ProcessResidentMemory for the second one).
//
   char  buff[256];
   int   fd = open("/proc/self/statm", O_RDONLY);
   if (fd < 0) return 0;
   ssize_t n = read(fd, buff, sizeof(buff)-1);
   close(fd);
   if (n <= 0) return 0;
   buff[n] = 0;

   unsigned long pages = strtoul(buff, nullptr, 10);
   long psz = sysconf(_SC_PAGESIZE);
   if (psz <= 0) return 0;
   return (std::size_t)pages * (std::size_t)psz;
#elif defined(__APPLE__)
   mach_task_basic_info_data_t info;
   mach_msg_type_number_t      cnt = MACH_TASK_BASIC_INFO_COUNT;
   if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                 (task_info_t)&info, &cnt) != KERN_SUCCESS) return 0;
   return (std::size_t)info.virtual_size;
#else
   return 0;
#endif
}

/******************************************************************************/
/*                         P r o c e s s M a x F d s                          */
/******************************************************************************/

long ProcessMaxFds()
{
   struct rlimit lim;
   if (getrlimit(RLIMIT_NOFILE, &lim) || lim.rlim_cur == RLIM_INFINITY)
      return -1;
   return (long)lim.rlim_cur;
}

/******************************************************************************/
/*                        P r o c e s s T h r e a d s                         */
/******************************************************************************/

long ProcessThreads()
{
#if defined(__linux__) || defined(__GNU__)
// /proc/self/stat is "pid (comm) state ppid ...". The name of the program can
// contain spaces and parentheses, so the fields are counted after the last
// ")". The number of threads is field 20, which is the 18th after the name.
//
   char  buff[1024];
   int   fd = open("/proc/self/stat", O_RDONLY);
   if (fd < 0) return -1;
   ssize_t n = read(fd, buff, sizeof(buff)-1);
   close(fd);
   if (n <= 0) return -1;
   buff[n] = 0;

   const char *p = strrchr(buff, ')');
   if (!p) return -1;
   for (int field = 0; field < 18; field++)
       {p = strchr(p + 1, ' ');
        if (!p) return -1;
       }
   long threads = strtol(p + 1, nullptr, 10);
   return threads > 0 ? threads : -1;
#elif defined(__APPLE__)
   thread_act_array_t     threads;
   mach_msg_type_number_t count = 0;
   if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
      return -1;
   for (mach_msg_type_number_t i = 0; i < count; i++)
       mach_port_deallocate(mach_task_self(), threads[i]);
   vm_deallocate(mach_task_self(), (vm_address_t)threads,
                 count * sizeof(thread_act_t));
   return (long)count;
#else
   return -1;
#endif
}

/******************************************************************************/
/*                      P r o c e s s S t a r t T i m e                       */
/******************************************************************************/

// The start of the process, as the system has it. Without a reader, or when
// the reader fails, it is the time of the first call.
//
double ProcessStartTime()
{
   static const double start = []() -> double
          {
#if defined(__linux__)
           // Field 22 of /proc/self/stat is the start of the process in clock
           // ticks after the boot, and "btime" of /proc/stat is the boot time.
           // The name of the program (field 2) can have spaces, so count the
           // fields after its closing parenthesis.
           char buf[1024];
           double ticks = -1, btime = -1;
           int fd = open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
           if (fd >= 0)
              {ssize_t n = read(fd, buf, sizeof(buf) - 1);
               close(fd);
               if (n > 0)
                  {buf[n] = 0;
                   const char* p = strrchr(buf, ')');
                   for (int field = 0; p && field < 20; field++)
                       p = strchr(p + 1, ' ');
                   if (p) ticks = strtod(p + 1, nullptr);
                  }
              }
           if (FILE* f = fopen("/proc/stat", "re"))
              {char line[256];
               while (fgets(line, sizeof(line), f))
                     if (!strncmp(line, "btime ", 6))
                        {btime = strtod(line + 6, nullptr); break;}
               fclose(f);
              }
           const long hz = sysconf(_SC_CLK_TCK);
           if (ticks >= 0 && btime > 0 && hz > 0) return btime + ticks / (double)hz;
#elif defined(__APPLE__)
           struct proc_bsdinfo info;
           if (proc_pidinfo(getpid(), PROC_PIDTBSDINFO, 0, &info, sizeof(info))
               == (int)sizeof(info))
              return (double)info.pbi_start_tvsec
                   + (double)info.pbi_start_tvusec / 1e6;
#endif
           struct timeval tv;
           gettimeofday(&tv, nullptr);
           return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
          }();
   return start;
}

/******************************************************************************/
/*                R e g i s t e r P r o c e s s M e t r i c s                 */
/******************************************************************************/

void RegisterProcessMetrics(Collector& collector)
{
   static std::mutex mtx;
   static std::set<Collector*> done;
   {std::lock_guard<std::mutex> lock(mtx);
    if (!done.insert(&collector).second) return;
   }

   Subsystem& process = collector.subsystem("process");

// Process CPU time, read live from getrusage at scrape time. The total has
// no label, as the client libraries of Prometheus have it, so that a standard
// rule or dashboard reads one series for a process. The user and the system
// time have their own counters.
//
   static const auto cpu = [](bool user, bool system) -> double
          {struct rusage r;
           if (getrusage(RUSAGE_SELF, &r)) return 0.0;
           double t = 0;
           if (user)   t += (double)r.ru_utime.tv_sec + (double)r.ru_utime.tv_usec/1e6;
           if (system) t += (double)r.ru_stime.tv_sec + (double)r.ru_stime.tv_usec/1e6;
           return t;
          };
   process.observeCounter<double>("cpu_seconds_total",
                                  "total user and system CPU time of the process in seconds")
          .add({}, []{return cpu(true, true);});
   process.observeCounter<double>("cpu_user_seconds_total",
                                  "user CPU time of the process in seconds")
          .add({}, []{return cpu(true, false);});
   process.observeCounter<double>("cpu_system_seconds_total",
                                  "system CPU time of the process in seconds")
          .add({}, []{return cpu(false, true);});

// Registered only where there is a reader, so a platform without one shows no
// series at all rather than a flat and very convincing zero.
//
   if (ProcessResidentMemory())
      process.observeGauge<std::int64_t>("resident_memory_bytes",
                                 "resident set size of the process in bytes")
             .add({}, []{return (std::int64_t)ProcessResidentMemory();});

   if (ProcessOpenFds() >= 0)
      process.observeGauge<std::int64_t>("open_fds",
                                 "file descriptors which the process has open")
             .add({}, []{return (std::int64_t)ProcessOpenFds();});

   if (ProcessVirtualMemory())
      process.observeGauge<std::int64_t>("virtual_memory_bytes",
                                 "virtual memory size of the process in bytes")
             .add({}, []{return (std::int64_t)ProcessVirtualMemory();});

   if (ProcessMaxFds() >= 0)
      process.observeGauge<std::int64_t>("max_fds",
                 "largest number of file descriptors which the process can have open")
             .add({}, []{return (std::int64_t)ProcessMaxFds();});

   if (ProcessThreads() >= 0)
      process.observeGauge<std::int64_t>("threads",
                                 "threads of the process")
             .add({}, []{return (std::int64_t)ProcessThreads();});

   ProcessStartTime();
   process.observeGauge<double>("start_time_seconds",
                                "start time of the process in Unix seconds")
          .add({}, []{return ProcessStartTime();});
}
}
