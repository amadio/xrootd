#!/usr/bin/env bash

# The housekeeping of xrdmoncollect runs on the clock, not when a packet
# arrives. A collector whose servers send nothing more must still drop their
# state: this is the case in which the state of a server is most likely
# dead, and no packet comes to wake the collector.
#
# The sweep runs one time each minute, thus the test takes more than a
# minute. It has its own file, so that CTest runs it in parallel with the
# other slow test, collector-user-ttl.bats.

load ../setup/server.bash
load collector.bash

# shellcheck disable=SC2034 # BATS reads it
BATS_TEST_TIMEOUT=200

setup() {
    require_commands curl python3
    cd "$BATS_TEST_TMPDIR"
    METRICS_PORT=$(free_port)
    # shellcheck disable=SC2034 # send_records reads it
    SOURCE_PORT=$(free_port)

    # --server-ttl 2: the state of a server is dead 2 s after its last packet
    start_daemon collector udp xrdmoncollect -c /dev/null -p @PORT@ \
        -o "$BATS_TEST_TMPDIR/documents" --server-ttl 2 \
        --metrics-port "$METRICS_PORT" --flush-secs 1 --flush-count 1
}

teardown() {
    stop_servers
}

@test "a server which sends nothing more is dropped after the server TTL" {
    send_records 'user:7:xroot/alice.1:2@wn.example.org'
    wait_for 10 metric_is 'xrootd_collector_state_entries{kind="users"}' 1

    # two turns of the sweep, with no packet in this time
    run -0 wait_for 150 metric_is xrootd_collector_reaped_servers_total 1
}
