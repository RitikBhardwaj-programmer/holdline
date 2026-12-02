#!/bin/sh
# Copy the HoldLine snippets into the mkqnximage folder and print the build command.
#   sh system/mkqnximage/install.sh [image-folder]
# Default image folder: C:/Users/DELL/qnxvm/holdline (outside the repo: mkqnximage
# needs an empty or existing folder, so no logs go in there).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
img=${1:-/c/Users/DELL/qnxvm/holdline}
repo_win=$(cd "$repo" && pwd -W 2>/dev/null || echo "$repo")
for f in ifs_files.custom data_files.custom post_start.custom; do
    sed "s|@REPO@|$repo_win|g" "$here/$f" > "$img/local/snippets/$f"
    echo "installed $f"
done
cat <<MSG
Next, from cmd (VM powered off):
  call C:\Users\DELL\qnx800\qnxsdp-env.bat
  cd $img
  mkqnximage --type=vmware --hostname=holdline --cpu=2 --ram=2G --ssh-ident=C:/Users/DELL/.ssh/holdline_vm_ed25519.pub --noprompt --secpol=secure --policy=$repo_win/system/secpol.txt
Then check vhv.enable = "FALSE" in local/vmware_files/vmware.vmx.
MSG
