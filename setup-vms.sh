#!/usr/bin/env bash
# 클라우드 컴퓨팅 과제용 KVM VM 생성 스크립트
#   mon-server  : 모니터링 서버
#   mon-client1 : 모니터링 프로세스 + 부하 테스트
#   mon-client2 : 모니터링 프로세스 + 부하 테스트
#
# 호스트(노트북)에 남기는 것 → cleanup-vms.sh 로 전부 지움
#   - /var/lib/libvirt/images/noble-base.img     (우분투 클라우드 이미지)
#   - /var/lib/libvirt/images/mon-*.qcow2         (VM별 디스크)
#   - libvirt VM 정의 3개 (mon-server, mon-client1, mon-client2)
# 호스트에서 바꾸지 않는 것: 패키지 설치, 방화벽, 사용자/그룹, 네트워크 설정, SSH 설정
#
# 사용법: bash setup-vms.sh
set -euo pipefail

IMG_DIR=/var/lib/libvirt/images
BASE="$IMG_DIR/noble-base.img"
BASE_URL=https://cloud-images.ubuntu.com/noble/current/noble-server-cloudimg-amd64.img
PUBKEY_FILE="$HOME/.ssh/id_ed25519.pub"
read -r -a VMS <<< "${VMS:-mon-server mon-client1 mon-client2}"
# CONSOLE=1 이면 첫 부팅 화면(cloud-init 로그)을 터미널에 바로 띄움. 빠져나오기: Ctrl + ]
CONSOLE="${CONSOLE:-0}"
MEM=1024      # VM당 RAM(MB)
DISK=10G      # VM당 디스크 최대 크기

# 필요한 도구가 없으면 설치하지 않고 멈춤 (호스트를 몰래 바꾸지 않기 위해)
for cmd in wget qemu-img virt-install virsh; do
  command -v "$cmd" >/dev/null || { echo "필요한 명령이 없음: $cmd → 멈춤"; exit 1; }
done
[ -f "$PUBKEY_FILE" ] || { echo "SSH 공개키 없음: $PUBKEY_FILE → 멈춤"; exit 1; }
PUBKEY="$(cat "$PUBKEY_FILE")"

# cloud-init 설정 파일은 임시 폴더에 만들고, 스크립트가 끝나면 자동 삭제
CI_DIR="$(mktemp -d)"
trap 'rm -rf "$CI_DIR"' EXIT

sudo -v   # sudo 비밀번호를 처음에 한 번만 받음

# 1) 베이스 이미지 (한 번만 다운로드, 약 600MB)
if ! sudo test -f "$BASE"; then
  echo "[1/3] Ubuntu 24.04 클라우드 이미지 다운로드"
  sudo wget -q --show-progress -O "$BASE" "$BASE_URL"
fi

for vm in "${VMS[@]}"; do
  if sudo virsh dominfo "$vm" &>/dev/null; then
    echo "$vm 이미 존재 → 건너뜀"
    continue
  fi

  # 2) 베이스 이미지를 공유하는 오버레이 디스크 (VM별 변경분만 저장)
  echo "[2/3] $vm 디스크 생성"
  sudo qemu-img create -q -f qcow2 -F qcow2 -b "$BASE" "$IMG_DIR/$vm.qcow2" "$DISK"

  # cloud-init: 호스트명, SSH 키(키 인증만 허용, 비밀번호 로그인 없음), 필요한 패키지
  cat > "$CI_DIR/$vm.yaml" <<EOF
#cloud-config
hostname: $vm
ssh_authorized_keys:
  - $PUBKEY
ssh_pwauth: false
package_update: true
packages: [gcc, make, stress-ng]
EOF

  # meta-data: 인스턴스 ID와 호스트명을 명시 (비어 있으면 cloud-init이 설정을 제대로 못 읽는 경우가 있음)
  cat > "$CI_DIR/$vm-meta.yaml" <<EOF
instance-id: $vm-$(date +%s)
local-hostname: $vm
EOF

  if [ "$CONSOLE" = "1" ]; then CONSOLE_OPT=(--autoconsole text); else CONSOLE_OPT=(--noautoconsole); fi

  # 3) VM 생성 (설치 과정 없이 바로 부팅, 노트북 내부 NAT 망(default)에만 연결)
  echo "[3/3] $vm 생성"
  sudo virt-install --name "$vm" --memory "$MEM" --vcpus 1 \
    --disk path="$IMG_DIR/$vm.qcow2",format=qcow2 \
    --import --osinfo ubuntu24.04 \
    --network network=default \
    --cloud-init user-data="$CI_DIR/$vm.yaml",meta-data="$CI_DIR/$vm-meta.yaml" \
    --graphics none "${CONSOLE_OPT[@]}"
done

echo
echo "완료. 1~2분 기다린 뒤 IP 확인:  sudo virsh net-dhcp-leases default"
echo "접속:  ssh ubuntu@<IP>"
