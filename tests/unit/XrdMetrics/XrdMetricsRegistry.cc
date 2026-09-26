//------------------------------------------------------------------------------
// Unit tests for the next-generation XrdMetrics system: Counter and Gauge
// instruments, the label model, families, metric groups, the registry, and the
// Prometheus text serializer.
//------------------------------------------------------------------------------

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <random>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <thread>
#include <vector>

#include "XrdMetrics/XrdMetricsInstrument.hh"
#include "XrdMetrics/XrdMetricsProcess.hh"
#include "XrdMetrics/XrdMetricsRegistry.hh"
#include "XrdMetrics/XrdMetricsSerializer.hh"
#include "XrdMetrics/XrdMetricsValue.hh"

#include <sys/resource.h>

#include <gtest/gtest.h>

#include <sys/time.h>

using namespace XrdMetrics;

namespace
{
// Serialize a registry to the Prometheus text format and return it.
std::string scrape(const Collector& collector)
{
  std::string out;
  PrometheusTextSerializer ser(out);
  collector.serialize(ser);
  return out;
}

// Serialize a registry to the OTLP/JSON format and return it.
std::string scrapeOtel(const Collector& collector, std::string scope = "xrootd",
                       std::vector<ConstLabel> res = {})
{
  std::string out;
  OtelJsonSerializer ser(out, std::move(scope), std::move(res));
  collector.serialize(ser);
  return out;
}

// Structural sanity check: every {}/[] is matched, ignoring those inside JSON
// strings. Cheaper than pulling in a JSON parser for a self-contained check.
bool jsonBalanced(const std::string& s)
{
  int curly = 0, square = 0;
  bool inStr = false, esc = false;
  for (char c : s)
      {if (inStr)
          {     if (esc)        esc = false;
           else if (c == '\\')  esc = true;
           else if (c == '"')   inStr = false;
           continue;
          }
       switch (c)
             {case '"': inStr = true;  break;
              case '{': ++curly;       break;
              case '}': --curly;       break;
              case '[': ++square;      break;
              case ']': --square;      break;
              default: break;
             }
       if (curly < 0 || square < 0) return false;
      }
  return curly == 0 && square == 0 && !inStr;
}

bool contains(const std::string& hay, const std::string& needle)
{
  return hay.find(needle) != std::string::npos;
}

std::size_t count(const std::string& hay, const std::string& needle)
{
  std::size_t n = 0, pos = 0;
  while ((pos = hay.find(needle, pos)) != std::string::npos)
        {++n; pos += needle.size();}
  return n;
}
}

/******************************************************************************/
/*                          v a l u e   f o r m a t                          */
/******************************************************************************/

TEST(Value, IntegersAndDoubles)
{
  std::string s;
  appendValue(s, (uint64_t)0);          s.push_back('|');
  appendValue(s, (uint64_t)12345);      s.push_back('|');
  appendValue(s, (int64_t)-7);          s.push_back('|');
  appendValue(s, 1.0);                  s.push_back('|');
  appendValue(s, 0.5);                  s.push_back('|');
  appendValue(s, 1234567.0);            s.push_back('|');
  EXPECT_EQ(s, "0|12345|-7|1|0.5|1234567|");
}

TEST(Value, NonFiniteTokens)
{
  std::string s;
  appendValue(s, std::numeric_limits<double>::infinity());  s.push_back(' ');
  appendValue(s, -std::numeric_limits<double>::infinity()); s.push_back(' ');
  appendValue(s, std::numeric_limits<double>::quiet_NaN());
  EXPECT_EQ(s, "+Inf -Inf NaN");
}

// The bounds of a bucket are label values (le), so the text of a number is a
// part of the identity of a series. All platforms must write the same text.
TEST(Value, PortablePathWritesTheShortestText)
{
  const std::pair<double, const char*> cases[] = {
    {0.0, "0"}, {1.0, "1"}, {-7.0, "-7"}, {0.5, "0.5"}, {0.1, "0.1"},
    {0.005, "0.005"}, {0.001, "0.001"}, {0.0001, "1e-04"},
    {2.5e-7, "2.5e-07"}, {1234567.0, "1234567"}, {3600.0, "3600"},
    {10000.0, "10000"}, {100000.0, "1e+05"}, {120000.0, "120000"},
    {1048576.0, "1048576"}, {1e9, "1e+09"}, {1e11, "1e+11"}, {1e12, "1e+12"},
    {1.5e12, "1.5e+12"}, {1073741824.0, "1073741824"}, {1e100, "1e+100"},
    {123456789012345683968.0, "123456789012345683968"},
    {1.0 / 3.0, "0.3333333333333333"}, {-2.5, "-2.5"},
  };
  for (const auto& c : cases)
     {std::string s;
      appendValuePortable(s, c.first);
      EXPECT_EQ(s, c.second);
     }
}

TEST(Value, PortablePathAgreesWithAppendValue)
{
  std::mt19937_64 rng(42);
  for (int i = 0; i < 20000; i++)
     {double v;
      const std::uint64_t bits = rng();
      if (i % 2) std::memcpy(&v, &bits, sizeof(v));
         else v = std::ldexp(static_cast<double>(bits % 1000000),
                             static_cast<int>(bits >> 40) % 80 - 40);
      if (!std::isfinite(v)) continue;
      std::string a, b;
      appendValue(a, v);
      appendValuePortable(b, v);
      ASSERT_EQ(a, b);
     }
}

/******************************************************************************/
/*                    p r o c e s s   r e a d e r s                          */
/******************************************************************************/

// The readers of the process metrics. A platform without a reader gives 0 or
// -1, and RegisterProcessMetrics() then makes no metric.

TEST(Process, VirtualMemoryIsNotLessThanResidentMemory)
{
  const std::size_t resident = ProcessResidentMemory();
  const std::size_t virt     = ProcessVirtualMemory();
  if (!resident || !virt) GTEST_SKIP() << "no reader on this platform";
  EXPECT_GE(virt, resident);
}

TEST(Process, MaxFdsIsTheSoftLimit)
{
  struct rlimit lim;
  ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &lim), 0);
  if (lim.rlim_cur == RLIM_INFINITY) {EXPECT_EQ(ProcessMaxFds(), -1); return;}
  EXPECT_EQ(ProcessMaxFds(), static_cast<long>(lim.rlim_cur));
}

TEST(Process, MaxFdsFollowsAChangeOfTheLimit)
{
  struct rlimit lim, old;
  ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &old), 0);
  if (old.rlim_cur == RLIM_INFINITY || old.rlim_cur < 64)
     GTEST_SKIP() << "the limit cannot be lowered for the test";
  lim = old;
  lim.rlim_cur = old.rlim_cur - 1;
  ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &lim), 0);
  EXPECT_EQ(ProcessMaxFds(), static_cast<long>(old.rlim_cur) - 1);
  ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &old), 0);
}

TEST(Process, ThreadsCountsANewThread)
{
  const long before = ProcessThreads();
  if (before < 0) GTEST_SKIP() << "no reader on this platform";

  std::atomic<bool> stop{false};
  std::atomic<bool> running{false};
  std::thread t([&]{running = true; while (!stop) std::this_thread::yield();});
  while (!running) std::this_thread::yield();
  const long during = ProcessThreads();
  stop = true;
  t.join();

  EXPECT_EQ(during, before + 1);
}

// The time when the objects of this program were made: after the start of the
// process. The pause after it puts the first call of ProcessStartTime() well
// after this time, so the test can tell the start from the first call.
static const double kStaticInitTime = []
       {struct timeval tv;
        gettimeofday(&tv, nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
       }();

// The start time is the time when the process started, not the time of the
// first call. The clock of the kernel for the start has a resolution of 10 ms.
TEST(Process, StartTimeIsTheStartOfTheProcess)
{
  const double start = ProcessStartTime();
  EXPECT_LE(start, kStaticInitTime + 0.02);
  EXPECT_GT(start, kStaticInitTime - 60);
}

// The client libraries of Prometheus have process_cpu_seconds_total without
// a label, so a standard rule or dashboard reads one series for a process.
TEST(Process, CpuSecondsHaveNoModeLabel)
{
  // static: RegisterProcessMetrics() knows a collector by its address
  static Collector collector("");
  RegisterProcessMetrics(collector);
  const std::string out = scrape(collector);

  EXPECT_NE(out.find("\nprocess_cpu_seconds_total "), std::string::npos) << out;
  EXPECT_NE(out.find("\nprocess_cpu_user_seconds_total "), std::string::npos) << out;
  EXPECT_NE(out.find("\nprocess_cpu_system_seconds_total "), std::string::npos) << out;
  EXPECT_EQ(out.find("mode="), std::string::npos) << out;
}

TEST(Process, RegistersTheStandardNames)
{
  static Collector collector("");
  RegisterProcessMetrics(collector);
  const std::string out = scrape(collector);

  EXPECT_NE(out.find("process_cpu_seconds_total "), std::string::npos) << out;
  EXPECT_NE(out.find("process_start_time_seconds "), std::string::npos) << out;
  if (ProcessVirtualMemory())
     {EXPECT_NE(out.find("process_virtual_memory_bytes "), std::string::npos) << out;}
  if (ProcessMaxFds() >= 0)
     {EXPECT_NE(out.find("process_max_fds "), std::string::npos) << out;}
  if (ProcessThreads() >= 0)
     {EXPECT_NE(out.find("process_threads "), std::string::npos) << out;}
}

/******************************************************************************/
/*                              C o u n t e r                                */
/******************************************************************************/

TEST(Counter, IncrementOperators)
{
  Collector collector("xrootd");
  auto& fam = collector.subsystem("ops").counter<std::uint64_t>("requests_total");
  Counter<std::uint64_t>& c = fam;

  ++c;
  c++;
  c += 5;
  EXPECT_EQ(c.value(), 7u);
  EXPECT_EQ((Counter<std::uint64_t>::kind()), MetricKind::Counter);
}

TEST(Counter, ConcurrentIncrements)
{
  Collector collector("xrootd");
  Counter<std::uint64_t>& c = collector.subsystem("ops").counter<std::uint64_t>("c");

  const int nthreads = 8, niter = 100000;
  std::vector<std::thread> th;
  for (int i = 0; i < nthreads; i++)
    th.emplace_back([&] { for (int j = 0; j < niter; j++) ++c; });
  for (auto& t : th) t.join();

  EXPECT_EQ(c.value(), (uint64_t)nthreads * niter);
}

// Native floating-point counter (counter<double>): monotonic, accumulates
// fractional amounts, renders under TYPE counter.
TEST(Counter, DoubleCounterAccumulatesAndRenders)
{
  Collector collector("xrootd");
  Counter<double>& c = collector.subsystem("proc")
                          .counter<double>("cpu_seconds_total", "cpu time");
  c += 1.5;
  ++c;
  EXPECT_DOUBLE_EQ(c.value(), 2.5);
  EXPECT_EQ((Counter<double>::kind()), MetricKind::Counter);

  const std::string out = scrape(collector);
  EXPECT_NE(out.find("# TYPE xrootd_proc_cpu_seconds_total counter"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_proc_cpu_seconds_total 2.5"), std::string::npos);
}

/******************************************************************************/
/*                               G a u g e                                   */
/******************************************************************************/

TEST(Gauge, IntGaugeOperators)
{
  Collector collector("xrootd");
  Gauge<std::int64_t>& g = collector.subsystem("sched").gauge<std::int64_t>("threads");

  g = 8;
  g += 2;
  g -= 3;
  ++g;
  --g;
  EXPECT_EQ(g.value(), 7);
  EXPECT_EQ(Gauge<std::int64_t>::kind(), MetricKind::Gauge);
}

TEST(Gauge, FloatGaugeCasLoop)
{
  Collector collector("xrootd");
  Gauge<double>& g = collector.subsystem("proc").gauge<double>("ratio");

  g = 2.5;
  g += 1.0;
  g -= 0.25;
  EXPECT_DOUBLE_EQ(g.value(), 3.25);
}

/******************************************************************************/
/*                               L a b e l s                                 */
/******************************************************************************/

TEST(Labels, PrefixOrderGlobalConstVariable)
{
  Collector collector("xrootd", {{"instance", "h1"}});
  auto& fam = collector.subsystem("ops").counterFamily<std::uint64_t>("requests_total", {},
                                        {"verb"}, {{"proto", "xroot"}});
  Counter<std::uint64_t>& c = fam.labels({"open"});

  // global instance, then family const proto, then variable verb, then a space.
  EXPECT_EQ(c.labels().prometheusPrefix(),
            "xrootd_ops_requests_total{instance=\"h1\",proto=\"xroot\",verb=\"open\"} ");
}

TEST(Labels, PrefixBuiltOnceAndStable)
{
  Collector collector("xrootd");
  Counter<std::uint64_t>& c = collector.subsystem("g").counterFamily<std::uint64_t>("c", {}, {"k"}).labels({"v"});
  const std::string* p1 = &c.labels().prometheusPrefix();
  ++c;
  const std::string* p2 = &c.labels().prometheusPrefix();
  EXPECT_EQ(p1, p2);   // same storage; never rebuilt on update
}

TEST(Labels, ValueEscaping)
{
  Collector collector("xrootd");
  Counter<std::uint64_t>& c = collector.subsystem("g").counterFamily<std::uint64_t>("c", {}, {"k"})
                  .labels({"a\"b\\c\nd"});
  EXPECT_EQ(c.labels().prometheusPrefix(),
            "xrootd_g_c{k=\"a\\\"b\\\\c\\nd\"} ");
}

TEST(Labels, ForEachLabelStructuredOrder)
{
  Collector collector("xrootd", {{"instance", "h1"}});
  auto& fam = collector.subsystem("g").counterFamily<std::uint64_t>("c", {}, {"verb"}, {{"proto", "xroot"}});
  Counter<std::uint64_t>& c = fam.labels({"open"});

  std::vector<std::pair<std::string, std::string>> seen;
  c.labels().forEachLabel([&](const std::string& k, const std::string& v)
                          { seen.emplace_back(k, v); });

  ASSERT_EQ(seen.size(), 3u);
  EXPECT_EQ(seen[0], std::make_pair(std::string("instance"), std::string("h1")));
  EXPECT_EQ(seen[1], std::make_pair(std::string("proto"), std::string("xroot")));
  EXPECT_EQ(seen[2], std::make_pair(std::string("verb"), std::string("open")));
}

TEST(Labels, InvalidNamesRejected)
{
  Collector collector("xrootd");
  auto& subsystem = collector.subsystem("g");
  EXPECT_THROW(subsystem.counter<std::uint64_t>("bad-name"), std::invalid_argument);
  EXPECT_THROW(subsystem.counterFamily<std::uint64_t>("ok", {}, {"bad-label"}), std::invalid_argument);
  EXPECT_THROW(subsystem.counter<std::uint64_t>("ok2", {}, {{"bad-label", "v"}}),
               std::invalid_argument);
  EXPECT_NO_THROW(subsystem.counterFamily<std::uint64_t>("ok3", {}, {"good_label"}, {{"also_good", "v"}}));
}

/******************************************************************************/
/*                              F a m i l y                                  */
/******************************************************************************/

TEST(Family, SameValuesReturnSameHandle)
{
  Collector collector("xrootd");
  auto& fam = collector.subsystem("g").counterFamily<std::uint64_t>("c", {}, {"k"});
  Counter<std::uint64_t>& a = fam.labels({"x"});
  Counter<std::uint64_t>& b = fam.labels({"x"});
  EXPECT_EQ(&a, &b);
  ++a;
  EXPECT_EQ(b.value(), 1u);

  Counter<std::uint64_t>& d = fam.labels({"y"});
  EXPECT_NE(&a, &d);
}

TEST(Family, CardinalityCapFoldsToOverflow)
{
  Collector collector("xrootd");
  auto& fam = collector.subsystem("g").counterFamily<std::uint64_t>("c", {}, {"k"}, {}, /*maxKids=*/2);
  Counter<std::uint64_t>& a = fam.labels({"1"});
  Counter<std::uint64_t>& b = fam.labels({"2"});
  Counter<std::uint64_t>& c = fam.labels({"3"});   // over the cap
  Counter<std::uint64_t>& d = fam.labels({"4"});   // over the cap

  EXPECT_NE(&a, &b);
  EXPECT_EQ(&c, &d);                          // both fold to one overflow series

  std::string out = scrape(collector);
  EXPECT_NE(out.find("__over_cardinality_limit__"), std::string::npos);
}

/******************************************************************************/
/*                           H i s t o g r a m                               */
/******************************************************************************/

TEST(Histogram, BucketsCumulativeAndLabels)
{
  Collector collector("xrootd");
  auto& h = collector.subsystem("io").histogram("size_bytes", {1, 2, 5}, "io sizes");
  h.observe(0.5);
  h.observe(1.5);
  h.observe(3);
  h.observe(10);

  const std::string out = scrape(collector);
  EXPECT_NE(out.find("# TYPE xrootd_io_size_bytes histogram\n"), std::string::npos);
  EXPECT_NE(out.find("xrootd_io_size_bytes_bucket{le=\"1\"} 1\n"), std::string::npos);
  EXPECT_NE(out.find("xrootd_io_size_bytes_bucket{le=\"2\"} 2\n"), std::string::npos);
  EXPECT_NE(out.find("xrootd_io_size_bytes_bucket{le=\"5\"} 3\n"), std::string::npos);
  EXPECT_NE(out.find("xrootd_io_size_bytes_bucket{le=\"+Inf\"} 4\n"), std::string::npos);
  EXPECT_NE(out.find("xrootd_io_size_bytes_sum 15\n"), std::string::npos);
  EXPECT_NE(out.find("xrootd_io_size_bytes_count 4\n"), std::string::npos);
}

TEST(Histogram, LabeledBucketsCarryLe)
{
  Collector collector("xrootd");
  collector.subsystem("io").histogramFamily("d", {1}, "h", {"op"})
                 .labels({"read"}).observe(0.5);

  const std::string out = scrape(collector);
  EXPECT_NE(out.find("xrootd_io_d_bucket{op=\"read\",le=\"1\"} 1\n"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_io_d_bucket{op=\"read\",le=\"+Inf\"} 1\n"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_io_d_sum{op=\"read\"} 0.5\n"), std::string::npos);
  EXPECT_NE(out.find("xrootd_io_d_count{op=\"read\"} 1\n"), std::string::npos);
}

/******************************************************************************/
/*                             S u m m a r y                                 */
/******************************************************************************/

TEST(Summary, SumAndCountUnlabeled)
{
  Collector collector("xrootd");
  auto& s = collector.subsystem("xrootd").summary("request_bytes", "request sizes");
  s.observe(100);
  s.observe(250);
  s.observe(50);

  const std::string out = scrape(collector);
  EXPECT_NE(out.find("# TYPE xrootd_xrootd_request_bytes summary\n"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_xrootd_request_bytes_sum 400\n"), std::string::npos);
  EXPECT_NE(out.find("xrootd_xrootd_request_bytes_count 3\n"), std::string::npos);
  // A quantile-less summary emits no per-quantile series.
  EXPECT_EQ(out.find("quantile="), std::string::npos);
}

TEST(Summary, LabeledSeriesCarryLabels)
{
  Collector collector("xrootd");
  collector.subsystem("io").summaryFamily("latency_seconds", "op latency", {"op"})
                 .labels({"read"}).observe(0.25);

  const std::string out = scrape(collector);
  EXPECT_NE(out.find("xrootd_io_latency_seconds_sum{op=\"read\"} 0.25\n"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_io_latency_seconds_count{op=\"read\"} 1\n"),
            std::string::npos);
}

TEST(Summary, CachedHandleAccumulates)
{
  Collector collector("xrootd");
  auto& fam = collector.subsystem("io").summary("bytes", {});
  Summary& h = fam;        // cache the handle, then reuse it
  h.observe(10);
  h.observe(20);
  EXPECT_EQ(h.count(), 2u);
  EXPECT_DOUBLE_EQ(h.value_sum(), 30.0);
  EXPECT_EQ(&fam, &h);     // same series on repeat lookup
}

TEST(Summary, DynamicSeriesDedupsFamily)
{
  Collector collector("xrootd");
  auto& subsystem = collector.subsystem("io");
  subsystem.summarySeries("sz", "sizes", {{"dir", "in"}}).observe(5);
  subsystem.summarySeries("sz", "sizes", {{"dir", "out"}}).observe(9);

  const std::string out = scrape(collector);
  // One family header, two series.
  EXPECT_EQ(out.find("# TYPE xrootd_io_sz summary\n"),
            out.rfind("# TYPE xrootd_io_sz summary\n"));
  EXPECT_NE(out.find("xrootd_io_sz_count{dir=\"in\"} 1\n"), std::string::npos);
  EXPECT_NE(out.find("xrootd_io_sz_count{dir=\"out\"} 1\n"), std::string::npos);
}

/******************************************************************************/
/*                            O b s e r v e d                                */
/******************************************************************************/

TEST(Observed, ReadsSourceAtScrapeTime)
{
  Collector collector("xrootd");
  long long threads = 4;
  collector.subsystem("sched").observeGauge<std::int64_t>("threads", "worker threads")
                    .add({}, [&]{ return (int64_t)threads; });

  EXPECT_NE(scrape(collector).find("xrootd_sched_threads 4\n"), std::string::npos);

  threads = 9;   // the source changed; a later scrape reflects it
  EXPECT_NE(scrape(collector).find("xrootd_sched_threads 9\n"), std::string::npos);
}

TEST(Observed, CounterKindAndConstLabels)
{
  Collector collector("xrootd", {{"instance", "h1"}});
  unsigned long long hits = 7;
  collector.subsystem("cache").observeCounter<std::uint64_t>("evictions_total", "evictions",
                                    {{"tier", "ram"}})
                    .add({}, [&]{ return hits; });

  const std::string out = scrape(collector);
  EXPECT_NE(out.find("# TYPE xrootd_cache_evictions_total counter\n"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_cache_evictions_total{instance=\"h1\",tier=\"ram\"} 7\n"),
            std::string::npos);
}

TEST(Observed, MultiSeriesUnderOneFamily)
{
  Collector collector("xrootd");
  unsigned long long open = 3, read = 5;
  collector.subsystem("ops").observeCounter<std::uint64_t>("total", "operations", {}, {"op"})
                  .add({"open"}, [&]{ return open; })
                  .add({"read"}, [&]{ return read; });

  const std::string out = scrape(collector);
  // One TYPE line for the family, one series per label value.
  size_t first = out.find("# TYPE xrootd_ops_total");
  ASSERT_NE(first, std::string::npos);
  EXPECT_EQ(out.find("# TYPE xrootd_ops_total", first + 1), std::string::npos);
  EXPECT_NE(out.find("xrootd_ops_total{op=\"open\"} 3\n"), std::string::npos);
  EXPECT_NE(out.find("xrootd_ops_total{op=\"read\"} 5\n"), std::string::npos);
}

/******************************************************************************/
/*              D y n a m i c   s e r i e s   (* S e r i e s )               */
/******************************************************************************/

TEST(Dynamic, GetOrCreateDedupsFamily)
{
  Collector collector("");   // empty prefix: names pass through verbatim
  auto& subsystem = collector.subsystem("");

  ++subsystem.counterSeries("xrootd_collector_frm_events_total", "frm", {{"server","s1"},{"op","stage"}});
  subsystem.counterSeries("xrootd_collector_frm_events_total", "frm", {{"server","s1"},{"op","stage"}}) += 2;
  ++subsystem.counterSeries("xrootd_collector_frm_events_total", "frm", {{"server","s1"},{"op","purge"}});
  subsystem.gaugeSeries("xrootd_collector_active", "active", {{"server","s1"}}) = 4;
  subsystem.histogramSeries("xrootd_collector_sz", "sizes", {10,100}, {{"op","read"}}).observe(50);

  const std::string out = scrape(collector);
  // One TYPE line for the deduped counter family.
  size_t first = out.find("# TYPE xrootd_collector_frm_events_total");
  ASSERT_NE(first, std::string::npos);
  EXPECT_EQ(out.find("# TYPE xrootd_collector_frm_events_total", first + 1), std::string::npos);
  EXPECT_NE(out.find("xrootd_collector_frm_events_total{server=\"s1\",op=\"stage\"} 3\n"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_collector_frm_events_total{server=\"s1\",op=\"purge\"} 1\n"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_collector_active{server=\"s1\"} 4\n"), std::string::npos);
  EXPECT_NE(out.find("xrootd_collector_sz_bucket{op=\"read\",le=\"100\"} 1\n"),
            std::string::npos);
}

// A counter of a quantity that is not a whole number, such as seconds
TEST(Dynamic, CounterSeriesOfDoubleAddsFractions)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");

  subsystem.counterSeries<double>("copy_seconds_total", "seconds", {{"type","pull"}}) += 2.25;
  subsystem.counterSeries<double>("copy_seconds_total", "seconds", {{"type","pull"}}) += 0.5;
  subsystem.counterSeries<double>("copy_seconds_total", "seconds", {{"type","push"}}) += 1.0;

  const std::string out = scrape(collector);
  EXPECT_NE(out.find("# TYPE copy_seconds_total counter"), std::string::npos) << out;
  EXPECT_NE(out.find("copy_seconds_total{type=\"pull\"} 2.75\n"), std::string::npos) << out;
  EXPECT_NE(out.find("copy_seconds_total{type=\"push\"} 1\n"), std::string::npos) << out;
}

TEST(Dynamic, CounterSeriesOfFloatAddsFractions)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");

  subsystem.counterSeries<float>("copy_seconds_total", "seconds", {{"type","pull"}}) += 2.25f;
  subsystem.counterSeries<float>("copy_seconds_total", "seconds", {{"type","pull"}}) += 0.5f;

  const std::string out = scrape(collector);
  EXPECT_NE(out.find("# TYPE copy_seconds_total counter"), std::string::npos) << out;
  EXPECT_NE(out.find("copy_seconds_total{type=\"pull\"} 2.75\n"), std::string::npos) << out;
}

// Without a type, a counter series counts whole numbers
TEST(Dynamic, CounterSeriesIsOfUint64ByDefault)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");

  Counter<std::uint64_t>& c = subsystem.counterSeries("events_total", "events");
  c += 3;
  EXPECT_EQ(c.value(), 3u);
}

// A metric name has one value type
TEST(Dynamic, CounterSeriesOfAnotherTypeThrows)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");

  subsystem.counterSeries<double>("copy_seconds_total", "seconds", {{"type","pull"}}) += 1.5;
  EXPECT_THROW(subsystem.counterSeries("copy_seconds_total", "seconds", {{"type","pull"}}),
               std::invalid_argument);
  EXPECT_THROW(subsystem.counterSeries<float>("copy_seconds_total", "seconds", {{"type","pull"}}),
               std::invalid_argument);
}

TEST(Dynamic, GaugeSeriesOfFloatAndInt64)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");

  subsystem.gaugeSeries<float>("ratio", "ratio", {{"k","a"}}) = 0.5f;
  subsystem.gaugeSeries<std::int64_t>("open", "open", {{"k","a"}}) = -2;
  Gauge<double>& g = subsystem.gaugeSeries("load", "load", {{"k","a"}});
  g = 1.25;

  const std::string out = scrape(collector);
  EXPECT_NE(out.find("ratio{k=\"a\"} 0.5\n"), std::string::npos) << out;
  EXPECT_NE(out.find("open{k=\"a\"} -2\n"), std::string::npos) << out;
  EXPECT_NE(out.find("load{k=\"a\"} 1.25\n"), std::string::npos) << out;
}

TEST(Dynamic, TypeMismatchThrows)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");
  ++subsystem.counterSeries("m", "h");
  EXPECT_THROW(subsystem.gaugeSeries("m", "h"), std::invalid_argument);
}

// The *Series helpers are fed label values that are often remote-controlled, so
// their families are capped at kDynamicSeriesCap; combinations past the cap fold
// into a single __over_cardinality_limit__ overflow series instead of growing
// the series count without bound.
TEST(Dynamic, RemoteLabelsAreCardinalityCapped)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");

  for (std::size_t i = 0; i < XrdMetrics::kDynamicSeriesCap + 100; ++i)
      ++subsystem.counterSeries("evil_total", "h", {{"id", std::to_string(i)}});

  const std::string out = scrape(collector);
  EXPECT_NE(out.find("__over_cardinality_limit__"), std::string::npos);
}

/******************************************************************************/
/*                   R e m o v a l   o f   s e r i e s                       */
/******************************************************************************/

// A program which labels its series by a remote name, such as the server
// which sends the data, removes the series of a name which is gone.
TEST(Removal, RemovesTheSeriesOfOneLabelValueInAllFamilies)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");

  for (const char *server : {"a", "b"})
      {++subsystem.counterSeries("packets_total", "h", {{"server", server}, {"stream", "f"}});
       subsystem.gaugeSeries("files_open", "h", {{"server", server}}) = 3;
       subsystem.histogramSeries("duration_seconds", "h", {1, 10}, {{"server", server}}).observe(2);
       subsystem.summarySeries("size_bytes", "h", {{"server", server}}).observe(5);
      }
  ++subsystem.counterSeries("documents_total", "h", {{"kind", "open"}});

  EXPECT_EQ(subsystem.removeSeries({{"server", "a"}}), 4u);

  const std::string out = scrape(collector);
  EXPECT_EQ(out.find("server=\"a\""), std::string::npos) << out;
  EXPECT_NE(out.find("packets_total{server=\"b\",stream=\"f\"} 1\n"), std::string::npos) << out;
  EXPECT_NE(out.find("files_open{server=\"b\"} 3\n"), std::string::npos) << out;
  EXPECT_NE(out.find("duration_seconds_count{server=\"b\"} 1\n"), std::string::npos) << out;
  EXPECT_NE(out.find("size_bytes_count{server=\"b\"} 1\n"), std::string::npos) << out;
  EXPECT_NE(out.find("documents_total{kind=\"open\"} 1\n"), std::string::npos) << out;
}

TEST(Removal, RemovesOnlyTheSeriesWithAllTheLabels)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");

  ++subsystem.counterSeries("packets_total", "h", {{"server", "a"}, {"stream", "f"}});
  ++subsystem.counterSeries("packets_total", "h", {{"server", "a"}, {"stream", "g"}});
  ++subsystem.counterSeries("packets_total", "h", {{"server", "b"}, {"stream", "f"}});

  EXPECT_EQ(subsystem.removeSeries({{"server", "a"}, {"stream", "f"}}), 1u);

  const std::string out = scrape(collector);
  EXPECT_EQ(out.find("{server=\"a\",stream=\"f\"}"), std::string::npos) << out;
  EXPECT_NE(out.find("{server=\"a\",stream=\"g\"} 1\n"), std::string::npos) << out;
  EXPECT_NE(out.find("{server=\"b\",stream=\"f\"} 1\n"), std::string::npos) << out;
}

// No labels select no series: a caller with an empty name must not remove all.
TEST(Removal, RemovesNothingWithoutLabels)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");
  ++subsystem.counterSeries("packets_total", "h", {{"server", "a"}});

  EXPECT_EQ(subsystem.removeSeries({}), 0u);
  EXPECT_EQ(subsystem.removeSeries({{"cluster", "a"}}), 0u);
  EXPECT_NE(scrape(collector).find("packets_total{server=\"a\"} 1\n"), std::string::npos);
}

TEST(Removal, ARemovedSeriesStartsAgainAtZero)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");

  subsystem.counterSeries("packets_total", "h", {{"server", "a"}}) += 7;
  subsystem.removeSeries({{"server", "a"}});
  ++subsystem.counterSeries("packets_total", "h", {{"server", "a"}});

  EXPECT_NE(scrape(collector).find("packets_total{server=\"a\"} 1\n"), std::string::npos);
}

// A series from labels() of a family which the caller made is removed too.
TEST(Removal, RemovesASeriesOfAFamilyWithHandles)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");
  auto& family = subsystem.counterFamily<std::uint64_t>("ops_total", "h", {"op"});
  ++family.labels({"open"});
  ++family.labels({"close"});

  EXPECT_EQ(subsystem.removeSeries({{"op", "open"}}), 1u);

  const std::string out = scrape(collector);
  EXPECT_EQ(out.find("op=\"open\""), std::string::npos) << out;
  EXPECT_NE(out.find("ops_total{op=\"close\"} 1\n"), std::string::npos) << out;
}

// A scrape reads the series without a lock. It must stay correct while
// another thread removes and makes series.
TEST(Removal, AScrapeIsSafeDuringRemoval)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");
  std::atomic<bool> stop{false};

  std::thread scraper([&]{while (!stop) scrape(collector);});
  for (int round = 0; round < 200; ++round)
      {for (int i = 0; i < 50; ++i)
           ++subsystem.counterSeries("packets_total", "h", {{"server", std::to_string(i)}});
       for (int i = 0; i < 50; ++i)
           subsystem.removeSeries({{"server", std::to_string(i)}});
      }
  stop = true;
  scraper.join();

  EXPECT_EQ(scrape(collector).find("server="), std::string::npos);
}

// A label without a bound, such as the name of a client program, fills its
// family up to the cap. A sweep at a fixed interval removes the series which
// had no use in the interval.
TEST(Sweep, RemovesTheSeriesWithoutALookupSinceTheLastSweep)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");

  ++subsystem.counterSeries("app_bytes_total", "h", {{"app", "old"}});
  ++subsystem.counterSeries("app_bytes_total", "h", {{"app", "live"}});
  EXPECT_EQ(subsystem.sweepSeries("app_bytes_total"), 0u);   // both had a lookup

  ++subsystem.counterSeries("app_bytes_total", "h", {{"app", "live"}});
  EXPECT_EQ(subsystem.sweepSeries("app_bytes_total"), 1u);

  const std::string out = scrape(collector);
  EXPECT_EQ(out.find("app=\"old\""), std::string::npos) << out;
  EXPECT_NE(out.find("app_bytes_total{app=\"live\"} 2\n"), std::string::npos) << out;
}

TEST(Sweep, SweepsOnlyTheFamilyWithTheName)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");

  ++subsystem.counterSeries("app_bytes_total", "h", {{"app", "old"}});
  subsystem.gaugeSeries("files_open", "h", {{"server", "a"}}) = 3;

  subsystem.sweepSeries("app_bytes_total");
  EXPECT_EQ(subsystem.sweepSeries("app_bytes_total"), 1u);
  EXPECT_EQ(subsystem.sweepSeries("no_such_metric"), 0u);
  EXPECT_NE(scrape(collector).find("files_open{server=\"a\"} 3\n"), std::string::npos);
}

TEST(Sweep, MakesRoomUnderTheCardinalityCap)
{
  Collector collector("");
  auto& subsystem = collector.subsystem("");

  for (std::size_t i = 0; i < XrdMetrics::kDynamicSeriesCap; ++i)
      ++subsystem.counterSeries("app_bytes_total", "h", {{"app", std::to_string(i)}});
  ++subsystem.counterSeries("app_bytes_total", "h", {{"app", "late"}});
  EXPECT_EQ(scrape(collector).find("app=\"late\""), std::string::npos);

  subsystem.sweepSeries("app_bytes_total");
  EXPECT_EQ(subsystem.sweepSeries("app_bytes_total"), XrdMetrics::kDynamicSeriesCap);
  ++subsystem.counterSeries("app_bytes_total", "h", {{"app", "late"}});

  const std::string out = scrape(collector);
  EXPECT_NE(out.find("app_bytes_total{app=\"late\"} 1\n"), std::string::npos);
  // the count of the values past the cap is not lost
  EXPECT_NE(out.find("app_bytes_total{app=\"__over_cardinality_limit__\"} 1\n"),
            std::string::npos);
}

/******************************************************************************/
/*                    R e g i s t r y   /   G r o u p                        */
/******************************************************************************/

TEST(Registry, GroupIsMemoized)
{
  Collector collector("xrootd");
  EXPECT_EQ(&collector.subsystem("ops"), &collector.subsystem("ops"));
}

TEST(Registry, FullNameComposition)
{
  Collector collector("xrootd");
  auto& fam = collector.subsystem("ops").counterFamily<std::uint64_t>("requests_total", {}, {});
  EXPECT_EQ(fam.name(), "xrootd_ops_requests_total");

  // Empty prefix and/or subsystem are skipped in the join.
  Collector bare("");
  auto& f2 = bare.subsystem("").counterFamily<std::uint64_t>("just_a_name", {}, {});
  EXPECT_EQ(f2.name(), "just_a_name");
}

TEST(Registry, ProcessHasOneCollectorForEachPrefix)
{
  Collector& a = GetCollector("xrootd");
  EXPECT_EQ(&a, &GetCollector("xrootd"));
  EXPECT_EQ(a.prefix(), "xrootd");

  Collector& bare = CollectorRegistry::instance().collector("");
  EXPECT_NE(&bare, &a);
  EXPECT_EQ(bare.prefix(), "");
}

// The only test which sets the labels of the process: they can be set one time.
TEST(Registry, ProcessLabelsGoToAllItsCollectors)
{
  CollectorRegistry& reg = CollectorRegistry::instance();

  Collector& early = reg.collector("early");
  early.subsystem("s").counter<std::uint64_t>("a_total", "") += 1;
  EXPECT_FALSE(early.frozen());

  EXPECT_TRUE(reg.setGlobalLabels({{"role", "server"}}));
  EXPECT_TRUE(early.frozen());
  EXPECT_NE(scrape(early).find("early_s_a_total{role=\"server\"} 1"), std::string::npos);

  // a metric made after the labels were set
  early.subsystem("s").counter<std::uint64_t>("b_total", "") += 2;
  EXPECT_NE(scrape(early).find("early_s_b_total{role=\"server\"} 2"), std::string::npos);

  // a collector made after the labels were set
  Collector& late = reg.collector("late");
  late.subsystem("s").counter<std::uint64_t>("c_total", "") += 3;
  EXPECT_NE(scrape(late).find("late_s_c_total{role=\"server\"} 3"), std::string::npos);

  // the labels are frozen
  EXPECT_FALSE(reg.setGlobalLabels({{"role", "manager"}}));
  EXPECT_FALSE(early.setGlobalLabels({{"role", "manager"}}));
  EXPECT_NE(scrape(early).find("role=\"server\""), std::string::npos);
}

/******************************************************************************/
/*                P r o m e t h e u s   s e r i a l i z e r                   */
/******************************************************************************/

TEST(Prometheus, FamilyHeaderAndSeries)
{
  Collector collector("xrootd");
  auto& reqs = collector.subsystem("ops").counterFamily<std::uint64_t>("requests_total", "Requests processed", {"verb"});
  reqs.labels({"open"}) += 3;
  reqs.labels({"read"}) += 5;

  std::string out = scrape(collector);
  EXPECT_NE(out.find("# HELP xrootd_ops_requests_total Requests processed\n"),
            std::string::npos);
  EXPECT_NE(out.find("# TYPE xrootd_ops_requests_total counter\n"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_ops_requests_total{verb=\"open\"} 3\n"),
            std::string::npos);
  EXPECT_NE(out.find("xrootd_ops_requests_total{verb=\"read\"} 5\n"),
            std::string::npos);

  // Exactly one TYPE line for the family.
  size_t first = out.find("# TYPE xrootd_ops_requests_total");
  ASSERT_NE(first, std::string::npos);
  EXPECT_EQ(out.find("# TYPE xrootd_ops_requests_total", first + 1),
            std::string::npos);
}

TEST(Prometheus, GaugeRendersAndNoHelpWhenEmpty)
{
  Collector collector("xrootd");
  collector.subsystem("sched").gauge<std::int64_t>("threads") = 8;

  std::string out = scrape(collector);
  EXPECT_EQ(out,
            "# TYPE xrootd_sched_threads gauge\n"
            "xrootd_sched_threads 8\n");
}

TEST(Prometheus, BufferIsReusableAcrossScrapes)
{
  Collector collector("xrootd");
  Counter<std::uint64_t>& c = collector.subsystem("g").counter<std::uint64_t>("c");
  ++c;

  std::string out;
  PrometheusTextSerializer ser(out);
  collector.serialize(ser);
  std::string first = out;

  out.clear();
  collector.serialize(ser);
  EXPECT_EQ(out, first);
}

/******************************************************************************/
/*                          O T e l   J S O N                                */
/******************************************************************************/

TEST(Otel, EnvelopeAndMonotonicSum)
{
  Collector collector("xrootd");
  collector.subsystem("sched").counter<std::uint64_t>("jobs_total", "jobs scheduled")
                     += 3;

  const std::string out = scrapeOtel(collector);
  EXPECT_TRUE(jsonBalanced(out));
  EXPECT_EQ(out.rfind("{\"resourceMetrics\":[{\"resource\":{},"
                      "\"scopeMetrics\":[{\"scope\":{\"name\":\"xrootd\"},"
                      "\"metrics\":[", 0), 0u);                 // starts with envelope
  EXPECT_NE(out.size(), 0u);
  EXPECT_EQ(out.compare(out.size() - 2, 2, "]}"), 0);          // closes envelope
  // schemaUrl on both the ScopeMetrics and ResourceMetrics blocks.
  EXPECT_EQ(count(out, "\"schemaUrl\":\"https://opentelemetry.io/schemas/"
                       "1.45.0\""), 2u);
  EXPECT_TRUE(contains(out, "\"name\":\"xrootd.sched.jobs\""));
  EXPECT_TRUE(contains(out, "\"description\":\"jobs scheduled\""));
  EXPECT_TRUE(contains(out, "\"sum\":{\"aggregationTemporality\":2,"
                            "\"isMonotonic\":true,\"dataPoints\":["));
  EXPECT_TRUE(contains(out, "\"attributes\":[],\"asInt\":\"3\","));
  EXPECT_TRUE(contains(out, "\"timeUnixNano\":\""));
}

TEST(Otel, GaugeCarriesLabelsInOrder)
{
  Collector collector("xrootd", {{"instance", "h1"}});
  collector.subsystem("net").gaugeFamily<std::int64_t>("conns", "conns", {"proto"}, {{"role", "server"}})
                  .labels({"tcp"}) = 5;

  const std::string out = scrapeOtel(collector);
  EXPECT_TRUE(jsonBalanced(out));
  EXPECT_TRUE(contains(out, "\"gauge\":{\"dataPoints\":["));
  // forEachLabel order: global, family const, then variable.
  EXPECT_TRUE(contains(out,
      "\"attributes\":["
      "{\"key\":\"instance\",\"value\":{\"stringValue\":\"h1\"}},"
      "{\"key\":\"role\",\"value\":{\"stringValue\":\"server\"}},"
      "{\"key\":\"proto\",\"value\":{\"stringValue\":\"tcp\"}}],"
      "\"asInt\":\"5\","));
}

TEST(Otel, FloatGaugeAndCounterUseAsDouble)
{
  Collector collector("xrootd");
  collector.subsystem("g").gauge<double>("temp", "t") = 1.5;
  double cpu = 2.5;
  collector.subsystem("proc").observeCounter<double>("cpu_seconds_total", "cpu")
                   .add({}, [&]{ return cpu; });

  const std::string out = scrapeOtel(collector);
  EXPECT_TRUE(jsonBalanced(out));
  EXPECT_TRUE(contains(out, "\"gauge\":{\"dataPoints\":["
                            "{\"attributes\":[],\"asDouble\":1.5,"));
  EXPECT_TRUE(contains(out, "\"name\":\"xrootd.proc.cpu\",\"unit\":\"s\""));
  EXPECT_TRUE(contains(out, "\"isMonotonic\":true,\"dataPoints\":["
                            "{\"attributes\":[],\"asDouble\":2.5,"));
}

TEST(Otel, HistogramBucketsAreDecumulated)
{
  Collector collector("xrootd");
  auto& h = collector.subsystem("io").histogram("size_bytes", {1, 2, 5}, "io sizes");
  h.observe(0.5);
  h.observe(1.5);
  h.observe(3);
  h.observe(10);

  const std::string out = scrapeOtel(collector);
  EXPECT_TRUE(jsonBalanced(out));
  EXPECT_TRUE(contains(out, "\"histogram\":{\"aggregationTemporality\":2,"
                            "\"dataPoints\":["));
  EXPECT_TRUE(contains(out,
      "\"count\":\"4\",\"sum\":15,"
      "\"bucketCounts\":[\"1\",\"1\",\"1\",\"1\"],"
      "\"explicitBounds\":[1,2,5],"));
}

TEST(Otel, SummaryCountAndSum)
{
  Collector collector("xrootd");
  auto& s = collector.subsystem("io").summary("bytes", "io sizes");
  s.observe(100);
  s.observe(250);

  const std::string out = scrapeOtel(collector);
  EXPECT_TRUE(jsonBalanced(out));
  EXPECT_TRUE(contains(out, "\"summary\":{\"dataPoints\":["));
  EXPECT_TRUE(contains(out, "\"count\":\"2\",\"sum\":350,"));
  EXPECT_FALSE(contains(out, "quantileValues"));
}

// The OTLP output has the names in the form of OpenTelemetry: the parts of
// the name with dots between them, the unit in its own field and not in the
// name, and no "_total". A Prometheus server which receives OTLP makes the
// names of the text output again from them.
TEST(Otel, NameHasDotsAndTheUnitIsAField)
{
  Collector collector("xrootd");
  collector.subsystem("link").counter<std::uint64_t>("bytes_total", "bytes") += 1;
  collector.subsystem("buff").gauge<std::int64_t>("memory_bytes", "memory") = 2;
  collector.subsystem("").histogram("request_duration_seconds", {1.0}, "time").observe(0.5);
  collector.subsystem("link").gauge<std::int64_t>("connections_open", "open") = 3;
  collector.subsystem("oss").gauge<std::int64_t>("scan_timestamp_seconds", "t") = 4;

  const std::string out = scrapeOtel(collector);
  EXPECT_TRUE(jsonBalanced(out));
  EXPECT_TRUE(contains(out, "\"name\":\"xrootd.link.bytes\",\"unit\":\"By\""));
  EXPECT_TRUE(contains(out, "\"name\":\"xrootd.buff.memory\",\"unit\":\"By\""));
  EXPECT_TRUE(contains(out, "\"name\":\"xrootd.request_duration\",\"unit\":\"s\""));
  EXPECT_TRUE(contains(out, "\"name\":\"xrootd.link.connections_open\",\"description\""));
  EXPECT_TRUE(contains(out, "\"name\":\"xrootd.oss.scan_timestamp\",\"unit\":\"s\""));
  EXPECT_FALSE(contains(out, "_total"));
}

// A metric of a standard group has the name and the attribute names of its
// convention.
TEST(Otel, StandardMetricsHaveTheNamesOfTheirConvention)
{
  Collector collector("");
  collector.subsystem("http_server")
           .histogramFamily("request_duration_seconds", {0.005}, "Duration of HTTP server requests.",
                            {"http_request_method", "url_scheme", "http_response_status_code",
                             "error_type", "network_protocol_version"})
           .labels({"GET", "https", "200", "", "1.1"}).observe(0.001);
  collector.subsystem("process").gauge<std::int64_t>("resident_memory_bytes", "rss") = 1;
  collector.subsystem("process").gauge<std::int64_t>("virtual_memory_bytes", "vsz") = 2;
  collector.subsystem("process").gauge<std::int64_t>("threads", "threads") = 3;
  collector.subsystem("process").gauge<std::int64_t>("open_fds", "fds") = 4;

  const std::string out = scrapeOtel(collector);
  EXPECT_TRUE(jsonBalanced(out));
  EXPECT_TRUE(contains(out, "\"name\":\"http.server.request.duration\",\"unit\":\"s\""));
  EXPECT_TRUE(contains(out, "{\"key\":\"http.request.method\",\"value\":{\"stringValue\":\"GET\"}}"));
  EXPECT_TRUE(contains(out, "{\"key\":\"url.scheme\","));
  EXPECT_TRUE(contains(out, "{\"key\":\"http.response.status_code\",\"value\":{\"intValue\":\"200\"}}"));
  EXPECT_TRUE(contains(out, "{\"key\":\"network.protocol.version\","));
  // an attribute without a value is absent, as the conventions require
  EXPECT_FALSE(contains(out, "error.type"));
  EXPECT_FALSE(contains(out, "error_type"));
  EXPECT_TRUE(contains(out, "\"name\":\"process.memory.usage\",\"unit\":\"By\""));
  EXPECT_TRUE(contains(out, "\"name\":\"process.memory.virtual\",\"unit\":\"By\""));
  EXPECT_TRUE(contains(out, "\"name\":\"process.thread.count\",\"unit\":\"{thread}\""));
  EXPECT_TRUE(contains(out, "\"name\":\"process.unix.file_descriptor.count\",\"unit\":\"{file_descriptor}\""));
}

// A label of XRootD which is an attribute of the conventions has its name.
TEST(Otel, KnownAttributesHaveTheirStandardNames)
{
  Collector collector("xrootd");
  collector.subsystem("link").counterFamily<std::uint64_t>("bytes_total", "bytes",
                                                          {"network_io_direction"})
           .labels({"receive"}) += 1;

  const std::string out = scrapeOtel(collector);
  EXPECT_TRUE(contains(out, "{\"key\":\"network.io.direction\",\"value\":{\"stringValue\":\"receive\"}}"));
}

// A cumulative value has the time from which it counts: the start of the
// process.
TEST(Otel, CumulativePointsHaveAStartTime)
{
  Collector collector("xrootd");
  collector.subsystem("sched").counter<std::uint64_t>("jobs_total", "jobs") += 3;
  collector.subsystem("sched").gauge<std::int64_t>("threads", "threads") = 3;
  collector.subsystem("").histogram("request_duration_seconds", {1.0}, "time").observe(0.5);

  const std::string out = scrapeOtel(collector);
  EXPECT_EQ(count(out, "\"startTimeUnixNano\":\""), 2u);   // the sum and the histogram
}

// The global labels are attributes of the resource, so the points do not
// repeat them. The role gets a name in the namespace of XRootD, and the
// program is the name of the service.
TEST(Otel, GlobalLabelsAreOnTheResourceOnly)
{
  Collector collector("xrootd", {{"program", "cmsd"}, {"role", "manager"}, {"site", "T0"}});
  collector.subsystem("sched").counter<std::uint64_t>("jobs_total", "jobs") += 3;

  std::string out;
  OtelJsonSerializer ser(out, "xrootd", {{"service.name", "cmsd"}});
  ser.begin();
  ser.beginResource(collector.prefix(), collector.globalLabels());
  collector.serializeBody(ser);
  ser.endResource();
  ser.end();

  EXPECT_TRUE(jsonBalanced(out));
  EXPECT_TRUE(contains(out, "{\"key\":\"xrootd.role\",\"value\":{\"stringValue\":\"manager\"}}"));
  EXPECT_FALSE(contains(out, "\"key\":\"role\""));
  EXPECT_FALSE(contains(out, "\"key\":\"program\""));
  EXPECT_EQ(count(out, "{\"key\":\"site\","), 1u);
  EXPECT_TRUE(contains(out, "\"dataPoints\":[{\"attributes\":[],"));
}

TEST(Otel, ResourceAttributesAndEscaping)
{
  Collector collector("xrootd");
  collector.subsystem("g").gaugeFamily<std::int64_t>("x", "h", {"label"})
                .labels({"a\"b\\c"}) = 1;

  const std::string out =
      scrapeOtel(collector, "xrootd", {{"service.instance.id", "node-7"}});
  EXPECT_TRUE(jsonBalanced(out));
  EXPECT_TRUE(contains(out,
      "\"resource\":{\"attributes\":["
      "{\"key\":\"service.instance.id\","
      "\"value\":{\"stringValue\":\"node-7\"}}]}"));
  EXPECT_TRUE(contains(out, "\"stringValue\":\"a\\\"b\\\\c\""));
}

/******************************************************************************/
/*                          S n a p s h o t                                  */
/******************************************************************************/

TEST(Snapshot, LooksUpValuesByName)
{
  Collector collector("xrootd");
  collector.subsystem("sched").counter<std::uint64_t>("jobs_total") += 7;
  collector.subsystem("sched").gauge<std::int64_t>("threads") = 12;
  long long idle = 3;
  collector.subsystem("sched").observeGauge<std::int64_t>("idle").add({}, [&]{ return (int64_t)idle; });
  collector.subsystem("proc").gauge<double>("load") = 1.5;

  MetricSnapshot snap;
  collector.serialize(snap);

  EXPECT_EQ(snap.getInt("xrootd_sched_jobs_total"), 7);
  EXPECT_EQ(snap.getInt("xrootd_sched_threads"), 12);
  EXPECT_EQ(snap.getInt("xrootd_sched_idle"), 3);
  EXPECT_DOUBLE_EQ(snap.getDouble("xrootd_proc_load"), 1.5);
  EXPECT_EQ(snap.getInt("xrootd_proc_load"), 1);          // double truncated
  EXPECT_TRUE(snap.has("xrootd_sched_jobs_total"));
  EXPECT_FALSE(snap.has("xrootd_sched_missing"));
  EXPECT_EQ(snap.getInt("xrootd_sched_missing", -1), -1); // default
}

TEST(Snapshot, KeysIncludeLabels)
{
  Collector collector("xrootd");
  auto& f = collector.subsystem("proc").counterFamily<std::uint64_t>("cpu_seconds_total", {}, {"mode"});
  f.labels({"user"})   += 4;
  f.labels({"system"}) += 9;

  MetricSnapshot snap;
  collector.serialize(snap);

  EXPECT_EQ(snap.getInt("xrootd_proc_cpu_seconds_total{mode=\"user\"}"), 4);
  EXPECT_EQ(snap.getInt("xrootd_proc_cpu_seconds_total{mode=\"system\"}"), 9);
}

/******************************************************************************/
/*                G l o b a l   l a b e l s   s e t   l a t e                 */
/******************************************************************************/

// In the server, some objects register their metrics before main() runs: the
// scheduler and the ofs statistics are global objects. The configuration,
// which has the global labels (metrics.label), loads later. Thus the global
// labels must reach the series which exist already.

TEST(GlobalLabelsTest, ReachACounterThatExistsAlready)
{
  Collector collector("xrootd");
  ++collector.subsystem("sched").counter<std::uint64_t>("jobs_total", "jobs");

  EXPECT_TRUE(collector.setGlobalLabels({{"site", "CERN"}}));
  EXPECT_NE(scrape(collector).find("xrootd_sched_jobs_total{site=\"CERN\"} 1\n"),
            std::string::npos) << scrape(collector);
}

TEST(GlobalLabelsTest, ReachASeriesWithLabelsThatExistsAlready)
{
  Collector collector("xrootd");
  auto& fam = collector.subsystem("ofs").counterFamily<std::uint64_t>(
                  "opens_total", "opens", {"mode"});
  fam.labels({"read"}) += 2;

  EXPECT_TRUE(collector.setGlobalLabels({{"site", "CERN"}}));
  EXPECT_NE(scrape(collector).find(
                "xrootd_ofs_opens_total{site=\"CERN\",mode=\"read\"} 2\n"),
            std::string::npos) << scrape(collector);
}

TEST(GlobalLabelsTest, ReachAnObservedSeriesThatExistsAlready)
{
  Collector collector("xrootd");
  collector.subsystem("sched").observeGauge<std::int64_t>("threads", "threads")
           .add({}, []{return std::int64_t{12};});

  EXPECT_TRUE(collector.setGlobalLabels({{"site", "CERN"}}));
  EXPECT_NE(scrape(collector).find("xrootd_sched_threads{site=\"CERN\"} 12\n"),
            std::string::npos) << scrape(collector);
}

TEST(GlobalLabelsTest, ReachAHistogramThatExistsAlready)
{
  Collector collector("xrootd");
  collector.subsystem("io").histogram("size_bytes", {1, 2, 5}, "io sizes").observe(2);

  EXPECT_TRUE(collector.setGlobalLabels({{"site", "CERN"}}));
  EXPECT_NE(scrape(collector).find(
                "xrootd_io_size_bytes_bucket{site=\"CERN\",le=\"2\"} 1\n"),
            std::string::npos) << scrape(collector);
}

TEST(GlobalLabelsTest, ReachASummaryThatExistsAlready)
{
  Collector collector("xrootd");
  collector.subsystem("io").summary("request_bytes", "request sizes").observe(8);

  EXPECT_TRUE(collector.setGlobalLabels({{"site", "CERN"}}));
  EXPECT_NE(scrape(collector).find(
                "xrootd_io_request_bytes_count{site=\"CERN\"} 1\n"),
            std::string::npos) << scrape(collector);
}

// A series which is made after the call has the labels too
TEST(GlobalLabelsTest, ReachASeriesThatIsMadeLater)
{
  Collector collector("xrootd");
  ++collector.subsystem("sched").counter<std::uint64_t>("jobs_total", "jobs");
  ASSERT_TRUE(collector.setGlobalLabels({{"site", "CERN"}}));

  ++collector.subsystem("link").counter<std::uint64_t>("connections_total", "c");
  EXPECT_NE(scrape(collector).find(
                "xrootd_link_connections_total{site=\"CERN\"} 1\n"),
            std::string::npos) << scrape(collector);
}

// A second call replaces the labels of the first one
TEST(GlobalLabelsTest, AreReplacedByASecondCall)
{
  Collector collector("xrootd", {{"site", "OLD"}});
  ++collector.subsystem("sched").counter<std::uint64_t>("jobs_total", "jobs");

  EXPECT_TRUE(collector.setGlobalLabels({{"site", "CERN"}, {"role", "server"}}));
  EXPECT_NE(scrape(collector).find(
                "xrootd_sched_jobs_total{site=\"CERN\",role=\"server\"} 1\n"),
            std::string::npos) << scrape(collector);
}

// A scrape reads the label text of each series without a lock, and a
// monitoring system has the series with their labels after the first scrape.
// Thus the labels cannot change any more after the registry was serialized.
TEST(GlobalLabelsTest, AreRefusedAfterTheRegistryWasSerialized)
{
  Collector collector("xrootd");
  ++collector.subsystem("sched").counter<std::uint64_t>("jobs_total", "jobs");
  const std::string before = scrape(collector);

  EXPECT_FALSE(collector.setGlobalLabels({{"site", "CERN"}}));
  EXPECT_EQ(scrape(collector), before);
}

// A label name can be in a series only one time: Prometheus refuses a scrape
// with a series that has a name two times. A label of the family is more
// specific than a global label, so it replaces a global label with its name.

TEST(GlobalLabelsTest, GiveWayToAConstLabelOfTheFamilyWithTheSameName)
{
  Collector collector("xrootd", {{"program", "xrootd"}, {"site", "CERN"}});
  collector.subsystem("").gauge<std::int64_t>("server_info", "identity",
                                              {{"host", "h1"}, {"site", "cluster-a"}}) = 1;

  EXPECT_NE(scrape(collector).find(
                "xrootd_server_info{program=\"xrootd\",host=\"h1\",site=\"cluster-a\"} 1\n"),
            std::string::npos) << scrape(collector);
}

TEST(GlobalLabelsTest, GiveWayToAVariableLabelOfTheFamilyWithTheSameName)
{
  Collector collector("xrootd", {{"program", "xrootd"}, {"site", "CERN"}});
  auto& fam = collector.subsystem("cms").counterFamily<std::uint64_t>(
                  "redirects_total", "redirects", {"site"});
  ++fam.labels({"remote"});

  EXPECT_NE(scrape(collector).find(
                "xrootd_cms_redirects_total{program=\"xrootd\",site=\"remote\"} 1\n"),
            std::string::npos) << scrape(collector);
}

// The OTLP form has the global labels on the resource, and the labels of the
// family on each point, so the name is not two times in one place there.
TEST(GlobalLabelsTest, GiveWayOnlyInTheSeriesWhichHasTheName)
{
  Collector collector("xrootd", {{"site", "CERN"}});
  collector.subsystem("").gauge<std::int64_t>("server_info", "identity",
                                              {{"site", "cluster-a"}}) = 1;
  ++collector.subsystem("sched").counter<std::uint64_t>("jobs_total", "jobs");

  EXPECT_NE(scrape(collector).find("xrootd_sched_jobs_total{site=\"CERN\"} 1\n"),
            std::string::npos) << scrape(collector);
}

// The summary statistics of the server (xrd.report, "query stats") read the
// values from a snapshot of the registry, by the name of the series with the
// labels of its family. The global labels are different on each server
// (program, role, metrics.label), so they are not in the key of a series.
TEST(GlobalLabelsTest, AreNotInTheKeysOfASnapshot)
{
  Collector collector("xrootd", {{"program", "xrootd"}, {"site", "CERN"}});
  collector.subsystem("sched").counter<std::uint64_t>("jobs_total", "jobs") += 5;
  collector.subsystem("").counterFamily<std::uint64_t>("logins_total", "logins",
                                                       {"result"})
           .labels({"attempt"}) += 3;

  MetricSnapshot snap;
  collector.serialize(snap);
  EXPECT_EQ(snap.getInt("xrootd_sched_jobs_total", -1), 5);
  EXPECT_EQ(snap.getInt("xrootd_logins_total{result=\"attempt\"}", -1), 3);
}
