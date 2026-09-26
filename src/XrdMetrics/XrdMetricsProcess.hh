#ifndef __XRDMETRICSPROCESS_HH__
#define __XRDMETRICSPROCESS_HH__
/******************************************************************************/
/*                                                                            */
/*                 X r d M e t r i c s P r o c e s s . h h                    */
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

#include <cstddef>

namespace XrdMetrics
{
class Collector;

//! Resident set size of this process, in bytes.
//!
//! Cheap enough (a few microseconds, no allocation) to call at scrape time.
//!
//! @return the size in bytes, or 0 if this platform has no reader. A caller
//!         must treat 0 as "unknown", never as "no memory".
std::size_t ProcessResidentMemory();

//! Number of file descriptors which this process has open.
//!
//! @return the number, or -1 if this platform has no reader.
long ProcessOpenFds();

//! Virtual memory size (address space) of this process, in bytes.
//!
//! @return the size in bytes, or 0 if this platform has no reader.
std::size_t ProcessVirtualMemory();

//! Largest number of file descriptors which this process can have open: the
//! soft limit RLIMIT_NOFILE.
//!
//! @return the limit, or -1 if there is no limit or no reader.
long ProcessMaxFds();

//! Number of threads of this process, all of them, not only the threads of
//! the scheduler.
//!
//! @return the number, or -1 if this platform has no reader.
long ProcessThreads();

//! Start time of this process, in Unix seconds, as the system has it (Linux:
//! /proc/self/stat and the boot time; macOS: proc_pidinfo). On another
//! platform it is the time of the first call.
double ProcessStartTime();

//! Register the metrics of this process in the subsystem "process" of the
//! collector. With the collector of the process which has no prefix,
//! GetCollector(""), they get the names of the Prometheus client libraries,
//! which the dashboards and the alert rules for a process use:
//!
//!   process_cpu_seconds_total                       counter (user + system)
//!   process_cpu_user_seconds_total                  counter
//!   process_cpu_system_seconds_total                counter
//!   process_resident_memory_bytes                   gauge
//!   process_virtual_memory_bytes                    gauge
//!   process_open_fds                                gauge
//!   process_max_fds                                 gauge
//!   process_threads                                 gauge
//!   process_start_time_seconds                      gauge
//!
//! The readers run at scrape time. A metric whose reader does not work on
//! this platform is not registered, so that it shows no series and not a
//! zero which looks correct. A second call for the same collector does
//! nothing.
void RegisterProcessMetrics(Collector& collector);
}
#endif
