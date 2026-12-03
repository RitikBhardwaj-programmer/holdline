#!/bin/sh
# Copy the built binaries and configs to the running VM (Git Bash on the host).
#   sh scripts/vm-deploy.sh [vm-ip]        default 192.168.195.128
# Needs the ssh key made for this VM. Does not touch the image.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
ip=${1:-192.168.195.128}
key=${HOLDLINE_VM_KEY:-$HOME/.ssh/holdline_vm_ed25519}
ssh_() { ssh -q -o StrictHostKeyChecking=accept-new -o LogLevel=ERROR -i "$key" "root@$ip" "$@"; }
scp_() { scp -q -o StrictHostKeyChecking=accept-new -o LogLevel=ERROR -i "$key" "$@"; }
ssh_ 'mkdir -p /data/holdline/bin /data/holdline/log /data/holdline/lib; for c in /proc/boot/plmsctrl /data/holdline/bin/plmsctrl; do [ -x $c ] && LD_LIBRARY_PATH=/data/holdline/lib $c shutdown >/dev/null 2>&1; done; sleep 1; for n in plms sensor_mgr pump_mgr control_loop ai_advisor gateway chaos hl_ctl; do slay $n >/dev/null 2>&1; done; sleep 1; true'
scp_ "$root"/build/qnx/stage3/* "root@$ip:/data/holdline/bin/"
ssh_ 'chmod +x /data/holdline/bin/*'
scp_ "$root"/system/plms.conf "root@$ip:/data/holdline/plms.conf"
# the same config without secpol types, for a VM that has no policy
grep -v '^ *stype' "$root"/system/plms.conf > "${TMPDIR:-/tmp}/plms_nopolicy.conf"
scp_ "${TMPDIR:-/tmp}/plms_nopolicy.conf" "root@$ip:/data/holdline/plms_nopolicy.conf"
scp_ "$root"/scripts/vm-proof-*.sh "root@$ip:/data/holdline/"
echo "deployed to $ip"
