#!/usr/bin/env bash
# Новорічне оформлення: снігові шапочки на кнопках вікон, паморозь і бурульки
# на панелі, ковпак на іконці меню. Працює на КОПІЇ вашої теми в ~/.themes; у /usr нічого
# не змінюється. Відкат: bash xmas-revert.sh
#
# Запуск:  bash xmas-theme.sh

set -u
STATE="$HOME/.config/snow-xmas"
ICON_DIR="$HOME/.local/share/icons"
THEME_DIRS="${XMAS_THEME_DIRS:-$HOME/.themes:$HOME/.local/share/themes:/usr/share/themes}"
ICON_DIRS="${XMAS_ICON_DIRS:-$HOME/.local/share/icons:$HOME/.icons:/usr/share/icons}"
MENU_CONF_DIR="${XMAS_MENU_CONF_DIR:-$HOME/.config/cinnamon/spices/menu@cinnamon.org}"

command -v python3 >/dev/null || { echo "Потрібен python3"; exit 1; }
command -v gsettings >/dev/null || { echo "Потрібен gsettings"; exit 1; }

unq() { tr -d "'"; }
CUR_GTK=$(gsettings get org.cinnamon.desktop.interface gtk-theme | unq)
CUR_CIN=$(gsettings get org.cinnamon.theme name | unq)
CUR_ICONS=$(gsettings get org.cinnamon.desktop.interface icon-theme | unq)

mkdir -p "$STATE" "$ICON_DIR" "$HOME/.themes"

# Початкові теми запам'ятовуємо один раз: повторний запуск не затирає резервний запис.
if [ -f "$STATE/backup.env" ]; then
  # shellcheck disable=SC1091
  . "$STATE/backup.env"
  echo "Оформлення вже застосовувалося, перезбираю з початкових тем: $ORIG_GTK / $ORIG_CIN"
else
  ORIG_GTK=$CUR_GTK
  ORIG_CIN=$CUR_CIN
  case "$ORIG_GTK$ORIG_CIN" in *-Xmas*)
    echo "Поточна тема вже закінчується на -Xmas, а резервного запису немає. Поверніть звичайну тему й повторіть."; exit 1 ;;
  esac
  {
    printf 'ORIG_GTK=%q\n' "$ORIG_GTK"
    printf 'ORIG_CIN=%q\n' "$ORIG_CIN"
  } > "$STATE/backup.env"
fi

find_theme() {  # find_theme <ім'я> <підпапка> → шлях до теми
  local IFS=:
  for d in $THEME_DIRS; do
    [ -d "$d/$1/$2" ] && { echo "$d/$1"; return 0; }
  done
  return 1
}

SRC_GTK=$(find_theme "$ORIG_GTK" gtk-3.0) || { echo "Не знайшов тему GTK '$ORIG_GTK'"; exit 1; }
SRC_CIN=$(find_theme "$ORIG_CIN" cinnamon) || { echo "Не знайшов тему Cinnamon '$ORIG_CIN'"; exit 1; }
NEW_GTK="$ORIG_GTK-Xmas"
NEW_CIN="$ORIG_CIN-Xmas"

echo "Копіюю $SRC_GTK → ~/.themes/$NEW_GTK"
rm -rf "$HOME/.themes/$NEW_GTK"
cp -r "$SRC_GTK" "$HOME/.themes/$NEW_GTK"
if [ "$NEW_CIN" != "$NEW_GTK" ]; then
  echo "Копіюю $SRC_CIN → ~/.themes/$NEW_CIN"
  rm -rf "$HOME/.themes/$NEW_CIN"
  cp -r "$SRC_CIN" "$HOME/.themes/$NEW_CIN"
fi

export XMAS_GTK_DIR="$HOME/.themes/$NEW_GTK" XMAS_CIN_DIR="$HOME/.themes/$NEW_CIN"
export XMAS_NEW_GTK="$NEW_GTK" XMAS_NEW_CIN="$NEW_CIN" XMAS_ORIG_GTK="$ORIG_GTK" XMAS_ORIG_CIN="$ORIG_CIN"
export XMAS_ICON_DIR="$ICON_DIR" XMAS_ICON_DIRS="$ICON_DIRS" XMAS_CUR_ICONS="$CUR_ICONS"
export XMAS_MENU_CONF_DIR="$MENU_CONF_DIR" XMAS_STATE="$STATE"
# Розмір панелі: ширина екрана й висота з налаштувань Cinnamon.
XMAS_PANEL_W=$(xdpyinfo 2>/dev/null | sed -n 's/.*dimensions: *\([0-9]*\)x.*/\1/p' | head -n1)
XMAS_PANEL_H=$(gsettings get org.cinnamon panels-height 2>/dev/null | sed -n "s/.*:\([0-9]*\)'.*/\1/p" | head -n1)
export XMAS_PANEL_W="${XMAS_PANEL_W:-1920}" XMAS_PANEL_H="${XMAS_PANEL_H:-40}"

python3 - <<'PY' || { echo "Помилка під час збирання теми, налаштування не змінено."; exit 1; }
import glob, json, os, re, sys

gtk_dir  = os.environ["XMAS_GTK_DIR"]
cin_dir  = os.environ["XMAS_CIN_DIR"]
state    = os.environ["XMAS_STATE"]
icon_dir = os.environ["XMAS_ICON_DIR"]

SNOW = "#e9eef4"          # приглушений білий, як сніг в оверлеї

# ---------- 1. Кнопки вікон (GTK 3: і рамки Muffin, і заголовки застосунків) ----------
# Картинки 18×18 — того самого розміру, що кружечок кнопки в темі.
CAPS = {
    # шапочка по верхній дузі кружечка «закрити»
    "close": '<path d="M2.67 2.6 A9 9 0 0 1 15.33 2.6 Q14.5 3.9 13.3 3.1 Q12.2 2.4 11.1 3.2 '
             'Q10 4.1 8.9 3.2 Q7.8 2.4 6.7 3.2 Q5.6 4 4.5 3.1 Q3.5 2.5 2.67 2.6 Z"/>',
    # сніг на верхньому боці квадратика «розгорнути»
    "maximize": '<path d="M4.5 5 Q4.4 3.7 6 3.8 Q7 3 8.4 3.6 Q9.6 2.9 11 3.6 Q12.5 3.3 13.2 4 Q13.7 4.4 13.5 5 Z"/>',
    # маленький замет на рисочці «згорнути»
    "minimize": '<path d="M5.6 11 Q5.8 9.9 7 10 Q8 9.2 9.3 9.8 Q10.6 9.4 11.6 10.1 Q12.5 10.3 12.4 11 Z"/>',
}

def gtk3_block(css):
    """Правила, що додають шапочку поверх рідного фону кнопки в кожному стані."""
    def bg(sel):
        m = re.search(re.escape(sel) + r"\s*\{[^}]*?background-image:\s*([^;]+);", css)
        return m.group(1).strip() if m else None

    out = ["", "/* === Xmas: снігові шапочки на кнопках вікон === */"]
    def rule(kind, state, under):
        sel = "headerbar button.titlebutton.%s%s,\n.titlebar button.titlebutton.%s%s" % (kind, state, kind, state)
        img = 'url("assets/xmas-cap-%s.svg")' % kind
        out.append("%s {\n  background-image: %s%s; }" % (sel, img, ", " + under if under else ""))

    close = {s: bg(".titlebar button.titlebutton.close" + s) for s in ("", ":backdrop", ":hover", ":active")}
    if not close[""]:
        return None
    for s, under in close.items():
        if under: rule("close", s, under)
    hover  = bg(".titlebar button.titlebutton.minimize:hover:backdrop")
    active = bg(".titlebar button.titlebutton.minimize:active:backdrop")
    for kind in ("maximize", "minimize"):
        rule(kind, "", None)
        rule(kind, ":backdrop", None)
        if hover:
            rule(kind, ":hover", hover); rule(kind, ":hover:backdrop", hover)
        if active:
            rule(kind, ":active", active); rule(kind, ":active:backdrop", active)
    return "\n".join(out) + "\n"

done_buttons = False
g3 = os.path.join(gtk_dir, "gtk-3.0")
for name in ("gtk.css", "gtk-dark.css"):
    p = os.path.join(g3, name)
    if not os.path.isfile(p):
        continue
    css = open(p, encoding="utf-8").read()
    block = gtk3_block(css)
    if block is None:
        print("  ! у %s не знайшов правил кнопок вікон, пропускаю" % name)
        continue
    open(p, "a", encoding="utf-8").write(block)
    done_buttons = True
if done_buttons:
    os.makedirs(os.path.join(g3, "assets"), exist_ok=True)
    for kind, path in CAPS.items():
        svg = ('<svg xmlns="http://www.w3.org/2000/svg" width="18" height="18" viewBox="0 0 18 18">'
               '<g fill="%s" fill-opacity="0.92">%s</g></svg>\n' % (SNOW, path))
        open(os.path.join(g3, "assets", "xmas-cap-%s.svg" % kind), "w").write(svg)
    print("  кнопки вікон: шапочки додано")

# ---------- 2. index.theme ----------
for d, new, orig in ((gtk_dir, os.environ["XMAS_NEW_GTK"], os.environ["XMAS_ORIG_GTK"]),
                     (cin_dir, os.environ["XMAS_NEW_CIN"], os.environ["XMAS_ORIG_CIN"])):
    p = os.path.join(d, "index.theme")
    if os.path.isfile(p):
        t = open(p, encoding="utf-8").read()
        t = re.sub(r"(?m)^Name=.*$", "Name=" + new, t)
        t = re.sub(r"(?m)^GtkTheme=.*$", "GtkTheme=" + os.environ["XMAS_NEW_GTK"], t)
        open(p, "w", encoding="utf-8").write(t)

# ---------- 3. Панель: паморозь і поодинокі бурульки по верхньому краю ----------
def icicles_svg(w, h):
    """Бурульки звисають із верхнього краю панелі. Розташування випадкове, але
    з постійним зерном: під час повторного запуску малюнок той самий."""
    import random
    rnd = random.Random(2027)
    parts, x = [], rnd.uniform(6, 30)
    while x < w - 6:
        for _ in range(rnd.choice((1, 1, 2, 3))):          # поодинокі та по дві-три
            wd = rnd.uniform(2.0, 4.2)
            ln = rnd.uniform(3.0, 9.5) if rnd.random() < 0.8 else rnd.uniform(9.5, 13.0)
            ln = min(ln, h * 0.34)
            op = rnd.uniform(0.38, 0.62)
            parts.append('<path d="M%.1f 0 L%.1f 0 L%.1f %.1f Z" fill-opacity="%.2f"/>'
                         % (x, x + wd, x + wd * 0.5, ln, op))
            x += wd + rnd.uniform(0.5, 2.5)
        x += rnd.uniform(14, 64)
    # Паморозь (світла лінія й холодний відтінок, що сходить донизу) намальована в
    # тій самій картинці: Cinnamon не показує фонову картинку одночасно зі
    # своїм градієнтом, тому все оформлення панелі — один файл.
    return ('<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d" viewBox="0 0 %d %d">'
            '<defs><linearGradient id="f" x1="0" y1="0" x2="0" y2="1">'
            '<stop offset="0" stop-color="#7fa3d0" stop-opacity="0.16"/>'
            '<stop offset="1" stop-color="#7fa3d0" stop-opacity="0"/></linearGradient></defs>'
            '<rect width="%d" height="%d" fill="url(#f)"/>'
            '<rect width="%d" height="1" fill="#e2edf8" fill-opacity="0.32"/>'
            '<g fill="#dfeaf6">%s</g></svg>\n' % (w, h, w, h, w, h, w, "".join(parts)))

pw, ph = int(os.environ.get("XMAS_PANEL_W", 1920)), int(os.environ.get("XMAS_PANEL_H", 40))
open(os.path.join(cin_dir, "cinnamon", "xmas-icicles.svg"), "w").write(icicles_svg(pw, ph))

p = os.path.join(cin_dir, "cinnamon", "cinnamon.css")
css = open(p, encoding="utf-8").read()
frost = ["", "/* === Xmas: паморозь і бурульки по верхньому краю панелі === */",
         ".panel-top, .panel-bottom {",
         '  background-image: url("xmas-icicles.svg");',
         "  background-position: 0px 0px;",
         "  background-size: %dpx %dpx;" % (pw, ph)]
frost[-1] += " }"
open(p, "a", encoding="utf-8").write("\n".join(frost) + "\n")
print("  панель: паморозь і бурульки додано (%d×%d)" % (pw, ph))

# ---------- 4. Іконка меню: поточна іконка + маленький ковпак ----------
def find_icon(name):
    if "/" in name:
        return name if os.path.isfile(name) else None
    # Дивимося лише звичайні місця для таких іконок у кількох темах:
    # обхід усіх папок з іконками на жорсткому диску триває хвилини.
    roots = os.environ["XMAS_ICON_DIRS"].split(":")
    themes = [os.environ.get("XMAS_CUR_ICONS", ""), "Mint-Y", "hicolor", "Adwaita"]
    places = ["scalable/apps", "apps/symbolic", "symbolic/apps", "scalable/places",
              "places/symbolic", "symbolic/places", "apps/scalable", ""]
    for theme in themes:
        if not theme:
            continue
        for root in roots:
            for place in places:
                path = os.path.join(root, theme, place, name + ".svg")
                if os.path.isfile(path):
                    return path
    return None

HAT = ('<g transform="translate(%.3f %.3f) scale(%.4f)">'
       '<g transform="rotate(20 10.6 3)">'
       '<path d="M7.4 3.9 Q8.4 0.2 11.4 0.5 Q13.6 0.8 14.5 2.5 Q12.9 1.9 12.6 3.9 Z" fill="#b4403c"/>'
       '<rect x="6.9" y="3.5" width="6.2" height="1.5" rx="0.75" fill="#eef2f6"/>'
       '<circle cx="14.6" cy="2.7" r="0.95" fill="#eef2f6"/>'
       '</g></g>')

def make_menu_icon(src, dst):
    t = open(src, encoding="utf-8").read()
    t = re.sub(r"<\?xml[^>]*\?>", "", t)
    t = re.sub(r"<!DOCTYPE[^>]*>", "", t).strip()
    root = re.search(r"<svg\b[^>]*>", t)
    if not root:
        return False
    def num(attr):
        m = re.search(r'\b%s="([\d.]+)' % attr, root.group(0))
        return float(m.group(1)) if m else None
    w, h = num("width"), num("height")
    vb = re.search(r'viewBox="([-\d.\s,]+)"', root.group(0))
    if (w is None or h is None) and vb:
        parts = [float(x) for x in re.split(r"[\s,]+", vb.group(1).strip())]
        w, h = parts[2], parts[3]
    if not w or not h:
        w = h = 16.0
    s = w / 16.0
    # Початкова іконка перефарбовується в колір значків панелі (форма береться з
    # її альфа-каналу), ковпак малюється поверх.
    svg = ('<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink" '
           'width="%g" height="%g" viewBox="0 0 %g %g">'
           '<defs><filter id="xmas-mono" x="0" y="0" width="1" height="1" color-interpolation-filters="sRGB">'
           '<feColorMatrix type="matrix" values="0 0 0 0 0.90  0 0 0 0 0.90  0 0 0 0 0.90  0 0 0 1 0"/>'
           '</filter></defs>'
           '<g filter="url(#xmas-mono)">%s</g>%s</svg>\n') % (w, h, w, h, t, HAT % (0, 0, s))
    open(dst, "w", encoding="utf-8").write(svg)
    return True

conf = sorted(glob.glob(os.path.join(os.environ["XMAS_MENU_CONF_DIR"], "*.json")))
dst = os.path.join(icon_dir, "xmas-menu.svg")
menu_done = False
for cf in conf:
    d = json.load(open(cf, encoding="utf-8"))
    if "menu-icon" not in d:
        continue
    keep = os.path.join(state, "menu-" + os.path.basename(cf))
    if os.path.isfile(keep):
        orig = json.load(open(keep, encoding="utf-8"))          # повторний запуск
    else:
        orig = {"menu-icon": d["menu-icon"].get("value"),
                "menu-custom": d.get("menu-custom", {}).get("value")}
        json.dump(orig, open(keep, "w", encoding="utf-8"))
    src = find_icon(orig["menu-icon"] or "")
    if not src or not make_menu_icon(src, dst):
        print("  ! не знайшов файл іконки меню '%s', іконку не чіпаю" % orig["menu-icon"])
        continue
    d["menu-icon"]["value"] = dst
    if "menu-custom" in d:
        d["menu-custom"]["value"] = True
    json.dump(d, open(cf, "w", encoding="utf-8"), indent=4, ensure_ascii=False)
    print("  іконка меню: %s + ковпак → %s" % (src, dst))
    menu_done = True
if not menu_done and not conf:
    print("  ! не знайшов налаштування аплету меню, іконку не чіпаю")
PY

# Якщо тему з такою назвою вже ввімкнено, Cinnamon і застосунки не помітять, що
# файли змінилися. Перемикаємо на початкову й назад, щоб вони перечитали тему.
if [ "$CUR_GTK" = "$NEW_GTK" ] || [ "$CUR_CIN" = "$NEW_CIN" ]; then
  gsettings set org.cinnamon.desktop.interface gtk-theme "$ORIG_GTK"
  gsettings set org.cinnamon.theme name "$ORIG_CIN"
  sleep 2
fi
gsettings set org.cinnamon.desktop.interface gtk-theme "$NEW_GTK"
gsettings set org.cinnamon.theme name "$NEW_CIN"

echo
echo "Готово. Теми: $NEW_GTK (застосунки й рамки вікон), $NEW_CIN (панель)."
echo "Якщо панель або іконка меню не оновилися самі: Alt+F2, введіть r, Enter."
echo "Відкат: bash $(dirname "$(readlink -f "$0")")/xmas-revert.sh"
