#!/usr/bin/env bash

# The groups of metrics with standard names (metrics.standard). The group
# "http_server" has the metric http.server.request.duration of the
# OpenTelemetry semantic conventions, with the name and the labels which the
# conventions give for Prometheus. A group which is off has no series.

load ../setup/server.bash

setup() {
    require_commands curl
    require_plugin libXrdHttpMetricsExporter
    start_server http.cfg metrics.cfg metrics-standard.cfg
    echo 'content' > "$SERVER_DATA/file"
}

teardown() {
    stop_servers
}

metrics() {
    curl --silent --fail "$SERVER_HTTP/metrics"
}

# count <labels>: print the count of the requests whose duration series has
# the labels (a part of the label text), or nothing
count() {
    metrics | sed -n -E "s/^http_server_request_duration_seconds_count\\{[^}]*$1[^}]*\\} //p"
}

@test "a GET has a duration with the method, the scheme, the status and the version" {
    run -0 curl --silent --fail --output /dev/null "$SERVER_HTTP/file"
    run -0 count 'http_request_method="GET",url_scheme="http",http_response_status_code="200",error_type="",network_protocol_version="1.1"'
    assert_output 1
}

@test "a request with HTTP/1.0 has its version" {
    run -0 curl --silent --fail --http1.0 --output /dev/null "$SERVER_HTTP/file"
    run -0 count 'http_response_status_code="200",error_type="",network_protocol_version="1.0"'
    assert_output 1
}

# A status of 4xx is not an error of the server
@test "a GET of a file which does not exist has the status 404 and no error type" {
    run curl --silent --output /dev/null "$SERVER_HTTP/no-such-file"
    run -0 count 'http_request_method="GET",url_scheme="http",http_response_status_code="404",error_type=""'
    assert_output 1
}

@test "a WebDAV method is a known method" {
    run curl --silent --output /dev/null -X PROPFIND -H 'Depth: 0' "$SERVER_HTTP/file"
    run -0 count 'http_request_method="PROPFIND"'
    assert_output 1
}

@test "a method which the server does not know is _OTHER" {
    run curl --silent --output /dev/null -X BREW "$SERVER_HTTP/file"
    run -0 count 'http_request_method="_OTHER"'
    assert_output 1
    run -0 metrics
    refute_output --partial 'BREW'
}

# The first scrape is a request, which the second scrape shows
@test "a scrape of the metrics is an HTTP request" {
    run -0 metrics
    run -0 count 'http_request_method="GET",url_scheme="http",http_response_status_code="200"'
    assert_output 1
}

@test "the duration has the bucket bounds which the conventions advise" {
    run -0 curl --silent --fail --output /dev/null "$SERVER_HTTP/file"
    run -0 bash -c "curl --silent --fail '$SERVER_HTTP/metrics' |
        sed -n -E 's/^http_server_request_duration_seconds_bucket\\{.*http_request_method=\"GET\".*le=\"([^\"]*)\"\\} .*/\\1/p' | paste -sd' ' -"
    assert_output '0.005 0.01 0.025 0.05 0.075 0.1 0.25 0.5 0.75 1 2.5 5 7.5 10 +Inf'
}

@test "the duration of a small GET is in seconds" {
    run -0 curl --silent --fail --output /dev/null "$SERVER_HTTP/file"
    run -0 bash -c "curl --silent --fail '$SERVER_HTTP/metrics' |
        awk '/^http_server_request_duration_seconds_sum\\{.*http_request_method=\"GET\"/ { ok = (\$NF > 0 && \$NF < 5) } END { exit !ok }'"
}

@test "the standard metrics have the labels of metrics.label" {
    run -0 curl --silent --fail --output /dev/null "$SERVER_HTTP/file"
    run -0 count 'site="TEST-SITE"'
    assert_output 1
}

@test "the metrics of XRootD for HTTP stay beside the standard ones" {
    run -0 curl --silent --fail --output /dev/null "$SERVER_HTTP/file"
    run -0 metrics
    assert_output --regexp 'xrootd_http_requests_total\{[^}]*http_request_method="GET"[^}]*\} [1-9]'
}

@test "a group which is turned off has no metrics" {
    run -0 metrics
    refute_output --regexp $'(^|\n)process_'
    assert_output --partial 'xrootd_sched_jobs_total'
}
