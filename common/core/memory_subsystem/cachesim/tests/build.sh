#!/bin/bash
# Build and run the MSHR model tests. CACHESIM_DIR: CacheSim checkout (default ../CacheSim of flex_snipersim);
# CACHESIM_BIN_DIR: directory of libcachesim_embed.so (default $CACHESIM_DIR/bin). Output: ./mshr_test here.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
CS=${CACHESIM_DIR:-$(cd "$HERE/../../../../../../CacheSim" && pwd)}
LIB=${CACHESIM_BIN_DIR:-$CS/bin}
g++ -std=c++17 -O1 -g -Wall -o "$HERE/mshr_test" "$HERE/mshr_test.cc" \
    -DCACHESIM_EMBED_HEADER="\"$CS/inc/cachesim_embed.h\"" -DCACHESIM_DIR="\"$CS\"" \
    -L"$LIB" -lcachesim_embed -Wl,-rpath,"$LIB"
