#!/usr/bin/env bash
set -euo pipefail
if command -v g++ >/dev/null && command -v make >/dev/null && command -v python3 >/dev/null; then
    echo "g++, make and python3 are available."
    exit 0
fi
prefix=()
if (( EUID != 0 )); then prefix=(sudo); fi
"${prefix[@]}" apt-get update
"${prefix[@]}" apt-get install -y g++ make python3
