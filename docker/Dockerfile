# Minimal x86_64 Linux build host for QNX SDP 8.0, for machines that can't
# run SDP natively (macOS, ARM). SDP itself is not in the image: mount your
# ~/qnx800 (installed with QNX Software Center, plus "QNX SDP Host Tools
# (Linux 64-bit)") at the same path. See docs/BUILD.md.
#
# SPDX-License-Identifier: Apache-2.0
FROM ubuntu:24.04

ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential make git python3 python3-venv file \
        openssh-client rsync ca-certificates bc cpio xz-utils unzip \
        dosfstools mtools fdisk e2fsprogs \
    && rm -rf /var/lib/apt/lists/*

ARG USER_NAME=dev
ARG USER_ID=1000
ARG GROUP_ID=1000
RUN (userdel -r ubuntu 2>/dev/null || true) && \
    (getent group ${GROUP_ID} >/dev/null || groupadd -g ${GROUP_ID} ${USER_NAME}) && \
    useradd -m -u ${USER_ID} -g ${GROUP_ID} -s /bin/bash ${USER_NAME}
USER ${USER_NAME}
WORKDIR /home/${USER_NAME}
