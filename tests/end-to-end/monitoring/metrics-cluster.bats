#!/usr/bin/env bash

# The metrics of the cluster management service (cmsd) of a manager, which the
# cmsd serves over HTTP when its configuration loads the HTTP protocol with
# the metrics handler. Each test starts a manager with one data server.

load ../setup/cluster.bash

# shellcheck disable=SC2034 # BATS reads it
BATS_TEST_TIMEOUT=120

setup() {
    require_commands curl python3
    require_plugin libXrdHttpMetricsExporter
    cd "$BATS_TEST_TMPDIR"
    export CMSD_METRICS_PORT
    CMSD_METRICS_PORT=$(free_port)
    start_manager man "" metrics-cmsd.cfg
    start_data_server srv man metrics-cmsd.cfg
    wait_for 30 nodes_are 1
}

teardown() {
    stop_servers
}

metrics() {
    curl --silent --fail "http://localhost:$CMSD_METRICS_PORT/metrics"
}

# value <name>: the value of the series of the metric
value() {
    metrics | sed -n -E "s/^$1(\\{[^}]*\\})? //p"
}

nodes_are() {
    [[ $(value xrootd_cms_nodes) == "$1" ]]
}

@test "the cmsd of a manager serves its metrics over HTTP" {
    run -0 value xrootd_cms_nodes
    assert_output 1
}

@test "the metrics of a cmsd have its program as a label" {
    run -0 metrics
    assert_output --regexp 'xrootd_cms_nodes\{[^}]*program="cmsd"'
}

# A data server reports its space to the manager in MB. The size of the
# cluster is the size of the file system of its one data server.
@test "the space of the cluster is the space of its data server in bytes" {
    run -0 value xrootd_cms_space_size_bytes
    run -0 python3 -c "
import os, sys
s = os.statvfs(sys.argv[1])
size = s.f_blocks * s.f_frsize
print(abs(float(sys.argv[2]) - size) <= 2 * 1024 * 1024)" "$SRV_DATA" "$output"
    assert_output True
}

@test "the free space of the cluster is not more than its size" {
    run -0 metrics
    size=$(sed -n -E 's/^xrootd_cms_space_size_bytes(\{[^}]*\})? //p' <<< "$output")
    free=$(sed -n -E 's/^xrootd_cms_space_free_bytes(\{[^}]*\})? //p' <<< "$output")
    run -0 python3 -c "import sys; print(0 <= float(sys.argv[2]) <= float(sys.argv[1]))" "$size" "$free"
    assert_output True
}

# The dashboard of the cluster manager has no panel without data for a cmsd
# of a manager.
@test "the cmsd of a manager has a series for each metric of the cluster dashboard" {
    xrdfs "$MAN_URL" stat /no-such-file || true
    run -0 bash -c "curl --silent --fail 'http://localhost:$CMSD_METRICS_PORT/metrics' |
        python3 '$BATS_TEST_DIRNAME/dashboard-series.py' \
            '$BATS_TEST_DIRNAME/../../../src/XrdMetrics/grafana-cluster-dashboard.json'"
    assert_output ''
}
