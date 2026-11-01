#!/usr/bin/env bash

# The STOMP destinations of xrdmoncollect ([stomp "<name>"] sections): the
# collector sends each record of the format of a destination as one message to
# a broker, and waits for its receipt. The format "shoveler" sends each
# datagram in the message of the OSG shoveler, also in shoveler mode
# ("shovel = stomp"). The broker is stomp-server.py, and the records come from
# send-records.py, as one server sends them.

load ../setup/server.bash
load collector.bash

# shellcheck disable=SC2034 # BATS reads it
BATS_TEST_TIMEOUT=90

setup() {
    require_commands python3
    cd "$BATS_TEST_TMPDIR"
    export SOURCE_PORT BODIES="$BATS_TEST_TMPDIR/bodies" FRAMES="$BATS_TEST_TMPDIR/frames"
    SOURCE_PORT=$(free_port)
    : > "$BODIES"
    : > "$FRAMES"
}

teardown() {
    stop_servers
}

# broker [option...]: start the broker
broker() {
    start_daemon stomp tcp python3 "$BATS_TEST_DIRNAME/stomp-server.py" @PORT@ \
        "$BODIES" --frames "$FRAMES" "$@"
}

# config <line>...: the configuration file of the collector, with the lines
# after the [xrdmoncollect] section
config() {
    printf '%s\n' '[xrdmoncollect]' 'flush-secs = 1' 'flush-count = 1' \
        'state-file =' 'no-resolve = true' "$@" > collector.cfg
}

# collect [option...]: start the collector with collector.cfg
collect() {
    start_daemon collector udp xrdmoncollect -c collector.cfg -p @PORT@ "$@"
}

# one_file: a session with one read of a file, then its end
one_file() {
    send_records $'user:7:xroot/alice.1:2@wn.example.org\n&p=gsi&n=/DC=org/CN=Alice&h=wn.example.org&o=cms&r=&g=&m=&I=4'
    send_records 'open:100:7:/store/data/file.root' 'close:100:4096' 'disc:7'
}

# decoded <n>: the stream code of the datagram of the message number n of
# the broker (from 1), which the message has in base64
decoded() {
    python3 -c '
import base64, json, sys
line = open(sys.argv[1]).read().splitlines()[int(sys.argv[2]) - 1]
m = json.loads(line)
print(m["remote"].rsplit(":", 1)[0], chr(base64.b64decode(m["data"])[0]))' "$BODIES" "$1"
}

@test "a record of the osg format is one message to the destination" {
    broker
    config '[stomp "osg"]' "url = stomp://127.0.0.1:$STOMP_PORT" \
        'destination = /topic/xrootd.osg' 'format = osg'
    collect
    one_file
    wait_for 20 grep -q '"filename":"/store/data/file.root"' "$BODIES"
    run -0 grep -c . "$BODIES"
    assert_output 1
    run -0 grep '"command": *"SEND"' "$FRAMES"
    assert_output --partial '"destination": "/topic/xrootd.osg"'
    assert_output --partial '"content-type": "application/json"'
    assert_output --partial '"receipt"'
}

@test "the otel format sends each document as a message" {
    broker
    config '[stomp "all"]' "url = stomp://127.0.0.1:$STOMP_PORT" 'destination = docs'
    collect
    one_file
    wait_for 20 grep -q '"file.path":"/store/data/file.root"' "$BODIES"
    run -0 grep '"command": *"SEND"' "$FRAMES"
    assert_output --partial '"destination": "/topic/docs"'
}

@test "the shoveler format sends each datagram as the OSG shoveler does" {
    broker
    config '[stomp "osg-bus"]' "url = stomp://127.0.0.1:$STOMP_PORT" \
        'destination = /topic/xrootd.shoveler' 'format = shoveler'
    collect
    one_file
    wait_for 20 test "$(grep -c . "$BODIES")" -ge 2
    run -0 grep -c '"version":"xrdmoncollect-' "$BODIES"
    run -0 decoded 1
    assert_output '127.0.0.1 u'
    run -0 decoded 2
    assert_output '127.0.0.1 f'
}

@test "a shoveler with 'shovel = stomp' sends the datagrams only to the broker" {
    broker
    config 'shovel = stomp' '[stomp "osg-bus"]' "url = stomp://127.0.0.1:$STOMP_PORT" \
        'destination = /topic/xrootd.shoveler' 'format = shoveler'
    collect
    one_file
    wait_for 20 test "$(grep -c . "$BODIES")" -ge 2
    run -0 decoded 2
    assert_output '127.0.0.1 f'
}

@test "a shoveler refuses a STOMP destination of another format" {
    config 'shovel = stomp' '[stomp "osg"]' 'url = stomp://127.0.0.1:1' \
        'destination = x' 'format = osg'
    run xrdmoncollect -c collector.cfg -p "$(free_port)"
    assert_failure 2
    assert_output --partial "a shoveler sends only 'format = shoveler'"
}

@test "an unknown key of a stomp section stops the collector" {
    config '[stomp "x"]' 'url = stomp://127.0.0.1:1' 'destination = x' 'topic = y'
    run xrdmoncollect -c collector.cfg -p "$(free_port)"
    assert_failure 2
    assert_output --partial "unknown key 'topic'"
}

@test "the records wait in the cache while the broker is down" {
    broker
    config "cache-dir = $BATS_TEST_TMPDIR/cache" '[stomp "osg"]' \
        "url = stomp://127.0.0.1:$STOMP_PORT" 'destination = osg' 'format = osg'
    collect
    stop_pid "$(<"$BATS_TEST_TMPDIR/stomp/daemon.pid")"
    rm -f "$BATS_TEST_TMPDIR/stomp/daemon.pid"
    one_file
    wait_for 30 compgen -G "$BATS_TEST_TMPDIR/cache/stomp-osg/*.ndjson"
    run -1 grep -q '"filename":"/store/data/file.root"' "$BODIES"

    # the broker starts again on the same port, and the collector sends the
    # cache without a new record
    run_daemon stomp tcp "$STOMP_PORT" python3 \
        "$BATS_TEST_DIRNAME/stomp-server.py" @PORT@ "$BODIES" --frames "$FRAMES"
    wait_for 30 grep -q '"filename":"/store/data/file.root"' "$BODIES"
}
