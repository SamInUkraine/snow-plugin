#!/usr/bin/env bash
# Встановлення «живого снігу» для поточного користувача (root не потрібен):
#   ~/.local/bin/snow, ~/.local/bin/snowctl
#   ~/.config/snow/snow.conf         (створюється, якщо його ще немає)
#   ~/.config/autostart/snow.desktop (автозапуск під час входу в Cinnamon)
# Видалення: bash uninstall.sh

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
  echo "Конфіг уже є, не чіпаю: $CONF/snow.conf"
else
  install -m 644 snow.conf.example "$CONF/snow.conf"
  echo "Створено конфіг: $CONF/snow.conf"
fi

cat > "$AUTO/snow.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Snow
Name[uk]=Живий сніг
Comment[uk]=Сніг на робочому столі, який осідає на вікнах
Exec=$BIN/snowctl start
OnlyShowIn=X-Cinnamon;
X-GNOME-Autostart-enabled=true
X-GNOME-Autostart-Delay=8
EOF
echo "Автозапуск: $AUTO/snow.desktop"

"$BIN/snowctl" start
echo
echo "Готово. Керування: $BIN/snowctl start|stop|restart|pause|cycle|status"
case ":$PATH:" in *":$BIN:"*) ;; *) echo "Папка $BIN з'явиться в PATH після наступного входу в систему; до того викликайте snowctl за повним шляхом." ;; esac
