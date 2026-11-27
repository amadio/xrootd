#!/usr/bin/env bash

# The scripts of the rule for logrotate in config/xrootd.logrotate. logrotate
# runs them as root, with the path of a log as $1, in a directory which the
# xrootd account controls. The tests run them as an ordinary user. A stub
# replaces setpriv, because only root can change the user, and a stub replaces
# systemctl, because the tests run without the units.

load ../setup/server.bash

# shellcheck disable=SC2034 # BATS reads it
BATS_TEST_TIMEOUT=60

RULE="$BATS_TEST_DIRNAME/../../../config/xrootd.logrotate"

# Print the script <prerotate|postrotate|lastaction> of the rule
rule_script() {
    sed -n "/^ *$1\$/,/^ *endscript\$/{/^ *$1\$/d;/^ *endscript\$/d;p;}" "$RULE"
}

# Run the script <prerotate|postrotate|lastaction> as logrotate does, for the
# log <path>
run_script() {
    sh -c "$(rule_script "$1")" logrotate_script "$2"
}

setup() {
    # the rule uses the options of GNU dd, which macOS and BusyBox do not have
    if ! dd if=/dev/null of=/dev/null oflag=nonblock,nofollow \
            conv=notrunc,nocreat status=none 2>/dev/null; then
        skip "dd has no oflag=nonblock,nofollow"
    fi

    # The stub writes its options to setpriv.args, and runs the command
    mkdir "$BATS_TEST_TMPDIR/bin"
    cat > "$BATS_TEST_TMPDIR/bin/setpriv" <<EOF
#!/bin/sh
while [ "\${1#--}" != "\$1" ]; do
    printf '%s ' "\$1" >> "$BATS_TEST_TMPDIR/setpriv.args"
    shift
done
exec "\$@"
EOF
    chmod +x "$BATS_TEST_TMPDIR/bin/setpriv"

    # The stub writes its arguments to systemctl.args, and exits with the
    # status SYSTEMCTL_STATUS
    cat > "$BATS_TEST_TMPDIR/bin/systemctl" <<EOF
#!/bin/sh
printf '%s ' "\$@" >> "$BATS_TEST_TMPDIR/systemctl.args"
exit \${SYSTEMCTL_STATUS:-0}
EOF
    chmod +x "$BATS_TEST_TMPDIR/bin/systemctl"
    PATH="$BATS_TEST_TMPDIR/bin:$PATH"

    LOGDIR="$BATS_TEST_TMPDIR/log"
    mkdir "$LOGDIR"
    cd "$BATS_TEST_TMPDIR"
}

teardown() {
    stop_servers
}

@test "the postrotate script makes a server started with -k fifo open its log again" {
    SETUP_LOG_KEEP=fifo start_server
    mv "$SERVER_LOG" "$SERVER_LOG-1"

    run -0 run_script postrotate "$SERVER_LOG"
    run -0 wait_for 10 test -f "$SERVER_LOG"
}

@test "the postrotate script writes to the pipe as the xrootd account" {
    echo line > "$LOGDIR/xrootd.log"
    mkfifo "$LOGDIR/.xrootd.log"

    run -0 run_script postrotate "$LOGDIR/xrootd.log"
    run -0 cat setpriv.args
    assert_output '--reuid=xrootd --regid=xrootd --clear-groups '
}

# The command in the names below is ">proof", which makes the file proof in
# the current directory. The names have no space, because the script of
# XRootD 6.2.1 and before splits the path at spaces before the injection.

@test "the postrotate script does not run a command after a semicolon in the name of a log" {
    echo line > "$LOGDIR/x;>proof;.log"
    mkfifo "$LOGDIR/.x;>proof;.log"

    run -0 run_script postrotate "$LOGDIR/x;>proof;.log"
    assert [ ! -e proof ]
}

@test "the postrotate script does not run a command in backquotes in the name of a log" {
    echo line > "$LOGDIR/x\`>proof\`.log"
    mkfifo "$LOGDIR/.x\`>proof\`.log"

    run -0 run_script postrotate "$LOGDIR/x\`>proof\`.log"
    assert [ ! -e proof ]
}

@test "the postrotate script does not run a command with an octal escape for a slash" {
    # Tcl changes \057 into a slash, which a file name cannot contain
    mkdir sub
    echo line > "$LOGDIR/x;>sub\\057proof;.log"
    mkfifo "$LOGDIR/.x;>sub\\057proof;.log"

    run -0 run_script postrotate "$LOGDIR/x;>sub\\057proof;.log"
    assert [ ! -e sub/proof ]
}

@test "the postrotate script does not write through a symbolic link to a pipe" {
    echo line > "$LOGDIR/xrootd.log"
    mkfifo other
    ln -s ../other "$LOGDIR/.xrootd.log"
    # Open the pipe for read and write, thus the open of the script does not
    # block. The first line in the pipe is "ping" if the script writes.
    exec 5<> other

    run -0 run_script postrotate "$LOGDIR/xrootd.log"
    echo end >&5
    read -r line <&5
    exec 5<&-
    assert_equal "$line" end
}

@test "the postrotate script returns when no server reads the pipe" {
    echo line > "$LOGDIR/xrootd.log"
    mkfifo "$LOGDIR/.xrootd.log"

    run -0 run_script postrotate "$LOGDIR/xrootd.log"
}

@test "the prerotate script fails when the directory of the log has a lock file" {
    echo line > "$LOGDIR/xrootd.log"
    touch "$LOGDIR/.lock"

    run -1 run_script prerotate "$LOGDIR/xrootd.log"
}

@test "the prerotate script succeeds when the directory of the log has no lock file" {
    echo line > "$LOGDIR/xrootd.log"

    run -0 run_script prerotate "$LOGDIR/xrootd.log"
}

@test "the last action sends SIGWINCH to the main process of each unit of the daemons" {
    run -0 run_script lastaction '/var/log/xrootd/*/*.log /var/log/xrootd/*.log'
    run -0 cat systemctl.args
    assert_output "--kill-who=main --signal=SIGWINCH kill xrootd@*.service cmsd@*.service frm_purged@*.service frm_xfrd@*.service "
}

@test "the last action succeeds when systemctl fails" {
    SYSTEMCTL_STATUS=1 run -0 run_script lastaction '/var/log/xrootd/*/*.log /var/log/xrootd/*.log'
    assert_output ""
}

@test "a server started with -k winch opens its log again on SIGWINCH" {
    SETUP_LOG_KEEP=winch start_server
    mv "$SERVER_LOG" "$SERVER_LOG-1"

    kill -WINCH "$(< "${SERVER_LOG%/*}/xrootd.pid")"
    run -0 wait_for 10 test -f "$SERVER_LOG"
}

@test "a server started with -k winch makes no pipe next to its log" {
    SETUP_LOG_KEEP=winch start_server

    assert [ ! -e "${SERVER_LOG%/*}/.xrootd.log" ]
}
