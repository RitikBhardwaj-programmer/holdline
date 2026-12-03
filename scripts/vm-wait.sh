#!/bin/sh
# Wait until the VM answers on ssh, then print its IP. The DHCP lease can change
# after a rebuild or reset, so this tries the VMnet8 pool start. The VMware NAT subnet differs
# between installs: set HOLDLINE_VM_IPS (space-separated) to try other addresses. (Do not use
# `mkqnximage --getip`: it hangs on this host; docs/vm-notes.md.)
#   sh scripts/vm-wait.sh [max-tries]      one try is about 5 s
key=${HOLDLINE_VM_KEY:-$HOME/.ssh/holdline_vm_ed25519}
n=${1:-60}
ips=${HOLDLINE_VM_IPS:-192.168.195.128 192.168.195.129 192.168.195.130 192.168.195.131}
i=0
while [ "$i" -lt "$n" ]; do
    for ip in $ips; do
        if ssh -q -o LogLevel=ERROR -o ConnectTimeout=2 -o StrictHostKeyChecking=accept-new -i "$key" "root@$ip" 'echo up' >/dev/null 2>&1; then
            echo "$ip"
            exit 0
        fi
    done
    i=$((i + 1))
    sleep 3
done
echo "no answer" >&2
exit 1
