#!/usr/bin/env bash
# Замір споживання: snow, cinnamon і Xorg.
# 1) 10 с без снігу (базовий рівень), 2) запуск ./snow, 3) 20 с зі снігом.
# Результат: measure.txt поруч зі скриптом. Нічого не встановлює.
# Аргументи передаються в snow, наприклад:  ./measure.sh -n 500 -f 30
# Замір паузи:  PAUSE=1 bash measure.sh  (сніг запускається й одразу ставиться на паузу)

cd "$(dirname "$0")" || exit 1
OUT=measure.txt
HZ=$(getconf CLK_TCK)
BASE_SEC=10
SNOW_SEC=20

[ -x ./snow ] || { echo "Спершу зберіть: bash build.sh"; exit 1; }
if pgrep -x snow >/dev/null; then
  echo "snow вже запущено. Зупиніть його (pkill -x snow) і повторіть."; exit 1
fi

ticks() { awk '{sub(/.*\) /, ""); print $12 + $13}' "/proc/$1/stat" 2>/dev/null; }
rss_mb() { awk '/^VmRSS:/ {printf "%.1f", $2 / 1024}' "/proc/$1/status" 2>/dev/null; }

# sample <секунди> <ім'я:pid>...  — середній CPU у % одного ядра і RSS
sample() {
  local sec=$1; shift
  local -A t0
  local p
  for p in "$@"; do t0[$p]=$(ticks "${p#*:}"); done
  sleep "$sec"
  for p in "$@"; do
    local pid=${p#*:} name=${p%%:*} t1
    t1=$(ticks "$pid")
    if [ -z "$t1" ] || [ -z "${t0[$p]}" ]; then
      printf '  %-9s (pid %s) процес недоступний\n' "$name" "$pid"; continue
    fi
    awk -v n="$name" -v pid="$pid" -v a="${t0[$p]}" -v b="$t1" -v hz="$HZ" -v s="$sec" -v rss="$(rss_mb "$pid")" \
      'BEGIN { printf "  %-9s (pid %s)  CPU %5.2f %% ядра   RSS %6s МБ\n", n, pid, (b - a) / hz / s * 100, rss }'
  done
}

CIN=$(pgrep -x cinnamon | head -n1)
XORG=$(pgrep -x Xorg | head -n1)
PROCS=()
[ -n "$CIN" ] && PROCS+=("cinnamon:$CIN")
[ -n "$XORG" ] && PROCS+=("Xorg:$XORG")

{
  echo "Замір $(date '+%F %T'), аргументи snow: ${*:-(за замовчуванням)}"
  echo
  echo "Без снігу, $BASE_SEC с:"
} > "$OUT"
echo "Замір без снігу ($BASE_SEC с). Не чіпайте мишу й вікна..."
sample "$BASE_SEC" "${PROCS[@]}" >> "$OUT"

./snow "$@" &
SNOW=$!
sleep 2
[ -n "$PAUSE" ] && kill -USR1 "$SNOW"
sleep 1
if ! kill -0 "$SNOW" 2>/dev/null; then
  echo "snow не запустився" | tee -a "$OUT"; exit 1
fi

echo "Замір зі снігом ($SNOW_SEC с). Не чіпайте мишу й вікна..."
{
  echo
  echo "Зі снігом, $SNOW_SEC с:"
} >> "$OUT"
sample "$SNOW_SEC" "snow:$SNOW" "${PROCS[@]}" >> "$OUT"

STATE=$(xwininfo -name snow 2>/dev/null | awk -F': *' '/Map State/ {print $2}')
case "$STATE" in
  IsViewable) STATE="сніг ішов" ;;
  IsUnMapped) STATE="ПАУЗА" ;;
  *) STATE="невідомо" ;;
esac
{
  echo
  echo "Стан наприкінці заміру: $STATE"
  echo "snow: потоків $(awk '/^Threads:/ {print $2}' /proc/$SNOW/status), пробуджень за весь час: $(awk '/^voluntary_ctxt_switches:/ {print $2}' /proc/$SNOW/status)"
} >> "$OUT"

kill "$SNOW" 2>/dev/null
wait "$SNOW" 2>/dev/null

echo
cat "$OUT"
echo
echo "Збережено в $(pwd)/$OUT"
