#!/bin/bash
# CI/container entry point. Copying out of /src keeps host build caches separate.
set -euo pipefail
format=${1:?deb or rpm}
mkdir -p /work /out
tar -C /src --exclude=./build --exclude=./.git --exclude='./Blackmagic DeckLink SDK' -cf - . | tar -C /work -xf -
bash /work/scripts/linux-build-deps.sh
cd /work
bash tests/linux_lifecycle_test.sh
make -j2 test
make test-player
python3 scripts/package-linux.py "$format" --output /out
# A higher-version fixture exercises actual upgrades, without publishing it.
version=$(cat VERSION)
printf '%s.1\n' "$version" > VERSION
python3 scripts/package-linux.py "$format" --output /out/upgrade
printf '%s\n' "$version" > VERSION
cp build/player-producer /out/player-producer
