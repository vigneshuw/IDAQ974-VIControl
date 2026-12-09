#!/usr/bin/env bash
# Install build dependencies and prerequisites for the separate DAQNavi installer.
set -euo pipefail
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build pkg-config \
    cppzmq-dev libzmq3-dev nlohmann-json3-dev autoconf libtool \
    "linux-headers-$(uname -r)"
