#!/usr/bin/env bash

# The keys of an [otlp "<name>"] destination for a central service such as
# CERN MONIT: basic authentication (user, pass), fixed attributes on each
# record (attributes), no spans for a destination which takes only logs
# (spans = false), and the CAs of the endpoint (ca-file, ca-dir, and by
# default the CA directory of the grid, X509_CERT_DIR). The receiver is otlp_mock.py, and the records come from
# send-records.py, as one server sends them.

load ../setup/server.bash
load collector.bash

# shellcheck disable=SC2034 # BATS reads it
BATS_TEST_TIMEOUT=60

setup() {
    require_commands python3
    cd "$BATS_TEST_TMPDIR"
    export SOURCE_PORT
    SOURCE_PORT=$(free_port)
}

teardown() {
    stop_servers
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

@test "a destination with user and pass sends basic authentication" {
    start_mock mock
    printf 'secret\n' > tenant.pass
    config '[otlp "monit"]' "url = http://127.0.0.1:$MOCK_PORT" \
        'user = tenant' "pass = @$BATS_TEST_TMPDIR/tenant.pass"
    collect
    one_file
    wait_for 20 grep -q '^authz /v1/logs ' "$MOCK_OUT"
    # base64 of "tenant:secret"; the newline of the file is not in the secret
    run -0 grep '^authz /v1/logs ' "$MOCK_OUT"
    assert_output --partial 'Basic dGVuYW50OnNlY3JldA=='
}

@test "a user without a pass stops the collector" {
    config '[otlp "monit"]' 'url = http://127.0.0.1:1' 'user = tenant'
    run xrdmoncollect -c collector.cfg -p "$(free_port)"
    assert_failure 2
    assert_output --partial "needs both 'user' and 'pass'"
}

@test "the attributes of a destination are on each of its records only" {
    start_mock monit
    start_mock local
    config '[otlp "monit"]' "url = http://127.0.0.1:$MONIT_PORT" \
        'attributes = monit_type=xrootd, tier=t0' \
        '[otlp "local"]' "url = http://127.0.0.1:$LOCAL_PORT"
    collect
    one_file
    wait_for 20 grep -q '"xrootd.read"' "$MONIT_OUT"
    wait_for 20 grep -q '"xrootd.read"' "$LOCAL_OUT"
    run -0 grep '^/v1/logs ' "$MONIT_OUT"
    assert_output --partial '{"key":"monit_type","value":{"stringValue":"xrootd"}}'
    assert_output --partial '{"key":"tier","value":{"stringValue":"t0"}}'
    run -1 grep -q 'monit_type' "$LOCAL_OUT"
}

@test "an attribute without a value stops the collector" {
    config '[otlp "monit"]' 'url = http://127.0.0.1:1' 'attributes = monit_type'
    run xrdmoncollect -c collector.cfg -p "$(free_port)"
    assert_failure 2
    assert_output --partial "'monit_type' is not <name>=<value>"
}

@test "a destination with spans = false gets the logs and no spans" {
    start_mock monit
    start_mock local
    config 'spans = true' \
        '[otlp "monit"]' "url = http://127.0.0.1:$MONIT_PORT" 'spans = false' \
        '[otlp "local"]' "url = http://127.0.0.1:$LOCAL_PORT"
    collect
    one_file
    wait_for 20 grep -q '^/v1/traces ' "$LOCAL_OUT"
    wait_for 20 grep -q '^/v1/logs ' "$MONIT_OUT"
    run -1 grep -q '^/v1/traces ' "$MONIT_OUT"
}

# make_ca: a certificate for 127.0.0.1 in cert.pem, its key in key.pem, and the
# certificate also in the directory cadir under its hash, as a CA directory
# has it. The certificate signs itself, thus it is its own CA.
make_ca() {
    require_commands openssl
    openssl req -x509 -newkey rsa:2048 -nodes -keyout key.pem -out cert.pem \
        -days 1 -subj /CN=127.0.0.1 -addext subjectAltName=IP:127.0.0.1 \
        2> /dev/null || skip "openssl cannot make a certificate with -addext"
    mkdir cadir
    cp cert.pem "cadir/$(openssl x509 -hash -noout -in cert.pem).0"
}

@test "a destination with ca-file trusts the CA of its endpoint" {
    make_ca
    start_mock monit tls cert.pem key.pem
    config '[otlp "monit"]' "url = https://127.0.0.1:$MONIT_PORT" \
        "ca-file = $BATS_TEST_TMPDIR/cert.pem"
    collect
    one_file
    wait_for 20 grep -q '"xrootd.read"' "$MONIT_OUT"
}

@test "a destination with ca-dir trusts the CAs of the directory" {
    make_ca
    start_mock monit tls cert.pem key.pem
    start_mock os tls cert.pem key.pem
    config '[otlp "monit"]' "url = https://127.0.0.1:$MONIT_PORT" \
        "ca-dir = $BATS_TEST_TMPDIR/cadir" \
        '[opensearch "own"]' "url = https://127.0.0.1:$OS_PORT" \
        "ca-dir = $BATS_TEST_TMPDIR/cadir"
    collect
    one_file
    wait_for 20 grep -q '"xrootd.read"' "$MONIT_OUT"
    wait_for 20 grep -q '^/_bulk ' "$OS_OUT"
}

@test "a destination trusts the CAs of X509_CERT_DIR without a CA key" {
    make_ca
    start_mock monit tls cert.pem key.pem
    config '[otlp "monit"]' "url = https://127.0.0.1:$MONIT_PORT"
    X509_CERT_DIR="$BATS_TEST_TMPDIR/cadir" collect
    one_file
    wait_for 20 grep -q '"xrootd.read"' "$MONIT_OUT"
}

@test "a destination without the CA of its endpoint sends nothing" {
    make_ca
    start_mock monit tls cert.pem key.pem
    mkdir nocas
    config '[otlp "monit"]' "url = https://127.0.0.1:$MONIT_PORT"
    X509_CERT_DIR="$BATS_TEST_TMPDIR/nocas" collect
    one_file
    wait_for 20 grep -q 'OTLP\[monit\] logs post failed' "$COLLECTOR_LOG"
    run -1 grep -q '"xrootd.read"' "$MONIT_OUT"
}

# A body goes to the destinations when one of them has nothing to send, thus
# a fast destination gets the records soon. A slow destination must not get a
# body each time the fast one is free: its queue fills and drops its oldest
# bodies. The decoder gives the documents of a server about once a second.
@test "a slow destination gets large bodies, not the small bodies of a fast one" {
    start_mock fast
    start_mock slow delay 2
    export METRICS_PORT
    METRICS_PORT=$(free_port)
    config "metrics-port = $METRICS_PORT" \
        '[otlp "fast"]' "url = http://127.0.0.1:$FAST_PORT" \
        '[otlp "slow"]' "url = http://127.0.0.1:$SLOW_PORT" 'attributes = monit_type=xrootd'
    collect
    send_records 'files:5000:500'
    wait_for 30 grep -q 'file-4999.root' "$FAST_OUT"
    wait_for 30 grep -q 'file-4999.root' "$SLOW_OUT"
    run -0 metric 'xrootd_collector_otlp_overflow_total{destination="slow"}'
    assert_output 0
}
