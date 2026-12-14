#!/usr/bin/env bash
# USB camera preview → http://localhost:8080   (./view.sh [port] [http_port])
PY="${IDF_PYTHON:-$HOME/.espressif/python_env/idf5.5_py3.12_env/bin/python}"
cd "$(dirname "$0")" && exec "$PY" viewer.py "$@"
