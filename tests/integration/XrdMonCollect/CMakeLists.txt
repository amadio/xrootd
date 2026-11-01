# The STOMP client of xrdmoncollect against a broker on the loopback interface.
# The broker is a thread of the test.
add_executable(xrdmoncollect-integration-tests
  XrdMonStomp.cc
  ${CMAKE_SOURCE_DIR}/src/XrdApps/XrdMonCollect/XrdMonStomp.cc)

target_link_libraries(xrdmoncollect-integration-tests
  XrdUtils Threads::Threads GTest::gtest GTest::gtest_main)

gtest_discover_tests(xrdmoncollect-integration-tests
  TEST_PREFIX integration.XrdMonCollect.
  PROPERTIES DISCOVERY_TIMEOUT 10)
