/******************************************************************************/
/*                                                                            */
/*                      X r d O s s M e t r i c s . c c                       */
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

#include <atomic>
#include <cstdint>

#ifdef __APPLE__
#include <sys/mount.h>
#include <sys/param.h>
#else
#include <sys/statvfs.h>
#endif
#include <unistd.h>

#include "XrdMetrics/XrdMetricsRegistry.hh"
#include "XrdOss/XrdOssCache.hh"
#include "XrdOss/XrdOssMetrics.hh"
#include "XrdOss/XrdOssSpace.hh"
#include "XrdSys/XrdSysError.hh"
#include "XrdSys/XrdSysPthread.hh"

namespace
{
const char *kPathSize   = "size of the file system of an exported path in bytes";
const char *kPathFree   = "space of the file system of an exported path which "
                          "a user without privileges can use, in bytes";
const char *kPathInodes = "inodes of the file system of an exported path";
const char *kPathInFree = "free inodes of the file system of an exported path";
const char *kPathRO     = "1 if the file system of an exported path is "
                          "mounted read-only, else 0";
const char *kSpSize     = "size of all the partitions of a space name in bytes";
const char *kSpFree     = "free space of all the partitions of a space name "
                          "in bytes";
const char *kSpContig   = "largest free space of one partition of a space "
                          "name in bytes";
const char *kSpParts    = "partitions of a space name";
const char *kSpUsed     = "bytes which the files of a space name use, from "
                          "the usage tracking of the storage system";
const char *kSpQuota    = "quota of a space name in bytes";
const char *kScanTime   = "time of the last complete read of the space values "
                          "of the storage system, in Unix seconds";

void Set(XrdMetrics::Subsystem &sub, const char *name, const char *help,
         const char *label, const std::string &value, long long v)
{
   sub.gaugeSeries<std::int64_t>(name, help, {{label, value}})
      = static_cast<std::int64_t>(v);
}

struct ThreadArgs
      {std::vector<XrdOssMetrics::Path> paths;
       XrdMetrics::Subsystem           *sub;
      };

void *Loop(void *arg)
{
   ThreadArgs *args = static_cast<ThreadArgs *>(arg);

   while(true)
        {XrdOssMetrics::Refresh(*args->sub, args->paths, time(nullptr));
         sleep(XrdOssMetrics::kScanInterval);
        }
   return nullptr;
}
}

/******************************************************************************/
/*                               R e f r e s h                                */
/******************************************************************************/

void XrdOssMetrics::Refresh(XrdMetrics::Subsystem &sub,
                            const std::vector<Path> &paths, time_t now)
{
// The file system of each exported path. The free space is the space for a
// user without privileges (f_bavail), as in the summary statistics and in
// the answers of the storage system to a space query.
//
   for (const Path &p : paths)
       {
#ifdef __APPLE__
        // statvfs() of macOS has counts of 32 bits: a file system with more
        // inodes or blocks gives wrong values. statfs() has 64 bits.
        struct statfs fs;
        if (statfs(p.physical.c_str(), &fs))
           {sub.removeSeries({{"path", p.logical}});
            continue;
           }
        const long long unit     = fs.f_bsize;
        const bool      readOnly = (fs.f_flags & MNT_RDONLY) != 0;
#else
        struct statvfs fs;
        if (statvfs(p.physical.c_str(), &fs))
           {sub.removeSeries({{"path", p.logical}});
            continue;
           }
        const long long unit     = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
        const bool      readOnly = (fs.f_flag & ST_RDONLY) != 0;
#endif
        Set(sub, "path_size_bytes", kPathSize, "path", p.logical,
            static_cast<long long>(fs.f_blocks) * unit);
        Set(sub, "path_free_bytes", kPathFree, "path", p.logical,
            static_cast<long long>(fs.f_bavail) * unit);
        Set(sub, "path_readonly", kPathRO, "path", p.logical, readOnly ? 1 : 0);

        // Some file systems have no fixed number of inodes and report zero.
        if (fs.f_files)
           {Set(sub, "path_inodes", kPathInodes, "path", p.logical,
                static_cast<long long>(fs.f_files));
            Set(sub, "path_inodes_free", kPathInFree, "path", p.logical,
                static_cast<long long>(fs.f_ffree));
           }
       }

// The space names. getSpace() takes the mutex of the cache, which the space
// scan holds while it calls statvfs(), so this can block too.
//
   const bool usage = (XrdOssSpace::Init() & XrdOssSpace::haveUsage) != 0;
   for (XrdOssCache_Group *fsg = XrdOssCache_Group::fsgroups; fsg;
        fsg = fsg->next)
       {XrdOssCache_Space space;
        const int parts = XrdOssCache_FS::getSpace(space, fsg);
        if (parts < 1) continue;

        const std::string name = fsg->group;
        Set(sub, "space_size_bytes", kSpSize, "space", name, space.Total);
        Set(sub, "space_free_bytes", kSpFree, "space", name, space.Free);
        Set(sub, "space_free_contiguous_bytes", kSpContig, "space", name,
            space.Maxfree);
        Set(sub, "space_partitions", kSpParts, "space", name, parts);
        if (usage && space.Usage >= 0)
           Set(sub, "space_used_bytes", kSpUsed, "space", name, space.Usage);
        if (space.Quota >= 0)
           Set(sub, "space_quota_bytes", kSpQuota, "space", name, space.Quota);
       }

   sub.gaugeSeries<std::int64_t>("scan_timestamp_seconds", kScanTime)
      = static_cast<std::int64_t>(now);
}

/******************************************************************************/
/*                                 S t a r t                                  */
/******************************************************************************/

void XrdOssMetrics::Start(std::vector<Path> paths, XrdSysError &eDest)
{
   static std::atomic<bool> started{false};
   if (started.exchange(true)) return;

// The arguments live as long as the process, as the thread does.
//
   ThreadArgs *args = new ThreadArgs{std::move(paths),
                 &XrdMetrics::GetCollector("xrootd").subsystem("oss")};

   pthread_t tid;
   int rc = XrdSysThread::Run(&tid, Loop, args, 0, "space metrics");
   if (rc)
      {eDest.Emsg("Config", rc, "create space metrics thread");
       delete args;
      }
}
