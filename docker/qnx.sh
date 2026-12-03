#!/bin/sh
# Run a command in the QNX build container with SDP 8.0 sourced.
#
#   docker/qnx.sh make qnx ARCH=aarch64le
#   docker/qnx.sh                          (interactive shell)
#
# Builds the image and creates the container on first use. Mounts ~/qnx800
# (SDP + licence) and this repository at the same paths as on the host.
#
# SPDX-License-Identifier: Apache-2.0
set -e
IMAGE=baton-qnx-build
NAME=baton-qnx
REPO=$(cd "$(dirname "$0")/.." && pwd)
SDP=${QNX_SDP:-$HOME/qnx800}

if ! docker image inspect $IMAGE >/dev/null 2>&1; then
    docker build --platform linux/amd64 -t $IMAGE \
        --build-arg USER_NAME="$(id -un)" \
        --build-arg USER_ID="$(id -u)" --build-arg GROUP_ID="$(id -g)" \
        "$REPO/docker"
fi
if ! docker container inspect $NAME >/dev/null 2>&1; then
    docker create --name $NAME --platform linux/amd64 -it \
        -e HOME="$HOME" \
        -v "$SDP:$SDP" -v "$HOME/.qnx:$HOME/.qnx" -v "$REPO:$REPO" \
        -w "$REPO" $IMAGE sleep infinity >/dev/null
fi
docker start $NAME >/dev/null

if [ $# -eq 0 ]; then
    exec docker exec -it -w "$REPO" $NAME bash -c ". '$SDP/qnxsdp-env.sh' >/dev/null; exec bash"
fi
exec docker exec -w "$REPO" $NAME bash -c ". '$SDP/qnxsdp-env.sh' >/dev/null; $*"
