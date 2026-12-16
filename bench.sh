#!/usr/bin/env bash
# Серія замірів: звідки береться навантаження на Cinnamon і Xorg.
# Базовий рівень 10 с, потім 5 конфігурацій по 15 с. Разом близько 2 хвилин.
# Результат: bench.txt поруч зі скриптом. Не чіпайте мишу й вікна під час заміру.

cd "$(dirname "$0")" || exit 1
OUT=bench.txt
HZ=$(getconf CLK_TCK)
SEC=15
CONFIGS=("-n 300 -f 30" "-n 300 -f 20" "-n 300 -f 15" "-n 1 -f 30" "-n 1000 -f 30")

[ -x ./snow ] || { echo "Спершу зберіть: bash build.sh"; exit 1; }
pgrep -x snow >/dev/null && { echo "snow вже запущено. Зупиніть його (pkill -x snow) і повторіть."; exit 1; }

CIN=$(pgrep -x cinnamon | head -n1)
XORG=$(pgrep -x Xorg | head -n1)
ticks() { awk '{sub(/.*\) /, ""); print $12 + $13}' "/proc/$1/stat" 2>/dev/null; }
pct() { awk -v a="$1" -v b="$2" -v hz="$HZ" -v s="$3" 'BEGIN { printf "%6.2f", (b - a) / hz / s * 100 }'; }

{
  echo "Серія замірів $(date '+%F %T'). CPU у % одного ядра."
  printf '%-18s %8s %9s %8s %8s\n' "конфігурація" "snow" "cinnamon" "Xorg" "сума"
} > "$OUT"

echo "Базовий рівень (10 с)..."
c0=$(ticks "$CIN"); x0=$(ticks "$XORG"); sleep 10
c1=$(ticks "$CIN"); x1=$(ticks "$XORG")
printf '%-18s %8s %9s %8s %8s\n' "без снігу" "-" "$(pct "$c0" "$c1" 10)" "$(pct "$x0" "$x1" 10)" \
  "$(pct "$((c0 + x0))" "$((c1 + x1))" 10)" >> "$OUT"

for cfg in "${CONFIGS[@]}"; do
  echo "Замір: $cfg ($SEC с)..."
  # shellcheck disable=SC2086
  ./snow -w $cfg &
  P=$!
  sleep 3
  if ! kill -0 "$P" 2>/dev/null; then echo "snow не запустився ($cfg)" | tee -a "$OUT"; continue; fi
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
echo "Збережено в $(pwd)/$OUT"
