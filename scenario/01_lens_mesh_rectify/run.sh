#!/bin/bash
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
if [ "$FBB_ACTIVE" = "1" ]; then
    cd "$SCRIPT_DIR"
    if [ "$VFPGA_INTERACTIVE" = "1" ]; then
        ./test_bin
    else
        ./test_bin --batch
    fi
else
    FBB_ROOT="${FBB_ROOT:-/workspaces/FPGA-BoardlessBench}"
    if [ -x "$FBB_ROOT/tests/scenario_runner.sh" ]; then
        "$FBB_ROOT/tests/scenario_runner.sh" "$SCRIPT_DIR" "$@"
    else
        echo "ERROR: F-BB scenario_runner.sh not found at $FBB_ROOT/tests/scenario_runner.sh" >&2
        exit 1
    fi
fi
