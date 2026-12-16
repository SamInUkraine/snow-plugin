#!/usr/bin/env bash
# Сборка snow. Нужны только gcc и dev-пакеты x11, xext, xrender (уже установлены).
cd "$(dirname "$0")" || exit 1
set -e
${CC:-cc} -O2 -Wall -Wextra -std=gnu11 -o snow snow.c -lX11 -lXext -lXrender -lm
echo "Собрано: $(pwd)/snow ($(stat -c %s snow) байт)"
