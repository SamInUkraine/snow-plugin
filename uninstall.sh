#!/usr/bin/env bash
# Видалення «живого снігу».
#   bash uninstall.sh          зупинити, прибрати програму й автозапуск; конфіг лишити
#   bash uninstall.sh --purge  те саме + видалити конфіг і журнал
# Новорічне оформлення відкочується окремо: bash xmas-revert.sh --purge

pkill -x snow 2>/dev/null && echo "snow зупинено"
rm -f "$HOME/.local/bin/snow" "$HOME/.local/bin/snowctl" "$HOME/.config/autostart/snow.desktop"
echo "Видалено: ~/.local/bin/snow, ~/.local/bin/snowctl, ~/.config/autostart/snow.desktop"

if [ "${1:-}" = "--purge" ]; then
  rm -f "$HOME/.config/snow/snow.conf" "${XDG_CACHE_HOME:-$HOME/.cache}/snow.log"
  rmdir "$HOME/.config/snow" 2>/dev/null
  echo "Видалено конфіг і журнал."
else
  echo "Конфіг лишено: ~/.config/snow/snow.conf"
fi

if [ -f "$HOME/.config/snow-xmas/backup.env" ]; then
  echo "Новорічне оформлення ще ввімкнено. Відкат: bash $(dirname "$(readlink -f "$0")")/xmas-revert.sh --purge"
fi
