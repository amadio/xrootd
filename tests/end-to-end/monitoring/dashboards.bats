#!/usr/bin/env bash

# The Grafana dashboards and the OpenSearch objects which are installed with
# xrdmoncollect are data, not code. A panel which queries a metric that has
# another name now, or a new metric which is on no dashboard, builds without
# an error and shows only as an empty panel in the Grafana of a site. The
# program dashboards-check.py compares these files with the sources of the
# collector, in both directions. It needs no server and no build.

load ../helper/common.bash

setup() {
    require_commands python3
}

@test "the dashboards of the collector agree with the metrics in its sources" {
    run -0 python3 "$BATS_TEST_DIRNAME/dashboards-check.py" "$BATS_TEST_DIRNAME/../../.."
    refute_output --partial 'FAIL'
}
