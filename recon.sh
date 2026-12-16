#!/usr/bin/env bash
# Этап 0: разведка окружения для проекта «живой снег».
# Только читает информацию, ничего не меняет и ничего не устанавливает.
# Результат: recon.txt рядом со скриптом.

cd "$(dirname "$0")" || exit 1
OUT=recon.txt

sec() { printf '\n===== %s =====\n' "$1"; }
run() { printf '$ %s\n' "$*"; "$@" 2>&1 || echo "[код возврата $?]"; }
have() { command -v "$1" >/dev/null 2>&1; }

{
sec "Сессия"
echo "XDG_SESSION_TYPE=$XDG_SESSION_TYPE"
echo "XDG_CURRENT_DESKTOP=$XDG_CURRENT_DESKTOP"
echo "DESKTOP_SESSION=$DESKTOP_SESSION"
echo "DISPLAY=$DISPLAY"
echo "WAYLAND_DISPLAY=$WAYLAND_DISPLAY"

sec "Система"
grep -E '^(NAME|VERSION|UBUNTU_CODENAME)=' /etc/os-release 2>/dev/null
[ -f /etc/linuxmint/info ] && cat /etc/linuxmint/info
run uname -r
run nproc
run free -m

sec "Cinnamon / Muffin"
have cinnamon && run cinnamon --version
have muffin && run muffin --version
run xprop -root _NET_SUPPORTING_WM_CHECK _NET_NUMBER_OF_DESKTOPS _NET_CURRENT_DESKTOP _NET_WORKAREA _NET_DESKTOP_GEOMETRY
echo "-- нужные атомы в _NET_SUPPORTED:"
xprop -root _NET_SUPPORTED 2>/dev/null | tr ',' '\n' | tr -d ' ' \
  | grep -E '^_NET_(CLIENT_LIST_STACKING|FRAME_EXTENTS|WM_STATE_(FULLSCREEN|MAXIMIZED_VERT|MAXIMIZED_HORZ|HIDDEN)|ACTIVE_WINDOW|WM_WINDOW_TYPE_DOCK)$|^_GTK_FRAME_EXTENTS$'

sec "X-сервер и расширения"
if have xdpyinfo; then
  xdpyinfo 2>/dev/null | grep -E 'vendor string|vendor release|X.Org version|dimensions|resolution|depth of root'
  echo "-- расширения:"
  xdpyinfo 2>/dev/null | grep -E '^\s+(Composite|SHAPE|RENDER|XFIXES|XInputExtension|DAMAGE|DOUBLE-BUFFER|Present|RANDR|MIT-SHM|GLX|NV-GLX)\s*$'
else
  echo "xdpyinfo не найден (пакет x11-utils)"
fi
have xrandr && xrandr --current 2>/dev/null | grep -E ' connected|\*'

sec "Графика"
lsmod 2>/dev/null | grep -E '^(nvidia|nouveau|i915)' | awk '{print $1}'
have nvidia-smi && run nvidia-smi --query-gpu=name,driver_version,memory.used,memory.total --format=csv
have prime-select && run prime-select query
if have glxinfo; then glxinfo -B 2>/dev/null | grep -E 'OpenGL (vendor|renderer|version)|direct rendering'; else echo "glxinfo не найден (пакет mesa-utils)"; fi

sec "Темы"
for k in \
  "org.cinnamon.desktop.wm.preferences theme" \
  "org.cinnamon.desktop.wm.preferences button-layout" \
  "org.cinnamon.desktop.interface gtk-theme" \
  "org.cinnamon.desktop.interface icon-theme" \
  "org.cinnamon.desktop.interface cursor-theme" \
  "org.cinnamon.desktop.interface scaling-factor" \
  "org.cinnamon.theme name" \
  "org.x.apps.portal color-scheme" \
  "org.cinnamon panels-enabled" \
  "org.cinnamon panels-height" \
  "org.cinnamon enabled-applets"; do
  printf '%s = ' "$k"; gsettings get $k 2>&1
done

echo "-- где лежат текущие темы и что в них есть:"
for key in "org.cinnamon.desktop.wm.preferences theme" "org.cinnamon.desktop.interface gtk-theme" "org.cinnamon.theme name"; do
  t=$(gsettings get $key 2>/dev/null | tr -d "'")
  [ -z "$t" ] && continue
  for base in "$HOME/.themes" "$HOME/.local/share/themes" /usr/share/themes; do
    if [ -d "$base/$t" ]; then
      echo "$base/$t: $(ls "$base/$t" | tr '\n' ' ')"
    fi
  done
done
echo "-- свои темы и иконки пользователя:"
ls -d "$HOME"/.themes/* "$HOME"/.local/share/themes/* "$HOME"/.local/share/icons/* "$HOME"/.icons/* 2>/dev/null

sec "Апплет меню"
for d in "$HOME/.config/cinnamon/spices/menu@cinnamon.org" "$HOME/.cinnamon/configs/menu@cinnamon.org"; do
  [ -d "$d" ] || continue
  for f in "$d"/*.json; do
    echo "-- $f"
    if have python3; then
      python3 - "$f" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
for k, v in d.items():
    if any(s in k for s in ("icon", "label", "custom")):
        print(" ", k, "=", v.get("value") if isinstance(v, dict) else v)
PY
    else
      grep -E -A3 '"(menu-icon|menu-custom|menu-icon-custom|menu-icon-size|menu-label)"' "$f"
    fi
  done
done

sec "Окна сейчас (только класс, тип, состояние и рамки; заголовки не читаются)"
ids=$(xprop -root _NET_CLIENT_LIST_STACKING 2>/dev/null | sed 's/.*# //' | tr ',' ' ')
n=0
for id in $ids; do
  n=$((n+1)); [ $n -gt 12 ] && break
  echo "-- $id"
  xprop -id "$id" WM_CLASS _NET_WM_WINDOW_TYPE _NET_WM_STATE _NET_FRAME_EXTENTS _GTK_FRAME_EXTENTS _NET_WM_DESKTOP 2>/dev/null | sed 's/^/   /'
done

sec "Инструменты сборки"
for t in gcc cc clang make pkg-config meson ninja cargo rustc pidstat perf xdotool; do
  if have $t; then printf '%-11s %s\n' "$t" "$($t --version 2>&1 | head -n1)"; else printf '%-11s НЕТ\n' "$t"; fi
done
echo "-- dev-библиотеки (pkg-config):"
if have pkg-config; then
  for p in x11 xext xfixes xrender xcomposite xi xrandr xdamage cairo xcb xcb-shape xcb-xfixes xcb-render xcb-xinput xcb-ewmh gl egl; do
    if pkg-config --exists $p 2>/dev/null; then printf '%-12s %s\n' "$p" "$(pkg-config --modversion $p)"; else printf '%-12s НЕТ\n' "$p"; fi
  done
fi

sec "Фоновая нагрузка (5 секунд, для сравнения с будущими замерами)"
if have pidstat; then
  pids=$(pgrep -d, -x 'cinnamon|Xorg' 2>/dev/null)
  [ -n "$pids" ] && pidstat -u -r -p "$pids" 1 5 | tail -n 8
else
  top -b -n 2 -d 2 | grep -E 'cinnamon|Xorg' | tail -n 4
fi
} > "$OUT" 2>&1

echo "Готово: $(pwd)/$OUT"
