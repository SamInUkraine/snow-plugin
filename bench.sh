#!/usr/bin/env bash
# Серия замеров: откуда берётся нагрузка на Cinnamon и Xorg.
# Базовый уровень 10 с, затем 5 конфигураций по 15 с. Всего около 2 минут.
# Результат: bench.txt рядом со скриптом. Не трогайте мышь и окна во время замера.

cd "$(dirname "$0")" || exit 1
OUT=bench.txt
HZ=$(getconf CLK_TCK)
SEC=15
CONFIGS=("-n 300 -f 30" "-n 300 -f 20" "-n 300 -f 15" "-n 1 -f 30" "-n 1000 -f 30")

[ -x ./snow ] || { echo "Сначала соберите: bash build.sh"; exit 1; }
pgrep -x snow >/dev/null && { echo "snow уже запущен. Остановите его (pkill -x snow) и повторите."; exit 1; }

CIN=$(pgrep -x cinnamon | head -n1)
XORG=$(pgrep -x Xorg | head -n1)
ticks() { awk '{sub(/.*\) /, ""); print $12 + $13}' "/proc/$1/stat" 2>/dev/null; }
pct() { awk -v a="$1" -v b="$2" -v hz="$HZ" -v s="$3" 'BEGIN { printf "%6.2f", (b - a) / hz / s * 100 }'; }

{
  echo "Серия замеров $(date '+%F %T'). CPU в % одного ядра."
  printf '%-18s %8s %9s %8s %8s\n' "конфигурация" "snow" "cinnamon" "Xorg" "сумма"
} > "$OUT"

echo "Базовый уровень (10 с)..."
c0=$(ticks "$CIN"); x0=$(ticks "$XORG"); sleep 10
c1=$(ticks "$CIN"); x1=$(ticks "$XORG")
printf '%-18s %8s %9s %8s %8s\n' "без снега" "-" "$(pct "$c0" "$c1" 10)" "$(pct "$x0" "$x1" 10)" \
  "$(pct "$((c0 + x0))" "$((c1 + x1))" 10)" >> "$OUT"

for cfg in "${CONFIGS[@]}"; do
  echo "Замер: $cfg ($SEC с)..."
  # shellcheck disable=SC2086
  ./snow -w $cfg &
  P=$!
  sleep 3
  if ! kill -0 "$P" 2>/dev/null; then echo "snow не запустился ($cfg)" | tee -a "$OUT"; continue; fi
  s0=$(ticks "$P"); c0=$(ticks "$CIN"); x0=$(ticks "$XORG"); sleep "$SEC"
  s1=$(ticks "$P"); c1=$(ticks "$CIN"); x1=$(ticks "$XORG")
  printf '%-18s %8s %9s %8s %8s\n' "$cfg" "$(pct "$s0" "$s1" "$SEC")" "$(pct "$c0" "$c1" "$SEC")" \
    "$(pct "$x0" "$x1" "$SEC")" "$(pct "$((s0 + c0 + x0))" "$((s1 + c1 + x1))" "$SEC")" >> "$OUT"
  kill "$P" 2>/dev/null; wait "$P" 2>/dev/null
  sleep 2
done

echo
cat "$OUT"
echo
echo "Сохранено в $(pwd)/$OUT"
