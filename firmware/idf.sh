#!/usr/bin/env bash
# Run idf.py with ESP-IDF v5.5 activated:  ./idf.sh build | flash | monitor ...
# Override the IDF location with IDF_DIR=/path/to/esp-idf
IDF_DIR="${IDF_DIR:-$HOME/esp/esp-idf-v5.5}"
. "$IDF_DIR/export.sh" >/dev/null 2>&1 || { echo "ESP-IDF not found at $IDF_DIR" >&2; exit 1; }
cd "$(dirname "$0")" && exec idf.py "$@"
