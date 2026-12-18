#!/bin/sh
# Host-fiber test (recomp/tests/fiber_test.c): SceFiber HLE semantics, cross-thread resume, switch cost.
set -e
cd "$(dirname "$0")/../.."
mkdir -p build/fiber
clang -O2 -std=c11 -Wall -Wno-unused-function -Wno-nullability-completeness -pthread -Irecomp/runtime \
    -o build/fiber/fiber_test recomp/tests/fiber_test.c recomp/runtime/hle_fiber.c
build/fiber/fiber_test
