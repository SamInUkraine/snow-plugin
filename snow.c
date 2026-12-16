/*
 * snow — «живой снег» для Cinnamon/X11.
 *
 * Снег падает поверх рабочего стола, оседает на верхних кромках окон и на
 * панели, осыпается, когда окно сдвигают; из него можно катать снежки и
 * собирать снеговиков. Отдельный процесс, рисует через XRender, спит на
 * событиях.
 *
 * Сборка:    bash build.sh
 * Настройки: ~/.config/snow/snow.conf (пример — snow.conf.example), ключи
 *            командной строки их переопределяют:
 *   -c файл   другой конфиг
 *   -n N      число снежинок (1..2000)        -f N   кадров в секунду (5..60)
 *   -a N      скорость накопления (1..20)
 *   -k клав   пауза/продолжение (Ctrl+Alt+s)  -K клав  режим «с перерывами» (Ctrl+Alt+c)
 *   -b клав   снежки, держать (Control_R)     "none" отключает клавишу
 *   -C        начать в режиме «с перерывами»  -M     авто-пауза при развёрнутом окне
 *   -w        снег сразу по всему экрану      -d     отладочный вывод
 * Сигналы:   SIGUSR1 — пауза/продолжение, SIGUSR2 — режим «с перерывами».
 * Снежки:    держа клавишу, вести мышью по сугробу; левая кнопка — взять и
 *            перенести; правая — рассыпать.
 */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/Xproto.h>
#include <X11/XKBlib.h>
#include <X11/extensions/shape.h>
#include <X11/extensions/Xrender.h>

#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define MAX_FLAKES  2000
#define SIN_N       256        /* размер таблицы синусов (степень двойки) */

#define COLW        2          /* ширина колонки сугроба, px */
#define MAX_WINS    96
#define MAX_EDGES   6          /* кромок друг под другом в одной колонке экрана */
#define MAX_SCOLS   4096       /* экран до 8192 px шириной */
#define WIN_MAXH    30         /* предел высоты сугроба на окне, px */
#define GROUND_MAXH 30         /* предел высоты сугроба на панели, px */
#define REPOSE      2          /* макс. перепад соседних колонок (≈45°) */
#define MIN_TOP     6          /* окна с кромкой выше этого снег не держат */
#define RECT_BUF    2048
#define MAX_CHUNKS  4000       /* комья осыпающегося снега */
#define CHUNK_H     5          /* высота одного кома, px */
#define GRAVITY     900.0f     /* px/с² */
#define SHED_GRACE  10         /* тиков: окно пропало с экрана, а причина пришла позже */
#define MAX_BALLS   12
#define BALL_MAXR   26.0f      /* предел радиуса снежка, px */
#define BALL_SPANS  (2 * 28 + 1)

/* Три «слоя» снега: дальний, средний, ближний. */
enum { CLS_FAR, CLS_MID, CLS_NEAR, CLS_COUNT };

typedef struct {
    float x0, y;       /* базовая позиция (без покачивания) */
    float vy;          /* скорость падения, px/с */
    float phase;       /* фаза покачивания, в единицах таблицы синусов */
    float freq;        /* скорость фазы, единиц/с */
    float amp;         /* амплитуда покачивания, px */
    int16_t x;         /* текущий x с покачиванием */
    int16_t px, py;    /* где нарисована сейчас */
    uint8_t cls;       /* слой */
    uint8_t dcls;      /* слой, которым нарисована (для стирания) */
    uint8_t drawn;
    uint8_t parked;    /* снегопад на перерыве: снежинка ждёт за экраном */
} Flake;

/* Ком снега, сорвавшийся с окна: падает с ускорением и снова ложится в сугроб. */
typedef struct {
    float x, y, vx, vy;
    int16_t px, py;    /* где нарисован */
    uint8_t mass;      /* высота в px (ширина — одна колонка) */
    uint8_t delay;     /* тиков до начала падения (чтобы сыпалось, а не падало плитой) */
    uint8_t drawn, dead;
} Chunk;

/* Снежок: твёрдый круг. Лежит на кромке окна, на панели или на другом снежке. */
enum { B_FREE, B_REST, B_FALL, B_HELD };
typedef struct {
    float   x, y, r;   /* центр и радиус */
    float   area;      /* площадь (масса) — растёт, пока шарик катят по снегу */
    float   vy;
    uint8_t state;
    uint8_t hidden;    /* окно-опора на другом рабочем столе: снежок ждёт его там */
    int8_t  sup_ball;  /* на каком снежке лежит, -1 — на окне или панели */
    uint8_t sup_win;   /* на каком окне лежит (индекс в pool) */
    Window  sup_id;    /* id этого окна, чтобы не спутать с новым в том же слоте */
    int     sy;        /* y кромки, на которой лежит */
    float   sbx, sby;  /* где был опорный снежок, когда мы на него легли */
} Ball;

enum { D_GEOM = 1, D_PROPS = 2 };
enum {
    F_VIEWABLE = 1,    /* окно на экране (не свёрнуто, на текущем столе) */
    F_HIDDEN   = 2,    /* _NET_WM_STATE_HIDDEN */
    F_MAX      = 4,    /* развёрнуто по обеим осям */
    F_FULL     = 8,    /* полноэкранное */
    F_SKIPTYPE = 16,   /* панель, рабочий стол, меню, тултип и т. п. */
    F_SURFACE  = 32,   /* держит снег на верхней кромке */
    F_OCCLUDER = 64,   /* заслоняет сугробы окон под ним */
    F_WALLS    = 128,  /* снег не осыпается с краёв («земля») */
};

typedef struct {
    Window   id;
    int      used;
    int      x, y, w, h;        /* видимая рамка в координатах оверлея */
    int      cx, cy, cw, ch;    /* клиентское окно в координатах экрана */
    int      fe[4];             /* _NET_FRAME_EXTENTS: left, right, top, bottom */
    int      ge[4];             /* _GTK_FRAME_EXTENTS (невидимые тени CSD) */
    unsigned flags, dirty;
    int      maxh;
    int      inited;            /* геометрия уже читалась */
    unsigned seed;              /* для неровного верха сугроба */
    long     lost_tick;         /* когда перестало держать снег */
    int      rem;               /* остаток сдвига меньше одной колонки, px */
    int      ncols, cap;
    uint8_t *hgt;               /* карта высот */
    uint8_t *drawn;             /* что сейчас нарисовано */
    uint8_t *vis;               /* колонка не заслонена окном выше */
    int      d_lo, d_hi;        /* диапазон изменившихся колонок */
} Win;

typedef struct { int16_t y; uint8_t win; } Edge;
typedef struct { unsigned keycode, mods; } Hot;
#define MOD_MASK (ControlMask | Mod1Mask | ShiftMask | Mod4Mask)

static struct {
    Display *dpy;
    int      scr;
    Window   root, win;
    Picture  pic;
    int      x, y, w, h;          /* геометрия оверлея */
    int      fps;
    int      nflakes;
    int      accum;               /* множитель накопления */
    int      debug;
    float    dt;
    float    wind_phase;
    uint32_t rng;
    int      layout_dirty, list_dirty;
    long     tick;
    int      tfd;                 /* таймер кадров */
    int      blocked;             /* есть развёрнутое/полноэкранное окно */
    int      auto_pause;          /* -M: пауза при развёрнутых окнах */
    int      user_paused;         /* пауза по клавише или сигналу */
    int      paused;
    Hot      pause_hot, cycle_hot;
    int      timer_on, idle;      /* таймер кадров идёт; сколько кадров подряд нечего рисовать */
    int      snowing;             /* новые снежинки появляются */
    int      airborne;            /* снежинок в воздухе */
    int      cycle;               /* режим «с перерывами» */
    int      cycle_on, cycle_period;   /* секунд снегопада / длина всего цикла */
    int      cfd;                 /* таймер цикла */
    int      locked;              /* экран заблокирован */
    int      need_full, area_dirty, kick;
    int      sw, sh;              /* размер экрана */
    Atom     a_workarea;
    int      grab_failed;
    unsigned ball_keycode;        /* клавиша снежков */
    int      grab;                /* клавиша снежков зажата */
    int      ptr_x, ptr_y, btn;   /* мышь над оверлеем (только пока клавиша зажата) */
    int      click;               /* необработанный щелчок: 1 — взять, 3 — рассыпать */
    int      held, roll;          /* снежок в руке / который катим, -1 — нет */
    int      balls_moved;
    uint32_t layout_sig;
    Atom a_list, a_state, a_hidden, a_maxv, a_maxh, a_full, a_type,
         a_fext, a_gext, a_skip[10];
    int  nskip;
} S;

static Flake        flakes[MAX_FLAKES];
static float        sin_tab[SIN_N];
static Chunk        chunks[MAX_CHUNKS];
static int          nchunks;
static XRectangle   erase_rects[MAX_FLAKES * 2 + MAX_CHUNKS];
static XRectangle   repair_rects[(MAX_FLAKES * 2 + MAX_CHUNKS) * 2 * MAX_EDGES];
static XRectangle   chunk_rects[MAX_CHUNKS];
static Ball         balls[MAX_BALLS];
static XRectangle   ball_body[MAX_BALLS * BALL_SPANS], ball_shade[MAX_BALLS * BALL_SPANS];
static XRectangle   deco_dark[MAX_BALLS * 4], deco_orange[MAX_BALLS * 2], deco_red[MAX_BALLS * 2];
static XRenderColor ball_color, shade_color, dark_color, orange_color, red_color;
static XRectangle   draw_rects[CLS_COUNT][MAX_FLAKES * 2];
static XRectangle   fill_buf[RECT_BUF], clear_buf[RECT_BUF];
static int          nfill, nclear;
static XRenderColor cls_color[CLS_COUNT], drift_color;
static const XRenderColor transparent = {0, 0, 0, 0};

static Win     pool[MAX_WINS + 1];           /* pool[0] — «земля» */
static uint8_t order[MAX_WINS];              /* окна снизу вверх */
static int     norder;
static Edge    edges[MAX_SCOLS][MAX_EDGES];  /* кромки по колонкам экрана */
static uint8_t nedges[MAX_SCOLS];

static volatile sig_atomic_t quit_flag;

static void on_signal(int sig) { (void)sig; quit_flag = 1; }

/* Окна могут исчезать между событием и запросом: ошибки X игнорируем. */
static int on_xerror(Display *d, XErrorEvent *e)
{
    (void)d;
    if (e->request_code == X_GrabKey) S.grab_failed = 1;   /* клавиша уже занята */
    return 0;
}

/* ---------- мелкие утилиты ---------- */

static inline uint32_t rnd(void)
{
    uint32_t v = S.rng;
    v ^= v << 13; v ^= v >> 17; v ^= v << 5;
    return S.rng = v;
}

static inline float frand(float lo, float hi)
{
    return lo + (hi - lo) * (float)(rnd() >> 8) * (1.0f / 16777216.0f);
}

/* Цвет с предумноженной альфой (так требует XRender). */
static XRenderColor premul(float r, float g, float b, float a)
{
    XRenderColor c;
    c.red   = (unsigned short)(r * a * 65535.0f);
    c.green = (unsigned short)(g * a * 65535.0f);
    c.blue  = (unsigned short)(b * a * 65535.0f);
    c.alpha = (unsigned short)(a * 65535.0f);
    return c;
}

/* ---------- окна ---------- */

/* Свойство из 32-битных значений; возвращает их число. */
static int get_prop32(Window w, Atom prop, Atom type, long *out, int max)
{
    Atom rtype; int fmt; unsigned long n = 0, left; unsigned char *data = NULL;
    if (XGetWindowProperty(S.dpy, w, prop, 0, max, False, type,
                           &rtype, &fmt, &n, &left, &data) != Success || !data)
        return 0;
    if (fmt != 32) n = 0;
    if ((int)n > max) n = (unsigned long)max;
    memcpy(out, data, n * sizeof(long));
    XFree(data);
    return (int)n;
}

static void ensure_cols(Win *w, int ncols)
{
    if (ncols < 0) ncols = 0;
    if (ncols > w->cap) {
        int cap = ncols + 64;
        uint8_t *h = realloc(w->hgt, (size_t)cap), *d = realloc(w->drawn, (size_t)cap),
                *v = realloc(w->vis, (size_t)cap);
        if (!h || !d || !v) { fprintf(stderr, "snow: нет памяти\n"); exit(1); }
        w->hgt = h; w->drawn = d; w->vis = v;
        w->cap = cap;
    }
    if (ncols > w->ncols) {
        memset(w->hgt + w->ncols, 0, (size_t)(ncols - w->ncols));
        memset(w->drawn + w->ncols, 0, (size_t)(ncols - w->ncols));
        memset(w->vis + w->ncols, 0, (size_t)(ncols - w->ncols));
    }
    w->ncols = ncols;
}

static void read_geom(Win *w)
{
    XWindowAttributes a;
    w->flags &= ~(unsigned)F_VIEWABLE;
    if (!XGetWindowAttributes(S.dpy, w->id, &a))
        return;
    int rx, ry; Window child;
    if (!XTranslateCoordinates(S.dpy, w->id, S.root, 0, 0, &rx, &ry, &child))
        return;
    w->cx = rx; w->cy = ry; w->cw = a.width; w->ch = a.height;
    if (a.map_state == IsViewable)
        w->flags |= F_VIEWABLE;
}

static void read_props(Win *w)
{
    long v[16];
    int n, i, j, mv = 0, mh = 0;

    w->flags &= ~(unsigned)(F_HIDDEN | F_MAX | F_FULL | F_SKIPTYPE);

    n = get_prop32(w->id, S.a_state, XA_ATOM, v, 16);
    for (i = 0; i < n; i++) {
        Atom a = (Atom)v[i];
        if (a == S.a_hidden) w->flags |= F_HIDDEN;
        else if (a == S.a_full) w->flags |= F_FULL;
        else if (a == S.a_maxv) mv = 1;
        else if (a == S.a_maxh) mh = 1;
    }
    if (mv && mh) w->flags |= F_MAX;

    n = get_prop32(w->id, S.a_type, XA_ATOM, v, 16);
    for (i = 0; i < n; i++)
        for (j = 0; j < S.nskip; j++)
            if ((Atom)v[i] == S.a_skip[j]) w->flags |= F_SKIPTYPE;

    memset(w->fe, 0, sizeof w->fe);
    memset(w->ge, 0, sizeof w->ge);
    if (get_prop32(w->id, S.a_fext, XA_CARDINAL, v, 4) == 4)
        for (i = 0; i < 4; i++) w->fe[i] = (int)v[i];
    if (get_prop32(w->id, S.a_gext, XA_CARDINAL, v, 4) == 4)
        for (i = 0; i < 4; i++) w->ge[i] = (int)v[i];
}

/* Сбросить снег с колонок [c0, c1): карта высот превращается в падающие комья.
 * Вызывается до смены геометрии, поэтому комья появляются на старом месте окна.
 * Снег, которого не было видно (под другим окном, на другом рабочем столе),
 * исчезает молча. */
static void shed(Win *w, int c0, int c1)
{
    const int emit = !S.paused &&
                     ((w->flags & F_SURFACE) || S.tick - w->lost_tick <= SHED_GRACE);
    if (c1 > w->ncols) c1 = w->ncols;
    for (int c = c0 < 0 ? 0 : c0; c < c1; c++) {
        int h = w->hgt[c];
        if (!h) continue;
        w->hgt[c] = 0;
        if (!emit || !w->vis[c]) continue;
        for (int yy = 0; yy < h && nchunks < MAX_CHUNKS; yy += CHUNK_H) {
            Chunk *k = &chunks[nchunks++];
            k->mass  = (uint8_t)(h - yy < CHUNK_H ? h - yy : CHUNK_H);
            k->x     = (float)(w->x + c * COLW);
            k->y     = (float)(w->y - h + yy);
            k->vx    = frand(-28, 28);
            k->vy    = frand(0, 50);
            k->delay = (uint8_t)(rnd() % 5);
            k->drawn = 0; k->dead = 0;
        }
    }
}

static void deposit(Win *w, int c, void *flake, int amount, int *reused);

/* Окно поехало вверх и подняло на себе снежки (и всё, что на них стоит). */
static void lift_balls(int widx, int dy, int ny)
{
    uint8_t lifted[MAX_BALLS] = {0};
    for (int i = 0; i < MAX_BALLS; i++) {
        Ball *b = &balls[i];
        if (b->state == B_REST && b->sup_ball < 0 && b->sup_win == widx) {
            b->y += (float)dy; b->sy = ny; lifted[i] = 1; S.balls_moved = 1;
        }
    }
    for (int pass = 0; pass < MAX_BALLS; pass++) {
        int any = 0;
        for (int i = 0; i < MAX_BALLS; i++) {
            Ball *b = &balls[i];
            if (b->state != B_REST || b->sup_ball < 0 || lifted[i] || !lifted[b->sup_ball]) continue;
            b->y += (float)dy;
            b->sbx = balls[b->sup_ball].x; b->sby = balls[b->sup_ball].y;
            lifted[i] = 1; any = 1;
        }
        if (!any) break;
    }
}

/* После изменения окон: снежок, из-под которого ушла кромка, падает. */
static void validate_balls(void)
{
    for (int i = 0; i < MAX_BALLS; i++) {
        Ball *b = &balls[i];
        if (b->state != B_REST || b->sup_ball >= 0 || b->sup_win == 0) continue;
        Win *w = &pool[b->sup_win];
        const int alive = w->used && w->id == b->sup_id;
        /* Окно ушло на другой рабочий стол (не на экране, но и не свёрнуто):
         * снежок не падает, а ждёт вместе с ним. */
        if (alive && !(w->flags & (F_VIEWABLE | F_HIDDEN))) {
            if (!b->hidden) { b->hidden = 1; S.balls_moved = 1; }
            continue;
        }
        if (b->hidden) { b->hidden = 0; S.balls_moved = 1; }
        int ok = alive && (w->flags & F_SURFACE) && w->y == b->sy;
        if (ok) {
            int lx = (int)b->x - w->x;
            ok = lx >= 0 && lx / COLW < w->ncols && w->vis[lx / COLW];
        }
        if (!ok) { b->state = B_FALL; b->vy = 0; S.balls_moved = 1; continue; }
        /* снег под снежком мог уехать: сажаем его обратно на поверхность */
        float ny = (float)(b->sy - w->hgt[((int)b->x - w->x) / COLW]) - b->r + 1;
        if (fabsf(ny - b->y) > 2) { b->y = ny; S.balls_moved = 1; }
    }
    /* то, что стоит на спрятанном снежке, прячется вместе с ним */
    for (int pass = 0; pass < 3; pass++)
        for (int i = 0; i < MAX_BALLS; i++) {
            Ball *b = &balls[i];
            if (b->state != B_REST || b->sup_ball < 0) continue;
            uint8_t h = balls[b->sup_ball].state == B_REST ? balls[b->sup_ball].hidden : 0;
            if (b->hidden != h) { b->hidden = h; S.balls_moved = 1; }
        }
}

/* Окно сдвинулось по горизонтали на dx, а снег остался на месте: карта высот
 * едет в обратную сторону, и падает только то, что оказалось за краем окна.
 * Вызывается до смены w->x. */
static void shift_cols(Win *w, int dx)
{
    w->rem += dx;
    int k = w->rem / COLW;
    w->rem -= k * COLW;
    const int n = w->ncols;
    if (!k || n <= 0) return;
    if (k >= n || -k >= n) { shed(w, 0, n); return; }
    if (k > 0) {
        shed(w, 0, k);
        memmove(w->hgt, w->hgt + k, (size_t)(n - k));
        memset(w->hgt + n - k, 0, (size_t)k);
    } else {
        k = -k;
        shed(w, n - k, n);
        memmove(w->hgt + k, w->hgt, (size_t)(n - k));
        memset(w->hgt, 0, (size_t)k);
    }
}

/* После сдвига у края окна может остаться отвесная стенка снега: лишнее
 * скатывается и падает с края. */
static void relax_edges(Win *w)
{
    if (w->flags & F_WALLS) return;
    const int n = w->ncols, span = WIN_MAXH / REPOSE + 2;
    int one = 1, lim = 1;
    for (int c = 0; c < n && c < span; c++) {
        int ex = w->hgt[c] - lim;
        if (ex > 0) { w->hgt[c] = (uint8_t)lim; deposit(w, c, NULL, ex, &one); }
        lim = w->hgt[c] + REPOSE;
    }
    lim = 1;
    for (int c = n - 1; c >= 0 && c >= n - span; c--) {
        int ex = w->hgt[c] - lim;
        if (ex > 0) { w->hgt[c] = (uint8_t)lim; deposit(w, c, NULL, ex, &one); }
        lim = w->hgt[c] + REPOSE;
    }
}

/* Видимая рамка: клиент + рамка оконного менеджера − невидимые тени CSD.
 * Здесь же решаем, осыпается ли снег. */
static void finalize_win(Win *w)
{
    const int nx = w->cx - w->fe[0] + w->ge[0] - S.x;
    const int ny = w->cy - w->fe[2] + w->ge[2] - S.y;
    const int nw = w->cw + w->fe[0] + w->fe[1] - w->ge[0] - w->ge[1];
    const int nh = w->ch + w->fe[2] + w->fe[3] - w->ge[2] - w->ge[3];
    int ncols = (nw + COLW - 1) / COLW;
    if (ncols < 0) ncols = 0;

    unsigned nf = w->flags & ~(unsigned)(F_SURFACE | F_OCCLUDER);
    if ((nf & F_VIEWABLE) && !(nf & (F_HIDDEN | F_SKIPTYPE)) && nw > 0 && nh > 0) {
        nf |= F_OCCLUDER;
        /* Развёрнутые окна снег не держат (пауза появится на этапе 4). */
        if (!(nf & (F_MAX | F_FULL)) && ny >= MIN_TOP && ny < S.h && nw >= 8)
            nf |= F_SURFACE;
    }

    int moved = 0;
    if (w->inited) {
        const int dx = nx - w->x, dy = ny - w->y;
        moved = dx || dy || ncols != w->ncols;
        /* Свернули или развернули — весь снег падает. Окно на другом рабочем
         * столе (не на экране, но и не свёрнуто) снег сохраняет. */
        if (nf & (F_HIDDEN | F_MAX | F_FULL))
            shed(w, 0, w->ncols);
        else if (dy > 0)
            shed(w, 0, w->ncols);       /* окно ушло вниз: снег падает (и может лечь на него же) */
        else if (dx)
            shift_cols(w, dx);          /* вбок или вверх: снег остаётся на месте */
        if (dy < 0)
            lift_balls((int)(w - pool), dy, ny);
    }
    if ((w->flags & F_SURFACE) && !(nf & F_SURFACE))
        w->lost_tick = S.tick;

    w->x = nx; w->y = ny; w->w = nw; w->h = nh;
    if (ncols < w->ncols)
        shed(w, ncols, w->ncols);       /* окно сузили: падает то, что за правым краем */
    w->flags = nf;
    w->inited = 1;
    ensure_cols(w, ncols);
    if (moved) relax_edges(w);
}

static Win *find_win(Window id)
{
    for (int i = 0; i < norder; i++)
        if (pool[order[i]].id == id) return &pool[order[i]];
    return NULL;
}

static void read_client_list(void)
{
    static long ids[MAX_WINS];
    uint8_t neworder[MAX_WINS];
    int n = get_prop32(S.root, S.a_list, XA_WINDOW, ids, MAX_WINS), nn = 0;

    for (int i = 1; i <= MAX_WINS; i++)
        if (pool[i].used) pool[i].used = 2;            /* кандидат на удаление */

    for (int i = 0; i < n; i++) {
        Window id = (Window)ids[i];
        if (id == S.win) continue;
        int idx = 0;
        for (int k = 1; k <= MAX_WINS; k++)
            if (pool[k].used && pool[k].id == id) { idx = k; break; }
        if (!idx) {
            for (int k = 1; k <= MAX_WINS; k++)
                if (!pool[k].used) { idx = k; break; }
            if (!idx) continue;                         /* слишком много окон */
            Win *w = &pool[idx];
            uint8_t *h = w->hgt, *d = w->drawn, *v = w->vis; int cap = w->cap;
            memset(w, 0, sizeof *w);
            w->hgt = h; w->drawn = d; w->vis = v; w->cap = cap;   /* буферы переиспользуем */
            w->id = id;
            w->maxh = WIN_MAXH;
            w->dirty = D_GEOM | D_PROPS;
            w->d_lo = 0; w->d_hi = -1;
            w->seed = (unsigned)id * 2654435761u >> 8;
            w->lost_tick = -1000;
            XSelectInput(S.dpy, id, StructureNotifyMask | PropertyChangeMask);
        }
        pool[idx].used = 1;
        neworder[nn++] = (uint8_t)idx;
    }
    for (int i = 1; i <= MAX_WINS; i++)
        if (pool[i].used == 2) {                       /* окно закрыто: снег падает */
            shed(&pool[i], 0, pool[i].ncols);
            pool[i].used = 0;
        }

    memcpy(order, neworder, (size_t)nn);
    norder = nn;
}

/* Какие колонки кромки окна не заслонены окнами выше по стеку.
 * stack_pos = -1 для панели: она поверх обычных окон, её сугроб закрывает
 * только полноэкранное окно. */
static void compute_vis(Win *w, int stack_pos)
{
    if (!(w->flags & F_SURFACE)) {
        memset(w->vis, 0, (size_t)w->ncols);
        return;
    }
    for (int c = 0; c < w->ncols; c++) {
        int px = w->x + c * COLW;
        w->vis[c] = (px >= 0 && px < S.w);
    }
    int y0 = w->y - w->maxh, y1 = w->y;
    for (int j = stack_pos + 1; j < norder; j++) {
        Win *o = &pool[order[j]];
        if (!(o->flags & F_OCCLUDER)) continue;
        if (stack_pos < 0 && !(o->flags & F_FULL)) continue;
        if (o->y >= y1 || o->y + o->h <= y0) continue;
        int a = o->x - w->x, b = o->x + o->w - w->x;
        int c0 = a <= 0 ? 0 : a / COLW;
        int c1 = b <= 0 ? 0 : (b + COLW - 1) / COLW;
        if (c1 > w->ncols) c1 = w->ncols;
        if (c1 > c0) memset(w->vis + c0, 0, (size_t)(c1 - c0));
    }
}

static void add_edge(int sc, int y, int idx)
{
    if (sc < 0 || sc >= MAX_SCOLS) return;
    Edge *e = edges[sc];
    int n = nedges[sc], i;
    for (i = 0; i < n; i++)
        if (e[i].win == idx) return;
    if (n >= MAX_EDGES) return;
    for (i = n; i > 0 && e[i - 1].y > y; i--)
        e[i] = e[i - 1];
    e[i].y = (int16_t)y; e[i].win = (uint8_t)idx;
    nedges[sc] = (uint8_t)(n + 1);
}

static void add_win_edges(int idx)
{
    Win *w = &pool[idx];
    if (!(w->flags & F_SURFACE)) return;
    for (int c = 0; c < w->ncols; c++) {
        if (!w->vis[c]) continue;
        int px = w->x + c * COLW;
        add_edge(px / COLW, w->y, idx);
        add_edge((px + COLW - 1) / COLW, w->y, idx);
    }
}

static uint32_t sig_mix(uint32_t h, uint32_t v) { return (h ^ v) * 16777619u; }

/* Перечитать изменившиеся окна и пересобрать таблицу кромок.
 * Вызывается только по событиям X, не каждый кадр.
 * Возвращает 1, если раскладка действительно изменилась. */
static int refresh_layout(void)
{
    if (S.list_dirty) { read_client_list(); S.list_dirty = 0; }

    uint32_t sig = 2166136261u;
    S.blocked = 0;
    for (int i = 0; i < norder; i++) {
        Win *w = &pool[order[i]];
        if (w->dirty & D_PROPS) read_props(w);
        if (w->dirty & D_GEOM)  read_geom(w);
        if (w->dirty) finalize_win(w);
        w->dirty = 0;
        if ((w->flags & F_OCCLUDER) && (w->flags & (F_MAX | F_FULL)))
            S.blocked = 1;
        sig = sig_mix(sig, (uint32_t)w->id);
        sig = sig_mix(sig, (uint32_t)w->x); sig = sig_mix(sig, (uint32_t)w->y);
        sig = sig_mix(sig, (uint32_t)w->w); sig = sig_mix(sig, (uint32_t)w->h);
        sig = sig_mix(sig, w->flags);
    }
    S.layout_dirty = 0;
    if (sig == S.layout_sig) return 0;
    S.layout_sig = sig;

    memset(nedges, 0, sizeof nedges);
    for (int i = 0; i < norder; i++) {
        compute_vis(&pool[order[i]], i);
        add_win_edges(order[i]);
    }
    compute_vis(&pool[0], -1);
    add_win_edges(0);

    if (S.debug) {
        fprintf(stderr, "--- окна (снизу вверх), оверлей %dx%d ---\n", S.w, S.h);
        for (int i = 0; i < norder; i++) {
            Win *w = &pool[order[i]];
            int nv = 0;
            for (int c = 0; c < w->ncols; c++) nv += w->vis[c];
            fprintf(stderr, "0x%07lx  %5d,%-5d %4dx%-4d %s%s%s%s%s видимых колонок %d/%d\n",
                    (unsigned long)w->id, w->x, w->y, w->w, w->h,
                    (w->flags & F_SURFACE) ? "ДЕРЖИТ-СНЕГ " : "",
                    (w->flags & F_VIEWABLE) ? "" : "не-на-экране ",
                    (w->flags & F_HIDDEN) ? "свёрнуто " : "",
                    (w->flags & (F_MAX | F_FULL)) ? "развёрнуто " : "",
                    (w->flags & F_SKIPTYPE) ? "служебное " : "",
                    nv, w->ncols);
        }
    }
    return 1;
}

/* ---------- снежинки ---------- */

static void flake_spawn(Flake *f, int initial)
{
    uint32_t r = rnd() % 10;
    f->cls = r < 4 ? CLS_FAR : (r < 8 ? CLS_MID : CLS_NEAR);
    switch (f->cls) {
    case CLS_FAR:  f->vy = frand(22, 36); f->amp = frand(3, 7);   break;
    case CLS_MID:  f->vy = frand(36, 58); f->amp = frand(5, 11);  break;
    default:       f->vy = frand(55, 85); f->amp = frand(8, 15);  break;
    }
    f->freq  = frand(18, 45);                 /* ≈ 0.07–0.18 Гц */
    f->phase = frand(0, SIN_N);
    f->x0    = frand(0, (float)S.w);
    /* В начале размазываем по высоте над экраном, чтобы снег пошёл плавно. */
    f->y     = initial == 2 ? frand(0, (float)S.h)
             : initial ? frand(-(float)S.h, 0) : frand(-40, -4);
}

/* Предел высоты плавно меняется вдоль кромки, чтобы полный сугроб
 * оставался волнистым, а не превращался в ровную плиту. */
static inline int col_cap(const Win *w, int c)
{
    float n = 4.0f * sin_tab[(unsigned)(c * 5 + (int)w->seed) & (SIN_N - 1)]
            + 2.5f * sin_tab[(unsigned)(c * 13 + (int)w->seed * 3) & (SIN_N - 1)];
    int cap = w->maxh - 5 - (int)n;
    return cap > w->maxh ? w->maxh : cap;
}

static inline void mark_col(Win *w, int c)
{
    if (c < w->d_lo) w->d_lo = c;
    if (c > w->d_hi) w->d_hi = c;
}

/* Снег, скатившийся с края окна, падает дальше комом. dir: -1 влево, +1 вправо. */
static void spawn_edge_chunks(Win *w, int dir, int count)
{
    const int ec = dir < 0 ? 0 : w->ncols - 1;
    while (count > 0 && nchunks < MAX_CHUNKS) {
        int m = count < CHUNK_H ? count : CHUNK_H;
        Chunk *k = &chunks[nchunks++];
        k->mass  = (uint8_t)m;
        k->x     = (float)(dir < 0 ? w->x - COLW : w->x + w->w);
        k->y     = (float)(w->y - w->hgt[ec] - m - 1);
        k->vx    = (float)dir * frand(4, 26);
        k->vy    = frand(0, 30);
        k->delay = 0; k->drawn = 0; k->dead = 0;
        count -= m;
    }
}

/* Снег лёг в колонку c. Каждая единица скатывается по склону, пока перепад не
 * меньше угла естественного откоса; с края окна падает вниз. Одна упавшая с
 * края единица превращается обратно в ту же снежинку, остальные — в комья. */
static void deposit(Win *w, int c, void *flake, int amount, int *reused)
{
    Flake *f = flake;
    int fell_l = 0, fell_r = 0;
    const int walls = (w->flags & F_WALLS) != 0;
    for (; amount > 0; amount--) {
        int cur = c, fell = 0;
        for (int it = 0; it < 48; it++) {
            int h  = w->hgt[cur];
            int hl = cur > 0 ? w->hgt[cur - 1] : (walls ? 255 : -1);
            int hr = cur < w->ncols - 1 ? w->hgt[cur + 1] : (walls ? 255 : -1);
            int dl = h - hl, dr = h - hr, go;
            if (dl < REPOSE && dr < REPOSE) break;
            if (dl > dr) go = -1; else if (dr > dl) go = 1; else go = (rnd() & 1) ? 1 : -1;
            if (cur + go < 0 || cur + go >= w->ncols) { fell = go; break; }
            cur += go;
        }
        if (fell) {
            if (f && !*reused) {
                int xdes = fell < 0 ? w->x - 2 : w->x + w->w + 1;
                f->y  = (float)(w->y - w->hgt[cur] - 2);
                f->x0 = (float)xdes - f->amp * sin_tab[(int)f->phase & (SIN_N - 1)];
                *reused = 1;
            } else if (fell < 0) fell_l++;
            else fell_r++;
            continue;
        }
        if (w->hgt[cur] < col_cap(w, cur)) {
            w->hgt[cur]++;
            mark_col(w, cur);
        }
    }
    if (fell_l) spawn_edge_chunks(w, -1, fell_l);
    if (fell_r) spawn_edge_chunks(w, 1, fell_r);
}

/* Снежинка долетела: появляется сверху заново, а на перерыве — ждёт за экраном. */
static inline void flake_retire(Flake *f)
{
    if (S.snowing) flake_spawn(f, 0);
    else { f->parked = 1; f->y = -1000.0f; }
}

static void physics_step(void)
{
    const float dt = S.dt;
    S.wind_phase += 2.0f * dt;                /* очень медленный ветер */
    if (S.wind_phase >= SIN_N) S.wind_phase -= SIN_N;
    const float wind = 10.0f * sin_tab[(int)S.wind_phase & (SIN_N - 1)];
    const float w = (float)S.w, h = (float)S.h;

    int airborne = 0;
    for (int i = 0; i < S.nflakes; i++) {
        Flake *f = &flakes[i];
        if (f->parked) {
            if (!S.snowing) continue;
            f->parked = 0;                    /* снегопад возобновился */
            flake_spawn(f, 1);
        }
        airborne++;
        const float prev_y = f->y;
        f->y  += f->vy * dt;
        f->x0 += wind * dt * (0.5f + 0.25f * (float)f->cls);
        if (f->x0 < 0) f->x0 += w; else if (f->x0 >= w) f->x0 -= w;
        f->phase += f->freq * dt;
        if (f->phase >= SIN_N) f->phase -= SIN_N;

        int x = (int)(f->x0 + f->amp * sin_tab[(int)f->phase & (SIN_N - 1)]);
        if (x < 0) x = 0; else if (x >= S.w) x = S.w - 1;
        f->x = (int16_t)x;
        if (f->y < 0) continue;

        /* Оседание: O(1) — смотрим только кромки в своей колонке экрана. */
        const int sz = f->cls == CLS_FAR ? 1 : 2;
        const int bottom = (int)f->y + sz, prevb = (int)prev_y + sz;
        const int sc = x / COLW;
        const Edge *e = edges[sc];
        for (int k = 0, n = nedges[sc]; k < n; k++) {
            Win *sw = &pool[e[k].win];
            int lx = x - sw->x;
            if (lx < 0) continue;
            int lc = lx / COLW;
            if (lc >= sw->ncols || !sw->vis[lc]) continue;
            /* Снежинка должна прийти сверху, а не лететь перед самим окном. */
            if (bottom >= e[k].y - sw->hgt[lc] && prevb <= e[k].y + 1) {
                int reused = 0;
                deposit(sw, lc, f, S.accum * (1 + f->cls), &reused);
                if (!reused) flake_retire(f);
                break;
            }
        }
        if (f->y >= h)
            flake_retire(f);         /* панель закрыта окном: просто заново сверху */
    }
    S.airborne = airborne;
}

/* Комья: падают с ускорением, ложатся на первую кромку ниже (кроме своего окна). */
static void chunks_step(void)
{
    const float dt = S.dt;
    for (int i = 0; i < nchunks; i++) {
        Chunk *k = &chunks[i];
        if (k->dead) continue;
        if (k->delay) { k->delay--; continue; }
        const float prev_y = k->y;
        k->vy += GRAVITY * dt;
        k->y  += k->vy * dt;
        k->x  += k->vx * dt;
        int x = (int)k->x;
        if (x < 0) x = 0; else if (x >= S.w) x = S.w - 1;

        const int bottom = (int)k->y + k->mass, prevb = (int)prev_y + k->mass;
        const int sc = x / COLW;
        const Edge *e = edges[sc];
        for (int j = 0, n = nedges[sc]; j < n; j++) {
            Win *sw = &pool[e[j].win];
            int lx = x - sw->x;
            if (lx < 0) continue;
            int lc = lx / COLW;
            if (lc >= sw->ncols || !sw->vis[lc]) continue;
            if (bottom >= e[j].y - sw->hgt[lc] && prevb <= e[j].y + 1) {
                int reused = 1;                 /* с края ком уже не отскакивает */
                deposit(sw, lc, NULL, k->mass, &reused);
                k->dead = 1;
                break;
            }
        }
        if (k->y >= (float)S.h) k->dead = 1;
    }
}

/* ---------- снежки ---------- */

static int ball_at(int x, int y)
{
    for (int i = 0; i < MAX_BALLS; i++) {
        Ball *b = &balls[i];
        if (b->state == B_FREE || b->hidden) continue;
        float dx = (float)x - b->x, dy = (float)y - b->y, rr = b->r + 5;
        if (dx * dx + dy * dy <= rr * rr) return i;
    }
    return -1;
}

static int ball_has_rider(int i)
{
    for (int j = 0; j < MAX_BALLS; j++)
        if (balls[j].state == B_REST && balls[j].sup_ball == i) return 1;
    return 0;
}

/* Правая кнопка: снежок рассыпается обратно в снег. */
static void ball_crumble(int i)
{
    Ball *b = &balls[i];
    int mass = (int)(b->area / COLW);
    while (mass > 0 && nchunks < MAX_CHUNKS) {
        int m = mass < CHUNK_H ? mass : CHUNK_H;
        float a = frand(0, SIN_N), d = frand(0, b->r);
        Chunk *k = &chunks[nchunks++];
        k->mass  = (uint8_t)m;
        k->x     = b->x + d * sin_tab[(int)a & (SIN_N - 1)];
        k->y     = b->y + d * sin_tab[((int)a + SIN_N / 4) & (SIN_N - 1)];
        k->vx    = frand(-45, 45);
        k->vy    = frand(-60, 20);
        k->delay = 0; k->drawn = 0; k->dead = 0;
        mass -= m;
    }
    b->state = B_FREE;
    if (S.held == i) S.held = -1;
    if (S.roll == i) S.roll = -1;
    S.balls_moved = 1;
}

/* Катим снежок по сугробу: он едет за мышью вдоль кромки и забирает снег
 * из карты высот под собой. */
static void ball_roll(void)
{
    const int px = S.ptr_x, py = S.ptr_y;
    if (px < 0 || px >= S.w) { S.roll = -1; return; }

    Win *w = NULL; int widx = 0, ey = 0, lc = 0;
    const int sc = px / COLW;
    for (int k = 0, n = nedges[sc]; k < n; k++) {
        Win *c = &pool[edges[sc][k].win];
        int lx = px - c->x;
        if (lx < 0 || lx / COLW >= c->ncols || !c->vis[lx / COLW]) continue;
        int e = edges[sc][k].y;
        if (py >= e - c->hgt[lx / COLW] - 18 && py <= e + 8) {
            w = c; widx = edges[sc][k].win; ey = e; lc = lx / COLW;
            break;
        }
    }
    if (!w) { S.roll = -1; return; }

    Ball *b = NULL;
    if (S.roll >= 0) {
        Ball *r = &balls[S.roll];
        /* продолжаем катить тот же шарик, только если мышь рядом с ним */
        if (r->state == B_REST && r->sup_ball < 0 && r->sup_win == widx && r->sy == ey &&
            fabsf(r->x - (float)px) <= r->r + 48)
            b = r;
    }
    if (!b) {
        S.roll = -1;
        for (int i = 0; i < MAX_BALLS; i++) {
            Ball *r = &balls[i];
            if (r->state != B_REST || r->sup_ball >= 0 || r->sup_win != widx || r->sy != ey) continue;
            if (fabsf(r->x - (float)px) <= r->r + 8 && !ball_has_rider(i)) { b = r; S.roll = i; break; }
        }
    }
    if (!b) {
        if (w->hgt[lc] < 2) return;            /* снега тут нет — катать нечего */
        for (int i = 0; i < MAX_BALLS; i++)
            if (balls[i].state == B_FREE) { b = &balls[i]; S.roll = i; break; }
        if (!b) return;                        /* слишком много снежков */
        memset(b, 0, sizeof *b);
        b->state = B_REST; b->sup_ball = -1;
        b->sup_win = (uint8_t)widx; b->sup_id = w->id; b->sy = ey;
        b->x = (float)px; b->area = 12; b->r = 2;
        w->hgt[lc] -= 2; mark_col(w, lc);
        b->y = (float)(ey - w->hgt[lc]) - b->r + 1;
        S.balls_moved = 1;
        return;
    }

    float nx = (float)px;
    if (nx < (float)w->x + 1) nx = (float)w->x + 1;
    if (nx > (float)(w->x + w->w - 2)) nx = (float)(w->x + w->w - 2);
    if ((int)nx == (int)b->x) return;

    if (b->r < BALL_MAXR) {
        const float max_area = 3.14159f * BALL_MAXR * BALL_MAXR;
        /* Шарик снимает верхние 2 px снега с каждой колонки, по которой
         * прошёл: чем дольше катишь, тем он больше. */
        float lo = b->x < nx ? b->x : nx, hi = b->x > nx ? b->x : nx;
        int c0 = ((int)lo - w->x) / COLW, c1 = ((int)hi - w->x) / COLW;
        if (c0 < 0) c0 = 0;
        if (c1 >= w->ncols) c1 = w->ncols - 1;
        for (int c = c0; c <= c1 && b->area < max_area; c++) {
            int take = w->hgt[c] < 2 ? w->hgt[c] : 2;
            if (!take) continue;
            b->area += (float)(take * COLW);
            w->hgt[c] -= (uint8_t)take; mark_col(w, c);
        }
        b->r = sqrtf(b->area / 3.14159f);
        if (b->r > BALL_MAXR) b->r = BALL_MAXR;
    }
    b->x = nx;
    b->y = (float)(ey - w->hgt[((int)nx - w->x) / COLW]) - b->r + 1;   /* лежит на снегу */
    S.balls_moved = 1;
}

static void balls_step(void)
{
    /* --- мышь (только пока зажата клавиша снежков) --- */
    if (S.grab) {
        if (S.click) {
            int i = ball_at(S.ptr_x, S.ptr_y);
            if (i >= 0 && S.click == 3) ball_crumble(i);
            else if (i >= 0 && S.click == 1) {
                balls[i].state = B_HELD; S.held = i; S.roll = -1;
            }
            S.click = 0;
        }
        if (S.held >= 0) {
            Ball *b = &balls[S.held];
            if (S.btn) {
                if (b->x != (float)S.ptr_x || b->y != (float)S.ptr_y) S.balls_moved = 1;
                b->x = (float)S.ptr_x; b->y = (float)S.ptr_y;
            } else {
                b->state = B_FALL; b->vy = 0; S.held = -1;
            }
        } else if (!S.btn) {
            ball_roll();
        }
    } else {
        S.click = 0; S.roll = -1;
        if (S.held >= 0) { balls[S.held].state = B_FALL; balls[S.held].vy = 0; S.held = -1; }
    }

    /* --- физика --- */
    const float dt = S.dt;
    for (int i = 0; i < MAX_BALLS; i++) {
        Ball *b = &balls[i];
        if (b->state == B_REST && b->sup_ball >= 0) {
            Ball *sb = &balls[b->sup_ball];
            if (sb->state != B_REST || sb->x != b->sbx || sb->y != b->sby) {
                b->state = B_FALL; b->vy = 0;      /* опора ушла */
            }
        }
        if (b->state != B_FALL) continue;

        const float prev = b->y;
        b->vy += GRAVITY * dt;
        b->y  += b->vy * dt;
        if (b->x < 0) b->x = 0; else if (b->x > (float)(S.w - 1)) b->x = (float)(S.w - 1);
        S.balls_moved = 1;
        const float bottom = b->y + b->r, prevb = prev + b->r;

        /* на другой снежок: меньший встаёт сверху, больший скатывается вбок */
        int landed = 0;
        for (int j = 0; j < MAX_BALLS && !landed; j++) {
            Ball *o = &balls[j];
            if (j == i || o->state != B_REST || o->hidden) continue;
            const float top = o->y - o->r, dx = b->x - o->x;
            if (fabsf(dx) > o->r * 0.8f || prevb > top + 2 || bottom < top) continue;
            if (b->r <= o->r + 0.5f) {
                b->x = o->x + dx * 0.3f;
                b->y = top - b->r + 2;
                b->state = B_REST; b->sup_ball = (int8_t)j;
                b->sbx = o->x; b->sby = o->y;
                landed = 1;
            } else {
                b->x = o->x + (dx >= 0 ? 1.0f : -1.0f) * (o->r + b->r * 0.6f);
            }
        }
        if (landed) continue;

        /* на кромку окна или на панель */
        const int x = (int)b->x, sc = x / COLW;
        for (int k = 0, n = nedges[sc]; k < n; k++) {
            int ey = edges[sc][k].y;
            Win *w = &pool[edges[sc][k].win];
            int lx = x - w->x;
            if (lx < 0 || lx / COLW >= w->ncols || !w->vis[lx / COLW]) continue;
            const float surf = (float)(ey - w->hgt[lx / COLW]);
            if (bottom >= surf && prevb <= (float)ey + 1) {
                b->y = surf - b->r + 1;
                b->state = B_REST; b->sup_ball = -1;
                b->sup_win = edges[sc][k].win; b->sup_id = w->id; b->sy = ey;
                landed = 1;
                break;
            }
        }
        if (!landed && bottom >= (float)S.h) {      /* панель закрыта полноэкранным окном */
            b->y = (float)S.h - b->r;
            b->state = B_REST; b->sup_ball = -1; b->sup_win = 0; b->sup_id = 0; b->sy = S.h;
        }
    }
}

/* Круг — стопка горизонтальных полосок; справа снизу лёгкая тень для объёма. */
static void ball_spans(const Ball *b, int *nb, int *ns)
{
    const int cx = (int)b->x, cy = (int)b->y;
    int r = (int)(b->r + 0.5f);
    if (r < 1) r = 1;
    if (r > 28) r = 28;
    for (int dy = -r; dy <= r; dy++) {
        int hw = (int)sqrtf((float)(r * r - dy * dy));
        ball_body[(*nb)++] = (XRectangle){(short)(cx - hw), (short)(cy + dy), (unsigned short)(2 * hw + 1), 1};
        if (dy > -r / 3 && hw >= 3) {
            int sw = 1 + hw / 4;
            ball_shade[(*ns)++] = (XRectangle){(short)(cx + hw - sw + 1), (short)(cy + dy), (unsigned short)sw, 1};
        }
    }
}

/* Три снежка друг на друге, снизу вверх от большого к маленькому — снеговик:
 * глаза, морковка, пуговицы и шарф. */
static void snowman_deco(int *ndk, int *nor, int *nrd)
{
    for (int i = 0; i < MAX_BALLS; i++) {
        Ball *c = &balls[i];
        if (c->state != B_REST || c->hidden || c->sup_ball < 0 || c->r < 4) continue;
        Ball *m = &balls[c->sup_ball];
        if (m->state != B_REST || m->sup_ball < 0) continue;
        Ball *a = &balls[m->sup_ball];
        if (a->state != B_REST || a->sup_ball >= 0) continue;
        if (!(a->r >= m->r && m->r >= c->r && a->r > c->r + 1)) continue;

        const int cx = (int)c->x, cy = (int)c->y, r = (int)c->r;
        const int ex = r / 3 > 1 ? r / 3 : 2, es = r >= 9 ? 2 : 1;
        deco_dark[(*ndk)++] = (XRectangle){(short)(cx - ex - es + 1), (short)(cy - r / 3), (unsigned short)es, (unsigned short)es};
        deco_dark[(*ndk)++] = (XRectangle){(short)(cx + ex), (short)(cy - r / 3), (unsigned short)es, (unsigned short)es};
        /* морковка: толще у основания, тоньше к кончику */
        deco_orange[(*nor)++] = (XRectangle){(short)cx, (short)(cy + 1), (unsigned short)(r / 2 + 2), 2};
        deco_orange[(*nor)++] = (XRectangle){(short)(cx + r / 2 + 2), (short)(cy + 2), (unsigned short)(r / 3 + 1), 1};
        /* пуговицы на среднем шаре */
        const int mx = (int)m->x, my = (int)m->y, mr = (int)m->r;
        deco_dark[(*ndk)++] = (XRectangle){(short)mx, (short)(my - mr / 3), (unsigned short)es, (unsigned short)es};
        deco_dark[(*ndk)++] = (XRectangle){(short)mx, (short)(my + mr / 4), (unsigned short)es, (unsigned short)es};
        /* шарф на стыке головы и туловища и свисающий конец */
        const int sw = r * 8 / 5, sh = r >= 9 ? 3 : 2;
        deco_red[(*nrd)++] = (XRectangle){(short)(cx - sw / 2), (short)(cy + r - sh + 1), (unsigned short)sw, (unsigned short)sh};
        deco_red[(*nrd)++] = (XRectangle){(short)(cx + sw / 4), (short)(cy + r + 1), (unsigned short)(sh), (unsigned short)(r / 2 + 2)};
    }
}

/* ---------- отрисовка ---------- */

static inline int flake_rects(XRectangle *out, int cls, int x, int y)
{
    switch (cls) {
    case CLS_FAR:
        out[0] = (XRectangle){(short)x, (short)y, 1, 1};
        return 1;
    case CLS_MID:
        out[0] = (XRectangle){(short)x, (short)y, 2, 2};
        return 1;
    default: /* маленький крестик 3×3 */
        out[0] = (XRectangle){(short)(x - 1), (short)y, 3, 1};
        out[1] = (XRectangle){(short)x, (short)(y - 1), 1, 3};
        return 2;
    }
}

static void flush_clear(void)
{
    if (nclear)
        XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &transparent, clear_buf, nclear);
    nclear = 0;
}

static void flush_fill(void)
{
    if (nfill)
        XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &drift_color, fill_buf, nfill);
    nfill = 0;
}

static inline void push_rect(XRectangle *buf, int *n, void (*flush)(void), int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    if (*n >= RECT_BUF) flush();
    buf[(*n)++] = (XRectangle){(short)x, (short)y, (unsigned short)w, (unsigned short)h};
}

/* Привести нарисованное к карте высот в диапазоне колонок [lo, hi].
 * Соседние колонки с одинаковым изменением сливаются в один прямоугольник. */
static void sync_win(Win *w, int lo, int hi)
{
    if (lo < 0) lo = 0;
    if (hi >= w->ncols) hi = w->ncols - 1;
    for (int c = lo; c <= hi; ) {
        int t = w->vis[c] ? w->hgt[c] : 0, d = w->drawn[c];
        if (t == d) { c++; continue; }
        int e = c + 1;
        while (e <= hi && (w->vis[e] ? w->hgt[e] : 0) == t && w->drawn[e] == d) e++;
        int px = w->x + c * COLW, pw = (e - c) * COLW;
        if (px + pw > w->x + w->w) pw = w->x + w->w - px;
        if (t > d) push_rect(fill_buf, &nfill, flush_fill, px, w->y - t, pw, t - d);
        else       push_rect(clear_buf, &nclear, flush_clear, px, w->y - d, pw, d - t);
        memset(w->drawn + c, t, (size_t)(e - c));
        c = e;
    }
    w->d_lo = w->ncols; w->d_hi = -1;
}

/* Стирая снежинку, можно задеть сугроб: возвращаем его пиксели на место. */
static inline int repair(XRectangle *out, const XRectangle *r)
{
    int n = 0;
    const int y0 = r->y, y1 = r->y + r->height;
    const int xs[2] = { r->x, r->x + r->width - 1 };
    for (int s = 0; s < 2; s++) {
        int x = xs[s];
        if (s && x / COLW == xs[0] / COLW) break;
        if (x < 0 || x >= S.w) continue;
        const int sc = x / COLW;
        const Edge *e = edges[sc];
        for (int k = 0, ne = nedges[sc]; k < ne; k++) {
            Win *w = &pool[e[k].win];
            int lx = x - w->x;
            if (lx < 0) continue;
            int lc = lx / COLW;
            if (lc >= w->ncols || !w->vis[lc]) continue;
            int top = e[k].y - w->hgt[lc];
            int a = y0 > top ? y0 : top, b = y1 < e[k].y ? y1 : e[k].y;
            if (b > a)
                out[n++] = (XRectangle){(short)(w->x + lc * COLW), (short)a, COLW, (unsigned short)(b - a)};
        }
    }
    return n;
}

static void full_redraw(void)
{
    XRenderFillRectangle(S.dpy, PictOpSrc, S.pic, &transparent, 0, 0, (unsigned)S.w, (unsigned)S.h);
    for (int i = 0; i <= MAX_WINS; i++) {
        Win *w = &pool[i];
        if (!w->used) continue;
        memset(w->drawn, 0, (size_t)w->ncols);
        w->d_lo = 0; w->d_hi = w->ncols - 1;
    }
    for (int i = 0; i < S.nflakes; i++)
        flakes[i].drawn = 0;
    for (int i = 0; i < nchunks; i++)
        chunks[i].drawn = 0;
}

static void set_input(int on);
static void read_workarea(void);

static void set_timer(int on)
{
    struct itimerspec its;
    memset(&its, 0, sizeof its);
    if (on) {
        its.it_interval.tv_nsec = 1000000000L / S.fps;
        its.it_value = its.it_interval;
    }
    timerfd_settime(S.tfd, 0, &its, NULL);
    S.timer_on = on;
    S.idle = 0;
}

/* Включить или снять паузу. Возвращает 1, если состояние изменилось. */
static int update_pause(void)
{
    const int want = S.user_paused || S.locked || (S.auto_pause && S.blocked);
    if (want == S.paused) return 0;
    S.paused = want;
    if (want) {
        /* Прячем оверлей и останавливаем таймер. Дальше процесс просыпается
         * только по событиям X. */
        nchunks = 0;
        if (S.grab) { S.grab = 0; S.btn = 0; set_input(0); }
        XUnmapWindow(S.dpy, S.win);
        set_timer(0);
    } else {
        XMapRaised(S.dpy, S.win);
        full_redraw();                  /* содержимое скрытого окна не сохраняется */
        set_timer(1);
    }
    if (S.debug) fprintf(stderr, want ? "=== пауза ===\n" : "=== снег идёт ===\n");
    return 1;
}

/* Применить изменения окон: пауза, возобновление или перерисовка. */
static void apply_layout(void)
{
    if (S.area_dirty) {
        /* Изменилась рабочая область (высота панели, разрешение экрана):
         * двигаем оверлей и панель-«землю», геометрию окон считаем заново. */
        const int ox = S.x, oy = S.y, ow = S.w, oh = S.h;
        S.area_dirty = 0;
        read_workarea();
        if (ox != S.x || oy != S.y || ow != S.w || oh != S.h) {
            XMoveResizeWindow(S.dpy, S.win, S.x, S.y, (unsigned)S.w, (unsigned)S.h);
            Win *g = &pool[0];
            g->y = S.h; g->w = S.w;
            ensure_cols(g, (S.w + COLW - 1) / COLW);
            for (int i = 0; i < norder; i++) pool[order[i]].dirty |= D_GEOM;
            S.layout_sig = 0;
            S.need_full = 1;
        }
    }
    int changed = refresh_layout();
    if (changed) validate_balls();
    if (!update_pause() && changed && !S.paused)
        full_redraw();
}

/* "Ctrl+Alt+s" → модификаторы и код клавиши. */
static int parse_hotkey(const char *spec, Hot *out)
{
    char buf[64];
    unsigned mods = 0;
    snprintf(buf, sizeof buf, "%s", spec);
    char *tok = buf, *plus;
    while ((plus = strchr(tok, '+')) && plus[1]) {
        *plus = 0;
        if (!strcasecmp(tok, "ctrl") || !strcasecmp(tok, "control")) mods |= ControlMask;
        else if (!strcasecmp(tok, "alt")) mods |= Mod1Mask;
        else if (!strcasecmp(tok, "shift")) mods |= ShiftMask;
        else if (!strcasecmp(tok, "super") || !strcasecmp(tok, "win")) mods |= Mod4Mask;
        else return -1;
        tok = plus + 1;
    }
    KeySym ks = XStringToKeysym(tok);
    if (ks == NoSymbol) return -1;
    KeyCode kc = XKeysymToKeycode(S.dpy, ks);
    if (!kc) return -1;
    out->keycode = kc; out->mods = mods;
    return 0;
}

/* Глобальная клавиша: сервер сам пришлёт событие, опрашивать ничего не надо.
 * Регистрируем и варианты с NumLock/CapsLock. Возвращает 0 при успехе. */
static int setup_hotkey(const char *spec, Hot *out, const char *what)
{
    static const unsigned locks[4] = {0, LockMask, Mod2Mask, LockMask | Mod2Mask};
    Hot h;
    if (!strcmp(spec, "none")) return -1;
    if (parse_hotkey(spec, &h) < 0) {
        fprintf(stderr, "snow: не понимаю клавишу \"%s\" (пример: Ctrl+Alt+s)\n", spec);
        return -1;
    }
    S.grab_failed = 0;
    for (int i = 0; i < 4; i++)
        XGrabKey(S.dpy, (int)h.keycode, h.mods | locks[i], S.root, False, GrabModeAsync, GrabModeAsync);
    XSync(S.dpy, False);
    if (S.grab_failed) {
        fprintf(stderr, "snow: клавиша %s (%s) уже занята другой программой\n", spec, what);
        return -1;
    }
    *out = h;
    fprintf(stderr, "snow: %s — %s\n", what, spec);
    return 0;
}

static inline int hot_match(const XKeyEvent *k, const Hot *h)
{
    return h->keycode && k->keycode == h->keycode && (k->state & MOD_MASK) == h->mods;
}

/* ---------- режим «с перерывами» ---------- */

static void set_cycle_timer(int sec)
{
    struct itimerspec its;
    memset(&its, 0, sizeof its);
    its.it_value.tv_sec = sec;
    timerfd_settime(S.cfd, 0, &its, NULL);
}

static void set_cycle(int on)
{
    S.cycle = on;
    S.snowing = 1;                      /* и включение, и выключение начинаются со снегопада */
    set_cycle_timer(on ? S.cycle_on : 0);
    S.kick = 1;
    if (S.debug)
        fprintf(stderr, on ? "=== режим с перерывами: %d с из %d ===\n" : "=== снег идёт постоянно ===\n",
                S.cycle_on, S.cycle_period);
}

static void cycle_fire(void)
{
    if (!S.cycle) return;
    S.snowing = !S.snowing;
    set_cycle_timer(S.snowing ? S.cycle_on : S.cycle_period - S.cycle_on);
    S.kick = 1;
    if (S.debug) fprintf(stderr, S.snowing ? "=== снегопад начался ===\n" : "=== перерыв ===\n");
}

/* ---------- блокировка экрана ---------- */

/* Экран блокировки — окно без рамки во весь экран. Запоминаем такие окна по
 * событиям создания, а класс проверяем только когда окно показывают. */
#define MAX_FULLW 8
static struct { Window id; int mapped; } fullw[MAX_FULLW];

static int fullw_find(Window id)
{
    for (int i = 0; i < MAX_FULLW; i++)
        if (fullw[i].id == id) return i;
    return -1;
}

static void fullw_track(Window id, int full)
{
    int i = fullw_find(id);
    if (full && i < 0) {
        i = fullw_find(None);
        if (i >= 0) { fullw[i].id = id; fullw[i].mapped = 0; }
    } else if (!full && i >= 0) {
        fullw[i].id = None; fullw[i].mapped = 0;
    }
}

static int is_locker(Window id)
{
    XWindowAttributes a;
    if (!XGetWindowAttributes(S.dpy, id, &a) || a.class != InputOutput) return 0;
    XClassHint ch = {NULL, NULL};
    int yes = 0;
    if (XGetClassHint(S.dpy, id, &ch)) {
        const char *n[2] = {ch.res_name, ch.res_class};
        for (int i = 0; i < 2; i++)
            if (n[i] && (strcasestr(n[i], "screensaver") || strcasestr(n[i], "lock"))) yes = 1;
        if (ch.res_name) XFree(ch.res_name);
        if (ch.res_class) XFree(ch.res_class);
    }
    return yes;
}

static void update_locked(void)
{
    int l = 0;
    for (int i = 0; i < MAX_FULLW; i++)
        if (fullw[i].id != None && fullw[i].mapped) l = 1;
    if (l != S.locked && S.debug)
        fprintf(stderr, l ? "=== экран заблокирован ===\n" : "=== экран разблокирован ===\n");
    S.locked = l;
}

/* Область ввода оверлея меняется только по нажатию и отпусканию клавиши
 * снежков: зажата — оверлей ловит мышь, отпущена — всё проходит насквозь. */
static void set_input(int on)
{
    if (on) XShapeCombineMask(S.dpy, S.win, ShapeInput, 0, 0, None, ShapeSet);
    else    XShapeCombineRectangles(S.dpy, S.win, ShapeInput, 0, 0, NULL, 0, ShapeSet, Unsorted);
}

/* Порядок важен: стираем старые снежинки → правим сугробы → чиним задетое →
 * рисуем снежинки. Пиксели через наш процесс не проходят. */
static void render(void)
{
    int ne = 0, nr = 0, nk = 0, nd[CLS_COUNT] = {0};

    for (int i = 0; i < nchunks; ) {
        Chunk *k = &chunks[i];
        if (k->drawn) {
            erase_rects[ne] = (XRectangle){k->px, k->py, COLW, k->mass};
            nr += repair(&repair_rects[nr], &erase_rects[ne]);
            ne++;
            k->drawn = 0;
        }
        if (k->dead) {                          /* удаляем, переставляя последний на его место */
            *k = chunks[--nchunks];
            continue;
        }
        int x = (int)k->x, y = (int)k->y;
        if (x < 0) x = 0; else if (x > S.w - COLW) x = S.w - COLW;
        chunk_rects[nk++] = (XRectangle){(short)x, (short)y, COLW, k->mass};
        k->px = (int16_t)x; k->py = (int16_t)y; k->drawn = 1;
        i++;
    }

    for (int i = 0; i < S.nflakes; i++) {
        Flake *f = &flakes[i];

        if (f->drawn) {
            int k = flake_rects(&erase_rects[ne], f->dcls, f->px, f->py);
            for (int j = 0; j < k; j++)
                nr += repair(&repair_rects[nr], &erase_rects[ne + j]);
            ne += k;
            f->drawn = 0;
        }
        if (f->y < -2.0f)
            continue;                           /* ещё над экраном */

        int x = f->x, y = (int)f->y, c = f->cls;
        nd[c] += flake_rects(&draw_rects[c][nd[c]], c, x, y);
        f->px = (int16_t)x; f->py = (int16_t)y;
        f->dcls = (uint8_t)c; f->drawn = 1;
    }

    if (ne)
        XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &transparent, erase_rects, ne);

    for (int i = 0; i <= MAX_WINS; i++) {
        Win *w = &pool[i];
        if (!w->used || w->d_hi < w->d_lo) continue;
        sync_win(w, w->d_lo, w->d_hi);
    }
    flush_clear();
    flush_fill();

    if (nr)
        XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &drift_color, repair_rects, nr);

    /* Снежки рисуем каждый кадр поверх сугробов: их мало, а стирание снежинок
     * иначе оставляло бы в них дырки. */
    int nb = 0, ns = 0, ndk = 0, nor = 0, nrd = 0;
    for (int i = 0; i < MAX_BALLS; i++)
        if (balls[i].state != B_FREE && !balls[i].hidden) ball_spans(&balls[i], &nb, &ns);
    if (nb) {
        snowman_deco(&ndk, &nor, &nrd);
        XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &ball_color, ball_body, nb);
        if (ns)  XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &shade_color, ball_shade, ns);
        if (nrd) XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &red_color, deco_red, nrd);
        if (ndk) XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &dark_color, deco_dark, ndk);
        if (nor) XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &orange_color, deco_orange, nor);
    }

    for (int c = 0; c < CLS_COUNT; c++)
        if (nd[c])
            XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &cls_color[c], draw_rects[c], nd[c]);
    if (nk)
        XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &drift_color, chunk_rects, nk);
}

/* ---------- X11 ---------- */

/* Рабочая область (экран без панели). Нижняя граница — это «земля». */
static void read_workarea(void)
{
    int sw = DisplayWidth(S.dpy, S.scr), sh = DisplayHeight(S.dpy, S.scr);
    S.sw = sw; S.sh = sh;
    S.x = 0; S.y = 0; S.w = sw; S.h = sh;

    long v[4];
    if (get_prop32(S.root, S.a_workarea, XA_CARDINAL, v, 4) == 4
        && v[2] > 0 && v[3] > 0) {
        S.x = (int)v[0]; S.y = (int)v[1]; S.w = (int)v[2]; S.h = (int)v[3];
    }
    /* Окно размером ровно с монитор Muffin считает полноэкранным (и прячет
     * панель). Поэтому оверлей всегда хотя бы на пиксель меньше экрана. */
    if (S.w == sw && S.h == sh)
        S.h = sh - 1;
    if (S.w > MAX_SCOLS * COLW)
        S.w = MAX_SCOLS * COLW;
}

static void init_atoms(void)
{
    static const char *skip[] = {
        "_NET_WM_WINDOW_TYPE_DESKTOP", "_NET_WM_WINDOW_TYPE_DOCK", "_NET_WM_WINDOW_TYPE_MENU",
        "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", "_NET_WM_WINDOW_TYPE_POPUP_MENU",
        "_NET_WM_WINDOW_TYPE_TOOLTIP", "_NET_WM_WINDOW_TYPE_NOTIFICATION",
        "_NET_WM_WINDOW_TYPE_SPLASH", "_NET_WM_WINDOW_TYPE_DND", "_NET_WM_WINDOW_TYPE_COMBO",
    };
    S.a_list   = XInternAtom(S.dpy, "_NET_CLIENT_LIST_STACKING", False);
    S.a_workarea = XInternAtom(S.dpy, "_NET_WORKAREA", False);
    S.a_state  = XInternAtom(S.dpy, "_NET_WM_STATE", False);
    S.a_hidden = XInternAtom(S.dpy, "_NET_WM_STATE_HIDDEN", False);
    S.a_maxv   = XInternAtom(S.dpy, "_NET_WM_STATE_MAXIMIZED_VERT", False);
    S.a_maxh   = XInternAtom(S.dpy, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
    S.a_full   = XInternAtom(S.dpy, "_NET_WM_STATE_FULLSCREEN", False);
    S.a_type   = XInternAtom(S.dpy, "_NET_WM_WINDOW_TYPE", False);
    S.a_fext   = XInternAtom(S.dpy, "_NET_FRAME_EXTENTS", False);
    S.a_gext   = XInternAtom(S.dpy, "_GTK_FRAME_EXTENTS", False);
    S.nskip = (int)(sizeof skip / sizeof skip[0]);
    for (int i = 0; i < S.nskip; i++)
        S.a_skip[i] = XInternAtom(S.dpy, skip[i], False);
}

static int create_overlay(void)
{
    XVisualInfo vi;
    if (!XMatchVisualInfo(S.dpy, S.scr, 32, TrueColor, &vi)) {
        fprintf(stderr, "snow: нет 32-битного визуала (нужен композитор)\n");
        return -1;
    }

    XSetWindowAttributes at;
    at.override_redirect = True;
    at.colormap          = XCreateColormap(S.dpy, S.root, vi.visual, AllocNone);
    at.background_pixel  = 0;
    at.border_pixel      = 0;
    at.event_mask        = ButtonPressMask | ButtonReleaseMask | PointerMotionMask | ExposureMask;
    S.win = XCreateWindow(S.dpy, S.root, S.x, S.y, (unsigned)S.w, (unsigned)S.h, 0,
                          32, InputOutput, vi.visual,
                          CWOverrideRedirect | CWColormap | CWBackPixel | CWBorderPixel | CWEventMask,
                          &at);

    XClassHint ch = {(char *)"snow", (char *)"Snow"};
    XSetClassHint(S.dpy, S.win, &ch);
    XStoreName(S.dpy, S.win, "snow");

    Atom notif = XInternAtom(S.dpy, "_NET_WM_WINDOW_TYPE_NOTIFICATION", False);
    XChangeProperty(S.dpy, S.win, S.a_type, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&notif, 1);

    /* Пустая область ввода: все клики и движения мыши проходят насквозь. */
    XShapeCombineRectangles(S.dpy, S.win, ShapeInput, 0, 0, NULL, 0, ShapeSet, Unsorted);

    XRenderPictFormat *pf = XRenderFindVisualFormat(S.dpy, vi.visual);
    if (!pf) {
        fprintf(stderr, "snow: XRender не знает формат визуала\n");
        return -1;
    }
    S.pic = XRenderCreatePicture(S.dpy, S.win, pf, 0, NULL);

    XMapRaised(S.dpy, S.win);
    return 0;
}

static void handle_event(XEvent *e)
{
    switch (e->type) {
    case PropertyNotify: {
        Atom a = e->xproperty.atom;
        if (e->xproperty.window == S.root) {
            if (a == S.a_list) { S.list_dirty = 1; S.layout_dirty = 1; }
            else if (a == S.a_workarea) S.area_dirty = 1;      /* панель или экран изменились */
        } else if (a == S.a_state || a == S.a_type || a == S.a_fext || a == S.a_gext) {
            Win *w = find_win(e->xproperty.window);
            if (w) { w->dirty |= D_PROPS; S.layout_dirty = 1; }
        }
        break;
    }
    case KeyPress:
        if (e->xkey.keycode == S.ball_keycode) {
            if (!S.grab && !S.paused) {
                S.grab = 1; S.btn = 0; S.click = 0;
                S.ptr_x = e->xkey.x_root - S.x; S.ptr_y = e->xkey.y_root - S.y;
                set_input(1);
            }
        } else if (hot_match(&e->xkey, &S.pause_hot)) {
            S.user_paused = !S.user_paused;
        } else if (hot_match(&e->xkey, &S.cycle_hot)) {
            set_cycle(!S.cycle);
        }
        break;
    case Expose:
        if (e->xexpose.count == 0) S.need_full = 1;        /* например, после сна */
        break;
    case CreateNotify:
        if (e->xcreatewindow.parent == S.root && e->xcreatewindow.override_redirect &&
            e->xcreatewindow.width >= S.sw && e->xcreatewindow.height >= S.sh)
            fullw_track(e->xcreatewindow.window, 1);
        break;
    case DestroyNotify:
        if (e->xdestroywindow.event == S.root) {
            fullw_track(e->xdestroywindow.window, 0);
            update_locked();
        }
        break;
    case KeyRelease:
        if (e->xkey.keycode == S.ball_keycode && S.grab) {
            S.grab = 0; S.btn = 0;
            set_input(0);
        }
        break;
    case MotionNotify:
        S.ptr_x = e->xmotion.x; S.ptr_y = e->xmotion.y;
        break;
    case ButtonPress:
        S.ptr_x = e->xbutton.x; S.ptr_y = e->xbutton.y;
        if (e->xbutton.button == Button1) { S.btn = 1; S.click = 1; }
        else if (e->xbutton.button == Button3) S.click = 3;
        break;
    case ButtonRelease:
        if (e->xbutton.button == Button1) S.btn = 0;
        break;
    case ConfigureNotify: {
        if (e->xconfigure.event == S.root && e->xconfigure.override_redirect &&
            e->xconfigure.window != S.win) {
            fullw_track(e->xconfigure.window,
                        e->xconfigure.width >= S.sw && e->xconfigure.height >= S.sh);
            update_locked();
        }
        Win *w = find_win(e->xconfigure.window);
        if (w) { w->dirty |= D_GEOM; S.layout_dirty = 1; }
        break;
    }
    case MapNotify: {
        if (e->xmap.event == S.root) {
            int i = fullw_find(e->xmap.window);
            if (i >= 0 && is_locker(e->xmap.window)) { fullw[i].mapped = 1; update_locked(); }
        }
        Win *w = find_win(e->xmap.window);
        if (w) { w->dirty |= D_GEOM; S.layout_dirty = 1; }
        break;
    }
    case UnmapNotify: {
        if (e->xunmap.event == S.root) {
            int i = fullw_find(e->xunmap.window);
            if (i >= 0) { fullw[i].mapped = 0; update_locked(); }
        }
        Win *w = find_win(e->xunmap.window);
        if (w) { w->dirty |= D_GEOM; S.layout_dirty = 1; }
        break;
    }
    default:
        break;
    }
}

/* ---------- настройки ---------- */

static char cfg_pause_key[64] = "Ctrl+Alt+s";
static char cfg_cycle_key[64] = "Ctrl+Alt+c";
static char cfg_ball_key[64]  = "Control_R";
static int  cfg_start_paused, cfg_snowballs = 1;

static int cfg_bool(const char *v)
{
    return !strcasecmp(v, "on") || !strcasecmp(v, "yes") || !strcasecmp(v, "true") || !strcmp(v, "1");
}

static char *trim(char *p)
{
    while (*p == ' ' || *p == '\t') p++;
    char *e = p + strlen(p);
    while (e > p && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r')) *--e = 0;
    return p;
}

/* Файл вида «ключ = значение», # — комментарий. Отсутствие файла не ошибка. */
static void load_config(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim(line), *v = trim(eq + 1);
        if (!*k || !*v) continue;
        if      (!strcmp(k, "flakes"))       S.nflakes = atoi(v);
        else if (!strcmp(k, "fps"))          S.fps = atoi(v);
        else if (!strcmp(k, "accumulation")) S.accum = atoi(v);
        else if (!strcmp(k, "pause_key"))    snprintf(cfg_pause_key, sizeof cfg_pause_key, "%s", v);
        else if (!strcmp(k, "cycle_key"))    snprintf(cfg_cycle_key, sizeof cfg_cycle_key, "%s", v);
        else if (!strcmp(k, "snowball_key")) snprintf(cfg_ball_key, sizeof cfg_ball_key, "%s", v);
        else if (!strcmp(k, "snowballs"))    cfg_snowballs = cfg_bool(v);
        else if (!strcmp(k, "mode"))         S.cycle = !strcasecmp(v, "cycle");
        else if (!strcmp(k, "cycle_snow_seconds"))   S.cycle_on = atoi(v);
        else if (!strcmp(k, "cycle_period_seconds")) S.cycle_period = atoi(v);
        else if (!strcmp(k, "pause_when_maximized")) S.auto_pause = cfg_bool(v);
        else if (!strcmp(k, "start_paused")) cfg_start_paused = cfg_bool(v);
        else fprintf(stderr, "snow: неизвестный ключ в конфиге: %s\n", k);
    }
    fclose(f);
}

static void usage(const char *argv0)
{
    fprintf(stderr,
        "использование: %s [-c конфиг] [-n снежинок] [-f fps] [-a накопление]\n"
        "       [-k клавиша_паузы] [-K клавиша_режима] [-b клавиша_снежков] [-C] [-M] [-w] [-d]\n"
        "настройки по умолчанию: ~/.config/snow/snow.conf\n", argv0);
}

int main(int argc, char **argv)
{
    S.fps = 20;
    S.nflakes = 300;
    S.accum = 1;
    S.cycle_on = 120;
    S.cycle_period = 600;
    S.held = S.roll = -1;

    /* Порядок: значения по умолчанию → конфиг → ключи командной строки. */
    char cfg_path[512];
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (xdg && *xdg) snprintf(cfg_path, sizeof cfg_path, "%s/snow/snow.conf", xdg);
    else snprintf(cfg_path, sizeof cfg_path, "%s/.config/snow/snow.conf", home ? home : ".");
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "-c")) snprintf(cfg_path, sizeof cfg_path, "%s", argv[i + 1]);
    load_config(cfg_path);

    int opt, warm = 0;
    while ((opt = getopt(argc, argv, "c:n:f:a:k:K:b:CMwdh")) != -1) {
        switch (opt) {
        case 'c': break;
        case 'n': S.nflakes = atoi(optarg); break;
        case 'f': S.fps = atoi(optarg); break;
        case 'a': S.accum = atoi(optarg); break;
        case 'k': snprintf(cfg_pause_key, sizeof cfg_pause_key, "%s", optarg); break;
        case 'K': snprintf(cfg_cycle_key, sizeof cfg_cycle_key, "%s", optarg); break;
        case 'b': snprintf(cfg_ball_key, sizeof cfg_ball_key, "%s", optarg); break;
        case 'C': S.cycle = 1; break;
        case 'M': S.auto_pause = 1; break;
        case 'w': warm = 1; break;
        case 'd': S.debug = 1; break;
        default:
            usage(argv[0]);
            return opt == 'h' ? 0 : 2;
        }
    }
    if (S.nflakes < 1) S.nflakes = 1;
    if (S.nflakes > MAX_FLAKES) S.nflakes = MAX_FLAKES;
    if (S.fps < 5) S.fps = 5;
    if (S.fps > 60) S.fps = 60;
    if (S.accum < 1) S.accum = 1;
    if (S.accum > 20) S.accum = 20;
    if (S.cycle_period < 20) S.cycle_period = 20;
    if (S.cycle_on < 5) S.cycle_on = 5;
    if (S.cycle_on > S.cycle_period - 5) S.cycle_on = S.cycle_period - 5;
    if (!cfg_snowballs) snprintf(cfg_ball_key, sizeof cfg_ball_key, "none");
    S.dt = 1.0f / (float)S.fps;

    S.dpy = XOpenDisplay(NULL);
    if (!S.dpy) {
        fprintf(stderr, "snow: не удалось открыть дисплей X11\n");
        return 1;
    }
    S.scr  = DefaultScreen(S.dpy);
    S.root = RootWindow(S.dpy, S.scr);
    XSetErrorHandler(on_xerror);

    int ev, err;
    if (!XShapeQueryExtension(S.dpy, &ev, &err) || !XRenderQueryExtension(S.dpy, &ev, &err)) {
        fprintf(stderr, "snow: нужны расширения SHAPE и RENDER\n");
        return 1;
    }

    /* Второй экземпляр не нужен: два оверлея удвоили бы нагрузку. */
    Atom a_sel = XInternAtom(S.dpy, "_SNOW_OVERLAY_RUNNING", False);
    if (XGetSelectionOwner(S.dpy, a_sel) != None) {
        fprintf(stderr, "snow: уже запущен\n");
        return 3;
    }

    init_atoms();
    read_workarea();
    if (create_overlay() < 0)
        return 1;
    XSetSelectionOwner(S.dpy, a_sel, S.win, CurrentTime);

    for (int i = 0; i < SIN_N; i++)
        sin_tab[i] = sinf((float)i * (6.2831853f / SIN_N));

    cls_color[CLS_FAR]  = premul(0.86f, 0.90f, 0.96f, 0.55f);
    cls_color[CLS_MID]  = premul(0.93f, 0.95f, 0.98f, 0.78f);
    cls_color[CLS_NEAR] = premul(1.00f, 1.00f, 1.00f, 0.92f);
    drift_color         = premul(0.95f, 0.97f, 1.00f, 0.96f);
    ball_color          = premul(1.00f, 1.00f, 1.00f, 1.00f);
    shade_color         = premul(0.80f, 0.85f, 0.93f, 1.00f);
    dark_color          = premul(0.12f, 0.12f, 0.16f, 1.00f);
    orange_color        = premul(0.93f, 0.48f, 0.12f, 1.00f);
    red_color           = premul(0.70f, 0.16f, 0.18f, 1.00f);

    /* Верхний край панели: нижний край оверлея, снег с краёв не осыпается. */
    Win *g = &pool[0];
    g->used = 1;
    g->x = 0; g->y = S.h; g->w = S.w; g->h = 1;
    g->maxh = GROUND_MAXH;
    g->flags = F_SURFACE | F_WALLS;
    g->seed = 77;
    g->d_lo = 0; g->d_hi = -1;
    ensure_cols(g, (S.w + COLW - 1) / COLW);

    S.rng = (uint32_t)getpid() * 2654435761u ^ 0x9e3779b9u;
    if (!S.rng) S.rng = 1;
    for (int i = 0; i < S.nflakes; i++)
        flake_spawn(&flakes[i], warm ? 2 : 1);

    setup_hotkey(cfg_pause_key, &S.pause_hot, "пауза и продолжение");
    setup_hotkey(cfg_cycle_key, &S.cycle_hot, "режим с перерывами");

    if (strcmp(cfg_ball_key, "none") != 0) {
        KeySym ks = XStringToKeysym(cfg_ball_key);
        KeyCode kc = ks == NoSymbol ? 0 : XKeysymToKeycode(S.dpy, ks);
        if (!kc)
            fprintf(stderr, "snow: не понимаю клавишу снежков \"%s\" (пример: Control_R)\n", cfg_ball_key);
        else {
            /* Без автоповтора: пока клавишу держат, приходит только нажатие. */
            XkbSetDetectableAutoRepeat(S.dpy, True, NULL);
            S.grab_failed = 0;
            XGrabKey(S.dpy, kc, AnyModifier, S.root, False, GrabModeAsync, GrabModeAsync);
            XSync(S.dpy, False);
            if (S.grab_failed)
                fprintf(stderr, "snow: клавиша снежков %s уже занята другой программой\n", cfg_ball_key);
            else {
                S.ball_keycode = kc;
                fprintf(stderr, "snow: снежки — держите %s и ведите мышью по сугробу\n", cfg_ball_key);
            }
        }
    }

    /* Слушаем список окон, рабочую область и появление окон верхнего уровня
     * (для экрана блокировки); дальше — только по событиям. */
    XSelectInput(S.dpy, S.root, PropertyChangeMask | SubstructureNotifyMask);
    S.list_dirty = S.layout_dirty = 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    S.tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    S.cfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (S.tfd < 0 || S.cfd < 0) { perror("snow: timerfd_create"); return 1; }
    set_timer(1);
    set_cycle(S.cycle);
    S.user_paused = cfg_start_paused;

    /* SIGUSR1 — пауза, SIGUSR2 — режим с перерывами. Через signalfd, чтобы
     * сигнал нельзя было пропустить между проверкой и засыпанием. */
    sigset_t usr;
    sigemptyset(&usr);
    sigaddset(&usr, SIGUSR1);
    sigaddset(&usr, SIGUSR2);
    sigprocmask(SIG_BLOCK, &usr, NULL);
    const int sfd = signalfd(-1, &usr, SFD_CLOEXEC | SFD_NONBLOCK);

    struct pollfd fds[4] = {
        { .fd = ConnectionNumber(S.dpy), .events = POLLIN },
        { .fd = S.tfd,                   .events = POLLIN },
        { .fd = sfd,                     .events = POLLIN },
        { .fd = S.cfd,                   .events = POLLIN },
    };

    XFlush(S.dpy);
    while (!quit_flag) {
        for (;;) {
            while (XPending(S.dpy)) {
                XEvent e;
                XNextEvent(S.dpy, &e);
                handle_event(&e);
            }
            if (update_pause())             /* клавиша, сигнал или блокировка экрана */
                XFlush(S.dpy);
            /* На паузе кадров нет, поэтому изменения окон применяем сразу.
             * Запросы к серверу могли принести новые события: проверяем ещё раз. */
            if (S.paused && (S.layout_dirty || S.area_dirty)) {
                apply_layout();
                XFlush(S.dpy);
                continue;
            }
            break;
        }
        /* Таймер кадров стоит, пока рисовать нечего; будим его, когда что-то случилось. */
        if (!S.paused && !S.timer_on &&
            (S.kick || S.layout_dirty || S.area_dirty || S.grab || S.need_full))
            set_timer(1);
        S.kick = 0;

        if (poll(fds, 4, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[0].revents & (POLLERR | POLLHUP))
            break;                          /* X-сервер закрылся */
        if (fds[2].revents & POLLIN) {
            struct signalfd_siginfo si;
            while (read(sfd, &si, sizeof si) == (ssize_t)sizeof si) {
                if (si.ssi_signo == SIGUSR1) S.user_paused = !S.user_paused;
                else if (si.ssi_signo == SIGUSR2) set_cycle(!S.cycle);
            }
        }
        if (fds[3].revents & POLLIN) {
            uint64_t n;
            if (read(S.cfd, &n, sizeof n) == (ssize_t)sizeof n)
                cycle_fire();
        }
        if (fds[1].revents & POLLIN) {
            uint64_t ticks;
            if (read(S.tfd, &ticks, sizeof ticks) != (ssize_t)sizeof ticks)
                continue;
            /* Изменения окон копим и применяем раз в кадр, а не на каждое событие. */
            if (S.layout_dirty || S.area_dirty)
                apply_layout();
            if (S.paused) { XFlush(S.dpy); continue; }
            if (S.need_full) { full_redraw(); S.need_full = 0; }
            /* Пропущенные тики не догоняем: один шаг физики на кадр. */
            S.tick++;
            physics_step();
            balls_step();
            if (nchunks) chunks_step();
            if (S.balls_moved) { full_redraw(); S.balls_moved = 0; }
            render();
            XFlush(S.dpy);

            /* Снегопад на перерыве и всё улеглось — останавливаем таймер кадров.
             * Сугробы остаются на экране, процесс спит до следующего события. */
            int busy = S.snowing || S.airborne || nchunks || S.grab || S.layout_dirty;
            for (int i = 0; i < MAX_BALLS && !busy; i++)
                busy = balls[i].state == B_FALL || balls[i].state == B_HELD;
            if (busy) S.idle = 0;
            else if (++S.idle > 3) set_timer(0);
        }
    }

    XDestroyWindow(S.dpy, S.win);
    XCloseDisplay(S.dpy);
    return 0;
}
