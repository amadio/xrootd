//------------------------------------------------------------------------------
// Integration tests for the STOMP 1.2 producer of the collector: the client
// against a broker on a socket of the loopback interface. The broker is a
// thread of the test which runs a script for each connection.
//------------------------------------------------------------------------------

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "XrdApps/XrdMonCollect/XrdMonStomp.hh"

#include <gtest/gtest.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

using Result = XrdMonStompParser::Result;
using Post   = XrdMonStomp::PostResult;

namespace
{
// The value of a header, or "(none)". A test which dereferences the pointer
// of XrdMonStompFrame::Header() gets a warning of GCC 15 in a release build
// (-Wnull-dereference), also after an ASSERT_NE on the pointer.
std::string header(const XrdMonStompFrame& f, const std::string& name)
{
   const std::string* v = f.Header(name);
   return v ? *v : std::string("(none)");
}

std::string encode(const std::string& command, const XrdMonStompHeaders& h,
                   const std::string& body = std::string())
{
   std::string out;
   XrdMonStompEncode(out, command, h, body);
   return out;
}

// A string from a literal which has NULL octets.
template <std::size_t N>
std::string bytes(const char (&lit)[N]) {return std::string(lit, N - 1);}
}

/******************************************************************************/
/*                   A   b r o k e r   w i t h   a   s c r i p t              */
/******************************************************************************/

namespace
{
// One connection of the broker of a test.
class Peer
{
public:
   explicit Peer(int fd) : fd(fd) {}

   // Read the next frame; false at the end of the connection or after 5 s.
   bool Read(XrdMonStompFrame& f)
   {
      std::string err;
      for (;;)
          {Result r = parser.Next(f, err);
           if (r == Result::Frame) return true;
           if (r == Result::HeartBeat) {beats++; continue;}
           if (r == Result::Error) return false;
           char buf[4096];
           ssize_t n = recv(fd, buf, sizeof(buf), 0);
           if (n <= 0) return false;
           parser.Feed(buf, static_cast<std::size_t>(n));
          }
   }

   void Write(const std::string& data)
   {
      std::size_t off = 0;
      while (off < data.size())
            {ssize_t n = send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
             if (n <= 0) return;
             off += static_cast<std::size_t>(n);
            }
   }

   void Send(const std::string& command, const XrdMonStompHeaders& h,
             const std::string& body = std::string())
   {
      Write(encode(command, h, body));
   }

   // The usual start: read CONNECT, send CONNECTED.
   bool Accept(XrdMonStompFrame& connect, const char* beat = "0,0")
   {
      if (!Read(connect) || connect.command != "CONNECT") return false;
      Send("CONNECTED", {{"version", "1.2"}, {"heart-beat", beat}});
      return true;
   }

   void Receipt(const XrdMonStompFrame& f)
   {
      if (const std::string* id = f.Header("receipt"))
         Send("RECEIPT", {{"receipt-id", *id}});
   }

   int fd;
   int beats = 0;
   XrdMonStompParser parser;
};

// A broker on a port of the loopback address. The script runs in a thread of
// the broker, one time for each connection, with the number of the connection.
class Broker
{
public:
   using Script = std::function<void(Peer&, int)>;

   explicit Broker(Script s) : script(std::move(s))
   {
      lfd = socket(AF_INET, SOCK_STREAM, 0);
      int one = 1;
      setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
      sockaddr_in a;
      memset(&a, 0, sizeof(a));
      a.sin_family      = AF_INET;
      a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      a.sin_port        = 0;
      EXPECT_EQ(bind(lfd, reinterpret_cast<sockaddr*>(&a), sizeof(a)), 0);
      EXPECT_EQ(listen(lfd, 8), 0);
      socklen_t l = sizeof(a);
      getsockname(lfd, reinterpret_cast<sockaddr*>(&a), &l);
      port = ntohs(a.sin_port);
      th = std::thread([this]{Run();});
   }

   ~Broker()
   {
      stop = true;
      th.join();
      close(lfd);
   }

   std::string Url() const {return "stomp://127.0.0.1:" + std::to_string(port);}

   int Connections() const {return connections.load();}

   int port = 0;

private:
   void Run()
   {
      // The broker waits for a connection 100 ms at a time, to look at the
      // stop flag. A timeout of the socket (SO_RCVTIMEO) does not end an
      // accept() on macOS, thus poll() waits.
      while (!stop)
            {pollfd pfd = {lfd, POLLIN, 0};
             if (poll(&pfd, 1, 100) <= 0) continue;
             int c = accept(lfd, nullptr, nullptr);
             if (c < 0) continue;
             struct timeval tv = {5, 0};
             setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
             int one = 1;
             setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
             Peer peer(c);
             script(peer, connections++);
             close(c);
            }
   }

   Script            script;
   int               lfd = -1;
   std::atomic<bool> stop{false};
   std::atomic<int>  connections{0};
   std::thread       th;
};

// Options with short times for the tests.
XrdMonStomp::Options options(const std::string& destination = "xrootd.test")
{
   XrdMonStomp::Options o;
   o.destination  = destination;
   o.heartBeatMs  = 0;
   o.connectSecs  = 2;
   o.sendSecs     = 2;
   o.receiptSecs  = 1;
   o.cooldownSecs = 0;
   return o;
}

// Results of the script, read by the test after the client is done.
struct Seen
{
   std::mutex                    mtx;
   std::vector<XrdMonStompFrame> frames;
   void Add(const XrdMonStompFrame& f)
        {std::lock_guard<std::mutex> lock(mtx); frames.push_back(f);}
   XrdMonStompFrame At(std::size_t i)
        {std::lock_guard<std::mutex> lock(mtx);
         return i < frames.size() ? frames[i] : XrdMonStompFrame();}
   std::size_t Size()
        {std::lock_guard<std::mutex> lock(mtx); return frames.size();}
};
}

/******************************************************************************/
/*                                C l i e n t                                 */
/******************************************************************************/

TEST(StompClient, SendConnectsAndWaitsForTheReceipt)
{
   Seen seen;
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f)) return;
           seen.Add(f);
           while (p.Read(f)) {seen.Add(f); p.Receipt(f);}
          });

   XrdMonStomp c;
   std::string err;
   XrdMonStomp::Options o = options();
   o.login = "collector"; o.passcode = "secret"; o.vhost = "/monit";
   o.persistent = true;
   o.headers = {{"producer", "xrdmoncollect"}};
   ASSERT_TRUE(c.Init(broker.Url(), o, err)) << err;
   EXPECT_FALSE(c.Connected());

   const std::string body = bytes("{\"a\":1,\"b\":\"x\0y\"}");
   ASSERT_EQ(c.Send(body, {{"vo", "cms"}}, err), Post::Ok) << err;
   EXPECT_TRUE(c.Connected());
   ASSERT_EQ(c.Send("second", err), Post::Ok) << err;
   c.Close();
   EXPECT_FALSE(c.Connected());

   const XrdMonStompFrame connect = seen.At(0);
   EXPECT_EQ(connect.command, "CONNECT");
   EXPECT_EQ(header(connect, "accept-version"), "1.2,1.1");
   EXPECT_EQ(header(connect, "host"), "/monit");
   EXPECT_EQ(header(connect, "login"), "collector");
   EXPECT_EQ(header(connect, "passcode"), "secret");
   EXPECT_EQ(header(connect, "heart-beat"), "0,0");

   const XrdMonStompFrame send = seen.At(1);
   EXPECT_EQ(send.command, "SEND");
   EXPECT_EQ(header(send, "destination"), "/topic/xrootd.test");
   EXPECT_EQ(header(send, "content-type"), "application/json");
   EXPECT_EQ(header(send, "content-length"), std::to_string(body.size()));
   EXPECT_EQ(header(send, "persistent"), "true");
   EXPECT_EQ(header(send, "producer"), "xrdmoncollect");
   EXPECT_EQ(header(send, "vo"), "cms");
   ASSERT_NE(send.Header("receipt"), nullptr);
   EXPECT_EQ(send.body, body);

   EXPECT_EQ(seen.At(2).body, "second");
   EXPECT_EQ(seen.At(2).Header("vo"), nullptr);
   EXPECT_NE(header(seen.At(2), "receipt"), header(send, "receipt"));

   // Close() sends DISCONNECT with a receipt, on the same connection
   EXPECT_EQ(seen.At(3).command, "DISCONNECT");
   EXPECT_NE(seen.At(3).Header("receipt"), nullptr);
   EXPECT_EQ(broker.Connections(), 1);
}

TEST(StompClient, WithoutALoginTheConnectFrameHasNone)
{
   Seen seen;
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f)) return;
           seen.Add(f);
           while (p.Read(f)) p.Receipt(f);
          });

   XrdMonStomp c;
   std::string err;
   ASSERT_TRUE(c.Init(broker.Url(), options(), err)) << err;
   ASSERT_EQ(c.Send("x", err), Post::Ok) << err;

   EXPECT_EQ(seen.At(0).Header("login"), nullptr);
   EXPECT_EQ(seen.At(0).Header("passcode"), nullptr);
   EXPECT_EQ(header(seen.At(0), "host"), "127.0.0.1");
}

TEST(StompClient, NoReceiptInTimeIsTransientAndClosesTheConnection)
{
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f)) return;
           while (p.Read(f)) {}                      // reads, never answers
          });

   XrdMonStomp c;
   std::string err;
   ASSERT_TRUE(c.Init(broker.Url(), options(), err)) << err;

   const auto t0 = std::chrono::steady_clock::now();
   EXPECT_EQ(c.Send("x", err), Post::Transient);
   const auto dt = std::chrono::steady_clock::now() - t0;
   EXPECT_NE(err.find("receipt"), std::string::npos) << err;
   EXPECT_GE(dt, std::chrono::milliseconds(900));
   EXPECT_LT(dt, std::chrono::seconds(4));
   EXPECT_FALSE(c.Connected());
   EXPECT_FALSE(c.ErrorFrame());
}

TEST(StompClient, ErrorFrameForTheMessageIsRejected)
{
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f)) return;
           if (!p.Read(f)) return;
           p.Send("ERROR", {{"receipt-id", header(f, "receipt")},
                            {"message", "access refused"}},
                  "user 'guest' cannot write to the destination");
          });

   XrdMonStomp c;
   std::string err;
   ASSERT_TRUE(c.Init(broker.Url(), options(), err)) << err;
   EXPECT_EQ(c.Send("x", err), Post::Rejected);
   EXPECT_NE(err.find("access refused"), std::string::npos) << err;
   EXPECT_NE(err.find("cannot write"), std::string::npos) << err;
   EXPECT_TRUE(c.ErrorFrame());
   EXPECT_FALSE(c.Connected());
}

// A broker which does not name the message in its ERROR frame
TEST(StompClient, ErrorFrameWithoutAReceiptIdRejectsASingleMessage)
{
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f)) return;
           if (!p.Read(f)) return;
           p.Send("ERROR", {{"message", "not_found"}});
          });

   XrdMonStomp c;
   std::string err;
   ASSERT_TRUE(c.Init(broker.Url(), options(), err)) << err;
   EXPECT_EQ(c.Send("x", err), Post::Rejected);
   EXPECT_NE(err.find("not_found"), std::string::npos) << err;
}

TEST(StompClient, ErrorFrameAtTheConnectIsTransient)
{
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Read(f)) return;
           p.Send("ERROR", {{"message", "Bad CONNECT"}}, "Access refused for user 'x'");
          });

   XrdMonStomp c;
   std::string err;
   XrdMonStomp::Options o = options();
   o.cooldownSecs = 60;
   ASSERT_TRUE(c.Init(broker.Url(), o, err)) << err;
   EXPECT_EQ(c.Send("x", err), Post::Transient);
   EXPECT_NE(err.find("Bad CONNECT"), std::string::npos) << err;
   EXPECT_TRUE(c.ErrorFrame());

   // The pause is in effect: no second connection is made
   EXPECT_EQ(c.Send("x", err), Post::Transient);
   EXPECT_NE(err.find("waiting"), std::string::npos) << err;
   EXPECT_EQ(broker.Connections(), 1);
}

TEST(StompClient, BrokerWhichClosesIsTransientAndTheNextSendConnectsAgain)
{
   Seen seen;
   Broker broker([&](Peer& p, int n)
          {XrdMonStompFrame f;
           if (!p.Accept(f)) return;
           if (n == 0) {p.Read(f); return;}          // close after the SEND
           while (p.Read(f)) {seen.Add(f); p.Receipt(f);}
          });

   XrdMonStomp c;
   std::string err;
   ASSERT_TRUE(c.Init(broker.Url(), options(), err)) << err;
   EXPECT_EQ(c.Send("lost", err), Post::Transient);
   EXPECT_FALSE(c.Connected());

   ASSERT_EQ(c.Send("again", err), Post::Ok) << err;
   EXPECT_EQ(seen.At(0).body, "again");
   EXPECT_EQ(broker.Connections(), 2);
}

TEST(StompClient, NoBrokerIsTransientAndThePauseHoldsTheNextConnect)
{
   int port;
   {Broker gone([](Peer&, int){}); port = gone.port;}   // a port with no server

   XrdMonStomp c;
   std::string err;
   XrdMonStomp::Options o = options();
   o.cooldownSecs = 60;
   ASSERT_TRUE(c.Init("stomp://127.0.0.1:" + std::to_string(port), o, err)) << err;
   EXPECT_EQ(c.Send("x", err), Post::Transient);
   EXPECT_NE(err.find("cannot connect"), std::string::npos) << err;
   EXPECT_EQ(c.Send("x", err), Post::Transient);
   EXPECT_NE(err.find("waiting"), std::string::npos) << err;
}

TEST(StompClient, BatchIsOneWriteAndAllReceipts)
{
   Seen seen;
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f)) return;
           while (p.Read(f)) {seen.Add(f); p.Receipt(f);}
          });

   XrdMonStomp c;
   std::string err;
   XrdMonStomp::Options o = options();
   o.windowFrames = 100;
   ASSERT_TRUE(c.Init(broker.Url(), o, err)) << err;

   std::vector<std::string> bodies;
   for (int i = 0; i < 1000; i++)
       bodies.push_back("{\"n\":" + std::to_string(i) + ",\"pad\":\""
                        + std::string(200, 'x') + "\"}");
   std::size_t confirmed = 0;
   ASSERT_EQ(c.SendBatch(bodies, confirmed, err), Post::Ok) << err;
   EXPECT_EQ(confirmed, bodies.size());
   c.Close();

   ASSERT_EQ(seen.Size(), bodies.size() + 1);       // and the DISCONNECT
   EXPECT_EQ(seen.At(0).body, bodies[0]);
   EXPECT_EQ(seen.At(999).body, bodies[999]);
   EXPECT_EQ(broker.Connections(), 1);
}

TEST(StompClient, BatchWithSomeReceiptsGivesTheNumberConfirmed)
{
   Seen seen;
   Broker broker([&](Peer& p, int n)
          {XrdMonStompFrame f;
           if (!p.Accept(f)) return;
           int got = 0;
           while (p.Read(f))
                 {if (n == 0 && got == 2) return;    // close: 3 messages lost
                  seen.Add(f); p.Receipt(f); got++;
                 }
          });

   XrdMonStomp c;
   std::string err;
   ASSERT_TRUE(c.Init(broker.Url(), options(), err)) << err;

   std::vector<std::string> bodies = {"m0", "m1", "m2", "m3", "m4"};
   std::size_t confirmed = 99;
   EXPECT_EQ(c.SendBatch(bodies, confirmed, err), Post::Transient);
   EXPECT_EQ(confirmed, 2u);

   // The caller removes the confirmed ones and sends the rest again
   bodies.erase(bodies.begin(), bodies.begin() + confirmed);
   ASSERT_EQ(c.SendBatch(bodies, confirmed, err), Post::Ok) << err;
   EXPECT_EQ(confirmed, 3u);
   ASSERT_EQ(seen.Size(), 5u);
   for (std::size_t i = 0; i < 5; i++)
       EXPECT_EQ(seen.At(i).body, "m" + std::to_string(i));
}

TEST(StompClient, BatchWithARefusedMessageStopsAtThatMessage)
{
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f)) return;
           while (p.Read(f))
                 {if (f.body == "bad")
                     {p.Send("ERROR", {{"receipt-id", header(f, "receipt")},
                                       {"message", "refused"}});
                      return;
                     }
                  p.Receipt(f);
                 }
          });

   XrdMonStomp c;
   std::string err;
   ASSERT_TRUE(c.Init(broker.Url(), options(), err)) << err;

   std::vector<std::string> bodies = {"m0", "m1", "bad", "m3"};
   std::size_t confirmed = 0;
   EXPECT_EQ(c.SendBatch(bodies, confirmed, err), Post::Rejected);
   EXPECT_EQ(confirmed, 2u);                        // bodies[2] is the refused one
   EXPECT_NE(err.find("refused"), std::string::npos) << err;

   bodies.erase(bodies.begin(), bodies.begin() + confirmed + 1);
   ASSERT_EQ(c.SendBatch(bodies, confirmed, err), Post::Ok) << err;
   EXPECT_EQ(confirmed, 1u);
}

// With several messages in flight, an ERROR frame without a receipt-id does
// not tell which message the broker refused.
TEST(StompClient, BatchErrorWithoutAReceiptIdIsTransientWithTheErrorFlag)
{
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f)) return;
           if (!p.Read(f)) return;
           p.Receipt(f);
           if (!p.Read(f)) return;
           p.Send("ERROR", {{"message", "who knows"}});
          });

   XrdMonStomp c;
   std::string err;
   ASSERT_TRUE(c.Init(broker.Url(), options(), err)) << err;

   const std::vector<std::string> bodies = {"m0", "m1", "m2"};
   std::size_t confirmed = 0;
   EXPECT_EQ(c.SendBatch(bodies, confirmed, err), Post::Transient);
   EXPECT_EQ(confirmed, 1u);
   EXPECT_TRUE(c.ErrorFrame());
}

TEST(StompClient, HeartBeatIsTheLargerOfTheTwoOffers)
{
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f, "500,300")) return;     // can send 500, wants 300
           while (p.Read(f)) p.Receipt(f);
          });

   XrdMonStomp c;
   std::string err;
   XrdMonStomp::Options o = options();
   o.heartBeatMs = 400;
   ASSERT_TRUE(c.Init(broker.Url(), o, err)) << err;
   ASSERT_EQ(c.Send("x", err), Post::Ok) << err;
   EXPECT_EQ(c.SendBeatMs(), 400);                  // max(400, 300)
   EXPECT_EQ(c.RecvBeatMs(), 500);                  // max(500, 400)
}

TEST(StompClient, IdleSendsAHeartBeatWhenOneIsDue)
{
   std::atomic<int> beats{0};
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f, "0,100")) return;       // sends none, wants 100
           while (p.Read(f)) {beats = p.beats; p.Receipt(f);}
           beats = p.beats;
          });

   XrdMonStomp c;
   std::string err;
   XrdMonStomp::Options o = options();
   o.heartBeatMs = 100;
   ASSERT_TRUE(c.Init(broker.Url(), o, err)) << err;
   ASSERT_EQ(c.Send("first", err), Post::Ok) << err;
   EXPECT_EQ(c.SendBeatMs(), 100);
   EXPECT_EQ(c.RecvBeatMs(), 0);

   EXPECT_TRUE(c.Idle(err)) << err;                 // not due yet: nothing sent
   for (int i = 0; i < 4; i++)
       {std::this_thread::sleep_for(std::chrono::milliseconds(110));
        EXPECT_TRUE(c.Idle(err)) << err;
       }
   ASSERT_EQ(c.Send("last", err), Post::Ok) << err;
   c.Close();
   EXPECT_GE(beats.load(), 3);
   EXPECT_LE(beats.load(), 5);
}

TEST(StompClient, IdleClosesTheConnectionOfASilentBroker)
{
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f, "100,0")) return;       // promises a beat, sends none
           while (p.Read(f)) p.Receipt(f);
          });

   XrdMonStomp c;
   std::string err;
   XrdMonStomp::Options o = options();
   o.heartBeatMs = 100;
   ASSERT_TRUE(c.Init(broker.Url(), o, err)) << err;
   ASSERT_EQ(c.Send("x", err), Post::Ok) << err;
   EXPECT_EQ(c.RecvBeatMs(), 100);

   EXPECT_TRUE(c.Idle(err)) << err;
   std::this_thread::sleep_for(std::chrono::milliseconds(1300));
   EXPECT_FALSE(c.Idle(err));
   EXPECT_NE(err.find("heart-beat"), std::string::npos) << err;
   EXPECT_FALSE(c.Connected());
}

TEST(StompClient, IdleSeesThatTheBrokerClosed)
{
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f)) return;
           if (p.Read(f)) p.Receipt(f);              // one message, then close
          });

   XrdMonStomp c;
   std::string err;
   ASSERT_TRUE(c.Init(broker.Url(), options(), err)) << err;
   ASSERT_EQ(c.Send("x", err), Post::Ok) << err;

   bool lost = false;
   for (int i = 0; i < 50 && !lost; i++)
       {std::this_thread::sleep_for(std::chrono::milliseconds(20));
        lost = !c.Idle(err);
       }
   EXPECT_TRUE(lost);
   EXPECT_FALSE(c.Connected());
}

TEST(StompClient, CancelFromAnotherThreadEndsAWait)
{
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           p.Read(f);                                // CONNECT, no answer
           p.Read(f);                                // until the client closes
          });

   XrdMonStomp c;
   std::string err;
   XrdMonStomp::Options o = options();
   o.connectSecs = 30;
   ASSERT_TRUE(c.Init(broker.Url(), o, err)) << err;

   std::thread canceller([&]
        {std::this_thread::sleep_for(std::chrono::milliseconds(200));
         c.Cancel();
        });
   const auto t0 = std::chrono::steady_clock::now();
   EXPECT_EQ(c.Send("x", err), Post::Transient);
   const auto dt = std::chrono::steady_clock::now() - t0;
   canceller.join();

   EXPECT_GE(dt, std::chrono::milliseconds(150));
   EXPECT_LT(dt, std::chrono::seconds(3));
   EXPECT_NE(err.find("cancelled"), std::string::npos) << err;

   // A cancelled client makes no more connections
   EXPECT_EQ(c.Send("x", err), Post::Transient);
   EXPECT_EQ(broker.Connections(), 1);
}

TEST(StompClient, AnswerWhichIsNotStompIsTransient)
{
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           p.Read(f);
           p.Write("HTTP/1.1 400 Bad Request\r\n\r\n");
          });

   XrdMonStomp c;
   std::string err;
   ASSERT_TRUE(c.Init(broker.Url(), options(), err)) << err;
   EXPECT_EQ(c.Send("x", err), Post::Transient);
   EXPECT_NE(err.find("not a STOMP frame"), std::string::npos) << err;
}

TEST(StompClient, TextContentTypeAsTheOsgShovelerSendsIt)
{
   Seen seen;
   Broker broker([&](Peer& p, int)
          {XrdMonStompFrame f;
           if (!p.Accept(f)) return;
           while (p.Read(f)) {seen.Add(f); p.Receipt(f);}
          });

   XrdMonStomp c;
   std::string err;
   XrdMonStomp::Options o = options("/topic/xrootd.shoveler");
   o.contentType = "text/plain";
   ASSERT_TRUE(c.Init(broker.Url(), o, err)) << err;
   ASSERT_EQ(c.Send("{\"remote\":\"192.0.2.7:1094\",\"version\":\"x\",\"data\":\"YQ==\"}", err),
             Post::Ok) << err;

   EXPECT_EQ(header(seen.At(0), "destination"), "/topic/xrootd.shoveler");
   EXPECT_EQ(header(seen.At(0), "content-type"), "text/plain");
   EXPECT_EQ(seen.At(0).Header("persistent"), nullptr);
}
