#!/bin/sh
# Build and run the SceNet/SceNetCtl HLE loopback test (no game data needed).
set -e
cd "$(dirname "$0")/../.."
mkdir -p build/tests
clang -std=c11 -O1 -Wall -Wno-unused-function -Wno-nullability-completeness -Irecomp/runtime -o build/tests/net_test recomp/tests/net_test.c -pthread
build/tests/net_test
