#!/usr/bin/env bash
# Полный откат новогоднего оформления: возвращает исходные темы и иконку меню.
#
#   bash xmas-revert.sh          вернуть настройки, копии тем оставить на диске
#   bash xmas-revert.sh --purge  вернуть настройки и удалить копии и иконку

set -u
STATE="$HOME/.config/snow-xmas"
MENU_CONF_DIR="${XMAS_MENU_CONF_DIR:-$HOME/.config/cinnamon/spices/menu@cinnamon.org}"

if [ ! -f "$STATE/backup.env" ]; then
  echo "Резервной записи нет ($STATE/backup.env): оформление не применялось или уже откатано."
  exit 0
fi
# shellcheck disable=SC1091
. "$STATE/backup.env"

gsettings set org.cinnamon.desktop.interface gtk-theme "$ORIG_GTK"
gsettings set org.cinnamon.theme name "$ORIG_CIN"
echo "Темы возвращены: $ORIG_GTK / $ORIG_CIN"

export XMAS_STATE="$STATE" XMAS_MENU_CONF_DIR="$MENU_CONF_DIR"
python3 - <<'PY'
import glob, json, os
state = os.environ["XMAS_STATE"]
for keep in glob.glob(os.path.join(state, "menu-*.json")):
    cf = os.path.join(os.environ["XMAS_MENU_CONF_DIR"], os.path.basename(keep)[len("menu-"):])
    if not os.path.isfile(cf):
        continue
    orig = json.load(open(keep, encoding="utf-8"))
    d = json.load(open(cf, encoding="utf-8"))
    if "menu-icon" in d:
        d["menu-icon"]["value"] = orig["menu-icon"]
    if "menu-custom" in d and orig.get("menu-custom") is not None:
        d["menu-custom"]["value"] = orig["menu-custom"]
    json.dump(d, open(cf, "w", encoding="utf-8"), indent=4, ensure_ascii=False)
    print("Иконка меню возвращена:", orig["menu-icon"])
PY

if [ "${1:-}" = "--purge" ]; then
  rm -rf "$HOME/.themes/$ORIG_GTK-Xmas" "$HOME/.themes/$ORIG_CIN-Xmas"
  rm -f "$HOME/.local/share/icons/xmas-menu.svg"
  rm -rf "$STATE"
  echo "Копии тем, иконка и резервная запись удалены."
else
  rm -f "$STATE/backup.env" "$STATE"/menu-*.json
  echo "Копии тем остались на диске. Удалить их можно так:"
  echo "  rm -rf ~/.themes/$ORIG_GTK-Xmas ~/.themes/$ORIG_CIN-Xmas ~/.local/share/icons/xmas-menu.svg"
fi
echo "Если панель не обновилась сама: Alt+F2, введите r, Enter."
