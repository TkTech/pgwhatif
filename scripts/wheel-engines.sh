#!/bin/sh
set -eu
cd "$1"
cached=${2:-}
if [ "$(id -u)" -eq 0 ]; then
    # initdb and the stock comparison tests need a non-root catalog owner in manylinux.
    install -d -o planner -g planner .build
    chown -R planner:planner .build
    set -- runuser -u planner -- env PATH="$PATH" python
else
    set -- python
fi
if [ "$cached" != "--cached" ]; then
    "$@" tools/build.py native --out .build/wheel-engines
fi
mkdir -p pgwhatif/engines
cp -R .build/wheel-engines/. pgwhatif/engines/
