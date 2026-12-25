#!/usr/bin/env bash
# Один запуск: доставить недостающее и открыть GlaskiOS Control (сборка и запуск лаунчера).
#   ./run_control.sh          — окно
#   ./run_control.sh --run    — без окна: собрать и запустить
#   ./run_control.sh --print-env
set -euo pipefail
cd "$(dirname "$0")"

PKGS=()
command -v python3 >/dev/null 2>&1 || PKGS+=(python3)
python3 -c "import tkinter" >/dev/null 2>&1 || PKGS+=(python3-tk)
command -v cmake >/dev/null 2>&1 || PKGS+=(cmake)
command -v c++ >/dev/null 2>&1 || PKGS+=(build-essential)
command -v glslangValidator >/dev/null 2>&1 || PKGS+=(glslang-tools)
for p in libvulkan-dev libglfw3-dev libglm-dev libeigen3-dev libfreetype-dev \
         libavcodec-dev libavformat-dev libavutil-dev libswscale-dev \
         libopenal-dev libbullet-dev libpcl-dev libopencv-dev; do
    dpkg -s "$p" >/dev/null 2>&1 || PKGS+=("$p")
done

if [ "${#PKGS[@]}" -gt 0 ]; then
    echo "Не хватает: ${PKGS[*]}"
    echo "Ставлю (нужен пароль sudo)…"
    sudo apt-get update -y
    sudo apt-get install -y "${PKGS[@]}"
fi

exec python3 tools/glaski_control.py "$@"
