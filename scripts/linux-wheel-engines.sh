#!/bin/sh
# manylinux containers run as root. PostgreSQL's bootstrap must run as an ordinary user.
set -eu
cd "$1"
if [ "$(id -u)" -ne 0 ]; then
    exec python tools/build.py native
fi
install -d -o planner -g planner .build
runuser -u planner -- env PATH="$PATH" python tools/build.py native --out .build/wheel-engines
mkdir -p pgwhatif/engines
cp -R .build/wheel-engines/. pgwhatif/engines/
