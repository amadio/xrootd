//------------------------------------------------------------------------------
// Unit tests for the STOMP 1.2 producer of the collector: the frame encoder,
// the frame parser, the URL and the options. The tests of the client with a
// broker are integration tests (tests/integration/XrdMonCollect).
//------------------------------------------------------------------------------

#include <cstring>
#include <string>

#include "XrdApps/XrdMonCollect/XrdMonStomp.hh"

#include <gtest/gtest.h>

using Result = XrdMonStompParser::Result;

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
                   const std::string& body = std::string(), bool len = false)
{
   std::string out;
   XrdMonStompEncode(out, command, h, body, len);
   return out;
}

// A string from a literal which has NULL octets.
template <std::size_t N>
std::string bytes(const char (&lit)[N]) {return std::string(lit, N - 1);}
}

/******************************************************************************/
/*                               E n c o d e r                                */
/******************************************************************************/

TEST(StompEncode, FrameHasCommandHeadersEmptyLineBodyAndNull)
{
   EXPECT_EQ(encode("SEND", {{"destination", "/topic/a"}}, "hi"),
             bytes("SEND\ndestination:/topic/a\ncontent-length:2\n\nhi\0"));
}

TEST(StompEncode, FrameWithoutBodyHasNoContentLength)
{
   EXPECT_EQ(encode("DISCONNECT", {{"receipt", "d-1"}}),
             bytes("DISCONNECT\nreceipt:d-1\n\n\0"));
}

TEST(StompEncode, EmptyBodyCanHaveAContentLength)
{
   EXPECT_EQ(encode("SEND", {}, "", true), bytes("SEND\ncontent-length:0\n\n\0"));
}

TEST(StompEncode, HeaderNamesAndValuesAreEscaped)
{
   EXPECT_EQ(encode("SEND", {{"a:b", "c\\d\ne\rf:g"}}),
             bytes("SEND\na\\cb:c\\\\d\\ne\\rf\\cg\n\n\0"));
}

// The specification keeps CONNECT and CONNECTED as in STOMP 1.0
TEST(StompEncode, ConnectFrameIsNotEscaped)
{
   EXPECT_EQ(encode("CONNECT", {{"passcode", "a:b\\c"}}),
             bytes("CONNECT\npasscode:a:b\\c\n\n\0"));
}

TEST(StompEncode, BodyWithNullOctetsAndUtf8HasItsLengthInBytes)
{
   const std::string body = bytes("a\0b\xc3\xa9");      // a NUL b e-acute
   EXPECT_EQ(encode("SEND", {}, body),
             bytes("SEND\ncontent-length:5\n\na\0b\xc3\xa9\0"));
}

/******************************************************************************/
/*                                P a r s e r                                 */
/******************************************************************************/

TEST(StompParser, ReadsAFrameWithHeadersAndBody)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("MESSAGE\nsubscription:0\ncontent-length:3\n\nabc\0");
   p.Feed(in.data(), in.size());

   ASSERT_EQ(p.Next(f, err), Result::Frame) << err;
   EXPECT_EQ(f.command, "MESSAGE");
   ASSERT_NE(f.Header("subscription"), nullptr);
   EXPECT_EQ(header(f, "subscription"), "0");
   EXPECT_EQ(f.body, "abc");
   EXPECT_EQ(p.Next(f, err), Result::NeedMore);
}

TEST(StompParser, FrameSplitOverReadsIsCompleteAtItsLastByte)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("RECEIPT\nreceipt-id:m-7\n\n\0");
   for (std::size_t i = 0; i + 1 < in.size(); i++)
       {p.Feed(in.data() + i, 1);
        ASSERT_EQ(p.Next(f, err), Result::NeedMore) << "after byte " << i;
       }
   p.Feed(in.data() + in.size() - 1, 1);
   ASSERT_EQ(p.Next(f, err), Result::Frame) << err;
   EXPECT_EQ(f.command, "RECEIPT");
   EXPECT_EQ(header(f, "receipt-id"), "m-7");
}

TEST(StompParser, EndOfLineBetweenFramesIsAHeartBeat)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("\n\r\nRECEIPT\nreceipt-id:1\n\n\0\n");
   p.Feed(in.data(), in.size());

   EXPECT_EQ(p.Next(f, err), Result::HeartBeat);
   EXPECT_EQ(p.Next(f, err), Result::HeartBeat);
   EXPECT_EQ(p.Next(f, err), Result::Frame);
   EXPECT_EQ(p.Next(f, err), Result::HeartBeat);
   EXPECT_EQ(p.Next(f, err), Result::NeedMore);
}

TEST(StompParser, CarriageReturnAloneWaitsForItsLineFeed)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   p.Feed("\r", 1);
   EXPECT_EQ(p.Next(f, err), Result::NeedMore);
   p.Feed("\n", 1);
   EXPECT_EQ(p.Next(f, err), Result::HeartBeat);
}

TEST(StompParser, LinesCanEndWithCarriageReturnLineFeed)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("CONNECTED\r\nversion:1.2\r\nheart-beat:0,0\r\n\r\n\0");
   p.Feed(in.data(), in.size());

   ASSERT_EQ(p.Next(f, err), Result::Frame) << err;
   EXPECT_EQ(f.command, "CONNECTED");
   EXPECT_EQ(header(f, "version"), "1.2");
   EXPECT_EQ(header(f, "heart-beat"), "0,0");
   EXPECT_EQ(f.body, "");
}

TEST(StompParser, EscapedHeadersAreDecoded)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("ERROR\nmes\\csage:a\\nb\\rc\\cd\\\\e\n\n\0");
   p.Feed(in.data(), in.size());

   ASSERT_EQ(p.Next(f, err), Result::Frame) << err;
   ASSERT_EQ(f.headers.size(), 1u);
   EXPECT_EQ(f.headers[0].first, "mes:sage");
   EXPECT_EQ(f.headers[0].second, "a\nb\rc:d\\e");
}

TEST(StompParser, EscapeWhichIsNotDefinedIsAnError)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("ERROR\nmessage:a\\tb\n\n\0");
   p.Feed(in.data(), in.size());
   EXPECT_EQ(p.Next(f, err), Result::Error);
   EXPECT_NE(err.find("escape"), std::string::npos) << err;
}

TEST(StompParser, ConnectedFrameIsNotDecoded)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("CONNECTED\nserver:a\\tb:c\n\n\0");
   p.Feed(in.data(), in.size());
   ASSERT_EQ(p.Next(f, err), Result::Frame) << err;
   EXPECT_EQ(header(f, "server"), "a\\tb:c");
}

TEST(StompParser, FirstOfARepeatedHeaderIsItsValue)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("RECEIPT\nreceipt-id:first\nreceipt-id:second\n\n\0");
   p.Feed(in.data(), in.size());
   ASSERT_EQ(p.Next(f, err), Result::Frame) << err;
   EXPECT_EQ(header(f, "receipt-id"), "first");
   EXPECT_EQ(f.Header("no-such-header"), nullptr);
}

TEST(StompParser, BodyWithoutContentLengthEndsAtTheFirstNull)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("ERROR\nmessage:bad\n\nline 1\nline 2\0RECEIPT\n\n\0");
   p.Feed(in.data(), in.size());

   ASSERT_EQ(p.Next(f, err), Result::Frame) << err;
   EXPECT_EQ(f.command, "ERROR");
   EXPECT_EQ(header(f, "message"), "bad");
   EXPECT_EQ(f.body, "line 1\nline 2");
   ASSERT_EQ(p.Next(f, err), Result::Frame) << err;
   EXPECT_EQ(f.command, "RECEIPT");
}

TEST(StompParser, BodyWithContentLengthCanHaveNullOctets)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("MESSAGE\ncontent-length:3\n\na\0b\0");
   p.Feed(in.data(), in.size());
   ASSERT_EQ(p.Next(f, err), Result::Frame) << err;
   EXPECT_EQ(f.body, bytes("a\0b"));
}

TEST(StompParser, BodyLongerThanItsContentLengthIsAnError)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("MESSAGE\ncontent-length:2\n\nabc\0");
   p.Feed(in.data(), in.size());
   EXPECT_EQ(p.Next(f, err), Result::Error);
}

TEST(StompParser, ContentLengthWhichIsNotANumberIsAnError)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("MESSAGE\ncontent-length:-1\n\nabc\0");
   p.Feed(in.data(), in.size());
   EXPECT_EQ(p.Next(f, err), Result::Error);
}

TEST(StompParser, TextWhichIsNotStompIsAnErrorUntilAReset)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string http = "HTTP/1.1 400 Bad Request\r\n\r\n";
   p.Feed(http.data(), http.size());
   EXPECT_EQ(p.Next(f, err), Result::Error);
   EXPECT_FALSE(err.empty());

   const std::string ok = bytes("RECEIPT\n\n\0");
   p.Feed(ok.data(), ok.size());
   EXPECT_EQ(p.Next(f, err), Result::Error);

   p.Reset();
   p.Feed(ok.data(), ok.size());
   EXPECT_EQ(p.Next(f, err), Result::Frame);
}

TEST(StompParser, HeaderWithoutColonIsAnError)
{
   XrdMonStompParser p;
   XrdMonStompFrame f;
   std::string err;
   const std::string in = bytes("RECEIPT\nno colon here\n\n\0");
   p.Feed(in.data(), in.size());
   EXPECT_EQ(p.Next(f, err), Result::Error);
}

TEST(StompParser, FrameAboveTheLimitIsAnError)
{
   XrdMonStompParser p(64);
   XrdMonStompFrame f;
   std::string err;
   const std::string in = "MESSAGE\nheader:" + std::string(100, 'x');
   p.Feed(in.data(), in.size());
   EXPECT_EQ(p.Next(f, err), Result::Error);
   EXPECT_NE(err.find("too large"), std::string::npos) << err;
}

/******************************************************************************/
/*                                   U R L                                    */
/******************************************************************************/

namespace
{
struct Url
{
   bool ok, tls = false;
   std::string host, user, pass, err;
   int port = 0;
   explicit Url(const std::string& u)
           {ok = XrdMonStomp::ParseUrl(u, tls, host, port, user, pass, err);}
};
}

TEST(StompUrl, PlainSchemeHasThePort61613)
{
   Url u("stomp://broker.example.org");
   ASSERT_TRUE(u.ok) << u.err;
   EXPECT_FALSE(u.tls);
   EXPECT_EQ(u.host, "broker.example.org");
   EXPECT_EQ(u.port, 61613);
}

TEST(StompUrl, TlsSchemesHaveThePort61614)
{
   for (const char* scheme : {"stomp+ssl", "stomp+tls", "stomps"})
       {Url u(std::string(scheme) + "://broker.example.org/");
        ASSERT_TRUE(u.ok) << scheme << ": " << u.err;
        EXPECT_TRUE(u.tls) << scheme;
        EXPECT_EQ(u.port, 61614) << scheme;
       }
}

TEST(StompUrl, PortAndLoginAreRead)
{
   Url u("stomp://alice:s3:cret@broker.example.org:61001");
   ASSERT_TRUE(u.ok) << u.err;
   EXPECT_EQ(u.host, "broker.example.org");
   EXPECT_EQ(u.port, 61001);
   EXPECT_EQ(u.user, "alice");
   EXPECT_EQ(u.pass, "s3:cret");
}

TEST(StompUrl, Ipv6AddressHasBrackets)
{
   Url u("stomp://[2001:db8::1]:61613");
   ASSERT_TRUE(u.ok) << u.err;
   EXPECT_EQ(u.host, "2001:db8::1");
   EXPECT_EQ(u.port, 61613);

   Url v("stomp+ssl://[::1]");
   ASSERT_TRUE(v.ok) << v.err;
   EXPECT_EQ(v.host, "::1");
   EXPECT_EQ(v.port, 61614);
}

TEST(StompUrl, UrlsWhichAreNotValidAreRefused)
{
   for (const char* bad : {"broker.example.org:61613", "http://broker", "stomp://",
                           "stomp://broker:", "stomp://broker:0", "stomp://broker:99999",
                           "stomp://broker:61613/topic/a", "stomp://[::1", "stomp://[::1]x"})
       EXPECT_FALSE(Url(bad).ok) << bad;
}

/******************************************************************************/
/*                              O p t i o n s                                 */
/******************************************************************************/

namespace
{
XrdMonStomp::Options options(const std::string& destination)
{
   XrdMonStomp::Options o;
   o.destination = destination;
   return o;
}
}

TEST(StompOptions, InitRefusesAnEmptyDestinationAndAFixedDestinationHeader)
{
   XrdMonStomp c;
   std::string err;
   EXPECT_FALSE(c.Init("stomp://127.0.0.1:1", options(""), err));

   XrdMonStomp::Options o = options("xrootd.test");
   o.headers = {{"destination", "/topic/other"}};
   EXPECT_FALSE(c.Init("stomp://127.0.0.1:1", o, err));
}

TEST(StompOptions, BareDestinationIsATopicOrAQueue)
{
   std::string err;
   XrdMonStomp topic, queue, full;
   XrdMonStomp::Options o = options("a.b");
   ASSERT_TRUE(topic.Init("stomp://127.0.0.1:1", o, err)) << err;
   EXPECT_EQ(topic.Destination(), "/topic/a.b");
   o.queue = true;
   ASSERT_TRUE(queue.Init("stomp://127.0.0.1:1", o, err)) << err;
   EXPECT_EQ(queue.Destination(), "/queue/a.b");
   o.destination = "/exchange/xrd/key";
   ASSERT_TRUE(full.Init("stomp://127.0.0.1:1", o, err)) << err;
   EXPECT_EQ(full.Destination(), "/exchange/xrd/key");
}
