#!/bin/sh
# Copy the HoldLine snippets into the mkqnximage folder and print the build command.
#   sh system/mkqnximage/install.sh [image-folder]            image with the chaos hooks (default)
#   CHAOS=0 sh system/mkqnximage/install.sh [image-folder]    image without chaos: build the
#       binaries first with `make -C qnx CHAOS=0 OUT=../build/qnx/nochaos`; the image then has no
#       chaos binary and no chaos component in plms.conf.
# Default image folder: C:/Users/DELL/qnxvm/holdline (outside the repo: mkqnximage
# needs an empty or existing folder, so no logs go in there).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
img=${1:-/c/Users/DELL/qnxvm/holdline}
repo_win=$(cd "$repo" && pwd -W 2>/dev/null || echo "$repo")
bin=build/qnx/stage3
conf=system/plms.conf
if [ "${CHAOS:-1}" = 0 ]; then
    bin=build/qnx/nochaos
    mkdir -p "$repo/build/vm"
    # drop the `component "chaos" { ... }` block (it ends at the first line that is just `}`)
    awk '/^component "chaos"/ {skip=1} !skip {print} skip && /^}/ {skip=0}' "$repo/system/plms.conf" > "$repo/build/vm/plms_nochaos.conf"
    conf=build/vm/plms_nochaos.conf
fi
for f in ifs_files.custom data_files.custom post_start.custom; do
    sed -e "s|@REPO@/system/plms.conf|@REPO@/$conf|" -e "s|@REPO@/build/qnx/stage3|@REPO@/$bin|" -e "s|@REPO@|$repo_win|g" "$here/$f" > "$img/local/snippets/$f"
    if [ "${CHAOS:-1}" = 0 ]; then
        grep -v 'holdline/bin/chaos' "$img/local/snippets/$f" > "$img/local/snippets/$f.tmp"
        mv "$img/local/snippets/$f.tmp" "$img/local/snippets/$f"
    fi
    echo "installed $f (CHAOS=${CHAOS:-1})"
done
cat <<MSG
Next, from cmd (VM powered off):
  call C:\\Users\\DELL\\qnx800\\qnxsdp-env.bat
  cd $img
  mkqnximage --type=vmware --hostname=holdline --cpu=2 --ram=2G --ssh-ident=C:/Users/DELL/.ssh/holdline_vm_ed25519.pub --noprompt --secpol=secure --policy=$repo_win/system/secpol.txt --clean
Then check vhv.enable = "FALSE" in local/vmware_files/vmware.vmx.
MSG
