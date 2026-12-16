#!/usr/bin/env bash
# Установка «живого снега» для текущего пользователя (root не нужен):
#   ~/.local/bin/snow, ~/.local/bin/snowctl
#   ~/.config/snow/snow.conf         (создаётся, если его ещё нет)
#   ~/.config/autostart/snow.desktop (автозапуск при входе в Cinnamon)
# Удаление: bash uninstall.sh

set -e
cd "$(dirname "$(readlink -f "$0")")"

bash build.sh

BIN="$HOME/.local/bin"
CONF="$HOME/.config/snow"
AUTO="$HOME/.config/autostart"
mkdir -p "$BIN" "$CONF" "$AUTO"

pkill -x snow 2>/dev/null && sleep 0.3 || true
install -m 755 snow "$BIN/snow"
install -m 755 snowctl "$BIN/snowctl"

if [ -f "$CONF/snow.conf" ]; then
  echo "Конфиг уже есть, не трогаю: $CONF/snow.conf"
else
  install -m 644 snow.conf.example "$CONF/snow.conf"
  echo "Создан конфиг: $CONF/snow.conf"
fi

cat > "$AUTO/snow.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Snow
Name[ru]=Живой снег
Comment[ru]=Снег на рабочем столе, который оседает на окнах
Exec=$BIN/snowctl start
OnlyShowIn=X-Cinnamon;
X-GNOME-Autostart-enabled=true
X-GNOME-Autostart-Delay=8
EOF
echo "Автозапуск: $AUTO/snow.desktop"

"$BIN/snowctl" start
echo
echo "Готово. Управление: $BIN/snowctl start|stop|restart|pause|cycle|status"
case ":$PATH:" in *":$BIN:"*) ;; *) echo "Папка $BIN появится в PATH после следующего входа в систему; до тех пор вызывайте snowctl по полному пути." ;; esac
