#ifndef __XRDMONSTOMPSINK_HH__
#define __XRDMONSTOMPSINK_HH__
/******************************************************************************/
/*                                                                            */
/*                  X r d M o n S t o m p S i n k . h h                       */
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
/*                                                                            */
/* The copyright holder's institutional names and contributor's names may not */
/* be used to endorse or promote products derived from this software without  */
/* specific prior written permission of the institution or contributor.       */
/******************************************************************************/

#include <sys/socket.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "XrdApps/XrdMonCollect/XrdMonDiskCache.hh"
#include "XrdApps/XrdMonCollect/XrdMonSinkQueue.hh"
#include "XrdApps/XrdMonCollect/XrdMonStomp.hh"

//-----------------------------------------------------------------------------
//! A STOMP destination of the collector: a queue, a thread, a client and an
//! optional disk cache, as the OpenSearch and OTLP destinations have.
//!
//! A body in the queue is one or more messages, one in each line (a message
//! has no newline: it is one JSON object). The thread sends the messages of a
//! body in one window (XrdMonStomp::SendBatch) and waits for the receipts. A
//! body which the broker did not confirm goes to the disk cache, from the
//! first message which it did not confirm, and the thread sends the cache
//! again, oldest first, when the broker is back. Delivery is at least once: a
//! message of a cached body can arrive two times.
//!
//! The producer (the serializer thread) only calls Push(); it never waits.
//-----------------------------------------------------------------------------

class XrdMonStompSink
{
public:

//! @param name   the name of the destination, for the messages and metrics.
//! @param qBytes the most bytes in the queue (0: no limit by bytes).
XrdMonStompSink(std::string name, std::size_t qBytes);
~XrdMonStompSink();

XrdMonStompSink(const XrdMonStompSink&)            = delete;
XrdMonStompSink& operator=(const XrdMonStompSink&) = delete;

//! Set the broker (see XrdMonStomp::Init) and, if cacheDir is not empty, the
//! disk cache. No connection is made.
bool Init(const std::string& url, const XrdMonStomp::Options& opts,
          const std::string& cacheDir, std::string& err);

void Start();                       //!< start the thread
void Push(XrdMonBody body) {q.push(std::move(body));}
void Close() {q.close();}           //!< the thread sends what it has and ends
bool Done() const {return done.load();}
void Cancel() {cli.Cancel();}       //!< end a send which waits (shutdown)
void Join() {if (th.joinable()) th.join();}

//! True when the thread has nothing to send.
bool Idle() {return q.bodies() == 0 && !busy.load();}

const std::string& Name() const {return name;}
const std::string& Destination() const {return cli.Destination();}

//! For the metrics.
std::size_t   QueueBodies() {return q.bodies();}
std::size_t   QueueBytes()  {return q.bytes();}
std::uint64_t Overflowed()  {return q.overflowed();}
std::uint64_t Sent()     const {return sent.load();}
std::uint64_t Failures() const {return failures.load();}
std::uint64_t Dropped()  const {return dropped.load();}
bool          Connected() const {return cli.Connected();}
XrdMonDiskCache* Cache() {return cache;}

private:

void Run();
XrdMonStomp::PostResult SendLines(const std::string& body,
                                  std::size_t& next, std::string& err);
void Keep(const std::string& body, std::size_t from);
void Drain();
void Warn(const char* what, const std::string& err, bool always = false);

std::string      name;
XrdMonStomp      cli;
XrdMonSinkQueue  q;
XrdMonDiskCache* cache = nullptr;
std::thread      th;
std::atomic<bool>          busy{false}, done{false};
std::atomic<std::uint64_t> sent{0}, failures{0}, dropped{0};
time_t           warnAt = 0;
};

//-----------------------------------------------------------------------------
//! The message of the OSG xrootd-monitoring-shoveler for one datagram:
//! {"remote":"<ip>:<port>","version":"<version>","data":"<base64>"}. The
//! address is numeric, an IPv6 address has brackets, and an IPv4-mapped
//! address is in the IPv4 form, as the OSG shoveler writes them. The data is
//! the whole datagram in the standard base64 alphabet, with padding.
//-----------------------------------------------------------------------------

std::string XrdMonShovelerEnvelope(const sockaddr* sa, socklen_t sl,
                                   const char* data, std::size_t len,
                                   const std::string& version);

//! The standard base64 encoding (RFC 4648, section 4), with padding.
void XrdMonBase64(std::string& out, const unsigned char* data, std::size_t len);

#endif
