#!/usr/bin/env bash
# Удаление «живого снега».
#   bash uninstall.sh          остановить, убрать программу и автозапуск; конфиг оставить
#   bash uninstall.sh --purge  то же + удалить конфиг и журнал
# Новогоднее оформление откатывается отдельно: bash xmas-revert.sh --purge

pkill -x snow 2>/dev/null && echo "snow остановлен"
rm -f "$HOME/.local/bin/snow" "$HOME/.local/bin/snowctl" "$HOME/.config/autostart/snow.desktop"
echo "Удалены: ~/.local/bin/snow, ~/.local/bin/snowctl, ~/.config/autostart/snow.desktop"

if [ "${1:-}" = "--purge" ]; then
  rm -f "$HOME/.config/snow/snow.conf" "${XDG_CACHE_HOME:-$HOME/.cache}/snow.log"
  rmdir "$HOME/.config/snow" 2>/dev/null
  echo "Удалены конфиг и журнал."
else
  echo "Конфиг оставлен: ~/.config/snow/snow.conf"
fi

if [ -f "$HOME/.config/snow-xmas/backup.env" ]; then
  echo "Новогоднее оформление ещё включено. Откат: bash $(dirname "$(readlink -f "$0")")/xmas-revert.sh --purge"
fi
