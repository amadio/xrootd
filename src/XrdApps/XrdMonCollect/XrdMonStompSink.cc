/******************************************************************************/
/*                                                                            */
/*                  X r d M o n S t o m p S i n k . c c                       */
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

#include <cstdio>
#include <cstring>
#include <ctime>

#include <netdb.h>
#include <netinet/in.h>

#include "XrdApps/XrdMonCollect/XrdMonStompSink.hh"

namespace
{
// The most cached bodies which one wake-up of the thread sends again, so that
// a long backlog does not hold back the new bodies for too long.
const int kDrainPerIter = 64;

// The lines of a body: the messages.
std::vector<std::string> linesOf(const std::string& body, std::size_t from = 0)
{
   std::vector<std::string> out;
   std::size_t pos = 0;
   std::size_t n   = 0;
   while (pos < body.size())
         {std::size_t nl = body.find('\n', pos);
          if (nl == std::string::npos) nl = body.size();
          if (nl > pos)
             {if (n >= from) out.emplace_back(body, pos, nl - pos);
              n++;
             }
          pos = nl + 1;
         }
   return out;
}

std::string joinLines(const std::vector<std::string>& v, std::size_t from)
{
   std::string out;
   for (std::size_t i = from; i < v.size(); i++) {out += v[i]; out += '\n';}
   return out;
}
}

/******************************************************************************/
/*                           C o n s t r u c t o r                            */
/******************************************************************************/

XrdMonStompSink::XrdMonStompSink(std::string n, std::size_t qBytes)
                : name(std::move(n)), q(16, qBytes) {}

XrdMonStompSink::~XrdMonStompSink()
{
   q.close();
   cli.Cancel();
   Join();
   delete cache;
}

/******************************************************************************/
/*                                  I n i t                                   */
/******************************************************************************/

bool XrdMonStompSink::Init(const std::string& url,
                           const XrdMonStomp::Options& opts,
                           const std::string& cacheDir, std::string& err)
{
   if (!cli.Init(url, opts, err)) return false;
   if (!cacheDir.empty())
      {cache = new XrdMonDiskCache(cacheDir);
       if (!cache->Init(err)) return false;
      }
   return true;
}

/******************************************************************************/
/*                                 S t a r t                                  */
/******************************************************************************/

void XrdMonStompSink::Start()
{
   th = std::thread([this]{Run();});
}

/******************************************************************************/
/*                                  W a r n                                   */
/******************************************************************************/

// A broker which is down would give one message for each body, so a transient
// failure is told at most each 10 s. A refused message is always told.
//
void XrdMonStompSink::Warn(const char* what, const std::string& err, bool always)
{
   const time_t now = time(0);
   if (!always && now - warnAt < 10) return;
   warnAt = now;
   fprintf(stderr, "xrdmoncollect: STOMP[%s] %s: %s\n", name.c_str(), what,
           err.c_str());
}

/******************************************************************************/
/*                             S e n d L i n e s                              */
/******************************************************************************/

// Send the messages of a body from the message `next`. On return, `next` is
// the first message which the broker does not have. A message which the
// broker refuses is counted, put into quarantine, and passed over, so that
// one bad message does not hold the others.
//
XrdMonStomp::PostResult XrdMonStompSink::SendLines(const std::string& body,
                                                   std::size_t& next,
                                                   std::string& err)
{
   using R = XrdMonStomp::PostResult;
   std::vector<std::string> msgs = linesOf(body);

   while (next < msgs.size())
         {std::vector<std::string> part(msgs.begin() + next, msgs.end());
          std::size_t confirmed = 0;
          R r = cli.SendBatch(part, confirmed, err);

          // A broker which names no message in its ERROR frame: find the
          // message one at a time.
          if (r == R::Transient && cli.ErrorFrame())
             {next += confirmed;
              r = cli.Send(msgs[next], err);
              if (r == R::Ok) {next++; sent++; continue;}
              confirmed = 0;
             }
          next += confirmed;
          sent += confirmed;
          if (r == R::Ok) return R::Ok;
          if (r == R::Transient) {failures++; return R::Transient;}

          // Rejected: the message `next` cannot be sent.
          failures++;
          dropped++;
          Warn("message refused by the broker", err, true);
          if (cache)
             {std::string e;
              if (!cache->Quarantine(msgs[next] + "\n", e))
                 Warn("quarantine failed", e, true);
             }
          next++;
         }
   return R::Ok;
}

/******************************************************************************/
/*                                  K e e p                                   */
/******************************************************************************/

// Put the messages of a body from the message `from` into the cache, or count
// them as lost.
//
void XrdMonStompSink::Keep(const std::string& body, std::size_t from)
{
   std::vector<std::string> msgs = linesOf(body, from);
   if (msgs.empty()) return;
   if (!cache) {dropped += msgs.size(); return;}
   std::string e;
   if (!cache->Store(joinLines(msgs, 0), e))
      {dropped += msgs.size();
       Warn("cache store failed", e, true);
      }
}

/******************************************************************************/
/*                                 D r a i n                                  */
/******************************************************************************/

// Send the cached bodies again, oldest first, until the broker fails. A body
// is removed from the cache when all its messages are sent. If the broker
// fails in the middle of a body, the body stays, and the messages which the
// broker has already arrive a second time later.
//
void XrdMonStompSink::Drain()
{
   if (!cache || cache->Empty()) return;
   std::string e;
   for (int i = 0; i < kDrainPerIter; i++)
       {int r = cache->ReplayOldest(
                   [&](const std::string& b)
                      {std::size_t next = 0;
                       std::string se;
                       return SendLines(b, next, se) == XrdMonStomp::PostResult::Ok
                            ? XrdMonDiskCache::Verdict::Delivered
                            : XrdMonDiskCache::Verdict::Unavailable;
                      }, e);
        if (!e.empty()) {Warn("cache", e, true); e.clear();}
        if (r != 1) break;
       }
}

/******************************************************************************/
/*                                   R u n                                    */
/******************************************************************************/

void XrdMonStompSink::Run()
{
   XrdMonBody body;
   for (;;)
       {if (q.takeFor(body, 1000))
           {busy.store(true);
            if (cache && !cache->Empty())
               {// Keep the order: the new body goes behind the backlog.
                Keep(*body, 0);
                Drain();
               }
               else
               {std::size_t next = 0;
                std::string e;
                if (SendLines(*body, next, e) != XrdMonStomp::PostResult::Ok)
                   {Warn("send failed", e);
                    Keep(*body, next);
                   }
               }
            body.reset();
            busy.store(false);
           }
           else
           {if (q.closedDrained()) break;
            std::string e;
            cli.Idle(e);                // the heart-beat; no connect
            Drain();
           }
       }
   cli.Close();
   done.store(true);
}

/******************************************************************************/
/*                          X r d M o n B a s e 6 4                           */
/******************************************************************************/

void XrdMonBase64(std::string& out, const unsigned char* d, std::size_t len)
{
   static const char kAlpha[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
   out.reserve(out.size() + 4 * ((len + 2) / 3));
   std::size_t i = 0;
   for (; i + 2 < len; i += 3)
       {const unsigned v = (d[i] << 16) | (d[i+1] << 8) | d[i+2];
        out += kAlpha[(v >> 18) & 63]; out += kAlpha[(v >> 12) & 63];
        out += kAlpha[(v >>  6) & 63]; out += kAlpha[v & 63];
       }
   if (i + 1 == len)
      {const unsigned v = d[i] << 16;
       out += kAlpha[(v >> 18) & 63]; out += kAlpha[(v >> 12) & 63];
       out += "==";
      }
   else if (i + 2 == len)
      {const unsigned v = (d[i] << 16) | (d[i+1] << 8);
       out += kAlpha[(v >> 18) & 63]; out += kAlpha[(v >> 12) & 63];
       out += kAlpha[(v >>  6) & 63]; out += '=';
      }
}

/******************************************************************************/
/*                 X r d M o n S h o v e l e r E n v e l o p e                */
/******************************************************************************/

std::string XrdMonShovelerEnvelope(const sockaddr* sa, socklen_t sl,
                                   const char* data, std::size_t len,
                                   const std::string& version)
{
// The numeric address, in the IPv4 form for an IPv4-mapped address.
//
   sockaddr_in v4;
   if (sa->sa_family == AF_INET6 && sl >= (socklen_t)sizeof(sockaddr_in6))
      {const sockaddr_in6* s6 = reinterpret_cast<const sockaddr_in6*>(sa);
       if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr))
          {memset(&v4, 0, sizeof(v4));
           v4.sin_family = AF_INET;
           v4.sin_port   = s6->sin6_port;
           memcpy(&v4.sin_addr, s6->sin6_addr.s6_addr + 12, 4);
           sa = reinterpret_cast<const sockaddr*>(&v4);
           sl = sizeof(v4);
          }
      }
   char host[NI_MAXHOST] = "", serv[NI_MAXSERV] = "";
   if (getnameinfo(sa, sl, host, sizeof(host), serv, sizeof(serv),
                   NI_NUMERICHOST | NI_NUMERICSERV) != 0)
      {strcpy(host, "unknown"); strcpy(serv, "0");}

// The address, the version and the data have no character which needs an
// escape in JSON, except the version, which the caller gives.
//
   std::string out = "{\"remote\":\"";
   if (sa->sa_family == AF_INET6) {out += '['; out += host; out += ']';}
      else out += host;
   out += ':'; out += serv;
   out += "\",\"version\":\"";
   for (char c : version)
       if (c != '"' && c != '\\' && (unsigned char)c >= 0x20) out += c;
   out += "\",\"data\":\"";
   XrdMonBase64(out, reinterpret_cast<const unsigned char*>(data), len);
   out += "\"}";
   return out;
}
