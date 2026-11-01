//------------------------------------------------------------------------------
// Unit tests for the xrdmoncollect decoder/correlator. Packets are hand-built
// in the on-the-wire (network byte order) layout described by
// src/XrdXrootd/XrdXrootdMonData.hh.
//------------------------------------------------------------------------------

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "XrdApps/XrdMonCollect/XrdMonDecode.hh"
#include "XrdApps/XrdMonCollect/XrdMonFilter.hh"
#include "XrdMetrics/XrdMetricsRegistry.hh"
#include "XrdMetrics/XrdMetricsSerializer.hh"
#include "XrdNet/XrdNetUtils.hh"
#include "XrdOuc/XrdOucJson.hh"

#include <gtest/gtest.h>

#include "XrdMonRecords.hh"

using json = nlohmann::json;

using namespace XrdMonTest;

namespace
{
const int32_t kStod  = 1700000000;
const int32_t kOpenT = 1700000000;
const int32_t kCloseT= 1700000082;

// Expected ISO-8601 rendering of a whole-second Unix time, matching the
// decoder's millisecond-precision output format.
std::string isoOf(time_t t)
{
   struct tm tmv;
   char buf[40];
   gmtime_r(&t, &tmv);
   std::size_t n = strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tmv);
   snprintf(buf + n, sizeof(buf) - n, ".000Z");
   return buf;
}

// ::testing::TempDir() is not public in the GoogleTest shipped with EL8.
std::string tempDir()
{
   const char* dir = std::getenv("TMPDIR");
   std::string path = (dir && *dir) ? dir : "/tmp";
   if (path.back() != '/') path += '/';
   return path;
}
}

// Build: 'u' user map, then 'f' open, then 'f' close -> one transfer doc.
class Transfer : public ::testing::Test
{
protected:
  std::string lastDoc;
  std::vector<std::string> allDocs;
  // Declared before the decoder so it outlives it (SetFilter does not own it).
  XrdMonFilter flt;
  XrdMonDecode dec{[&](const std::string& d){ lastDoc = d;
                                              allDocs.push_back(d); }};
  XrdMonDecode* alt = nullptr;   // when set, the feed helpers feed this decoder
  XrdMonDecode& target() {return alt ? *alt : dec;}

  void feedUserMap()
  {
     W body; body.u32(7);                       // dictid
     std::vector<unsigned char> pl = body.b;
     std::string info = "xroot/alice.123:4@wn.example.org\nrole=prod";
     pl.insert(pl.end(), info.begin(), info.end());
     auto pkt = packet('u', kStod, pl);
     target().Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());
  }

  void feedOpen()
  {
     W body;
     body.u32(100);                 // fileID
     body.u64(123456);              // fsz
     body.u32(7);                   // user dictid
     std::string lfn = "/store/data/file.root";
     body.raw(lfn); body.u8(0);     // null terminated
     auto payload = todRec(kOpenT, 42);
     auto r = rec(1 /*isOpen*/, 0x01 | 0x02 /*hasLFN|hasRW*/, body.b);
     payload.insert(payload.end(), r.begin(), r.end());
     auto pkt = packet('f', kStod, payload);
     target().Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());
  }

  void feedClose()
  {
     W body;
     body.u32(100);                 // fileID
     body.u64(10485760);            // Xfr.read
     body.u64(0);                   // Xfr.readv
     body.u64(0);                   // Xfr.write
     // OPS (48 bytes)
     body.u32(320);                 // read ops
     body.u32(0);                   // readv ops
     body.u32(0);                   // write ops
     body.u16(0); body.u16(0);      // rsMin, rsMax
     body.u64(0);                   // rsegs
     body.u32(4096); body.u32(1048576); // rdMin, rdMax
     body.u32(0); body.u32(0);      // rvMin, rvMax
     body.u32(0); body.u32(0);      // wrMin, wrMax
     auto payload = todRec(kCloseT, 42);
     auto r = rec(0 /*isClose*/, 0x02 /*hasOPS*/, body.b);
     payload.insert(payload.end(), r.begin(), r.end());
     auto pkt = packet('f', kStod, payload);
     target().Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());
  }
};

TEST_F(Transfer, CorrelatesCloseWithOpenAndUser)
{
  feedUserMap();
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);

  // The event name lives in the top-level EventName LogRecord field, with the
  // deprecated attribute kept as a duplicate for Loki (grafana/loki#19260).
  EXPECT_EQ(j["eventName"], "xrootd.read");
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.read");
  EXPECT_EQ(j["attributes"]["file.path"], "/store/data/file.root");
  EXPECT_EQ(j["attributes"]["user.name"], "alice");
  EXPECT_EQ(j["attributes"]["network.protocol.name"], "xroot");
  EXPECT_FALSE(j["attributes"].contains("url.scheme"));   // not an HTTP session
  EXPECT_EQ(j["attributes"]["client.address"], "wn.example.org");
  EXPECT_EQ(j["attributes"]["xrootd.read_bytes"], 10485760);
  EXPECT_EQ(j["attributes"]["xrootd.operation.name"], "read");
  EXPECT_EQ(j["attributes"]["xrootd.read_ops"], 320);
  EXPECT_EQ(j["attributes"]["xrootd.read_max"], 1048576);
  EXPECT_EQ(j["attributes"]["xrootd.open_seen"], true);
  EXPECT_EQ(j["attributes"]["file.size"], 123456);
  EXPECT_EQ(j["attributes"]["xrootd.operation.duration"], kCloseT - kOpenT);
  EXPECT_EQ(j["resource"]["xrootd.server.id"], 42);
  // semconv session correlator: the attribute mirrors the session traceId.
  EXPECT_EQ(j["attributes"]["session.id"], j["traceId"]);
  EXPECT_EQ(j["attributes"]["network.transport"], "tcp");
  EXPECT_EQ(j["scope"]["name"], "xrdmoncollect");
  EXPECT_TRUE(j["scope"].contains("version"));

  const XrdMonDecode::Stats& s = dec.GetStats();
  EXPECT_EQ(s.docs, 1u);
  EXPECT_EQ(s.opens, 1u);
  EXPECT_EQ(s.closes, 1u);
  EXPECT_EQ(s.mapUser, 1u);
  EXPECT_EQ(s.orphanCls, 0u);
}

TEST_F(Transfer, CloseWithoutOpenIsOrphan)
{
  feedClose();  // no preceding open

  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.open_seen"], false);
  EXPECT_EQ(j["attributes"]["xrootd.read_bytes"], 10485760);
  EXPECT_FALSE(j["attributes"].contains("file.path"));
  EXPECT_EQ(dec.GetStats().orphanCls, 1u);
}

TEST_F(Transfer, SuccessfulCloseStateIsSuccessful)
{
  feedClose();  // a plain close (no error block)

  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.operation.state"], "Successful");
  EXPECT_FALSE(j["attributes"].contains("error.type"));
  EXPECT_EQ(dec.GetStats().failed, 0u);
}

// With --spans, each close also emits a companion OpenTelemetry span document
// that reuses the log's resource/attributes/trace ids and carries the span
// fields (name/kind/start-end/status), child of the session span.
TEST_F(Transfer, SpanStreamEmitsCorrelatedFileSpan)
{
  dec.SetEmitSpans(true);
  feedUserMap();
  feedOpen();
  feedClose();

  // Two documents: the transfer log (has severityText) and its span (has kind).
  json log, span;
  bool haveLog = false, haveSpan = false;
  for (const auto& d : allDocs)
     {json x = json::parse(d);
      if (x.contains("kind"))         {span = x; haveSpan = true;}
      else if (x.contains("severityText")) {log = x; haveLog = true;}
     }
  ASSERT_TRUE(haveLog);
  ASSERT_TRUE(haveSpan);

  EXPECT_EQ(span["kind"], "SPAN_KIND_SERVER");
  EXPECT_EQ(span["name"], "read");
  EXPECT_EQ(span["status"]["code"], "STATUS_CODE_OK");
  EXPECT_TRUE(span.contains("startTimeUnixNano"));
  EXPECT_TRUE(span.contains("endTimeUnixNano"));
  EXPECT_TRUE(span.contains("parentSpanId"));
  // Resource and attributes are reused verbatim from the log.
  EXPECT_EQ(span["attributes"]["file.path"], "/store/data/file.root");
  EXPECT_EQ(span["resource"]["service.name"], "xrootd");
  // The span shares the log's trace/span identity, so the two correlate.
  EXPECT_EQ(span["traceId"], log["traceId"]);
  EXPECT_EQ(span["spanId"],  log["spanId"]);
  EXPECT_EQ(dec.GetStats().spans, 1u);
}

// An open and close reported in the same packet used to compute a zero
// duration (both were stamped with the packet's flush time). With the TOD's
// tBeg/tEnd/nRecs the decoder interpolates each record's time over its
// position, so the pair yields a positive, fractional duration estimate.
TEST_F(Transfer, SamePacketOpenCloseInterpolatesDuration)
{
  dec.SetEmitSpans(true);

  // The session started long before the window of the packet, so its login
  // gives no bound for the times of the records.
  time_t now = 1000;
  dec.SetClock([&now]{return now;});
  feedUserMap();
  now = 2000;

  // One packet, TOD says: 3 records appended between tBeg and tBeg+5.
  // Records: isOpen (k=0 -> tBeg), isClose (k=1 -> tBeg+2.5), isXfr (k=2).
  auto payload = todRec(kOpenT, kOpenT + 5, 3, 42);
  {W body;
   body.u32(100);                 // fileID
   body.u64(123456);              // fsz
   body.u32(7);                   // user dictid
   std::string lfn = "/store/data/file.root";
   body.raw(lfn); body.u8(0);
   auto r = rec(1 /*isOpen*/, 0x01 | 0x02 /*hasLFN|hasRW*/, body.b);
   payload.insert(payload.end(), r.begin(), r.end());
  }
  {W body;
   body.u32(100);                 // fileID
   body.u64(123456);              // Xfr.read (whole file)
   body.u64(0);                   // Xfr.readv
   body.u64(0);                   // Xfr.write
   auto r = rec(0 /*isClose*/, 0, body.b);
   payload.insert(payload.end(), r.begin(), r.end());
  }
  {W body;
   body.u32(101);                 // some other open file
   body.u64(0); body.u64(0); body.u64(0);   // xfr byte counters
   auto r = rec(3 /*isXfr*/, 0, body.b);
   payload.insert(payload.end(), r.begin(), r.end());
  }
  auto pkt = packet('f', kStod, payload);
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());

  json log, span;
  bool haveLog = false, haveSpan = false;
  for (const auto& d : allDocs)
     {json x = json::parse(d);
      if (x.contains("kind"))              {span = x; haveSpan = true;}
      else if (x["attributes"].value("event.name", std::string())
               == "xrootd.read")            {log  = x; haveLog  = true;}
     }
  ASSERT_TRUE(haveLog);
  ASSERT_TRUE(haveSpan);

  EXPECT_EQ(log["attributes"]["xrootd.open_seen"], true);
  EXPECT_DOUBLE_EQ(
      log["attributes"]["xrootd.operation.duration"].get<double>(), 2.5);
  // The open time carries the interpolated fraction (tBeg + 0/2 of 5s).
  EXPECT_EQ(log["attributes"]["xrootd.operation.start_time"],
            "2023-11-14T22:13:20.000Z");
  // The span covers open -> close with nanosecond-encoded fractional times.
  EXPECT_EQ(span["startTimeUnixNano"], std::to_string(
            (uint64_t)kOpenT * 1000000000ULL));
  EXPECT_EQ(span["endTimeUnixNano"], std::to_string(
            (uint64_t)kOpenT * 1000000000ULL + 2500000000ULL));
}

// A degenerate TOD (tBeg == tEnd, nRecs == 0), as produced by the two-packet
// helpers, keeps the pre-interpolation behavior: records are stamped with the
// window end, and a cross-packet pair measures window-end to window-end.
TEST_F(Transfer, CrossPacketDurationUsesWindowEnds)
{
  feedUserMap();
  feedOpen();
  feedClose();

  json j = json::parse(lastDoc);
  EXPECT_DOUBLE_EQ(j["attributes"]["xrootd.operation.duration"].get<double>(),
                   (double)(kCloseT - kOpenT));
}

namespace
{
// XrdXrootdMonStatERR: ecode(4) + ecat(1) + rsvd(3)
std::vector<unsigned char> errBlock(int32_t ecode, uint8_t ecat)
{
   W w;
   w.u32((uint32_t)ecode);
   w.u8(ecat); w.u8(0); w.u8(0); w.u8(0);   // ecat + rsvd[3]
   return w.b;
}

// An isError record: Hdr + error block + user dictid + lfn (if not empty)
std::vector<unsigned char> isErrorRec(uint32_t fileID, int32_t ecode,
                                      uint32_t user, const std::string& lfn)
{
   W body;
   body.u32(fileID);
   body.raw(errBlock(ecode, 1 /*monErrOpen*/));
   body.u32(user);
   if (!lfn.empty()) {body.raw(lfn); body.u8(0);}
   return rec(5 /*isError*/, lfn.empty() ? 0 : 0x01 /*hasLFN*/, body.b);
}
}

// A failed open emits an isError record (no open/close pair).
TEST_F(Transfer, FailedOpenEmitsFailedState)
{
  feedUserMap();

  auto payload = todRec(kCloseT, 42);
  auto r = isErrorRec(200, 3010 /*kXR_NotAuthorized*/, 7,
                      "/store/data/missing.root");
  payload.insert(payload.end(), r.begin(), r.end());
  auto pkt = packet('f', kStod, payload);
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.open");
  EXPECT_EQ(j["attributes"]["file.path"], "/store/data/missing.root");
  EXPECT_EQ(j["attributes"]["user.name"], "alice");   // resolved from the user dictid
  EXPECT_EQ(j["attributes"]["xrootd.operation.state"], "Failed");
  EXPECT_EQ(j["attributes"]["xrootd.error.code"], 3010);
  EXPECT_EQ(j["attributes"]["xrootd.operation.name"], "open");
  EXPECT_EQ(j["attributes"]["error.type"], "Request not authorized");
  EXPECT_EQ(dec.GetStats().failed, 1u);
}

// A failed operation's companion span has ERROR status with the error name.
TEST_F(Transfer, SpanStatusReflectsError)
{
  dec.SetEmitSpans(true);
  feedUserMap();

  auto payload = todRec(kCloseT, 42);
  auto r = isErrorRec(200, 3010 /*kXR_NotAuthorized*/, 7,
                      "/store/data/missing.root");
  payload.insert(payload.end(), r.begin(), r.end());
  auto pkt = packet('f', kStod, payload);
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());

  json span;
  bool haveSpan = false;
  for (const auto& d : allDocs)
     {json x = json::parse(d);
      if (x.contains("kind")) {span = x; haveSpan = true;}
     }
  ASSERT_TRUE(haveSpan);
  EXPECT_EQ(span["status"]["code"], "STATUS_CODE_ERROR");
  EXPECT_EQ(span["status"]["message"], "Request not authorized");
}

// An aborted transfer is reported as an isClose with an error block at the end.
TEST_F(Transfer, AbortedTransferCloseHasError)
{
  feedUserMap();
  feedOpen();

  W body;
  body.u32(100);                            // fileID (matches the open)
  body.u64(4096);                           // Xfr.read (partial)
  body.u64(0);                              // Xfr.readv
  body.u64(0);                              // Xfr.write
  // OPS (48 bytes)
  body.u32(2); body.u32(0); body.u32(0);    // read/readv/write ops
  body.u16(0); body.u16(0);                 // rsMin/rsMax
  body.u64(0);                              // rsegs
  body.u32(0); body.u32(0);                 // rdMin/rdMax
  body.u32(0); body.u32(0);                 // rvMin/rvMax
  body.u32(0); body.u32(0);                 // wrMin/wrMax
  body.raw(errBlock(3007 /*kXR_IOError*/, 2 /*monErrRead*/));

  auto payload = todRec(kCloseT, 42);
  auto r = rec(0 /*isClose*/, 0x02 | 0x08 /*hasOPS|hasERR*/, body.b);
  payload.insert(payload.end(), r.begin(), r.end());
  auto pkt = packet('f', kStod, payload);
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["file.path"], "/store/data/file.root");  // joined to the open
  EXPECT_EQ(j["attributes"]["xrootd.read_bytes"], 4096);    // partial bytes preserved
  EXPECT_EQ(j["attributes"]["xrootd.read_ops"], 2);
  EXPECT_EQ(j["attributes"]["xrootd.operation.state"], "Failed");
  EXPECT_EQ(j["attributes"]["xrootd.operation.name"], "read");
  EXPECT_EQ(j["attributes"]["error.type"], "I/O error");
  EXPECT_EQ(dec.GetStats().failed, 1u);
}

TEST(Decoder, ShortPacketIsMalformed)
{
  XrdMonDecode dec([](const std::string&){});
  char tiny[4] = {'f', 0, 0, 0};
  EXPECT_FALSE(dec.Process("1.2.3.4:5", tiny, sizeof(tiny)));
  EXPECT_EQ(dec.GetStats().malformed, 1u);
}

TEST(Decoder, MalformedPacketDebugDumpsReason)
{
  // With --debug (emitRaw=true) a rejected packet emits a diagnostic to the raw
  // sink carrying its reason category, so malformed_packets_total ticks are traceable.
  std::string diag;
  XrdMonDecode dec([](const std::string&){},
                   [&](const std::string& r){ diag = r; },
                   /*emitRaw=*/true);
  char tiny[4] = {'f', 0, 0, 0};
  EXPECT_FALSE(dec.Process("1.2.3.4:5", tiny, sizeof(tiny)));
  EXPECT_EQ(dec.GetStats().malformed, 1u);
  ASSERT_FALSE(diag.empty());
  auto j = nlohmann::json::parse(diag);
  EXPECT_EQ(j["reason"], "short_packet");
  EXPECT_EQ(j["server"], "1.2.3.4");   // resolved name, not the UDP socket
  EXPECT_EQ(j["note"], "malformed packet");
}

TEST(Decoder, UnknownStreamCounted)
{
  XrdMonDecode dec([](const std::string&){});
  // 'Z' is not a defined monitor code -> counted as unknown.
  auto pkt = packet('Z', kStod, std::vector<unsigned char>(16, 0));
  EXPECT_TRUE(dec.Process("1.2.3.4:5", (const char*)pkt.data(), pkt.size()));
  EXPECT_EQ(dec.GetStats().unknown, 1u);
}

namespace
{
// 16-byte XrdXrootdMonTrace record from arg0(8)/arg1(4)/arg2(4).
std::vector<unsigned char> trace(const std::vector<unsigned char>& a0,
                                 uint32_t a1, uint32_t a2)
{
   W w; w.raw(a0); w.u32(a1); w.u32(a2);
   return w.b;  // a0 must already be 8 bytes
}
std::vector<unsigned char> u64v(uint64_t v) {W w; w.u64(v); return w.b;}
}

TEST(Decoder, TStreamRecordsDecoded)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); },
                   nullptr, false, /*traces=*/true);

  // 'd' path map: dictid 50 -> /path/f.root
  {
    W body; body.u32(50);
    std::string info = "alice.1:2@host\n/path/f.root";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('d', kStod, pl);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size());
  }

  // 't' packet: window, a read I/O and a close on file 50, and a disconnect.
  W payload;
  { std::vector<unsigned char> a0(8, 0); a0[0] = 0xe0;     // WINDOW
    payload.raw(trace(a0, 0, 1700000000)); }
  { auto a0 = u64v(4096);                                  // read offset 4096
    payload.raw(trace(a0, 1024, 50)); }                    // len 1024, file 50
  { std::vector<unsigned char> a0(8, 0); a0[0] = 0xc0;     // CLOSE
    a0[1] = 0; a0[2] = 0;                                   // shifts
    a0[4]=0; a0[5]=0; a0[6]=0x08; a0[7]=0x00;              // rVal = 2048
    payload.raw(trace(a0, 0, 50)); }
  { std::vector<unsigned char> a0(8, 0); a0[0] = 0xd0;     // DISC
    payload.raw(trace(a0, 5, 50)); }                       // dur 5, user 50
  auto pkt = packet('t', kStod, payload.b);
  dec.Process("h:1", (const char*)pkt.data(), pkt.size());

  EXPECT_EQ(dec.GetStats().traces, 4u);
  ASSERT_EQ(docs.size(), 3u);   // window emits nothing; read + close + disc do
  json rd = json::parse(docs[0]);
  EXPECT_EQ(rd["attributes"]["event.name"], "xrootd.io.read");
  EXPECT_EQ(rd["attributes"]["xrootd.io.offset"], 4096);
  EXPECT_EQ(rd["attributes"]["xrootd.io.length"], 1024);
  EXPECT_EQ(rd["attributes"]["file.path"], "/path/f.root");
  json cl = json::parse(docs[1]);
  EXPECT_EQ(cl["attributes"]["event.name"], "xrootd.io.close");
  EXPECT_EQ(cl["attributes"]["xrootd.read_bytes"], 2048);
  json di = json::parse(docs[2]);
  EXPECT_EQ(di["attributes"]["event.name"], "xrootd.io.disconnect");

  // Every emitted trace record carries a well-formed traceId/spanId so tracing
  // backends can correlate it (32-hex trace id, 16-hex span id); the session.id
  // attribute mirrors the traceId.
  for (const json* d : {&rd, &cl, &di})
     {ASSERT_TRUE(d->contains("traceId")) << *d;
      ASSERT_TRUE(d->contains("spanId"))  << *d;
      EXPECT_EQ((*d)["traceId"].get<std::string>().size(), 32u);
      EXPECT_EQ((*d)["spanId"].get<std::string>().size(),  16u);
      EXPECT_EQ((*d)["attributes"]["session.id"], (*d)["traceId"]);
     }
  // The read is a true I/O op, so it gets its own span id (a child of the file's
  // transfer span); the close is a marker that maps onto the file span itself,
  // and the disconnect onto the session span.
  EXPECT_NE(rd["spanId"], cl["spanId"]);
  EXPECT_NE(di["spanId"], cl["spanId"]);
}

// Records between two window timing marks are spread linearly across the window they
// fall in, instead of all being stamped with the window boundary.
TEST(Decoder, TStreamInterpolatesRecordTimes)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); },
                   nullptr, false, /*traces=*/true);

  const uint32_t t0 = 1700000000;
  W payload;
  { std::vector<unsigned char> a0(8, 0); a0[0] = 0xe0;     // WINDOW: opens [t0,
    payload.raw(trace(a0, 0, t0)); }                       // ...] at t0
  for (int i = 0; i < 3; i++)                              // 3 reads on file 50
  { auto a0 = u64v(4096);
    payload.raw(trace(a0, 1024, 50)); }
  { std::vector<unsigned char> a0(8, 0); a0[0] = 0xe0;     // WINDOW: closes the
    payload.raw(trace(a0, t0 + 4, t0 + 4)); }              // segment at t0+4
  auto pkt = packet('t', kStod, payload.b);
  dec.Process("h:1", (const char*)pkt.data(), pkt.size());

  ASSERT_EQ(docs.size(), 3u);
  const char* expect[] = {"1700000000000000000",           // t0
                          "1700000002000000000",           // t0 + 2
                          "1700000004000000000"};          // t0 + 4
  for (int i = 0; i < 3; i++)
     {json j = json::parse(docs[i]);
      EXPECT_EQ(j["timeUnixNano"], expect[i]) << docs[i];
     }
}

// The 't'-stream appid marker carries the application id under xrootd.app
// (consistent with the 'i'-stream appinfo mapping).
TEST(Decoder, TraceAppidMapsToXrootdApp)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); },
                   nullptr, false, /*traces=*/true);

  // appid record (disc 0xa0): a 12-byte app id string at bytes [4..15].
  std::vector<unsigned char> rec(16, 0);
  rec[0] = 0xa0;
  const char* app = "myapp";
  std::memcpy(rec.data() + 4, app, std::strlen(app));
  auto pkt = packet('t', kStod, rec);
  dec.Process("h:1", (const char*)pkt.data(), pkt.size());

  ASSERT_EQ(docs.size(), 1u);
  json j = json::parse(docs[0]);
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.io.appid");
  EXPECT_EQ(j["attributes"]["xrootd.app"], "myapp");
}

// A t-stream I/O op must nest under the file's transfer span: with --spans
// it emits its own child span whose parent is the transfer span EmitClose emits,
// so Tempo renders session -> file -> I/O. Cross-check the emitted documents
// rather than recomputing the (internal) keys.
TEST_F(Transfer, TraceRecordsCorrelateWithTransferSpan)
{
  std::vector<std::string> tdocs;
  XrdMonDecode traced([&](const std::string& d){ tdocs.push_back(d); },
                      nullptr, false, /*traces=*/true);
  traced.SetEmitSpans(true);     // also emit companion span documents
  alt = &traced;                 // the feed helpers now target the traced decoder

  feedUserMap();                 // user dictid 7
  feedOpen();                    // file 100 opened by user 7 (populates srv.files)

  // t-stream read on file 100, fed before the close erases the file record.
  { W payload;
    { std::vector<unsigned char> a0(8, 0); a0[0] = 0xe0;   // WINDOW
      payload.raw(trace(a0, 0, (uint32_t)kCloseT)); }
    { auto a0 = u64v(4096);                                // read offset 4096
      payload.raw(trace(a0, 2048, 100)); }                 // len 2048, file 100
    auto pkt = packet('t', kStod, payload.b);
    traced.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }

  // The read yields a log record and its companion span; classify by "kind".
  ASSERT_EQ(tdocs.size(), 2u);
  json rlog, rspan;
  for (const std::string& s : tdocs)
     {json d = json::parse(s);
      if (d.contains("kind")) rspan = d; else rlog = d;
     }
  EXPECT_EQ(rlog["attributes"]["event.name"], "xrootd.io.read");
  EXPECT_EQ(rlog["attributes"]["session.id"], rlog["traceId"]);
  EXPECT_EQ(rspan["name"], "read");
  EXPECT_EQ(rspan["kind"], "SPAN_KIND_SERVER");
  // The log and its span share the same identity.
  EXPECT_EQ(rlog["traceId"], rspan["traceId"]);
  EXPECT_EQ(rlog["spanId"],  rspan["spanId"]);

  // Feed the close: it emits the transfer log and its file-operation span.
  tdocs.clear();
  feedClose();
  json xlog, xspan;
  for (const std::string& s : tdocs)
     {json d = json::parse(s);
      if (d.contains("kind")) xspan = d; else xlog = d;
     }
  ASSERT_EQ(xlog["eventName"], "xrootd.read");
  EXPECT_EQ(xspan["spanId"], xlog["spanId"]);        // the file's transfer span

  // The I/O span nests under the file's transfer span, same session trace.
  EXPECT_EQ(rspan["parentSpanId"], xlog["spanId"]);
  EXPECT_EQ(rspan["traceId"],      xlog["traceId"]);
  EXPECT_NE(rspan["spanId"],       xlog["spanId"]);   // a distinct child span
}

TEST_F(Transfer, AggregatesIntoMetricsRegistry)
{
  // Re-run the open/close/user sequence through a decoder bound to a registry.
  // Mirror production naming: root prefix "xrootd", subsystem "collector", so a
  // bare series name like "io_total" renders as xrootd_collector_*.
  XrdMetrics::Collector collector("xrootd");
  std::string sink;
  XrdMonDecode d([&](const std::string& s){ sink = s; }, nullptr,
                 false, false, false, false, &collector.subsystem("collector"));

  { W body; body.u32(7);
    std::string info = "xroot/alice.1:2@wn.example.org\n";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('u', kStod, pl);
    d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  { W body; body.u32(100); body.u64(123456); body.u32(7);
    std::string lfn = "/store/data/file.root"; body.raw(lfn); body.u8(0);
    auto payload = todRec(kOpenT, 42);
    auto r = rec(1, 0x03, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  { W body; body.u32(100); body.u64(10485760); body.u64(0); body.u64(0);
    body.u32(320); body.u32(0); body.u32(0); body.u16(0); body.u16(0);
    body.u64(0); body.u32(4096); body.u32(1048576);
    body.u32(0); body.u32(0); body.u32(0); body.u32(0);
    auto payload = todRec(kCloseT, 42);
    auto r = rec(0, 0x02, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }

  std::string out;
  XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_io_total{cluster=\"unknown\",server=\"10.0.0.1\",op=\"close\"} 1"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_collector_io_bytes_total{cluster=\"unknown\","
                     "server=\"10.0.0.1\",op=\"read\"} 10485760"),
            std::string::npos);
}

TEST_F(Transfer, AppInfoEnrichesTransfer)
{
  feedUserMap();
  // 'i' (appinfo) map: same descriptor as the user, plus an appinfo body.
  { W body; body.u32(9);
    std::string info = "xroot/alice.123:4@wn.example.org\ntest-app-v1";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('i', kStod, pl);
    dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.app"], "test-app-v1");
  // The 'u' descriptor is decomposed into user.name/protocol/client fields;
  // the raw line itself is not duplicated into the document.
  EXPECT_FALSE(j["attributes"].contains("xrootd.user.raw"));
}

// The app label prefers the 'i'-stream appid over the login's client
// executable, and falls back to "unknown" when the close matched no open (and
// so resolved no identity at all).
TEST(Decoder, AppLabelPrefersAppidOverExecutable)
{
  auto run = [](bool withAppid, const char* execName)
     {XrdMetrics::Collector collector("xrootd");
      XrdMonDecode d([](const std::string&){}, nullptr, false, false, false,
                     false, &collector.subsystem("collector"));
      { W body; body.u32(7);
        std::string info = "xroot/alice.123:4@wn.example.org";
        if (*execName) info += std::string("\n&x=") + execName;
        std::vector<unsigned char> pl = body.b;
        pl.insert(pl.end(), info.begin(), info.end());
        auto pkt = packet('u', kStod, pl);
        d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
      if (withAppid)
         { W body; body.u32(9);
           std::string info = "xroot/alice.123:4@wn.example.org\nreco-2026";
           std::vector<unsigned char> pl = body.b;
           pl.insert(pl.end(), info.begin(), info.end());
           auto pkt = packet('i', kStod, pl);
           d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
      { W body; body.u32(100); body.u64(123456); body.u32(7);
        std::string lfn = "/store/f.root"; body.raw(lfn); body.u8(0);
        auto payload = todRec(kOpenT, 42);
        auto r = rec(1 /*isOpen*/, 0x03, body.b);
        payload.insert(payload.end(), r.begin(), r.end());
        auto pkt = packet('f', kStod, payload);
        d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
      { W body; body.u32(100); body.u64(4096); body.u64(0); body.u64(0);
        auto payload = todRec(kCloseT, 42);
        auto r = rec(0 /*isClose*/, 0, body.b);
        payload.insert(payload.end(), r.begin(), r.end());
        auto pkt = packet('f', kStod, payload);
        d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
      std::string out;
      XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
      return out; };

  EXPECT_NE(run(true, "xrdcp").find(
              "xrootd_collector_app_io_bytes_total{cluster=\"unknown\","
              "app=\"reco-2026\",op=\"read\"} 4096"),
            std::string::npos);
  EXPECT_NE(run(false, "xrdcp").find(
              "xrootd_collector_app_io_bytes_total{cluster=\"unknown\","
              "app=\"xrdcp\",op=\"read\"} 4096"),
            std::string::npos);
  EXPECT_NE(run(false, "").find(
              "xrootd_collector_app_io_bytes_total{cluster=\"unknown\","
              "app=\"unknown\",op=\"read\"} 4096"),
            std::string::npos);
}

// file.path is decomposed into file.name, the semconv file.directory, and
// file.extension (last extension, no leading dot).
TEST_F(Transfer, FileDirectoryDerived)
{
  feedUserMap();
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["file.path"], "/store/data/file.root");
  EXPECT_EQ(j["attributes"]["file.name"], "file.root");
  EXPECT_EQ(j["attributes"]["file.directory"], "/store/data");
  EXPECT_EQ(j["attributes"]["file.extension"], "root");
}

// file.extension is the LAST extension ("gz" for .tar.gz); a dotfile has none.
TEST_F(Transfer, FileExtensionEdgeCases)
{
  auto openClose = [&](uint32_t fileID, const std::string& lfn)
  {
     { W body;
       body.u32(fileID); body.u64(123456); body.u32(7);
       body.raw(lfn); body.u8(0);
       auto payload = todRec(kOpenT, 42);
       auto r = rec(1 /*isOpen*/, 0x01 | 0x02 /*hasLFN|hasRW*/, body.b);
       payload.insert(payload.end(), r.begin(), r.end());
       auto pkt = packet('f', kStod, payload);
       dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
     { W body;
       body.u32(fileID); body.u64(4096); body.u64(0); body.u64(0);
       auto payload = todRec(kCloseT, 42);
       auto r = rec(0 /*isClose*/, 0, body.b);
       payload.insert(payload.end(), r.begin(), r.end());
       auto pkt = packet('f', kStod, payload);
       dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
     return json::parse(lastDoc);
  };

  feedUserMap();
  json tgz = openClose(200, "/store/archive.tar.gz");
  EXPECT_EQ(tgz["attributes"]["file.extension"], "gz");
  json dotfile = openClose(201, "/home/alice/.bashrc");
  EXPECT_FALSE(dotfile["attributes"].contains("file.extension"));
  json noext = openClose(202, "/store/data/README");
  EXPECT_FALSE(noext["attributes"].contains("file.extension"));
}

// A --dataset pattern's first capture group becomes xrootd.dataset.
TEST_F(Transfer, DatasetRegexCaptures)
{
  ASSERT_TRUE(dec.SetDatasetRegex("^/store/([^/]+)/"));
  feedUserMap();
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.dataset"], "data");
}

// A path the pattern does not match gets no dataset attribute.
TEST_F(Transfer, DatasetRegexNoMatchOmitted)
{
  ASSERT_TRUE(dec.SetDatasetRegex("^/eos/([^/]+)/"));
  feedUserMap();
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_FALSE(j["attributes"].contains("xrootd.dataset"));
}

// An uncompilable pattern is rejected; an empty one clears the capture.
TEST(Decoder, DatasetRegexInvalidRejected)
{
  XrdMonDecode dec([](const std::string&){});
  EXPECT_FALSE(dec.SetDatasetRegex("(["));
  EXPECT_TRUE(dec.SetDatasetRegex("^/store/([^/]+)/"));
  EXPECT_TRUE(dec.SetDatasetRegex(""));    // clear
}

/******************************************************************************/
/*                       d o c u m e n t   f i l t e r                        */
/******************************************************************************/

// A tag rule labels the document in place; everything else about it is
// unchanged.
TEST_F(Transfer, FilterTagsMatchingDocument)
{
  std::string err;
  std::size_t r = flt.AddRule("internal");
  ASSERT_TRUE(flt.AddCondition(r, "user", "alice", err)) << err;
  dec.SetFilter(&flt);

  feedUserMap(); feedOpen(); feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.filter.labels"], json::array({"internal"}));
  EXPECT_EQ(j["attributes"]["user.name"], "alice");
  EXPECT_EQ(dec.GetStats().filtered, 0u);
}

// A rule keyed on a field this document does not carry must not fire.
TEST_F(Transfer, FilterLeavesNonMatchingDocumentAlone)
{
  std::string err;
  std::size_t r = flt.AddRule("internal");
  ASSERT_TRUE(flt.AddCondition(r, "authprot", "sss", err)) << err;  // no &p=
  dec.SetFilter(&flt);

  feedUserMap(); feedOpen(); feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_FALSE(j["attributes"].contains("xrootd.filter.labels"));
}

// A drop rule suppresses the document entirely, and says so in the stats.
TEST_F(Transfer, FilterDropsMatchingDocument)
{
  std::string err;
  std::size_t r = flt.AddRule("internal");
  ASSERT_TRUE(flt.AddCondition(r, "user", "alice", err)) << err;
  ASSERT_TRUE(flt.SetAction(r, "drop", err)) << err;
  dec.SetFilter(&flt);

  feedUserMap(); feedOpen(); feedClose();

  EXPECT_TRUE(allDocs.empty());
  EXPECT_EQ(dec.GetStats().filtered, 1u);
  // The close was still decoded and counted: only the output is suppressed.
  EXPECT_EQ(dec.GetStats().closes, 1u);
  EXPECT_EQ(dec.GetStats().docs, 1u);
}

// A tagged document's companion span inherits the label, since the span is
// built from the already-tagged log document.
TEST_F(Transfer, FilterTagIsInheritedByTheCompanionSpan)
{
  std::string err;
  std::size_t r = flt.AddRule("internal");
  ASSERT_TRUE(flt.AddCondition(r, "user", "alice", err)) << err;
  dec.SetFilter(&flt);
  dec.SetEmitSpans(true);

  feedUserMap(); feedOpen(); feedClose();

  ASSERT_EQ(allDocs.size(), 2u);           // the log, then its span
  for (const std::string& d : allDocs)
      {json j = json::parse(d);
       EXPECT_EQ(j["attributes"]["xrootd.filter.labels"],
                 json::array({"internal"})) << d;
      }
  json span = json::parse(allDocs[1]);
  EXPECT_EQ(span["kind"], "SPAN_KIND_SERVER");
}

// Dropping a log document must take its span with it, or a tracing backend is
// left with a parentless child span.
TEST_F(Transfer, FilterDropAlsoDropsTheCompanionSpan)
{
  std::string err;
  std::size_t r = flt.AddRule("internal");
  ASSERT_TRUE(flt.AddCondition(r, "user", "alice", err)) << err;
  ASSERT_TRUE(flt.SetAction(r, "drop", err)) << err;
  dec.SetFilter(&flt);
  dec.SetEmitSpans(true);

  feedUserMap(); feedOpen(); feedClose();

  EXPECT_TRUE(allDocs.empty());
  EXPECT_EQ(dec.GetStats().spans, 0u);
}

// The point of the feature: a dropped document is still fully accounted for in
// the Prometheus series, so sysadmins keep the complete picture of the cluster
// while the document stream is cleaned up.
TEST(Decoder, FilterDoesNotAffectMetrics)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonFilter flt;
  std::string err;
  std::size_t r = flt.AddRule("internal");
  ASSERT_TRUE(flt.AddCondition(r, "user", "alice", err)) << err;
  ASSERT_TRUE(flt.SetAction(r, "drop", err)) << err;

  std::vector<std::string> docs;
  XrdMonDecode d([&](const std::string& s){ docs.push_back(s); }, nullptr,
                 false, false, false, false, &collector.subsystem("collector"));
  d.SetFilter(&flt);

  { W body; body.u32(7);
    std::string info = "xroot/alice.1:2@wn.example.org\n";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('u', kStod, pl);
    d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  { W body; body.u32(100); body.u64(123456); body.u32(7);
    std::string lfn = "/store/data/file.root"; body.raw(lfn); body.u8(0);
    auto payload = todRec(kOpenT, 42);
    auto r2 = rec(1, 0x03, body.b);
    payload.insert(payload.end(), r2.begin(), r2.end());
    auto pkt = packet('f', kStod, payload);
    d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  { W body; body.u32(100); body.u64(10485760); body.u64(0); body.u64(0);
    body.u32(320); body.u32(0); body.u32(0); body.u16(0); body.u16(0);
    body.u64(0); body.u32(4096); body.u32(1048576);
    body.u32(0); body.u32(0); body.u32(0); body.u32(0);
    body.u32(0); body.u32(0); body.u32(0); body.u32(0);
    auto payload = todRec(kCloseT, 42);
    auto r2 = rec(0, 0x02, body.b);
    payload.insert(payload.end(), r2.begin(), r2.end());
    auto pkt = packet('f', kStod, payload);
    d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }

  EXPECT_TRUE(docs.empty());                  // nothing was exported ...
  EXPECT_EQ(d.GetStats().filtered, 1u);
  std::string out;                            // ... but everything was measured
  XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_io_total{cluster=\"unknown\",server=\"10.0.0.1\",op=\"close\"} 1"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_collector_io_bytes_total{cluster=\"unknown\","
                     "server=\"10.0.0.1\",op=\"read\"} 10485760"),
            std::string::npos);
}

// An identity rule must not reach documents that carry no identity: a
// server identification document has no user at all, so `user = *` leaves it alone.
TEST(Decoder, FilterIdentityRuleSparesServerIdent)
{
  XrdMonFilter flt;
  std::string err;
  std::size_t r = flt.AddRule("any-user");
  ASSERT_TRUE(flt.AddCondition(r, "user", "*", err)) << err;
  ASSERT_TRUE(flt.SetAction(r, "drop", err)) << err;

  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetFilter(&flt);

  std::string info = "=/xrootd.4321:99@srv.example.org"
                     "\n&site=T1_DE_KIT&port=1094&inst=manager&pgm=xrootd&ver=v6.1.0";
  W body; body.u32(0);
  std::vector<unsigned char> pl = body.b;
  pl.insert(pl.end(), info.begin(), info.end());
  auto pkt = packet('=', kStod, pl);
  dec.Process("srv:9930", (const char*)pkt.data(), pkt.size());

  ASSERT_EQ(docs.size(), 1u);
  EXPECT_EQ(dec.GetStats().filtered, 0u);
  json j = json::parse(docs[0]);
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.server_ident");
}

// A server-level rule, by contrast, does reach it.
TEST(Decoder, FilterServerRuleDropsServerIdent)
{
  XrdMonFilter flt;
  std::string err;
  std::size_t r = flt.AddRule("no-ident");
  ASSERT_TRUE(flt.AddCondition(r, "event", "xrootd.server_ident", err)) << err;
  ASSERT_TRUE(flt.SetAction(r, "drop", err)) << err;

  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetFilter(&flt);

  std::string info = "=/xrootd.4321:99@srv.example.org\n&site=T1_DE_KIT&pgm=xrootd";
  W body; body.u32(0);
  std::vector<unsigned char> pl = body.b;
  pl.insert(pl.end(), info.begin(), info.end());
  auto pkt = packet('=', kStod, pl);
  dec.Process("srv:9930", (const char*)pkt.data(), pkt.size());

  EXPECT_TRUE(docs.empty());
  EXPECT_EQ(dec.GetStats().filtered, 1u);
}

// The 'i' blob is only emitted when it adds information over the login &y=
// (which is user_agent.original).
TEST_F(Transfer, AppSuppressedWhenEqualToUserAgentOriginal)
{
  { W body; body.u32(7);
    std::string info = "xroot/alice.123:4@wn.example.org\n&R=v5&x=xrdcp"
                       "&y=test-app-v1&I=4";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('u', kStod, pl);
    dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  { W body; body.u32(9);
    std::string info = "xroot/alice.123:4@wn.example.org\ntest-app-v1";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('i', kStod, pl);
    dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["user_agent.original"], "test-app-v1");
  EXPECT_FALSE(j["attributes"].contains("xrootd.app"));   // same as &y=
}

TEST(Decoder, RedirectStreamDecoded)
{
  std::string out;
  XrdMonDecode dec([&](const std::string& d){ out = d; }, nullptr,
                   false, false, false, /*redirects=*/true);

  { W body; body.u32(7);
    std::string info = "xroot/bob.1:2@cli.example.org\n";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('u', kStod, pl);
    dec.Process("mgr:9930", (const char*)pkt.data(), pkt.size()); }

  // r-stream: sID block (REDSID marker + 7 bytes), one redirect record, then
  // the "<host>:<path>" string occupying 4 (Dent) further 8-byte slots.
  W body;
  body.u8(0xf0); for (int i = 0; i < 7; i++) body.u8(0);
  body.u8(0x85); body.u8(4); body.u16(1094); body.u32(7);  // open-read, port, uid
  std::string hp = "host.example:/store/data/f.root";       // 31 chars + NUL = 32
  body.raw(hp); body.u8(0);
  auto pkt = packet('r', kStod, body.b);
  dec.Process("mgr:9930", (const char*)pkt.data(), pkt.size());

  EXPECT_EQ(dec.GetStats().redirs, 1u);
  json j = json::parse(out);
  // A redirect is a concluded-operation report: its own event name, with
  // operation state "Redirected" and the destination under "redirect".
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.redirect");
  EXPECT_EQ(j["attributes"]["xrootd.operation.name"], "open-read");
  EXPECT_EQ(j["attributes"]["xrootd.operation.state"], "Redirected");
  EXPECT_EQ(j["attributes"]["xrootd.redirect.kind"], "remote");
  EXPECT_EQ(j["attributes"]["xrootd.redirect.target.address"], "host.example");
  EXPECT_EQ(j["attributes"]["xrootd.redirect.target.port"], 1094);
  EXPECT_EQ(j["attributes"]["file.path"], "/store/data/f.root");
  EXPECT_EQ(j["attributes"]["user.name"], "bob");
  EXPECT_EQ(j["attributes"]["client.address"], "cli.example.org");
}

TEST_F(Transfer, TokenAndActivityEnrichTransfer)
{
  feedUserMap();
  // 'T' token map: the record has its own dictid, and "Uc" gives the user
  // dictid (7) of the 'u' map.
  { W body; body.u32(9001);
    std::string info = "xroot/alice.123:4@wn.example.org\n"
                       "&Uc=7&s=https://issuer/sub42&n=alice"
                       "&o=atlas&r=production&g=/atlas/prod";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('T', kStod, pl);
    dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  // 'U' user experiment/activity map (SciTags), for the same user.
  { W body; body.u32(9002);
    std::string info = "xroot/alice.123:4@wn.example.org\n&Uc=7&Ec=42&Ac=7";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('U', kStod, pl);
    dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["user.id"], "https://issuer/sub42");
  EXPECT_EQ(j["attributes"]["xrootd.vo"], "atlas");
  EXPECT_EQ(j["attributes"]["user.roles"], json::array({"production"}));
  EXPECT_EQ(j["attributes"]["xrootd.groups"], "/atlas/prod");
  EXPECT_EQ(j["attributes"]["scitags.experiment_id"], 42);
  EXPECT_EQ(j["attributes"]["scitags.activity_id"], 7);

  const XrdMonDecode::Stats& s = dec.GetStats();
  EXPECT_EQ(s.mapTokn, 1u);
  EXPECT_EQ(s.mapUeac, 1u);
}

namespace
{
// Feed a 'U' (SciTags) experiment/activity map for the user dictid 7. The
// record has its own dictid.
void feedActivity(XrdMonDecode& dec, int expId, int actId)
{
   W body; body.u32(9002);
   std::string info = "xroot/alice.123:4@wn.example.org\n&Uc=7&Ec=" +
                      std::to_string(expId) +
                      "&Ac=" + std::to_string(actId);
   std::vector<unsigned char> pl = body.b;
   pl.insert(pl.end(), info.begin(), info.end());
   auto pkt = packet('U', kStod, pl);
   dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());
}

// Write a SciTags registry JSON to a temp file; return its path.
std::string writeScitags(const std::string& name, const std::string& body)
{
   std::string path = tempDir() + name;
   std::ofstream(path) << body;
   return path;
}
}

// With a SciTags registry loaded, the numeric experiment/activity ids are
// additionally mapped to names. The experiment name stands on its own — it is
// deliberately not folded into xrootd.vo, which carries only genuine VO
// information from the token or a VO-bearing auth method.
TEST_F(Transfer, ScitagsRegistryMapsActivityNames)
{
  std::string collector = writeScitags("scitags-map.json",
     R"({"experiments":[{"expId":2,"expName":"atlas","activities":[
         {"activityId":7,"activityName":"production"},
         {"activityId":8,"activityName":"analysis"}]}]})");
  ASSERT_TRUE(dec.LoadScitags(collector));

  feedUserMap();          // descriptor tail has no &o= -> no auth VO, no token
  feedActivity(dec, 2, 7);
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["scitags.experiment_id"], 2);
  EXPECT_EQ(j["attributes"]["scitags.activity_id"], 7);
  EXPECT_EQ(j["attributes"]["scitags.experiment"], "atlas");
  EXPECT_EQ(j["attributes"]["scitags.activity"], "production");
  EXPECT_FALSE(j["attributes"].contains("xrootd.vo"));  // no experiment fallback
}

// A token VO and the SciTags experiment name are independent fields.
TEST_F(Transfer, ScitagsVoYieldsToToken)
{
  std::string collector = writeScitags("scitags-vo.json",
     R"({"experiments":[{"expId":2,"expName":"atlas","activities":[]}]})");
  ASSERT_TRUE(dec.LoadScitags(collector));

  feedUserMap();
  { W body; body.u32(9001);
    std::string info = "xroot/alice.123:4@wn.example.org\n"
                       "&Uc=7&s=sub&o=cms&r=prod";   // token carries VO "cms"
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('T', kStod, pl);
    dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  feedActivity(dec, 2, 7);
  feedOpen();
  feedClose();

  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.vo"], "cms");    // token VO; experiment separate
  EXPECT_EQ(j["attributes"]["scitags.experiment"], "atlas");
}

// Without a registry, only the numeric ids appear (no names, no VO fallback).
TEST_F(Transfer, ScitagsNumericWithoutRegistry)
{
  feedUserMap();
  feedActivity(dec, 2, 7);
  feedOpen();
  feedClose();

  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["scitags.experiment_id"], 2);
  EXPECT_EQ(j["attributes"]["scitags.activity_id"], 7);
  EXPECT_FALSE(j["attributes"].contains("scitags.experiment"));
  EXPECT_FALSE(j["attributes"].contains("scitags.activity"));
  EXPECT_FALSE(j["attributes"].contains("xrootd.vo"));
}

// A missing registry file is reported, leaving numeric ids untouched.
TEST(Decoder, ScitagsMissingFileReturnsFalse)
{
  XrdMonDecode dec([](const std::string&){});
  EXPECT_FALSE(dec.LoadScitags("/nonexistent/scitags.json"));
}

// A background refresh (LoadScitagsJson) swaps the registry whole: a later load
// with the same ids but new names is reflected on subsequent transfers.
TEST_F(Transfer, ScitagsJsonReloadReflectsUpdate)
{
  ASSERT_TRUE(dec.LoadScitagsJson(
     R"({"experiments":[{"expId":2,"expName":"atlas","activities":[
        {"activityId":7,"activityName":"production"}]}]})"));
  ASSERT_TRUE(dec.LoadScitagsJson(           // the published registry changed
     R"({"experiments":[{"expId":2,"expName":"cms","activities":[
        {"activityId":7,"activityName":"analysis"}]}]})"));

  feedUserMap();
  feedActivity(dec, 2, 7);
  feedOpen();
  feedClose();

  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["scitags.experiment"], "cms");
  EXPECT_EQ(j["attributes"]["scitags.activity"], "analysis");
  EXPECT_FALSE(j["attributes"].contains("xrootd.vo"));
}

// A failed re-fetch (unparseable, or no "experiments" array) returns false and
// leaves the previously loaded registry intact.
TEST_F(Transfer, ScitagsJsonBadInputKeepsRegistry)
{
  ASSERT_TRUE(dec.LoadScitagsJson(
     R"({"experiments":[{"expId":2,"expName":"atlas","activities":[
        {"activityId":7,"activityName":"production"}]}]})"));
  EXPECT_FALSE(dec.LoadScitagsJson("not json at all"));
  EXPECT_FALSE(dec.LoadScitagsJson(R"({"no_experiments":true})"));

  feedUserMap();
  feedActivity(dec, 2, 7);
  feedOpen();
  feedClose();

  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["scitags.experiment"], "atlas");   // unchanged
  EXPECT_FALSE(j["attributes"].contains("xrootd.vo"));
}

// Feed a 'u' map for dictid 7 with a custom CGI tail after the descriptor.
static void feedUserMapTail(XrdMonDecode& dec, const std::string& tail)
{
   W body; body.u32(7);
   std::string info = "xroot/alice.123:4@198.51.100.7\n" + tail;
   std::vector<unsigned char> pl = body.b;
   pl.insert(pl.end(), info.begin(), info.end());
   auto pkt = packet('u', kStod, pl);
   dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());
}

TEST_F(Transfer, AuthTailEnrichesTransfer)
{
  // Full auth payload (as built by MonAuth, with the login appinfo appended).
  feedUserMapTail(dec, "&p=gsi&n=alice&h=198.51.100.7&o=atlas&r=production"
                       "&g=/atlas&m=&R=v5.6.1&x=xrdcp&y=&I=4");
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.auth.method"], "gsi");
  EXPECT_EQ(j["attributes"]["xrootd.vo"], "atlas");   // auth-derived VO (no token here)
  EXPECT_EQ(j["attributes"]["user.roles"], json::array({"production"}));
  EXPECT_EQ(j["attributes"]["user_agent.version"], "v5.6.1");
  EXPECT_EQ(j["attributes"]["network.type"], "ipv4");
  EXPECT_EQ(j["attributes"]["user_agent.name"], "xrdcp");   // &x= executable
  EXPECT_EQ(j["attributes"]["user.id"], "alice");           // &n= login DN
  EXPECT_EQ(j["attributes"]["client.address"], "198.51.100.7");
}

// An HTTP(S) session (descriptor prot "https") surfaces the semconv
// url.scheme, with network.protocol.name normalized to "http".
TEST_F(Transfer, HttpSessionGetsUrlScheme)
{
  W body; body.u32(7);
  std::string info = "https/alice.123:4@wn.example.org\n&p=ztn&I=4";
  std::vector<unsigned char> pl = body.b;
  pl.insert(pl.end(), info.begin(), info.end());
  auto pkt = packet('u', kStod, pl);
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["url.scheme"], "https");
  EXPECT_EQ(j["attributes"]["network.protocol.name"], "http");
}

// client.address is name-first (semconv): the server-resolved descriptor host
// wins, and the numeric '&a=' IP is then kept as network.peer.address.
TEST_F(Transfer, ClientNameWinsAddressAndIpBecomesPeer)
{
  W body; body.u32(7);
  std::string info = "xroot/alice.123:4@wn.example.org\n&p=gsi&a=198.51.100.7&I=4";
  std::vector<unsigned char> pl = body.b;
  pl.insert(pl.end(), info.begin(), info.end());
  auto pkt = packet('u', kStod, pl);
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["client.address"], "wn.example.org");
  EXPECT_EQ(j["attributes"]["network.peer.address"], "198.51.100.7");
  EXPECT_FALSE(j["attributes"].contains("xrootd.client.host"));
}

// The auth-CGI &o= is honoured only for methods that can convey a real VO;
// a unix-auth &o= (e.g. a unix group from a custom seclib) is dropped.
TEST_F(Transfer, AuthVoIgnoredForNonVoMethod)
{
  feedUserMapTail(dec, "&p=unix&n=alice&h=198.51.100.7&o=zp&r=&g=zp users"
                       "&m=&R=v5.6.1&x=xrdcp&y=&I=4");
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.auth.method"], "unix");
  EXPECT_FALSE(j["attributes"].contains("xrootd.vo"));    // &o= gated out
  EXPECT_EQ(j["attributes"]["xrootd.groups"], "zp users"); // groups stay
}

// sss registers the entity through a trusted key holder, so its &o= is a VO.
TEST_F(Transfer, AuthVoKeptForSss)
{
  feedUserMapTail(dec, "&p=sss&n=daemon&h=h&o=eos&r=&g=&m=&I=4");
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.vo"], "eos");
}

TEST_F(Transfer, NoAuthLoginAppinfoStillEnriches)
{
  // Without "... auth" the 'u' tail is only the login appinfo (no &p=/&o=).
  feedUserMapTail(dec, "&R=v5.6.1&x=xrdcp&y=&I=6");
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["user_agent.version"], "v5.6.1");
  EXPECT_EQ(j["attributes"]["network.type"], "ipv6");
  EXPECT_FALSE(j["attributes"].contains("xrootd.auth.method"));  // no &p= without auth
  EXPECT_FALSE(j["attributes"].contains("xrootd.vo"));             // no &o= and no token
  EXPECT_FALSE(j["attributes"].contains("xrootd.client.site")); // no &S= -> no client.site
}

TEST_F(Transfer, ClientSiteAdvertised)
{
  // A client that sets XRD_SITE/XRDSITE makes the server append &S= to the
  // login appinfo; the collector surfaces it as client.site.
  feedUserMapTail(dec, "&R=v5.6.1&x=xrdcp&y=&S=CERN-PROD&I=4");
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.client.site"], "CERN-PROD");
  EXPECT_EQ(j["attributes"]["user_agent.version"], "v5.6.1");  // neighbouring fields intact
  EXPECT_EQ(j["attributes"]["user_agent.name"], "xrdcp");
}

// user_agent.name falls back to "xrootd" when only a client release (&R=) is
// known (no &x= executable name).
TEST_F(Transfer, UserAgentNameFallsBackToXrootd)
{
  feedUserMapTail(dec, "&R=v5.6.1&I=4");   // no &x=
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["user_agent.name"], "xrootd");
  EXPECT_EQ(j["attributes"]["user_agent.version"], "v5.6.1");
}

// The auth-reported '&h=' hostname is preferred for client.address (semconv:
// name over IP) when the descriptor '@host' is only an IP literal; the numeric
// address is then kept as network.peer.address.
TEST_F(Transfer, AuthHostNameWinsOverDescriptorIp)
{
  W body; body.u32(7);
  // Descriptor host is an IP; &h= carries a resolved name.
  std::string info = "xroot/alice.123:4@198.51.100.7\n&p=gsi&h=wn.example.org&I=4";
  std::vector<unsigned char> pl = body.b;
  pl.insert(pl.end(), info.begin(), info.end());
  auto pkt = packet('u', kStod, pl);
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["client.address"], "wn.example.org");
  EXPECT_EQ(j["attributes"]["network.peer.address"], "198.51.100.7");
}

// The token's mapped username (&n=) is authoritative over the descriptor's
// unverified unix name for user.name; a login DN (&n=) maps to user.id but the
// token subject (&s=) wins.
TEST_F(Transfer, TokenUsernameAndSubjectWin)
{
  // Descriptor user "alice"; login DN via &n=.
  feedUserMapTail(dec, "&p=gsi&n=/DC=org/CN=alice&I=4");
  { W body; body.u32(9001);
    std::string info = "xroot/alice.123:4@wn.example.org\n"
                       "&Uc=7&s=https://issuer/sub42&n=bob";  // mapped user "bob"
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('T', kStod, pl);
    dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  feedOpen();
  feedClose();

  ASSERT_FALSE(lastDoc.empty());
  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["user.name"], "bob");                 // token wins
  EXPECT_EQ(j["attributes"]["user.id"], "https://issuer/sub42");  // subject wins over DN
}

TEST_F(Transfer, WriteOperationDerived)
{
  feedUserMap();
  feedOpen();
  // Custom close carrying only write bytes -> operation "write".
  W body;
  body.u32(100);                 // fileID
  body.u64(0);                   // Xfr.read
  body.u64(0);                   // Xfr.readv
  body.u64(2097152);             // Xfr.write
  auto payload = todRec(kCloseT, 42);
  auto r = rec(0 /*isClose*/, 0 /*no OPS*/, body.b);
  payload.insert(payload.end(), r.begin(), r.end());
  auto pkt = packet('f', kStod, payload);
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());

  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.operation.name"], "write");
  EXPECT_EQ(j["attributes"]["xrootd.write_bytes"], 2097152);
  EXPECT_EQ(j["eventName"], "xrootd.write");
}

namespace
{
// A close carrying chosen byte totals and recFlag, for the fixture's file 100.
std::vector<unsigned char> closePkt(int64_t rd, int64_t rv, int64_t wr,
                                    uint8_t flag)
{
   W body;
   body.u32(100);              // fileID (matches feedOpen)
   body.u64((uint64_t)rd);     // Xfr.read
   body.u64((uint64_t)rv);     // Xfr.readv
   body.u64((uint64_t)wr);     // Xfr.write
   auto payload = todRec(kCloseT, 42);
   auto r = rec(0 /*isClose*/, flag, body.b);
   payload.insert(payload.end(), r.begin(), r.end());
   return packet('f', kStod, payload);
}
}

// The ops block's readv segment extremes reach the document, so a consumer can
// tell a few large vectored reads from many small ones at the same byte total.
TEST_F(Transfer, ReportsReadvSegmentExtremes)
{
  feedUserMap();
  feedOpen();

  W body;
  body.u32(100);                     // fileID
  body.u64(0);                       // Xfr.read
  body.u64(65536);                   // Xfr.readv
  body.u64(0);                       // Xfr.write
  body.u32(0);                       // read ops
  body.u32(4);                       // readv ops
  body.u32(0);                       // write ops
  body.u16(2); body.u16(17);         // rsMin, rsMax
  body.u64(41);                      // rsegs
  body.u32(0); body.u32(0);          // rdMin, rdMax
  body.u32(1024); body.u32(32768);   // rvMin, rvMax
  body.u32(0); body.u32(0);          // wrMin, wrMax
  auto payload = todRec(kCloseT, 42);
  auto r = rec(0 /*isClose*/, 0x02 /*hasOPS*/, body.b);
  payload.insert(payload.end(), r.begin(), r.end());
  auto pkt = packet('f', kStod, payload);
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());

  json j = json::parse(lastDoc);
  const json& a = j["attributes"];
  EXPECT_EQ(a["xrootd.readv_ops"],       4);
  EXPECT_EQ(a["xrootd.readv_segs"],      41);
  EXPECT_EQ(a["xrootd.readv_segs_min"],  2);
  EXPECT_EQ(a["xrootd.readv_segs_max"],  17);
  EXPECT_EQ(a["xrootd.readv_min"],       1024);
  EXPECT_EQ(a["xrootd.readv_max"],       32768);
  // The server zeroes the pairs whose operation never ran, so they are present
  // as 0/0 rather than absent: every close carries the same field set.
  EXPECT_EQ(a["xrootd.read_min"],  0);
  EXPECT_EQ(a["xrootd.write_max"], 0);
}

// A close reports its raw byte totals and nothing derived from them: whether
// the file moved in its entirety is left to the consumer, which has file.size
// and the counters right here in the document.
TEST_F(Transfer, ReportsRawByteTotalsOnly)
{
  feedUserMap();
  feedOpen();                                  // fsz = 123456
  auto pkt = closePkt(4096, 0, 0, 0);          // read a small slice
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());

  json j = json::parse(lastDoc);
  const json& a = j["attributes"];
  EXPECT_EQ(a["file.size"],            123456);
  EXPECT_EQ(a["xrootd.read_bytes"],    4096);
  EXPECT_EQ(a["xrootd.readv_bytes"],   0);
  EXPECT_EQ(a["xrootd.write_bytes"],   0);
  EXPECT_EQ(a["xrootd.operation.name"], "read");
  EXPECT_FALSE(a.contains("xrootd.transfer.kind"));
  EXPECT_FALSE(a.contains("xrootd.whole_file"));
}

// A disconnect-driven close is flagged, so a consumer can tell an interrupted
// operation from one the client concluded itself.
TEST_F(Transfer, ForcedCloseIsFlagged)
{
  feedUserMap();
  feedOpen();
  auto pkt = closePkt(0, 0, 2097152, 0x01 /*forced*/);
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());

  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.forced_close"], true);
  EXPECT_EQ(j["attributes"]["xrootd.operation.name"], "write");
}

// A close with no matching open carries no file.size and says so, which is what
// a consumer needs to know before comparing bytes against a size.
TEST_F(Transfer, OrphanCloseReportsNoOpen)
{
  auto pkt = closePkt(10485760, 0, 0, 0);      // no preceding open
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());

  json j = json::parse(lastDoc);
  EXPECT_EQ(j["attributes"]["xrootd.open_seen"], false);
  EXPECT_FALSE(j["attributes"].contains("file.size"));
  EXPECT_EQ(j["attributes"]["xrootd.read_bytes"], 10485760);
}

// Opens, closes and -- when the server sends the ops block -- the individual
// requests all land in one series, separated by the operation label.
TEST_F(Transfer, OperationsAggregateIntoIoTotal)
{
  XrdMetrics::Collector collector("xrootd");
  std::string sink;
  XrdMonDecode d([&](const std::string& s){ sink = s; }, nullptr,
                 false, false, false, false, &collector.subsystem("collector"));

  { W body; body.u32(7);
    std::string info = "xroot/alice.1:2@wn.example.org\n";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('u', kStod, pl);
    d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  { W body; body.u32(100); body.u64(123456); body.u32(7);
    std::string lfn = "/store/data/file.root"; body.raw(lfn); body.u8(0);
    auto payload = todRec(kOpenT, 42);
    auto r = rec(1 /*isOpen*/, 0x03, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
  { W body; body.u32(100); body.u64(4096); body.u64(8192); body.u64(0);
    body.u32(3);                   // read ops
    body.u32(2);                   // readv ops
    body.u32(0);                   // write ops
    body.u16(0); body.u16(0);      // rsMin, rsMax
    body.u64(0);                   // rsegs
    body.u32(0); body.u32(0);      // rdMin, rdMax
    body.u32(0); body.u32(0);      // rvMin, rvMax
    body.u32(0); body.u32(0);      // wrMin, wrMax
    auto payload = todRec(kCloseT, 42);
    auto r = rec(0 /*isClose*/, 0x02 /*hasOPS*/, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    d.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }

  std::string out;
  XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  const std::string id  = "{cluster=\"unknown\",server=\"10.0.0.1\"";
  const std::string pfx = "xrootd_collector_io_total" + id;
  EXPECT_NE(out.find(pfx + ",op=\"open\"} 1"),  std::string::npos) << out;
  EXPECT_NE(out.find(pfx + ",op=\"close\"} 1"), std::string::npos) << out;
  EXPECT_NE(out.find(pfx + ",op=\"read\"} 3"),  std::string::npos) << out;
  EXPECT_NE(out.find(pfx + ",op=\"readv\"} 2"), std::string::npos) << out;
  // A write count of zero is not a series: nothing was written.
  EXPECT_EQ(out.find("xrootd_collector_io_total" + id + ",op=\"write\""),
            std::string::npos) << out;

  // Volumes split the same three ways, and come from the xfr block rather than
  // the ops one -- so readv bytes are their own series, not folded into read.
  const std::string bpx = "xrootd_collector_io_bytes_total" + id;
  EXPECT_NE(out.find(bpx + ",op=\"read\"} 4096"),  std::string::npos) << out;
  EXPECT_NE(out.find(bpx + ",op=\"readv\"} 8192"), std::string::npos) << out;
  EXPECT_EQ(out.find(bpx + ",op=\"write\""), std::string::npos) << out;

  // The same volumes attributed to the client application. No server label:
  // app x server is the one product with real cardinality risk, and the login
  // here carries only '&x=', so user_agent.name supplies the name.
  const std::string apx = "xrootd_collector_app_io_bytes_total"
                          "{cluster=\"unknown\",app=\"unknown\"";
  EXPECT_NE(out.find(apx + ",op=\"read\"} 4096"),  std::string::npos) << out;
  EXPECT_NE(out.find(apx + ",op=\"readv\"} 8192"), std::string::npos) << out;

  // Metrics retired with the whole-file classification and with the per-close
  // aggregates, none of which described a whole-file transfer.
  for (const char* gone : {"xrootd_collector_transfers_total",
                           "xrootd_collector_accesses_total",
                           "xrootd_collector_read_bytes_total",
                           "xrootd_collector_write_bytes_total",
                           "xrootd_collector_vo_transfers_total",
                           "xrootd_collector_locality_transfers_total",
                           "xrootd_collector_transfer_size_bytes",
                           "xrootd_collector_transfer_duration_seconds",
                           "xrootd_collector_active_transfers",
                           "xrootd_collector_failed_operations_total"})
      EXPECT_EQ(out.find(gone), std::string::npos) << gone << "\n" << out;
}

// Feed a '=' record so srv.ident.host is populated for the
// LAN/WAN heuristic. The fixture decoder is keyed by ("10.0.0.1:9930", kStod).
static void feedIdent(XrdMonDecode& dec, const std::string& host)
{
   std::string info = "=/xrootd.1:2@" + host +
                      "\n&site=S&port=1094&inst=mgr&pgm=xrootd&ver=v6";
   W body; body.u32(0);
   std::vector<unsigned char> pl = body.b;
   pl.insert(pl.end(), info.begin(), info.end());
   auto pkt = packet('=', kStod, pl);
   dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());
}

// Both metric labels come from the '=' record. Before it, a server is
// an unknown cluster at its source address; after it, the cluster and the
// host of the record. The series under the source address get no more data,
// so the collector removes them: without that, each server leaves a second
// set of series, which a table of the servers shows as a server with no data.
TEST(Decoder, IdentRemovesTheSeriesOfTheSourceAddress)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));

  auto ping = [&]{ auto pkt = packet('Z', kStod, std::vector<unsigned char>(16, 0));
                   dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); };
  auto scrape = [&]{ std::string out;
                     XrdMetrics::PrometheusTextSerializer ser(out);
                     collector.serialize(ser); return out; };

  ping();                              // not identified: 1 packet
  EXPECT_NE(scrape().find("xrootd_collector_packets_total{cluster=\"unknown\","
                          "server=\"10.0.0.1\",stream=\"unknown\",provider=\"\"} 1"),
            std::string::npos) << scrape();

  feedIdent(dec, "srv.example.org");
  ping();                              // identified: 1 packet

  const std::string out = scrape();
  EXPECT_EQ(out.find("server=\"10.0.0.1\""), std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_packets_total{cluster=\"S\","
                     "server=\"srv.example.org\",stream=\"unknown\",provider=\"\"} 1"),
            std::string::npos) << out;
  // The UDP source port never reaches a label. It is the server's ephemeral
  // monitor socket, so keeping it would fork every series on a server restart.
  EXPECT_EQ(out.find("10.0.0.1:9930"), std::string::npos) << out;
}

// Two servers behind one address (two source ports) have the same labels
// before their '=' records. The series stay while one of them has the labels.
TEST(Decoder, IdentKeepsTheSeriesWhichAnotherServerStillHas)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));

  auto pkt = packet('Z', kStod, std::vector<unsigned char>(16, 0));
  dec.Process("10.0.0.1:9931", (const char*)pkt.data(), pkt.size());
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());
  feedIdent(dec, "srv.example.org");   // the server at port 9930 only

  std::string out;
  XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_packets_total{cluster=\"unknown\","
                     "server=\"10.0.0.1\",stream=\"unknown\",provider=\"\"} "),
            std::string::npos) << out;
}

// servers{cluster} answers "how many are reporting", and moves a server
// between clusters when its ident lands. server_info carries the identity that
// would otherwise need a label on every series.
TEST(Decoder, ServersAndInfoPerCluster)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));

  auto ping = [&](const char* from)
     {auto pkt = packet('Z', kStod, std::vector<unsigned char>(16, 0));
      dec.Process(from, (const char*)pkt.data(), pkt.size()); };
  auto scrape = [&]{ std::string out;
                     XrdMetrics::PrometheusTextSerializer ser(out);
                     collector.serialize(ser); return out; };

  ping("10.0.0.1:9930");
  ping("10.0.0.2:9930");
  EXPECT_NE(scrape().find("xrootd_collector_servers{cluster=\"unknown\"} 2"),
            std::string::npos) << scrape();

  feedIdent(dec, "srv.example.org");   // relabels 10.0.0.1 into cluster S
  std::string out = scrape();
  EXPECT_NE(out.find("xrootd_collector_servers{cluster=\"S\"} 1"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_servers{cluster=\"unknown\"} 1"),
            std::string::npos) << out;
  // The identity moves into labels, with the numeric address kept alongside
  // the resolved name so a dashboard can map either way.
  EXPECT_NE(out.find("xrootd_collector_server_info{cluster=\"S\","
                     "server=\"srv.example.org\",ip=\"10.0.0.1\","
                     "instance_name=\"mgr\",program=\"xrootd\","
                     "version=\"v6\"} 1"),
            std::string::npos) << out;
  // Prometheus stamps its own `instance` at scrape time and would rename a
  // collision to exported_instance, so ours must not be called that.
  EXPECT_EQ(out.find("instance=\""), std::string::npos) << out;
  // The WLCG site is not on the wire and is added downstream, so the collector
  // must not invent one: all.sitename names the cluster here.
  EXPECT_EQ(out.find("site=\""), std::string::npos) << out;
}

// A name of only dots is XrdOucSiteName's sanitization of an all-invalid name;
// it carries no more information than an absent one, so it must not become a
// label value of its own.
TEST(Decoder, AllDotClusterIsUnknown)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));

  std::string info = "=/xrootd.1:2@srv.example.org"
                     "\n&site=...&port=1094&inst=mgr&pgm=xrootd&ver=v6";
  W body; body.u32(0);
  std::vector<unsigned char> pl = body.b;
  pl.insert(pl.end(), info.begin(), info.end());
  auto pkt = packet('=', kStod, pl);
  dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size());

  auto z = packet('Z', kStod, std::vector<unsigned char>(16, 0));
  dec.Process("10.0.0.1:9930", (const char*)z.data(), z.size());

  std::string out;
  XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("cluster=\"unknown\",server=\"srv.example.org\""),
            std::string::npos) << out;
  EXPECT_EQ(out.find("cluster=\"...\""), std::string::npos) << out;
}

TEST_F(Transfer, IsLocalWhenSameDomain)
{
  feedIdent(dec, "srv.example.org");   // client is wn.example.org -> same domain
  feedUserMap();
  feedOpen();
  feedClose();

  json j = json::parse(lastDoc);
  ASSERT_TRUE(j["attributes"].contains("xrootd.is_local"));
  EXPECT_EQ(j["attributes"]["xrootd.is_local"], true);
}

TEST_F(Transfer, IsRemoteWhenDifferentDomain)
{
  feedIdent(dec, "srv.other.net");     // different registered domain -> remote
  feedUserMap();
  feedOpen();
  feedClose();

  json j = json::parse(lastDoc);
  ASSERT_TRUE(j["attributes"].contains("xrootd.is_local"));
  EXPECT_EQ(j["attributes"]["xrootd.is_local"], false);
}

TEST_F(Transfer, IsLocalAbsentWithoutServerHost)
{
  // No '=' ident -> server host unknown -> heuristic cannot decide.
  feedUserMap();
  feedOpen();
  feedClose();

  json j = json::parse(lastDoc);
  EXPECT_FALSE(j["attributes"].contains("xrootd.is_local"));
}

namespace
{
// Feed a u/open/close trio from a chosen UDP source so server.* reflects that
// sender (the fixture hardwires 10.0.0.1; loopback needs ::1).
void feedTransferFrom(XrdMonDecode& dec, const std::string& src)
{
  { W body; body.u32(7);
    std::string info = "xroot/alice.123:4@wn.example.org\n";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('u', kStod, pl);
    dec.Process(src, (const char*)pkt.data(), pkt.size()); }
  { W body; body.u32(100); body.u64(123456); body.u32(7);
    std::string lfn = "/store/data/file.root"; body.raw(lfn); body.u8(0);
    auto payload = todRec(kOpenT, 42);
    auto r = rec(1, 0x01 | 0x02, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    dec.Process(src, (const char*)pkt.data(), pkt.size()); }
  { W body; body.u32(100); body.u64(1024); body.u64(0); body.u64(0);
    auto payload = todRec(kCloseT, 42);
    auto r = rec(0, 0, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    dec.Process(src, (const char*)pkt.data(), pkt.size()); }
}
}

// A co-located server reports from the loopback address; the collector should
// substitute a real local identity (the FQDN, or the kernel host name when the
// FQDN is itself a loopback name) rather than emit the literal "::1".
TEST(Decoder, LoopbackServerResolvesToLocalHost)
{
  std::string doc;
  XrdMonDecode dec([&](const std::string& d){ doc = d; });  // resolve on (default)
  feedTransferFrom(dec, "::1:9930");

  ASSERT_FALSE(doc.empty());
  json j = json::parse(doc);
  ASSERT_TRUE(j["resource"].contains("server.address"));  // always usable
  std::string name = j["resource"]["server.address"];
  EXPECT_NE(name, "::1");
  EXPECT_NE(name, "localhost");                   // never a loopback name
  EXPECT_FALSE(j["resource"].contains("host.name"));  // single canonical field
  // When the advertised FQDN is usable, it is the name substituted.
  char* raw = XrdNetUtils::MyHostName(nullptr);   // caller owns the strdup()
  std::string me = raw ? raw : "";
  free(raw);
  if (!me.empty() && me.find(':') == std::string::npos
      && me.compare(0, 9, "localhost") != 0)
     {EXPECT_EQ(name, me);}
}

// With resolution disabled, the loopback source stays numeric.
TEST(Decoder, NoResolveKeepsLoopbackNumeric)
{
  std::string doc;
  XrdMonDecode dec([&](const std::string& d){ doc = d; });
  dec.SetResolveHosts(false);
  feedTransferFrom(dec, "::1:9930");

  json j = json::parse(doc);
  EXPECT_EQ(j["resource"]["server.address"], "::1");
}

namespace
{
// A minimal valid 'u' map packet (dictid + descriptor) with a chosen pseq.
std::vector<unsigned char> userPkt(uint32_t dictid, uint8_t pseq)
{
   W body; body.u32(dictid);
   std::string info = "xroot/u.1:2@h\n";
   std::vector<unsigned char> pl = body.b;
   pl.insert(pl.end(), info.begin(), info.end());
   auto pkt = packet('u', kStod, pl);
   pkt[1] = pseq;        // header pseq is the second byte
   return pkt;
}
}

TEST(Decoder, PacketLossDetected)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  for (uint8_t seq : {0, 1, 3, 4})   // 2 is missing -> one lost packet
     {auto p = userPkt(seq, seq);
      dec.Process("h:1", (const char*)p.data(), p.size());}

  EXPECT_EQ(dec.GetStats().lost, 1u);
  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_packets_lost_total{cluster=\"unknown\",server=\"h\",sequence=\"map+r+t\",provider=\"\"} 1"),
            std::string::npos) << out;
  // packets_total has the stream code of the packets: the four 'u' packets.
  EXPECT_NE(out.find("xrootd_collector_packets_total{cluster=\"unknown\",server=\"h\",stream=\"u\",provider=\"\"} 4"),
            std::string::npos) << out;
}

// The server does NOT stamp one pseq per destination: the f-stream (and each
// g-stream provider) runs its own counter while everything else shares the
// per-destination one. Interleaving two independent counters must not be
// mistaken for loss, and a real gap must be attributed to its stream.
TEST(Decoder, PacketLossTrackedPerStream)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  // An empty (header-only after the TOD-less payload) f-stream packet with a
  // chosen pseq: one 24-byte isTime record keeps it structurally valid.
  auto fstatPkt = [](uint8_t pseq)
     {auto pkt = packet('f', kStod, todRec(kOpenT, 42));
      pkt[1] = pseq;
      return pkt;
     };

  // Interleave the two independent counters, each gap-free: u 0, f 0, u 1,
  // f 1, ... A shared tracker would see 0,0,1,1,2,2 and count phantom gaps.
  for (uint8_t seq : {0, 1, 2, 3})
     {auto u = userPkt(seq, seq);
      dec.Process("h:1", (const char*)u.data(), u.size());
      auto f = fstatPkt(seq);
      dec.Process("h:1", (const char*)f.data(), f.size());}
  EXPECT_EQ(dec.GetStats().lost, 0u);

  // Now a real gap on the f stream only (4 -> 6): attributed to stream "f".
  auto f = fstatPkt(6);
  dec.Process("h:1", (const char*)f.data(), f.size());
  EXPECT_EQ(dec.GetStats().lost, 2u);

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_packets_lost_total{cluster=\"unknown\",server=\"h\",sequence=\"f\",provider=\"\"} 2"),
            std::string::npos) << out;
  // No loss is counted for the sequence which the map messages, the r-stream
  // and the t-stream share.
  EXPECT_EQ(out.find("xrootd_collector_packets_lost_total{cluster=\"unknown\",server=\"h\",sequence=\"map+r+t\""),
            std::string::npos) << out;
  // packets_total is split by stream code: 4 'u' and 5 'f' received.
  EXPECT_NE(out.find("xrootd_collector_packets_total{cluster=\"unknown\",server=\"h\",stream=\"u\",provider=\"\"} 4"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_packets_total{cluster=\"unknown\",server=\"h\",stream=\"f\",provider=\"\"} 5"),
            std::string::npos) << out;
}

// The label "stream" of packets_total is the stream code of the packet
// header, as the monitoring reference names it. The g-stream has the
// provider in a second label.
TEST(Decoder, PacketsAreCountedByTheirStreamCode)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  auto u = userPkt(1, 0);
  dec.Process("h:1", (const char*)u.data(), u.size());
  auto t = packet('t', kStod, std::vector<unsigned char>(16, 0));
  dec.Process("h:1", (const char*)t.data(), t.size());
  auto r = packet('r', kStod, std::vector<unsigned char>(16, 0));
  dec.Process("h:1", (const char*)r.data(), r.size());
  W gs; gs.u32(1700000000); gs.u32(1700000060);
  gs.u64(((uint64_t)'C' << 56) | 7); gs.raw(std::string("{}"));
  auto g = packet('g', kStod, gs.b);
  dec.Process("h:1", (const char*)g.data(), g.size());
  W gt; gt.u32(1700000000); gt.u32(1700000060);
  gt.u64(((uint64_t)'T' << 56) | 7); gt.raw(std::string("{}"));
  auto g2 = packet('g', kStod, gt.b);
  dec.Process("h:1", (const char*)g2.data(), g2.size());

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  const std::string pre = "xrootd_collector_packets_total{cluster=\"unknown\",server=\"h\",";
  EXPECT_NE(out.find(pre + "stream=\"u\",provider=\"\"} 1"), std::string::npos) << out;
  EXPECT_NE(out.find(pre + "stream=\"t\",provider=\"\"} 1"), std::string::npos) << out;
  EXPECT_NE(out.find(pre + "stream=\"r\",provider=\"\"} 1"), std::string::npos) << out;
  EXPECT_NE(out.find(pre + "stream=\"g\",provider=\"pfc\"} 1"), std::string::npos) << out;
  // the provider has the name of its option, tcpmon
  EXPECT_NE(out.find(pre + "stream=\"g\",provider=\"tcpmon\"} 1"), std::string::npos) << out;
  EXPECT_EQ(out.find("stream=\"main\""), std::string::npos) << out;
  EXPECT_EQ(out.find("stream=\"g:"), std::string::npos) << out;
}

// A packet in the JSON form ("send json") counts under its own stream code.
TEST(Decoder, JsonPacketIsCountedByItsStreamCode)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  const std::string ident = "{\"code\":\"=\",\"pseq\":1,\"stod\":"
                          + std::to_string(kStod) + "}\n";
  dec.Process("h:1", ident.data(), (int)ident.size());
  const std::string gj = "{\"code\":\"g\",\"pseq\":1,\"stod\":" + std::to_string(kStod)
        + ",\"sid\":123,\"gs\":{\"type\":\"C\",\"tbeg\":1700000000,"
          "\"tend\":1700000060}}\n{}\n";
  dec.Process("h:1", gj.data(), (int)gj.size());

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  const std::string pre = "xrootd_collector_packets_total{cluster=\"unknown\",server=\"h\",";
  EXPECT_NE(out.find(pre + "stream=\"=\",provider=\"\"} 1"), std::string::npos) << out;
  EXPECT_NE(out.find(pre + "stream=\"g\",provider=\"pfc\"} 1"), std::string::npos) << out;
  EXPECT_EQ(out.find("json"), std::string::npos) << out;
}

// The map messages, the r-stream and the t-stream share one packet sequence
// for each destination (XrdXrootdMonitor::Send). A gap belongs to the
// sequence, not to one stream code.
TEST(Decoder, PacketLossOfTheSharedSequenceHasItsRecordTypes)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  auto u = userPkt(1, 0);
  dec.Process("h:1", (const char*)u.data(), u.size());
  auto t = packet('t', kStod, std::vector<unsigned char>(16, 0));
  t[1] = 1;
  dec.Process("h:1", (const char*)t.data(), t.size());
  auto r = packet('r', kStod, std::vector<unsigned char>(16, 0));
  r[1] = 3;                                  // 2 is missing
  dec.Process("h:1", (const char*)r.data(), r.size());

  EXPECT_EQ(dec.GetStats().lost, 1u);
  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_packets_lost_total{cluster=\"unknown\",server=\"h\","
                     "sequence=\"map+r+t\",provider=\"\"} 1"), std::string::npos) << out;
  EXPECT_EQ(out.find("xrootd_collector_packets_lost_total{cluster=\"unknown\",server=\"h\",stream="),
            std::string::npos) << out;
}

// Each g-stream provider has its own packet sequence.
TEST(Decoder, PacketLossOfAGStreamHasItsProvider)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  for (uint8_t seq : {0, 2})                 // 1 is missing
     {W gs; gs.u32(1700000000); gs.u32(1700000060);
      gs.u64(((uint64_t)'C' << 56) | 7); gs.raw(std::string("{}"));
      auto g = packet('g', kStod, gs.b);
      g[1] = seq;
      dec.Process("h:1", (const char*)g.data(), g.size());
     }

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_packets_lost_total{cluster=\"unknown\",server=\"h\","
                     "sequence=\"g\",provider=\"pfc\"} 1"), std::string::npos) << out;
}

// Malformed packets are counted per stream and reason.
TEST(Decoder, MalformedLabeledByStreamAndReason)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  // A 'u' packet whose plen claims more than the datagram carries.
  auto u = userPkt(1, 0);
  u[2] = 0x40; u[3] = 0;               // plen = 16384 > actual size
  EXPECT_FALSE(dec.Process("h:1", (const char*)u.data(), u.size()));

  // A 't' payload that is not a whole number of 16-byte records.
  std::vector<unsigned char> tr(24, 0); // 1.5 records
  auto t = packet('t', kStod, tr);
  dec.Process("h:1", (const char*)t.data(), t.size());

  // An 'f' packet with an impossible record size.
  W bad; bad.u8(1); bad.u8(0); bad.u16(3); bad.u32(0);  // recSize 3 < 8
  auto f = packet('f', kStod, bad.b);
  dec.Process("h:1", (const char*)f.data(), f.size());

  EXPECT_EQ(dec.GetStats().malformed, 3u);
  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_malformed_packets_total{cluster=\"unknown\",server=\"h\",stream=\"u\",reason=\"bad_plen\"} 1"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_malformed_packets_total{cluster=\"unknown\",server=\"h\",stream=\"t\",reason=\"trailing_bytes\"} 1"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_malformed_packets_total{cluster=\"unknown\",server=\"h\",stream=\"f\",reason=\"bad_record\"} 1"),
            std::string::npos) << out;
}

TEST(Decoder, DictionaryEviction)
{
  XrdMonDecode dec([](const std::string&){});
  dec.SetMaxEntries(10);

  // Feed 100 distinct user dictids; the cap keeps the table bounded.
  for (uint32_t id = 1; id <= 100; id++)
     {auto p = userPkt(id, (uint8_t)id);
      dec.Process("h:1", (const char*)p.data(), p.size());}

  EXPECT_GT(dec.GetStats().evicted, 0u);
}

namespace
{
// Minimal 'u' user map for dictid 7 on a chosen sender.
void feedUser7(XrdMonDecode& dec, const std::string& src)
{
   W body; body.u32(7);
   std::string info = "xroot/alice.1:2@wn.example.org\n";
   std::vector<unsigned char> pl = body.b;
   pl.insert(pl.end(), info.begin(), info.end());
   auto pkt = packet('u', kStod, pl);
   dec.Process(src, (const char*)pkt.data(), pkt.size());
}

// An 'f' open record for a chosen fileID/lfn (user dictid 7).
void feedOpenId(XrdMonDecode& dec, const std::string& src, uint32_t fileID,
                const std::string& lfn)
{
   W body; body.u32(fileID); body.u64(123456); body.u32(7);
   body.raw(lfn); body.u8(0);
   auto payload = todRec(kOpenT, 42);
   auto r = rec(1 /*isOpen*/, 0x01 | 0x02 /*hasLFN|hasRW*/, body.b);
   payload.insert(payload.end(), r.begin(), r.end());
   auto pkt = packet('f', kStod, payload);
   dec.Process(src, (const char*)pkt.data(), pkt.size());
}

// An 'f' isXfr record for a fileID; touches the open.
void feedXfrId(XrdMonDecode& dec, const std::string& src, uint32_t fileID)
{
   W body; body.u32(fileID);
   auto payload = todRec(kCloseT, 42);
   auto r = rec(3 /*isXfr*/, 0, body.b);
   payload.insert(payload.end(), r.begin(), r.end());
   auto pkt = packet('f', kStod, payload);
   dec.Process(src, (const char*)pkt.data(), pkt.size());
}

// An 'f' close record for a fileID (no OPS, minimal byte totals).
void feedCloseId(XrdMonDecode& dec, const std::string& src, uint32_t fileID)
{
   W body; body.u32(fileID); body.u64(1024); body.u64(0); body.u64(0);
   auto payload = todRec(kCloseT, 42);
   auto r = rec(0 /*isClose*/, 0, body.b);
   payload.insert(payload.end(), r.begin(), r.end());
   auto pkt = packet('f', kStod, payload);
   dec.Process(src, (const char*)pkt.data(), pkt.size());
}
}

// A long-lived but still-active open (kept warm by its isXfr records)
// must survive eviction while cold, stranded opens are dropped first.
TEST(Decoder, WarmEntrySurvivesEviction)
{
  std::string doc;
  XrdMonDecode dec([&](const std::string& d){ doc = d; });
  dec.SetMaxBytes(2000);                         // room for ~16 open entries
  feedUser7(dec, "h:1");
  feedOpenId(dec, "h:1", 1, "/warm/file.root");  // the long-lived, active open

  for (uint32_t id = 100; id < 200; id++)        // a flood of cold opens
     {feedOpenId(dec, "h:1", id, "/cold/file.root");
      feedXfrId(dec, "h:1", 1);                   // keep the warm open at the MRU
     }
  EXPECT_GT(dec.GetStats().evicted, 0u);         // the budget was enforced

  feedCloseId(dec, "h:1", 1);                     // the warm open still joins
  json jw = json::parse(doc);
  EXPECT_EQ(jw["attributes"]["xrootd.open_seen"], true);
  EXPECT_EQ(jw["attributes"]["file.path"], "/warm/file.root");

  feedCloseId(dec, "h:1", 100);                   // an early cold open was evicted
  json jc = json::parse(doc);
  EXPECT_EQ(jc["attributes"]["xrootd.open_seen"], false);
}

// The resident state stays within the byte budget no matter how many distinct
// opens arrive without their closes.
TEST(Decoder, MemoryStaysUnderBudget)
{
  XrdMonDecode dec([](const std::string&){});
  dec.SetMaxBytes(4000);
  feedUser7(dec, "h:1");
  for (uint32_t id = 1; id <= 500; id++)
     feedOpenId(dec, "h:1", id, "/store/data/some/long/path/file.root");

  EXPECT_LE(dec.StateWeight(), 4000u);
  EXPECT_GT(dec.GetStats().evicted, 0u);
}

// On the normal path every open is released by its close: with session
// correlation off (the default) resident memory returns to the baseline and
// nothing is evicted.
TEST(Decoder, CloseReleasesMemory)
{
  XrdMonDecode dec([](const std::string&){});   // unbounded, sessions off
  feedUser7(dec, "h:1");
  std::size_t base = dec.StateWeight();        // just the user entry

  for (uint32_t id = 1; id <= 50; id++)
     feedOpenId(dec, "h:1", id, "/store/data/file.root");
  EXPECT_GT(dec.StateWeight(), base);          // opens are charged

  for (uint32_t id = 1; id <= 50; id++)
     feedCloseId(dec, "h:1", id);
  EXPECT_EQ(dec.StateWeight(), base);          // each close releases its open
  EXPECT_EQ(dec.GetStats().evicted, 0u);
}

// With session correlation on, closes fold a bounded record into the user's
// rollup, so resident memory stays bounded by the recent-file cap across many
// open/close cycles (it does not grow without limit).
TEST(Decoder, SessionRollupStaysBounded)
{
  XrdMonDecode dec([](const std::string&){});   // unbounded budget
  dec.SetEmitSessions(true);
  feedUser7(dec, "h:1");

  for (uint32_t id = 1; id <= 80; id++)          // fill past the recent-file cap
     {feedOpenId(dec, "h:1", id, "/store/data/file.root");
      feedCloseId(dec, "h:1", id);}
  std::size_t capped = dec.StateWeight();

  for (uint32_t id = 81; id <= 200; id++)        // many more cycles
     {feedOpenId(dec, "h:1", id, "/store/data/file.root");
      feedCloseId(dec, "h:1", id);}
  EXPECT_LE(dec.StateWeight(), capped);        // capped: no unbounded growth
  EXPECT_EQ(dec.GetStats().evicted, 0u);
}

// An incarnation idle past the server TTL is reclaimed whole; a freshly-seen
// incarnation is left alone.
TEST(Decoder, IdleServerReaped)
{
  XrdMonDecode dec([](const std::string&){});
  dec.SetServerTTL(100);

  feedTransferFrom(dec, "10.0.0.1:9930");         // server A (leaves a user entry)
  EXPECT_GT(dec.StateWeight(), 0u);

  dec.ReapServers(time(nullptr) + 1000);          // A is now well past its TTL
  EXPECT_EQ(dec.GetStats().reaped, 1u);
  EXPECT_EQ(dec.StateWeight(), 0u);             // A's state was reclaimed

  feedTransferFrom(dec, "10.0.0.2:9930");         // server B, just seen
  EXPECT_GT(dec.StateWeight(), 0u);
  dec.ReapServers(time(nullptr));                 // B is fresh -> survives
  EXPECT_EQ(dec.GetStats().reaped, 1u);
  EXPECT_GT(dec.StateWeight(), 0u);
}

// With no budget, no count cap and no TTL, behaviour is unchanged: everything
// is retained and nothing is evicted.
TEST(Decoder, UnboundedKeepsEverything)
{
  XrdMonDecode dec([](const std::string&){});
  for (uint32_t id = 1; id <= 200; id++)
     {auto p = userPkt(id, (uint8_t)id);
      dec.Process("h:1", (const char*)p.data(), p.size());}

  EXPECT_EQ(dec.GetStats().evicted, 0u);
  EXPECT_GT(dec.StateWeight(), 0u);
}

//------------------------------------------------------------------------------
// The RSS control loop behind --max-memory.
//
// Every test here drives a scripted RSS through the injected hook, so none of
// them depends on the real process footprint: the loop's arithmetic is
// exercised at 4 GiB and at 100 MiB without allocating either. The platform
// reader itself is covered separately in XrdMonMemory.cc.
//------------------------------------------------------------------------------

namespace
{
constexpr std::size_t kCap = 1u << 30;          // the 1 GiB --max-memory default

struct MemLoop : ::testing::Test
{
   std::size_t  fakeRss  = 0;
   int          releases = 0;
   time_t       clock    = 1700000000;
   XrdMonDecode dec{[](const std::string&){}};

   void SetUp() override
      {dec.SetMemoryHooks({[this]{return fakeRss;}, [this]{releases++;}});
       dec.SetMaxRss(kCap);
      }

   // Ticks are gated at 15s inside the decoder, so step well past that.
   void tick(int n = 1)
      {for (int i = 0; i < n; i++) {clock += 20; dec.MemoryTick(clock);}}

   // Enough charged state that eviction has something to release. bytesOf()
   // charges the held LFN plus a flat constant, so a long path is the cheap
   // way past the loop's 8 MiB floor: 3000 entries at ~4 KiB is ~12 MiB.
   void fill(uint32_t n = 3000, std::size_t lfnLen = 4096)
      {feedUser7(dec, "h:1");
       std::string lfn = "/store/data/" + std::string(lfnLen, 'x') + ".root";
       for (uint32_t id = 1; id <= n; id++) feedOpenId(dec, "h:1", id, lfn);}

   // Like fill(), but with fresh dictids every call, so repeated use actually
   // grows the charged state. fill() restarts its ids at 1, which takes
   // lruPut's update branch and leaves lruBytes flat -- fine for reaching a
   // holding once, useless for driving demand across a series of ticks.
   uint32_t nextId = 1;
   void grow(uint32_t n, std::size_t lfnLen = 4096)
      {feedUser7(dec, "h:1");
       std::string lfn = "/store/data/" + std::string(lfnLen, 'x') + ".root";
       for (uint32_t i = 0; i < n; i++) feedOpenId(dec, "h:1", nextId++, lfn);}
};
}

// The guard for every pre-existing budget test: without hooks the loop must
// not touch anything, which is what lets SetMaxBytes() stay deterministic.
TEST_F(MemLoop, InertWithoutHooks)
{
  XrdMonDecode bare([](const std::string&){});
  bare.SetMaxRss(kCap);
  std::size_t was = bare.MaxBytes();

  for (int i = 0; i < 5; i++) bare.MemoryTick(clock += 20);

  EXPECT_EQ(bare.MaxBytes(), was);
  EXPECT_EQ(bare.GetStats().evicted, 0u);
}

// Start where the old fixed ceiling was: maxRss/8 is the conservative guess at
// the charged-to-real ratio, and starting there costs at most a minute of
// under-use where starting at the sanity bound would let the state run to the
// cap before the first sample ever looked. It is a starting point now, not a
// ceiling -- ClimbsIntoHeadroom is the other half of that statement.
TEST_F(MemLoop, StartsConservatively)
{
  EXPECT_EQ(dec.MaxBytes(), kCap / 8);
}

// The tick is self-rate-limiting so callers may invoke it every time round
// their loop; without that the budget would fall once per batch.
TEST_F(MemLoop, HonoursTickPeriod)
{
  fill();
  fakeRss = kCap + (256u << 20);
  std::size_t start = dec.MaxBytes();

  dec.MemoryTick(clock += 20);         // acts
  std::size_t after = dec.MaxBytes();
  dec.MemoryTick(clock += 1);          // too soon
  EXPECT_EQ(dec.MaxBytes(), after);
  EXPECT_LT(after, start);
}

// Over the cap: the budget comes down and entries go with it.
TEST_F(MemLoop, ShrinksOnOverage)
{
  fill();
  std::size_t before = dec.MaxBytes();
  std::uint64_t evicted = dec.GetStats().evicted;
  fakeRss = kCap + (256u << 20);

  tick();

  EXPECT_LT(dec.MaxBytes(), before);
  EXPECT_GT(dec.GetStats().evicted, evicted);
}

// The shrink is proportional to the overage, measured from what the state
// actually holds. A step straight to the floor on any overage would be a
// bang-bang controller, and the state would never recover in time to be
// useful. over/4 of an 8 MiB overage is 2 MiB off a ~12 MiB holding.
TEST_F(MemLoop, ShrinkIsProportionalToOverage)
{
  fill();
  std::size_t held = dec.StateWeight();
  ASSERT_GT(held, 10u << 20) << "fixture must build state above the floor";

  fakeRss = kCap + (8u << 20);
  tick();

  std::size_t want = held - (8u << 20)/4;
  EXPECT_GT(dec.MaxBytes(), 8u << 20);          // not slammed to the floor
  EXPECT_NEAR((double)dec.MaxBytes(), (double)want, (double)(1u << 20));
}

// Trimming is not free, and on a healthy collector it must never happen.
TEST_F(MemLoop, TrimsOnlyWhenOverCap)
{
  fill();
  fakeRss = kCap / 2;
  tick(5);
  EXPECT_EQ(releases, 0);

  fakeRss = kCap * 2;
  tick(5);
  EXPECT_EQ(releases, 5);
}

// The refusal to chase memory it does not own. Pinned far over cap, the loop
// must stop at the floor rather than evicting the correlation state away.
TEST_F(MemLoop, NeverGoesBelowFloor)
{
  fill();
  fakeRss = 4ull << 30;

  tick(20);

  EXPECT_EQ(dec.MaxBytes(), 8u << 20);            // exactly the floor
  EXPECT_GT(dec.GetStats().memFloored, 0u);
}

// memFloored means "eviction cannot help", not merely "over cap": a tick that
// actually released something is the loop working, not failing.
TEST_F(MemLoop, FlooredOnlyWhenEvictionCannotHelp)
{
  fill();
  fakeRss = kCap + (64u << 20);

  tick();                                          // evicts: not floored
  EXPECT_GT(dec.GetStats().evicted, 0u);
  EXPECT_EQ(dec.GetStats().memFloored, 0u);

  tick(30);                                        // nothing left to give
  EXPECT_GT(dec.GetStats().memFloored, 0u);
}

// Recovery is additive, monotone and bounded by the sanity ceiling -- but it
// tracks demand rather than proceeding on its own. The budget climbs from what
// the state actually holds, so feeding it is what lets it rise; a decoder left
// idle after a shrink keeps the budget one step above its holding and stops
// there. That is the anti-windup property (DoesNotClimbWhileNotBinding states
// it directly); here it means the filler has to run *during* the climb.
TEST_F(MemLoop, RecoversAsDemandReturns)
{
  fill();
  fakeRss = 4ull << 30;
  tick(20);
  ASSERT_EQ(dec.MaxBytes(), 8u << 20);

  fakeRss = kCap / 2;
  std::size_t prev = dec.MaxBytes();
  for (int i = 0; i < 40; i++)
     {grow(3000);                                 // ~12 MiB of demand per tick
      tick();
      EXPECT_GE(dec.MaxBytes(), prev);             // monotonically non-decreasing
      EXPECT_LE(dec.MaxBytes(), kCap);             // never past the sanity bound
      prev = dec.MaxBytes();}

  // Past the old fixed ceiling, which is the whole point: a 1 GiB cap with RSS
  // steady at half of it has headroom the loop must be willing to use.
  EXPECT_GT(dec.MaxBytes(), kCap / 8);
}

// The other half of the recovery statement: with the state far below its
// budget, the budget is not the binding constraint, and raising it would only
// build an allowance the next burst could fill between two 15s samples. So it
// holds station however much RSS headroom there is.
TEST_F(MemLoop, DoesNotClimbWhileNotBinding)
{
  fill(20, 64);                                    // a few KiB against a 128 MiB
  std::size_t was = dec.MaxBytes();                // budget: nowhere near binding
  fakeRss = kCap / 4;                              // and plenty of headroom

  tick(10);

  EXPECT_EQ(dec.MaxBytes(), was);
  EXPECT_EQ(releases, 0);
}

// The reported bug: a budget pinned at maxRss/8 while RSS sits far below the
// cap, evicting against a limit the operator never asked for. With demand
// pressing and headroom available the budget must rise past that eighth.
TEST_F(MemLoop, ClimbsIntoHeadroom)
{
  fakeRss = kCap / 4;
  for (int i = 0; i < 20; i++) {grow(3000); tick();}

  EXPECT_GT(dec.MaxBytes(), kCap / 8);
  EXPECT_LE(dec.MaxBytes(), kCap);
  EXPECT_EQ(releases, 0);                          // never over the cap
}

// Inside the band the loop does nothing in either direction. Distinct from
// DeadbandHoldsStation, which enters the band from above after a shrink; this
// one never leaves the starting budget.
TEST_F(MemLoop, HoldsStationInsideTheBand)
{
  fill();
  std::size_t was = dec.MaxBytes();
  fakeRss = kCap - (kCap / 16);                    // 93.75%: inside [band, cap]

  tick(10);

  EXPECT_EQ(dec.MaxBytes(), was);
  EXPECT_EQ(releases, 0);
  EXPECT_EQ(dec.GetStats().evicted, 0u);
}

// The safety property behind the head/8 grant, stated executably rather than
// argued in a comment: model RSS at the worst assumed charged-to-real ratio and
// let the state follow the budget wherever it goes. One grant turns into at
// most the remaining headroom, so the approach is geometric and the cap holds.
TEST_F(MemLoop, GrantCannotOvershootTheCap)
{
  constexpr std::size_t base = 64u << 20;          // memory the loop cannot evict
  dec.SetMemoryHooks({[this]{return base + 8 * dec.StateWeight();},
                      [this]{releases++;}});

  for (int i = 0; i < 60; i++) {grow(400); tick();}

  EXPECT_LE(base + 8 * dec.StateWeight(), kCap);
}

// Without a deadband the budget hunts across the cap forever. The budget has
// to be off its ceiling first, or the growth branch is a no-op regardless and
// the test proves nothing.
TEST_F(MemLoop, DeadbandHoldsStation)
{
  fill();
  fakeRss = kCap + (8u << 20);
  tick();                                          // pull it off the ceiling
  std::size_t lowered = dec.MaxBytes();
  ASSERT_LT(lowered, kCap / 8);
  ASSERT_GT(lowered, 8u << 20);                    // and clear of the floor

  fakeRss = kCap - (kCap / 32);                    // under cap, inside the band
  tick(5);

  EXPECT_EQ(dec.MaxBytes(), lowered);              // no creep back
  EXPECT_EQ(releases, 1);                          // and no trimming under cap
}

// A reader returning 0 means "unknown", never "no memory". Treating it as the
// latter would evict everything on a platform with no reader.
TEST_F(MemLoop, IgnoresUnknownRss)
{
  fill();
  std::size_t was = dec.MaxBytes();
  std::uint64_t evicted = dec.GetStats().evicted;
  fakeRss = 0;

  tick(5);

  EXPECT_EQ(dec.MaxBytes(), was);
  EXPECT_EQ(dec.GetStats().evicted, evicted);
  EXPECT_EQ(releases, 0);
}

// Correlation state is all this loop can evict, and on a busy collector the
// output accumulators can be several times its size. Over the cap it asks for
// them back -- which is the only way the cap reaches memory it does not own.
TEST_F(MemLoop, AsksForOtherMemoryBackWhenOverCap)
{
  fill();
  EXPECT_FALSE(dec.TakeMemoryRelease());          // nothing pending yet

  fakeRss = kCap / 2;
  tick(3);
  EXPECT_FALSE(dec.TakeMemoryRelease()) << "asked while comfortably under cap";

  fakeRss = kCap * 2;
  tick();
  EXPECT_TRUE(dec.TakeMemoryRelease());
}

// Reading the request clears it, so one control tick costs one extra flush and
// a sustained overage does not turn every pass round the serializer loop into
// a POST of whatever happens to have accumulated.
TEST_F(MemLoop, TheReleaseRequestIsOneShot)
{
  fill();
  fakeRss = kCap * 2;

  tick();
  ASSERT_TRUE(dec.TakeMemoryRelease());
  EXPECT_FALSE(dec.TakeMemoryRelease());          // consumed

  dec.MemoryTick(clock += 1);                     // inside the tick period
  EXPECT_FALSE(dec.TakeMemoryRelease());

  tick();                                         // next control tick, still over
  EXPECT_TRUE(dec.TakeMemoryRelease());
}

// --max-memory 0 keeps meaning unbounded.
TEST_F(MemLoop, ZeroCapDisablesLoop)
{
  dec.SetMaxRss(0);
  fill();
  fakeRss = 8ull << 30;

  tick(5);

  EXPECT_EQ(dec.MaxBytes(), 0u);
  EXPECT_EQ(dec.GetStats().evicted, 0u);
  EXPECT_EQ(releases, 0);
}

// StateEntries() is what the dashboards now discover collectors by, so it has
// to track the live entry count rather than a high-water mark.
TEST(Decoder, StateEntriesTracksLru)
{
  XrdMonDecode dec([](const std::string&){});
  EXPECT_EQ(dec.StateEntries(), 0u);

  feedUser7(dec, "h:1");
  std::size_t base = dec.StateEntries();
  EXPECT_GT(base, 0u);

  for (uint32_t id = 1; id <= 10; id++)
     feedOpenId(dec, "h:1", id, "/store/data/f.root");
  EXPECT_EQ(dec.StateEntries(), base + 10);

  for (uint32_t id = 1; id <= 10; id++) feedCloseId(dec, "h:1", id);
  EXPECT_EQ(dec.StateEntries(), base);

  dec.SetServerTTL(1);
  dec.ReapServers(time(nullptr) + 10000);
  EXPECT_EQ(dec.StateEntries(), 0u);
}

//------------------------------------------------------------------------------
// With --metrics-port the exporter thread reads the decoder while the
// serializer thread mutates it. The two tests below reproduce that shape. They
// pass either way in an ordinary build -- what they are for is
// ThreadSanitizer, for which the unsynchronised read used to be the only
// finding in the collector. Run them under
// `ctest -V -S test.cmake -DSANITIZE=thread`.
//------------------------------------------------------------------------------

namespace
{
// The reads have to be made the way XrdMetrics::ObservedFamily makes them:
// through a std::function, with the results consumed.
//
// The indirection is not decoration. Read the decoder directly from a loop
// here and an optimizing compiler, entitled to assume no data race, hoists the
// load out of the loop or drops it as dead -- there is then no second access
// left for ThreadSanitizer to pair, and the test silently proves nothing. That
// was measured, not guessed: a version doing plain `(void)dec.StateEntries()`
// stayed clean under TSAN with the race deliberately restored.
struct Scraper
{
   std::vector<std::function<std::uint64_t()>> readers;
   std::atomic<bool>          stop{false};
   std::atomic<std::uint64_t> scrapes{0};
   std::atomic<std::uint64_t> sink{0};
   std::thread                th;

   void start()
      {th = std::thread([this]
          {while (!stop.load(std::memory_order_relaxed))
              {std::uint64_t acc = 0;
               for (auto& r : readers) acc += r();
               sink.fetch_add(acc, std::memory_order_relaxed);
               scrapes.fetch_add(1, std::memory_order_relaxed);
              }
          });}

   void join() {stop = true; th.join();}
};
}

TEST(Decoder, ExporterMayReadWhileTheDecoderRuns)
{
  constexpr uint32_t kFiles = 400;

  std::size_t  fakeRss = 0;
  XrdMonDecode dec([](const std::string&){});
  // Hooked and capped, so the control loop rewrites maxBytes underneath the
  // reader too -- MaxBytes() races the same way StateEntries() does.
  dec.SetMemoryHooks({[&]{return fakeRss;}, []{}});
  dec.SetMaxRss(1u << 30);

  feedUser7(dec, "h:1");
  const std::size_t base = dec.StateEntries();

  Scraper sc;
  sc.readers = {[&]{return (std::uint64_t)dec.StateEntries();},
                [&]{return (std::uint64_t)dec.StateWeight();},
                [&]{return (std::uint64_t)dec.MaxBytes();},
                [&]{return (std::uint64_t)dec.GetStats().docs;},
                [&]{return (std::uint64_t)dec.GetStats().packets;},
                [&]{return (std::uint64_t)dec.GetStats().evicted;}};
  sc.start();

  time_t clock = 1700000000;
  for (uint32_t id = 1; id <= kFiles; id++)
     {feedOpenId(dec, "h:1", id, "/store/data/f.root");
      feedCloseId(dec, "h:1", id);
      // One overage knocks the budget to its floor; every tick after it is
      // under cap and climbs back, so maxBytes is rewritten throughout.
      fakeRss = id == 1 ? (2ull << 30) : (1u << 28);
      dec.MemoryTick(clock += 20);
     }

  sc.join();

  EXPECT_GT(sc.scrapes.load(), 0u) << "the reader never ran; nothing was proved";
  EXPECT_EQ(dec.GetStats().closes, kFiles);
  EXPECT_EQ(dec.GetStats().docs, kFiles);
  EXPECT_EQ(dec.StateEntries(), base);        // every open was closed again
}

// Promotion to most-recently-used is a same-list splice, across which
// libstdc++ still updates the list's size counter (stl_list.h:1682-1683, both
// outside the `this != &x` guard) -- the hottest operation in the decoder
// writing the very word the exporter reads, for a value that cannot change.
// An optimizing build happens to fold that +1/-1 pair away, so this is the
// invariant rather than the sanitizer talking: the count stays put under pure
// promotion, which is what keeps the mirror out of Touch().
TEST(Decoder, PromotingAnEntryDoesNotDisturbTheEntryCount)
{
  XrdMonDecode dec([](const std::string&){});
  feedUser7(dec, "h:1");
  for (uint32_t id = 1; id <= 8; id++)
      feedOpenId(dec, "h:1", id, "/store/data/f.root");
  const std::size_t held = dec.StateEntries();
  ASSERT_GT(held, 0u);

  std::atomic<std::size_t> lo{std::numeric_limits<std::size_t>::max()};
  std::atomic<std::size_t> hi{0};

  Scraper sc;
  sc.readers = {[&]
     {std::size_t n = dec.StateEntries();
      if (n < lo.load(std::memory_order_relaxed)) lo = n;
      if (n > hi.load(std::memory_order_relaxed)) hi = n;
      return (std::uint64_t)n;}};
  sc.start();

  for (int i = 0; i < 50000; i++) feedUser7(dec, "h:1");   // nothing but Touch

  sc.join();

  ASSERT_GT(sc.scrapes.load(), 0u);
  EXPECT_EQ(lo.load(), held) << "the entry count dipped while only promoting";
  EXPECT_EQ(hi.load(), held) << "the entry count rose while only promoting";
  EXPECT_EQ(dec.StateEntries(), held);
}

//------------------------------------------------------------------------------
// Monitoring payloads that are not valid UTF-8. XRootD carries path and
// identity bytes verbatim, so a file named in Latin-1 reaches the decoder as
// bytes JSON cannot represent. They used to abort the process; they must now
// cost one repaired field and a counter.
//------------------------------------------------------------------------------

namespace
{
const char* const kFFFD = "\xef\xbf\xbd";       // U+FFFD, what a bad byte becomes

// "/store/user/jérôme/data.root" as a Latin-1 filesystem would hand it over.
const std::string kLatin1Lfn = "/store/user/j\xe9r\xf4me/data.root";
const std::string kRepairedLfn =
   std::string("/store/user/j") + kFFFD + "r" + kFFFD + "me/data.root";
}

TEST(Decoder, PoisonedLfnStillYieldsADocument)
{
  std::string doc;
  XrdMonDecode dec([&](const std::string& d){doc = d;});

  feedUser7(dec, "h:1");
  feedOpenId(dec, "h:1", 1, kLatin1Lfn);
  feedCloseId(dec, "h:1", 1);

  ASSERT_FALSE(doc.empty()) << "the document was lost, not repaired";
  json j = json::parse(doc);                        // and it is parseable JSON
  EXPECT_EQ(j["attributes"]["file.path"], kRepairedLfn);
  EXPECT_EQ(j["attributes"]["file.name"], std::string("data.root"));
  EXPECT_EQ(dec.GetStats().docs, 1u);
  EXPECT_EQ(dec.GetStats().badUtf8, 1u);            // the LFN, once
}

TEST(Decoder, PoisonedUserDescriptorKeepsTheRestOfTheIdentity)
{
  std::string doc;
  XrdMonDecode dec([&](const std::string& d){doc = d;});

  // The user name carries the bad bytes; protocol, host and the CGI tail
  // around it must come through untouched.
  W body; body.u32(7);
  const std::string info =
     "xroot/ren\xe9.1:2@wn.example.org\n&p=gsi&o=atlas&x=root";
  std::vector<unsigned char> pl = body.b;
  pl.insert(pl.end(), info.begin(), info.end());
  auto pkt = packet('u', kStod, pl);
  dec.Process("h:1", (const char*)pkt.data(), pkt.size());

  feedOpenId(dec, "h:1", 1, "/store/data/f.root");
  feedCloseId(dec, "h:1", 1);

  ASSERT_FALSE(doc.empty());
  json j = json::parse(doc);
  EXPECT_EQ(j["attributes"]["user.name"], std::string("ren") + kFFFD);
  EXPECT_EQ(j["attributes"]["client.address"], "wn.example.org");
  EXPECT_EQ(j["attributes"]["network.protocol.name"], "xroot");
  EXPECT_EQ(j["attributes"]["xrootd.vo"], "atlas");
  EXPECT_EQ(j["attributes"]["user_agent.name"], "root");
  EXPECT_EQ(dec.GetStats().badUtf8, 1u);   // the whole record, scrubbed once
}

// An lfn with a bad encoding is repaired, and the error block before it is
// still decoded.
TEST(Decoder, FailedOpenWithAPoisonedLfnKeepsItsError)
{
  std::string doc;
  XrdMonDecode dec([&](const std::string& d){doc = d;});
  feedUser7(dec, "h:1");

  auto payload = todRec(kCloseT, 42);
  auto r = isErrorRec(200, 3010 /*kXR_NotAuthorized*/, 7, kLatin1Lfn);
  payload.insert(payload.end(), r.begin(), r.end());
  auto pkt = packet('f', kStod, payload);
  dec.Process("h:1", (const char*)pkt.data(), pkt.size());

  ASSERT_FALSE(doc.empty());
  json j = json::parse(doc);
  EXPECT_EQ(j["attributes"]["file.path"], kRepairedLfn);
  EXPECT_EQ(j["attributes"]["xrootd.error.code"], 3010);
  EXPECT_EQ(j["attributes"]["xrootd.operation.name"], "open");
  EXPECT_EQ(dec.GetStats().failed, 1u);
}

TEST(Decoder, FrmStageAndPurge)
{
  XrdMetrics::Collector collector("xrootd");
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); }, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  auto frm = [&](char code, const std::string& info)
     {W body; body.u32(0);                // dictid is 0 for x/p
      std::vector<unsigned char> pl = body.b;
      pl.insert(pl.end(), info.begin(), info.end());
      auto pkt = packet(code, kStod, pl);
      dec.Process("h:1", (const char*)pkt.data(), pkt.size());};

  frm('x', "xroot/alice.1:2@wn.example.org\n/store/data/f.root");
  frm('p', "xroot/alice.1:2@wn.example.org\n/store/data/f.root"
           "\n&tod=1700000000&sz=1048576&at=1&ct=2&mt=3&fn=l");

  ASSERT_EQ(docs.size(), 2u);
  json x = json::parse(docs[0]);
  EXPECT_EQ(x["attributes"]["event.name"], "xrootd.frm");
  EXPECT_EQ(x["attributes"]["xrootd.operation.name"], "transfer");
  EXPECT_EQ(x["attributes"]["user.name"], "alice");
  EXPECT_EQ(x["attributes"]["file.path"], "/store/data/f.root");
  json p = json::parse(docs[1]);
  EXPECT_EQ(p["attributes"]["xrootd.operation.name"], "purge");
  EXPECT_EQ(p["attributes"]["file.size"], 1048576);
  EXPECT_EQ(dec.GetStats().frmEvents, 2u);

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_frm_events_total{cluster=\"unknown\",server=\"h\",op=\"purge\"} 1"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_frm_purge_bytes_total{cluster=\"unknown\",server=\"h\"} 1048576"),
            std::string::npos) << out;
}

TEST(Decoder, SessionDiscAndFilesOpenGauge)
{
  XrdMetrics::Collector collector("xrootd");
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); }, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));
  dec.SetEmitSessions(true);

  // 'u' user map: dictid 7 -> bob.
  { W body; body.u32(7);
    std::string info = "xroot/bob.1:2@cli.example.org\n";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('u', kStod, pl);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  // f-packet: an open (file 100) then a disconnect for user 7.
  { W body; body.u32(100); body.u64(123456); body.u32(7);
    std::string lfn = "/store/f.root"; body.raw(lfn); body.u8(0);
    auto payload = todRec(kOpenT, 42);
    auto r = rec(1 /*isOpen*/, 0x03 /*hasLFN|hasRW*/, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    W disc; disc.u32(7);                       // userID in the Hdr union
    auto dr = rec(4 /*isDisc*/, 0, disc.b);
    payload.insert(payload.end(), dr.begin(), dr.end());
    auto pkt = packet('f', kStod, payload);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  ASSERT_EQ(docs.size(), 1u);                  // the session document
  json j = json::parse(docs[0]);
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.session");
  EXPECT_EQ(j["attributes"]["user.name"], "bob");
  EXPECT_EQ(j["attributes"]["client.address"], "cli.example.org");
  // The file was opened but never closed, so the session rollup counts no files.
  ASSERT_TRUE(j["attributes"].contains("xrootd.session.files"));
  EXPECT_EQ(j["attributes"]["xrootd.session.files"], 0);
  EXPECT_FALSE(j["attributes"].contains("xrootd.session.recent_files"));
  EXPECT_EQ(dec.GetStats().discs, 1u);

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_sessions_total{cluster=\"unknown\",server=\"h\"} 1"),
            std::string::npos) << out;
  // The file was opened but its close was never seen; the server reports a
  // session's closes before its disconnect, so the disconnect sweeps the
  // leaked open out of the table instead of inflating the gauge forever.
  EXPECT_NE(out.find("xrootd_collector_files_open{cluster=\"unknown\",server=\"h\"} 0"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_stale_opens_total{cluster=\"unknown\",server=\"h\"} 1"),
            std::string::npos) << out;
  EXPECT_EQ(dec.GetStats().staleOpens, 1u);
  // The session opened and closed within this test, so nothing is live.
  EXPECT_NE(out.find("xrootd_collector_sessions_open{cluster=\"unknown\",server=\"h\"} 0"),
            std::string::npos) << out;
  // One observation, whatever its bucket.
  EXPECT_NE(out.find("xrootd_collector_session_duration_seconds_count"
                     "{cluster=\"unknown\"} 1"),
            std::string::npos) << out;
}

// sessions_open must count sessions, not user-dictionary entries. The entry
// outlives the disconnect (a straggling close still resolves its identity
// against it), so users.size() would never come back down.
TEST(Decoder, SessionsOpenTracksLiveSessionsOnly)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));
  dec.SetEmitSessions(true);

  auto userMap = [&](uint32_t dictid, const char* who)
     {W body; body.u32(dictid);
      std::string info = std::string("xroot/") + who + ".1:2@cli.example.org\n";
      std::vector<unsigned char> pl = body.b;
      pl.insert(pl.end(), info.begin(), info.end());
      auto pkt = packet('u', kStod, pl);
      dec.Process("h:1", (const char*)pkt.data(), pkt.size()); };
  auto disconnect = [&](uint32_t dictid)
     {auto payload = todRec(kOpenT, 42);
      W d; d.u32(dictid);
      auto dr = rec(4 /*isDisc*/, 0, d.b);
      payload.insert(payload.end(), dr.begin(), dr.end());
      auto pkt = packet('f', kStod, payload);
      dec.Process("h:1", (const char*)pkt.data(), pkt.size()); };
  auto gauge = [&]{
      std::string out;
      XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
      auto at = out.find("xrootd_collector_sessions_open"
                         "{cluster=\"unknown\",server=\"h\"} ");
      EXPECT_NE(at, std::string::npos) << out;
      return out.substr(at, out.find('\n', at) - at); };

  userMap(7, "bob");
  userMap(8, "eve");
  EXPECT_EQ(gauge().back(), '2');
  // A re-sent 'u' map for a live session is a retransmit, not a new session.
  userMap(7, "bob");
  EXPECT_EQ(gauge().back(), '2');
  disconnect(7);
  EXPECT_EQ(gauge().back(), '1');
  // A duplicated disconnect datagram must not decrement twice.
  disconnect(7);
  EXPECT_EQ(gauge().back(), '1');
  // Nor may a duplicated 'u' map resurrect the session it already reported as
  // gone. The server never reuses a dictid within an incarnation -- every
  // MAPUSER emission path takes a fresh id from the monotonic
  // XrdXrootdMonitor::GetDictID, and a restart makes a new incarnation -- so a
  // repeat is a duplicated datagram, not a new client. Counting it as one
  // added a session that had already left and could never leave again, because
  // its real disconnect was behind it.
  userMap(7, "carol");
  EXPECT_EQ(gauge().back(), '1');
  disconnect(8);
  EXPECT_EQ(gauge().back(), '0');
}

// The session document and its root span begin at the login (the 'u' map
// record's arrival, sent by the server at connect time), not at the first
// file close, so the trace covers the whole session.
//
// The collector clock is driven explicitly: the login is stamped when the 'u'
// map is decoded and the rest of the session arrives over the following minute,
// which is what lets the login be the earliest thing known about the session.
// Decoding the whole session in one instant (as a test without a clock does)
// leaves the collector unable to tell the login from the first activity, and it
// then reports the tighter of the two -- see SessionStartsAtFirstActivity.
TEST(Decoder, SessionStartsAtLogin)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);
  dec.SetEmitSpans(true);

  const time_t now = time(nullptr);   // login stamped on the map's arrival
  time_t clock = now;
  dec.SetClock([&]{ return clock; });

  { W body; body.u32(7);
    std::string info = "xroot/bob.1:2@cli.example.org\n";
    std::vector<unsigned char> pl = body.b;
    pl.insert(pl.end(), info.begin(), info.end());
    auto pkt = packet('u', kStod, pl);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  // Open at now+10, close at now+30 (folds into the session), disc at now+60,
  // each packet arriving when its window ends (server and collector agree).
  clock = now + 10;
  { W body; body.u32(100); body.u64(1000); body.u32(7);
    std::string lfn = "/store/f.root"; body.raw(lfn); body.u8(0);
    auto payload = todRec((int32_t)(now + 10), 42);
    auto r = rec(1 /*isOpen*/, 0x03, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }
  clock = now + 30;
  { W body; body.u32(100); body.u64(1000); body.u64(0); body.u64(0);
    auto payload = todRec((int32_t)(now + 30), 42);
    auto r = rec(0 /*isClose*/, 0, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }
  clock = now + 60;
  { W disc; disc.u32(7);
    auto payload = todRec((int32_t)(now + 60), 42);
    auto dr = rec(4 /*isDisc*/, 0, disc.b);
    payload.insert(payload.end(), dr.begin(), dr.end());
    auto pkt = packet('f', kStod, payload);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  json sess, span;
  bool haveSess = false, haveSpan = false;
  for (const auto& d : docs)
     {json x = json::parse(d);
      if (x.contains("kind") && x["name"] == "session")
         {span = x; haveSpan = true;}
      else if (x.contains("severityText")
           &&  x["attributes"].value("event.name", std::string())
               == "xrootd.session") {sess = x; haveSess = true;}
     }
  ASSERT_TRUE(haveSess);
  ASSERT_TRUE(haveSpan);

  // Duration spans login -> disconnect (60s), not first close -> last close
  // (which would be 0 here: only one close was folded), nor first open ->
  // disconnect (50s), and the document says which of those it is.
  EXPECT_EQ(sess["attributes"]["xrootd.session.start_time"], isoOf(now));
  EXPECT_EQ(sess["attributes"]["xrootd.session.duration"].get<double>(), 60.0);
  EXPECT_EQ(sess["attributes"]["xrootd.session.end_time"], isoOf(now + 60));
  EXPECT_EQ(sess["attributes"]["xrootd.session.start_time_source"], "connect");

  // The root span covers the same login -> disconnect range.
  uint64_t sBeg = std::stoull(span["startTimeUnixNano"].get<std::string>());
  uint64_t sEnd = std::stoull(span["endTimeUnixNano"].get<std::string>());
  EXPECT_EQ(sEnd, (uint64_t)(now + 60) * 1000000000ULL);
  EXPECT_EQ(sBeg, (uint64_t)now * 1000000000ULL);
}

namespace {
// Defined with the other session helpers below (same anonymous namespace).
void feedUserN(XrdMonDecode& dec, const std::string& src, uint32_t dictid);

// Pull the session log document (not its span) out of a decoder's output.
json sessionDoc(const std::vector<std::string>& docs)
{
   for (const auto& d : docs)
      {json x = json::parse(d);
       if (!x.contains("kind") && x.contains("attributes")
       &&  x["attributes"].value("event.name", std::string()) == "xrootd.session")
          return x;
      }
   return json();
}

// The session span (the trace root), which carries the same resolved bounds.
json sessionSpan(const std::vector<std::string>& docs)
{
   for (const auto& d : docs)
      {json x = json::parse(d);
       if (x.contains("kind") && x.value("name", std::string()) == "session")
          return x;
      }
   return json();
}

// One 'f' packet: a TOD window ending at `win` followed by `body` records.
void feedF(XrdMonDecode& dec, const std::string& src, int32_t win,
           const std::vector<unsigned char>& body)
{
   auto payload = todRec(win, 42);
   payload.insert(payload.end(), body.begin(), body.end());
   auto pkt = packet('f', kStod, payload);
   dec.Process(src, (const char*)pkt.data(), pkt.size());
}

std::vector<unsigned char> openRec(uint32_t fileID, uint32_t user,
                                   const std::string& lfn)
{
   W b; b.u32(fileID); b.u64(1000); b.u32(user); b.raw(lfn); b.u8(0);
   return rec(1 /*isOpen*/, 0x03, b.b);
}

std::vector<unsigned char> closeRec(uint32_t fileID)
{
   W b; b.u32(fileID); b.u64(1000); b.u64(0); b.u64(0);
   return rec(0 /*isClose*/, 0, b.b);
}

std::vector<unsigned char> discRec(uint32_t user)
{
   W b; b.u32(user);
   return rec(4 /*isDisc*/, 0, b.b);
}
}

// The reported failure: the collector's clock runs far ahead of the reporting
// server's and the session closed no files, so the login stamp used to be
// discarded outright and the document went out with no start time at all (and
// the root span with no startTimeUnixNano, which is not a valid OTLP span).
// The login is now translated into the server's clock instead of being dropped.
TEST(Decoder, SessionStartTimeAlwaysPresent)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);
  dec.SetEmitSpans(true);

  feedUserN(dec, "h:1", 7);            // stamped on the real (2020s) clock
  feedF(dec, "h:1", kOpenT, discRec(7));   // server windows back in 2023

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  const json& a = j["attributes"];
  ASSERT_TRUE(a.contains("xrootd.session.start_time")) << j.dump();
  ASSERT_TRUE(a.contains("xrootd.session.end_time"));
  ASSERT_TRUE(a.contains("xrootd.session.duration"));
  EXPECT_GE(a["xrootd.session.duration"].get<double>(), 0.0);
  // The login lands on the server's clock, not two years into its future.
  EXPECT_EQ(a["xrootd.session.start_time"], isoOf(kOpenT));
  EXPECT_EQ(a["xrootd.session.start_time_source"], "connect");

  json sp = sessionSpan(docs);
  ASSERT_FALSE(sp.is_null());
  ASSERT_TRUE(sp.contains("startTimeUnixNano")) << sp.dump();
  EXPECT_LE(std::stoull(sp["startTimeUnixNano"].get<std::string>()),
            std::stoull(sp["endTimeUnixNano"].get<std::string>()));
}

// A disconnect for a dictid whose 'u' map was never seen (lost datagram, user
// monitoring off, entry evicted) still yields a complete session document: the
// rollup reads as zero rather than the whole xrootd.session.* block vanishing,
// and the start falls back to the disconnect itself.
TEST(Decoder, SessionSurvivesLostUserMap)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);
  dec.SetEmitSpans(true);

  feedF(dec, "h:1", kCloseT, discRec(7));   // no 'u' map for dictid 7

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  const json& a = j["attributes"];
  EXPECT_EQ(a["xrootd.session.files"], 0);
  EXPECT_EQ(a["xrootd.session.reads"],  0);
  EXPECT_EQ(a["xrootd.session.writes"], 0);
  EXPECT_EQ(a["xrootd.session.start_time"], isoOf(kCloseT));
  EXPECT_EQ(a["xrootd.session.end_time"],   isoOf(kCloseT));
  EXPECT_EQ(a["xrootd.session.duration"].get<double>(), 0.0);
  EXPECT_EQ(a["xrootd.session.start_time_source"], "disconnect");

  ASSERT_TRUE(sessionSpan(docs).contains("startTimeUnixNano"));
}

// When the login stamp is not the earliest thing known about a session, the
// first *activity* dates it -- and that is the open, not the close: an open
// precedes its close by the whole transfer.
TEST(Decoder, SessionStartsAtFirstActivity)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);

  const time_t now = time(nullptr);
  time_t clock = now;
  dec.SetClock([&]{ return clock; });

  // Activity is reported before the 'u' map arrives (a retransmitted login),
  // so the login stamp postdates the session's first observed record.
  const int32_t W = (int32_t)now;
  feedF(dec, "h:1", W, openRec(100, 7, "/store/f.root"));
  clock = now + 50;
  feedUserN(dec, "h:1", 7);                       // connT = now + 50
  clock = now + 60;
  feedF(dec, "h:1", W + 60, closeRec(100));
  clock = now + 100;
  feedF(dec, "h:1", W + 100, discRec(7));

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  const json& a = j["attributes"];
  EXPECT_EQ(a["xrootd.session.start_time_source"], "first_activity");
  EXPECT_EQ(a["xrootd.session.start_time"], isoOf(W));        // the open...
  EXPECT_NE(a["xrootd.session.start_time"], isoOf(W + 60));   // ...not the close
  EXPECT_EQ(a["xrootd.session.duration"].get<double>(), 100.0);
}

// The login stamp comes off this collector's clock while every other session
// time comes off the reporting server's. Translating between them is what makes
// the login usable; without it a skewed server loses the start entirely.
TEST(Decoder, SessionClockSkewTranslatesLoginTime)
{
  for (int32_t skew : {(int32_t)100000, (int32_t)-100000})
     {std::vector<std::string> docs;
      XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
      dec.SetEmitSessions(true);

      const time_t now = time(nullptr);
      time_t clock = now;
      dec.SetClock([&]{ return clock; });

      feedUserN(dec, "h:1", 7);                     // connT = now
      clock = now + 10;
      feedF(dec, "h:1", (int32_t)now + 10 + skew, openRec(100, 7, "/f.root"));
      clock = now + 60;
      feedF(dec, "h:1", (int32_t)now + 60 + skew, discRec(7));

      json j = sessionDoc(docs);
      ASSERT_FALSE(j.is_null()) << "skew " << skew;
      const json& a = j["attributes"];
      EXPECT_EQ(a["xrootd.session.start_time_source"], "connect") << "skew " << skew;
      EXPECT_EQ(a["xrootd.session.start_time"], isoOf(now + skew)) << "skew " << skew;
      EXPECT_EQ(a["xrootd.session.end_time"],   isoOf(now + 60 + skew));
      EXPECT_EQ(a["xrootd.session.duration"].get<double>(), 60.0) << "skew " << skew;
     }
}

// The window end is seen after a delay that is never negative, so it is a lower
// bound on the offset and the running maximum converges on it. A mean would sit
// a whole batching interval low and a minimum would track the worst delay.
TEST(Decoder, ClockOffsetTracksMaximumNotMean)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);

  const time_t now = time(nullptr);
  dec.SetClock([&]{ return now; });      // collector clock stands still

  feedUserN(dec, "h:1", 7);              // connT = now
  // Windows observed 10s, 5s and 10s ahead: offset is 10, not 5 and not ~8.3.
  feedF(dec, "h:1", (int32_t)now + 10, {});
  feedF(dec, "h:1", (int32_t)now +  5, {});
  feedF(dec, "h:1", (int32_t)now + 10, discRec(7));

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  const json& a = j["attributes"];
  EXPECT_EQ(a["xrootd.session.start_time_source"], "connect");
  EXPECT_EQ(a["xrootd.session.start_time"], isoOf(now + 10));
  EXPECT_EQ(a["xrootd.session.duration"].get<double>(), 0.0);
}

// An 'f' packet whose TOD was lost leaves every record in it with no time. The
// session still has to be dated, or the document goes out with no @timestamp
// and the span with no start.
TEST(Decoder, SessionWithoutTodStillTimestamped)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);
  dec.SetEmitSpans(true);

  const time_t now = time(nullptr);
  dec.SetClock([&]{ return now; });

  feedUserN(dec, "h:1", 7);
  { auto payload = discRec(7);           // no TOD record in the packet
    auto pkt = packet('f', kStod, payload);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  EXPECT_TRUE(j.contains("@timestamp"));
  EXPECT_TRUE(j.contains("timeUnixNano"));
  const json& a = j["attributes"];
  EXPECT_EQ(a["xrootd.session.start_time"], isoOf(now));
  EXPECT_EQ(a["xrootd.session.end_time"],   isoOf(now));
  ASSERT_TRUE(sessionSpan(docs).contains("startTimeUnixNano"));
}

// When the session end has to be *estimated* (no record time, no folded close),
// the translation runs through the clock-offset estimate, which a server
// emitting bogus window times can poison arbitrarily far ahead. The estimate --
// and with it the document's record timestamp -- must never land beyond
// ordinary skew in the future: an OTLP receiver like Loki refuses such a
// timestamp outright and the session document is lost. Server-*stamped* times
// are not clamped (see SessionClockSkewTranslatesLoginTime).
TEST(Decoder, SessionEstimatedEndNeverFarFuture)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);

  const time_t now = time(nullptr);
  dec.SetClock([&]{ return now; });

  feedUserN(dec, "h:1", 7);
  // A window end two hours ahead poisons the offset estimate.
  feedF(dec, "h:1", (int32_t)now + 7200, {});
  // The disconnect arrives in a packet whose TOD was lost, so its end must be
  // estimated -- through the poisoned offset.
  { auto payload = discRec(7);
    auto pkt = packet('f', kStod, payload);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  const json& a = j["attributes"];
  EXPECT_EQ(a["xrootd.session.end_time"], isoOf(now));   // not now + 7200
  EXPECT_EQ(j["timeUnixNano"], std::to_string((uint64_t)now * 1000000000ull));
}

namespace {
// A 't' packet: a window timing mark closing at `win`, then a DISC for `user` whose
// connect duration is `csec` seconds.
void feedTraceDisc(XrdMonDecode& dec, const std::string& src, int32_t win,
                   uint32_t user, uint32_t csec)
{
   W payload;
   { std::vector<unsigned char> a0(8, 0); a0[0] = 0xe0;   // WINDOW
     payload.raw(trace(a0, (uint32_t)win, (uint32_t)win)); }
   { std::vector<unsigned char> a0(8, 0); a0[0] = 0xd0;   // DISC
     payload.raw(trace(a0, csec, user)); }
   auto pkt = packet('t', kStod, payload.b);
   dec.Process(src, (const char*)pkt.data(), pkt.size());
}
}

// The XROOTD_MON_DISC entry of the t-stream carries the connect duration the server
// measured itself, which dates the login exactly and in the server's own clock
// -- better than any estimate. It is taken even with trace emission off, since
// a site can run session documents without the far higher volume t-stream.
TEST(Decoder, TraceDiscSuppliesExactLoginTime)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);           // note: --traces is NOT enabled

  const int32_t T = kOpenT + 500;
  feedUserN(dec, "h:1", 7);
  feedTraceDisc(dec, "h:1", T, 7, 45);   // logged in 45s before T
  feedF(dec, "h:1", T, discRec(7));

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  const json& a = j["attributes"];
  EXPECT_EQ(a["xrootd.session.start_time_source"], "login");
  EXPECT_EQ(a["xrootd.session.start_time"], isoOf(T - 45));
  EXPECT_EQ(a["xrootd.session.end_time"],   isoOf(T));
  EXPECT_EQ(a["xrootd.session.duration"].get<double>(), 45.0);
  EXPECT_EQ(docs.size(), 1u);          // trace emission off: no trace documents
}

// The isDisc record (f-stream) and the XROOTD_MON_DISC entry (t-stream)
// travel in independent datagrams with no ordering
// guarantee. When the f-stream one wins the race the session document is
// already out and is not revised, so the fallback has to have produced a usable
// start -- and the late trace record must not emit a second session document.
TEST(Decoder, TraceDiscAfterSessionStillLeavesAStart)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);

  const int32_t T = kOpenT + 500;
  feedUserN(dec, "h:1", 7);
  feedF(dec, "h:1", T, discRec(7));       // disconnect reported first
  feedTraceDisc(dec, "h:1", T, 7, 45);    // the exact login arrives too late

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  const json& a = j["attributes"];
  ASSERT_TRUE(a.contains("xrootd.session.start_time"));
  EXPECT_NE(a["xrootd.session.start_time_source"], "login");
  EXPECT_GE(a["xrootd.session.duration"].get<double>(), 0.0);
  EXPECT_EQ(docs.size(), 1u);             // exactly one session document
}

// The disconnect document and the session document describe the same session,
// so they report its bounds with the same keys and the same types.
TEST(Decoder, TraceDiscDocCarriesSessionTimes)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); },
                   nullptr, false, /*traces=*/true);

  const int32_t T = kOpenT + 500;
  feedTraceDisc(dec, "h:1", T, 7, 45);

  ASSERT_EQ(docs.size(), 1u);
  json j = json::parse(docs[0]);
  const json& a = j["attributes"];
  EXPECT_EQ(a["event.name"], "xrootd.io.disconnect");
  EXPECT_EQ(a["xrootd.session.start_time"], isoOf(T - 45));
  EXPECT_EQ(a["xrootd.session.end_time"],   isoOf(T));
  EXPECT_EQ(a["xrootd.session.duration"].get<double>(), 45.0);
  // Same JSON type as the session document's, so a strict consumer mapping
  // sees one type for the key rather than two.
  EXPECT_TRUE(a["xrootd.session.duration"].is_number_float());
}

// Whatever the inputs, a session document always carries the three time fields,
// the start never follows the end, and the duration is exactly their difference.
TEST(Decoder, SessionStartNeverAfterEnd)
{
  struct Case {const char* name; bool user; bool activity; int32_t skew;};
  const Case cases[] = {
     {"no user map",        false, false,       0},
     {"login only",         true,  false,       0},
     {"login and activity", true,  true,        0},
     {"server far behind",  true,  true,  -200000},
     {"server far ahead",   true,  true,   200000},
  };

  for (const Case& c : cases)
     {std::vector<std::string> docs;
      XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
      dec.SetEmitSessions(true);

      const time_t now = time(nullptr);
      time_t clock = now;
      dec.SetClock([&]{ return clock; });

      if (c.user) feedUserN(dec, "h:1", 7);
      if (c.activity)
         {clock = now + 10;
          feedF(dec, "h:1", (int32_t)now + 10 + c.skew,
                openRec(100, 7, "/f.root"));
         }
      clock = now + 60;
      feedF(dec, "h:1", (int32_t)now + 60 + c.skew, discRec(7));

      json j = sessionDoc(docs);
      ASSERT_FALSE(j.is_null()) << c.name;
      const json& a = j["attributes"];
      ASSERT_TRUE(a.contains("xrootd.session.start_time")) << c.name;
      ASSERT_TRUE(a.contains("xrootd.session.end_time"))   << c.name;
      ASSERT_TRUE(a.contains("xrootd.session.duration"))   << c.name;
      const std::string beg = a["xrootd.session.start_time"];
      const std::string end = a["xrootd.session.end_time"];
      EXPECT_FALSE(beg.empty()) << c.name;
      EXPECT_LE(beg, end) << c.name;   // ISO-8601 UTC sorts lexicographically
      EXPECT_GE(a["xrootd.session.duration"].get<double>(), 0.0) << c.name;
     }
}

namespace {
// Every span a decoder emitted, in the order produced.
std::vector<json> allSpans(const std::vector<std::string>& docs)
{
   std::vector<json> v;
   for (const auto& d : docs)
      {json x = json::parse(d);
       if (x.contains("kind")) v.push_back(std::move(x));
      }
   return v;
}

uint64_t spanBeg(const json& s)
{  return std::stoull(s["startTimeUnixNano"].get<std::string>()); }
uint64_t spanEnd(const json& s)
{  return std::stoull(s["endTimeUnixNano"].get<std::string>()); }

// One t-stream packet: a window timing mark at `win` followed by a read of `len` bytes
// on file `fileID`, so the I/O record is stamped at the window.
void feedTraceRead(XrdMonDecode& dec, const std::string& src, int32_t win,
                   uint32_t fileID, int32_t len)
{
   W payload;
   { std::vector<unsigned char> a0(8, 0); a0[0] = 0xe0;   // WINDOW
     payload.raw(trace(a0, (uint32_t)win, (uint32_t)win)); }
   { auto a0 = u64v(0);                                   // read at offset 0
     payload.raw(trace(a0, (uint32_t)len, fileID)); }
   auto pkt = packet('t', kStod, payload.b);
   dec.Process(src, (const char*)pkt.data(), pkt.size());
}
}

// The reported failure: a record's time is interpolated across its packet's
// window, so a close and the disconnect that follows it carry independent
// estimation error and the close can come out stamped later. The session used
// to end at the disconnect regardless, which a trace viewer draws as the file's
// span hanging off the end of its own parent.
TEST(Decoder, SessionEnclosesACloseStampedPastTheDisconnect)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);
  dec.SetEmitSpans(true);

  const int32_t W = kOpenT;
  feedUserN(dec, "h:1", 7);
  feedF(dec, "h:1", W,       openRec(100, 7, "/store/f.root"));
  feedF(dec, "h:1", W + 100, closeRec(100));   // the transfer, W -> W+100
  feedF(dec, "h:1", W +  50, discRec(7));      // ...disconnect stamped earlier

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  const json& a = j["attributes"];
  EXPECT_EQ(a["xrootd.session.end_time"], isoOf(W + 100));   // not W+50
  EXPECT_EQ(a["xrootd.session.start_time"], isoOf(W));
  EXPECT_EQ(a["xrootd.session.duration"].get<double>(), 100.0);

  // The point of the widening: the file's span is inside its parent's.
  json sess = sessionSpan(docs);
  ASSERT_FALSE(sess.is_null());
  bool sawFile = false;
  for (const json& s : allSpans(docs))
     {if (s["name"] == "session") continue;
      sawFile = true;
      EXPECT_GE(spanBeg(s), spanBeg(sess)) << s.dump();
      EXPECT_LE(spanEnd(s), spanEnd(sess)) << s.dump();
     }
  EXPECT_TRUE(sawFile);
}

// The t and f streams window independently, so a trace record can be stamped
// past the f-stream disconnect however well each stream is behaving. Its span
// is a descendant of the session's, so the session has to reach it. The record
// used here stays inside the collector's own clock, so it survives the clamp
// DecodeTStream applies and really does have to widen the session.
TEST(Decoder, SessionEnclosesTraceIoPastTheDisconnect)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); },
                   nullptr, false, /*traces=*/true);
  dec.SetEmitSessions(true);

  const time_t now = time(nullptr);
  dec.SetClock([&]{ return now; });

  feedUserN(dec, "h:1", 7);
  feedF(dec, "h:1", (int32_t)now + 10, openRec(100, 7, "/store/f.root"));
  feedF(dec, "h:1", (int32_t)now + 100, {});   // server runs 100s ahead of us
  feedTraceRead(dec, "h:1", (int32_t)now + 80, 100, 4096);
  feedF(dec, "h:1", (int32_t)now + 50, discRec(7));   // disconnect stamped first

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  EXPECT_EQ(j["attributes"]["xrootd.session.end_time"], isoOf(now + 80));
}

// An I/O record's time comes from the t stream's windowing, which is far
// coarser than the f-stream bounds of the file it is on -- and its span is a
// child of that file's. Both physical bounds are enforced: it cannot precede
// the open, and it cannot follow the moment the collector received it. What
// survives both and still outruns the close widens the file span, which is the
// only direction left once the record has been emitted.
TEST(Decoder, IoSpansStayInsideTheirFileSpan)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); },
                   nullptr, false, /*traces=*/true);
  dec.SetEmitSpans(true);

  const time_t now = time(nullptr);
  dec.SetClock([&]{ return now; });

  feedF(dec, "h:1", (int32_t)now + 10, openRec(100, 7, "/store/f.root"));
  feedTraceRead(dec, "h:1", (int32_t)now - 500,  100, 4096);  // before the open
  feedTraceRead(dec, "h:1", (int32_t)now + 5000, 100, 4096);  // in our future
  feedF(dec, "h:1", (int32_t)now + 100, {});      // server now 100s ahead
  feedTraceRead(dec, "h:1", (int32_t)now + 80,  100, 4096);   // legitimately late
  feedF(dec, "h:1", (int32_t)now + 50, closeRec(100));        // ...past the close

  json file;
  std::vector<json> ios;
  for (const json& s : allSpans(docs))
     {if (s["name"] == "read" && s.contains("parentSpanId")
      && !s["attributes"].contains("xrootd.io.offset")) file = s;
      else if (s["attributes"].contains("xrootd.io.offset")) ios.push_back(s);
     }
  ASSERT_FALSE(file.is_null());
  ASSERT_EQ(ios.size(), 3u);

  for (const json& s : ios)
     {EXPECT_EQ(s["parentSpanId"], file["spanId"]) << s.dump();
      EXPECT_GE(spanBeg(s), spanBeg(file)) << s.dump();
      EXPECT_LE(spanEnd(s), spanEnd(file)) << s.dump();
     }
  // The file span reaches the one record that outlived the close, and no
  // further: the two clamped records did not drag it anywhere.
  EXPECT_EQ(spanBeg(file), (uint64_t)(now + 10) * 1000000000ULL);
  EXPECT_EQ(spanEnd(file), (uint64_t)(now + 80) * 1000000000ULL);
}

// The exact login (the t-stream disconnect's connect duration) used to win
// outright whenever it was admissible. It is exact only to the second the
// server reported it in, while an open is interpolated in another stream's
// window, so an open ahead of it is not a session that started late -- it is a
// start that came out too late, and taking it would put the file's span in
// front of its parent's.
TEST(Decoder, SessionStartsAtActivityPredatingTheLogin)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);

  const int32_t W = kOpenT;          // the open
  const int32_t T = W + 500;         // the disconnect
  feedUserN(dec, "h:1", 7);
  feedF(dec, "h:1", W, openRec(100, 7, "/store/f.root"));
  feedTraceDisc(dec, "h:1", T, 7, 480);   // login lands at W+20, after the open
  feedF(dec, "h:1", T, discRec(7));

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  const json& a = j["attributes"];
  EXPECT_EQ(a["xrootd.session.start_time"], isoOf(W));         // not W+20
  EXPECT_EQ(a["xrootd.session.start_time_source"], "first_activity");
  EXPECT_EQ(a["xrootd.session.duration"].get<double>(), 500.0);
}

// The invariant itself, over a session whose records arrive from both streams:
// no span the session parents falls outside the window reported for it.
TEST(Decoder, SessionSpanContainsEveryChildSpan)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); },
                   nullptr, false, /*traces=*/true);
  dec.SetEmitSessions(true);
  dec.SetEmitSpans(true);

  const int32_t W = kOpenT;
  feedUserN(dec, "h:1", 7);
  feedF(dec, "h:1", W, openRec(100, 7, "/store/f.root"));
  feedTraceRead(dec, "h:1", W + 100, 100, 4096);   // past every f-stream window
  feedF(dec, "h:1", W + 30, closeRec(100));
  feedF(dec, "h:1", W + 40, discRec(7));

  json sess = sessionSpan(docs);
  ASSERT_FALSE(sess.is_null());

  int children = 0;
  for (const json& s : allSpans(docs))
     {if (s["name"] == "session") continue;
      children++;
      EXPECT_EQ(s["traceId"], sess["traceId"]) << s.dump();
      EXPECT_GE(spanBeg(s), spanBeg(sess)) << s["name"] << " starts before";
      EXPECT_LE(spanEnd(s), spanEnd(sess)) << s["name"] << " ends after";
     }
  EXPECT_EQ(children, 2);            // the file's transfer span and the read's
}

// A leaked open with no disconnect (its user map was lost too) is expired by
// the file TTL, but only for servers that report isXfr records:
// there a live transfer refreshes its entry every interval, so an untouched
// entry can only be a leak.
TEST(Decoder, FileTTLExpiresLeakedOpens)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));
  dec.SetFileTTL(600);

  // One packet: an open (file 100, user 7) and an isXfr record for it
  // (marks the server as xfr-reporting). No close ever arrives.
  { W body; body.u32(100); body.u64(123456); body.u32(7);
    std::string lfn = "/store/leak.root"; body.raw(lfn); body.u8(0);
    auto payload = todRec(kOpenT, 42);
    auto r = rec(1 /*isOpen*/, 0x03 /*hasLFN|hasRW*/, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    W xfr; xfr.u32(100); xfr.u64(0); xfr.u64(0); xfr.u64(0);
    auto xr = rec(3 /*isXfr*/, 0, xfr.b);
    payload.insert(payload.end(), xr.begin(), xr.end());
    auto pkt = packet('f', kStod, payload);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  // Not stale yet: a sweep "now" keeps the entry.
  dec.ReapServers(time(nullptr));
  EXPECT_EQ(dec.GetStats().staleOpens, 0u);

  // An hour later the entry is well past the 600s TTL.
  dec.ReapServers(time(nullptr) + 3600);
  EXPECT_EQ(dec.GetStats().staleOpens, 1u);

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_files_open{cluster=\"unknown\",server=\"h\"} 0"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_stale_opens_total{cluster=\"unknown\",server=\"h\"} 1"),
            std::string::npos) << out;
}

// Without xfr reporting the TTL must not touch anything: a long-running
// transfer is indistinguishable from a leak.
TEST(Decoder, FileTTLSkipsServersWithoutXfr)
{
  XrdMonDecode dec([](const std::string&){});
  dec.SetFileTTL(600);

  { W body; body.u32(100); body.u64(123456); body.u32(7);
    std::string lfn = "/store/longrunning.root"; body.raw(lfn); body.u8(0);
    auto payload = todRec(kOpenT, 42);
    auto r = rec(1 /*isOpen*/, 0x03, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  dec.ReapServers(time(nullptr) + 3600);
  EXPECT_EQ(dec.GetStats().staleOpens, 0u);
}

// The per-kind counts are what a bare total cannot give: a collector holding a
// working set and one holding a day of finished sessions look identical in the
// sum and differ by orders of magnitude in users{}. They are maintained in four
// places (lruPut's insert branch, LruDrop, EvictFront and LoadState's reset),
// so exercise insert, close, expiry and eviction, and check the parts still add
// up to the whole each time.
TEST(Decoder, EntryCountsByKindTrackTheLru)
{
  const time_t t0 = 1700000000;
  XrdMonDecode dec([](const std::string&){});
  dec.SetClock([&]{return t0;});
  using D = XrdMonDecode::Dict;

  auto total = [&]{
      std::size_t n = 0;
      for (unsigned i = 0; i < XrdMonDecode::kDictKinds; i++)
         n += dec.StateEntries((D)i);
      return n; };

  feedUserN(dec, "h:1", 7);
  EXPECT_EQ(dec.StateEntries(D::Users), 1u);
  EXPECT_EQ(dec.StateEntries(D::Files), 0u);

  feedOpenId(dec, "h:1", 1, "/store/data/a.root");
  feedOpenId(dec, "h:1", 2, "/store/data/b.root");
  EXPECT_EQ(dec.StateEntries(D::Users), 1u);
  EXPECT_EQ(dec.StateEntries(D::Files), 2u);
  EXPECT_EQ(total(), dec.StateEntries());

  feedCloseId(dec, "h:1", 1);                 // a close releases its file
  EXPECT_EQ(dec.StateEntries(D::Files), 1u);
  EXPECT_EQ(total(), dec.StateEntries());

  dec.SetMaxEntries(1);                       // force eviction
  feedOpenId(dec, "h:1", 3, "/store/data/c.root");
  EXPECT_GT(dec.GetStats().evicted, 0u);
  EXPECT_EQ(total(), dec.StateEntries());

  dec.SetMaxEntries(0);
  dec.SetServerTTL(60);
  dec.ReapServers(t0 + 3600);                 // reap takes the whole incarnation
  EXPECT_EQ(total(), 0u);
  EXPECT_EQ(dec.StateEntries(), 0u);
}

// A server which sent nothing for the server TTL is gone. All its series go
// with its last incarnation: XrdMetrics keeps a series until the program
// removes it, so they would stay in each scrape until the collector stops.
TEST(Decoder, ReapRemovesTheSeriesOfTheServer)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));
  dec.SetServerTTL(60);

  { W body; body.u32(100); body.u64(123456); body.u32(7);
    std::string lfn = "/store/f.root"; body.raw(lfn); body.u8(0);
    auto payload = todRec(kOpenT, 42);
    auto r = rec(1 /*isOpen*/, 0x03, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  {std::string out; XrdMetrics::PrometheusTextSerializer ser(out);
   collector.serialize(ser);
   EXPECT_NE(out.find("xrootd_collector_files_open{cluster=\"unknown\",server=\"h\"} 1"),
             std::string::npos) << out;
  }

  dec.ReapServers(time(nullptr) + 3600);
  EXPECT_EQ(dec.GetStats().reaped, 1u);

  {std::string out; XrdMetrics::PrometheusTextSerializer ser(out);
   collector.serialize(ser);
   EXPECT_EQ(out.find("server=\"h\""), std::string::npos) << out;
  }
}

// A close with no matching open is visible next to the gauge as a counter,
// so correlation loss (dropped open packets) can be monitored.
TEST(Decoder, OrphanCloseCountsMetric)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  { W body; body.u32(100); body.u64(1000); body.u64(0); body.u64(0);
    auto payload = todRec(kCloseT, 42);
    auto r = rec(0 /*isClose*/, 0, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_orphan_closes_total{cluster=\"unknown\",server=\"h\"} 1"),
            std::string::npos) << out;
}

namespace
{
// A 'u' user map for an arbitrary dictid.
void feedUserN(XrdMonDecode& dec, const std::string& src, uint32_t dictid)
{
   W body; body.u32(dictid);
   std::string info = "xroot/u" + std::to_string(dictid) + ".1:2@wn.example.org\n";
   std::vector<unsigned char> pl = body.b;
   pl.insert(pl.end(), info.begin(), info.end());
   auto pkt = packet('u', kStod, pl);
   dec.Process(src, (const char*)pkt.data(), pkt.size());
}

// Open then close one file (fileID/user/lfn) moving `rd` read bytes / `wr` write
// bytes, with file size `fsz` captured at open.
void openClose(XrdMonDecode& dec, const std::string& src, uint32_t fileID,
               uint32_t user, int64_t fsz, int64_t rd, int64_t wr,
               const std::string& lfn, int64_t rv = 0)
{
   { W body; body.u32(fileID); body.u64((uint64_t)fsz); body.u32(user);
     body.raw(lfn); body.u8(0);
     auto payload = todRec(kOpenT, 42);
     auto r = rec(1 /*isOpen*/, 0x01 | 0x02, body.b);
     payload.insert(payload.end(), r.begin(), r.end());
     auto pkt = packet('f', kStod, payload);
     dec.Process(src, (const char*)pkt.data(), pkt.size()); }
   { W body; body.u32(fileID); body.u64((uint64_t)rd); body.u64((uint64_t)rv);
     body.u64((uint64_t)wr);
     auto payload = todRec(kCloseT, 42);
     auto r = rec(0 /*isClose*/, 0, body.b);
     payload.insert(payload.end(), r.begin(), r.end());
     auto pkt = packet('f', kStod, payload);
     dec.Process(src, (const char*)pkt.data(), pkt.size()); }
}

// A session disconnect (isDisc) for a user dictid.
void feedDisc(XrdMonDecode& dec, const std::string& src, uint32_t user)
{
   W disc; disc.u32(user);
   auto payload = todRec(kCloseT, 42);
   auto dr = rec(4 /*isDisc*/, 0, disc.b);
   payload.insert(payload.end(), dr.begin(), dr.end());
   auto pkt = packet('f', kStod, payload);
   dec.Process(src, (const char*)pkt.data(), pkt.size());
}
}

// A session's closed files are aggregated into the 'session' document at
// disconnect: running totals plus a recent-file list. The per-file documents
// are still emitted independently.
TEST(Decoder, SessionAggregatesFileActivity)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);

  feedUserN(dec, "h:1", 7);
  openClose(dec, "h:1", 1, 7, 1000,  1000, 0, "/a.root");
  openClose(dec, "h:1", 2, 7, 1000,   600, 0, "/b.root", 400);  // 600 read, 400 readv
  openClose(dec, "h:1", 3, 7, 100000,   0, 4096, "/c.root");    // a write
  feedDisc(dec, "h:1", 7);

  // Three close documents, then the session document.
  ASSERT_EQ(docs.size(), 4u);
  json j = json::parse(docs.back());
  const json& a = j["attributes"];
  EXPECT_EQ(a["event.name"], "xrootd.session");
  EXPECT_EQ(a["user.name"], "u7");
  EXPECT_EQ(a["xrootd.session.files"],  3);
  EXPECT_EQ(a["xrootd.session.reads"],  2);
  EXPECT_EQ(a["xrootd.session.writes"], 1);
  // read() and readv() bytes are reported apart, so a consumer can tell
  // sequential access from vectored.
  EXPECT_EQ(a["xrootd.session.read_bytes"],  1000 + 600);
  EXPECT_EQ(a["xrootd.session.readv_bytes"], 400);
  EXPECT_EQ(a["xrootd.session.write_bytes"], 4096);
  ASSERT_TRUE(a.contains("xrootd.session.recent_files"));
  ASSERT_EQ(a["xrootd.session.recent_files"].size(), 3u);
  EXPECT_EQ(a["xrootd.session.recent_files"][2]["file.path"], "/c.root");
  EXPECT_EQ(a["xrootd.session.recent_files"][2]["xrootd.operation.name"], "write");
  EXPECT_EQ(a["xrootd.session.recent_files"][0]["xrootd.operation.name"], "read");
  // The classification the rollup used to carry is gone with the counters.
  EXPECT_FALSE(a["xrootd.session.recent_files"][0].contains("xrootd.transfer.kind"));

  // The individual close documents were still emitted (not replaced).
  EXPECT_EQ(json::parse(docs[0])["eventName"], "xrootd.read");
  EXPECT_EQ(json::parse(docs[2])["eventName"], "xrootd.write");
}

// Dropping the per-file documents must not disturb the session rollup: the
// session document still reports every file that was closed.
TEST(Decoder, FilterDoesNotAffectSessionRollup)
{
  XrdMonFilter flt;
  std::string err;
  std::size_t r = flt.AddRule("no-transfers");
  ASSERT_TRUE(flt.AddCondition(r, "event", "xrootd.read", err)) << err;
  ASSERT_TRUE(flt.SetAction(r, "drop", err)) << err;

  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);
  dec.SetFilter(&flt);

  feedUserN(dec, "h:1", 7);
  openClose(dec, "h:1", 1, 7, 1000, 1000, 0, "/a.root");
  openClose(dec, "h:1", 2, 7, 1000, 1000, 0, "/b.root");
  feedDisc(dec, "h:1", 7);

  // Both transfer documents were dropped; the session document survives and
  // still accounts for both files.
  ASSERT_EQ(docs.size(), 1u);
  EXPECT_EQ(dec.GetStats().filtered, 2u);
  json j = json::parse(docs.back());
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.session");
  EXPECT_EQ(j["attributes"]["xrootd.session.files"], 2);
  EXPECT_EQ(j["attributes"]["xrootd.session.read_bytes"], 2000);
}


// A 'u' map re-sent for a dictid whose session is already under way is a
// retransmit of the same login (the server mints dictids from a monotonic
// counter), so it must refresh the identity without discarding the rollup or
// the set of files still awaiting their close.
TEST(Decoder, RepeatedUserMapKeepsSessionState)
{
  XrdMetrics::Collector collector("xrootd");
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); }, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));
  dec.SetEmitSessions(true);

  feedUserN(dec, "h:1", 7);
  openClose(dec, "h:1", 1, 7, 1000, 1000, 0, "/a.root");   // folds one file

  // A second file is opened and left open: it lives in the user's openFiles.
  { W body; body.u32(2); body.u64(1000); body.u32(7);
    std::string lfn = "/b.root"; body.raw(lfn); body.u8(0);
    auto payload = todRec(kOpenT, 42);
    auto r = rec(1 /*isOpen*/, 0x01 | 0x02, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  feedUserN(dec, "h:1", 7);                                // the retransmit
  feedDisc(dec, "h:1", 7);

  json j = json::parse(docs.back());
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.session");
  EXPECT_EQ(j["attributes"]["user.name"], "u7");           // identity refreshed
  EXPECT_EQ(j["attributes"]["xrootd.session.files"], 1);   // rollup survived
  ASSERT_TRUE(j["attributes"].contains("xrootd.session.recent_files"));
  ASSERT_EQ(j["attributes"]["xrootd.session.recent_files"].size(), 1u);
  EXPECT_EQ(j["attributes"]["xrootd.session.recent_files"][0]["file.path"], "/a.root");

  // openFiles survived too, so the disconnect still sweeps the leaked open
  // instead of stranding it in the file table.
  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_stale_opens_total{cluster=\"unknown\",server=\"h\"} 1"),
            std::string::npos) << out;
  EXPECT_EQ(dec.GetStats().staleOpens, 1u);
}

// A 'u' map duplicated *after* the disconnect must not graft the spent
// session's rollup onto what follows, nor un-report the disconnect. The old
// code read the repeat as a new session reusing the dictid, which cleared the
// disc mark on lruPut's wholesale replacement while still calling adopt(), so
// the "new" session inherited the old one's file counts and byte totals and no
// longer had a disconnect ahead of it to end it.
TEST(Decoder, DuplicateUserMapAfterDiscDoesNotResurrectTheSession)
{
  XrdMetrics::Collector collector("xrootd");
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); }, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));
  dec.SetEmitSessions(true);

  auto gauge = [&]{
      std::string out; XrdMetrics::PrometheusTextSerializer ser(out);
      collector.serialize(ser);
      auto at = out.find("xrootd_collector_sessions_open"
                         "{cluster=\"unknown\",server=\"h\"} ");
      EXPECT_NE(at, std::string::npos) << out;
      return out.substr(at, out.find('\n', at) - at); };

  feedUserN(dec, "h:1", 7);
  openClose(dec, "h:1", 1, 7, 1000, 1000, 0, "/a.root");
  feedDisc(dec, "h:1", 7);
  ASSERT_EQ(gauge().back(), '0');

  feedUserN(dec, "h:1", 7);               // the duplicated datagram

  // The client had already left, so it must not be counted back in.
  EXPECT_EQ(gauge().back(), '0');

  // And the rollup is carried, not reset: this is still the same session, so
  // its one closed file is still its one closed file. (A repeated disconnect
  // re-emits the document -- only the gauge decrement is guarded -- which is
  // what makes it a usable probe here.)
  docs.clear();
  feedDisc(dec, "h:1", 7);
  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  EXPECT_EQ(j["attributes"].value("user.name", std::string()), "u7");
  EXPECT_EQ(j["attributes"]["xrootd.session.files"], 1);
  EXPECT_EQ(gauge().back(), '0');
}

// sessions_open must fall on disconnect whether or not session *documents* are
// enabled. The mark used to sit behind EmitDisc's !emitSessions return, so in
// the default configuration nothing ever set it: the gauge counted every dictid
// the incarnation had ever seen and only ever rose.
TEST(Decoder, DisconnectMarksWithSessionsOff)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));
  // Deliberately no SetEmitSessions: this is the default configuration.

  feedUserN(dec, "h:1", 7);
  feedUserN(dec, "h:1", 8);
  auto gauge = [&]{
      std::string out; XrdMetrics::PrometheusTextSerializer ser(out);
      collector.serialize(ser);
      auto at = out.find("xrootd_collector_sessions_open"
                         "{cluster=\"unknown\",server=\"h\"} ");
      EXPECT_NE(at, std::string::npos) << out;
      return out.substr(at, out.find('\n', at) - at); };

  EXPECT_EQ(gauge().back(), '2');
  feedDisc(dec, "h:1", 7);
  EXPECT_EQ(gauge().back(), '1');
  feedDisc(dec, "h:1", 8);
  EXPECT_EQ(gauge().back(), '0');
}

// otelIdentity() promotes a user entry while building the disconnect's own
// document, so without an explicit demotion a session is most-recently-used at
// the very moment it becomes dead weight -- and then has to age past the whole
// index before eviction can reach it. Here the spent session must be taken
// ahead of the live one, whatever order they arrived in.
TEST(Decoder, DisconnectDemotesTheSessionInTheLru)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);

  feedUserN(dec, "h:1", 7);              // logs in first, disconnects first
  feedUserN(dec, "h:1", 8);              // logs in second, stays live
  feedDisc(dec, "h:1", 7);               // spent -- but EmitDisc touches it

  // Without the demotion the order here is [8, 7]: EmitDisc's own document
  // promoted 7 past the live session. Room for two entries then evicts 8, the
  // one still in use. With it the order is [7, 8] and the spent entry goes.
  dec.SetMaxEntries(2);
  feedUserN(dec, "h:1", 9);
  ASSERT_EQ(dec.GetStats().evicted, 1u);

  // 8's identity survived, which is only true if 7 was the entry taken.
  docs.clear();
  feedDisc(dec, "h:1", 8);
  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null()) << "no session document for the surviving user";
  EXPECT_EQ(j["attributes"].value("user.name", std::string()), "u8");
}

// A session whose disconnect was reported is spent, and is kept only long
// enough for a straggling close to resolve its identity against it. Without
// this the only thing that ever reclaims one is memory pressure or the server
// TTL a day later -- which is how a collector comes to hold hundreds of
// thousands of finished sessions against a few thousand open files.
TEST(Decoder, DisconnectedUserExpiresAfterTheGrace)
{
  const time_t t0 = 1700000000;
  XrdMonDecode dec([](const std::string&){});
  dec.SetClock([&]{return t0;});
  dec.SetUserTTL(300);

  feedUserN(dec, "h:1", 7);
  feedDisc(dec, "h:1", 7);
  ASSERT_EQ(dec.StateEntries(), 1u);

  dec.ReapServers(t0 + 299);                  // inside the grace
  EXPECT_EQ(dec.StateEntries(), 1u);
  EXPECT_EQ(dec.GetStats().expiredUsers, 0u);

  dec.ReapServers(t0 + 301);                  // past it
  EXPECT_EQ(dec.StateEntries(), 0u);
  EXPECT_EQ(dec.GetStats().expiredUsers, 1u);
}

// A connected session is never touched by the grace, however long it sits.
// This is the property that makes --user-ttl safe to have on by default.
TEST(Decoder, ConnectedUserSurvivesTheGrace)
{
  const time_t t0 = 1700000000;
  XrdMonDecode dec([](const std::string&){});
  dec.SetClock([&]{return t0;});
  dec.SetUserTTL(300);                        // idle TTL deliberately off

  feedUserN(dec, "h:1", 7);
  dec.ReapServers(t0 + 86400);

  EXPECT_EQ(dec.StateEntries(), 1u);
  EXPECT_EQ(dec.GetStats().expiredUsers, 0u);
}

// What the grace buys: a close arriving after the disconnect still resolves
// its identity. The window runs from the disconnect and is not extended by the
// stragglers it exists to serve -- so --user-ttl is a bounded, predictable
// lifetime after the session ends rather than one a repeated reference could
// stretch indefinitely.
TEST(Decoder, AStragglingCloseInsideTheGraceStillResolves)
{
  time_t now = 1700000000;
  const time_t t0 = now;
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetClock([&]{return now;});
  dec.SetUserTTL(300);

  feedUserN(dec, "h:1", 7);
  feedDisc(dec, "h:1", 7);

  now = t0 + 200;                             // inside the grace
  docs.clear();
  openClose(dec, "h:1", 1, 7, 1000, 1000, 0, "/a.root");
  ASSERT_FALSE(docs.empty());
  json j = json::parse(docs.back());
  EXPECT_EQ(j["attributes"].value("user.name", std::string()), "u7")
      << "the grace exists so this close can still be attributed";

  // The window still closes on schedule, measured from the disconnect.
  dec.ReapServers(t0 + 301);
  EXPECT_EQ(dec.GetStats().expiredUsers, 1u);
}

// The backstop for an isDisc record that was never sent. It is a guess, so
// it never takes an entry that still holds an open file: such a session is
// demonstrably mid-operation, whatever its dictid has been named by lately.
TEST(Decoder, IdleUserExpiresOnlyWithNoOpenFiles)
{
  time_t now = 1700000000;
  const time_t t0 = now;
  XrdMonDecode dec([](const std::string&){});
  dec.SetClock([&]{return now;});
  dec.SetUserIdleTTL(3600);

  feedUserN(dec, "h:1", 7);
  // An open with no close: the user holds it in openFiles.
  { W body; body.u32(1); body.u64(1000); body.u32(7);
    std::string lfn = "/b.root"; body.raw(lfn); body.u8(0);
    auto payload = todRec(kOpenT, 42);
    auto r = rec(1 /*isOpen*/, 0x03, body.b);
    payload.insert(payload.end(), r.begin(), r.end());
    auto pkt = packet('f', kStod, payload);
    dec.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  dec.ReapServers(t0 + 7200);
  EXPECT_EQ(dec.GetStats().expiredUsers, 0u) << "expired a session mid-operation";

  // Close it, and the session becomes eligible.
  feedCloseId(dec, "h:1", 1);
  dec.ReapServers(t0 + 7200);
  EXPECT_EQ(dec.GetStats().expiredUsers, 1u);
}

// sessions_open counts live sessions, so expiring one that never reported a
// disconnect has to decrement it -- and expiring one that did must not, since
// its disconnect already did. Mirrors the same guard in EvictFront.
TEST(Decoder, ExpiryKeepsSessionsOpenConsistent)
{
  const time_t t0 = 1700000000;
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));
  dec.SetClock([&]{return t0;});
  dec.SetUserTTL(300);
  dec.SetUserIdleTTL(3600);

  auto gauge = [&]{
      std::string out; XrdMetrics::PrometheusTextSerializer ser(out);
      collector.serialize(ser);
      auto at = out.find("xrootd_collector_sessions_open"
                         "{cluster=\"unknown\",server=\"h\"} ");
      EXPECT_NE(at, std::string::npos) << out;
      return out.substr(at, out.find('\n', at) - at); };

  feedUserN(dec, "h:1", 7);                   // will disconnect properly
  feedUserN(dec, "h:1", 8);                   // will be expired as idle
  ASSERT_EQ(gauge().back(), '2');
  feedDisc(dec, "h:1", 7);
  ASSERT_EQ(gauge().back(), '1');

  dec.ReapServers(t0 + 7200);                 // takes both
  EXPECT_EQ(dec.GetStats().expiredUsers, 2u);
  EXPECT_EQ(gauge().back(), '0') << "the spent session was decremented twice";
}

// Both reasons are reported, and separately: "disconnected" climbing is the
// mechanism working as intended, "idle" climbing means live sessions are being
// taken and --user-idle-ttl is too low. An operator cannot tell those apart
// from one number.
TEST(Decoder, ExpiredUsersCountedByReason)
{
  const time_t t0 = 1700000000;
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));
  dec.SetClock([&]{return t0;});
  dec.SetUserTTL(300);
  dec.SetUserIdleTTL(3600);

  feedUserN(dec, "h:1", 7);
  feedDisc(dec, "h:1", 7);
  feedUserN(dec, "h:1", 8);
  dec.ReapServers(t0 + 7200);

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out);
  collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_expired_users_total{cluster=\"unknown\","
                     "server=\"h\",reason=\"disconnected\"} 1"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_expired_users_total{cluster=\"unknown\","
                     "server=\"h\",reason=\"idle\"} 1"),
            std::string::npos) << out;
}

// The recent-file list is capped while the running totals cover every file.
TEST(Decoder, SessionRecentFilesCapped)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);

  feedUserN(dec, "h:1", 7);
  for (uint32_t i = 1; i <= 100; i++)
     openClose(dec, "h:1", i, 7, 1000, 1000, 0, "/data/file.root");
  feedDisc(dec, "h:1", 7);

  json j = json::parse(docs.back());
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.session");
  EXPECT_EQ(j["attributes"]["xrootd.session.files"], 100);        // every file counted
  EXPECT_EQ(j["attributes"]["xrootd.session.reads"], 100);
  EXPECT_EQ(j["attributes"]["xrootd.session.recent_files"].size(), 64u);// list bounded (cap)
}

// Closes are folded into the owning user's session only; two concurrent users
// do not co-mingle their file activity.
TEST(Decoder, SessionsDoNotCrossUsers)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);

  feedUserN(dec, "h:1", 7);
  feedUserN(dec, "h:1", 8);
  openClose(dec, "h:1", 1, 7, 1000, 1000, 0, "/seven.root");
  openClose(dec, "h:1", 2, 8, 1000, 1000, 0, "/eight.root");
  openClose(dec, "h:1", 3, 8, 1000, 1000, 0, "/eight2.root");
  feedDisc(dec, "h:1", 7);

  json j = json::parse(docs.back());
  EXPECT_EQ(j["attributes"]["user.name"], "u7");
  EXPECT_EQ(j["attributes"]["xrootd.session.files"], 1);     // only user 7's one file
  ASSERT_EQ(j["attributes"]["xrootd.session.recent_files"].size(), 1u);
  EXPECT_EQ(j["attributes"]["xrootd.session.recent_files"][0]["file.path"], "/seven.root");
}

// Session correlation is opt-in: with it off (the default) a disconnect emits
// no session document and no per-session rollup is accumulated, so the closes
// release their memory just like the non-session path.
TEST(Decoder, SessionsDisabledByDefault)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  // No SetEmitSessions(true): sessions are disabled.

  feedUserN(dec, "h:1", 7);
  std::size_t base = dec.StateWeight();
  openClose(dec, "h:1", 1, 7, 1000, 1000, 0, "/a.root");
  openClose(dec, "h:1", 2, 7, 1000, 1000, 0, "/b.root");
  feedDisc(dec, "h:1", 7);

  // Two close documents were emitted; the disconnect produced nothing.
  EXPECT_EQ(docs.size(), 2u);
  for (const auto& d : docs)
     EXPECT_NE(json::parse(d)["attributes"]["event.name"], "xrootd.session");
  EXPECT_EQ(dec.GetStats().discs, 1u);             // disconnect still counted
  EXPECT_EQ(dec.StateWeight(), base);            // no rollup retained
}

TEST(Decoder, ServerIdentDecoded)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });

  std::string info = "=/xrootd.4321:99@srv.example.org"
                     "\n&site=T1_DE_KIT&port=1094&inst=manager&pgm=xrootd&ver=v6.1.0";
  W body; body.u32(0);   // dictid is 0 for '='
  std::vector<unsigned char> pl = body.b;
  pl.insert(pl.end(), info.begin(), info.end());
  auto pkt = packet('=', kStod, pl);
  dec.Process("srv:9930", (const char*)pkt.data(), pkt.size());
  // A second identical ident must not produce a duplicate document.
  dec.Process("srv:9930", (const char*)pkt.data(), pkt.size());

  ASSERT_EQ(docs.size(), 1u);
  json j = json::parse(docs[0]);
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.server_ident");
  // all.sitename is the storage cluster, and the namespace the other two
  // service attributes are unique within.
  EXPECT_EQ(j["resource"]["service.namespace"], "T1_DE_KIT");
  EXPECT_EQ(j["resource"]["service.name"], "manager");
  // Unique per running daemon, unlike &inst= which is one value for a whole
  // fleet of storage nodes.
  EXPECT_EQ(j["resource"]["service.instance.id"], "srv.example.org:1094");
  EXPECT_EQ(j["resource"]["server.address"], "srv.example.org");
  EXPECT_FALSE(j["resource"].contains("host.name"));
  EXPECT_FALSE(j["resource"].contains("xrootd.server.instance"));
  EXPECT_FALSE(j["resource"].contains("xrootd.server.site"));
  EXPECT_FALSE(j["resource"].contains("xrootd.server.program"));
  EXPECT_EQ(j["resource"]["process.executable.name"], "xrootd");
  EXPECT_EQ(j["resource"]["service.version"], "v6.1.0");
  EXPECT_EQ(j["resource"]["server.port"], 1094);
  // No --site configured, so documents carry no site at all -- the knob is
  // inert by default.
  EXPECT_FALSE(j["resource"].contains("xrootd.site"));
  EXPECT_EQ(dec.GetStats().mapIdnt, 2u);
}

// The site is not on the monitoring wire: all.sitename names the storage
// cluster, and one site holds several. It comes from the collector's own
// configuration instead, on the deployment model of one collector per site,
// and rides on every document alongside the cluster the server advertises.
TEST(Decoder, ConfiguredSiteTagsEveryDocument)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetSite("CERN-PROD");

  std::string info = "=/xrootd.4321:99@srv.example.org"
                     "\n&site=eoscms&port=1094&inst=fst&pgm=xrootd&ver=v6";
  W body; body.u32(0);
  std::vector<unsigned char> pl = body.b;
  pl.insert(pl.end(), info.begin(), info.end());
  auto pkt = packet('=', kStod, pl);
  dec.Process("srv:9930", (const char*)pkt.data(), pkt.size());

  ASSERT_EQ(docs.size(), 1u);
  json j = json::parse(docs[0]);
  EXPECT_EQ(j["resource"]["xrootd.site"], "CERN-PROD");
  // Site and cluster are independent: one site holds several clusters, so the
  // collector's site must not be confused with the server's all.sitename.
  EXPECT_EQ(j["resource"]["service.namespace"], "eoscms");
  // The scope keeps naming the software that produced the record.
  EXPECT_EQ(j["scope"]["name"], "xrdmoncollect");
}

// An unnamed daemon -- no -n, so the ident carries xrootd's "anon" filler --
// must not report "anon" as its service name: every unnamed daemon in the
// world would share one. semconv's fallback is the program name, which also
// keeps such a server reporting service.name=xrootd exactly as before.
TEST(Decoder, AnonInstanceFallsBackToProgram)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });

  std::string info = "=/xrootd.4321:99@srv.example.org"
                     "\n&site=T1_DE_KIT&port=1094&inst=anon&pgm=xrootd&ver=v6";
  W body; body.u32(0);
  std::vector<unsigned char> pl = body.b;
  pl.insert(pl.end(), info.begin(), info.end());
  auto pkt = packet('=', kStod, pl);
  dec.Process("srv:9930", (const char*)pkt.data(), pkt.size());

  ASSERT_EQ(docs.size(), 1u);
  json j = json::parse(docs[0]);
  EXPECT_EQ(j["resource"]["service.name"], "xrootd");
  EXPECT_EQ(j["resource"]["service.instance.id"], "srv.example.org:1094");
}

TEST(Decoder, GStreamForwarded)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); },
                   nullptr, false, false, /*gstream=*/true);

  W payload;
  payload.u32(1700000000);                 // tBeg
  payload.u32(1700000060);                 // tEnd
  payload.u64(((uint64_t)'O' << 56) | 7);  // sID, provider 'O' = oss
  payload.raw(std::string("{\"event\":\"oss_stats\",\"reads\":5}"));
  auto pkt = packet('g', kStod, payload.b);
  dec.Process("h:1", (const char*)pkt.data(), pkt.size());

  ASSERT_EQ(docs.size(), 1u);
  json j = json::parse(docs[0]);
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.gstream");
  EXPECT_EQ(j["attributes"]["xrootd.gstream.provider"], "oss");
  EXPECT_EQ(j["attributes"]["xrootd.gstream.data"]["reads"], 5);
  EXPECT_EQ(dec.GetStats().gevents, 1u);
}

namespace
{
// A 'g' (g-stream) packet for one provider carrying a single JSON record.
std::vector<unsigned char> gPacket(char prov, const std::string& jsonRec)
{
   W payload;
   payload.u32(1700000000);                  // tBeg
   payload.u32(1700000060);                  // tEnd
   payload.u64(((uint64_t)(unsigned char)prov << 56) | 7);  // sID + provider
   payload.raw(jsonRec);
   return packet('g', kStod, payload.b);
}
}

TEST(Decoder, GStreamOssMetricsDelta)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  // First snapshot establishes the baseline (no counter movement).
  auto p1 = gPacket('O', "{\"event\":\"oss_stats\",\"reads\":100,\"writes\":10,"
                         "\"slow_reads\":4}");
  dec.Process("h:1", (const char*)p1.data(), p1.size());
  // Second snapshot: +50 reads, +5 writes, +1 slow_read.
  auto p2 = gPacket('O', "{\"event\":\"oss_stats\",\"reads\":150,\"writes\":15,"
                         "\"slow_reads\":5}");
  dec.Process("h:1", (const char*)p2.data(), p2.size());

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_oss_ops_total{cluster=\"unknown\",server=\"h\",op=\"read\"} 50"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_oss_ops_total{cluster=\"unknown\",server=\"h\",op=\"write\"} 5"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_oss_slow_ops_total{cluster=\"unknown\",server=\"h\",op=\"read\"} 1"),
            std::string::npos) << out;
}

namespace
{
// A g-stream datagram in `send json` form (xrootd.mongstream ... send json): a
// header object (code 'g', gs.type = provider) followed by one payload record,
// newline-delimited, instead of the binary XrdXrootdMonGS protocol.
std::string gJson(char prov, const std::string& jsonRec, int pseq)
{
   return std::string("{\"code\":\"g\",\"pseq\":") + std::to_string(pseq)
        + ",\"stod\":" + std::to_string(kStod)
        + ",\"sid\":123,\"gs\":{\"type\":\"" + prov
        + "\",\"tbeg\":1700000000,\"tend\":1700000060}}\n" + jsonRec + "\n";
}
}

TEST(Decoder, JsonGStreamForwarded)
{
  // A `send json` g-stream leads with '{' rather than a binary code byte; it
  // must be decoded into the same document as the binary path, not rejected as
  // bad_plen.
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); },
                   nullptr, false, false, /*gstream=*/true);

  auto p = gJson('H', "{\"HTTP_GET_200\":{\"count\":240,\"success\":240}}", 3);
  EXPECT_TRUE(dec.Process("h:1", p.data(), (int)p.size()));

  ASSERT_EQ(docs.size(), 1u);
  json j = json::parse(docs[0]);
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.gstream");
  EXPECT_EQ(j["attributes"]["xrootd.gstream.provider"], "http");
  EXPECT_EQ(j["attributes"]["xrootd.gstream.data"]["HTTP_GET_200"]["count"], 240);
  EXPECT_EQ(dec.GetStats().gevents, 1u);
  EXPECT_EQ(dec.GetStats().malformed, 0u);   // not flagged bad_plen
  EXPECT_EQ(dec.GetStats().unknown, 0u);
}

TEST(Decoder, JsonGStreamNohdrProviderUnknown)
{
  // `send json nohdr` omits the header, so the datagram leads straight with a
  // payload object. It is still forwarded (provider unknown), not rejected.
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); },
                   nullptr, false, false, /*gstream=*/true);

  std::string p = "{\"some_event\":{\"n\":1}}\n";
  EXPECT_TRUE(dec.Process("h:1", p.data(), (int)p.size()));
  ASSERT_EQ(docs.size(), 1u);
  json j = json::parse(docs[0]);
  EXPECT_EQ(j["attributes"]["xrootd.gstream.provider"], "unknown");
  EXPECT_EQ(dec.GetStats().malformed, 0u);
}

TEST(Decoder, JsonGStreamOssMetricsDelta)
{
  // The metrics-aggregation path works identically whether the g-stream arrives
  // in binary or `send json` form.
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  auto p1 = gJson('O', "{\"event\":\"oss_stats\",\"reads\":100,\"writes\":10,"
                       "\"slow_reads\":4}", 1);
  dec.Process("h:1", p1.data(), (int)p1.size());
  auto p2 = gJson('O', "{\"event\":\"oss_stats\",\"reads\":150,\"writes\":15,"
                       "\"slow_reads\":5}", 2);
  dec.Process("h:1", p2.data(), (int)p2.size());

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_oss_ops_total{cluster=\"unknown\",server=\"h\",op=\"read\"} 50"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_oss_ops_total{cluster=\"unknown\",server=\"h\",op=\"write\"} 5"),
            std::string::npos) << out;
}

TEST(Decoder, GStreamPfcAndTpcMetrics)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  auto pfc = gPacket('C', "{\"event\":\"file_close\",\"b_hit\":2048,"
                          "\"b_miss\":1024,\"b_prefetch\":512}");
  dec.Process("h:1", (const char*)pfc.data(), pfc.size());

  auto tpc = gPacket('P', "{\"TPC\":\"xroot\",\"Xeq\":{\"RC\":0,\"Type\":\"pull\"},"
                          "\"Size\":1048576}");
  dec.Process("h:1", (const char*)tpc.data(), tpc.size());

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_pfc_file_closes_total{cluster=\"unknown\",server=\"h\"} 1"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_pfc_bytes_total{cluster=\"unknown\",server=\"h\",source=\"hit\"} 2048"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_tpc_total{cluster=\"unknown\",server=\"h\",network_protocol_name=\"xroot\",type=\"pull\",result=\"ok\"} 1"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_tpc_bytes_total{cluster=\"unknown\",server=\"h\",network_protocol_name=\"xroot\",type=\"pull\"} 1048576"),
            std::string::npos) << out;
}

TEST(Decoder, GStreamThrottleAndHttpMetrics)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  // throttle: baseline then +30 io_total, io_active gauge = 4.
  auto t1 = gPacket('R', "{\"event\":\"throttle_update\",\"io_wait\":1.5,"
                         "\"io_active\":2,\"io_total\":100}");
  dec.Process("h:1", (const char*)t1.data(), t1.size());
  auto t2 = gPacket('R', "{\"event\":\"throttle_update\",\"io_wait\":2.0,"
                         "\"io_active\":4,\"io_total\":130}");
  dec.Process("h:1", (const char*)t2.data(), t2.size());

  // http: baseline then +5 GET/200.
  auto h1 = gPacket('H', "{\"HTTP_GET_200\":{\"count\":10,\"success\":10}}");
  dec.Process("h:1", (const char*)h1.data(), h1.size());
  auto h2 = gPacket('H', "{\"HTTP_GET_200\":{\"count\":15,\"success\":15}}");
  dec.Process("h:1", (const char*)h2.data(), h2.size());

  std::string out; XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_throttle_io_total{cluster=\"unknown\",server=\"h\"} 30"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_throttle_io_active{cluster=\"unknown\",server=\"h\"} 4"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_http_requests_total{cluster=\"unknown\",server=\"h\",http_request_method=\"GET\",http_response_status_code=\"200\"} 5"),
            std::string::npos) << out;
}

//------------------------------------------------------------------------------
// State persistence: SaveState/LoadState round-trip the correlation state so a
// close arriving after a restart still correlates against pre-restart maps.
//------------------------------------------------------------------------------

class StateFile : public Transfer
{
protected:
  std::string path = tempDir() + "xrdmon-state-" +
                     std::to_string(::getpid()) + ".json";
  void TearDown() override {::unlink(path.c_str());}

  // The snapshot has one JSON object on each line. Read them all.
  std::vector<json> readSnapshot()
  {
     std::vector<json> lines;
     std::ifstream in(path);
     for (std::string l; std::getline(in, l); )
         lines.push_back(json::parse(l, nullptr, false));
     return lines;
  }

  void writeSnapshot(const std::vector<json>& lines)
  {
     std::ofstream out(path, std::ios::trunc);
     for (const json& l : lines) out << l.dump() << '\n';
  }

  // Change the lines of one kind ("header", "server", "user", ...) in place.
  void editSnapshot(const std::string& kind,
                    const std::function<void(json&)>& edit)
  {
     std::vector<json> lines = readSnapshot();
     for (json& l : lines)
         if (l.is_object() && l.value("kind", std::string()) == kind) edit(l);
     writeSnapshot(lines);
  }
};

TEST_F(StateFile, CloseCorrelatesAfterReload)
{
  feedUserMap();
  feedOpen();
  ASSERT_TRUE(dec.SaveState(path));

  std::string doc2;
  XrdMonDecode dec2([&](const std::string& d){doc2 = d;});
  std::string note;
  ASSERT_TRUE(dec2.LoadState(path, 900, note));
  EXPECT_NE(note.find("restored 1 server incarnation(s)"), std::string::npos)
      << note;
  EXPECT_FALSE(std::ifstream(path).good());  // single-use snapshot was removed
  EXPECT_GT(dec2.StateWeight(), 0u);       // LRU accounting was rebuilt

  alt = &dec2;
  feedClose();

  ASSERT_FALSE(doc2.empty());
  json j = json::parse(doc2);
  EXPECT_EQ(j["attributes"]["file.path"], "/store/data/file.root");
  EXPECT_EQ(j["attributes"]["user.name"], "alice");
  EXPECT_EQ(j["attributes"]["xrootd.open_seen"], true);
  EXPECT_EQ(j["attributes"]["file.size"], 123456);
  EXPECT_EQ(j["attributes"]["xrootd.operation.duration"], kCloseT - kOpenT);
  EXPECT_EQ(j["resource"]["xrootd.server.id"], 42);

  const XrdMonDecode::Stats& s = dec2.GetStats();
  EXPECT_EQ(s.opens, 1u);       // stats restored from the snapshot...
  EXPECT_EQ(s.closes, 1u);      // ...and advanced by the post-reload close
  EXPECT_EQ(s.orphanCls, 0u);
}

// The snapshot is written on the main thread at shutdown, well away from
// anything that looks like decoding, and a string the encoder refused would
// abort there too -- after the partial write, so the .tmp file would be left
// behind as well. Scrubbing on the way in means the snapshot only ever holds
// what it can encode.
// A spent session is not worth carrying across a restart, and skipping it is
// safe: its disconnect ran DropUserFiles, so it owns no persisted open-file
// entry and dropping it cannot orphan a close. This is most of what a
// long-running collector was writing out and reading back -- a restart used to
// round-trip every finished session the incarnation had ever seen.
TEST_F(StateFile, SnapshotOmitsSpentSessions)
{
  feedUserMap();
  feedDisc(dec, "10.0.0.1:9930", 7);
  ASSERT_TRUE(dec.SaveState(path));

  XrdMonDecode dec2([](const std::string&){});
  std::string note;
  ASSERT_TRUE(dec2.LoadState(path, 900, note));
  EXPECT_NE(note.find("0 user(s)"), std::string::npos) << note;
  EXPECT_EQ(dec2.StateEntries(), 0u);
}

// A live session's idle clock is restored verbatim rather than restarted. A
// restart does not make a client active again, and granting every restored
// entry a fresh full age is what would let a population survive indefinitely
// across restarts -- the opposite of the open-file path, whose TTL detects a
// lost close by absent xfr refreshes that the restart itself interrupts.
TEST_F(StateFile, RestoredUserKeepsItsIdleClock)
{
  const time_t real = time(nullptr);
  dec.SetClock([&]{return real - 3600;});      // the login is an hour old
  feedUserMap();
  ASSERT_TRUE(dec.SaveState(path));

  XrdMonDecode dec2([](const std::string&){});
  std::string note;
  ASSERT_TRUE(dec2.LoadState(path, 900, note));
  ASSERT_EQ(dec2.StateEntries(), 1u);

  // Half an hour: passed long ago in the session's own clock, but not at all
  // if the reload had restamped it.
  dec2.SetUserIdleTTL(1800);
  dec2.ReapServers(real);
  EXPECT_EQ(dec2.GetStats().expiredUsers, 1u)
      << "the reload restarted the idle clock";
}

TEST_F(StateFile, PoisonedStringsSurviveTheSnapshot)
{
  feedUserMap();
  feedOpenId(dec, "10.0.0.1:9930", 100, kLatin1Lfn);
  ASSERT_TRUE(dec.SaveState(path));
  EXPECT_FALSE(std::ifstream(path + ".tmp").good());

  std::string doc2;
  XrdMonDecode dec2([&](const std::string& d){doc2 = d;});
  std::string note;
  ASSERT_TRUE(dec2.LoadState(path, 900, note)) << note;

  alt = &dec2;
  feedClose();

  ASSERT_FALSE(doc2.empty());
  EXPECT_EQ(json::parse(doc2)["attributes"]["file.path"], kRepairedLfn);
  EXPECT_EQ(dec2.GetStats().badUtf8, 1u);   // and the count came back with it
}

// The clock offset describes this collector and this server incarnation, so it
// is still valid after a restart -- and it has to survive, or a disconnect
// arriving before the first new window would have its login mistranslated.
TEST_F(StateFile, ClockOffsetSurvivesReload)
{
  const time_t now = time(nullptr);
  const int32_t skew = 100000;

  time_t clock = now;
  dec.SetClock([&]{ return clock; });
  dec.SetEmitSessions(true);

  feedUserN(dec, "h:1", 7);                                  // connT = now
  clock = now + 10;
  feedF(dec, "h:1", (int32_t)now + 10 + skew, {});           // offset acquired
  ASSERT_TRUE(dec.SaveState(path));

  std::vector<std::string> docs;
  XrdMonDecode dec2([&](const std::string& d){ docs.push_back(d); });
  dec2.SetEmitSessions(true);
  time_t clock2 = now + 60;
  dec2.SetClock([&]{ return clock2; });
  std::string note;
  ASSERT_TRUE(dec2.LoadState(path, 900, note));

  // The disconnect is the first packet after the restart, so the restored
  // offset is the only thing that can place the login on the server's clock.
  feedF(dec2, "h:1", (int32_t)now + 60 + skew, discRec(7));

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  const json& a = j["attributes"];
  EXPECT_EQ(a["xrootd.session.start_time_source"], "connect");
  EXPECT_EQ(a["xrootd.session.start_time"], isoOf(now + skew));
  EXPECT_EQ(a["xrootd.session.duration"].get<double>(), 60.0);
}

// A restored offset is not re-derived, so a corrupted snapshot can carry one
// large enough to push a session time off the epoch -- where isoTime renders an
// empty string, and an empty string in a date field is exactly what a strict
// consumer rejects. The session must still be datable.
TEST_F(StateFile, AbsurdRestoredClockOffsetStillDatesSessions)
{
  dec.SetEmitSessions(true);
  feedUserN(dec, "h:1", 7);
  ASSERT_TRUE(dec.SaveState(path));

  // Corrupt the saved offset.
  editSnapshot("server", [](json& o){ o["clkoff"] = -2000000000; });

  std::vector<std::string> docs;
  XrdMonDecode dec2([&](const std::string& d){ docs.push_back(d); });
  dec2.SetEmitSessions(true);
  dec2.SetEmitSpans(true);
  std::string note;
  ASSERT_TRUE(dec2.LoadState(path, 900, note));

  { auto payload = discRec(7);           // no TOD, so no time on the wire
    auto pkt = packet('f', kStod, payload);
    dec2.Process("h:1", (const char*)pkt.data(), pkt.size()); }

  json j = sessionDoc(docs);
  ASSERT_FALSE(j.is_null());
  const json& a = j["attributes"];
  EXPECT_NE(a["xrootd.session.start_time"].get<std::string>(), "");
  EXPECT_NE(a["xrootd.session.end_time"].get<std::string>(), "");
  EXPECT_GE(a["xrootd.session.duration"].get<double>(), 0.0);
  ASSERT_TRUE(sessionSpan(docs).contains("startTimeUnixNano"));
}

TEST_F(StateFile, StaleSnapshotStartsFresh)
{
  feedUserMap();
  feedOpen();
  ASSERT_TRUE(dec.SaveState(path));

  // Age the snapshot beyond the reload limit.
  editSnapshot("header",
               [](json& h){ h["saved"] = (int64_t)time(nullptr) - 3600; });

  XrdMonDecode dec2([](const std::string&){});
  std::string note;
  EXPECT_FALSE(dec2.LoadState(path, 900, note));
  EXPECT_NE(note.find("starting fresh"), std::string::npos) << note;
  EXPECT_FALSE(std::ifstream(path).good());  // discarded snapshot was removed
  EXPECT_EQ(dec2.GetStats().opens, 0u);
}

TEST_F(StateFile, VersionMismatchStartsFresh)
{
  feedUserMap();
  ASSERT_TRUE(dec.SaveState(path));

  editSnapshot("header", [](json& h){ h["version"] = 999; });

  XrdMonDecode dec2([](const std::string&){});
  std::string note;
  EXPECT_FALSE(dec2.LoadState(path, 900, note));
  EXPECT_NE(note.find("format version"), std::string::npos) << note;
  EXPECT_EQ(dec2.GetStats().mapUser, 0u);
}

TEST_F(StateFile, CorruptSnapshotStartsFresh)
{
  std::ofstream(path) << "this is not json {";

  XrdMonDecode dec2([](const std::string&){});
  std::string note;
  EXPECT_FALSE(dec2.LoadState(path, 900, note));
  EXPECT_NE(note.find("starting fresh"), std::string::npos) << note;
}

TEST_F(StateFile, MissingSnapshotIsSilent)
{
  XrdMonDecode dec2([](const std::string&){});
  std::string note;
  EXPECT_FALSE(dec2.LoadState(path + ".nonexistent", 900, note));
  EXPECT_TRUE(note.empty());
}

// The snapshot is written and read one entry at a time, so that a restart
// needs no second copy of the state in memory. Thus, the file has one small
// JSON object on each line: a header, then each server with its entries after
// it, then an end line.
TEST_F(StateFile, SnapshotHasOneEntryOnEachLine)
{
  feedUserMap();
  feedOpen();
  feedOpenId(dec, "10.0.0.1:9930", 101, "/store/data/other.root");
  ASSERT_TRUE(dec.SaveState(path));

  const std::vector<json> lines = readSnapshot();
  ASSERT_EQ(lines.size(), 6u);   // header, server, user, 2 files, end
  std::vector<std::string> kinds;
  for (const json& l : lines)
     {ASSERT_TRUE(l.is_object());
      kinds.push_back(l.value("kind", std::string()));
     }

  EXPECT_EQ(kinds.front(), "header");
  EXPECT_TRUE(lines.front().contains("version"));
  EXPECT_TRUE(lines.front().contains("saved"));
  EXPECT_EQ(lines.front()["stats"]["opens"], 2);
  EXPECT_EQ(kinds[1], "server");
  EXPECT_EQ(lines[1]["key"], "10.0.0.1:9930|" + std::to_string(kStod));
  EXPECT_EQ(std::count(kinds.begin(), kinds.end(), "user"), 1);
  EXPECT_EQ(std::count(kinds.begin(), kinds.end(), "file"), 2);
  EXPECT_EQ(kinds.back(), "end");
  EXPECT_EQ(lines.back()["servers"], 1);
  EXPECT_EQ(lines.back()["entries"], 3);
}

// A snapshot without its end line is not complete: the collector stopped, or
// the disk was full, before the save ended. The collector restores nothing
// from it, also not the part that it has.
TEST_F(StateFile, IncompleteSnapshotStartsFresh)
{
  feedUserMap();
  feedOpen();
  ASSERT_TRUE(dec.SaveState(path));

  std::vector<json> lines = readSnapshot();
  ASSERT_GT(lines.size(), 2u);
  lines.pop_back();                          // drop the end line
  writeSnapshot(lines);

  XrdMonDecode dec2([](const std::string&){});
  std::string note;
  EXPECT_FALSE(dec2.LoadState(path, 900, note));
  EXPECT_NE(note.find("not complete"), std::string::npos) << note;
  EXPECT_NE(note.find("starting fresh"), std::string::npos) << note;
  EXPECT_EQ(dec2.StateEntries(), 0u);
  EXPECT_EQ(dec2.StateWeight(), 0u);
  EXPECT_EQ(dec2.GetStats().opens, 0u);
  EXPECT_FALSE(std::ifstream(path).good());  // discarded snapshot was removed
}

// The same for a line that is not valid JSON in the middle of the file, and
// for an end line whose counts do not agree with the lines before it.
TEST_F(StateFile, DamagedSnapshotStartsFresh)
{
  for (int kind = 0; kind < 2; kind++)
     {XrdMonDecode dec1([](const std::string&){});
      feedUser7(dec1, "10.0.0.1:9930");
      feedOpenId(dec1, "10.0.0.1:9930", 100, "/store/data/a.root");
      feedOpenId(dec1, "10.0.0.1:9930", 101, "/store/data/b.root");
      ASSERT_TRUE(dec1.SaveState(path));

      std::vector<json> lines = readSnapshot();
      ASSERT_EQ(lines.size(), 6u);
      if (kind == 0)
         {std::ofstream out(path, std::ios::trunc);
          for (std::size_t i = 0; i < lines.size(); i++)
              out << (i == 3 ? std::string("{\"kind\":\"file\",\"id\":10")
                             : lines[i].dump()) << '\n';
         }
         else
         {lines.erase(lines.begin() + 3);     // one entry is missing
          writeSnapshot(lines);
         }

      XrdMonDecode dec2([](const std::string&){});
      std::string note;
      EXPECT_FALSE(dec2.LoadState(path, 900, note)) << kind;
      EXPECT_NE(note.find("starting fresh"), std::string::npos) << note;
      EXPECT_EQ(dec2.StateEntries(), 0u) << kind;
      EXPECT_EQ(dec2.GetStats().opens, 0u) << kind;
     }
}

/******************************************************************************/
/*                    T h e   J S O N   t r e e   s i n k                     */
/******************************************************************************/

// A consumer that re-encodes the document (the OTLP batch) takes it as a tree,
// so the text form exists only for consumers that want text. That makes the
// "no DocSink" path load-bearing: before the tree sink existed, three separate
// guards suppressed everything when the text sink was absent, and no test ever
// reached them because every decoder in this file is built with a live lambda.

TEST(TreeSink, CarriesDocumentsWithNoTextSink)
{
  std::vector<json> trees;
  XrdMonDecode dec(nullptr);                     // no text sink at all
  dec.SetTreeSink([&](const json& j){ trees.push_back(j); });

  feedUserN(dec, "h:1", 7);
  openClose(dec, "h:1", 1, 7, 4096, 1024, 0, "/store/data/a.root");

  ASSERT_EQ(trees.size(), 1u);
  EXPECT_EQ(trees[0]["attributes"]["event.name"], "xrootd.read");
  EXPECT_EQ(trees[0]["attributes"]["file.path"], "/store/data/a.root");
  EXPECT_EQ(dec.GetStats().docs, 1u);
}

// Spans and session rollups take the same exit, and each is gated on its own
// copy of the guard.
TEST(TreeSink, CarriesSpansAndSessionsWithNoTextSink)
{
  std::vector<json> trees;
  XrdMonDecode dec(nullptr);
  dec.SetTreeSink([&](const json& j){ trees.push_back(j); });
  dec.SetEmitSessions(true);
  dec.SetEmitSpans(true);

  feedUserN(dec, "h:1", 7);
  openClose(dec, "h:1", 1, 7, 4096, 1024, 0, "/store/data/a.root");
  feedDisc(dec, "h:1", 7);

  // close log, close span, session log, session span.
  ASSERT_EQ(trees.size(), 4u);
  int logs = 0, spans = 0, sessions = 0;
  for (const json& j : trees)
      {const bool isSpan = j.contains("kind");
       if (isSpan) spans++; else logs++;
       if (!isSpan && j.contains("attributes")
       &&  j["attributes"].value("event.name", std::string()) == "xrootd.session")
          sessions++;
      }
  EXPECT_EQ(logs,   2);
  EXPECT_EQ(spans,  2);
  EXPECT_EQ(sessions, 1);        // the session log (its span reuses the same
                                 // attributes, so match on the envelope)
  EXPECT_EQ(dec.GetStats().spans, 2u);
}

// The g-stream document is built behind its own `if (gstream && doc)` test,
// which does not go through emitDoc's return value -- miss it and every
// --gstream record disappears on an OTLP-only collector.
TEST(TreeSink, CarriesGStreamRecordsWithNoTextSink)
{
  std::vector<json> trees;
  XrdMonDecode dec(nullptr, nullptr, false, false, /*gstream=*/true);
  dec.SetTreeSink([&](const json& j){ trees.push_back(j); });

  auto p = gJson('H', "{\"HTTP_GET_200\":{\"count\":240,\"success\":240}}", 3);
  EXPECT_TRUE(dec.Process("h:1", p.data(), (int)p.size()));

  ASSERT_EQ(trees.size(), 1u);
  EXPECT_EQ(trees[0]["attributes"]["event.name"], "xrootd.gstream");
  EXPECT_EQ(trees[0]["attributes"]["xrootd.gstream.provider"], "http");
  EXPECT_EQ(dec.GetStats().gevents, 1u);
}

// With both installed the two sinks see the same document, once each: the tree
// is exactly what the text deserializes to, so a mixed OpenSearch + OTLP
// collector still serializes only once.
TEST(TreeSink, BothSinksSeeTheSameDocumentOnce)
{
  std::vector<std::string> docs;
  std::vector<json>        trees;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetTreeSink([&](const json& j){ trees.push_back(j); });
  dec.SetEmitSessions(true);
  dec.SetEmitSpans(true);

  feedUserN(dec, "h:1", 7);
  openClose(dec, "h:1", 1, 7, 4096, 1024, 0, "/a.root");
  openClose(dec, "h:1", 2, 7, 4096,    0, 8, "/b.root");
  feedDisc(dec, "h:1", 7);

  ASSERT_EQ(docs.size(), trees.size());
  ASSERT_EQ(docs.size(), 6u);            // 2 closes + 2 spans + session + span
  for (std::size_t i = 0; i < docs.size(); i++)
      EXPECT_EQ(json::parse(docs[i]), trees[i]) << "document " << i;
}

// The filter runs ahead of both sinks, so a tree-only collector exports the
// same documents a text one would -- filtering is a property of the pipeline,
// not of the sink that happens to be attached.
TEST(TreeSink, FilterAppliesToTheTreeSink)
{
  XrdMonFilter flt;
  std::string err;
  std::size_t r = flt.AddRule("no-reads");
  ASSERT_TRUE(flt.AddCondition(r, "event", "xrootd.read", err)) << err;
  ASSERT_TRUE(flt.SetAction(r, "drop", err)) << err;

  std::vector<json> trees;
  XrdMonDecode dec(nullptr);
  dec.SetTreeSink([&](const json& j){ trees.push_back(j); });
  dec.SetFilter(&flt);

  feedUserN(dec, "h:1", 7);
  openClose(dec, "h:1", 1, 7, 4096, 1024, 0, "/a.root");

  EXPECT_TRUE(trees.empty());
  EXPECT_EQ(dec.GetStats().filtered, 1u);
}

// Neither sink installed is still a valid decoder: it correlates and counts,
// and emits nothing. `docs` counts documents the pipeline produced, which is
// deliberately independent of whether a sink was there to take them.
TEST(TreeSink, NoSinkAtAllStillCorrelates)
{
  XrdMonDecode dec(nullptr);
  feedUserN(dec, "h:1", 7);
  openClose(dec, "h:1", 1, 7, 4096, 1024, 0, "/a.root");

  EXPECT_EQ(dec.GetStats().opens,  1u);
  EXPECT_EQ(dec.GetStats().closes, 1u);
  EXPECT_EQ(dec.GetStats().docs,   1u);
  EXPECT_EQ(dec.GetStats().filtered, 0u);   // not filtered -- just unattached
}

//------------------------------------------------------------------------------
// Lifetime of the correlation state. The records in these tests have the
// layout that the server sends: see XrdXrootdMonitor::Map() and
// XrdXrootdMonFile.cc.
//------------------------------------------------------------------------------

namespace
{
// A map record ('u', 'd', 'i', 'T' or 'U'): the dictid, then the text.
void feedMap(XrdMonDecode& dec, const std::string& src, char code,
             uint32_t dictid, const std::string& text, int32_t stod = kStod)
{
   W body; body.u32(dictid); body.raw(text);
   auto pkt = packet(code, stod, body.b);
   dec.Process(src, (const char*)pkt.data(), pkt.size());
}
}

// A failed clone option of open gives an isError record with the operation
// errClone (5). The record has fileID 0, and the lfn is always present.
TEST(Decoder, FailedCloneIsNamed)
{
  XrdMetrics::Collector collector("xrootd");
  std::string doc;
  XrdMonDecode dec([&](const std::string& d){ doc = d; }, nullptr, false,
                   false, false, false, &collector.subsystem("collector"));

  feedMap(dec, "h:1", 'u', 7, "xroot/alice.1:2@wn.example.org\n");
  W body;
  body.u32(0);                                       // fileID
  body.raw(errBlock(3012 /*kXR_FSError*/, 5 /*errClone*/));
  body.u32(7);                                       // user dictid
  body.raw(std::string("/store/data/copy.root")); body.u8(0);
  feedF(dec, "h:1", kCloseT, rec(5 /*isError*/, 0x01 /*hasLFN*/, body.b));

  ASSERT_FALSE(doc.empty());
  json j = json::parse(doc);
  EXPECT_EQ(j["attributes"]["event.name"], "xrootd.clone");
  EXPECT_EQ(j["attributes"]["xrootd.operation.name"], "clone");
  EXPECT_EQ(j["attributes"]["file.path"], "/store/data/copy.root");

  std::string out;
  XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_NE(out.find("xrootd_collector_errors_total{cluster=\"unknown\","
                     "server=\"h\",error_type=\"clone\"} 1"),
            std::string::npos) << out;
}

// The server sends a "d" record for each open when "files" or "io" is on.
// Only the t-stream refers to the dictid of this record. Without trace
// emission the collector does not decode those records, so it must not keep
// the path.
TEST(Decoder, PathMapNotKeptWithoutTraces)
{
  XrdMonDecode dec([](const std::string&){});
  using D = XrdMonDecode::Dict;

  for (uint32_t id = 100; id < 110; id++)
      feedMap(dec, "h:1", 'd', id,
              "xroot/alice.1:2@wn.example.org\n/store/data/f.root");

  EXPECT_EQ(dec.GetStats().mapPath, 10u);
  EXPECT_EQ(dec.StateEntries(D::Paths), 0u);
  EXPECT_EQ(dec.StateEntries(), 0u);
}

// With trace emission, the close record of the t-stream is the last record
// that refers to the dictid of a "d" record. The path names the file in the
// documents up to the close, and then the collector drops it.
TEST(Decoder, TraceCloseReleasesThePath)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); },
                   nullptr, false, /*traces=*/true);
  using D = XrdMonDecode::Dict;

  feedMap(dec, "h:1", 'd', 50,
          "xroot/alice.1:2@wn.example.org\n/path/f.root");
  feedMap(dec, "h:1", 'd', 51,
          "xroot/alice.1:2@wn.example.org\n/path/g.root");
  ASSERT_EQ(dec.StateEntries(D::Paths), 2u);

  W payload;
  { std::vector<unsigned char> a0(8, 0); a0[0] = 0xe0;     // WINDOW
    payload.raw(trace(a0, 0, 1700000000)); }
  { std::vector<unsigned char> a0(8, 0); a0[0] = 0x80;     // OPEN
    payload.raw(trace(a0, 0, 50)); }
  { payload.raw(trace(u64v(4096), 1024, 50)); }            // read
  { std::vector<unsigned char> a0(8, 0); a0[0] = 0xc0;     // CLOSE
    payload.raw(trace(a0, 0, 50)); }
  auto pkt = packet('t', kStod, payload.b);
  dec.Process("h:1", (const char*)pkt.data(), pkt.size());

  ASSERT_EQ(docs.size(), 3u);
  for (const auto& d : docs)
      EXPECT_EQ(json::parse(d)["attributes"]["file.path"], "/path/f.root") << d;

  // File 50 is closed. File 51 is still open.
  EXPECT_EQ(dec.StateEntries(D::Paths), 1u);
}

// The SciTokens plugin reports the token for each authorized I/O request, and
// the server reports the SciTags of each open. Each record has a new dictid
// and the same "Uc". The collector keeps one entry for each user.
TEST(Decoder, RepeatedTokenRecordsKeepOneEntry)
{
  XrdMonDecode dec([](const std::string&){});
  using D = XrdMonDecode::Dict;
  const std::string who = "xroot/alice.1:2@wn.example.org\n";

  feedMap(dec, "h:1", 'u', 7, who);
  for (uint32_t id = 20; id < 30; id++)
     {feedMap(dec, "h:1", 'T', id, who + "&Uc=7&s=sub&n=alice&o=cms&r=&g=");
      feedMap(dec, "h:1", 'U', id + 100, who + "&Uc=7&Ec=2&Ac=7");
     }

  EXPECT_EQ(dec.StateEntries(D::Tokens),   1u);
  EXPECT_EQ(dec.StateEntries(D::Activity), 1u);
}

namespace
{
// A session with one of each record that refers to it: the 'u' record, an
// 'i' record (same user name), and a 'T' and a 'U' record ("Uc").
void feedSessionMaps(XrdMonDecode& dec, const std::string& src, uint32_t user)
{
   const std::string who = "xroot/alice." + std::to_string(user)
                         + ":2@wn.example.org\n";
   feedMap(dec, src, 'u', user, who);
   feedMap(dec, src, 'i', user + 1000, who + "myapp");
   feedMap(dec, src, 'T', user + 2000,
           who + "&Uc=" + std::to_string(user) + "&s=sub&n=alice&o=cms&r=&g=");
   feedMap(dec, src, 'U', user + 3000,
           who + "&Uc=" + std::to_string(user) + "&Ec=2&Ac=7");
}
}

// The 'i', 'T' and 'U' entries of a session are only reachable through its
// user entry. When the user entry expires after the disconnect, they go too.
TEST(Decoder, ExpiredUserTakesItsMapsAlong)
{
  const time_t t0 = 1700000000;
  XrdMonDecode dec([](const std::string&){});
  dec.SetClock([&]{return t0;});
  dec.SetUserTTL(300);
  using D = XrdMonDecode::Dict;

  feedSessionMaps(dec, "h:1", 7);
  feedSessionMaps(dec, "h:1", 8);
  ASSERT_EQ(dec.StateEntries(), 8u);

  feedDisc(dec, "h:1", 7);
  dec.ReapServers(t0 + 301);

  // The session of user 8 is still connected.
  EXPECT_EQ(dec.StateEntries(D::Users),    1u);
  EXPECT_EQ(dec.StateEntries(D::Infos),    1u);
  EXPECT_EQ(dec.StateEntries(D::Tokens),   1u);
  EXPECT_EQ(dec.StateEntries(D::Activity), 1u);
  EXPECT_EQ(dec.StateEntries(), 4u);
}

// The same for a user entry that the memory budget evicts.
TEST(Decoder, EvictedUserTakesItsMapsAlong)
{
  XrdMonDecode dec([](const std::string&){});
  using D = XrdMonDecode::Dict;

  feedSessionMaps(dec, "h:1", 7);
  ASSERT_EQ(dec.StateEntries(), 4u);

  // One entry over the cap: the user entry of 7 is the oldest, and goes.
  dec.SetMaxEntries(4);
  feedMap(dec, "h:1", 'u', 8, "xroot/bob.8:2@wn.example.org\n");

  EXPECT_EQ(dec.StateEntries(D::Users),    1u);
  EXPECT_EQ(dec.StateEntries(D::Infos),    0u);
  EXPECT_EQ(dec.StateEntries(D::Tokens),   0u);
  EXPECT_EQ(dec.StateEntries(D::Activity), 0u);
}

// With "fstat", the server sends an isDisc record for each connection that
// ends. The user dictid is 0 for a bound stream (kXR_bind), for a connection
// that did not log in or authenticate, and when "user" is off. Such a record
// ends no session.
TEST(Decoder, DisconnectWithoutUserIsNoSession)
{
  XrdMetrics::Collector collector("xrootd");
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); }, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));
  dec.SetEmitSessions(true);
  dec.SetEmitSpans(true);

  feedUserN(dec, "h:1", 7);
  for (int i = 0; i < 5; i++) feedDisc(dec, "h:1", 0);

  EXPECT_TRUE(docs.empty());
  EXPECT_EQ(dec.GetStats().discs, 5u);   // the records are still counted

  std::string out;
  XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  EXPECT_EQ(out.find("xrootd_collector_sessions_total"), std::string::npos)
      << out;
  EXPECT_EQ(out.find("xrootd_collector_session_duration_seconds_count"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_sessions_open{cluster=\"unknown\","
                     "server=\"h\"} 1"), std::string::npos) << out;

  feedDisc(dec, "h:1", 7);               // the real one
  out.clear();
  XrdMetrics::PrometheusTextSerializer ser2(out); collector.serialize(ser2);
  EXPECT_NE(out.find("xrootd_collector_sessions_total{cluster=\"unknown\","
                     "server=\"h\"} 1"), std::string::npos) << out;
}

// The server sends the close records of a session before its isDisc record,
// so the disconnect ends all files that the session still has. This does not
// depend on the 'u' record: its datagram can be lost, or its entry evicted.
TEST(Decoder, DisconnectSweepsOpensWithoutTheUserMap)
{
  XrdMonDecode dec([](const std::string&){});
  using D = XrdMonDecode::Dict;

  feedF(dec, "h:1", kOpenT, openRec(1, 7, "/a.root"));
  feedF(dec, "h:1", kOpenT, openRec(2, 7, "/b.root"));
  feedF(dec, "h:1", kOpenT, openRec(3, 8, "/c.root"));   // another session
  ASSERT_EQ(dec.StateEntries(D::Files), 3u);

  feedDisc(dec, "h:1", 7);
  EXPECT_EQ(dec.StateEntries(D::Files), 1u);
  EXPECT_EQ(dec.GetStats().staleOpens, 2u);
}

// The same when the 'u' record comes after the open record. The two records
// are in different datagrams, so UDP can change their order.
TEST(Decoder, DisconnectSweepsOpensThatPrecedeTheUserMap)
{
  XrdMonDecode dec([](const std::string&){});
  using D = XrdMonDecode::Dict;

  feedF(dec, "h:1", kOpenT, openRec(1, 7, "/a.root"));
  feedUserN(dec, "h:1", 7);
  feedDisc(dec, "h:1", 7);

  EXPECT_EQ(dec.StateEntries(D::Files), 0u);
  EXPECT_EQ(dec.GetStats().staleOpens, 1u);
}

// A user entry does not expire while the session has an open file. When the
// file TTL removes a file whose close record was lost, the session has no
// open file any more, and the idle TTL can take the user entry.
TEST(Decoder, IdleUserExpiresAfterItsLeakedOpenExpires)
{
  time_t now = 1700000000;
  const time_t t0 = now;
  XrdMonDecode dec([](const std::string&){});
  dec.SetClock([&]{return now;});
  dec.SetFileTTL(600);
  dec.SetUserIdleTTL(3600);

  feedUserN(dec, "h:1", 7);
  feedOpenId(dec, "h:1", 1, "/a.root");       // user dictid 7
  feedXfrId(dec, "h:1", 1);                   // the server reports "xfr"

  dec.ReapServers(t0 + 7200);
  EXPECT_EQ(dec.GetStats().staleOpens,   1u);
  EXPECT_EQ(dec.GetStats().expiredUsers, 1u);
  EXPECT_EQ(dec.StateEntries(), 0u);
}

namespace
{
// One incarnation of a server reports a session with an open file: a 'u'
// record, then an f-stream packet. The isTime record of the packet has the
// server id, which stays the same when the server starts again. The source
// port and the start time (stod) change.
void feedIncarnation(XrdMonDecode& dec, const std::string& src, int32_t stod,
                     int64_t sID)
{
   feedMap(dec, src, 'u', 7, "xroot/alice.1:2@wn.example.org\n", stod);
   auto payload = todRec(stod + 10, sID);
   auto r = openRec(1, 7, "/store/data/a.root");
   payload.insert(payload.end(), r.begin(), r.end());
   auto pkt = packet('f', stod, payload);
   dec.Process(src, (const char*)pkt.data(), pkt.size());
}

// The '=' record of a server: "=/<user>.<pid>:<sid>@<host>" and the CGI.
void feedIdentOf(XrdMonDecode& dec, const std::string& src, int32_t stod,
                 int pid, int64_t sID)
{
   feedMap(dec, src, '=', 0,
           "=/xrootd." + std::to_string(pid) + ":" + std::to_string(sID)
           + "@srv.example.org\n&site=S&port=1094&inst=anon&pgm=xrootd&ver=v6",
           stod);
}
}

// A dictid has a meaning in one incarnation only, and a server that stops
// sends no close and no isDisc records. So when a server starts again,
// all the state of its old incarnation is dead. The server id and the source
// address show that the two incarnations are the same server.
TEST(Decoder, NewIncarnationEndsTheOldOne)
{
  XrdMonDecode dec([](const std::string&){});
  using D = XrdMonDecode::Dict;

  feedIncarnation(dec, "10.0.0.1:40001", 1700000000, 4242);
  ASSERT_EQ(dec.StateEntries(), 2u);

  feedIncarnation(dec, "10.0.0.1:40002", 1700050000, 4242);
  EXPECT_EQ(dec.StateEntries(D::Users), 1u);
  EXPECT_EQ(dec.StateEntries(D::Files), 1u);
  EXPECT_EQ(dec.StateEntries(), 2u);
}

// The '=' record also has the server id, and it is the first record that a
// server sends. It ends the old incarnation before any other record comes.
TEST(Decoder, IdentOfANewIncarnationEndsTheOldOne)
{
  XrdMonDecode dec([](const std::string&){});

  feedIdentOf(dec, "10.0.0.1:40001", 1700000000, 100, 4242);
  feedMap(dec, "10.0.0.1:40001", 'u', 7, "xroot/alice.1:2@wn.example.org\n",
          1700000000);
  ASSERT_EQ(dec.StateEntries(), 1u);

  feedIdentOf(dec, "10.0.0.1:40002", 1700050000, 200, 4242);
  EXPECT_EQ(dec.StateEntries(), 0u);
}

// Two servers on one host have different server ids (the port is part of
// it), and a server on another host has another address. Neither is a new
// incarnation of the first server.
TEST(Decoder, AnotherServerDoesNotEndAnIncarnation)
{
  XrdMonDecode dec([](const std::string&){});

  feedIncarnation(dec, "10.0.0.1:40001", 1700000000, 4242);
  feedIncarnation(dec, "10.0.0.1:40002", 1700050000, 5555);  // other server
  feedIncarnation(dec, "10.0.0.2:40001", 1700050000, 4242);  // other host
  EXPECT_EQ(dec.StateEntries(), 6u);
}

// A late datagram of the old incarnation does not end the new one.
TEST(Decoder, OldIncarnationDoesNotEndTheNewOne)
{
  XrdMonDecode dec([](const std::string&){});

  feedIncarnation(dec, "10.0.0.1:40002", 1700050000, 4242);
  feedIncarnation(dec, "10.0.0.1:40001", 1700000000, 4242);  // late
  EXPECT_GE(dec.StateEntries(), 2u);

  // The next packet of the new incarnation still finds its state.
  auto payload = todRec(1700050020, 4242);
  auto r = closeRec(1);
  payload.insert(payload.end(), r.begin(), r.end());
  auto pkt = packet('f', 1700050000, payload);
  dec.Process("10.0.0.1:40002", (const char*)pkt.data(), pkt.size());
  EXPECT_EQ(dec.GetStats().orphanCls, 0u);
}

// The gauges of a server follow its new incarnation.
TEST(Decoder, NewIncarnationTakesOverTheGauges)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));

  feedIdentOf(dec, "10.0.0.1:40001", 1700000000, 100, 4242);
  feedIncarnation(dec, "10.0.0.1:40001", 1700000000, 4242);
  feedIdentOf(dec, "10.0.0.1:40002", 1700050000, 200, 4242);

  std::string out;
  XrdMetrics::PrometheusTextSerializer ser(out); collector.serialize(ser);
  const std::string id = "{cluster=\"S\",server=\"srv.example.org\"} ";
  EXPECT_NE(out.find("xrootd_collector_files_open" + id + "0"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_sessions_open" + id + "0"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_servers{cluster=\"S\"} 1"),
            std::string::npos) << out;
  EXPECT_NE(out.find("version=\"v6\"} 1"), std::string::npos) << out;
}

namespace
{
// The exposition of a registry
std::string scrapeOf(const XrdMetrics::Collector& collector)
{
   std::string out;
   XrdMetrics::PrometheusTextSerializer ser(out);
   collector.serialize(ser);
   return out;
}

// The '=' record of the server srv.example.org with a version
void feedIdentWithVersion(XrdMonDecode& dec, const std::string& src,
                          int32_t stod, int64_t sID, const std::string& ver)
{
   feedMap(dec, src, '=', 0,
           "=/xrootd.100:" + std::to_string(sID)
           + "@srv.example.org\n&site=S&port=1094&inst=anon&pgm=xrootd&ver=" + ver,
           stod);
}
}

// An old incarnation which the server TTL removes must not take the series of
// the server with it, when a newer incarnation has the same labels.
TEST(Decoder, ReapKeepsTheSeriesOfAServerWithAnotherIncarnation)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));
  time_t now = 1000;
  dec.SetClock([&]{return now;});
  dec.SetServerTTL(3000);

  // Another server id: the new incarnation does not end the old one itself
  feedIdentOf(dec, "10.0.0.1:40001", 1700000000, 100, 4242);
  now = 5000;
  feedIdentOf(dec, "10.0.0.1:40002", 1700050000, 200, 4343);
  feedIdentOf(dec, "10.0.0.1:40002", 1700050000, 200, 4343);   // counted by name

  dec.ReapServers(6000);
  ASSERT_EQ(dec.GetStats().reaped, 1u);

  const std::string out = scrapeOf(collector);
  EXPECT_NE(out.find("xrootd_collector_packets_total{cluster=\"S\","
                     "server=\"srv.example.org\",stream=\"=\",provider=\"\"} "),
            std::string::npos) << out;
  EXPECT_NE(out.find("server=\"srv.example.org\",ip=\"10.0.0.1\","
                     "instance_name=\"anon\",program=\"xrootd\",version=\"v6\"} 1"),
            std::string::npos) << out;
}

// A server which starts again with another version has one identity, not one
// for each version which it had.
TEST(Decoder, ARestartedServerLeavesNoIdentityOfItsOldVersion)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));

  // The second record of each incarnation is counted under the name
  feedIdentWithVersion(dec, "10.0.0.1:40001", 1700000000, 4242, "v6.2.1");
  feedIdentWithVersion(dec, "10.0.0.1:40001", 1700000000, 4242, "v6.2.1");
  feedIdentWithVersion(dec, "10.0.0.1:40002", 1700050000, 4242, "v6.3.0");
  feedIdentWithVersion(dec, "10.0.0.1:40002", 1700050000, 4242, "v6.3.0");
  ASSERT_EQ(dec.GetStats().superseded, 1u);

  const std::string out = scrapeOf(collector);
  EXPECT_EQ(out.find("version=\"v6.2.1\""), std::string::npos) << out;
  EXPECT_NE(out.find("version=\"v6.3.0\"} 1"), std::string::npos) << out;
  // the counters of the server continue: one packet of each incarnation
  EXPECT_NE(out.find("xrootd_collector_packets_total{cluster=\"S\","
                     "server=\"srv.example.org\",stream=\"=\",provider=\"\"} 2"),
            std::string::npos) << out;
}

namespace
{
// One session of a client program which reads 4096 bytes of one file
void feedTransferOf(XrdMonDecode& dec, uint32_t user, const std::string& app)
{
   feedMap(dec, "10.0.0.1:9930", 'u', user,
           "xroot/alice." + std::to_string(user) + ":4@wn.example.org\n&x=" + app);
   { W body; body.u32(100); body.u64(123456); body.u32(user);
     std::string lfn = "/store/f.root"; body.raw(lfn); body.u8(0);
     auto payload = todRec(kOpenT, 42);
     auto r = rec(1 /*isOpen*/, 0x03, body.b);
     payload.insert(payload.end(), r.begin(), r.end());
     auto pkt = packet('f', kStod, payload);
     dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
   { W body; body.u32(100); body.u64(4096); body.u64(0); body.u64(0);
     auto payload = todRec(kCloseT, 42);
     auto r = rec(0 /*isClose*/, 0, body.b);
     payload.insert(payload.end(), r.begin(), r.end());
     auto pkt = packet('f', kStod, payload);
     dec.Process("10.0.0.1:9930", (const char*)pkt.data(), pkt.size()); }
}

const std::string kAppSeries = "xrootd_collector_app_io_bytes_total{cluster=\"unknown\",app=\"";
}

//------------------------------------------------------------------------------
// Times of the records of an f-stream packet. The records have no time of
// their own: the packet has the time of its first record and of its flush.
// The 'u' record of a session comes at once, so its arrival gives the time of
// the login, and thus a bound for the records of the session.
//------------------------------------------------------------------------------

namespace {
std::vector<json> sessionDocs(const std::vector<std::string>& docs)
{
   std::vector<json> out;
   for (const auto& d : docs)
      {json x = json::parse(d);
       if (!x.contains("kind") && x.contains("attributes")
       &&  x["attributes"].value("event.name", std::string()) == "xrootd.session")
          out.push_back(x["attributes"]);
      }
   return out;
}

// An f-stream packet with the window [beg, end] and the records.
void feedWindow(XrdMonDecode& dec, const std::string& src, int32_t beg, int32_t end,
                const std::vector<std::vector<unsigned char>>& recs)
{
   auto payload = todRec(beg, end, (uint16_t)recs.size(), 42);
   for (const auto& r : recs) payload.insert(payload.end(), r.begin(), r.end());
   auto pkt = packet('f', kStod, payload);
   dec.Process(src, (const char*)pkt.data(), pkt.size());
}
}

// Three short sessions at the start of a window of 60 s. Each one opens a
// file right after its login, closes it and disconnects. The end of a session
// is before the login of the next one.
TEST(Decoder, FStreamTimesAreBoundByTheLoginsOfTheSessions)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);
  time_t now = kOpenT + 100;
  dec.SetClock([&now]{return now;});

  // an earlier packet gives the difference of the two clocks (zero)
  feedWindow(dec, "h:1", (int32_t)now, (int32_t)now, {});

  const int32_t W = kOpenT + 100;
  now = W + 1; feedUserN(dec, "h:1", 1);
  now = W + 5; feedUserN(dec, "h:1", 2);
  now = W + 9; feedUserN(dec, "h:1", 3);
  now = W + 60;
  feedWindow(dec, "h:1", W + 1, W + 60,
     {openRec(101, 1, "/a"), closeRec(101), discRec(1),
      openRec(102, 2, "/b"), closeRec(102), discRec(2),
      openRec(103, 3, "/c"), closeRec(103), discRec(3)});

  auto s = sessionDocs(docs);
  ASSERT_EQ(s.size(), 3u);
  EXPECT_EQ(s[0]["xrootd.session.start_time"], isoOf(W + 1));
  EXPECT_LE(s[0]["xrootd.session.duration"].get<double>(), 4.0);
  EXPECT_EQ(s[1]["xrootd.session.start_time"], isoOf(W + 5));
  EXPECT_LE(s[1]["xrootd.session.duration"].get<double>(), 4.0);
  EXPECT_EQ(s[2]["xrootd.session.start_time"], isoOf(W + 9));
}

// A session without a file (a stat, or an open which failed) has only its
// isDisc record. The disconnect is not before the login.
TEST(Decoder, FStreamDisconnectIsNotBeforeTheLogin)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);
  time_t now = kOpenT + 100;
  dec.SetClock([&now]{return now;});
  feedWindow(dec, "h:1", (int32_t)now, (int32_t)now, {});

  const int32_t W = kOpenT + 100;
  now = W + 30; feedUserN(dec, "h:1", 4);
  now = W + 40; feedUserN(dec, "h:1", 1);
  now = W + 60;
  feedWindow(dec, "h:1", W + 1, W + 60,
     {discRec(4), openRec(101, 1, "/a"), closeRec(101), discRec(1)});

  auto s = sessionDocs(docs);
  ASSERT_EQ(s.size(), 2u);
  EXPECT_EQ(s[0]["xrootd.session.start_time_source"], "connect");
  EXPECT_EQ(s[0]["xrootd.session.start_time"], isoOf(W + 30));
  EXPECT_LE(s[0]["xrootd.session.duration"].get<double>(), 10.0);
  EXPECT_EQ(s[1]["xrootd.session.start_time"], isoOf(W + 40));
}

// A session which was open before the window gives no bound: its records
// keep their place between the bounds of the other records.
TEST(Decoder, FStreamTimesWithoutLoginsStayInTheWindow)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetEmitSessions(true);
  time_t now = kOpenT + 10;
  dec.SetClock([&now]{return now;});
  feedWindow(dec, "h:1", (int32_t)now, (int32_t)now, {});
  feedUserN(dec, "h:1", 1);                  // long before the window

  const int32_t W = kOpenT + 100;
  now = W + 60;
  feedWindow(dec, "h:1", W, W + 60,
     {openRec(101, 1, "/a"), closeRec(101), discRec(1)});

  auto s = sessionDocs(docs);
  ASSERT_EQ(s.size(), 1u);
  EXPECT_EQ(s[0]["xrootd.session.start_time"], isoOf(kOpenT + 10));
  EXPECT_EQ(s[0]["xrootd.session.end_time"],   isoOf(W + 60));
}

// The server leaves a method and status without requests out of its HTTP
// report (XrdHttpMon::GetMonitoringJson). So when a key comes for the first
// time after an earlier report of the server, all its requests are new.
TEST(Decoder, HttpRequestsOfANewMethodAndStatusAreAllCounted)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  auto h1 = gPacket('H', "{\"HTTP_GET_200\":{\"count\":10,\"success\":10}}");
  dec.Process("h:1", (const char*)h1.data(), h1.size());
  auto h2 = gPacket('H', "{\"HTTP_GET_200\":{\"count\":10,\"success\":10},"
                         "\"HTTP_COPY_202\":{\"count\":2,\"success\":2},"
                         "\"HTTP_COPY_403\":{\"count\":1,\"success\":1}}");
  dec.Process("h:1", (const char*)h2.data(), h2.size());

  const std::string pre = "xrootd_collector_http_requests_total"
                          "{cluster=\"unknown\",server=\"h\",http_request_method=\"COPY\",http_response_status_code=\"";
  const std::string out = scrapeOf(collector);
  EXPECT_NE(out.find(pre + "202\"} 2"), std::string::npos) << out;
  EXPECT_NE(out.find(pre + "403\"} 1"), std::string::npos) << out;
}

// The first report which the collector gets from a server has the requests
// from before the collector saw the server: it is only the base.
TEST(Decoder, HttpRequestsOfTheFirstReportAreTheBase)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));

  auto h1 = gPacket('H', "{\"HTTP_GET_200\":{\"count\":10,\"success\":10}}");
  dec.Process("h:1", (const char*)h1.data(), h1.size());

  EXPECT_EQ(scrapeOf(collector).find("xrootd_collector_http_requests_total"),
            std::string::npos);
}

// A sender of packets which are too short for a header gets no server entry,
// so the reap of a server does not remove its series.
TEST(Decoder, ReapRemovesTheSeriesOfASenderWithoutAServer)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));
  dec.SetServerTTL(60);

  const char junk[4] = {'u', 0, 0, 4};
  dec.Process("scanner:9", junk, sizeof(junk));
  const std::string series = "xrootd_collector_malformed_packets_total{cluster=\"unknown\","
                             "server=\"scanner\",stream=\"u\",reason=\"short_packet\"} 1";
  EXPECT_NE(scrapeOf(collector).find(series), std::string::npos);

  dec.ReapServers(time(nullptr) + 30);
  EXPECT_NE(scrapeOf(collector).find(series), std::string::npos);

  dec.ReapServers(time(nullptr) + 3600);
  EXPECT_EQ(scrapeOf(collector).find("server=\"scanner\""), std::string::npos)
      << scrapeOf(collector);
}

// The series stays when a server entry has the same labels.
TEST(Decoder, ReapKeepsTheSeriesOfASenderWithAServer)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr,
                   false, false, false, false, &collector.subsystem("collector"));
  dec.SetServerTTL(60);

  const char junk[4] = {'u', 0, 0, 4};
  dec.Process("h:9", junk, sizeof(junk));
  time_t now = time(nullptr);
  dec.SetClock([&now]{return now;});
  now += 3600;
  feedSessionMaps(dec, "h:1", 7);          // a live server with the same labels

  dec.ReapServers(now);
  EXPECT_NE(scrapeOf(collector).find("xrootd_collector_malformed_packets_total{cluster=\"unknown\","
                                     "server=\"h\""), std::string::npos)
      << scrapeOf(collector);
}

// The name of the client program comes from the client, and many jobs have a
// name of their own. The series of a program which sends no more data must
// end, or the metric fills up to the series limit of XrdMetrics and the data
// of new programs has no name.
TEST(Decoder, SeriesOfAClientProgramWithoutDataAreRemoved)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));
  dec.SetAppTTL(3600);

  dec.ReapServers(10000);                   // the first period starts
  feedTransferOf(dec, 7, "job-1");
  feedTransferOf(dec, 8, "xrdcp");
  dec.ReapServers(10000 + 3600);            // both had data in the period
  EXPECT_NE(scrapeOf(collector).find(kAppSeries + "job-1\""), std::string::npos);

  feedTransferOf(dec, 9, "xrdcp");
  dec.ReapServers(10000 + 3600 + 1800);     // the period has not ended
  EXPECT_NE(scrapeOf(collector).find(kAppSeries + "job-1\""), std::string::npos);

  dec.ReapServers(10000 + 7200);
  const std::string out = scrapeOf(collector);
  EXPECT_EQ(out.find(kAppSeries + "job-1\""), std::string::npos) << out;
  EXPECT_NE(out.find(kAppSeries + "xrdcp\",op=\"read\"} 8192"),
            std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_collector_expired_series_total"
                     "{metric=\"app_io_bytes_total\"} 1"), std::string::npos) << out;
}

TEST(Decoder, SeriesOfAClientProgramStayWithoutAnAppTTL)
{
  XrdMetrics::Collector collector("xrootd");
  XrdMonDecode dec([](const std::string&){}, nullptr, false, false, false,
                   false, &collector.subsystem("collector"));

  dec.ReapServers(10000);
  feedTransferOf(dec, 7, "job-1");
  dec.ReapServers(10000 + 86400);
  dec.ReapServers(10000 + 2 * 86400);

  EXPECT_NE(scrapeOf(collector).find(kAppSeries + "job-1\""), std::string::npos);
}

// All the kinds of entry come back, each in its own map.
TEST_F(StateFile, AllKindsOfEntrySurviveTheSnapshot)
{
  using D = XrdMonDecode::Dict;
  XrdMonDecode dec1([](const std::string&){}, nullptr, false, /*traces=*/true);
  const std::string who = "xroot/alice.1:2@wn.example.org\n";
  for (uint32_t u = 1; u <= 50; u++)
     {feedSessionMaps(dec1, "h:1", u);              // u, i, T, U
      feedMap(dec1, "h:1", 'd', u + 5000, who + "/store/data/f.root");
      feedF(dec1, "h:1", kOpenT, openRec(u + 6000, u, "/store/data/f.root"));
     }
  feedSessionMaps(dec1, "h:2", 7);                  // a second server
  ASSERT_EQ(dec1.StateEntries(), 6u * 50 + 4);
  ASSERT_TRUE(dec1.SaveState(path));

  XrdMonDecode dec2([](const std::string&){}, nullptr, false, /*traces=*/true);
  std::string note;
  ASSERT_TRUE(dec2.LoadState(path, 900, note)) << note;
  EXPECT_NE(note.find("restored 2 server incarnation(s), 51 user(s), "
                      "50 open file(s)"), std::string::npos) << note;
  for (D d : {D::Users, D::Files, D::Paths, D::Infos, D::Tokens, D::Activity})
      EXPECT_EQ(dec2.StateEntries(d), dec1.StateEntries(d))
          << XrdMonDecode::DictName(d);
  EXPECT_EQ(dec2.StateEntries(), dec1.StateEntries());
  EXPECT_EQ(dec2.StateWeight(),  dec1.StateWeight());

  // The link from a session to its files is back: the disconnect ends them.
  feedDisc(dec2, "h:1", 1);
  EXPECT_EQ(dec2.StateEntries(D::Files), 49u);
}

// A state file of an older collector has the key of an IPv4 sender with an
// IPv4-mapped address. The state must still belong to the server, which now
// has the IPv4 form of the address.
TEST_F(StateFile, KeyWithAMappedAddressBelongsToTheIPv4Sender)
{
  using D = XrdMonDecode::Dict;
  XrdMonDecode dec1([](const std::string&){}, nullptr, false, /*traces=*/true);
  feedSessionMaps(dec1, "::ffff:192.0.2.7:1094", 7);
  feedF(dec1, "::ffff:192.0.2.7:1094", kOpenT, openRec(6000, 7, "/store/f.root"));
  ASSERT_EQ(dec1.StateEntries(D::Files), 1u);
  ASSERT_TRUE(dec1.SaveState(path));

  XrdMonDecode dec2([](const std::string&){}, nullptr, false, /*traces=*/true);
  std::string note;
  ASSERT_TRUE(dec2.LoadState(path, 900, note)) << note;
  ASSERT_EQ(dec2.StateEntries(D::Files), 1u);

  // the disconnect of the session, from the address in the IPv4 form
  feedDisc(dec2, "192.0.2.7:1094", 7);
  EXPECT_EQ(dec2.StateEntries(D::Files), 0u);
}

//------------------------------------------------------------------------------
// Third-party copies. The records have the layout of XrdXrootdTpcMon: see
// json_fmt in XrdXrootdTpcMon.cc.
//------------------------------------------------------------------------------

namespace
{
// The g-stream record of one copy, as the server sends it
std::string tpcRecord(const std::string& proto, const std::string& type,
                      int rc, uint64_t size, const std::string& beg,
                      const std::string& end, int strm = 1)
{
   const bool pull = (type == "pull");
   const std::string lcl = proto + "://local.example.org:1094//f";
   const std::string rmt = proto + "://remote.example.org:1094//f";
   return "{\"TPC\":\"" + proto + "\",\"Client\":\"user.1:2@host\","
          "\"Xeq\":{\"Beg\":\"" + beg + "\",\"End\":\"" + end + "\","
          "\"RC\":" + std::to_string(rc) + ",\"Strm\":" + std::to_string(strm)
        + ",\"Type\":\"" + type + "\",\"IPv\":6},"
          "\"Src\":\"" + (pull ? rmt : lcl) + "\","
          "\"Dst\":\"" + (pull ? lcl : rmt) + "\","
          "\"Size\":" + std::to_string(size) + "}";
}

// Feed TPC records to a decoder with metrics, and return the exposition
struct TpcMetrics
{
   XrdMetrics::Collector collector{"xrootd"};
   XrdMonDecode dec{[](const std::string&){}, nullptr, false, false, false,
                    false, &collector.subsystem("collector")};

   void feed(const std::string& rec)
        {auto p = gPacket('P', rec);
         dec.Process("h:1", (const char*)p.data(), p.size());
        }

   std::string text()
        {std::string out;
         XrdMetrics::PrometheusTextSerializer ser(out);
         collector.serialize(ser);
         return out;
        }

   // The value of one series, or "" if it does not exist
   std::string value(const std::string& series)
        {const std::string out = text();
         auto at = out.find(series + " ");
         if (at == std::string::npos) return "";
         at += series.size() + 1;
         return out.substr(at, out.find('\n', at) - at);
        }
};

const std::string kId = "cluster=\"unknown\",server=\"h\",";
}

// A server reports the copies over root:// and over HTTP on one g-stream. The
// record names the protocol, and the metrics keep them apart.
TEST(Decoder, TpcMetricsHaveTheProtocol)
{
  TpcMetrics m;
  m.feed(tpcRecord("xroot", "pull", 0, 1000,
                   "2026-11-11T14:13:18.000000Z", "2026-11-11T14:13:19.000000Z"));
  m.feed(tpcRecord("http", "pull", 0, 2000,
                   "2026-11-11T14:13:18.000000Z", "2026-11-11T14:13:19.000000Z"));
  m.feed(tpcRecord("http", "push", 0, 4000,
                   "2026-11-11T14:13:18.000000Z", "2026-11-11T14:13:19.000000Z"));
  m.feed(tpcRecord("http", "pull", 403, 0,
                   "2026-11-11T14:13:18.000000Z", "2026-11-11T14:13:18.010000Z"));

  auto total = [&](const char* l)
     {return m.value("xrootd_collector_tpc_total{" + kId + l + "}");};
  auto bytes = [&](const char* l)
     {return m.value("xrootd_collector_tpc_bytes_total{" + kId + l + "}");};

  EXPECT_EQ(total("network_protocol_name=\"xroot\",type=\"pull\",result=\"ok\""), "1");
  EXPECT_EQ(total("network_protocol_name=\"http\",type=\"pull\",result=\"ok\""), "1");
  EXPECT_EQ(total("network_protocol_name=\"http\",type=\"push\",result=\"ok\""), "1");
  EXPECT_EQ(total("network_protocol_name=\"http\",type=\"pull\",result=\"error\""), "1");
  EXPECT_EQ(bytes("network_protocol_name=\"xroot\",type=\"pull\""), "1000");
  EXPECT_EQ(bytes("network_protocol_name=\"http\",type=\"pull\""), "2000");
  EXPECT_EQ(bytes("network_protocol_name=\"http\",type=\"push\""), "4000");
}

// The bytes of a copy are counted when it ends, so a rate over the byte
// counter shows when copies end, not how fast they are. The record has the
// begin and the end of the copy. With the seconds of all copies, the average
// rate is bytes / seconds, for any length of a copy.
TEST(Decoder, TpcDurationComesFromTheRecord)
{
  TpcMetrics m;
  m.feed(tpcRecord("http", "pull", 0, 268435456,
                   "2026-11-11T13:54:49.622125Z", "2026-11-11T13:54:51.957924Z"));
  m.feed(tpcRecord("http", "pull", 0, 268435456,
                   "2026-11-11T13:54:51.957924Z", "2026-11-11T13:54:59.457924Z"));

  const std::string l = "network_protocol_name=\"http\",type=\"pull\"";
  const std::string secs =
      m.value("xrootd_collector_tpc_seconds_total{" + kId + l + "}");
  ASSERT_FALSE(secs.empty()) << m.text();
  EXPECT_NEAR(std::stod(secs), 2.335799 + 7.5, 1e-6);

  // One histogram for each cluster, protocol and type: 2.3 s is in the
  // bucket of 10 s and not in the bucket of 1 s.
  const std::string h = "cluster=\"unknown\"," + l;
  EXPECT_EQ(m.value("xrootd_collector_tpc_duration_seconds_count{" + h + "}"),
            "2");
  EXPECT_EQ(m.value("xrootd_collector_tpc_duration_seconds_bucket{" + h
                    + ",le=\"1\"}"), "0");
  EXPECT_EQ(m.value("xrootd_collector_tpc_duration_seconds_bucket{" + h
                    + ",le=\"10\"}"), "2");
}

// A server before 6.3 prints the microseconds without leading zeros: 96952
// is ".96952" and 5911 is ".5911". A fraction with fewer than 6 digits is thus
// a count of microseconds. A server with the fix always prints 6 digits.
TEST(Decoder, TpcTimesOfAnOldServer)
{
  TpcMetrics m;
  m.feed(tpcRecord("xroot", "pull", 0, 100,
                   "2026-11-11T13:54:21.96952Z", "2026-11-11T13:54:21.147867Z"));
  m.feed(tpcRecord("xroot", "pull", 0, 100,
                   "2026-11-11T14:13:26.890266Z", "2026-11-11T14:13:27.5911Z"));

  const std::string secs = m.value("xrootd_collector_tpc_seconds_total{" + kId
                         + "network_protocol_name=\"xroot\",type=\"pull\"}");
  ASSERT_FALSE(secs.empty()) << m.text();
  EXPECT_NEAR(std::stod(secs), 0.050915 + 0.115645, 1e-6);
}

// The size histogram has the protocol and the type, and no server label: a
// histogram for each server costs 7 series or more for each server.
TEST(Decoder, TpcSizeHistogramByProtocol)
{
  TpcMetrics m;
  m.feed(tpcRecord("http", "push", 0, 300000000000ull,
                   "2026-11-11T14:13:18.000000Z", "2026-11-11T15:13:18.000000Z"));

  const std::string h = "cluster=\"unknown\",network_protocol_name=\"http\",type=\"push\"";
  EXPECT_EQ(m.value("xrootd_collector_tpc_size_bytes_count{" + h + "}"), "1");
  // 300 GB is above the bucket of 100 GB, and in the bucket of 1 TB
  EXPECT_EQ(m.value("xrootd_collector_tpc_size_bytes_bucket{" + h
                    + ",le=\"1e+11\"}"), "0");
  EXPECT_EQ(m.value("xrootd_collector_tpc_size_bytes_bucket{" + h
                    + ",le=\"1e+12\"}"), "1");
  // one hour is in the bucket of 3600 s
  EXPECT_EQ(m.value("xrootd_collector_tpc_duration_seconds_bucket{" + h
                    + ",le=\"3600\"}"), "1");
}

// A record that is not complete still counts as a copy
TEST(Decoder, TpcRecordWithoutTimesIsCounted)
{
  TpcMetrics m;
  m.feed("{\"TPC\":\"xroot\",\"Xeq\":{\"RC\":0,\"Type\":\"pull\"},"
         "\"Size\":1048576}");
  m.feed("{\"Xeq\":{\"RC\":0,\"Type\":\"pull\"},\"Size\":10}");

  EXPECT_EQ(m.value("xrootd_collector_tpc_total{" + kId
                    + "network_protocol_name=\"xroot\",type=\"pull\",result=\"ok\"}"), "1");
  EXPECT_EQ(m.value("xrootd_collector_tpc_total{" + kId
                    + "network_protocol_name=\"unknown\",type=\"pull\",result=\"ok\"}"), "1");
  EXPECT_EQ(m.value("xrootd_collector_tpc_seconds_total{" + kId
                    + "network_protocol_name=\"xroot\",type=\"pull\"}"), "");
}

//------------------------------------------------------------------------------
// Fields which the compatible record formats need (XrdMonCompat). They are in
// the canonical document, so that a format is a function of the document.
//------------------------------------------------------------------------------

namespace {
// One session with one file: the 'u' record with the given text after the
// name, an open and a close. Returns the document of the close.
json closeDocOf(XrdMonDecode& dec, std::vector<std::string>& docs,
                const std::string& src, const std::string& cgi)
{
   const std::string name = "xroot/alice.1:2@wn.example.org";
   feedMap(dec, src, 'u', 7, name + "\n" + cgi);
   feedF(dec, src, kOpenT, openRec(100, 7, "/store/data/f.root"));
   feedF(dec, src, kCloseT, closeRec(100));
   for (auto it = docs.rbegin(); it != docs.rend(); ++it)
      {json j = json::parse(*it);
       if (j.value("eventName", std::string()) == "xrootd.read") return j;
      }
   return json();
}
}

// The numeric address from which the server sends its records. The name of
// the server (server.address) can be a host name; the OSG records have both.
TEST(Decoder, ResourceHasTheAddressOfTheSender)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetResolveHosts(false);

  json j = closeDocOf(dec, docs, "192.0.2.10:40123", "");
  ASSERT_FALSE(j.is_null());
  EXPECT_EQ(j["resource"]["host.ip"], json::array({"192.0.2.10"}));
}

TEST(Decoder, ResourceHasAnIPv6AddressOfTheSenderWithoutThePort)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });
  dec.SetResolveHosts(false);

  json j = closeDocOf(dec, docs, "2001:db8::10:40123", "");
  ASSERT_FALSE(j.is_null());
  EXPECT_EQ(j["resource"]["host.ip"], json::array({"2001:db8::10"}));
}

// &m= is XrdSecEntity::moninfo, which a site sets. The Python collector of
// OSG reads the DN of the user from it.
TEST(Decoder, AuthMonInfoIsAnAttribute)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });

  json j = closeDocOf(dec, docs, "h:1",
                      "&p=gsi&n=alice&h=wn.example.org&o=cms&r=&g=&m=/DC=org/CN=Alice");
  ASSERT_FALSE(j.is_null());
  EXPECT_EQ(j["attributes"]["xrootd.auth.moninfo"], "/DC=org/CN=Alice");
}

// xrootd.vo has the organization only for an authentication method which can
// give a VO. The organization as the server sent it is a separate attribute.
TEST(Decoder, AuthOrganizationIsKeptForEachMethod)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });

  json j = closeDocOf(dec, docs, "h:1", "&p=unix&n=alice&o=cms cms&r=&g=");
  ASSERT_FALSE(j.is_null());
  EXPECT_FALSE(j["attributes"].contains("xrootd.vo"));
  EXPECT_EQ(j["attributes"]["xrootd.auth.organization"], "cms cms");
}

// A token replaces the name and the id of the user. The values of the login
// stay in the document, so a format which has both can give both.
TEST(Decoder, LoginIdentityStaysBesideTheToken)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });

  const std::string name = "https/anon.1:2@wn.example.org";
  feedMap(dec, "h:1", 'u', 7, name + "\n&p=https&n=mapped&o=&r=&g=");
  feedMap(dec, "h:1", 'T', 8, name + "\n&Uc=7&s=subject-1&n=tokuser&o=cms&r=prod&g=/cms");
  feedF(dec, "h:1", kOpenT, openRec(100, 7, "/store/data/f.root"));
  feedF(dec, "h:1", kCloseT, closeRec(100));

  json j = json::parse(docs.back());
  const json& a = j["attributes"];
  EXPECT_EQ(a["user.name"], "tokuser");
  EXPECT_EQ(a["user.id"],   "subject-1");
  EXPECT_EQ(a["xrootd.login.name"], "anon");
  EXPECT_EQ(a["xrootd.login.id"],   "mapped");
}

// Without a token, the name and the id of the login are user.name and
// user.id, and the document does not repeat them.
TEST(Decoder, LoginIdentityIsNotRepeatedWithoutAToken)
{
  std::vector<std::string> docs;
  XrdMonDecode dec([&](const std::string& d){ docs.push_back(d); });

  json j = closeDocOf(dec, docs, "h:1", "&p=gsi&n=alice-dn&o=cms&r=&g=");
  ASSERT_FALSE(j.is_null());
  EXPECT_EQ(j["attributes"]["user.id"], "alice-dn");
  EXPECT_FALSE(j["attributes"].contains("xrootd.login.name"));
  EXPECT_FALSE(j["attributes"].contains("xrootd.login.id"));
}
