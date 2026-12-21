#!/usr/bin/env bash

# Listings with checksums of directories with long paths. The server exports
# its data directory without oss.localroot, thus the path of the request is
# the path on the disk. The full path of an entry is longer than PATH_MAX, so
# the server cannot compute its checksum, but the listing must not fail.
# The names have 250 bytes: a listing shortens a name of 255 bytes.

load ../setup/server.bash

setup() {
    start_server server server-export checksum.cfg
}

teardown() {
    stop_servers
}

# make_dir <length>: make a directory with a path of <length> bytes below
# $SERVER_DATA, and print its path
make_dir() {
    local length=$1 dir=$SERVER_DATA/d
    local part
    part=$(printf 'd%.0s' {1..200})
    while (( ${#dir} + 1 + ${#part} < length )); do
        dir+=/$part
    done
    dir+=/${part:0:length - ${#dir} - 1}
    mkdir -p "$dir"
    echo "$dir"
}

# make_entry <dir> <length>: make a file with a name of <length> bytes in
# <dir>, and print its name. The full path can be longer than PATH_MAX, thus
# make the file relative to <dir>.
make_entry() {
    local dir=$1 length=$2 name
    name=$(printf 'f%.0s' $(seq "$length"))
    (cd "$dir" && : > "$name")
    echo "$name"
}

@test "ls -C of a 4000-byte directory lists a 250-byte entry" {
    local dir name
    dir=$(make_dir 4000)
    name=$(make_entry "$dir" 250)
    run -0 xrdfs "$SERVER_URL" ls -C "$dir"
    assert_output --partial "$dir/$name"
}

@test "ls -C of a 4095-byte directory lists a 250-byte entry" {
    local dir name
    dir=$(make_dir 4095)
    name=$(make_entry "$dir" 250)
    run -0 xrdfs "$SERVER_URL" ls -C "$dir"
    assert_output --partial "$dir/$name"
}

# The server sends the listing before a stack overflow stops it. Thus, the
# tests below send one more request after the listing.

@test "the server answers after ls -C of a 4000-byte directory" {
    local dir
    dir=$(make_dir 4000)
    make_entry "$dir" 250 > /dev/null
    xrdfs "$SERVER_URL" ls -C "$dir" > /dev/null
    XRD_CONNECTIONRETRY=1 run -0 xrdfs "$SERVER_URL" stat "$SERVER_DATA"
}

@test "the server answers after ls -C of a 4095-byte directory" {
    local dir
    dir=$(make_dir 4095)
    make_entry "$dir" 250 > /dev/null
    xrdfs "$SERVER_URL" ls -C "$dir" > /dev/null
    XRD_CONNECTIONRETRY=1 run -0 xrdfs "$SERVER_URL" stat "$SERVER_DATA"
}

@test "ls -C of an empty 4095-byte directory shows nothing" {
    local dir
    dir=$(make_dir 4095)
    run -0 xrdfs "$SERVER_URL" ls -C "$dir"
    assert_output ''
}
