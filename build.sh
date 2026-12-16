#!/usr/bin/env bash
# Збирання snow. Потрібні лише gcc і dev-пакети x11, xext, xrender (у Mint зазвичай уже встановлені).
cd "$(dirname "$0")" || exit 1
set -e
${CC:-cc} -O2 -Wall -Wextra -std=gnu11 -o snow snow.c -lX11 -lXext -lXrender -lm
echo "Зібрано: $(pwd)/snow ($(stat -c %s snow) байт)"
