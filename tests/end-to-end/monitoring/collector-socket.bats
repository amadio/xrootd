#!/usr/bin/env bash

# The socket activation of xrdmoncollect. With a socket unit, systemd holds
# the UDP socket and gives it to the collector at each start. The datagrams
# which arrive while the collector restarts wait in the buffer of the socket,
# and the collector reads them after its start, so a restart loses no record.
#
# The program hold-socket.py holds the socket in the tests, with the same
# protocol (LISTEN_FDS), thus the tests need no systemd. They run only for a
# build with libsystemd.

load ../setup/server.bash
load collector.bash

# shellcheck disable=SC2034 # BATS reads it
BATS_TEST_TIMEOUT=60

setup() {
    require_commands python3
    cd "$BATS_TEST_TMPDIR"
    DIR="$BATS_TEST_TMPDIR/collector"
    DOCUMENTS="$BATS_TEST_TMPDIR/documents"
    mkdir -p "$DIR"

    python3 "$BATS_TEST_DIRNAME/hold-socket.py" "$DIR/daemon.pid" \
        xrdmoncollect -c /dev/null -p @PORT@ -o "$DOCUMENTS" \
        --flush-secs 1 --flush-count 1
    wait_for 10 test -s "$DIR/daemon.pid"

    # shellcheck disable=SC2034 # send_records reads it
    COLLECTOR_PORT=$(<"$DIR/port")
    # shellcheck disable=SC2034 # send_records reads it
    SOURCE_PORT=$(free_port)
}

teardown() {
    stop_servers
}

# collector_start: start the collector, and wait until it has the socket of
# the holder, for the <count>th time
collector_start() {
    kill -USR1 "$(<"$DIR/daemon.pid")"
    wait_for 10 eval "[[ \$(grep -c 'using systemd-provided UDP socket' '$DIR/daemon.log') == $1 ]]"
}

# collector_stop: stop the collector, and print its exit status
collector_stop() {
    rm -f "$DIR/status"
    kill -USR2 "$(<"$DIR/daemon.pid")"
    wait_for 20 test -s "$DIR/status"
    cat "$DIR/status"
}

@test "the collector takes the socket which the service manager holds" {
    run -0 collector_start 1
}

@test "the collector stops without an error when it has the socket of the service manager" {
    collector_start 1
    run -0 collector_stop
    assert_output 0
}

@test "records which arrive while the collector is stopped give a document after its start" {
    collector_start 1
    collector_stop

    send_records 'user:7:xroot/alice.123:4@wn.example.org' \
        'open:100:7:/store/data/file.root' 'close:100:10485760'

    collector_start 2
    wait_for 15 matching '"file.path":"/store/data/file.root"'
    run -0 matching '"file.path":"/store/data/file.root"'
    assert_output --partial '"user.name":"alice"'
    assert_output --partial '"xrootd.open_seen":true'
    assert_output --partial '"xrootd.read_bytes":10485760'
}
