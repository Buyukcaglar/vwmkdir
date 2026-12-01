#!/bin/bash
# build.sh — build vwmkdir.skprx with VitaSDK (Linux or WSL). Output: build/vwmkdir.skprx
set -e
export VITASDK=${VITASDK:-$HOME/vitasdk}; export PATH=$VITASDK/bin:$PATH
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$HERE/build" && cd "$HERE/build"
cmake .. > cmake.log
make
ls -la vwmkdir.skprx
