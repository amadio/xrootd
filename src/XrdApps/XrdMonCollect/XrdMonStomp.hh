#ifndef __XRDMONSTOMP_HH__
#define __XRDMONSTOMP_HH__
/******************************************************************************/
/*                                                                            */
/*                      X r d M o n S t o m p . h h                           */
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
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

//-----------------------------------------------------------------------------
//! A STOMP 1.2 producer for message brokers (ActiveMQ, RabbitMQ with its STOMP
//! plugin). It follows https://stomp.github.io/stomp-specification-1.2.html.
//!
//! The file has three parts, from the bottom up:
//!
//! - XrdMonStompEncode() writes one frame. It needs no socket.
//! - XrdMonStompParser reads the frames which a broker sends. It needs no
//!   socket either, so the unit tests feed it bytes.
//! - XrdMonStomp is the client: one connection, one thread.
//-----------------------------------------------------------------------------

//! The headers of a frame, in the order of the frame.
using XrdMonStompHeaders = std::vector<std::pair<std::string, std::string>>;

//! One frame.
struct XrdMonStompFrame
{
std::string        command;
XrdMonStompHeaders headers;
std::string        body;

//! The value of a header, or nullptr. If a frame has a header name more than
//! one time, the first one is the value (specification, "Repeated Header
//! Entries").
const std::string* Header(const std::string& name) const
{
   for (const auto& h : headers) if (h.first == name) return &h.second;
   return nullptr;
}
};

//! Append one frame to out: the command, the headers, an empty line, the body
//! and the NULL octet.
//!
//! The names and the values of the headers are escaped (\r, \n, \c and \\),
//! but not in a CONNECT or a CONNECTED frame: the specification keeps those
//! two as they were in STOMP 1.0. With a body, or with contentLength, the
//! frame gets a content-length header, so the body can have NULL octets. The
//! caller must not give a content-length header.
void XrdMonStompEncode(std::string& out, const std::string& command,
                       const XrdMonStompHeaders& headers,
                       const std::string& body = std::string(),
                       bool contentLength = false);

//-----------------------------------------------------------------------------
//! The reader of the frames of a broker. Give it the bytes as they come, then
//! take frames until it has no complete frame more.
//-----------------------------------------------------------------------------

class XrdMonStompParser
{
public:

enum Result {Frame,      //!< one frame is in the argument
             HeartBeat,  //!< an end of line between two frames
             NeedMore,   //!< no complete frame: feed more bytes
             Error       //!< the bytes are not STOMP; the connection is lost
            };

//! @param maxFrame the largest frame accepted, in bytes. A frame of a broker
//!        to a producer is small (CONNECTED, RECEIPT, ERROR).
explicit XrdMonStompParser(std::size_t limit = 1 << 20)
        : maxFrame(limit) {}

//! Add bytes from the connection.
void Feed(const char* data, std::size_t len) {buf.append(data, len);}

//! Take the next item. After Error, the parser stays in error: call Reset().
Result Next(XrdMonStompFrame& frame, std::string& err);

//! Forget all bytes, for a new connection.
void Reset() {buf.clear(); failed = false;}

//! Bytes which wait for the rest of their frame.
std::size_t Pending() const {return buf.size();}

private:

Result Fail(std::string& err, const char* why);

std::string buf;
std::size_t maxFrame;
bool        failed = false;
};

class XrdTlsContext;
class XrdTlsSocket;

//-----------------------------------------------------------------------------
//! The client. One object is one connection to one destination. Only one
//! thread may use it, except Cancel(), which any thread may call.
//!
//! The connection is made at the first Send() and made again after a failure,
//! with a pause (cooldownSecs) so that a broker which is down is not tried for
//! each message. Each message is sent with a receipt header, and is done only
//! when the broker sends the RECEIPT frame: the delivery is "at least one
//! time". A message which was sent, but whose receipt did not come, can be at
//! the broker; the caller sends it again, so the consumer can get it two times.
//!
//! No call blocks longer than its timeout, and Cancel() ends a call which
//! waits within about 0.1 s.
//-----------------------------------------------------------------------------

class XrdMonStomp
{
public:

//! How a send ended, with the meaning which XrdMonOtlp and XrdMonOpenSearch
//! give to these names. Ok: the broker has the message. Transient: the broker
//! could not be reached, or did not answer in time; keep the message and try
//! again. Rejected: the broker refused this message with an ERROR frame; the
//! same message fails each time, so take it out of the replay path.
enum class PostResult : unsigned char {Ok, Transient, Rejected};

struct Options
{
//! Where the messages go: a full destination ("/topic/a.b", "/queue/a.b",
//! and for RabbitMQ also "/exchange/<name>/<key>", "/amq/queue/<name>"), or a
//! bare name, which becomes "/topic/<name>" (or "/queue/<name>" with queue).
std::string destination;
bool        queue = false;

//! The login and the passcode of the CONNECT frame. Empty: no login, as for
//! a broker which takes the identity from the client certificate.
std::string login;
std::string passcode;

//! The "host" header of the CONNECT frame, which is the virtual host of the
//! broker. Empty: the host name of the URL.
std::string vhost;

//! TLS (only with a TLS scheme in the URL). The CA file or directory to
//! check the certificate of the broker; if both are empty, the usual places
//! of the system are tried. The client certificate and key, if the broker
//! wants one. insecure: do not check the certificate of the broker.
std::string caFile;
std::string caDir;
std::string cert;
std::string key;
bool        insecure = false;

//! The content-type header of each message.
std::string contentType = "application/json";

//! Add "persistent:true" to each message: ActiveMQ and RabbitMQ then keep
//! the message over a restart of the broker.
bool        persistent = false;

//! Headers which each message gets.
XrdMonStompHeaders headers;

//! The heart-beat which the client offers and asks for, in milliseconds
//! (0: none). The broker can choose a longer time. See Idle().
int heartBeatMs = 30000;

int connectSecs  = 5;   //!< the TCP connect, the TLS handshake, CONNECTED
int sendSecs     = 5;   //!< the write of the frames of one call
int receiptSecs  = 10;  //!< the wait for the last RECEIPT of one call
int cooldownSecs = 5;   //!< the pause after a failure before a new connect

//! The most messages which SendBatch() has on the connection without a
//! receipt, and the most bytes. A larger batch goes in parts.
std::size_t windowFrames = 256;
std::size_t windowBytes  = 1 << 20;
};

XrdMonStomp();
~XrdMonStomp();

XrdMonStomp(const XrdMonStomp&)            = delete;
XrdMonStomp& operator=(const XrdMonStomp&) = delete;

//! Set the broker and the options. It makes no connection, but it reads the
//! TLS files, so a wrong path fails here.
//!
//! @param url "stomp://host[:port]" (port 61613) for a plain connection;
//!            "stomp+ssl://host[:port]" (port 61614) for TLS, also written
//!            "stomp+tls://" or "stomps://". An IPv6 address has brackets.
//!            "user:pass@" before the host gives the login, if the options
//!            have none.
//! @return false with err for a URL or an option which is not valid.
bool Init(const std::string& url, const Options& options, std::string& err);

//! Send one message and wait for its receipt.
//! @param headers more headers for this message only.
PostResult Send(const std::string& body, std::string& err);
PostResult Send(const std::string& body, const XrdMonStompHeaders& headers,
                std::string& err);

//! Send several messages on the connection one after the other, and collect
//! the receipts. This is the way to send many messages each second: the wait
//! for the broker is one time for a window, not one time for each message.
//!
//! @param confirmed the number of messages, from the first one, which the
//!        broker has. The caller removes these, also when the result is not
//!        Ok.
//! @return Ok: all are confirmed. Transient: the ones from bodies[confirmed]
//!         on are not confirmed; send them again later. Rejected: the broker
//!         refused bodies[confirmed] with an ERROR frame; drop that one, and
//!         send the ones after it again.
//!
//! An ERROR frame names its message with a receipt-id header. A broker which
//! does not give that header, with more than one message in flight, cannot be
//! understood: the result is then Transient and ErrorFrame() is true. Send
//! the messages one at a time with Send() in that case, which finds the
//! message that the broker refuses.
PostResult SendBatch(const std::vector<std::string>& bodies,
                     std::size_t& confirmed, std::string& err);

//! True if the last call ended because the broker sent an ERROR frame.
bool ErrorFrame() const {return errorFrame;}

//! Keep the connection alive while there is nothing to send: send a
//! heart-beat when one is due, read what the broker sent, and close the
//! connection when the broker is silent for too long. Call it about each
//! second from the thread which sends. It makes no connection.
//! @return false with err if the connection was lost.
bool Idle(std::string& err);

//! The heart-beat which the client sends, and which it expects from the
//! broker, in milliseconds, as agreed at the connect (0: none).
int SendBeatMs() const {return sendBeatMs;}
int RecvBeatMs() const {return recvBeatMs;}

bool Connected() const {return fd >= 0;}

//! The destination header of the messages.
const std::string& Destination() const {return dest;}

//! End a call which waits, from another thread, and make the later calls
//! fail at once. For the shutdown; it cannot be undone.
void Cancel() {cancelled.store(true, std::memory_order_relaxed);}

//! Send DISCONNECT, wait a short time for its receipt, and close.
void Close();

//! The parts of a URL. Public for the tests and for the check of a
//! configuration.
static bool ParseUrl(const std::string& url, bool& tls, std::string& host,
                     int& port, std::string& user, std::string& pass,
                     std::string& err);

private:

using Clock = std::chrono::steady_clock;

enum IoRc {ioOk, ioClosed, ioError, ioTimeout, ioCancelled};

bool   Connect(std::string& err);
bool   StartTls(Clock::time_point deadline, std::string& err);
void   Drop();
IoRc   Pump(std::string* out, std::size_t& outOff, Clock::time_point deadline,
            bool untilData, std::string& err);
IoRc   ReadSome(bool& progress, bool& wantWrite, std::string& err);
IoRc   WriteSome(const std::string& out, std::size_t& off, bool& progress,
                 bool& wantRead, std::string& err);
void   AppendSend(std::string& out, const std::string& body,
                  const XrdMonStompHeaders* extra, std::uint64_t id) const;
PostResult Window(const std::vector<std::string>& bodies, std::size_t first,
                  std::size_t count, const XrdMonStompHeaders* extra,
                  std::size_t& confirmed, std::string& err);
static std::string ErrorText(const XrdMonStompFrame& f);

Options     opt;
std::string host;
std::string dest;
int         port = 0;
bool        tls  = false;
bool        ready = false;      // Init() succeeded

int         fd = -1;
Clock::time_point nextTry{};    // earliest new connect after a failure
Clock::time_point lastWrite{};
Clock::time_point lastRead{};
int         sendBeatMs = 0;
int         recvBeatMs = 0;
std::uint64_t nextId = 1;       // receipt ids
bool        errorFrame = false;

XrdMonStompParser parser;
std::unique_ptr<XrdTlsContext> tlsCtx;
std::unique_ptr<XrdTlsSocket>  tlsSock;

std::atomic<bool> cancelled{false};
};
#endif
