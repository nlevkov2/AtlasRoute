#!/bin/bash
# GCE startup script for the AtlasRoute lab VMs (runs as root at every boot).
# deploy/lab/lab.sh drives the hosts as root over SSH, like the home lab: install the
# workstation's public key (metadata attribute atlas-root-key) for root and allow
# key-only root login. Password login stays off.
set -u
md=http://metadata.google.internal/computeMetadata/v1/instance/attributes
key=$(curl -fs -H 'Metadata-Flavor: Google' "$md/atlas-root-key") || { echo "atlas: no atlas-root-key" >&2; exit 1; }
install -d -m 700 /root/.ssh
touch /root/.ssh/authorized_keys
grep -qxF "$key" /root/.ssh/authorized_keys || echo "$key" >> /root/.ssh/authorized_keys
chmod 600 /root/.ssh/authorized_keys
# sshd keeps the first value it reads; 00- sorts ahead of the image's own drop-ins.
printf 'PermitRootLogin prohibit-password\n' > /etc/ssh/sshd_config.d/00-atlas-root.conf
systemctl reload ssh 2>/dev/null || systemctl restart ssh
echo "atlas: root key login ready"
