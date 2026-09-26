//------------------------------------------------------------------------------
// Golden-output regression test for the xrootd summary statistics XML.
//
// The Prometheus migration exposes these counters through the XrdMetrics
// registry but must leave the legacy <stats id="xrootd"> wire format
// byte-for-byte unchanged (xrd.report consumers depend on it). This test sets
// each counter to a distinct value (in the order Stats() emits them) and pins
// the exact XML string.
//------------------------------------------------------------------------------

#include "XrdXrootd/XrdXrootdStats.hh"
#include "XProtocol/XProtocol.hh"
#include "XrdMetrics/XrdMetricsRegistry.hh"
#include "XrdMetrics/XrdMetricsSerializer.hh"

#include <string>

#include <gtest/gtest.h>

TEST(Stats, SummaryXmlIsByteStable)
{
  XrdXrootdStats stats(nullptr);

  stats.Count    = 1;
  stats.openCnt  = 2;
  stats.Refresh  = 3;
  stats.readCnt  = 4;
  stats.prerCnt  = 5;
  stats.rvecCnt  = 6;
  stats.rsegCnt  = 7;
  stats.wvecCnt  = 8;
  stats.wsegCnt  = 9;
  stats.writeCnt = 10;
  stats.syncCnt  = 11;
  stats.getfCnt  = 12;
  stats.putfCnt  = 13;
  stats.miscCnt  = 14;
  stats.aokSCnt  = 15;
  stats.badSCnt  = 16;
  stats.ignSCnt  = 17;
  stats.AsyncNum = 18;
  stats.AsyncMax = 19;
  stats.AsyncRej = 20;
  stats.errorCnt = 21;
  stats.redirCnt = 22;
  stats.stallCnt = 23;
  stats.LoginAT  = 24;
  stats.AuthBad  = 25;
  stats.LoginAU  = 26;
  stats.LoginUA  = 27;

  char buff[4096];
  int len = stats.Stats(buff, sizeof(buff));

  const char *expected =
    "<stats id=\"xrootd\"><num>1</num>"
    "<ops><open>2</open><rf>3</rf><rd>4</rd><pr>5</pr>"
    "<rv>6</rv><rs>7</rs>"
    "<wv>8</wv><ws>9</ws><wr>10</wr>"
    "<sync>11</sync><getf>12</getf><putf>13</putf><misc>14</misc></ops>"
    "<sig><ok>15</ok><bad>16</bad><ign>17</ign></sig>"
    "<aio><num>18</num><max>19</max><rej>20</rej></aio>"
    "<err>21</err><rdr>22</rdr><dly>23</dly>"
    "<lgn><num>24</num><af>25</af><au>26</au><ua>27</ua></lgn></stats>";

  EXPECT_EQ(std::string(buff, len), expected);
}

// The per-operation metadata counter (misc_ops_total) is native: BumpAdminOp
// increments the cached per-request series. async_ops_in_flight observes the live
// AsyncNow. Both surface through the process-wide registry. (Constructing the
// stats object registers them into Default(); the object is kept alive across
// the scrape so its observe lambdas stay valid.)
TEST(Stats, AdminOpsAndAsyncNowInRegistry)
{
  XrdXrootdStats stats(nullptr);

  stats.AsyncNow = 42;
  stats.BumpAdminOp(kXR_stat);
  stats.BumpAdminOp(kXR_stat);
  stats.BumpAdminOp(kXR_mkdir);
  stats.BumpAdminOp(kXR_ping);
  stats.BumpAdminOp(kXR_endsess);
  stats.BumpAdminOp(kXR_bind);
  stats.BumpAdminOp(kXR_chkpoint);

  std::string out;
  XrdMetrics::PrometheusTextSerializer ser(out);
  XrdMetrics::GetCollector("xrootd").serialize(ser);

  EXPECT_NE(out.find("xrootd_misc_ops_total{op=\"stat\"} 2\n"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_misc_ops_total{op=\"mkdir\"} 1\n"),
            std::string::npos);
  // the requests which are not for a path have a name too
  for (const char *op : {"ping", "endsess", "bind", "chkpoint"})
      EXPECT_NE(out.find(std::string("xrootd_misc_ops_total{op=\"") + op + "\"} 1\n"),
                std::string::npos) << op;
  EXPECT_NE(out.find("xrootd_async_ops_in_flight 42\n"), std::string::npos);
}

namespace
{
std::string scrape()
{
  std::string out;
  XrdMetrics::PrometheusTextSerializer ser(out);
  XrdMetrics::GetCollector("xrootd").serialize(ser);
  return out;
}

const std::string kDuration = "xrootd_request_duration_seconds";
}

// The histogram of request durations has one class for each kind of request.
// The requests of the same kind share a class, and the requests of low rate
// are in "modify" or "other", so that the number of series stays low.
TEST(Stats, RequestClassOfEachRequest)
{
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_open),    XrdXrootdStats::rcOpen);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_close),   XrdXrootdStats::rcClose);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_read),    XrdXrootdStats::rcRead);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_pgread),  XrdXrootdStats::rcRead);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_readv),   XrdXrootdStats::rcReadV);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_write),   XrdXrootdStats::rcWrite);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_pgwrite), XrdXrootdStats::rcWrite);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_writev),  XrdXrootdStats::rcWriteV);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_sync),    XrdXrootdStats::rcSync);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_stat),    XrdXrootdStats::rcStat);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_statx),   XrdXrootdStats::rcStat);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_dirlist), XrdXrootdStats::rcDirlist);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_locate),  XrdXrootdStats::rcLocate);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_query),   XrdXrootdStats::rcQuery);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_prepare), XrdXrootdStats::rcPrepare);
  for (int reqid : {kXR_chmod, kXR_mkdir, kXR_mv, kXR_rm, kXR_rmdir, kXR_truncate})
      EXPECT_EQ(XrdXrootdStats::ClassOf(reqid), XrdXrootdStats::rcModify) << reqid;
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_login),   XrdXrootdStats::rcLogin);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_auth),    XrdXrootdStats::rcLogin);
  for (int reqid : {kXR_ping, kXR_protocol, kXR_set, kXR_bind, kXR_endsess,
                    kXR_fattr, kXR_chkpoint})
      EXPECT_EQ(XrdXrootdStats::ClassOf(reqid), XrdXrootdStats::rcOther) << reqid;
}

TEST(Stats, RequestClassOfANumberWhichIsNotARequest)
{
  EXPECT_EQ(XrdXrootdStats::ClassOf(0),            XrdXrootdStats::rcNone);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_auth - 1), XrdXrootdStats::rcNone);
  EXPECT_EQ(XrdXrootdStats::ClassOf(kXR_REQFENCE), XrdXrootdStats::rcNone);
}

// A duration goes into the bucket of its bound, in the series of its class
// and protocol. The count and the sum are for all buckets.
TEST(Stats, RequestDurationIsInTheBucketOfItsBound)
{
  XrdXrootdStats stats(nullptr);

  XrdXrootdStats::ObserveDuration(XrdXrootdStats::rcStat, false, 0.0002);
  XrdXrootdStats::ObserveDuration(XrdXrootdStats::rcStat, false, 0.02);
  XrdXrootdStats::ObserveDuration(XrdXrootdStats::rcStat, false, 45.0);

  const std::string out = scrape();
  const std::string lbl = "{op=\"stat\",network_protocol_name=\"xroot\"";
  EXPECT_NE(out.find("# TYPE " + kDuration + " histogram\n"), std::string::npos);
  EXPECT_NE(out.find(kDuration + "_bucket" + lbl + ",le=\"1e-04\"} 0\n"),   std::string::npos);
  EXPECT_NE(out.find(kDuration + "_bucket" + lbl + ",le=\"0.00025\"} 1\n"), std::string::npos);
  EXPECT_NE(out.find(kDuration + "_bucket" + lbl + ",le=\"0.025\"} 2\n"),   std::string::npos);
  EXPECT_NE(out.find(kDuration + "_bucket" + lbl + ",le=\"30\"} 2\n"),      std::string::npos);
  EXPECT_NE(out.find(kDuration + "_bucket" + lbl + ",le=\"+Inf\"} 3\n"),    std::string::npos);
  EXPECT_NE(out.find(kDuration + "_count" + lbl + "} 3\n"),                 std::string::npos);
  EXPECT_NE(out.find(kDuration + "_sum" + lbl + "} 45.0202\n"),             std::string::npos);
}

// The shortest duration that the bounds can tell from a longer one is 50
// microseconds, the time of a read from the page cache.
TEST(Stats, RequestDurationHasABucketForAReadFromThePageCache)
{
  XrdXrootdStats stats(nullptr);

  XrdXrootdStats::ObserveDuration(XrdXrootdStats::rcReadV, false, 0.00004);

  EXPECT_NE(scrape().find(kDuration + "_bucket{op=\"readv\",network_protocol_name=\"xroot\","
                          "le=\"5e-05\"} 1\n"), std::string::npos);
}

// A request of the HTTP bridge has its own series, so that the durations of
// the two protocols can be told apart.
TEST(Stats, RequestDurationOfTheHttpBridgeHasItsOwnSeries)
{
  XrdXrootdStats stats(nullptr);

  XrdXrootdStats::ObserveDuration(XrdXrootdStats::rcDirlist, true,  0.001);
  XrdXrootdStats::ObserveDuration(XrdXrootdStats::rcDirlist, true,  0.001);
  XrdXrootdStats::ObserveDuration(XrdXrootdStats::rcDirlist, false, 0.001);

  const std::string out = scrape();
  EXPECT_NE(out.find(kDuration + "_count{op=\"dirlist\",network_protocol_name=\"http\"} 2\n"),
            std::string::npos);
  EXPECT_NE(out.find(kDuration + "_count{op=\"dirlist\",network_protocol_name=\"xroot\"} 1\n"),
            std::string::npos);
}

// A series exists only after the first request of its class, so that a server
// does not show the buckets of a class which it never serves.
TEST(Stats, RequestDurationHasNoSeriesBeforeTheFirstRequest)
{
  XrdXrootdStats stats(nullptr);

  EXPECT_EQ(scrape().find(kDuration + "_count{op=\"prepare\""), std::string::npos);

  XrdXrootdStats::ObserveDuration(XrdXrootdStats::rcPrepare, false, 0.5);

  EXPECT_NE(scrape().find(kDuration + "_count{op=\"prepare\",network_protocol_name=\"xroot\"} 1\n"),
            std::string::npos);
}

TEST(Stats, RequestDurationIgnoresAClassOutOfRange)
{
  XrdXrootdStats stats(nullptr);

  auto durations = []
       {const std::string s = scrape();
        std::string r; std::size_t p = 0, e;
        while ((p = s.find(kDuration, p)) != std::string::npos)
              {e = s.find('\n', p); r += s.substr(p, e - p + 1); p = e;}
        return r;
       };
  const std::string before = durations();

  XrdXrootdStats::ObserveDuration(XrdXrootdStats::rcNone,  false, 1.0);
  XrdXrootdStats::ObserveDuration(XrdXrootdStats::rcCount, false, 1.0);

  EXPECT_EQ(durations(), before);
}
