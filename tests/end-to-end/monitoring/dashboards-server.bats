#!/usr/bin/env bash

# The dashboards of the server, one for each role (src/XrdMetrics). A
# dashboard must have no panel without data for a server of its role: each
# metric of the dashboard has a series on such a server, after some requests.

load ../setup/server.bash

DASHBOARDS=$BATS_TEST_DIRNAME/../../../src/XrdMetrics

setup_file() {
    require_commands curl python3
    require_plugin libXrdHttpMetricsExporter
}

teardown() {
    stop_servers
}

# missing <port> [--allow names] <dashboard>...: print the metrics of the
# dashboards which the server at the HTTP port does not have
missing() {
    local port=$1
    shift
    curl --silent --fail "http://localhost:$port/metrics" |
        python3 "$BATS_TEST_DIRNAME/dashboard-series.py" "$@"
}

# The server has a space name (oss.space), for the row of the space names
@test "a data server has a series for each metric of the server dashboard" {
    mkdir "$BATS_TEST_TMPDIR/partition" "$BATS_TEST_TMPDIR/usage"
    start_server http.cfg metrics.cfg metrics-all.cfg metrics-space.cfg
    echo 'content' > "$SERVER_DATA/file"
    xrdcp -f "$SERVER_URL//file" "$BATS_TEST_TMPDIR/copy"

    run -0 missing "$SERVER_PORT" "$DASHBOARDS/grafana-server-dashboard.json"
    assert_output ''
}

@test "a server with HTTP has a series for each metric of the HTTP dashboard" {
    start_server http.cfg metrics.cfg metrics-all.cfg
    echo 'content' > "$SERVER_DATA/file"
    curl --silent --fail --output /dev/null "$SERVER_HTTP/file"

    run -0 missing "$SERVER_PORT" "$DASHBOARDS/grafana-http-dashboard.json"
    assert_output ''
}

@test "a data server has a series for each xrootd metric of the node dashboard" {
    start_server http.cfg metrics.cfg metrics-all.cfg
    echo 'content' > "$SERVER_DATA/file"
    xrdcp -f "$SERVER_URL//file" "$BATS_TEST_TMPDIR/copy"

    run -0 missing "$SERVER_PORT" "$DASHBOARDS/grafana-node-dashboard.json"
    assert_output ''
}

@test "a cache has a series for each metric of the cache dashboard" {
    start_server origin
    export ORIGIN="localhost:$ORIGIN_PORT"
    start_server cache cache http.cfg metrics.cfg metrics-all.cfg
    head -c 300000 /dev/urandom > "$ORIGIN_DATA/file"
    xrdcp -f "$CACHE_URL//file" "$BATS_TEST_TMPDIR/copy"

    run -0 missing "$CACHE_PORT" "$DASHBOARDS/grafana-cache-dashboard.json"
    assert_output ''
}

@test "a cache has a series for each metric of the proxy dashboard" {
    start_server origin
    export ORIGIN="localhost:$ORIGIN_PORT"
    start_server cache cache http.cfg metrics.cfg metrics-all.cfg
    head -c 300000 /dev/urandom > "$ORIGIN_DATA/file"
    xrdcp -f "$CACHE_URL//file" "$BATS_TEST_TMPDIR/copy"

    run -0 missing "$CACHE_PORT" "$DASHBOARDS/grafana-proxy-dashboard.json"
    assert_output ''
}
