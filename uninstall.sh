#!/usr/bin/env bash
#
# uninstall.sh — setup-rpi.sh 가 설치한 것을 되돌린다
#
# 기본으로 지우는 것 (setup-rpi.sh 만 만든 것, 항목마다 확인을 받는다):
#   1) ~/.bashrc 의 get_idf alias 한 줄 (지우기 전 ~/.bashrc 를 백업)
#   2) ModemManager 제외 udev 규칙 (/etc/udev/rules.d/99-iis3dwb-no-modemmanager.rules)
#   3) ESP-IDF v5.4.3 (~/esp/v5.4.3)
#   4) ESP-IDF 툴체인·파이썬 venv (~/.espressif) — 다른 ESP-IDF 가 남아 있으면 지우지 않는다
#
# 기본으로는 건드리지 않는 것 (다른 프로그램도 쓸 수 있어서 옵션으로만):
#   --dialout    사용자를 dialout 그룹에서 뺀다 (다른 시리얼 장치도 못 쓰게 된다)
#   --packages   이 프로젝트용 apt 패키지를 지운다. python3·pip·venv·git·wget·cmake·
#                라이브러리(libffi/libssl/libusb)는 시스템이 쓰므로 지우지 않는다.
#                apt 가 함께 지울 패키지 목록을 보여 주고 한 번 더 묻는다.
#
# 사용법:
#   ./uninstall.sh                  # 기본 (항목마다 확인)
#   ./uninstall.sh --dry-run        # 무엇을 지울지 보여 주기만 한다
#   ./uninstall.sh --all            # 기본 + --dialout + --packages
#   ./uninstall.sh -y               # 확인 없이 진행
#
# 지우지 않는 것: 이 프로젝트 폴더, 배포 패키지 install.sh 가 넣은 70-iis3dwb.rules
#
set -euo pipefail

IDF_VERSION="v5.4.3"
IDF_ROOT="$HOME/esp/$IDF_VERSION"          # setup-rpi.sh 의 IDF_DIR 의 부모
IDF_DIR="$IDF_ROOT/esp-idf"
ESPRESSIF_DIR="$HOME/.espressif"
UDEV_RULE="/etc/udev/rules.d/99-iis3dwb-no-modemmanager.rules"
BASHRC="$HOME/.bashrc"

# setup-rpi.sh 가 설치하는 패키지 중 지워도 시스템에 지장이 없는 것만
PROJECT_PKGS=(python3-tk python3-serial esptool flex bison gperf ninja-build ccache dfu-util)

DRY_RUN=0
ASSUME_YES=0
DO_DIALOUT=0
DO_PACKAGES=0

for arg in "$@"; do
  case "$arg" in
    -n|--dry-run) DRY_RUN=1 ;;
    -y|--yes)     ASSUME_YES=1 ;;
    --dialout)    DO_DIALOUT=1 ;;
    --packages)   DO_PACKAGES=1 ;;
    --all)        DO_DIALOUT=1; DO_PACKAGES=1 ;;
    -h|--help)    sed -n '2,24p' "$0"; exit 0 ;;
    *) echo "알 수 없는 옵션: $arg" >&2; exit 1 ;;
  esac
done

if [ "$(id -u)" -eq 0 ]; then
  echo "root 로 실행하지 마세요. 일반 사용자로 실행하면 필요한 곳에서만 sudo 를 씁니다." >&2
  echo "(root 로 돌리면 \$HOME 이 /root 가 되어 엉뚱한 곳을 찾습니다)" >&2
  exit 1
fi

# 확인 질문: 기본은 '아니오'. -y 면 묻지 않고 '예'.
confirm() {
  if [ $DRY_RUN -eq 1 ]; then return 0; fi
  if [ $ASSUME_YES -eq 1 ]; then return 0; fi
  local ans
  read -r -p "  $1 [y/N] " ans || ans=""
  [[ "$ans" =~ ^[Yy]([Ee][Ss])?$ ]]
}

# 실제 실행 / 미리보기
run() {
  if [ $DRY_RUN -eq 1 ]; then
    echo "  (미리보기) $*"
  else
    "$@"
  fi
}

# $HOME 아래의 정해진 경로만 지운다 — 변수가 비거나 엉뚱한 값이면 거부
safe_rm_home_dir() {
  local target="$1"
  case "$target" in
    "$HOME"/?*) ;;
    *) echo "  ✗ 안전장치: $HOME 밖의 경로는 지우지 않습니다: $target" >&2; return 1 ;;
  esac
  if [ -L "$target" ]; then
    run rm -f "$target"          # 링크면 링크만 (가리키는 곳은 두고)
  else
    run rm -rf "$target"
  fi
}

STEP_TOTAL=4
[ $DO_DIALOUT -eq 1 ] && STEP_TOTAL=$((STEP_TOTAL + 1))
[ $DO_PACKAGES -eq 1 ] && STEP_TOTAL=$((STEP_TOTAL + 1))
STEP=0
step() { STEP=$((STEP + 1)); echo "▶ [$STEP/$STEP_TOTAL] $1"; }
done_msg() { if [ $DRY_RUN -eq 0 ]; then echo "$1"; fi; }   # 미리보기에서는 '지웠습니다' 를 찍지 않는다

echo "======================================================"
echo " IIS3DWB 라즈베리파이 환경 제거"
echo "   대상 : 기본$([ $DO_DIALOUT -eq 1 ] && echo ' + dialout')$([ $DO_PACKAGES -eq 1 ] && echo ' + apt 패키지')"
[ $DRY_RUN -eq 1 ] && echo "   모드 : 미리보기 (아무것도 지우지 않음)"
echo "======================================================"

# ---- 1) get_idf alias ----
step "~/.bashrc 의 get_idf alias..."
ALIAS_RE="^alias get_idf='\. .*/esp/${IDF_VERSION}/esp-idf/export\.sh'\$"
if [ -f "$BASHRC" ] && grep -qE "$ALIAS_RE" "$BASHRC"; then
  grep -nE "$ALIAS_RE" "$BASHRC" | sed 's/^/    /'
  if confirm "이 줄을 지울까요?"; then
    BACKUP="$BASHRC.bak-uninstall-$(date +%Y%m%d-%H%M%S)"
    run cp -p "$BASHRC" "$BACKUP"
    if [ $DRY_RUN -eq 1 ]; then
      echo "  (미리보기) 위 줄을 ~/.bashrc 에서 삭제"
    else
      # 임시 파일에 쓰고 내용만 덮어써서 권한·소유자·링크를 그대로 둔다
      TMP="$(mktemp)"
      grep -vE "$ALIAS_RE" "$BASHRC" > "$TMP" || true
      cat "$TMP" > "$BASHRC"
      rm -f "$TMP"
      echo "  ✓ 지웠습니다 (백업: $BACKUP)"
      echo "  ※ 열려 있는 터미널에는 alias 가 남아 있습니다. 새 터미널부터 적용됩니다."
    fi
  else
    echo "  건너뜀"
  fi
elif [ -f "$BASHRC" ] && grep -q "alias get_idf=" "$BASHRC"; then
  echo "  get_idf alias 가 있지만 setup-rpi.sh 가 넣은 형태가 아닙니다 (손대지 않음):"
  grep -n "alias get_idf=" "$BASHRC" | sed 's/^/    /'
else
  echo "  없음 (건너뜀)"
fi

# ---- 2) ModemManager 제외 udev 규칙 ----
step "ModemManager 제외 udev 규칙..."
if [ -f "$UDEV_RULE" ]; then
  echo "    $UDEV_RULE"
  echo "  ⚠ 지우면 ModemManager 가 센서 USB 시리얼을 건드려 esptool 쓰기가 멈추는 문제가"
  echo "    다시 생길 수 있습니다 (이 RPi 에서 센서 작업을 계속한다면 두는 것을 권합니다)."
  if confirm "규칙을 지울까요?"; then
    run sudo rm -f "$UDEV_RULE"
    run sudo udevadm control --reload-rules
    run sudo udevadm trigger --subsystem-match=tty --subsystem-match=usb
    done_msg "  ✓ 지웠습니다"
  else
    echo "  건너뜀"
  fi
else
  echo "  없음 (건너뜀)"
fi

# ---- 3) ESP-IDF ----
step "ESP-IDF $IDF_VERSION ($IDF_ROOT)..."
if [ -e "$IDF_ROOT" ]; then
  echo "    크기: $(du -sh "$IDF_ROOT" 2>/dev/null | cut -f1)"
  if [ -d "$IDF_DIR/.git" ] && [ -n "$(git -C "$IDF_DIR" status --porcelain 2>/dev/null | head -1)" ]; then
    echo "  ⚠ ESP-IDF 폴더 안에 고친 파일이 있습니다 (git status 로 확인 가능). 지우면 사라집니다."
  fi
  if confirm "ESP-IDF $IDF_VERSION 을 지울까요? (펌웨어를 다시 빌드하려면 setup-rpi.sh 를 다시 돌려야 합니다)"; then
    safe_rm_home_dir "$IDF_ROOT"
    # ~/esp 가 비었으면 함께 정리
    if [ $DRY_RUN -eq 0 ] && [ -d "$HOME/esp" ] && [ -z "$(ls -A "$HOME/esp")" ]; then
      rmdir "$HOME/esp"
    fi
    done_msg "  ✓ 지웠습니다"
  else
    echo "  건너뜀"
  fi
else
  echo "  없음 (건너뜀)"
fi

# ---- 4) ~/.espressif ----
step "ESP-IDF 툴체인·파이썬 venv ($ESPRESSIF_DIR)..."
if [ -e "$ESPRESSIF_DIR" ]; then
  # 다른 ESP-IDF 가 아직 쓰고 있는지: idf-env.json 에 등록된 설치 중 우리 것이 아니면서 폴더가 남아 있는 것
  OTHERS=""
  if [ -f "$ESPRESSIF_DIR/idf-env.json" ] && command -v python3 >/dev/null 2>&1; then
    OTHERS="$(python3 - "$ESPRESSIF_DIR/idf-env.json" "$IDF_DIR" <<'PY' || true
import json, os, sys
try:
    data = json.load(open(sys.argv[1]))
except Exception:
    sys.exit(0)
mine = os.path.realpath(sys.argv[2])
for info in (data.get("idfInstalled") or {}).values():
    p = info.get("path") or ""
    if p and os.path.realpath(p) != mine and os.path.isdir(p):
        print(p)
PY
)"
  fi
  # 3단계에서 ESP-IDF 를 남겨 두었다면 툴체인도 남겨야 한다
  if [ -d "$IDF_DIR" ] && [ $DRY_RUN -eq 0 ]; then
    OTHERS="${OTHERS:+$OTHERS
}$IDF_DIR (3단계에서 남겨 둠)"
  fi
  if [ -n "$OTHERS" ]; then
    echo "  다른 ESP-IDF 가 이 툴체인을 쓰고 있어 지우지 않습니다:"
    echo "$OTHERS" | sed 's/^/    /'
  else
    echo "    크기: $(du -sh "$ESPRESSIF_DIR" 2>/dev/null | cut -f1)"
    echo "  ※ VSCode ESP-IDF 확장도 이 폴더를 씁니다. 확장으로 빌드하려면 다시 설치해야 합니다."
    if confirm "$ESPRESSIF_DIR 를 지울까요?"; then
      safe_rm_home_dir "$ESPRESSIF_DIR"
      done_msg "  ✓ 지웠습니다"
    else
      echo "  건너뜀"
    fi
  fi
else
  echo "  없음 (건너뜀)"
fi

# ---- 5) dialout 그룹 (옵션) ----
if [ $DO_DIALOUT -eq 1 ]; then
  step "dialout 그룹..."
  if id -nG "$USER" | tr ' ' '\n' | grep -qx dialout; then
    echo "  ⚠ 빼면 이 사용자는 sudo 없이 시리얼 장치(/dev/ttyUSB*, ttyACM*)를 열 수 없습니다."
    if confirm "$USER 를 dialout 그룹에서 뺄까요?"; then
      run sudo gpasswd -d "$USER" dialout
      done_msg "  ✓ 뺐습니다. 재로그인(또는 재부팅) 후 적용됩니다."
    else
      echo "  건너뜀"
    fi
  else
    echo "  dialout 그룹에 속해 있지 않습니다 (건너뜀)"
  fi
fi

# ---- 6) apt 패키지 (옵션) ----
if [ $DO_PACKAGES -eq 1 ]; then
  step "apt 패키지..."
  INSTALLED=()
  for p in "${PROJECT_PKGS[@]}"; do
    if dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q "install ok installed"; then
      INSTALLED+=("$p")
    fi
  done
  if [ ${#INSTALLED[@]} -eq 0 ]; then
    echo "  지울 패키지가 없습니다 (건너뜀)"
  else
    echo "  대상: ${INSTALLED[*]}"
    echo "  ※ setup-rpi.sh 전부터 있던 패키지인지는 알 수 없습니다. 다른 프로그램이 쓰면 남겨 두세요."
    echo "  apt 가 함께 지울 패키지:"
    # 실제로 무엇이 같이 지워지는지 먼저 보여 준다 (python3-tk 를 쓰는 Thonny 등)
    apt-get -s remove "${INSTALLED[@]}" 2>/dev/null | sed -n 's/^Remv \([^ ]*\).*/    \1/p'
    if [ $DRY_RUN -eq 1 ]; then
      echo "  (미리보기) sudo apt-get remove ${INSTALLED[*]}"
    elif confirm "위 패키지를 지울까요?"; then
      if [ $ASSUME_YES -eq 1 ]; then
        sudo DEBIAN_FRONTEND=noninteractive apt-get remove -y "${INSTALLED[@]}"
      else
        sudo apt-get remove "${INSTALLED[@]}"     # apt 가 한 번 더 묻는다
      fi
      echo "  ✓ 지웠습니다. 남은 의존 패키지는 'sudo apt autoremove' 로 정리할 수 있습니다."
    else
      echo "  건너뜀"
    fi
  fi
fi

echo ""
echo "======================================================"
echo " 완료$([ $DRY_RUN -eq 1 ] && echo ' (미리보기 — 아무것도 지우지 않았습니다)')"
echo "======================================================"
echo "이 프로젝트 폴더와 배포 패키지가 넣은 /etc/udev/rules.d/70-iis3dwb.rules 는 그대로 둡니다."
echo "다시 설치하려면: ./setup-rpi.sh"
