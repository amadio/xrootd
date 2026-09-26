#!/usr/bin/env bash

# The space metrics of the storage system (subsystem "oss"): the file system
# of each exported path, and each space name of oss.space. The server of this
# file exports "/" and has the space name "data" with one partition, with
# usage tracking and a quota of 64 GiB. The server reads the values in a
# thread, the first time when it starts.

load ../setup/server.bash

setup() {
    require_commands curl python3
    require_plugin libXrdHttpMetricsExporter
    mkdir "$BATS_TEST_TMPDIR/partition" "$BATS_TEST_TMPDIR/usage"
    start_server http.cfg metrics.cfg metrics-space.cfg
}

teardown() {
    stop_servers
}

metrics() {
    curl --silent --fail "$SERVER_HTTP/metrics"
}

# series <name> <label>: print the value of the series of the metric which has
# the label, for example: series xrootd_oss_path_size_bytes 'path="/"'
series() {
    metrics | sed -n -E "s,^$1\\{[^}]*$2[^}]*\\} ,,p"
}

# fs <directory> <expression>: print a value of the file system of the
# directory; the expression uses the fields of statvfs as s.f_...
fs() {
    python3 -c "import os, sys; s = os.statvfs(sys.argv[1]); print($2)" "$1"
}

@test "the size of an exported path is the size of its file system" {
    run -0 series xrootd_oss_path_size_bytes 'path="/"'
    assert_output "$(fs "$SERVER_DATA" 's.f_blocks * s.f_frsize')"
}

# The file system of the test directory is in use by other programs, so its
# free space and, on some file systems, its number of inodes change with
# time. Thus these tests do not compare a value with a second read of the
# file system: they compare the values of one scrape with each other.

# value <metrics> <name> <label>: the value of the series in the scrape
value() {
    sed -n -E "s,^$2\\{[^}]*$3[^}]*\\} ,,p" <<< "$1"
}

@test "the free space of an exported path is not more than its size" {
    run -0 metrics
    size=$(value "$output" xrootd_oss_path_size_bytes 'path="/"')
    free=$(value "$output" xrootd_oss_path_free_bytes 'path="/"')
    (( size > 0 && free >= 0 && free <= size ))
}

@test "the label of an exported path is the logical path" {
    run -0 metrics
    refute_output --partial "path=\"$SERVER_DATA"
}

@test "the free inodes of an exported path are not more than its inodes" {
    [[ $(fs "$SERVER_DATA" 's.f_files') != 0 ]] || skip "the file system reports no inodes"
    run -0 metrics
    inodes=$(value "$output" xrootd_oss_path_inodes 'path="/"')
    free=$(value "$output" xrootd_oss_path_inodes_free 'path="/"')
    (( inodes > 0 && free >= 0 && free <= inodes ))
}

@test "an exported path which can be written is not read-only" {
    run -0 series xrootd_oss_path_readonly 'path="/"'
    assert_output 0
}

@test "the size of a space name is the size of its partition" {
    run -0 series xrootd_oss_space_size_bytes 'space="data"'
    assert_output "$(fs "$BATS_TEST_TMPDIR/partition" 's.f_blocks * s.f_frsize')"
}

@test "the free space of a space name is not more than its size" {
    run -0 metrics
    size=$(value "$output" xrootd_oss_space_size_bytes 'space="data"')
    free=$(value "$output" xrootd_oss_space_free_bytes 'space="data"')
    (( size > 0 && free >= 0 && free <= size ))
}

@test "a space name with one partition has all its free space in one piece" {
    run -0 metrics
    free=$(sed -n -E 's/^xrootd_oss_space_free_bytes\{[^}]*space="data"[^}]*\} //p' <<< "$output")
    assert_line --regexp "^xrootd_oss_space_free_contiguous_bytes\\{[^}]*space=\"data\"[^}]*\\} $free\$"
}

@test "a space name has the number of its partitions" {
    run -0 series xrootd_oss_space_partitions 'space="data"'
    assert_output 1
}

@test "a space name has the quota of the quota file" {
    run -0 series xrootd_oss_space_quota_bytes 'space="data"'
    assert_output 68719476736
}

@test "a space name without files has no used bytes" {
    run -0 series xrootd_oss_space_used_bytes 'space="data"'
    assert_output 0
}

@test "the time of the last read of the space values is the present time" {
    run -0 bash -c "curl --silent --fail '$SERVER_HTTP/metrics' | awk -v now=\"\$(date +%s)\" '
        /^xrootd_oss_scan_timestamp_seconds/ { ok = (\$NF > now - 120 && \$NF <= now + 1) }
        END { exit !ok }'"
}

@test "the space metrics have the labels of metrics.label" {
    run -0 series xrootd_oss_space_partitions 'site="TEST-SITE"'
    assert_output 1
}
