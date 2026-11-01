#!/usr/bin/env bash

# The record formats of other tools (--format and the key "format"): the
# per-file records of the OSG collector, their WLCG form, and third-party
# copies with the field names of FTS. A destination with a format gets the
# record of each document which the format has, and nothing for the other
# documents. A format with an unknown name stops the collector at the start.
#
# The records come from send-records.py, as one server sends them.

load ../setup/server.bash
load collector.bash

# shellcheck disable=SC2034 # BATS reads it
BATS_TEST_TIMEOUT=60

setup() {
    require_commands python3
    cd "$BATS_TEST_TMPDIR"
    export SOURCE_PORT DOCUMENTS="$BATS_TEST_TMPDIR/records"
    SOURCE_PORT=$(free_port)
    : > "$DOCUMENTS"
}

teardown() {
    stop_servers
}

# collect <option>...: start the collector, with the records in $DOCUMENTS
collect() {
    start_daemon collector udp xrdmoncollect -c /dev/null -p @PORT@ \
        -o "$DOCUMENTS" --no-resolve --state-file= --sessions \
        --flush-secs 1 --flush-count 1 "$@"
}

# one_file: a session with one read of a file, then its end
one_file() {
    send_records $'user:7:xroot/alice.1:2@wn.example.org\n&p=gsi&n=/DC=org/CN=Alice&h=wn.example.org&o=cms&r=&g=&m=&I=4'
    send_records 'open:100:7:/store/data/file.root' 'close:100:4096' 'disc:7'
}

@test "the osg format gives one record for each file close" {
    collect --format osg
    one_file
    wait_for 10 grep -q '"HasFileCloseMsg":1' "$DOCUMENTS"
    run -0 matching '"filename":"/store/data/file.root"' '"read":4096' \
        '"user":"alice"' '"user_dn":"/DC=org/CN=Alice"' '"vo":"cms"' \
        '"logical_dirname":"/store/data"' '"protocol":"xroot"'
    # The session document of the disconnect has no OSG record. A file after
    # it shows that the collector handled the disconnect.
    send_records 'open:101:0:/store/data/other.root' 'close:101:10'
    wait_for 10 grep -q '"filename":"/store/data/other.root"' "$DOCUMENTS"
    run -0 grep -c . "$DOCUMENTS"
    assert_output 2
    refute grep -q '"resource"' "$DOCUMENTS"
}

@test "the wlcg format gives the WLCG form of the record" {
    collect --format wlcg --wlcg-producer atlas
    one_file
    wait_for 10 grep -q '"fallback":true' "$DOCUMENTS"
    run -0 matching '"file_lfn":"/store/data/file.root"' '"operation":"read"' \
        '"read_bytes":4096' '"user":"Alice"' '"producer":"atlas"' \
        '"type":"aaa-ng"' '"unique_id":"[0-9a-f-]{36}"'
}

@test "the fts-tpc format gives a record for each third-party copy" {
    collect --format fts-tpc --gstream
    one_file
    send_records 'tpc:0:https://remote.example.org:8443/f,https://srv.example.org:1094/f' \
        'tpc:403:root://a.example.org:1094//f,root://b.example.org//f'
    wait_for 10 grep -q '"t_final_transfer_state":"Error"' "$DOCUMENTS"
    run -0 matching '"t_final_transfer_state":"Ok"' '"t_channel":"remote.example.org__srv.example.org"' \
        '"tr_bt_transfered":1048576' '"transfer_time":10000' '"protocol":"https"'
    run -0 matching '"t_error_code":403' '"t_final_transfer_state_flag":0'
    refute matching 'tr_bt_transfered' '"t_error_code":403'
    # a file close is not a copy
    run -0 grep -c . "$DOCUMENTS"
    assert_output 2
}

@test "the key format of the file selects the format of the file output" {
    printf '%s\n' '[xrdmoncollect]' 'format = osg' > collector.cfg
    start_daemon collector udp xrdmoncollect -c collector.cfg -p @PORT@ \
        -o "$DOCUMENTS" --no-resolve --state-file= --flush-secs 1 --flush-count 1
    one_file
    wait_for 10 grep -q '"HasFileCloseMsg":1' "$DOCUMENTS"
}

@test "the option format replaces the format of the file" {
    printf '%s\n' '[xrdmoncollect]' 'format = osg' > collector.cfg
    start_daemon collector udp xrdmoncollect -c collector.cfg -p @PORT@ \
        -o "$DOCUMENTS" --no-resolve --state-file= --flush-secs 1 --flush-count 1 \
        --format otel
    one_file
    wait_for 10 grep -q '"eventName":"xrootd.read"' "$DOCUMENTS"
    refute grep -q 'HasFileCloseMsg' "$DOCUMENTS"
}

@test "an unknown format of the option is an error which names the format" {
    run xrdmoncollect -c /dev/null -p "$(free_port)" --format osg-legacy
    assert_failure
    assert_output --partial "unknown format 'osg-legacy'"
}

@test "an unknown format of the file is an error which names the key" {
    printf '%s\n' '[xrdmoncollect]' 'forward-format = json' > collector.cfg
    run xrdmoncollect -c collector.cfg -p "$(free_port)"
    assert_failure
    assert_output --partial "'forward-format'"
    assert_output --partial "unknown format 'json'"
}

@test "an unknown format of a destination is an error which names the destination" {
    printf '%s\n' '[xrdmoncollect]' '[opensearch "wlcg"]' \
        "url = http://127.0.0.1:$NO_SERVER_PORT" 'format = WLCG' > collector.cfg
    run xrdmoncollect -c collector.cfg -p "$(free_port)"
    assert_failure
    assert_output --partial '[opensearch "wlcg"]'
    assert_output --partial "unknown format 'WLCG'"
}
