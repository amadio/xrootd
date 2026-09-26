add_unit_tests(SOURCES XrdScheduler.cc LIBRARIES XrdUtils)

# The stats tests link XrdServer, which a client-only build does not have
if(NOT TARGET XrdServer)
  return()
endif()

add_unit_tests(stats
  SOURCES
    XrdSchedulerStats.cc
    XrdStatsLegacy.cc
  LIBRARIES
    XrdServer
    XrdUtils
)
