//------------------------------------------------------------------------------
// Unit tests for the record formats of other tools (XrdMonCompat). Each
// document comes from the decoder, from records which have the on-the-wire
// layout of src/XrdXrootd/XrdXrootdMonData.hh, as a server makes them.
//------------------------------------------------------------------------------

#include <ctime>
#include <regex>
#include <string>
#include <vector>

#include "XrdApps/XrdMonCollect/XrdMonCompat.hh"
#include "XrdApps/XrdMonCollect/XrdMonDecode.hh"
#include "XrdOuc/XrdOucJson.hh"

#include <gtest/gtest.h>

#include "XrdMonRecords.hh"

using json = nlohmann::json;
using namespace XrdMonTest;

namespace
{
const int32_t kStod   = 1700000000;
const int32_t kOpenT  = 1700000000;
const int32_t kCloseT = 1700000082;

// The address from which the test server sends its records
const std::string kSrc = "192.0.2.10:40123";

// The name of the client in each map record of its session
const std::string kWho = "xroot/alice.1:2@wn.example.org";

// The counts of a close record with the hasOPS flag
struct Ops
{
   uint64_t read = 0, readv = 0, write = 0;         // bytes
   uint32_t nRead = 0, nReadv = 0, nWrite = 0;      // operations
   uint16_t rsMin = 0, rsMax = 0;                   // segments of a readv
   uint64_t rsegs = 0;
   uint32_t rdMin = 0, rdMax = 0, rvMin = 0, rvMax = 0, wrMin = 0, wrMax = 0;
};

// A decoder with its documents, and the records of one test server
struct Server
{
   std::vector<json> docs;
   XrdMonDecode dec{[this](const std::string& d){ docs.push_back(json::parse(d)); },
                    nullptr, false, false, true /*g-stream*/};

   Server() {dec.SetResolveHosts(false);}

   void send(const std::vector<unsigned char>& pkt)
        {dec.Process(kSrc, (const char*)pkt.data(), pkt.size());}

   // A map record ('=', 'u', 'i', 'T' or 'U'): the dictid, then the text
   void map(char code, uint32_t dictid, const std::string& text)
        {W body; body.u32(dictid); body.raw(text);
         send(packet(code, kStod, body.b));
        }

   // The identification of the server
   void ident()
        {map('=', 0, "=/xrootd.1:2@srv.example.org\n"
                     "&site=T2_EXAMPLE&port=1094&inst=anon&pgm=xrootd&ver=v6.3.0");
        }

   // One f-stream packet with one record, at the time `when`
   void fstream(int32_t when, const std::vector<unsigned char>& record)
        {auto payload = todRec(when, 42);
         payload.insert(payload.end(), record.begin(), record.end());
         send(packet('f', kStod, payload));
        }

   void open(uint32_t fileID, uint32_t user, const std::string& lfn,
             bool rw = false, uint64_t size = 123456)
        {W b; b.u32(fileID); b.u64(size); b.u32(user); b.raw(lfn); b.u8(0);
         fstream(kOpenT, rec(1 /*isOpen*/, rw ? 0x03 : 0x01, b.b));
        }

   void close(uint32_t fileID, const Ops& o)
        {W b;
         b.u32(fileID); b.u64(o.read); b.u64(o.readv); b.u64(o.write);
         b.u32(o.nRead); b.u32(o.nReadv); b.u32(o.nWrite);
         b.u16(o.rsMin); b.u16(o.rsMax); b.u64(o.rsegs);
         b.u32(o.rdMin); b.u32(o.rdMax); b.u32(o.rvMin); b.u32(o.rvMax);
         b.u32(o.wrMin); b.u32(o.wrMax);
         fstream(kCloseT, rec(0 /*isClose*/, 0x02 /*hasOPS*/, b.b));
        }

   // A g-stream packet of the TPC provider with one record
   void tpc(const std::string& record)
        {W p;
         p.u32(1700000000); p.u32(1700000060);
         p.u64(((uint64_t)(unsigned char)'P' << 56) | 7);
         p.raw(record);
         send(packet('g', kStod, p.b));
        }

   // The last document of an event, which is not a span
   json doc(const std::string& event) const
        {for (auto it = docs.rbegin(); it != docs.rend(); ++it)
             if (!it->contains("kind")
             &&  it->value("eventName", std::string()) == event) return *it;
         return json();
        }
};

// A login with GSI, as a server with "xrootd.monitor ... auth" reports it
const std::string kGsiLogin = kWho + "\n"
   "&p=gsi&n=/DC=org/CN=Alice::/DC=org/CN=Alice/CN=proxy&h=wn.example.org"
   "&o=cms cms&r=NULL NULL&g=/cms /cms/uscms&m=&R=v5.6.1&x=cmsRun"
   "&y=123_https://glidein.example.org/1/wf:name_0&I=6";

const Ops kRead = {10485760, 2000, 0,  320, 4, 0,  2, 4, 10,
                   4096, 1048576, 100, 900, 0, 0};

// The document of a read: an identified server, a GSI login, an open and a
// close with the operation counts
json readDoc(Server& s)
{
   s.ident();
   s.map('u', 7, kGsiLogin);
   s.open(100, 7, "/store/data/Run2026/file.root");
   s.close(100, kRead);
   return s.doc("xrootd.read");
}

// The TPC record of a server (json_fmt in XrdXrootdTpcMon.cc)
std::string tpcRecord(const std::string& src, const std::string& dst,
                      const std::string& type, int rc, uint64_t size,
                      const std::string& beg, const std::string& end)
{
   const std::string proto = src.substr(0, src.find(':'));
   return "{\"TPC\":\"" + proto + "\",\"Client\":\"user.1:2@host\","
          "\"Xeq\":{\"Beg\":\"" + beg + "\",\"End\":\"" + end + "\","
          "\"RC\":" + std::to_string(rc) + ",\"Strm\":4,\"Type\":\"" + type
        + "\",\"IPv\":6},\"Src\":\"" + src + "\",\"Dst\":\"" + dst + "\","
          "\"Size\":" + std::to_string(size) + "}";
}

// 2026-11-11T14:13:18Z in milliseconds
const long long kTpcBegMs = 1794406398000LL;
}

//------------------------------------------------------------------------------
// Format names
//------------------------------------------------------------------------------

TEST(Compat, FormatNames)
{
  XrdMonFormat f = XrdMonFormat::Otel;
  EXPECT_TRUE(XrdMonFormatOf("osg", f));     EXPECT_EQ(f, XrdMonFormat::Osg);
  EXPECT_TRUE(XrdMonFormatOf("wlcg", f));    EXPECT_EQ(f, XrdMonFormat::Wlcg);
  EXPECT_TRUE(XrdMonFormatOf("fts-tpc", f)); EXPECT_EQ(f, XrdMonFormat::FtsTpc);
  EXPECT_TRUE(XrdMonFormatOf("otel", f));    EXPECT_EQ(f, XrdMonFormat::Otel);

  f = XrdMonFormat::Osg;
  EXPECT_FALSE(XrdMonFormatOf("OSG", f));
  EXPECT_FALSE(XrdMonFormatOf("", f));
  EXPECT_EQ(f, XrdMonFormat::Osg);

  for (auto each : {XrdMonFormat::Otel, XrdMonFormat::Osg, XrdMonFormat::Wlcg,
                    XrdMonFormat::FtsTpc})
      {XrdMonFormat back = XrdMonFormat::Otel;
       EXPECT_TRUE(XrdMonFormatOf(XrdMonFormatName(each), back));
       EXPECT_EQ(back, each);
      }
}

//------------------------------------------------------------------------------
// The record of the OSG collector
//------------------------------------------------------------------------------

TEST(CompatOsg, ReadWithOperationCounts)
{
  Server s;
  json doc = readDoc(s);
  ASSERT_FALSE(doc.is_null());

  json r;
  ASSERT_TRUE(XrdMonOsgFileRecord(doc, r));

  // times, in whole seconds
  EXPECT_TRUE(r["start_time"].is_number_integer());
  EXPECT_EQ(r["start_time"], kOpenT);
  EXPECT_EQ(r["end_time"], kCloseT);
  EXPECT_EQ(r["operation_time"], 82);
  EXPECT_TRUE(std::regex_match(r["@timestamp"].get<std::string>(),
              std::regex("[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z")));
  EXPECT_EQ(r["HasFileCloseMsg"], 1);

  // the server
  EXPECT_EQ(r["serverID"], "1700000000#192.0.2.10:1094");
  EXPECT_EQ(r["server_hostname"], "srv.example.org");
  EXPECT_EQ(r["server_ip"], "192.0.2.10");
  EXPECT_EQ(r["server"], "192.0.2.10");
  EXPECT_EQ(r["site"], "T2_EXAMPLE");

  // the user
  EXPECT_EQ(r["user"], "alice");
  EXPECT_EQ(r["user_dn"], "/DC=org/CN=Alice");
  EXPECT_EQ(r["host"], "wn.example.org");
  EXPECT_EQ(r["user_domain"], "example.org");
  EXPECT_EQ(r["vo"], "cms");
  EXPECT_EQ(r["protocol"], "xroot");
  EXPECT_EQ(r["appinfo"], "123_https://glidein.example.org/1/wf:name_0");
  EXPECT_TRUE(r["ipv6"].is_boolean());
  EXPECT_EQ(r["ipv6"], true);
  EXPECT_FALSE(r.contains("token_subject"));
  EXPECT_FALSE(r.contains("experiment_id"));

  // the file
  EXPECT_EQ(r["filename"], "/store/data/Run2026/file.root");
  EXPECT_EQ(r["filesize"], 123456);
  EXPECT_EQ(r["dirname1"], "/store");
  EXPECT_EQ(r["dirname2"], "/store/data");
  EXPECT_EQ(r["logical_dirname"], "/store/data");

  // bytes and operations: "read" is the single reads only
  EXPECT_EQ(r["read"], 10485760);
  EXPECT_EQ(r["read_single_bytes"], 10485760);
  EXPECT_EQ(r["read_bytes_at_close"], 10485760);
  EXPECT_EQ(r["readv"], 2000);
  EXPECT_EQ(r["write"], 0);
  EXPECT_EQ(r["write_bytes_at_close"], 0);
  EXPECT_EQ(r["read_operations"], 320);
  EXPECT_EQ(r["read_single_operations"], 320);
  EXPECT_EQ(r["read_vector_operations"], 4);
  EXPECT_EQ(r["write_operations"], 0);
  EXPECT_EQ(r["read_min"], 4096);
  EXPECT_EQ(r["read_max"], 1048576);
  EXPECT_EQ(r["read_average"], 32768);
  EXPECT_TRUE(r["read_average"].is_number_integer());
  EXPECT_EQ(r["read_single_min"], 4096);
  EXPECT_EQ(r["read_single_max"], 1048576);
  EXPECT_EQ(r["read_single_average"], 32768);
  EXPECT_EQ(r["read_vector_min"], 100);
  EXPECT_EQ(r["read_vector_max"], 900);
  EXPECT_EQ(r["read_vector_average"], 500);
  EXPECT_EQ(r["read_vector_count_min"], 2);
  EXPECT_EQ(r["read_vector_count_max"], 4);
  EXPECT_TRUE(r["read_vector_count_average"].is_number_float());
  EXPECT_DOUBLE_EQ(r["read_vector_count_average"].get<double>(), 2.5);
  EXPECT_EQ(r["write_min"], 0);
  EXPECT_EQ(r["write_max"], 0);
  EXPECT_EQ(r["write_average"], 0);
}

TEST(CompatOsg, Write)
{
  Server s;
  s.map('u', 7, kWho + "\n&p=unix&n=alice&h=wn.example.org&o=&r=&g=&m=&I=4");
  s.open(100, 7, "/user/alice/out.root", true, 0);
  Ops o; o.write = 5000; o.nWrite = 5; o.wrMin = 500; o.wrMax = 1500;
  s.close(100, o);

  json doc = s.doc("xrootd.write");
  ASSERT_FALSE(doc.is_null());
  json r;
  ASSERT_TRUE(XrdMonOsgFileRecord(doc, r));

  EXPECT_EQ(r["write"], 5000);
  EXPECT_EQ(r["write_bytes_at_close"], 5000);
  EXPECT_EQ(r["write_operations"], 5);
  EXPECT_EQ(r["write_min"], 500);
  EXPECT_EQ(r["write_max"], 1500);
  EXPECT_EQ(r["write_average"], 1000);
  EXPECT_EQ(r["read"], 0);
  EXPECT_EQ(r["read_average"], 0);
  EXPECT_EQ(r["read_vector_count_average"], 0.0);
  EXPECT_EQ(r["ipv6"], false);
  EXPECT_FALSE(r.contains("vo"));

  // no identification record: the address is the name, and no site is known
  EXPECT_EQ(r["server_hostname"], "192.0.2.10");
  EXPECT_EQ(r["server_ip"], "192.0.2.10");
  EXPECT_EQ(r["serverID"], "1700000000#192.0.2.10");
  EXPECT_EQ(r["site"], "UNKNOWN");

  EXPECT_EQ(r["dirname1"], "/user");
  EXPECT_EQ(r["dirname2"], "/user/alice");
  EXPECT_EQ(r["logical_dirname"], "/user/alice");
}

// At "fstat ops" without the extremes, the server sends the counts with the
// unset sizes. The document leaves those out; the record has them as the Go
// collector gives them, the values of the server.
TEST(CompatOsg, SizeNotMeasured)
{
  Server s;
  s.map('u', 7, kGsiLogin);
  s.open(100, 7, "/store/data/f.root");
  Ops o; o.read = 5000; o.nRead = 5; o.rsMin = 0x7fff;
  o.rdMin = 0x7fffffff; o.rvMin = 0x7fffffff; o.wrMin = 0x7fffffff;
  s.close(100, o);

  json doc = s.doc("xrootd.read");
  ASSERT_FALSE(doc.is_null());
  EXPECT_FALSE(doc["attributes"].contains("xrootd.read_min"));
  json r;
  ASSERT_TRUE(XrdMonOsgFileRecord(doc, r));
  EXPECT_EQ(r["read_min"], 2147483647);
  EXPECT_EQ(r["read_single_min"], 2147483647);
  EXPECT_EQ(r["read_max"], 0);
  EXPECT_EQ(r["read_vector_min"], 2147483647);
  EXPECT_EQ(r["write_min"], 2147483647);
  EXPECT_EQ(r["read_vector_count_min"], 32767);
  EXPECT_EQ(r["read_average"], 1000);
}

// Without the option "ops" the close record has no counts, and all are 0
TEST(CompatOsg, NoOperationCounts)
{
  Server s;
  s.map('u', 7, kGsiLogin);
  s.open(100, 7, "/store/data/f.root");
  W b; b.u32(100); b.u64(5000); b.u64(0); b.u64(0);
  s.fstream(kCloseT, rec(0 /*isClose*/, 0, b.b));
  json r;
  ASSERT_TRUE(XrdMonOsgFileRecord(s.doc("xrootd.read"), r));
  EXPECT_EQ(r["read"], 5000);
  for (const char* key : {"read_operations", "read_min", "read_max",
                          "read_average", "read_vector_min", "write_min",
                          "read_vector_count_min"})
      EXPECT_EQ(r[key], 0) << key;
}

// The site of the collector (--site) comes before the site name of the server
TEST(CompatOsg, SiteOfTheCollectorComesFirst)
{
  Server s;
  s.dec.SetSite("CERN-PROD");
  json doc = readDoc(s);
  json r;
  ASSERT_TRUE(XrdMonOsgFileRecord(doc, r));
  EXPECT_EQ(r["site"], "CERN-PROD");
}

// The server sent the open before the collector started. The Go collector
// writes such a record with the defaults for what it does not know.
TEST(CompatOsg, CloseWithoutItsOpen)
{
  Server s;
  s.map('u', 7, kGsiLogin);
  Ops o; o.read = 4096; o.nRead = 1; o.rdMin = 4096; o.rdMax = 4096;
  s.close(100, o);

  json doc = s.doc("xrootd.read");
  ASSERT_FALSE(doc.is_null());
  json r;
  ASSERT_TRUE(XrdMonOsgFileRecord(doc, r));

  EXPECT_EQ(r["HasFileCloseMsg"], 1);
  EXPECT_EQ(r["filename"], "unknown");
  EXPECT_EQ(r["dirname1"], "unknown directory");
  EXPECT_EQ(r["dirname2"], "unknown directory");
  EXPECT_EQ(r["logical_dirname"], "unknown directory");
  EXPECT_EQ(r["filesize"], 0);
  EXPECT_EQ(r["start_time"], kCloseT);
  EXPECT_EQ(r["end_time"], kCloseT);
  EXPECT_EQ(r["operation_time"], 0);
  EXPECT_EQ(r["user"], "unknown");
  EXPECT_EQ(r["host"], "unknown");
  EXPECT_EQ(r["protocol"], "unknown");
  EXPECT_EQ(r["user_dn"], "");
  EXPECT_EQ(r["read"], 4096);
}

// A session with a token ('T') and with SciTags ('U'). Each of these records
// has its own dictid, and names the session in "Uc".
TEST(CompatOsg, SessionWithTokenAndSciTags)
{
  Server s;
  const std::string who = "https/anon.1:2@[::ffff:192.0.2.77]";
  s.map('u', 7, who + "\n&p=https&n=mapped&h=[::ffff:192.0.2.77]&o=&r=&g=&m=&I=4");
  s.map('T', 8, who + "\n&Uc=7&s=subject-1&n=tokuser&o=https://issuer.example.org"
                      "&r=prod&g=/cms /cms/prod");
  s.map('U', 9, who + "\n&Uc=7&Ec=2&Ac=7");
  s.open(100, 7, "/store/mc/f.root");
  Ops o; o.read = 100; o.nRead = 1; o.rdMin = 100; o.rdMax = 100;
  s.close(100, o);

  json doc = s.doc("xrootd.read");
  ASSERT_FALSE(doc.is_null());
  json r;
  ASSERT_TRUE(XrdMonOsgFileRecord(doc, r));

  EXPECT_EQ(r["user"], "anon");
  EXPECT_EQ(r["user_dn"], "mapped");
  EXPECT_EQ(r["protocol"], "https");
  EXPECT_EQ(r["token_subject"], "subject-1");
  EXPECT_EQ(r["token_username"], "tokuser");
  EXPECT_EQ(r["token_org"], "https://issuer.example.org");
  EXPECT_EQ(r["token_role"], "prod");
  EXPECT_EQ(r["token_groups"], "/cms /cms/prod");
  EXPECT_EQ(r["experiment_id"], 2);
  EXPECT_EQ(r["activity_id"], 7);
  // the client is an address: it has no domain
  EXPECT_FALSE(r.contains("user_domain"));
  EXPECT_EQ(r["ipv6"], false);
}

// The rules for logical_dirname, in the order of the Go collector
TEST(CompatOsg, LogicalDirname)
{
  const std::vector<std::pair<std::string, std::string>> cases = {
     {"/user/alice/a/b.root",                  "/user/alice"},
     {"/osgconnect/public/alice/a/b",          "/osgconnect/public/alice"},
     {"/ospool/PROTECTED/alice/a/b",           "/ospool/PROTECTED/alice"},
     {"/ospool/ap20/data/alice/a/b",           "/ospool/ap20/data/alice"},
     {"/path-facility/data/alice/a",           "/path-facility/data/alice"},
     {"/hcc/a/b/c/d/e/f",                      "/hcc/a/b/c/d"},
     {"/pnfs/fnal.gov/usr/nova/data/f",        "/pnfs/fnal.gov/usr/nova"},
     {"/gwdata/O3/f.gwf",                      "/gwdata/O3"},
     {"/chtc/staging/alice/f",                 "/chtc"},
     {"/icecube/data/f",                       "/icecube"},
     {"/igwn/ligo/frames/f",                   "/igwn/ligo/frames"},
     {"/store/mc/Run3/f.root",                 "/store/mc"},
     {"/store//mc/./Run3/../f.root",           "/store/mc"},
     {"/ospool/short",                         "/ospool/short"},
     {"/other/place/f",                        "unknown directory"}};

  for (const auto& [path, logical] : cases)
      {Server s;
       s.map('u', 7, kGsiLogin);
       s.open(100, 7, path);
       s.close(100, kRead);
       json r;
       ASSERT_TRUE(XrdMonOsgFileRecord(s.doc("xrootd.read"), r)) << path;
       EXPECT_EQ(r["logical_dirname"], logical) << path;
      }
}

// A format has a record only for its kind of document
TEST(CompatOsg, OnlyAFileCloseHasARecord)
{
  Server s;
  s.dec.SetEmitSessions(true);
  s.dec.SetEmitSpans(true);
  readDoc(s);
  W b; b.u32(7);
  s.fstream(kCloseT + 1, rec(4 /*isDisc*/, 0, b.b));
  s.tpc(tpcRecord("root://a.example.org:1094//f", "root://b.example.org:1094//f",
                  "pull", 0, 10, "2026-11-11T14:13:18.000000Z",
                  "2026-11-11T14:13:19.000000Z"));

  int osg = 0, wlcg = 0, fts = 0;
  for (const json& d : s.docs)
      {json r;
       osg  += XrdMonOsgFileRecord(d, r);
       wlcg += XrdMonWlcgFileRecord(d, XrdMonWlcgOptions(), r);
       fts  += XrdMonFtsTpcRecord(d, r);
       EXPECT_FALSE(XrdMonConvert(XrdMonFormat::Otel, d, XrdMonWlcgOptions(), r));
      }
  EXPECT_GT(s.docs.size(), 3u);
  EXPECT_EQ(osg, 1);
  EXPECT_EQ(wlcg, 1);
  EXPECT_EQ(fts, 1);
}

//------------------------------------------------------------------------------
// The WLCG form
//------------------------------------------------------------------------------

TEST(CompatWlcg, Read)
{
  Server s;
  json doc = readDoc(s);
  XrdMonWlcgOptions opts;
  opts.host = "collector.example.org";

  json w;
  ASSERT_TRUE(XrdMonWlcgFileRecord(doc, opts, w));

  EXPECT_EQ(w["site_name"], "T2_EXAMPLE");
  EXPECT_EQ(w["server_site"], "T2_EXAMPLE");
  EXPECT_EQ(w["fallback"], true);
  EXPECT_EQ(w["user_dn"], "/DC=org/CN=Alice");
  EXPECT_EQ(w["user"], "Alice");
  EXPECT_EQ(w["client_host"], "wn.example.org");
  EXPECT_EQ(w["client_domain"], "example.org");
  EXPECT_EQ(w["server_host"], "srv.example.org");
  EXPECT_EQ(w["server_domain"], "example.org");
  EXPECT_EQ(w["server_ip"], "192.0.2.10");
  EXPECT_EQ(w["file_lfn"], "/store/data/Run2026/file.root");
  EXPECT_EQ(w["file_size"], 123456);
  EXPECT_EQ(w["read_bytes"], 10485760 + 2000);
  EXPECT_EQ(w["read_single_bytes"], 10485760);
  EXPECT_EQ(w["read_vector_bytes"], 2000);
  EXPECT_EQ(w["write_bytes"], 0);
  EXPECT_EQ(w["operation"], "read");
  EXPECT_EQ(w["ipv6"], true);
  EXPECT_EQ(w["start_time"], kOpenT);
  EXPECT_EQ(w["end_time"], kCloseT);
  EXPECT_EQ(w["operation_time"], 82);
  EXPECT_EQ(w["user_protocol"], "xroot");
  EXPECT_EQ(w["vo"], "cms");
  EXPECT_EQ(w["read_average"], 32768);
  EXPECT_EQ(w["read_vector_count_average"], 2.5);

  // a field without a value is absent, as in the Go collector
  EXPECT_FALSE(w.contains("write_operations"));
  EXPECT_FALSE(w.contains("write_average"));
  EXPECT_FALSE(w.contains("read_sigma"));
  EXPECT_FALSE(w.contains("src_site"));

  // CRAB writes "<id>_<url>/<workflow>_<retry>" into the application information
  EXPECT_EQ(w["CRAB_Id"], "123");
  EXPECT_EQ(w["CRAB_Workflow"], "wf:name");
  EXPECT_EQ(w["CRAB_Retry"], "0");

  const std::string id = w["unique_id"];
  EXPECT_TRUE(std::regex_match(id, std::regex(
     "[0-9a-f]{8}-[0-9a-f]{4}-8[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}"))) << id;

  const json& m = w["metadata"];
  EXPECT_EQ(m["producer"], "cms");
  EXPECT_EQ(m["type"], "aaa-ng");
  EXPECT_EQ(m["type_prefix"], "raw");
  EXPECT_EQ(m["host"], "collector.example.org");
  EXPECT_EQ(m["_id"], id);
  EXPECT_TRUE(m["timestamp"].is_number_integer());
  EXPECT_GT(m["timestamp"].get<long long>(), 1700000000000LL);
}

// The same document gives the same id, and two files give two ids
TEST(CompatWlcg, UniqueIdIsAFunctionOfTheDocument)
{
  Server s;
  json first = readDoc(s);
  s.open(101, 7, "/store/data/Run2026/other.root");
  Ops o = kRead;
  W b;
  b.u32(101); b.u64(o.read); b.u64(o.readv); b.u64(o.write);
  s.fstream(kCloseT, rec(0 /*isClose*/, 0, b.b));
  json second = s.doc("xrootd.read");
  ASSERT_NE(first["spanId"], second["spanId"]);

  json a, again, other;
  ASSERT_TRUE(XrdMonWlcgFileRecord(first,  XrdMonWlcgOptions(), a));
  ASSERT_TRUE(XrdMonWlcgFileRecord(first,  XrdMonWlcgOptions(), again));
  ASSERT_TRUE(XrdMonWlcgFileRecord(second, XrdMonWlcgOptions(), other));
  EXPECT_EQ(a["unique_id"], again["unique_id"]);
  EXPECT_NE(a["unique_id"], other["unique_id"]);
}

TEST(CompatWlcg, WriteAndProducerNames)
{
  Server s;
  s.map('u', 7, kWho + "\n&p=unix&n=alice&h=wn.example.org&o=&r=&g=&m=&I=4");
  s.open(100, 7, "/store/user/out.root", true, 0);
  Ops o; o.write = 5000; o.nWrite = 5; o.wrMin = 500; o.wrMax = 1500;
  s.close(100, o);

  XrdMonWlcgOptions opts;
  opts.producer = "atlas"; opts.type = "xrootd-raw";
  json w;
  ASSERT_TRUE(XrdMonWlcgFileRecord(s.doc("xrootd.write"), opts, w));
  EXPECT_EQ(w["operation"], "write");
  EXPECT_EQ(w["write_bytes"], 5000);
  EXPECT_EQ(w["write_operations"], 5);
  EXPECT_EQ(w["read_bytes"], 0);
  EXPECT_FALSE(w.contains("read_operations"));
  EXPECT_FALSE(w.contains("vo"));
  EXPECT_FALSE(w.contains("user"));          // the DN has no CN
  EXPECT_FALSE(w.contains("CRAB_Id"));
  EXPECT_EQ(w["server_domain"], "");         // the server is an address
  EXPECT_EQ(w["metadata"]["producer"], "atlas");
  EXPECT_EQ(w["metadata"]["type"], "xrootd-raw");
}

//------------------------------------------------------------------------------
// Third-party copies with the field names of FTS
//------------------------------------------------------------------------------

TEST(CompatFts, PullOverHttp)
{
  Server s;
  s.ident();
  s.tpc(tpcRecord("https://remote.example.org:8443/store/f.root",
                  "https://srv.example.org:1094/store/f.root", "pull", 0,
                  1048576, "2026-11-11T14:13:18.000000Z",
                  "2026-11-11T14:13:28.500000Z"));
  json doc = s.doc("xrootd.gstream");
  ASSERT_FALSE(doc.is_null());

  json f;
  ASSERT_TRUE(XrdMonFtsTpcRecord(doc, f));
  EXPECT_EQ(f["src_url"], "https://remote.example.org:8443/store/f.root");
  EXPECT_EQ(f["dst_url"], "https://srv.example.org:1094/store/f.root");
  EXPECT_EQ(f["src_hostname"], "remote.example.org");
  EXPECT_EQ(f["dst_hostname"], "srv.example.org");
  EXPECT_EQ(f["src_se"], "https://remote.example.org");
  EXPECT_EQ(f["dst_se"], "https://srv.example.org");
  EXPECT_EQ(f["src_protocol"], "https");
  EXPECT_EQ(f["dst_protocol"], "https");
  EXPECT_EQ(f["protocol"], "https");
  EXPECT_EQ(f["t_channel"], "remote.example.org__srv.example.org");
  EXPECT_EQ(f["file_size"], 1048576);
  EXPECT_EQ(f["f_size"], 1048576);
  EXPECT_EQ(f["tr_bt_transfered"], 1048576);
  EXPECT_EQ(f["timestamp_tr_st"], kTpcBegMs);
  EXPECT_EQ(f["tr_timestamp_start"], kTpcBegMs);
  EXPECT_EQ(f["timestamp_tr_comp"], kTpcBegMs + 10500);
  EXPECT_EQ(f["tr_timestamp_complete"], kTpcBegMs + 10500);
  EXPECT_EQ(f["transfer_time"], 10500);
  EXPECT_EQ(f["operation_time"], 10500);
  EXPECT_DOUBLE_EQ(f["throughput"].get<double>(), 1048576 / 10.5);
  EXPECT_EQ(f["nstreams"], 4);
  EXPECT_EQ(f["transfer_type"], "pull");
  EXPECT_EQ(f["ipver"], "ipv6");
  EXPECT_EQ(f["t_error_code"], 0);
  EXPECT_EQ(f["t_final_transfer_state"], "Ok");
  EXPECT_EQ(f["t_final_transfer_state_flag"], 1);
  EXPECT_EQ(f["endpnt"], "srv.example.org:1094");

  // what only FTS knows is absent, not empty
  for (const char* key : {"job_id", "file_id", "vo", "activity", "channel_type",
                          "retry", "time_srm_prep_st", "timestamp_checksum_src_st"})
      EXPECT_FALSE(f.contains(key)) << key;
}

TEST(CompatFts, PushOverXroot)
{
  Server s;
  s.ident();
  s.tpc(tpcRecord("root://srv.example.org:1094//store/f.root",
                  "root://[2001:db8::7]:1095//store/f.root", "push", 0, 500,
                  "2026-11-11T14:13:18.000000Z", "2026-11-11T14:13:18.000000Z"));
  json f;
  ASSERT_TRUE(XrdMonFtsTpcRecord(s.doc("xrootd.gstream"), f));
  EXPECT_EQ(f["transfer_type"], "push");
  EXPECT_EQ(f["protocol"], "root");
  EXPECT_EQ(f["dst_hostname"], "2001:db8::7");
  EXPECT_EQ(f["dst_se"], "root://2001:db8::7");
  EXPECT_EQ(f["t_channel"], "srv.example.org__2001:db8::7");
  EXPECT_EQ(f["transfer_time"], 0);
  // no time passed: the rate is not known
  EXPECT_EQ(f["throughput"], -1.0);
}

TEST(CompatFts, FailedCopy)
{
  Server s;
  s.tpc(tpcRecord("https://remote.example.org:8443/f", "https://srv.example.org/f",
                  "pull", 403, 1048576, "2026-11-11T14:13:18.000000Z",
                  "2026-11-11T14:13:19.000000Z"));
  json f;
  ASSERT_TRUE(XrdMonFtsTpcRecord(s.doc("xrootd.gstream"), f));
  EXPECT_EQ(f["t_error_code"], 403);
  EXPECT_EQ(f["t_final_transfer_state"], "Error");
  EXPECT_EQ(f["t_final_transfer_state_flag"], 0);
  EXPECT_EQ(f["file_size"], 1048576);
  // the server does not report the bytes of a copy which failed
  EXPECT_FALSE(f.contains("tr_bt_transfered"));
  EXPECT_EQ(f["endpnt"], "192.0.2.10");
}

// A g-stream record of another provider is not a third-party copy
TEST(CompatFts, OtherProviderHasNoRecord)
{
  Server s;
  W p;
  p.u32(1700000000); p.u32(1700000060);
  p.u64(((uint64_t)(unsigned char)'C' << 56) | 7);
  p.raw(std::string("{\"event\":\"file_close\",\"lfn\":\"/f\"}"));
  s.send(packet('g', kStod, p.b));
  ASSERT_FALSE(s.docs.empty());
  json f;
  for (const json& d : s.docs) EXPECT_FALSE(XrdMonFtsTpcRecord(d, f));
}

//------------------------------------------------------------------------------
// The time of a TPC record
//------------------------------------------------------------------------------

TEST(Compat, TpcTime)
{
  EXPECT_DOUBLE_EQ(XrdMonTpcTime("2026-11-11T14:13:18.000000Z"), kTpcBegMs / 1000.0);
  EXPECT_DOUBLE_EQ(XrdMonTpcTime("2026-11-11T14:13:18.500000Z"),
                   kTpcBegMs / 1000.0 + 0.5);
  // a server before 6.3 printed the microseconds without leading zeros
  EXPECT_DOUBLE_EQ(XrdMonTpcTime("2026-11-11T14:13:18.5911Z"),
                   kTpcBegMs / 1000.0 + 0.005911);
  EXPECT_EQ(XrdMonTpcTime(""), 0);
  EXPECT_EQ(XrdMonTpcTime("yesterday"), 0);
}
