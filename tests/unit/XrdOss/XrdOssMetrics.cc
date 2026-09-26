// Unit tests for the space metrics of the storage system: one pass of
// XrdOssMetrics::Refresh() on a subsystem of the test. The test process has
// no space name, so only the metrics of the paths are tested here; the
// end-to-end tests (metrics-space.bats) test the space names.

#include <cstdlib>
#include <string>

#include <sys/statvfs.h>
#include <unistd.h>

#include "XrdMetrics/XrdMetricsRegistry.hh"
#include "XrdMetrics/XrdMetricsSerializer.hh"
#include "XrdOss/XrdOssMetrics.hh"

#include <gtest/gtest.h>

namespace
{
std::string scrape(const XrdMetrics::Collector& collector)
{
  std::string out;
  XrdMetrics::PrometheusTextSerializer ser(out);
  collector.serialize(ser);
  return out;
}

// A directory which exists on each host where the tests run
const char* existingDir()
{
  const char* tmp = getenv("TMPDIR");
  return tmp && *tmp ? tmp : "/tmp";
}
}

TEST(OssMetrics, PathHasTheSizeOfItsFileSystem)
{
  XrdMetrics::Collector collector("xrootd");
  struct statvfs fs;
  ASSERT_EQ(statvfs(existingDir(), &fs), 0);

  XrdOssMetrics::Refresh(collector.subsystem("oss"), {{"/data", existingDir()}}, 1000);

  const unsigned long long size =
      static_cast<unsigned long long>(fs.f_blocks) * fs.f_frsize;
  EXPECT_NE(scrape(collector).find("xrootd_oss_path_size_bytes{path=\"/data\"} "
                                   + std::to_string(size) + "\n"),
            std::string::npos) << scrape(collector);
}

TEST(OssMetrics, PathHasItsFreeSpaceAndItsMountMode)
{
  XrdMetrics::Collector collector("xrootd");
  XrdOssMetrics::Refresh(collector.subsystem("oss"), {{"/data", existingDir()}}, 1000);

  const std::string out = scrape(collector);
  EXPECT_NE(out.find("xrootd_oss_path_free_bytes{path=\"/data\"} "), std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_oss_path_readonly{path=\"/data\"} 0\n"), std::string::npos) << out;
}

TEST(OssMetrics, LabelIsTheLogicalPath)
{
  XrdMetrics::Collector collector("xrootd");
  XrdOssMetrics::Refresh(collector.subsystem("oss"), {{"/data", existingDir()}}, 1000);

  EXPECT_EQ(scrape(collector).find(std::string("path=\"") + existingDir() + "\""),
            std::string::npos);
}

TEST(OssMetrics, PassSetsItsTime)
{
  XrdMetrics::Collector collector("xrootd");
  XrdOssMetrics::Refresh(collector.subsystem("oss"), {}, 1794000000);

  EXPECT_NE(scrape(collector).find("xrootd_oss_scan_timestamp_seconds 1794000000\n"),
            std::string::npos) << scrape(collector);
}

// Without a path and without a space name, only the time of the pass exists:
// no family is there without a series.
TEST(OssMetrics, NoPathGivesNoPathMetrics)
{
  XrdMetrics::Collector collector("xrootd");
  XrdOssMetrics::Refresh(collector.subsystem("oss"), {}, 1000);

  const std::string out = scrape(collector);
  EXPECT_EQ(out.find("xrootd_oss_path_"), std::string::npos) << out;
  EXPECT_EQ(out.find("xrootd_oss_space_"), std::string::npos) << out;
}

TEST(OssMetrics, PathWhichCannotBeReadHasNoSeries)
{
  XrdMetrics::Collector collector("xrootd");
  XrdOssMetrics::Refresh(collector.subsystem("oss"),
                         {{"/gone", "/no/such/directory/of/the/test"},
                          {"/data", existingDir()}}, 1000);

  const std::string out = scrape(collector);
  EXPECT_EQ(out.find("path=\"/gone\""), std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_oss_path_size_bytes{path=\"/data\"} "), std::string::npos) << out;
}

// A path whose file system goes away loses its series, so that a scrape does
// not show the old values as if they were new.
TEST(OssMetrics, PathLosesItsSeriesWhenItsFileSystemGoesAway)
{
  XrdMetrics::Collector collector("xrootd");
  char dir[] = "/tmp/xrdossmetricsXXXXXX";
  ASSERT_NE(mkdtemp(dir), nullptr);

  XrdOssMetrics::Refresh(collector.subsystem("oss"), {{"/data", dir}}, 1000);
  ASSERT_NE(scrape(collector).find("xrootd_oss_path_size_bytes{path=\"/data\"} "),
            std::string::npos);

  ASSERT_EQ(rmdir(dir), 0);
  XrdOssMetrics::Refresh(collector.subsystem("oss"), {{"/data", dir}}, 1030);

  const std::string out = scrape(collector);
  EXPECT_EQ(out.find("path=\"/data\""), std::string::npos) << out;
  EXPECT_NE(out.find("xrootd_oss_scan_timestamp_seconds 1030\n"), std::string::npos) << out;
}
