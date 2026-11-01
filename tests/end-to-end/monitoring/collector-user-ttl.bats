#!/usr/bin/env bash

# xrdmoncollect drops the state of a session a short time after its
# disconnect (--user-ttl). Without this, only the memory limit or the server
# TTL, a day later, removes the sessions which ended.
#
# The sweep runs one time each minute, thus each test takes more than a
# minute. The tests share one collector and one session, which ends in
# setup_file(), so that the file waits for the sweep only one time.

load ../setup/server.bash
load collector.bash

# shellcheck disable=SC2034 # BATS reads it
BATS_TEST_TIMEOUT=200

# The labels of the test server in the metrics. The collector listens on both
# IP stacks, and gives the IPv4 address of the sender in the IPv4 form.
SERVER='cluster="unknown",server="127.0.0.1"'

setup_file() {
    require_commands curl python3
    export METRICS_PORT SOURCE_PORT
    METRICS_PORT=$(free_port)
    SOURCE_PORT=$(free_port)

    # --user-ttl 2: a session is dead 2 s after its disconnect. The idle TTL
    # and the server TTL are off, thus only the disconnect can end a session.
    # --no-resolve keeps the address of the sender as the name of the server.
    start_daemon collector udp xrdmoncollect -c /dev/null -p @PORT@ \
        -o "$BATS_FILE_TMPDIR/documents" --user-ttl 2 --user-idle-ttl 0 \
        --server-ttl 0 --sessions --no-resolve --metrics-port "$METRICS_PORT" \
        --flush-secs 1 --flush-count 1

    # The session must be in the state before its disconnect, or the tests
    # show nothing about what removed it.
    send_records 'user:7:xroot/alice.1:2@wn.example.org'
    wait_for 10 metric_is 'xrootd_collector_state_entries{kind="users"}' 1
    send_records 'disc:7'

    # two turns of the sweep, with no packet in this time
    wait_for 150 metric_is 'xrootd_collector_state_entries{kind="users"}' 0
}

teardown_file() {
    stop_servers
}

@test "a session which disconnected is counted as expired for this reason" {
    run -0 metric "xrootd_collector_expired_users_total{$SERVER,reason=\"disconnected\"}"
    assert_output 1
}

@test "a session which disconnected is no more a live session" {
    run -0 metric "xrootd_collector_sessions_open{$SERVER}"
    assert_output 0
}
