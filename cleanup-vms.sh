#!/usr/bin/env bash
# setup-vms.sh 로 만든 것을 전부 지우는 스크립트 (과제 끝난 뒤 실행)
#   - VM 3대 (정지 → 정의 삭제 → 디스크 삭제)
#   - 우분투 베이스 이미지
#   - ~/.ssh/known_hosts 에 남은 VM 접속 기록
# 되돌릴 수 없으니, 과제 코드·캡처를 VM 밖으로 옮긴 뒤에 실행할 것
#
# 사용법: bash cleanup-vms.sh
set -euo pipefail

IMG_DIR=/var/lib/libvirt/images
BASE="$IMG_DIR/noble-base.img"
read -r -a VMS <<< "${VMS:-mon-server mon-client1 mon-client2}"
# KEEP_BASE=1 이면 우분투 베이스 이미지는 남김 (VM만 다시 만들 때 재다운로드 방지)
KEEP_BASE="${KEEP_BASE:-0}"

if [ "$KEEP_BASE" = "1" ]; then
  echo "삭제 대상: ${VMS[*]} (베이스 이미지는 유지)"
else
  echo "삭제 대상: ${VMS[*]} + $BASE"
fi
read -r -p "VM 안의 파일도 전부 사라짐. 진행하려면 yes 입력: " ans
[ "$ans" = "yes" ] || { echo "취소함"; exit 0; }

sudo -v

for vm in "${VMS[@]}"; do
  if ! sudo virsh dominfo "$vm" &>/dev/null; then
    echo "$vm 없음 → 건너뜀"
    continue
  fi

  # 접속 기록(known_hosts)에서 이 VM의 IP 제거
  for ip in $(sudo virsh domifaddr "$vm" 2>/dev/null | awk '/ipv4/ {split($4,a,"/"); print a[1]}'); do
    ssh-keygen -R "$ip" >/dev/null 2>&1 || true
  done

  sudo virsh destroy "$vm" >/dev/null 2>&1 || true          # 실행 중이면 정지
  sudo virsh undefine "$vm" --remove-all-storage >/dev/null  # 정의 + VM 디스크 삭제
  echo "$vm 삭제 완료"
done

if [ "$KEEP_BASE" != "1" ]; then
  sudo rm -f "$BASE" && echo "베이스 이미지 삭제 완료"
fi
rm -f "$HOME/.ssh/known_hosts.old"   # ssh-keygen -R 이 남기는 백업 파일

echo
echo "남은 VM 확인:"
sudo virsh list --all
echo "이미지 폴더 확인:"
sudo ls -la "$IMG_DIR"
