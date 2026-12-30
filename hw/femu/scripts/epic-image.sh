#!/usr/bin/env bash
set -euo pipefail

share="$(python3 -c 'from epic import REPO_ROOT; print(REPO_ROOT.parent)')"
femu="$(realpath "$(dirname "$0")/../../../build-femu")"
base="$(realpath "${EPIC_FEMU_BASE_IMAGE:-$share/jammy.img}")"
state="${EPIC_FEMU_STATE:-$share/femu-guest}"
mkdir -p "$state"
if [[ -e "$state/guest.qcow2" ]]; then
    echo "Guest image already exists in $state" >&2
    exit 1
fi

key="$state/id_ed25519"
[[ -f "$key" ]] || ssh-keygen -q -t ed25519 -N '' -f "$key"
cat > "$state/user-data" <<END
#cloud-config
disable_root: false
users:
  - name: root
    ssh_authorized_keys: ["$(cat "$key.pub")"]
package_update: true
packages: [linux-image-generic-hwe-22.04, build-essential, git, pkg-config, libglib2.0-dev, python3-pip]
write_files:
  - path: /etc/environment
    append: true
    content: |
      EPIC_NVME_NAMESPACE=/dev/nvme0n1
  - path: /usr/local/sbin/epic-mount
    permissions: "0755"
    content: |
      #!/bin/sh
      set -e
      mkdir -p $share /mnt/epic
      mount -t 9p -o trans=virtio,version=9p2000.L,msize=512000,cache=none share $share
      udevadm settle
      mkfs.ext4 -q -F -b 4096 /dev/nvme0n1
      mount /dev/nvme0n1 /mnt/epic
  - path: /etc/systemd/system/epic-mount.service
    content: |
      [Service]
      Type=oneshot
      ExecStart=/usr/local/sbin/epic-mount
      [Install]
      WantedBy=multi-user.target
runcmd:
  - set -e
  - git clone -q --depth 1 -b liburing-2.7 https://github.com/axboe/liburing /opt/liburing
  - cd /opt/liburing && ./configure --prefix=/usr && make -s -C src install
  - pip3 install -q numpy==2.2.6 onnx==1.17.0 nanobind==2.15.0 ml_dtypes==0.6.0 pytest==9.0.2
  - systemctl enable epic-mount.service
  - echo epic-image-ready > /dev/ttyS0
power_state: {mode: poweroff}
END
cloud-localds "$state/seed.img" "$state/user-data"
"$femu/qemu-img" create -q -f qcow2 -F qcow2 -b "$base" "$state/install.qcow2" 40G
"$femu/qemu-system-x86_64" -enable-kvm -cpu host -smp 4 -m 4G -nic user \
    -drive "file=$state/install.qcow2,if=virtio,format=qcow2" \
    -drive "file=$state/seed.img,if=virtio,format=raw" \
    -display none -serial "file:$state/install.log"
grep -q epic-image-ready "$state/install.log" || {
    echo "Guest installation failed, see $state/install.log" >&2
    exit 1
}
mv "$state/install.qcow2" "$state/guest.qcow2"
