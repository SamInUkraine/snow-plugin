#!/usr/bin/env bash
# Замер потребления: snow, cinnamon и Xorg.
# 1) 10 с без снега (базовый уровень), 2) запуск ./snow, 3) 20 с со снегом.
# Результат: measure.txt рядом со скриптом. Ничего не устанавливает.
# Аргументы передаются в snow, например:  ./measure.sh -n 500 -f 30
# Замер паузы:  PAUSE=1 bash measure.sh  (снег запускается и сразу ставится на паузу)

cd "$(dirname "$0")" || exit 1
OUT=measure.txt
HZ=$(getconf CLK_TCK)
BASE_SEC=10
SNOW_SEC=20

[ -x ./snow ] || { echo "Сначала соберите: bash build.sh"; exit 1; }
if pgrep -x snow >/dev/null; then
  echo "snow уже запущен. Остановите его (pkill -x snow) и повторите."; exit 1
fi

ticks() { awk '{sub(/.*\) /, ""); print $12 + $13}' "/proc/$1/stat" 2>/dev/null; }
rss_mb() { awk '/^VmRSS:/ {printf "%.1f", $2 / 1024}' "/proc/$1/status" 2>/dev/null; }

# sample <секунды> <имя:pid>...  — средний CPU в % одного ядра и RSS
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
      printf '  %-9s (pid %s) процесс недоступен\n' "$name" "$pid"; continue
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
  echo "Замер $(date '+%F %T'), аргументы snow: ${*:-(по умолчанию)}"
  echo
  echo "Без снега, $BASE_SEC с:"
} > "$OUT"
echo "Замер без снега ($BASE_SEC с). Не трогайте мышь и окна..."
sample "$BASE_SEC" "${PROCS[@]}" >> "$OUT"

./snow "$@" &
SNOW=$!
sleep 2
[ -n "$PAUSE" ] && kill -USR1 "$SNOW"
sleep 1
if ! kill -0 "$SNOW" 2>/dev/null; then
  echo "snow не запустился" | tee -a "$OUT"; exit 1
fi

echo "Замер со снегом ($SNOW_SEC с). Не трогайте мышь и окна..."
{
  echo
  echo "Со снегом, $SNOW_SEC с:"
} >> "$OUT"
sample "$SNOW_SEC" "snow:$SNOW" "${PROCS[@]}" >> "$OUT"

STATE=$(xwininfo -name snow 2>/dev/null | awk -F': *' '/Map State/ {print $2}')
case "$STATE" in
  IsViewable) STATE="снег шёл" ;;
  IsUnMapped) STATE="ПАУЗА" ;;
  *) STATE="неизвестно" ;;
esac
{
  echo
  echo "Состояние в конце замера: $STATE"
  echo "snow: потоков $(awk '/^Threads:/ {print $2}' /proc/$SNOW/status), пробуждений за всё время: $(awk '/^voluntary_ctxt_switches:/ {print $2}' /proc/$SNOW/status)"
} >> "$OUT"

kill "$SNOW" 2>/dev/null
wait "$SNOW" 2>/dev/null

echo
cat "$OUT"
echo
echo "Сохранено в $(pwd)/$OUT"
