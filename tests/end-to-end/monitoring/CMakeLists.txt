if(BUILD_HTTP)
  add_bats_tests(dashboards-server.bats)
  add_bats_tests(http.bats)
  add_bats_tests(metrics.bats)
  add_bats_tests(metrics-cluster.bats)
  add_bats_tests(metrics-space.bats)
  add_bats_tests(metrics-standard.bats)
  add_bats_tests(tpc.bats)
endif()

# A check of the dashboards which are installed with the monitoring collector
# against its sources. It needs no build of the collector.
add_bats_tests(dashboards.bats)

# The STOMP broker of the tests, with a client which is not the collector
add_bats_tests(stomp-server.bats)

# The tests of the monitoring collector, which a client-only build does not
# have
if(TARGET xrdmoncollect)
  # XrdCl programs which make the server report an error on the f-stream:
  # xrdreadv-eof reads past the end of a file, and xrdopen-denied opens a
  # file for write two times, thus the server denies the second open.
  add_executable(xrdreadv-eof readv_eof.cc)
  target_link_libraries(xrdreadv-eof PRIVATE XrdCl)

  add_executable(xrdopen-denied open_denied.cc)
  target_link_libraries(xrdopen-denied PRIVATE XrdCl)

  add_bats_tests(collector.bats)
  add_bats_tests(collector-config.bats)
  add_bats_tests(collector-stomp.bats)
  add_bats_tests(collector-otlp.bats)
  add_bats_tests(collector-formats.bats)
  add_bats_tests(collector-idle-reap.bats)
  add_bats_tests(collector-user-ttl.bats)

  # The collector takes a socket of the service manager only when it is built
  # with libsystemd (sd_listen_fds)
  if(SYSTEMD_FOUND)
    add_bats_tests(collector-socket.bats)
  endif()
  add_bats_tests(shovel.bats)
endif()
