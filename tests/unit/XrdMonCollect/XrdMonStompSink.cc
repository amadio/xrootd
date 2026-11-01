#include <arpa/inet.h>
#include <netinet/in.h>

#include <cstring>
#include <string>

#include "XrdApps/XrdMonCollect/XrdMonStompSink.hh"

#include <gtest/gtest.h>

// The message of the OSG shoveler for one datagram. The expected texts are the
// ones of the tests of the OSG shoveler (packageudp_test.go).

namespace
{
std::string envelope(int family, const char* ip, unsigned short port,
                     const std::string& data, const std::string& version = "2.4.0")
{
   sockaddr_storage ss;
   memset(&ss, 0, sizeof(ss));
   socklen_t sl;
   if (family == AF_INET)
      {sockaddr_in* a = (sockaddr_in*)&ss;
       a->sin_family = AF_INET; a->sin_port = htons(port);
       inet_pton(AF_INET, ip, &a->sin_addr); sl = sizeof(*a);
      }
   else
      {sockaddr_in6* a = (sockaddr_in6*)&ss;
       a->sin6_family = AF_INET6; a->sin6_port = htons(port);
       inet_pton(AF_INET6, ip, &a->sin6_addr); sl = sizeof(*a);
      }
   return XrdMonShovelerEnvelope((const sockaddr*)&ss, sl, data.data(),
                                 data.size(), version);
}
}

TEST(ShovelerEnvelope, IPv4AsTheOsgShoveler)
{
   EXPECT_EQ(envelope(AF_INET, "172.0.0.9", 12345, "asdf"),
             "{\"remote\":\"172.0.0.9:12345\",\"version\":\"2.4.0\","
             "\"data\":\"YXNkZg==\"}");
}

TEST(ShovelerEnvelope, IPv6HasBrackets)
{
   EXPECT_EQ(envelope(AF_INET6, "2001:db8::1", 12345, "asdf"),
             "{\"remote\":\"[2001:db8::1]:12345\",\"version\":\"2.4.0\","
             "\"data\":\"YXNkZg==\"}");
}

TEST(ShovelerEnvelope, MappedAddressIsInTheIPv4Form)
{
   EXPECT_EQ(envelope(AF_INET6, "::ffff:192.0.2.7", 1094, "a"),
             "{\"remote\":\"192.0.2.7:1094\",\"version\":\"2.4.0\","
             "\"data\":\"YQ==\"}");
}

TEST(ShovelerEnvelope, VersionKeepsTheJsonValid)
{
   EXPECT_EQ(envelope(AF_INET, "192.0.2.7", 1, "ab", "v\"6\\\n"),
             "{\"remote\":\"192.0.2.7:1\",\"version\":\"v6\","
             "\"data\":\"YWI=\"}");
}

// RFC 4648, section 10
TEST(Base64, TestVectors)
{
   const char* const in[]  = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
   const char* const out[] = {"", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=",
                              "Zm9vYmFy"};
   for (int i = 0; i < 7; i++)
       {std::string s;
        XrdMonBase64(s, (const unsigned char*)in[i], strlen(in[i]));
        EXPECT_EQ(s, out[i]);
       }
}

TEST(Base64, AllByteValues)
{
   unsigned char b[3] = {0xff, 0x00, 0x80};
   std::string s;
   XrdMonBase64(s, b, 3);
   EXPECT_EQ(s, "/wCA");
}
