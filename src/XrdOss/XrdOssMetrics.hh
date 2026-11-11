#ifndef __XRDOSS_METRICS_HH__
#define __XRDOSS_METRICS_HH__
/******************************************************************************/
/*                                                                            */
/*                      X r d O s s M e t r i c s . h h                       */
/*                                                                            */
/* (c) 2026 by the Board of Trustees of the Leland Stanford, Jr., University  */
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

#include <ctime>
#include <string>
#include <vector>

class XrdSysError;
namespace XrdMetrics {class Subsystem;}

//-----------------------------------------------------------------------------
//! The space metrics of the storage system (subsystem "oss"): the space and
//! the inodes of the file system of each exported path, and the space of each
//! space name (oss.space).
//!
//! A call of statvfs() can block without limit on a network file system which
//! is dead, and the space scan of XrdOssCache holds its mutex while it makes
//! that call. A scrape must not block, so no reader runs at scrape time. One
//! thread reads all the values at a fixed interval and stores them in gauges.
//! The gauge scan_timestamp_seconds has the time of the last complete pass:
//! when the thread is blocked, the values stay and this time gets old.
//-----------------------------------------------------------------------------

namespace XrdOssMetrics
{
//! An exported path: the logical path, which is the label of its series, and
//! the physical path, which statvfs() reads.
struct Path
      {std::string logical;
       std::string physical;
      };

//! Seconds between two passes of the thread.
inline constexpr int kScanInterval = 30;

//! Make one pass: set the gauges of each path and of each space name, then
//! the time of the pass. The series of a path whose statvfs() fails are
//! removed. A value which the file system or the storage system does not
//! have gets no series: the inodes of a file system which reports none, the
//! used bytes without usage tracking, the quota of a space without one.
//!
//! @param sub    the subsystem which gets the series.
//! @param paths  the exported paths.
//! @param now    the time of the pass, in Unix seconds.
void Refresh(XrdMetrics::Subsystem &sub, const std::vector<Path> &paths,
             time_t now);

//! Start the thread which calls Refresh() each kScanInterval seconds on the
//! subsystem "oss" of the collector "xrootd". Only the first call in a
//! process has an effect: the metrics are of the first storage system which
//! the process configures.
//!
//! @param paths  the exported paths (can be empty).
//! @param eDest  where to report that the thread cannot start.
void Start(std::vector<Path> paths, XrdSysError &eDest);
}
#endif
