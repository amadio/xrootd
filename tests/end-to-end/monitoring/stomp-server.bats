#!/usr/bin/env bash

# The STOMP broker of the tests, stomp-server.py, which the tests of the
# STOMP output of xrdmoncollect use. These tests show that the helper does
# what its options say, with a client which is not xrdmoncollect.

load ../setup/server.bash
load collector.bash

setup() {
    require_commands python3
    BODIES=$BATS_TEST_TMPDIR/bodies
    FRAMES=$BATS_TEST_TMPDIR/frames
    CONTROL=$BATS_TEST_TMPDIR/control
}

teardown() {
    stop_servers
}

# broker [option...]: start the broker with the options
broker() {
    start_daemon stomp tcp python3 "$BATS_TEST_DIRNAME/stomp-server.py" @PORT@ \
        "$BODIES" --frames "$FRAMES" --control "$CONTROL" "$@"
}

# send <body> [<login> <passcode>]: send one message to the topic "test"
send() {
    python3 "$BATS_TEST_DIRNAME/stomp-send.py" "$STOMP_PORT" /topic/test "$@"
}

@test "the broker confirms a message with a receipt" {
    broker
    run -0 send '{"n":1}'
    assert_output $'CONNECTED\nRECEIPT'
}

@test "the broker writes the body of a message as one line" {
    broker
    send $'line 1\nline 2'
    run -0 cat "$BODIES"
    assert_output 'line 1\nline 2'
}

@test "the broker writes the destination of a message" {
    broker
    send '{"n":1}'
    run -0 grep -c '"command": "SEND", "headers": {"destination": "/topic/test"' "$FRAMES"
    assert_output 1
}

@test "the broker refuses a wrong passcode" {
    broker --login collector --passcode secret
    run -0 send '{"n":1}' collector wrong
    assert_output 'ERROR'
}

@test "the broker accepts the right login and passcode" {
    broker --login collector --passcode secret
    run -0 send '{"n":1}' collector secret
    assert_output $'CONNECTED\nRECEIPT'
}

@test "the broker sends an ERROR frame when the control file says error" {
    broker
    echo error > "$CONTROL"
    run -0 send '{"n":1}'
    assert_output $'CONNECTED\nERROR'
}

@test "a message which the broker refuses is not in the file of the bodies" {
    broker
    echo error > "$CONTROL"
    send '{"n":1}'
    run -0 cat "$BODIES"
    assert_output ''
}

@test "the broker closes the connection when the control file says drop" {
    broker
    echo drop > "$CONTROL"
    run -0 send '{"n":1}'
    assert_output $'CONNECTED\nCLOSED'
}

@test "the broker closes a connection after the number of messages of --drop-after" {
    broker --drop-after 0
    run -0 send '{"n":1}'
    assert_output $'CONNECTED\nCLOSED'
}
