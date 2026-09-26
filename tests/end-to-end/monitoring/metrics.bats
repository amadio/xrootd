#!/usr/bin/env bash

# The metrics which the server gives at /metrics of XrdHttp, in the
# Prometheus format. The directive metrics.label adds a label to each series,
# for example the site, so that a monitoring system can tell the servers of
# several sites apart.

load ../setup/server.bash

setup() {
    require_commands curl
    require_plugin libXrdHttpMetricsExporter
    start_server http.cfg metrics.cfg
}

teardown() {
    stop_servers
}

metrics() {
    curl --silent --fail "$SERVER_HTTP/metrics"
}

# series <name> <label>: print the value of the series of the metric which has
# the label, for example: series xrootd_logins_total 'result="noauth"'
series() {
    metrics | sed -n -E "s/^$1\\{[^}]*$2[^}]*\\} //p"
}

# http_get: get a file of the server over HTTP, as one client session
http_get() {
    echo 'content' > "$SERVER_DATA/file"
    curl --silent --fail --output /dev/null "$SERVER_HTTP/file"
}

# The statistics of the file system layer are a global object of the server.
# It makes its metrics before the server reads its configuration.
@test "a label of metrics.label is on a metric which exists before the configuration" {
    run -0 metrics
    assert_output --regexp 'xrootd_ofs_handles\{[^}]*site="TEST-SITE"[^}]*\} [0-9]'
}

# The metrics of the connections are made when the server starts its network,
# after the configuration.
@test "a label of metrics.label is on a metric which is made after the configuration" {
    run -0 metrics
    assert_output --regexp 'xrootd_link_connections_total\{[^}]*site="TEST-SITE"[^}]*\} [0-9]'
}

# The file system gives the role of the server when it loads, which is after
# the server made most of its metrics. The server of the test has no all.role
# directive, so the role is the default of the file system.
@test "the role of the server is a label of a metric which exists before the configuration" {
    run -0 metrics
    assert_output --regexp "xrootd_ofs_handles\\{[^}]*role=\"$(config role)\"[^}]*\\} [0-9]"
}

@test "the role of the server is a label of a metric which is made after the configuration" {
    run -0 metrics
    assert_output --regexp "xrootd_link_connections_total\\{[^}]*role=\"$(config role)\"[^}]*\\} [0-9]"
}

@test "the server reports no problem with the labels of metrics.label" {
    run -0 cat "$SERVER_LOG"
    refute_output --partial 'metrics global labels ignored'
}

# Prometheus refuses a whole scrape when one series has a label name two
# times. The server has its own "site" label on xrootd_server_info, from
# all.sitename, and metrics.label of the test adds a "site" label to all
# series.
@test "no series of the server has a label name two times" {
    run -0 bash -c "curl --silent --fail '$SERVER_HTTP/metrics' | python3 '$BATS_TEST_DIRNAME/duplicate-labels.py'"
    assert_output ''
}

# xrootd_server_info has the identity of the server in its labels, with the
# names that the metrics of xrdmoncollect use for the same things. The server
# of the test has the name "server" for its instance and for all.sitename.

@test "xrootd_server_info has the cluster of all.sitename" {
    run -0 metrics
    assert_output --regexp 'xrootd_server_info\{[^}]*cluster="server"[^}]*\} 1'
}

# A label "instance" from the server becomes "exported_instance" in
# Prometheus, which sets "instance" to the address of the scrape.
@test "xrootd_server_info has the instance name as instance_name" {
    run -0 metrics
    assert_output --regexp 'xrootd_server_info\{[^}]*instance_name="server"[^}]*\} 1'
}

@test "xrootd_server_info has the version of the server" {
    run -0 metrics
    assert_output --regexp "xrootd_server_info\{[^}]*version=\"$(xrootd -v 2>&1)\"[^}]*\} 1"
}

# The configuration which a client gets with "xrdfs query config" is also in
# the metrics: the numbers in xrootd_server_config, by name, and the texts as
# labels of xrootd_server_config_info.

# config <name>: print the answer of the server to "query config <name>"
config() {
    xrdfs "$SERVER_URL" query config "$1"
}

@test "xrootd_server_config has the limits of query config" {
    local name
    for name in bind_max pio_max readv_ior_max readv_iov_max; do
        run -0 series xrootd_server_config "name=\"$name\""
        assert_output "$(config "$name")"
    done
}

@test "xrootd_server_config has no limit which the server does not have" {
    # the server of the test has no TLS, thus no TLS port
    run -0 series xrootd_server_config 'name="tls_port"'
    refute_output
}

@test "xrootd_server_config_info has the role of the server" {
    run -0 metrics
    assert_output --regexp "xrootd_server_config_info\\{[^}]*role=\"$(config role)\""
}

@test "xrootd_server_config_info has the checksums of the server" {
    run -0 metrics
    assert_output --regexp "xrootd_server_config_info\\{[^}]*chksum=\"$(config chksum)\""
}

@test "xrootd_server_config_info has an empty label for a feature which is off" {
    # the server of the test has no third-party copy
    run -0 metrics
    assert_output --regexp 'xrootd_server_config_info\{[^}]*tpc=""'
}

# XrdHttp reports the user agent of each connection to the monitoring with a
# "set" request of its own, through the bridge to the xroot protocol. The
# client did not ask for it, thus it is not an operation of the client.
@test "an HTTP request is not counted as a set operation" {
    http_get
    run -0 series xrootd_misc_ops_total 'op="set"'
    assert_output 0
}

@test "an HTTP request is not counted as a misc operation for its user agent" {
    http_get
    # the stat of the file by the GET request is the only one
    run -0 series xrootd_ops_total 'op="misc"'
    assert_output 1
}

# A client over HTTP has no login request: XrdHttp attaches it to the xroot
# protocol. It is a session of a client as a login over root:// is.
@test "an HTTP session is counted as a login attempt" {
    http_get
    run -0 series xrootd_login_attempts_total ''
    assert_output 1
}

@test "an HTTP session without credentials is counted as a login without authentication" {
    http_get
    run -0 series xrootd_logins_total 'result="unauthenticated"'
    assert_output 1
}

@test "a session over root:// is still counted as one login attempt" {
    xrdfs "$SERVER_URL" stat /
    run -0 series xrootd_login_attempts_total ''
    assert_output 1
}

# The attempts are not a result: a sum over the results is the number of
# logins which ended.
@test "the results of the logins do not have the attempts" {
    xrdfs "$SERVER_URL" stat /
    run -0 metrics
    refute_output --regexp 'xrootd_logins_total\{[^}]*result="attempt"'
    assert_output --regexp 'xrootd_logins_total\{[^}]*result="(authenticated|unauthenticated)"[^}]*\} 1'
}

# Names and labels which follow the general rules for metric names.
@test "the gauge of the open connections has no name of a counter family" {
    run -0 metrics
    assert_output --regexp 'xrootd_link_connections_open\{[^}]*\} [0-9]'
    refute_output --regexp $'\nxrootd_link_connections\\{'
}

@test "the bytes of the connections have the direction of the network conventions" {
    http_get
    run -0 series xrootd_link_bytes_total 'network_io_direction="transmit"'
    assert_output --regexp '^[1-9][0-9]*$'
    run -0 series xrootd_link_bytes_total 'network_io_direction="receive"'
    assert_output --regexp '^[1-9][0-9]*$'
}

@test "the bytes of file I/O are in xrootd_io_bytes_total" {
    run -0 metrics
    assert_output --regexp 'xrootd_io_bytes_total\{[^}]*op="read"[^}]*\} [0-9]'
    refute_output --regexp $'\nxrootd_bytes_total\\{'
}

@test "the count of poll enables is a counter" {
    run -0 metrics
    assert_output --partial '# TYPE xrootd_poll_enables_total counter'
}

@test "the open files with persist on successful close are not a mode" {
    run -0 metrics
    assert_output --regexp 'xrootd_ofs_posc_files_open\{[^}]*\} 0'
    refute_output --regexp 'xrootd_ofs_files_open\{[^}]*mode="posc"'
}

@test "the HTTP counters of XRootD have the label names of the conventions" {
    http_get
    run -0 series xrootd_http_requests_total 'http_request_method="GET"'
    assert_output --regexp '^[1-9][0-9]*$'
    run -0 series xrootd_http_responses_total 'http_response_status_code="200"'
    assert_output --regexp '^[1-9][0-9]*$'
}

@test "an HTTP method which the server does not know is counted as _OTHER" {
    run curl --silent --output /dev/null -X BREW "$SERVER_HTTP/file"
    run -0 series xrootd_http_requests_total 'http_request_method="_OTHER"'
    assert_output --regexp '^[1-9][0-9]*$'
    run -0 metrics
    refute_output --regexp 'xrootd_http_requests_total\{[^}]*"(Unknown|Malformed)"'
}

# The server counts one session for each connection of a client to the xroot
# protocol, and for each HTTP connection which attaches to it. The name of
# the metric was xrootd_requests_total, but it never counted requests.
@test "the sessions of clients are in xrootd_sessions_total" {
    http_get
    xrdfs "$SERVER_URL" stat /
    run -0 series xrootd_sessions_total ''
    assert_output 2
}

@test "the server has no metric of sessions with the name of requests" {
    run -0 metrics
    refute_output --regexp '(^|[[:space:]])xrootd_requests_total'
}

# xrootd_ops_total has one value "misc" for all requests which are not an
# open or an I/O operation. xrootd_misc_ops_total has each of them by name,
# also the ones which are not for a path.
@test "a close request is counted by its name" {
    echo 'content' > "$SERVER_DATA/file"
    xrdcp --silent "$SERVER_URL//file" "$BATS_TEST_TMPDIR/copy"
    run -0 series xrootd_misc_ops_total 'op="close"'
    assert_output 1
}

@test "a protocol request is counted by its name" {
    xrdfs "$SERVER_URL" stat /
    run -0 series xrootd_misc_ops_total 'op="protocol"'
    assert_output --regexp '^[1-9][0-9]*$'
}

# The summary statistics (xrd.report, "query stats") have the same counters
# as /metrics. The labels of metrics.label are only for /metrics.
@test "the summary statistics have the counters of a server with metrics.label" {
    run -0 xrdfs "$SERVER_URL" query stats a
    assert_output --partial '<stats id="xrootd"><num>1</num>'
}

# The metrics of the process, with the names that Prometheus dashboards for a
# process expect: they have no "xrootd_" prefix.

@test "the server reports the resident memory of its process" {
    run -0 series process_resident_memory_bytes ''
    assert_output --regexp '^[1-9][0-9]{6,}$'
}

@test "the server reports the start time of its process" {
    # a time of this century, not after the scrape
    run -0 bash -c "curl --silent --fail '$SERVER_HTTP/metrics' | awk -v now=\"\$(date +%s)\" '
        /^process_start_time_seconds/ { ok = (\$NF > 1700000000 && \$NF <= now + 1) }
        END { exit !ok }'"
}

@test "the metrics of the process have the labels of metrics.label" {
    run -0 series process_resident_memory_bytes 'site="TEST-SITE"'
    assert_output --regexp '^[1-9][0-9]{6,}$'
}

@test "the server has no metric of its process with the xrootd prefix" {
    run -0 metrics
    refute_output --partial 'xrootd_process_'
}

@test "the virtual memory of the process is not less than its resident memory" {
    run -0 metrics
    resident=$(sed -n -E 's/^process_resident_memory_bytes\{[^}]*\} //p' <<< "$output")
    virtual=$(sed -n -E 's/^process_virtual_memory_bytes\{[^}]*\} //p' <<< "$output")
    (( virtual >= resident && resident > 0 ))
}

@test "the limit of file descriptors of the process is above the open ones" {
    run -0 metrics
    open=$(sed -n -E 's/^process_open_fds\{[^}]*\} //p' <<< "$output")
    max=$(sed -n -E 's/^process_max_fds\{[^}]*\} //p' <<< "$output")
    (( max > open && open > 0 ))
}

# The server has at least its main thread, the threads of the scheduler and
# the poller threads
@test "the server reports the number of its threads" {
    run -0 series process_threads ''
    assert_output --regexp '^[1-9][0-9]+$'
}

@test "the server reports the number of its open file descriptors" {
    run -0 series process_open_fds ''
    assert_output --regexp '^[1-9][0-9]*$'
}

# xrootd_request_duration_seconds is a histogram of the time from a complete
# request to the end of its response. The label "op" is the class of the
# request, and the label "network_protocol_name" tells a request of an xroot client from
# a request which XrdHttp makes for an HTTP client.

# durations <labels>: print the number of requests in the series
durations() {
    series xrootd_request_duration_seconds_count "$1"
}

@test "an open over root:// has one request duration" {
    echo 'content' > "$SERVER_DATA/file"
    xrdcp --silent "$SERVER_URL//file" "$BATS_TEST_TMPDIR/copy"
    run -0 durations 'op="open",network_protocol_name="xroot"'
    assert_output 1
}

@test "a read over root:// has a request duration" {
    echo 'content' > "$SERVER_DATA/file"
    xrdcp --silent "$SERVER_URL//file" "$BATS_TEST_TMPDIR/copy"
    run -0 durations 'op="read",network_protocol_name="xroot"'
    assert_output --regexp '^[1-9][0-9]*$'
}

@test "a write over root:// has a request duration" {
    echo 'content' > "$BATS_TEST_TMPDIR/file"
    xrdcp --silent "$BATS_TEST_TMPDIR/file" "$SERVER_URL//upload"
    run -0 durations 'op="write",network_protocol_name="xroot"'
    assert_output --regexp '^[1-9][0-9]*$'
}

@test "a stat over root:// has one request duration" {
    xrdfs "$SERVER_URL" stat /
    run -0 durations 'op="stat",network_protocol_name="xroot"'
    assert_output 1
}

@test "a request of an HTTP client has a duration with the http protocol" {
    http_get
    run -0 durations 'op="open",network_protocol_name="http"'
    assert_output 1
}

@test "a request of an HTTP client has no duration with the xroot protocol" {
    http_get
    run -0 durations 'network_protocol_name="xroot"'
    assert_output ''
}

# A request class which the server did not serve has no series, so that the
# number of series stays low.
@test "a request class without requests has no duration series" {
    xrdfs "$SERVER_URL" stat /
    run -0 durations 'op="dirlist"'
    assert_output ''
}

# The test accepts any duration below 10 seconds: the request is a stat of a
# local directory, and the limit only finds a wrong unit or a wrong start.
@test "the sum of the request durations is in seconds" {
    xrdfs "$SERVER_URL" stat /
    run -0 series xrootd_request_duration_seconds_sum 'op="stat",network_protocol_name="xroot"'
    awk -v sum="$output" 'BEGIN { exit !(sum > 0 && sum < 10) }'
}

@test "the last bucket of the request durations has all requests" {
    xrdfs "$SERVER_URL" stat /
    run -0 series xrootd_request_duration_seconds_bucket 'op="stat",network_protocol_name="xroot",le="\+Inf"'
    assert_output 1
}

# The server gives a checksum request to a job, and the job sends the
# response. The request path cannot measure this, so the request is not in
# the histogram. A wrong short duration would be worse than no duration.
@test "a request which a job completes has no request duration" {
    echo 'content' > "$SERVER_DATA/file"
    xrdfs "$SERVER_URL" query checksum /file
    run -0 durations 'op="query"'
    assert_output ''
}

# The groups of metrics with standard names (metrics.standard): the server of
# this file has the default, see metrics-standard.bats for the other cases.
@test "the server has no HTTP server metrics with standard names by default" {
    http_get
    run -0 metrics
    refute_output --partial 'http_server_'
}

# The space metrics of the storage system: the server of this file exports
# "/" and has no oss.space, see metrics-space.bats for the other cases.
@test "the server reports the space of its exported path" {
    run -0 series xrootd_oss_path_size_bytes 'path="."'
    assert_output --regexp '^[1-9][0-9]+$'
}

@test "a server without a space name has no metrics of a space name" {
    run -0 metrics
    refute_output --partial 'xrootd_oss_space_'
}
