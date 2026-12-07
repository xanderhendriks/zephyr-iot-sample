#!/usr/bin/env bash
# Set up the west workspace when the dev container is created.
#
# The repository is mounted at /workdir/zephyr-iot-sample and /workdir itself
# is a Docker volume, so Zephyr and its modules are fetched into the volume
# instead of next to the repository on the host.
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd)"
topdir="$(dirname "$repo")"

# A new volume is owned by root; give it to the container user.
sudo chown "$(id -u):$(id -g)" "$topdir"

if [ ! -d "$topdir/.west" ]; then
  west init -l "$repo"
fi
west update
