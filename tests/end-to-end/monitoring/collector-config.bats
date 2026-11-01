#!/usr/bin/env bash

# The configuration file of xrdmoncollect: the values that it reads, the
# command-line options that replace them, and the errors that it reports for
# a file, a filter rule or a destination which is not valid. A configuration
# which is not valid must stop the collector at once: a rule or a destination
# that silently does not load gives a collector that looks correct.
#
# Each test gives -c, thus the collector does not read the file
# /etc/xrootd/xrdmoncollect.cfg of the host.

load ../setup/server.bash
load collector.bash

# A collector which accepts a configuration that the test expects it to
# refuse runs until this limit
# shellcheck disable=SC2034 # BATS reads it
BATS_TEST_TIMEOUT=60

CFG=collector.cfg

setup() {
    cd "$BATS_TEST_TMPDIR"
    PORT=$(free_port)
    METRICS_PORT=$(free_port)
}

teardown() {
    stop_servers
}

# config <line>...: write the configuration file, with the port of the test
config() {
    printf '%s\n' '[xrdmoncollect]' "port = $PORT" "$@" > "$CFG"
}

# start: start the collector with the configuration file alone
start() {
    run_daemon collector udp "$PORT" xrdmoncollect -c "$CFG"
}

metrics() {
    curl --silent --fail "http://127.0.0.1:$METRICS_PORT/metrics"
}

collector_log() {
    cat "$BATS_TEST_TMPDIR/collector/daemon.log"
}

@test "a port of the file which is out of range is an error" {
    printf '%s\n' '[xrdmoncollect]' 'port = 70000' > "$CFG"
    run xrdmoncollect -c "$CFG"
    assert_failure
    assert_output --partial 'valid -p'
}

@test "the option -p replaces the port of the file" {
    printf '%s\n' '[xrdmoncollect]' 'port = 70000' > "$CFG"
    run -0 run_daemon collector udp "$PORT" xrdmoncollect -c "$CFG" -p "$PORT"
}

@test "the collector listens on the port of the file" {
    config
    run -0 start
}

@test "a section header without its bracket is a parse error" {
    printf '%s\n' '[xrdmoncollect' "port = $PORT" > "$CFG"
    run xrdmoncollect -c "$CFG"
    assert_failure
    assert_output --partial 'parse error'
}

@test "a file of -c which does not exist is an error" {
    run xrdmoncollect -c does-not-exist.cfg
    assert_failure
    assert_output --partial 'cannot open'
}

@test "the site of the file is a label of each metric" {
    require_commands curl
    config "metrics-port = $METRICS_PORT" 'site = EXAMPLE-SITE'
    start
    run -0 metrics
    assert_output --partial 'xrootd_collector_evicted_entries_total{site="EXAMPLE-SITE"}'
    assert_output --partial $'\nprocess_resident_memory_bytes{site="EXAMPLE-SITE"}'
}

# The collector uses the library of the server, which has a scheduler object.
# The collector does not run it, so its metrics must not be in the output.
@test "the collector has no metrics of the scheduler of the server" {
    require_commands curl
    config "metrics-port = $METRICS_PORT"
    start
    run -0 metrics
    refute_output --partial 'xrootd_sched_'
}

# The collector reports its own process with the metrics which the server
# has, so that one dashboard shows the memory and the restarts of both. The
# names are the standard ones for a process, without the "xrootd_" prefix.
@test "the collector reports the metrics of its process" {
    require_commands curl
    config "metrics-port = $METRICS_PORT"
    start
    run -0 metrics
    assert_output --regexp $'\nprocess_cpu_seconds_total(\\{[^}]*\\})? [0-9]'
    assert_output --regexp $'\nprocess_cpu_user_seconds_total(\\{[^}]*\\})? [0-9]'
    refute_output --regexp $'\nprocess_cpu[a-z_]*\\{[^}]*mode='
    assert_output --regexp $'\nprocess_open_fds(\\{[^}]*\\})? [1-9]'
    assert_output --regexp $'\nprocess_start_time_seconds(\\{[^}]*\\})? 1[0-9]{9}'
    refute_output --partial 'xrootd_process_'
}

@test "the collector writes its pid to the file of --pid-file" {
    config
    start
    run -0 pgrep -f -- "--pid-file $BATS_TEST_TMPDIR/collector/daemon.pid"
    assert_output "$(<"$BATS_TEST_TMPDIR/collector/daemon.pid")"
}

@test "the collector removes its pid file at the exit" {
    config
    start
    stop_pid "$(<"$BATS_TEST_TMPDIR/collector/daemon.pid")"
    run -1 test -e "$BATS_TEST_TMPDIR/collector/daemon.pid"
}

@test "a pid file which the collector cannot write is an error" {
    config
    run -2 xrdmoncollect -c "$CFG" --pid-file "$BATS_TEST_TMPDIR/none/daemon.pid"
    assert_output --partial 'cannot write the pid file'
}

@test "the time to keep the series of a client program is an option" {
    config
    run -0 run_daemon collector udp "$PORT" xrdmoncollect -c "$CFG" --app-ttl 600
}

@test "a filter rule with an unknown key is an error which names the key" {
    config '[filter "x"]' 'usr = alice'
    run xrdmoncollect -c "$CFG"
    assert_failure
    assert_output --partial 'usr'
}

@test "a filter rule with a pattern which does not compile is an error" {
    config '[filter "x"]' 'user = ~(['
    run xrdmoncollect -c "$CFG"
    assert_failure
}

@test "a filter rule without a name is an error" {
    config '[filter]' 'user = alice'
    run xrdmoncollect -c "$CFG"
    assert_failure
}

@test "a filter rule with an unknown action is an error" {
    config '[filter "x"]' 'user = a' 'action = nope'
    run xrdmoncollect -c "$CFG"
    assert_failure
}

@test "a filter rule without a condition is an error" {
    config '[filter "x"]' 'action = drop'
    run xrdmoncollect -c "$CFG"
    assert_failure
}

@test "two filter rules whose names differ only in case are an error" {
    config '[filter "x"]' 'user = a' '[filter "X"]' 'user = b'
    run xrdmoncollect -c "$CFG"
    assert_failure
}

@test "an indented key of a filter rule is an error which names column 1" {
    config '[filter "x"]' '  user = daemon' '  authprot = sss'
    run xrdmoncollect -c "$CFG"
    assert_failure
    assert_output --partial 'column 1'
}

@test "a file without filter rules reports no rules at the start" {
    config
    start
    run -0 collector_log
    refute_output --partial 'filter rule'
}

@test "the collector reports the number of filter rules at the start" {
    config '[filter "eos-internal"]' 'user     = daemon, root, ~^[0-9]+$' \
        'authprot = sss' 'action   = tag' 'label    = internal' \
        '[filter "eos-proc"]' 'path   = /eos/*/proc/*' 'action = drop'
    start
    run -0 collector_log
    assert_output --partial '2 filter rule(s) loaded (1 tag, 1 drop, 0 keep)'
}

@test "a destination without a name is an error" {
    config '[otlp]' 'url = http://x:4318'
    run xrdmoncollect -c "$CFG"
    assert_failure
}

@test "a destination without a url is an error which names the url" {
    config '[otlp "a"]' 'token = t'
    run xrdmoncollect -c "$CFG"
    assert_failure
    assert_output --partial 'url'
}

@test "a destination with an unknown key is an error which names the key" {
    config '[otlp "a"]' 'url = http://x:4318' 'url2 = y'
    run xrdmoncollect -c "$CFG"
    assert_failure
    assert_output --partial 'url2'
}

@test "a destination name with a path separator is an error" {
    config '[otlp "../esc"]' 'url = http://x:4318'
    run xrdmoncollect -c "$CFG"
    assert_failure
}

@test "two destinations whose names differ only in case are an error" {
    config '[otlp "a"]' 'url = http://x:4318' '[otlp "A"]' 'url = http://y:4318'
    run xrdmoncollect -c "$CFG"
    assert_failure
}

@test "a destination named default collides with the option otlp-url" {
    config 'otlp-url = http://x:4318' '[otlp "default"]' 'url = http://y:4318'
    run xrdmoncollect -c "$CFG"
    assert_failure
    assert_output --partial 'collides'
}

@test "a destination with two urls is an error which names column 1" {
    config '[otlp "a"]' 'url = http://x:4318' 'url = http://y:4318'
    run xrdmoncollect -c "$CFG"
    assert_failure
    assert_output --partial 'column 1'
}

# The four destinations of the next tests. Nothing listens on their ports:
# the tests check the series and the directories of each destination, which
# exist before the first delivery.
destinations() {
    config "metrics-port = $METRICS_PORT" 'site = EXAMPLE-SITE' 'state-file =' \
        "cache-dir = $BATS_TEST_TMPDIR/cache" \
        "otlp-url = http://127.0.0.1:$NO_SERVER_PORT" \
        '[otlp "central"]' "url = http://127.0.0.1:$NO_SERVER_PORT" \
        '[opensearch "site"]' "url = http://127.0.0.1:$NO_SERVER_PORT" \
        'index = site-transfers' \
        '[opensearch "wlcg"]' "url = http://127.0.0.1:$NO_SERVER_PORT" \
        'index = wlcg-transfers' 'datastream = true'
    start
}

@test "each OTLP destination has its own series" {
    require_commands curl
    destinations
    run -0 metrics
    assert_output --partial 'xrootd_collector_otlp_failures_total{site="EXAMPLE-SITE",destination="default"}'
    assert_output --partial 'xrootd_collector_otlp_failures_total{site="EXAMPLE-SITE",destination="central"}'
}

@test "each OpenSearch destination has its own series" {
    require_commands curl
    destinations
    run -0 metrics
    assert_output --partial 'xrootd_collector_post_failures_total{site="EXAMPLE-SITE",destination="site"}'
    assert_output --partial 'xrootd_collector_post_failures_total{site="EXAMPLE-SITE",destination="wlcg"}'
}

@test "the series of all destinations are in one metric family" {
    require_commands curl
    destinations
    run -0 bash -c "curl --silent --fail http://127.0.0.1:$METRICS_PORT/metrics |
        grep -c '^# HELP xrootd_collector_post_failures_total '"
    assert_output 1
}

@test "each destination has its own cache directory" {
    destinations
    run -0 ls cache
    assert_output - <<'DIRS'
os-site
os-wlcg
otlp-central-logs
otlp-central-traces
otlp-logs
otlp-traces
DIRS
}

# A shoveler whose collector cannot be reached keeps the datagrams in its
# spool. It must say so: else an operator sees no error, and the data waits.
@test "a shoveler which cannot reach its collector says so in its log" {
    require_commands python3
    export SOURCE_PORT
    SOURCE_PORT=$(free_port)
    start_daemon collector udp xrdmoncollect -c /dev/null -p @PORT@ \
        --shovel "127.0.0.1:$NO_SERVER_PORT" --cache-dir "$BATS_TEST_TMPDIR/cache" \
        --flush-secs 1 --flush-count 1
    send_records 'user:7:xroot/alice.1:2@wn.example.org'
    run -0 wait_for 20 grep -q "cannot reach the collector 127.0.0.1:$NO_SERVER_PORT" "$COLLECTOR_LOG"
    assert_output ''
    run -0 grep -c "cannot reach the collector" "$COLLECTOR_LOG"
    assert_output 1
}
