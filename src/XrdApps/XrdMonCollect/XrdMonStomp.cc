/******************************************************************************/
/*                                                                            */
/*                      X r d M o n S t o m p . c c                           */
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

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "XrdApps/XrdMonCollect/XrdMonStomp.hh"
#include "XrdTls/XrdTls.hh"
#include "XrdTls/XrdTlsContext.hh"
#include "XrdTls/XrdTlsSocket.hh"

// A send to a connection which the peer closed must give an error and no
// signal. Linux has a flag for each send; macOS has an option of the socket.
//
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace
{
const int         kPollSliceMs = 100;     // how often a wait looks at Cancel()
const std::size_t kTlsChunk    = 16384;   // one TLS record

// Escape the text of a header name or value (specification, "Value
// Encoding").
//
void appendEscaped(std::string& out, const std::string& s)
{
   for (char c : s)
       switch(c)
             {case '\r': out += "\\r";  break;
              case '\n': out += "\\n";  break;
              case ':':  out += "\\c";  break;
              case '\\': out += "\\\\"; break;
              default:   out.push_back(c);
             }
}

// The reverse. An escape which the specification does not have is an error.
//
bool unescape(const char* s, std::size_t n, std::string& out)
{
   out.clear();
   out.reserve(n);
   for (std::size_t i = 0; i < n; i++)
       {if (s[i] != '\\') {out.push_back(s[i]); continue;}
        if (++i == n) return false;
        switch(s[i])
              {case 'r':  out.push_back('\r'); break;
               case 'n':  out.push_back('\n'); break;
               case 'c':  out.push_back(':');  break;
               case '\\': out.push_back('\\'); break;
               default:   return false;
              }
       }
   return true;
}

std::string sysText(int err)
{
   char buf[64];
   snprintf(buf, sizeof(buf), "errno %d", err);
   return buf;
}

bool isFile(const char* path)
{
   struct stat st;
   return !stat(path, &st) && S_ISREG(st.st_mode);
}

bool isDir(const char* path)
{
   struct stat st;
   return !stat(path, &st) && S_ISDIR(st.st_mode);
}
}

/******************************************************************************/
/*                     X r d M o n S t o m p E n c o d e                      */
/******************************************************************************/

void XrdMonStompEncode(std::string& out, const std::string& command,
                       const XrdMonStompHeaders& headers,
                       const std::string& body, bool contentLength)
{
   const bool raw = (command == "CONNECT" || command == "CONNECTED");

   out += command;
   out.push_back('\n');
   for (const auto& h : headers)
       {if (raw) {out += h.first; out.push_back(':'); out += h.second;}
           else  {appendEscaped(out, h.first);
                  out.push_back(':');
                  appendEscaped(out, h.second);
                 }
        out.push_back('\n');
       }
   if (contentLength || !body.empty())
      {char num[40];
       snprintf(num, sizeof(num), "content-length:%zu\n", body.size());
       out += num;
      }
   out.push_back('\n');
   out += body;
   out.push_back('\0');
}

/******************************************************************************/
/*                     X r d M o n S t o m p P a r s e r                      */
/******************************************************************************/

XrdMonStompParser::Result
XrdMonStompParser::Fail(std::string& err, const char* why)
{
   failed = true;
   buf.clear();
   err = std::string("not a STOMP frame: ") + why;
   return Error;
}

XrdMonStompParser::Result
XrdMonStompParser::Next(XrdMonStompFrame& frame, std::string& err)
{
   if (failed) {err = "not a STOMP frame: the stream is in error"; return Error;}
   if (buf.empty()) return NeedMore;

// An end of line where a frame can start is a heart-beat. It is LF, or CR LF.
//
   if (buf[0] == '\n') {buf.erase(0, 1); return HeartBeat;}
   if (buf[0] == '\r')
      {if (buf.size() < 2) return NeedMore;
       if (buf[1] != '\n') return Fail(err, "a carriage return without a line feed");
       buf.erase(0, 2);
       return HeartBeat;
      }

// Read the lines of the command and of the headers. Nothing is taken out of
// the buffer until the frame is complete.
//
   auto incomplete = [&]() -> Result
        {if (buf.size() > maxFrame) return Fail(err, "the frame is too large");
         return NeedMore;
        };

   std::size_t pos = 0;
   auto line = [&](const char*& p, std::size_t& n) -> bool
        {const std::size_t nl = buf.find('\n', pos);
         if (nl == std::string::npos) return false;
         p = buf.data() + pos;
         n = nl - pos;
         if (n && p[n-1] == '\r') n--;
         pos = nl + 1;
         return true;
        };

   const char* p;
   std::size_t n;
   if (!line(p, n)) return incomplete();
   if (!n) return Fail(err, "no command");
   for (std::size_t i = 0; i < n; i++)
       if (p[i] < 'A' || p[i] > 'Z') return Fail(err, "the command is not a word");

   XrdMonStompFrame f;
   f.command.assign(p, n);
   const bool raw = (f.command == "CONNECT" || f.command == "CONNECTED");

   for (;;)
       {if (!line(p, n)) return incomplete();
        if (!n) break;
        const char* colon = static_cast<const char*>(memchr(p, ':', n));
        if (!colon) return Fail(err, "a header has no colon");
        const std::size_t kn = static_cast<std::size_t>(colon - p);
        std::string key, val;
        if (raw) {key.assign(p, kn); val.assign(colon + 1, n - kn - 1);}
           else if (!unescape(p, kn, key)
                ||  !unescape(colon + 1, n - kn - 1, val))
                   return Fail(err, "a header has an escape which is not defined");
        f.headers.emplace_back(std::move(key), std::move(val));
       }

// With a content-length header, the body is that number of octets, and it
// can have NULL octets. Without one, the body ends at the first NULL octet.
//
   std::size_t end;
   if (const std::string* cl = f.Header("content-length"))
      {if (cl->empty() || cl->find_first_not_of("0123456789") != std::string::npos
       ||  cl->size() > 12)
          return Fail(err, "the content-length is not a number");
       const std::size_t len = static_cast<std::size_t>(strtoull(cl->c_str(), nullptr, 10));
       if (len > maxFrame) return Fail(err, "the frame is too large");
       if (buf.size() < pos + len + 1) return incomplete();
       if (buf[pos + len] != '\0')
          return Fail(err, "no NULL octet after the body");
       end = pos + len;
      }
      else {end = buf.find('\0', pos);
            if (end == std::string::npos) return incomplete();
           }

   f.body.assign(buf, pos, end - pos);
   buf.erase(0, end + 1);
   frame = std::move(f);
   return Frame;
}

/******************************************************************************/
/*                           X r d M o n S t o m p                            */
/******************************************************************************/

XrdMonStomp::XrdMonStomp()  {}

XrdMonStomp::~XrdMonStomp()
{
   if (tlsSock) tlsSock->Shutdown(XrdTlsSocket::sdForce);
   tlsSock.reset();
   if (fd >= 0) close(fd);
}

/******************************************************************************/
/*                              P a r s e U r l                               */
/******************************************************************************/

bool XrdMonStomp::ParseUrl(const std::string& url, bool& tls, std::string& host,
                           int& port, std::string& user, std::string& pass,
                           std::string& err)
{
   const std::size_t sep = url.find("://");
   if (sep == std::string::npos)
      {err = "the STOMP URL '" + url + "' has no scheme"; return false;}
   const std::string scheme = url.substr(0, sep);

// ActiveMQ names its TLS transport "stomp+ssl". "stomps" follows the form of
// https, and "stomp+tls" is the present name of the protocol.
//
   if (scheme == "stomp") tls = false;
      else if (scheme == "stomp+ssl" || scheme == "stomp+tls"
           ||  scheme == "stomps") tls = true;
      else {err = "the scheme '" + scheme + "' is not stomp, stomp+ssl, "
                  "stomp+tls or stomps"; return false;}

   std::string rest = url.substr(sep + 3);
   const std::size_t slash = rest.find('/');
   if (slash != std::string::npos)
      {if (slash + 1 != rest.size())
          {err = "the STOMP URL '" + url + "' has a path; give the "
                 "destination as an option"; return false;}
       rest.erase(slash);
      }

   user.clear(); pass.clear();
   const std::size_t at = rest.rfind('@');
   if (at != std::string::npos)
      {const std::string info = rest.substr(0, at);
       const std::size_t colon = info.find(':');
       user = info.substr(0, colon);
       if (colon != std::string::npos) pass = info.substr(colon + 1);
       rest.erase(0, at + 1);
      }

   std::string portText;
   bool hasPort = false;
   if (!rest.empty() && rest[0] == '[')
      {const std::size_t close = rest.find(']');
       if (close == std::string::npos)
          {err = "the STOMP URL '" + url + "' has no ']'"; return false;}
       host = rest.substr(1, close - 1);
       if (close + 1 < rest.size())
          {if (rest[close + 1] != ':')
              {err = "the STOMP URL '" + url + "' is not valid after ']'";
               return false;}
           portText = rest.substr(close + 2);
           hasPort  = true;
          }
      }
      else {const std::size_t colon = rest.rfind(':');
            host = rest.substr(0, colon);
            if (colon != std::string::npos)
               {portText = rest.substr(colon + 1); hasPort = true;}
           }

   if (host.empty()) {err = "the STOMP URL '" + url + "' has no host"; return false;}

   port = tls ? 61614 : 61613;
   if (hasPort)
      {if (portText.empty() || portText.size() > 5
       ||  portText.find_first_not_of("0123456789") != std::string::npos
       ||  (port = atoi(portText.c_str())) < 1 || port > 65535)
          {err = "the port '" + portText + "' of the STOMP URL is not valid";
           return false;}
      }
   return true;
}

/******************************************************************************/
/*                                  I n i t                                   */
/******************************************************************************/

bool XrdMonStomp::Init(const std::string& url, const Options& options,
                       std::string& err)
{
   ready = false;
   opt   = options;

   std::string user, pass;
   if (!ParseUrl(url, tls, host, port, user, pass, err)) return false;
   if (opt.login.empty() && !user.empty()) {opt.login = user; opt.passcode = pass;}

   if (opt.destination.empty())
      {err = "the STOMP destination is empty"; return false;}
   if (opt.destination.find_first_of("\r\n") != std::string::npos)
      {err = "the STOMP destination has a line end"; return false;}
   dest = opt.destination[0] == '/' ? opt.destination
        : std::string(opt.queue ? "/queue/" : "/topic/") + opt.destination;

// The headers which the client sets itself. A second one in a frame would
// have no effect at the broker ("the first one wins"), so refuse it here.
//
   for (const auto& h : opt.headers)
       if (h.first == "destination" || h.first == "content-length"
       ||  h.first == "content-type" || h.first == "receipt"
       ||  h.first.empty())
          {err = "the header '" + h.first + "' cannot be set as a fixed "
                 "STOMP header"; return false;}

   if (opt.connectSecs  < 1) opt.connectSecs  = 1;
   if (opt.sendSecs     < 1) opt.sendSecs     = 1;
   if (opt.receiptSecs  < 1) opt.receiptSecs  = 1;
   if (opt.cooldownSecs < 0) opt.cooldownSecs = 0;
   if (opt.heartBeatMs  < 0) opt.heartBeatMs  = 0;
   if (!opt.windowFrames)    opt.windowFrames = 1;
   if (!opt.windowBytes)     opt.windowBytes  = 1;

   tlsCtx.reset();
   if (tls)
      {// The context of XrdTls needs a CA file or directory for a client. Try
       // the usual places of the system if the caller gave none.
       const char* caFile = opt.caFile.empty() ? nullptr : opt.caFile.c_str();
       const char* caDir  = opt.caDir.empty()  ? nullptr : opt.caDir.c_str();
       if (!caFile && !caDir)
          {static const char* files[] = {"/etc/ssl/certs/ca-certificates.crt",
                                         "/etc/pki/tls/certs/ca-bundle.crt",
                                         "/etc/ssl/ca-bundle.pem",
                                         "/etc/ssl/cert.pem"};
           static const char* dirs[]  = {"/etc/grid-security/certificates",
                                         "/etc/ssl/certs"};
           for (const char* f : files) if (isFile(f)) {caFile = f; break;}
           if (!caFile)
              for (const char* d : dirs) if (isDir(d)) {caDir = d; break;}
          }

       // The time limit of the handshake has 8 bits. With "insecure", clcOF
       // turns the check of the certificate of the broker off.
       uint64_t ctxOpts = static_cast<uint64_t>(std::min(opt.connectSecs, 255));
       if (opt.insecure) ctxOpts |= XrdTlsContext::clcOF;

       std::string why = "unknown error";
       tlsCtx.reset(new XrdTlsContext(opt.cert.empty() ? nullptr : opt.cert.c_str(),
                                      opt.key.empty()  ? nullptr : opt.key.c_str(),
                                      caDir, caFile, ctxOpts, &why));
       if (!tlsCtx->isOK())
          {tlsCtx.reset();
           err = "cannot make the TLS context for " + host + ": " + why;
           return false;
          }

       // OpenSSL writes to the socket without a flag against SIGPIPE.
       signal(SIGPIPE, SIG_IGN);
      }

   ready = true;
   return true;
}

/******************************************************************************/
/*                                  D r o p                                   */
/******************************************************************************/

void XrdMonStomp::Drop()
{
   if (tlsSock) tlsSock->Shutdown(XrdTlsSocket::sdForce);
   tlsSock.reset();
   if (fd >= 0) {close(fd); fd = -1;}
   parser.Reset();
   sendBeatMs = recvBeatMs = 0;
   nextTry = Clock::now() + std::chrono::seconds(opt.cooldownSecs);
}

/******************************************************************************/
/*                     R e a d S o m e / W r i t e S o m e                    */
/******************************************************************************/

// Read what the connection has, without a wait, and give it to the parser.
//
XrdMonStomp::IoRc XrdMonStomp::ReadSome(bool& progress, bool& wantWrite,
                                        std::string& err)
{
   char buf[8192];
   for (;;)
       {if (tlsSock)
           {int n = 0;
            XrdTls::RC rc = tlsSock->Read(buf, sizeof(buf), n);
            if (rc == XrdTls::TLS_AOK)
               {if (n <= 0) return ioOk;
                parser.Feed(buf, static_cast<std::size_t>(n));
                progress = true;
                continue;
               }
            if (rc == XrdTls::TLS_WantRead)  return ioOk;
            if (rc == XrdTls::TLS_WantWrite) {wantWrite = true; return ioOk;}
            if (rc == XrdTls::TLS_CON_Closed)
               {err = "the broker closed the connection"; return ioClosed;}
            err = "TLS read failed: " + XrdTls::RC2Text(rc);
            return ioError;
           }

        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n > 0)
           {parser.Feed(buf, static_cast<std::size_t>(n));
            progress = true;
            if (static_cast<std::size_t>(n) < sizeof(buf)) return ioOk;
            continue;
           }
        if (n == 0) {err = "the broker closed the connection"; return ioClosed;}
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return ioOk;
        err = "read from the broker failed: " + sysText(errno);
        return ioError;
       }
}

// Write a part of out, without a wait.
//
XrdMonStomp::IoRc XrdMonStomp::WriteSome(const std::string& out,
                                         std::size_t& off, bool& progress,
                                         bool& wantRead, std::string& err)
{
   while (off < out.size())
         {if (tlsSock)
             {// A TLS write which could not complete must be made again with
              // the same bytes, so the size of a part depends only on off.
              const std::size_t len = std::min(out.size() - off, kTlsChunk);
              int n = 0;
              XrdTls::RC rc = tlsSock->Write(out.data() + off, len, n);
              if (rc == XrdTls::TLS_AOK)
                 {if (n <= 0) return ioOk;
                  off += static_cast<std::size_t>(n);
                  progress = true;
                  continue;
                 }
              if (rc == XrdTls::TLS_WantWrite) return ioOk;
              if (rc == XrdTls::TLS_WantRead)  {wantRead = true; return ioOk;}
              if (rc == XrdTls::TLS_CON_Closed)
                 {err = "the broker closed the connection"; return ioClosed;}
              err = "TLS write failed: " + XrdTls::RC2Text(rc);
              return ioError;
             }

          ssize_t n = send(fd, out.data() + off, out.size() - off, MSG_NOSIGNAL);
          if (n > 0)
             {off += static_cast<std::size_t>(n); progress = true; continue;}
          if (n < 0 && errno == EINTR) continue;
          if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return ioOk;
          err = "write to the broker failed: "
              + (n < 0 ? sysText(errno) : std::string("connection closed"));
          return n < 0 && errno != EPIPE && errno != ECONNRESET ? ioError
                                                                : ioClosed;
         }
   return ioOk;
}

/******************************************************************************/
/*                                  P u m p                                   */
/******************************************************************************/

// Move bytes in the two directions until all of out is written and, with
// untilData, until the broker sent something. The read side always runs, so
// that the receipts of a large write do not fill the buffers of the two ends.
//
XrdMonStomp::IoRc XrdMonStomp::Pump(std::string* out, std::size_t& outOff,
                                    Clock::time_point deadline, bool untilData,
                                    std::string& err)
{
   bool gotData = false;
   for (;;)
       {if (cancelled.load(std::memory_order_relaxed))
           {err = "cancelled"; return ioCancelled;}

        bool wrote = false, got = false, readWantsWrite = false,
             writeWantsRead = false;
        const bool writing = out && outOff < out->size();
        if (writing)
           {IoRc rc = WriteSome(*out, outOff, wrote, writeWantsRead, err);
            if (wrote) lastWrite = Clock::now();
            if (rc != ioOk)
               {// The broker can have sent an ERROR frame before it closed:
                // read it, so that the caller finds it in the parser.
                std::string ignore;
                ReadSome(got, readWantsWrite, ignore);
                return rc;
               }
           }
        IoRc rc = ReadSome(got, readWantsWrite, err);
        if (got) {lastRead = Clock::now(); gotData = true;}
        if (rc != ioOk)
           {// What the broker sent before it closed can be an ERROR frame;
            // the caller reads it from the parser.
            return rc;
           }

        const bool written = !out || outOff == out->size();
        if (written && (!untilData || gotData)) return ioOk;
        if (wrote || got) continue;

        const auto now = Clock::now();
        if (now >= deadline) {err = "timeout"; return ioTimeout;}
        long ms = static_cast<long>(std::chrono::duration_cast<
                  std::chrono::milliseconds>(deadline - now).count()) + 1;
        if (ms > kPollSliceMs) ms = kPollSliceMs;

        struct pollfd pfd;
        pfd.fd      = fd;
        pfd.events  = POLLIN;
        pfd.revents = 0;
        if ((!written && !writeWantsRead) || readWantsWrite) pfd.events |= POLLOUT;
        int prc = poll(&pfd, 1, static_cast<int>(ms));
        if (prc < 0 && errno != EINTR)
           {err = "poll failed: " + sysText(errno); return ioError;}
       }
}

/******************************************************************************/
/*                              S t a r t T l s                               */
/******************************************************************************/

bool XrdMonStomp::StartTls(Clock::time_point deadline, std::string& err)
{
   tlsSock.reset(new XrdTlsSocket());
   const char* why = tlsSock->Init(*tlsCtx, fd, XrdTlsSocket::TLS_RNB_WNB,
                                   XrdTlsSocket::TLS_HS_NOBLK, true, false,
                                   "stomp");
   if (why) {err = std::string("cannot start TLS: ") + why; return false;}

   for (;;)
       {std::string text;
        XrdTls::RC rc = tlsSock->Connect(opt.insecure ? nullptr : host.c_str(),
                                         &text);
        if (rc == XrdTls::TLS_AOK) return true;
        if (rc != XrdTls::TLS_WantRead && rc != XrdTls::TLS_WantWrite)
           {err = "TLS handshake with " + host + " failed: "
                + (text.empty() ? XrdTls::RC2Text(rc) : text);
            return false;
           }
        for (;;)
            {if (cancelled.load(std::memory_order_relaxed))
                {err = "cancelled"; return false;}
             const auto now = Clock::now();
             if (now >= deadline)
                {err = "TLS handshake with " + host + " timed out"; return false;}
             struct pollfd pfd;
             pfd.fd      = fd;
             pfd.events  = rc == XrdTls::TLS_WantRead ? POLLIN : POLLOUT;
             pfd.revents = 0;
             if (poll(&pfd, 1, kPollSliceMs) > 0) break;
            }
       }
}

/******************************************************************************/
/*                               C o n n e c t                                */
/******************************************************************************/

bool XrdMonStomp::Connect(std::string& err)
{
   if (fd >= 0) return true;
   if (!ready) {err = "the STOMP client is not initialized"; return false;}
   if (cancelled.load(std::memory_order_relaxed)) {err = "cancelled"; return false;}

// Honor the pause, so that a broker which is down is not tried for each call.
//
   if (Clock::now() < nextTry)
      {err = "the broker " + host + " cannot be reached (waiting to try again)";
       return false;
      }

   char portText[16];
   snprintf(portText, sizeof(portText), "%d", port);
   const std::string where = host + ":" + portText;

   addrinfo hints;
   memset(&hints, 0, sizeof(hints));
   hints.ai_family   = AF_UNSPEC;
   hints.ai_socktype = SOCK_STREAM;
   addrinfo* res = nullptr;
   if (getaddrinfo(host.c_str(), portText, &hints, &res) != 0 || !res)
      {err = "cannot resolve the broker host '" + host + "'"; Drop(); return false;}

   const auto deadline = Clock::now() + std::chrono::seconds(opt.connectSecs);
   int s = -1, lastErr = 0;
   for (addrinfo* ai = res; ai && s < 0; ai = ai->ai_next)
       {int c = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (c < 0) {lastErr = errno; continue;}
        fcntl(c, F_SETFD, FD_CLOEXEC);
        fcntl(c, F_SETFL, fcntl(c, F_GETFL, 0) | O_NONBLOCK);
        int rc = connect(c, ai->ai_addr, ai->ai_addrlen);
        bool ok = (rc == 0);
        if (!ok && errno == EINPROGRESS)
           for (;;)
               {if (cancelled.load(std::memory_order_relaxed)
                ||  Clock::now() >= deadline) {lastErr = ETIMEDOUT; break;}
                struct pollfd pfd;
                pfd.fd = c; pfd.events = POLLOUT; pfd.revents = 0;
                if (poll(&pfd, 1, kPollSliceMs) <= 0) continue;
                int soerr = 0; socklen_t l = sizeof(soerr);
                if (getsockopt(c, SOL_SOCKET, SO_ERROR, &soerr, &l) == 0
                &&  soerr == 0) ok = true;
                   else lastErr = soerr ? soerr : errno;
                break;
               }
           else if (!ok) lastErr = errno;
        if (ok) s = c; else close(c);
       }
   freeaddrinfo(res);

   if (cancelled.load(std::memory_order_relaxed))
      {if (s >= 0) close(s);
       err = "cancelled"; return false;
      }
   if (s < 0)
      {err = "cannot connect to the broker " + where + ": " + sysText(lastErr);
       Drop(); return false;
      }

   int one = 1;
   setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
   setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
   setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
   fd = s;
   parser.Reset();
   errorFrame = false;

   if (tls && !StartTls(deadline, err)) {Drop(); return false;}

// The CONNECT frame. The client speaks 1.2, and accepts a broker which only
// has 1.1: the frames which a producer uses are the same in the two.
//
   XrdMonStompHeaders h;
   h.emplace_back("accept-version", "1.2,1.1");
   h.emplace_back("host", opt.vhost.empty() ? host : opt.vhost);
   if (!opt.login.empty())
      {h.emplace_back("login", opt.login);
       h.emplace_back("passcode", opt.passcode);
      }
   char beat[48];
   snprintf(beat, sizeof(beat), "%d,%d", opt.heartBeatMs, opt.heartBeatMs);
   h.emplace_back("heart-beat", beat);

   std::string out;
   XrdMonStompEncode(out, "CONNECT", h);
   std::size_t off = 0;
   bool sent = false;
   for (;;)
       {IoRc rc = Pump(sent ? nullptr : &out, off, deadline, sent, err);
        sent = true;
        XrdMonStompFrame f;
        std::string perr;
        XrdMonStompParser::Result pr;
        while ((pr = parser.Next(f, perr)) == XrdMonStompParser::Frame
           ||   pr == XrdMonStompParser::HeartBeat)
              {if (pr == XrdMonStompParser::HeartBeat) continue;
               if (f.command == "CONNECTED")
                  {// "heart-beat:<sx>,<sy>": what the broker can send, and
                   // what it wants to get.
                   int sx = 0, sy = 0;
                   if (const std::string* hb = f.Header("heart-beat"))
                      sscanf(hb->c_str(), "%d,%d", &sx, &sy);
                   if (sx < 0) sx = 0;
                   if (sy < 0) sy = 0;
                   sendBeatMs = (opt.heartBeatMs && sy)
                              ? std::max(opt.heartBeatMs, sy) : 0;
                   recvBeatMs = (opt.heartBeatMs && sx)
                              ? std::max(opt.heartBeatMs, sx) : 0;
                   lastRead = lastWrite = Clock::now();
                   return true;
                  }
               if (f.command == "ERROR")
                  {errorFrame = true;
                   err = "the broker " + where + " refused the connection: "
                       + ErrorText(f);
                   Drop(); return false;
                  }
              }
        if (pr == XrdMonStompParser::Error)
           {err = "the broker " + where + " sent " + perr; Drop(); return false;}
        if (rc != ioOk)
           {err = "no CONNECTED frame from the broker " + where + ": " + err;
            if (rc == ioCancelled) {Drop(); nextTry = Clock::time_point{};}
               else Drop();
            return false;
           }
       }
}

/******************************************************************************/
/*                             E r r o r T e x t                              */
/******************************************************************************/

std::string XrdMonStomp::ErrorText(const XrdMonStompFrame& f)
{
   std::string text;
   if (const std::string* m = f.Header("message")) text = *m;
   if (!f.body.empty())
      {if (!text.empty()) text += ": ";
       text.append(f.body, 0, 512);
      }
   for (char& c : text) if (static_cast<unsigned char>(c) < 0x20) c = ' ';
   while (!text.empty() && text.back() == ' ') text.pop_back();
   return text.empty() ? "ERROR frame without a text" : text;
}

/******************************************************************************/
/*                            A p p e n d S e n d                             */
/******************************************************************************/

void XrdMonStomp::AppendSend(std::string& out, const std::string& body,
                             const XrdMonStompHeaders* extra,
                             std::uint64_t id) const
{
   XrdMonStompHeaders h;
   h.reserve(4 + opt.headers.size() + (extra ? extra->size() : 0));
   h.emplace_back("destination", dest);
   if (!opt.contentType.empty()) h.emplace_back("content-type", opt.contentType);
   if (opt.persistent) h.emplace_back("persistent", "true");
   for (const auto& kv : opt.headers) h.push_back(kv);
   if (extra) for (const auto& kv : *extra) h.push_back(kv);
   char rid[32];
   snprintf(rid, sizeof(rid), "m-%llu", static_cast<unsigned long long>(id));
   h.emplace_back("receipt", rid);
   XrdMonStompEncode(out, "SEND", h, body, true);
}

/******************************************************************************/
/*                                W i n d o w                                 */
/******************************************************************************/

// Send bodies[first .. first+count) and wait for their receipts. The receipt
// ids of the window are consecutive, so a receipt gives its message directly.
//
XrdMonStomp::PostResult
XrdMonStomp::Window(const std::vector<std::string>& bodies, std::size_t first,
                    std::size_t count, const XrdMonStompHeaders* extra,
                    std::size_t& confirmed, std::string& err)
{
   confirmed = 0;
   const std::uint64_t base = nextId;
   nextId += count;

   std::string out;
   std::size_t total = 0;
   for (std::size_t i = 0; i < count; i++) total += bodies[first + i].size() + 160;
   out.reserve(total);
   for (std::size_t i = 0; i < count; i++)
       AppendSend(out, bodies[first + i], extra, base + i);

   std::vector<bool> got(count, false);
   std::size_t off = 0;
   auto deadline = Clock::now() + std::chrono::seconds(opt.sendSecs);
   bool written = false;
   long rejected = -1;           // the message of an ERROR frame
   bool unknownError = false;    // an ERROR frame which names no message
   std::string errText;

   for (;;)
       {IoRc rc = Pump(written ? nullptr : &out, off, deadline, written, err);
        if (!written && off == out.size())
           {written  = true;
            deadline = Clock::now() + std::chrono::seconds(opt.receiptSecs);
           }

        XrdMonStompFrame f;
        std::string perr;
        XrdMonStompParser::Result pr;
        while ((pr = parser.Next(f, perr)) == XrdMonStompParser::Frame
           ||   pr == XrdMonStompParser::HeartBeat)
              {if (pr == XrdMonStompParser::HeartBeat) continue;
               const std::string* rid = f.Header("receipt-id");
               long idx = -1;
               if (rid && rid->compare(0, 2, "m-") == 0
               &&  rid->find_first_not_of("0123456789", 2) == std::string::npos
               &&  rid->size() > 2 && rid->size() < 24)
                  {const std::uint64_t id = strtoull(rid->c_str() + 2, nullptr, 10);
                   if (id >= base && id < base + count)
                      idx = static_cast<long>(id - base);
                  }
               if (f.command == "RECEIPT")
                  {if (idx >= 0) got[static_cast<std::size_t>(idx)] = true;}
                  else if (f.command == "ERROR")
                          {errorFrame = true;
                           errText = ErrorText(f);
                           if (idx >= 0) rejected = idx;
                              else if (count == 1) rejected = 0;
                              else unknownError = true;
                          }
              }

        while (confirmed < count && got[confirmed]) confirmed++;

        // After an ERROR frame the broker closes the connection
        // (specification, "ERROR"), so the client closes it too.
        if (rejected >= 0 || unknownError)
           {Drop();
            nextTry = Clock::time_point{};       // the broker is there
            if (rejected >= 0 && static_cast<std::size_t>(rejected) == confirmed)
               {err = "the broker refused the message: " + errText;
                return PostResult::Rejected;
               }
            err = "the broker sent an ERROR frame: " + errText;
            return PostResult::Transient;
           }
        if (pr == XrdMonStompParser::Error)
           {err = "the broker sent " + perr; Drop(); return PostResult::Transient;}
        if (confirmed == count) return PostResult::Ok;
        if (rc != ioOk)
           {if (rc == ioTimeout)
               err = written ? "no receipt from the broker in time"
                             : "the write to the broker timed out";
            Drop();
            if (rc == ioCancelled) nextTry = Clock::time_point{};
            return PostResult::Transient;
           }
       }
}

/******************************************************************************/
/*                        S e n d / S e n d B a t c h                         */
/******************************************************************************/

XrdMonStomp::PostResult XrdMonStomp::Send(const std::string& body,
                                          std::string& err)
{
   return Send(body, XrdMonStompHeaders(), err);
}

XrdMonStomp::PostResult XrdMonStomp::Send(const std::string& body,
                                          const XrdMonStompHeaders& headers,
                                          std::string& err)
{
   errorFrame = false;
   if (!Connect(err)) return PostResult::Transient;
   const std::vector<std::string> one(1, body);
   std::size_t confirmed = 0;
   return Window(one, 0, 1, headers.empty() ? nullptr : &headers, confirmed, err);
}

XrdMonStomp::PostResult
XrdMonStomp::SendBatch(const std::vector<std::string>& bodies,
                       std::size_t& confirmed, std::string& err)
{
   confirmed  = 0;
   errorFrame = false;
   while (confirmed < bodies.size())
         {if (!Connect(err)) return PostResult::Transient;

          // One window: as many messages as the limits permit, at least one.
          std::size_t count = 0, bytes = 0;
          while (confirmed + count < bodies.size() && count < opt.windowFrames
             &&  (count == 0
                  || bytes + bodies[confirmed + count].size() <= opt.windowBytes))
                {bytes += bodies[confirmed + count].size(); count++;}

          std::size_t done = 0;
          PostResult rc = Window(bodies, confirmed, count, nullptr, done, err);
          confirmed += done;
          if (rc != PostResult::Ok) return rc;
         }
   return PostResult::Ok;
}

/******************************************************************************/
/*                                  I d l e                                   */
/******************************************************************************/

bool XrdMonStomp::Idle(std::string& err)
{
   if (fd < 0) return true;

// Read what the broker sent: its heart-beats, or an ERROR frame before it
// closes the connection.
//
   bool got = false, wantWrite = false;
   IoRc rc = ReadSome(got, wantWrite, err);
   const auto now = Clock::now();
   if (got) lastRead = now;

   XrdMonStompFrame f;
   std::string perr;
   XrdMonStompParser::Result pr;
   while ((pr = parser.Next(f, perr)) == XrdMonStompParser::Frame
      ||   pr == XrdMonStompParser::HeartBeat)
         if (pr == XrdMonStompParser::Frame && f.command == "ERROR")
            {errorFrame = true;
             err = "the broker sent an ERROR frame: " + ErrorText(f);
             Drop();
             return false;
            }
   if (pr == XrdMonStompParser::Error)
      {err = "the broker sent " + perr; Drop(); return false;}
   if (rc != ioOk) {Drop(); return false;}

// The specification asks for some margin, because a heart-beat can be late.
// The client sends at 3/4 of its interval, and takes the broker for lost
// after two intervals and one second.
//
   if (recvBeatMs
   &&  now - lastRead > std::chrono::milliseconds(2 * recvBeatMs + 1000))
      {err = "no heart-beat from the broker " + host;
       Drop();
       return false;
      }

   if (sendBeatMs
   &&  now - lastWrite >= std::chrono::milliseconds(sendBeatMs - sendBeatMs / 4))
      {std::string eol("\n");
       std::size_t off = 0;
       rc = Pump(&eol, off, now + std::chrono::seconds(opt.sendSecs), false, err);
       if (rc != ioOk)
          {err = "the heart-beat to the broker failed: " + err;
           Drop();
           if (rc == ioCancelled) nextTry = Clock::time_point{};
           return false;
          }
      }
   return true;
}

/******************************************************************************/
/*                                 C l o s e                                  */
/******************************************************************************/

void XrdMonStomp::Close()
{
   if (fd < 0) return;

// A DISCONNECT with a receipt: the broker confirms that it has all the
// frames before it. The wait is short, because this runs at the shutdown.
//
   if (!cancelled.load(std::memory_order_relaxed))
      {XrdMonStompHeaders h;
       char rid[32];
       snprintf(rid, sizeof(rid), "d-%llu", static_cast<unsigned long long>(nextId++));
       h.emplace_back("receipt", rid);
       std::string out, err;
       XrdMonStompEncode(out, "DISCONNECT", h);
       std::size_t off = 0;
       const auto deadline = Clock::now() + std::chrono::seconds(2);
       bool written = false;
       for (;;)
           {IoRc rc = Pump(written ? nullptr : &out, off, deadline, written, err);
            written = true;
            XrdMonStompFrame f;
            std::string perr;
            XrdMonStompParser::Result pr;
            bool done = false;
            while ((pr = parser.Next(f, perr)) == XrdMonStompParser::Frame
               ||   pr == XrdMonStompParser::HeartBeat)
                  if (pr == XrdMonStompParser::Frame
                  && (f.command == "RECEIPT" || f.command == "ERROR")) done = true;
            if (done || rc != ioOk || pr == XrdMonStompParser::Error) break;
           }
      }

   if (tlsSock) tlsSock->Shutdown(XrdTlsSocket::sdImmed);
   tlsSock.reset();
   close(fd);
   fd = -1;
   parser.Reset();
   sendBeatMs = recvBeatMs = 0;
}
