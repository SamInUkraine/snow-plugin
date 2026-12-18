/*
 * snow — «живий сніг» для Cinnamon/X11.
 *
 * Сніг падає поверх робочого столу, осідає на верхніх краях вікон і на
 * панелі, осипається, коли вікно зсувають; з нього можна катати сніжки й
 * збирати сніговиків. Окремий процес, малює через XRender, спить на
 * подіях.
 *
 * Збирання:    bash build.sh
 * Налаштування: ~/.config/snow/snow.conf (приклад — snow.conf.example), ключі
 *            командного рядка їх перевизначають:
 *   -c файл   інший конфіг
 *   -n N      кількість сніжинок (1..5000)    -f N   кадрів за секунду (5..60)
 *   -a N      швидкість накопичення (1..20)
 *   -k клав   пауза/продовження (Ctrl+Alt+s)  -K клав  режим «з перервами» (Ctrl+Alt+c)
 *   -b клав   сніжки, тримати (Control_R)     "none" вимикає клавішу
 *   -R клав   перезапуск: усе з чистого аркуша, конфіг перечитується (Ctrl+Alt+r)
 *   -C        почати в режимі «з перервами»   -M     автопауза при розгорнутому вікні
 *   -w        сніг одразу по всьому екрану    -d     налагоджувальний вивід
 * Сигнали:   SIGUSR1 — пауза/продовження, SIGUSR2 — режим «з перервами».
 * Сніжки:    тримаючи клавішу, вести мишею по замету; ліва кнопка — взяти й
 *            перенести; права — розсипати.
 */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/Xproto.h>
#include <X11/XKBlib.h>
#include <X11/extensions/shape.h>
#include <X11/extensions/Xrender.h>
#include <X11/extensions/sync.h>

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

#define MAX_FLAKES  5000
#define SIN_N       256        /* розмір таблиці синусів (степінь двійки) */

#define COLW        2          /* ширина колонки замету, px */
#define MAX_WINS    96
#define MAX_EDGES   6          /* країв один під одним в одній колонці екрана */
#define MAX_SCOLS   4096       /* екран до 8192 px завширшки */
#define WIN_MAXH    30         /* межа висоти замету на вікні, px */
#define GROUND_MAXH 30         /* межа висоти замету на панелі, px */
#define REPOSE      2          /* макс. перепад сусідніх колонок (≈45°) */
#define MIN_TOP     6          /* вікна з краєм вище за це сніг не тримають */
#define RECT_BUF    2048
#define MAX_CHUNKS  4000       /* грудки снігу, що осипається */
#define CHUNK_H     5          /* висота однієї грудки, px */
#define GRAVITY     900.0f     /* px/с² */
#define SHED_GRACE  10         /* тіків: вікно зникло з екрана, а причина надійшла пізніше */
#define MAX_BALLS   12
#define BALL_MAXR   26.0f      /* межа радіуса сніжки, px */
#define MAX_TRAPS   600
#define WIPE_BAND   6          /* висота смуги, якими вітер зриває суцільний сніг */

/* Три «шари» снігу: дальній, середній, ближній. */
enum { CLS_FAR, CLS_MID, CLS_NEAR, CLS_COUNT };

typedef struct {
    float x0, y;       /* базова позиція (без погойдування) */
    float vy;          /* швидкість падіння, px/с */
    float phase;       /* фаза погойдування, в одиницях таблиці синусів */
    float freq;        /* швидкість фази, одиниць/с */
    float amp;         /* амплітуда погойдування, px */
    int16_t x;         /* поточний x з погойдуванням */
    int16_t px, py;    /* де намальована зараз */
    uint8_t cls;       /* шар */
    uint8_t dcls;      /* шар, яким намальована (для стирання) */
    uint8_t drawn;
    uint8_t parked;    /* снігопад на перерві: сніжинка чекає за екраном */
} Flake;

/* Грудка снігу, що зірвалася з вікна: падає з прискоренням і знову лягає в замет. */
typedef struct {
    float x, y, vx, vy;
    int16_t px, py;    /* де намальована */
    uint8_t mass;      /* висота в px (ширина — одна колонка) */
    uint8_t delay;     /* тіків до початку падіння (щоб сипалося, а не падало плитою) */
    uint8_t drawn, dead;
    uint8_t ghost;     /* сніговий пил з-під снігоприбирача: малюється як сніжинка й тане в повітрі */
    uint8_t cls, dcls; /* яким шаром сніжинок малюється / намальована */
    uint8_t life;      /* скільки кадрів їй лишилося */
    uint8_t jit;       /* розкид швидкості падіння */
} Chunk;

/* Сніжка: тверде коло. Лежить на краю вікна, на панелі або на іншій сніжці. */
enum { B_FREE, B_REST, B_FALL, B_HELD };
typedef struct {
    float   x, y, r;   /* центр і радіус */
    float   area;      /* площа (маса) — росте, поки сніжку котять по снігу */
    float   vy;
    uint8_t state;
    uint8_t hidden;    /* вікно-опора на іншому робочому столі: сніжка чекає на нього там */
    int8_t  sup_ball;  /* на якій сніжці лежить, -1 — на вікні або панелі */
    uint8_t sup_win;   /* на якому вікні лежить (індекс у pool) */
    Window  sup_id;    /* id id цього вікна, щоб не сплутати з новим у тому самому слоті */
    int     sy;        /* y y краю, на якому лежить */
    float   sbx, sby;  /* де була опорна сніжка, коли ми на неї лягли */
    unsigned seed;     /* розташування ямок на поверхні */
    Picture grad;      /* градієнт-«об'єм», побудований під положення (gx, gy) і радіус gr */
    float   gx, gy, gr;
    float   vx;        /* горизонтальна швидкість, поки летить */
    uint8_t nostack;   /* збита машиною: летить уперед і на інші сніжки не стає */
} Ball;

enum { D_GEOM = 1, D_PROPS = 2 };
enum {
    F_VIEWABLE = 1,    /* вікно на екрані (не згорнуте, на поточному столі) */
    F_HIDDEN   = 2,    /* _NET_WM_STATE_HIDDEN */
    F_MAX      = 4,    /* розгорнуте по обох осях */
    F_FULL     = 8,    /* повноекранне */
    F_SKIPTYPE = 16,   /* панель, робочий стіл, меню, підказка тощо. */
    F_SURFACE  = 32,   /* тримає сніг на верхньому краї */
    F_OCCLUDER = 64,   /* затуляє замети вікон під ним */
    F_WALLS    = 128,  /* сніг не осипається з країв («земля») */
};

typedef struct {
    Window   id;
    int      used;
    int      x, y, w, h;        /* видима рамка в координатах оверлея */
    int      cx, cy, cw, ch;    /* клієнтське вікно в координатах екрана */
    int      fe[4];             /* _NET_FRAME_EXTENTS: left, right, top, bottom */
    int      ge[4];             /* _GTK_FRAME_EXTENTS (невидимі тіні CSD) */
    unsigned flags, dirty;
    int      maxh;
    int      inited;            /* геометрію вже читали */
    unsigned seed;              /* для нерівного верху замету */
    long     lost_tick;         /* коли перестало тримати сніг */
    int      rem;               /* залишок зсуву менший за одну колонку, px */
    int      ncols, cap;
    uint8_t *hgt;               /* карта висот */
    uint8_t *drawn;             /* що зараз намальовано */
    uint8_t *vis;               /* колонку не затуляє вікно вище */
    int      d_lo, d_hi;        /* діапазон змінених колонок */
} Win;

typedef struct { int16_t y; uint8_t win; } Edge;
typedef struct { unsigned keycode, mods; } Hot;
#define MOD_MASK (ControlMask | Mod1Mask | ShiftMask | Mod4Mask)

static struct {
    Display *dpy;
    int      scr;
    Window   root, win;
    Picture  pic;
    int      x, y, w, h;          /* геометрія оверлея */
    int      fps;
    int      nflakes;
    int      accum;               /* множник накопичення */
    int      debug;
    float    dt;
    float    wind_phase;
    uint32_t rng;
    int      layout_dirty, list_dirty;
    long     tick;
    int      tfd;                 /* таймер кадрів */
    int      blocked;             /* є розгорнуте/повноекранне вікно */
    int      auto_pause;          /* -M: пауза при розгорнутих вікнах */
    int      user_paused;         /* пауза за клавішею або сигналом */
    int      paused;
    Hot      pause_hot, cycle_hot, restart_hot;
    /* заметіль, поки за комп'ютером нікого немає */
    int      flake_target;        /* скільки сніжинок має бути; зайві зникають, долетівши до землі */
    int      base_flakes, cycle_saved;   /* що було до заметілі */
    int      bliz_on;             /* idle_blizzard */
    int      idle_start, cover;   /* секунд простою до початку; секунд, за які екран замітає цілком */
    int      bliz;                /* заметіль триває */
    float    bliz_t;              /* скільки секунд вона триває */
    float    flood;               /* висота суцільного снігу над панеллю, px */
    int      wipe;                /* порив вітру здуває сніг після заметілі */
    float    wipe_x;              /* x його фронту біля самої панелі */
    int      wipe_col;
    float    gust;                /* швидкість цього вітру, px/с */
    int      flood_clear;         /* до якого x вітер уже здув суцільний сніг (по верхньому краю) */
    float    speed, windk;        /* множники швидкості падіння й вітру */
    int      accum_k;
    int      has_full;            /* є повноекранне вікно (кіно, гра) */
    int      sync_ev;
    XSyncCounter idle_counter;
    XSyncAlarm   idle_alarm, active_alarm;
    int      inset;               /* скільки колонок біля країв вікна сніг не займає (заокруглені кути) */
    int      plow_on;             /* restart_plow */
    int      plow;                /* їде снігоприбиральна машина */
    float    plow_x;              /* x її заднього краю */
    int      plow_col;            /* до якої колонки панель уже розчищено */
    int      restart;             /* перезапуск за клавішею */
    int      timer_on, idle;      /* таймер кадрів іде; скільки кадрів поспіль нема чого малювати */
    int      snowing;             /* нові сніжинки з'являються */
    int      airborne;            /* сніжинок у повітрі */
    int      cycle;               /* режим «з перервами» */
    int      cycle_on, cycle_period;   /* секунд снігопаду / довжина всього циклу */
    int      cfd;                 /* таймер циклу */
    int      locked;              /* екран заблоковано */
    int      need_full, area_dirty, kick;
    int      sw, sh;              /* розмір екрана */
    Atom     a_workarea;
    int      grab_failed;
    unsigned ball_keycode;        /* клавіша сніжок */
    int      grab;                /* клавішу сніжок затиснуто */
    int      ptr_x, ptr_y, btn;   /* миша над оверлеєм (лише поки клавішу затиснуто) */
    int      click;               /* необроблене клацання: 1 — взяти, 3 — розсипати */
    int      held, roll;          /* сніжка в руці / яку котимо, -1 — немає */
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
static XRectangle   erase_rects[MAX_FLAKES * 2 + MAX_CHUNKS * 2];
static Ball         balls[MAX_BALLS];
static XTrapezoid   traps[MAX_TRAPS];
static int          ntraps;
static XRenderPictFormat *a8_fmt;
/* суцільні кольори для згладжених фігур */
static Picture      p_dimple, p_dark, p_orange, p_red, p_body, p_bdark, p_glass, p_steel, p_beacon, p_tyre;
static XRectangle   draw_rects[CLS_COUNT][MAX_FLAKES * 2 + MAX_CHUNKS * 2];
static XRectangle   fill_buf[RECT_BUF], clear_buf[RECT_BUF], frac_buf[3][RECT_BUF];
static int          nfill, nclear, nfrac[3];
static XRenderColor frac_color[3];
static XRenderColor cls_color[CLS_COUNT], drift_color, flood_color;
static const XRenderColor transparent = {0, 0, 0, 0};

static Win     pool[MAX_WINS + 1];           /* pool[0] — «земля» */
static uint8_t order[MAX_WINS];              /* вікна знизу вгору */
static int     norder;
static Edge    edges[MAX_SCOLS][MAX_EDGES];  /* краї по колонках екрана */
static uint8_t nedges[MAX_SCOLS];

static volatile sig_atomic_t quit_flag;

static void on_signal(int sig) { (void)sig; quit_flag = 1; }

/* Вікна можуть зникати між подією та запитом: помилки X ігноруємо. */
static int on_xerror(Display *d, XErrorEvent *e)
{
    (void)d;
    if (e->request_code == X_GrabKey) S.grab_failed = 1;   /* клавішу вже зайнято */
    return 0;
}

/* ---------- дрібні утиліти ---------- */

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

/* Колір із передмноженою альфою (так вимагає XRender). */
static XRenderColor premul(float r, float g, float b, float a)
{
    XRenderColor c;
    c.red   = (unsigned short)(r * a * 65535.0f);
    c.green = (unsigned short)(g * a * 65535.0f);
    c.blue  = (unsigned short)(b * a * 65535.0f);
    c.alpha = (unsigned short)(a * 65535.0f);
    return c;
}

/* ---------- вікна ---------- */

/* Властивість із 32-бітних значень; повертає їх кількість. */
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

/* Нова грудка або порошинка. Комірку завжди обнуляємо: від попереднього власника в ній
 * могли лишитися чужі ознаки (грудка з вікна вважалася пилом і одразу зникала). */
static Chunk *chunk_new(void)
{
    if (nchunks >= MAX_CHUNKS) return NULL;
    Chunk *k = &chunks[nchunks++];
    memset(k, 0, sizeof *k);
    k->jit = (uint8_t)(rnd() & 63);
    return k;
}

static void ensure_cols(Win *w, int ncols)
{
    if (ncols < 0) ncols = 0;
    if (ncols > w->cap) {
        int cap = ncols + 64;
        uint8_t *h = realloc(w->hgt, (size_t)cap), *d = realloc(w->drawn, (size_t)cap),
                *v = realloc(w->vis, (size_t)cap);
        if (!h || !d || !v) { fprintf(stderr, "snow: немає пам'яті\n"); exit(1); }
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

/* Скинути сніг із колонок [c0, c1): карта висот перетворюється на грудки, що падають.
 * Викликається до зміни геометрії, тому грудки з'являються на старому місці вікна.
 * Сніг, якого не було видно (під іншим вікном, на іншому робочому столі),
 * зникає мовчки. */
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
            Chunk *k = chunk_new();
            k->mass  = (uint8_t)(h - yy < CHUNK_H ? h - yy : CHUNK_H);
            k->x     = (float)(w->x + c * COLW);
            k->y     = (float)(w->y - h + yy);
            k->vx    = frand(-28, 28);
            k->vy    = frand(30, 170);            /* падає одразу; цівкою його розтягує різна початкова швидкість */
            k->delay = (uint8_t)(rnd() % 2);
            k->drawn = 0; k->dead = 0;
        }
    }
}

static void deposit(Win *w, int c, void *flake, int amount, int *reused);

/* Перша й остання колонки, де на вікні лежить сніг: у вікон заокруглені кути,
 * і біля самого краю сніг висів би в повітрі. */
static inline int col_lo(const Win *w) { return (w->flags & F_WALLS) ? 0 : S.inset; }
static inline int col_hi(const Win *w) { return w->ncols - 1 - ((w->flags & F_WALLS) ? 0 : S.inset); }

/* Вікно поїхало вгору й підняло на собі сніжки (і все, що на них стоїть). */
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

/* Після зміни вікон: сніжка, з-під якої пішов край, падає. */
static void validate_balls(void)
{
    for (int i = 0; i < MAX_BALLS; i++) {
        Ball *b = &balls[i];
        if (b->state != B_REST || b->sup_ball >= 0 || b->sup_win == 0) continue;
        Win *w = &pool[b->sup_win];
        const int alive = w->used && w->id == b->sup_id;
        /* Вікно пішло на інший робочий стіл (не на екрані, але й не згорнуте):
         * сніжка не падає, а чекає разом із ним. */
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
        /* сніг під сніжкою міг поїхати: садимо її назад на поверхню */
        float ny = (float)(b->sy - w->hgt[((int)b->x - w->x) / COLW]) - b->r + 1;
        if (fabsf(ny - b->y) > 2) { b->y = ny; S.balls_moved = 1; }
    }
    /* те, що стоїть на схованій сніжці, ховається разом із нею */
    for (int pass = 0; pass < 3; pass++)
        for (int i = 0; i < MAX_BALLS; i++) {
            Ball *b = &balls[i];
            if (b->state != B_REST || b->sup_ball < 0) continue;
            uint8_t h = balls[b->sup_ball].state == B_REST ? balls[b->sup_ball].hidden : 0;
            if (b->hidden != h) { b->hidden = h; S.balls_moved = 1; }
        }
}

/* Вікно зсунулося по горизонталі на dx, а сніг лишився на місці: карта висот
 * їде у зворотний бік, і падає лише те, що опинилося за краєм вікна.
 * Викликається до зміни w->x. */
static void shift_cols(Win *w, int dx)
{
    w->rem += dx;
    int k = w->rem / COLW;
    w->rem -= k * COLW;
    const int n = w->ncols;
    if (!k || n <= 0) return;
    if (k >= n || -k >= n) { shed(w, 0, n); return; }
    if (k > 0) {
        shed(w, 0, col_lo(w) + k);
        memmove(w->hgt, w->hgt + k, (size_t)(n - k));
        memset(w->hgt + n - k, 0, (size_t)k);
    } else {
        k = -k;
        shed(w, col_hi(w) + 1 - k, n);
        memmove(w->hgt + k, w->hgt, (size_t)(n - k));
        memset(w->hgt, 0, (size_t)k);
    }
}

/* Після зсуву біля краю вікна може лишитися прямовисна стінка снігу: зайве
 * скочується й падає з краю. */
static void relax_edges(Win *w)
{
    if (w->flags & F_WALLS) return;
    const int lo = col_lo(w), hi = col_hi(w), span = WIN_MAXH / REPOSE + 2;
    int one = 1, lim = 1;
    for (int c = lo; c <= hi && c < lo + span; c++) {
        int ex = w->hgt[c] - lim;
        if (ex > 0) { w->hgt[c] = (uint8_t)lim; deposit(w, c, NULL, ex, &one); }
        lim = w->hgt[c] + REPOSE;
    }
    lim = 1;
    for (int c = hi; c >= lo && c > hi - span; c--) {
        int ex = w->hgt[c] - lim;
        if (ex > 0) { w->hgt[c] = (uint8_t)lim; deposit(w, c, NULL, ex, &one); }
        lim = w->hgt[c] + REPOSE;
    }
}

/* Видима рамка: клієнт + рамка віконного менеджера − невидимі тіні CSD.
 * Тут же вирішуємо, чи осипається сніг. */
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
        /* Розгорнуті вікна сніг не тримають: їхній край на самому верху екрана 4). */
        if (!(nf & (F_MAX | F_FULL)) && ny >= MIN_TOP && ny < S.h && nw >= 8)
            nf |= F_SURFACE;
    }

    int moved = 0;
    if (w->inited) {
        const int dx = nx - w->x, dy = ny - w->y;
        moved = dx || dy || ncols != w->ncols;
        /* Згорнули або розгорнули — весь сніг падає. Вікно на іншому робочому
         * столі (не на екрані, але й не згорнуте) сніг зберігає. */
        if (nf & (F_HIDDEN | F_MAX | F_FULL))
            shed(w, 0, w->ncols);
        else if (dy > 0)
            shed(w, 0, w->ncols);       /* вікно пішло вниз: сніг падає (і може лягти на нього ж) */
        else if (dx)
            shift_cols(w, dx);          /* убік або вгору: сніг лишається на місці */
        if (dy < 0)
            lift_balls((int)(w - pool), dy, ny);
    }
    if ((w->flags & F_SURFACE) && !(nf & F_SURFACE))
        w->lost_tick = S.tick;

    w->x = nx; w->y = ny; w->w = nw; w->h = nh;
    if (ncols < w->ncols)
        shed(w, ncols, w->ncols);       /* вікно звузили: падає те, що за правим краєм */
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
        if (pool[i].used) pool[i].used = 2;            /* кандидат на видалення */

    for (int i = 0; i < n; i++) {
        Window id = (Window)ids[i];
        if (id == S.win) continue;
        int idx = 0;
        for (int k = 1; k <= MAX_WINS; k++)
            if (pool[k].used && pool[k].id == id) { idx = k; break; }
        if (!idx) {
            for (int k = 1; k <= MAX_WINS; k++)
                if (!pool[k].used) { idx = k; break; }
            if (!idx) continue;                         /* забагато вікон */
            Win *w = &pool[idx];
            uint8_t *h = w->hgt, *d = w->drawn, *v = w->vis; int cap = w->cap;
            memset(w, 0, sizeof *w);
            w->hgt = h; w->drawn = d; w->vis = v; w->cap = cap;   /* буфери використовуємо повторно */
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
        if (pool[i].used == 2) {                       /* вікно закрито: сніг падає */
            shed(&pool[i], 0, pool[i].ncols);
            pool[i].used = 0;
        }

    memcpy(order, neworder, (size_t)nn);
    norder = nn;
}

/* Які колонки краю вікна не затулені вікнами вище по стеку.
 * stack_pos = -1 для панелі: вона поверх звичайних вікон, її замет закриває
 * лише повноекранне вікно. */
static void compute_vis(Win *w, int stack_pos)
{
    /* вікно, край якого вже замело снігом із панелі, замет не тримає */
    if (!(w->flags & F_SURFACE) || (w != &pool[0] && w->y >= pool[0].y - 4)) {
        memset(w->vis, 0, (size_t)w->ncols);
        return;
    }
    const int lo = col_lo(w), hi = col_hi(w);
    for (int c = 0; c < w->ncols; c++) {
        int px = w->x + c * COLW;
        w->vis[c] = (c >= lo && c <= hi && px >= 0 && px < S.w);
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

/* Перечитати змінені вікна й перебудувати таблицю країв.
 * Викликається лише за подіями X, не кожен кадр.
 * Повертає 1, якщо розкладка справді змінилася. */
static int refresh_layout(void)
{
    if (S.list_dirty) { read_client_list(); S.list_dirty = 0; }

    uint32_t sig = 2166136261u;
    S.blocked = 0;
    S.has_full = 0;
    for (int i = 0; i < norder; i++) {
        Win *w = &pool[order[i]];
        if (w->dirty & D_PROPS) read_props(w);
        if (w->dirty & D_GEOM)  read_geom(w);
        if (w->dirty) finalize_win(w);
        w->dirty = 0;
        if ((w->flags & F_OCCLUDER) && (w->flags & (F_MAX | F_FULL)))
            S.blocked = 1;
        if ((w->flags & F_OCCLUDER) && (w->flags & F_FULL))
            S.has_full = 1;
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
        fprintf(stderr, "--- вікна (знизу вгору), оверлей %dx%d ---\n", S.w, S.h);
        for (int i = 0; i < norder; i++) {
            Win *w = &pool[order[i]];
            int nv = 0;
            for (int c = 0; c < w->ncols; c++) nv += w->vis[c];
            fprintf(stderr, "0x%07lx  %5d,%-5d %4dx%-4d %s%s%s%s%s видимих колонок %d/%d\n",
                    (unsigned long)w->id, w->x, w->y, w->w, w->h,
                    (w->flags & F_SURFACE) ? "ТРИМАЄ-СНІГ " : "",
                    (w->flags & F_VIEWABLE) ? "" : "не-на-екрані ",
                    (w->flags & F_HIDDEN) ? "згорнуто " : "",
                    (w->flags & (F_MAX | F_FULL)) ? "розгорнуто " : "",
                    (w->flags & F_SKIPTYPE) ? "службове " : "",
                    nv, w->ncols);
        }
    }
    return 1;
}

/* ---------- сніжинки ---------- */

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
    /* На початку розмазуємо по висоті над екраном, щоб сніг пішов плавно. */
    f->y     = initial == 2 ? frand(0, (float)S.h)
             : initial ? frand(-(float)S.h, 0) : frand(-40, -4);
}

/* Межа висоти плавно змінюється вздовж краю, щоб повний замет
 * лишався хвилястим, а не перетворювався на рівну плиту. */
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

/* Сніг, що скотився з краю вікна, падає далі грудкою. dir: -1 ліворуч, +1 праворуч. */
static void spawn_edge_chunks(Win *w, int dir, int count)
{
    const int lo = col_lo(w), hi = col_hi(w);
    const int ec = dir < 0 ? lo : hi;
    while (count > 0 && nchunks < MAX_CHUNKS) {
        int m = count < CHUNK_H ? count : CHUNK_H;
        Chunk *k = chunk_new();
        k->mass  = (uint8_t)m;
        k->x     = (float)(dir < 0 ? w->x + (lo - 1) * COLW : w->x + (hi + 1) * COLW);
        k->y     = (float)(w->y - w->hgt[ec] - m - 1);
        k->vx    = (float)dir * frand(4, 26);
        k->vy    = frand(0, 30);
        k->delay = 0; k->drawn = 0; k->dead = 0;
        count -= m;
    }
}

/* Сніг ліг у колонку c. Кожна одиниця скочується схилом, поки перепад не
 * менший за кут природного укосу; з краю вікна падає вниз. Одна одиниця, що
 * впала з краю, перетворюється назад на ту саму сніжинку, решта — на грудки. */
static void deposit(Win *w, int c, void *flake, int amount, int *reused)
{
    Flake *f = flake;
    int fell_l = 0, fell_r = 0;
    const int walls = (w->flags & F_WALLS) != 0;
    const int lo = col_lo(w), hi = col_hi(w);
    if (hi < lo) return;
    if (c < lo) c = lo; else if (c > hi) c = hi;
    for (; amount > 0; amount--) {
        int cur = c, fell = 0;
        for (int it = 0; it < 48; it++) {
            int h  = w->hgt[cur];
            int hl = cur > lo ? w->hgt[cur - 1] : (walls ? 255 : -1);
            int hr = cur < hi ? w->hgt[cur + 1] : (walls ? 255 : -1);
            int dl = h - hl, dr = h - hr, go;
            if (dl < REPOSE && dr < REPOSE) break;
            if (dl > dr) go = -1; else if (dr > dl) go = 1; else go = (rnd() & 1) ? 1 : -1;
            if (cur + go < lo || cur + go > hi) { fell = go; break; }
            cur += go;
        }
        if (fell) {
            if (f && !*reused) {
                int xdes = fell < 0 ? w->x + lo * COLW - 2 : w->x + (hi + 1) * COLW + 1;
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

/* Сніжинка долетіла: з'являється згори знову, а на перерві — чекає за екраном. */
static inline void flake_retire(Flake *f)
{
    if (S.snowing && (int)(f - flakes) < S.flake_target) flake_spawn(f, 0);
    else { f->parked = 1; f->y = -1000.0f; }
}

static void physics_step(void)
{
    const float dt = S.dt;
    S.wind_phase += 2.0f * dt;                /* дуже повільний вітер */
    if (S.wind_phase >= SIN_N) S.wind_phase -= SIN_N;
    const float wind = 10.0f * S.windk * sin_tab[(int)S.wind_phase & (SIN_N - 1)];
    const float w = (float)S.w, h = (float)S.h;

    int airborne = 0;
    for (int i = 0; i < S.nflakes; i++) {
        Flake *f = &flakes[i];
        if (f->parked) {
            if (!S.snowing || i >= S.flake_target) continue;
            f->parked = 0;                    /* снігопад відновився */
            flake_spawn(f, 1);
        }
        airborne++;
        const float prev_y = f->y;
        f->y  += f->vy * dt * S.speed;
        f->x0 += (wind + S.gust) * dt * (0.5f + 0.25f * (float)f->cls);
        if (f->x0 < 0) f->x0 += w; else if (f->x0 >= w) f->x0 -= w;
        f->phase += f->freq * dt;
        if (f->phase >= SIN_N) f->phase -= SIN_N;

        int x = (int)(f->x0 + f->amp * sin_tab[(int)f->phase & (SIN_N - 1)]);
        if (x < 0) x = 0; else if (x >= S.w) x = S.w - 1;
        f->x = (int16_t)x;
        if (f->y < 0) continue;

        /* Осідання: O(1) — дивимося лише краї у своїй колонці екрана. */
        const int sz = f->cls == CLS_FAR ? 1 : 2;
        const int bottom = (int)f->y + sz, prevb = (int)prev_y + sz;
        const int sc = x / COLW;
        const Edge *e = edges[sc];
        for (int k = 0, n = nedges[sc]; k < n; k++) {
            if (S.wipe && e[k].win == 0 && x < S.flood_clear) continue;       /* за фронтом вітру піднятої «землі» вже немає */
            Win *sw = &pool[e[k].win];
            int lx = x - sw->x;
            if (lx < 0) continue;
            int lc = lx / COLW;
            if (lc >= sw->ncols || !sw->vis[lc]) continue;
            /* Сніжинка має прийти згори, а не летіти перед самим вікном. */
            if (bottom >= e[k].y - sw->hgt[lc] && (e[k].win == 0 || prevb <= e[k].y + 1)) {
                int reused = 0;
                deposit(sw, lc, f, S.accum * S.accum_k * (1 + f->cls), &reused);
                if (!reused) flake_retire(f);
                break;
            }
        }
        if (f->y >= h)
            flake_retire(f);         /* панель закрита вікном: просто знову згори */
    }
    S.airborne = airborne;
}

/* Грудки: падають із прискоренням, лягають на перший край нижче (крім свого вікна). */
static void chunks_step(void)
{
    const float dt = S.dt;
    for (int i = 0; i < nchunks; i++) {
        Chunk *k = &chunks[i];
        if (k->dead) continue;
        if (k->ghost) {
            /* пил легкий: повітря його швидко гальмує, і він повільно осідає */
            k->vx += (S.gust - k->vx) * 1.8f * dt;
            k->vy += (140.0f - k->vy * 1.2f) * dt;
            k->x  += k->vx * dt;
            k->y  += k->vy * dt;
            if (k->life) k->life--;
            if (!k->life || k->y >= (float)S.h || k->y < -20 || k->x < -8) k->dead = 1;
            continue;
        }
        if (k->delay) { k->delay--; continue; }
        const float prev_y = k->y;
        /* Грудка снігу падає як пластівці: розганяється недовго, далі летить зі
         * сталою швидкістю, тож видно, як вона долітає й лягає. */
        k->vy += GRAVITY * 0.45f * dt;
        const float vt = 190.0f + 28.0f * (float)k->mass + (float)k->jit;
        if (k->vy > vt) k->vy = vt;
        k->vx -= k->vx * 1.2f * dt;
        k->y  += k->vy * dt;
        k->x  += k->vx * dt;
        int x = (int)k->x;
        if (x < 0) x = 0; else if (x >= S.w) x = S.w - 1;

        const int sz = k->mass >= 2 ? 2 : 1;
        const int bottom = (int)k->y + sz, prevb = (int)prev_y + sz;
        const int sc = x / COLW;
        const Edge *e = edges[sc];
        for (int j = 0, n = nedges[sc]; j < n; j++) {
            if (S.plow && e[j].win != 0) continue;   /* під час прибирання сніг із вікон падає до самої панелі */
            if (S.wipe && e[j].win == 0 && x < S.flood_clear) continue;
            Win *sw = &pool[e[j].win];
            int lx = x - sw->x;
            if (lx < 0) continue;
            int lc = lx / COLW;
            if (lc >= sw->ncols || !sw->vis[lc]) continue;
            if (bottom >= e[j].y - sw->hgt[lc] && (e[j].win == 0 || prevb <= e[j].y + 1)) {
                int reused = 1;                 /* з краю грудка вже не відскакує */
                deposit(sw, lc, NULL, k->mass, &reused);
                k->dead = 1;
                break;
            }
        }
        if (k->y >= (float)S.h) k->dead = 1;
    }
}

/* ---------- сніжки ---------- */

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

/* Права кнопка: сніжка розсипається назад у сніг. */
static void ball_crumble(int i)
{
    Ball *b = &balls[i];
    int mass = (int)(b->area / COLW);
    while (mass > 0 && nchunks < MAX_CHUNKS) {
        int m = mass < CHUNK_H ? mass : CHUNK_H;
        float a = frand(0, SIN_N), d = frand(0, b->r);
        Chunk *k = chunk_new();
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

/* Котимо сніжку по замету: вона їде за мишею вздовж краю й забирає сніг
 * із карти висот під собою. */
static void ball_roll(void)
{
    const int px = S.ptr_x, py = S.ptr_y;
    Win *w = NULL; int widx = 0, ey = 0, lc = 0;
    Ball *b = NULL;

    /* Сніжку вже котимо: тримаємося за неї, поки затиснуто клавішу, хоч як швидко й
     * куди б не пішла миша. Вона лишається на своєму краї та їде за мишею по
     * горизонталі; нова сніжка поруч не починається. */
    if (S.roll >= 0) {
        Ball *r = &balls[S.roll];
        Win *rw = &pool[r->sup_win];
        if (r->state == B_REST && r->sup_ball < 0 && !ball_has_rider(S.roll) &&
            rw->used && rw->id == r->sup_id && (rw->flags & F_SURFACE) && rw->y == r->sy) {
            b = r; w = rw; widx = r->sup_win; ey = r->sy;
        } else {
            S.roll = -1;
        }
    }

    if (!b) {
        /* Сніжки в роботі немає: шукаємо замет під мишею та сніжку поруч із нею. */
        if (px < 0 || px >= S.w) return;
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
        if (!w) return;

        for (int i = 0; i < MAX_BALLS; i++) {
            Ball *r = &balls[i];
            if (r->state != B_REST || r->sup_ball >= 0 || r->sup_win != widx || r->sy != ey) continue;
            if (fabsf(r->x - (float)px) <= r->r + 8 && !ball_has_rider(i)) { b = r; S.roll = i; break; }
        }
    }
    if (!b) {
        if (w->hgt[lc] < 2) return;            /* снігу тут немає — котити нема чого */
        for (int i = 0; i < MAX_BALLS; i++)
            if (balls[i].state == B_FREE) { b = &balls[i]; S.roll = i; break; }
        if (!b) return;                        /* забагато сніжок */
        Picture keep = b->grad;
        memset(b, 0, sizeof *b);
        b->grad = keep;
        b->seed = rnd();
        b->state = B_REST; b->sup_ball = -1; b->vx = 0; b->nostack = 0;
        b->sup_win = (uint8_t)widx; b->sup_id = w->id; b->sy = ey;
        b->x = (float)px; b->area = 12; b->r = 2;
        w->hgt[lc] -= 2; mark_col(w, lc);
        b->y = (float)(ey - w->hgt[lc]) - b->r + 1;
        S.balls_moved = 1;
        return;
    }

    float nx = (float)px;
    const float xmin = (float)(w->x + col_lo(w) * COLW + 1), xmax = (float)(w->x + (col_hi(w) + 1) * COLW - 2);
    if (nx < xmin) nx = xmin;
    if (nx > xmax) nx = xmax;
    /* за різким ривком миші сніжка не стрибає, а швидко докочується */
    if (nx > b->x + 130.0f) nx = b->x + 130.0f;
    else if (nx < b->x - 130.0f) nx = b->x - 130.0f;
    if ((int)nx == (int)b->x) return;

    if (b->r < BALL_MAXR) {
        const float max_area = 3.14159f * BALL_MAXR * BALL_MAXR;
        /* Сніжка знімає верхні 2 px снігу з кожної колонки, якою
         * пройшла: що довше котиш, то вона більша. */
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
    b->y = (float)(ey - w->hgt[((int)nx - w->x) / COLW]) - b->r + 1;   /* лежить на снігу */
    S.balls_moved = 1;
}

static void balls_step(void)
{
    /* --- миша (лише поки затиснуто клавішу сніжок) --- */
    if (S.grab && !S.plow) {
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

    /* --- фізика --- */
    const float dt = S.dt;
    for (int i = 0; i < MAX_BALLS; i++) {
        Ball *b = &balls[i];
        if (b->state == B_REST && b->sup_ball >= 0) {
            Ball *sb = &balls[b->sup_ball];
            if (sb->state != B_REST || sb->x != b->sbx || sb->y != b->sby) {
                b->state = B_FALL; b->vy = 0;      /* опора зникла */
            }
        }
        if (b->state != B_FALL) continue;

        const float prev = b->y;
        b->vy += GRAVITY * dt;
        b->y  += b->vy * dt;
        b->x  += b->vx * dt;
        if (b->x < 0) b->x = 0; else if (b->x > (float)(S.w - 1)) b->x = (float)(S.w - 1);
        S.balls_moved = 1;
        const float bottom = b->y + b->r, prevb = prev + b->r;

        /* на іншу сніжку: менша стає зверху, більша скочується вбік */
        int landed = 0;
        for (int j = 0; j < MAX_BALLS && !landed && !b->nostack; j++) {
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

        /* на край вікна або на панель */
        const int x = (int)b->x, sc = x / COLW;
        for (int k = 0, n = nedges[sc]; k < n; k++) {
            int ey = edges[sc][k].y;
            if (S.plow && edges[sc][k].win != 0) continue;
            if (S.wipe && edges[sc][k].win == 0 && x < S.flood_clear) continue;
            Win *w = &pool[edges[sc][k].win];
            int lx = x - w->x;
            if (lx < 0 || lx / COLW >= w->ncols || !w->vis[lx / COLW]) continue;
            const float surf = (float)(ey - w->hgt[lx / COLW]);
            if (bottom >= surf && prevb <= (float)ey + 1) {
                b->y = surf - b->r + 1;
                b->state = B_REST; b->sup_ball = -1; b->vx = 0; b->nostack = 0;
                b->sup_win = edges[sc][k].win; b->sup_id = w->id; b->sy = ey;
                landed = 1;
                break;
            }
        }
        if (!landed && bottom >= (float)S.h) {      /* панель закрита повноекранним вікном */
            b->y = (float)S.h - b->r;
            b->state = B_REST; b->sup_ball = -1; b->vx = 0; b->nostack = 0; b->sup_win = 0; b->sup_id = 0; b->sy = S.h;
        }
    }
}

/* ---------- згладжені фігури ---------- */

/* Кола, заокруглені прямокутники й похилі краї складаються з трапецій;
 * X-сервер сам згладжує їхні межі. */
#define FX(v) XDoubleToFixed(v)

static void trap_quad(double y0, double y1, double l0, double r0, double l1, double r1)
{
    if (ntraps >= MAX_TRAPS || y1 <= y0) return;
    XTrapezoid *t = &traps[ntraps++];
    t->top = FX(y0); t->bottom = FX(y1);
    t->left.p1.x  = FX(l0); t->left.p1.y  = FX(y0); t->left.p2.x  = FX(l1); t->left.p2.y  = FX(y1);
    t->right.p1.x = FX(r0); t->right.p1.y = FX(y0); t->right.p2.x = FX(r1); t->right.p2.y = FX(y1);
}

static void trap_circle(double cx, double cy, double r)
{
    const int n = r < 3 ? 6 : r < 10 ? 10 : r < 40 ? 18 : 32;
    double py = cy - r, ph = 0;
    for (int i = 1; i <= n; i++) {
        double a = M_PI * i / n, y = cy - r * cos(a), h = r * sin(a);
        trap_quad(py, y, cx - ph, cx + ph, cx - h, cx + h);
        py = y; ph = h;
    }
}

/* Прямокутник із заокругленими кутами. */
static void trap_rrect(double x, double y, double w, double h, double rad)
{
    if (rad * 2 > h) rad = h / 2;
    if (rad * 2 > w) rad = w / 2;
    const int n = rad < 2 ? 2 : rad < 8 ? 4 : 8;
    double py = y, pi = rad;
    for (int i = 1; i <= n; i++) {
        double a = (M_PI / 2) * i / n, yy = y + rad - rad * cos(a), in = rad - rad * sin(a);
        trap_quad(py, yy, x + pi, x + w - pi, x + in, x + w - in);
        py = yy; pi = in;
    }
    trap_quad(y + rad, y + h - rad, x, x + w, x, x + w);
    py = y + h - rad; pi = 0;
    for (int i = 1; i <= n; i++) {
        double a = (M_PI / 2) * i / n, yy = y + h - rad + rad * sin(a), in = rad - rad * cos(a);
        trap_quad(py, yy, x + pi, x + w - pi, x + in, x + w - in);
        py = yy; pi = in;
    }
}

/* Намалювати накопичені трапеції одним кольором (або градієнтом, заданим у
 * координатах екрана) й очистити список. */
static void trap_flush(Picture src)
{
    if (ntraps)
        XRenderCompositeTrapezoids(S.dpy, PictOpOver, src, S.pic, a8_fmt,
                                   traps[0].left.p1.x >> 16, traps[0].left.p1.y >> 16,
                                   traps, ntraps);
    ntraps = 0;
}

static Picture solid(float r, float g, float b, float a)
{
    XRenderColor c = premul(r, g, b, a);
    return XRenderCreateSolidFill(S.dpy, &c);
}

/* Сніжка: коло з м'яким об'ємом (світло згори ліворуч, блакитнувата тінь по краю)
 * і кількома ледь помітними ямками, щоб поверхня не була гладенькою. */
static void ball_draw(Ball *b)
{
    const double x = b->x, y = b->y, r = b->r < 1.5f ? 1.5 : b->r;
    if (!b->grad || b->gx != b->x || b->gy != b->y || b->gr != b->r) {
        if (b->grad) XRenderFreePicture(S.dpy, b->grad);
        XRadialGradient rg;
        rg.inner.x = FX(x - 0.34 * r); rg.inner.y = FX(y - 0.40 * r); rg.inner.radius = FX(0);
        rg.outer.x = FX(x);            rg.outer.y = FX(y);            rg.outer.radius = FX(r * 1.10);
        XFixed stops[3] = { FX(0.0), FX(0.55), FX(1.0) };
        XRenderColor cols[3] = { premul(1.00f, 1.00f, 1.00f, 1), premul(0.95f, 0.97f, 1.00f, 1),
                                 premul(0.72f, 0.80f, 0.92f, 1) };
        b->grad = XRenderCreateRadialGradient(S.dpy, &rg, stops, cols, 3);
        b->gx = b->x; b->gy = b->y; b->gr = b->r;
    }
    trap_circle(x, y, r);
    trap_flush(b->grad);

    /* ямки: місця сталі для кожної сніжки, рухаються разом із нею */
    if (r >= 5) {
        uint32_t h = b->seed | 1;
        const int n = r < 10 ? 4 : r < 18 ? 7 : 10;
        for (int i = 0; i < n; i++) {
            h ^= h << 13; h ^= h >> 17; h ^= h << 5;
            double a = (h & 0xffff) * (2 * M_PI / 65536.0), d = 0.15 + 0.62 * ((h >> 16) & 0xff) / 255.0;
            double rr = r * (0.045 + 0.035 * ((h >> 24) & 0xff) / 255.0) + 0.5;
            trap_circle(x + r * d * cos(a), y + r * d * sin(a), rr);
        }
        trap_flush(p_dimple);
    }
}

/* Три сніжки одна на одній, знизу вгору від великої до малої — сніговик:
 * шарф, очі, ґудзики й морквина. */
static void snowman_deco(void)
{
    for (int pass = 0; pass < 3; pass++) {
        for (int i = 0; i < MAX_BALLS; i++) {
            Ball *c = &balls[i];
            if (c->state != B_REST || c->hidden || c->sup_ball < 0 || c->r < 4) continue;
            Ball *m = &balls[c->sup_ball];
            if (m->state != B_REST || m->sup_ball < 0) continue;
            Ball *a = &balls[m->sup_ball];
            if (a->state != B_REST || a->sup_ball >= 0) continue;
            if (!(a->r >= m->r && m->r >= c->r && a->r > c->r + 1)) continue;
            const double cx = c->x, cy = c->y, r = c->r, mr = m->r;
            if (pass == 0) {                    /* шарф і його кінець */
                const double sh = r * 0.30 + 1.2, sw = r * 1.7;
                trap_rrect(cx - sw / 2, cy + r - sh * 0.75, sw, sh, sh / 2);
                trap_rrect(cx + sw * 0.18, cy + r - sh * 0.3, sh * 0.95, r * 0.75 + 2, sh * 0.4);
            } else if (pass == 1) {             /* очі й ґудзики */
                const double er = r * 0.10 + 0.6, br = mr * 0.085 + 0.6;
                trap_circle(cx - r * 0.34, cy - r * 0.28, er);
                trap_circle(cx + r * 0.30, cy - r * 0.28, er);
                trap_circle(m->x, m->y - mr * 0.35, br);
                trap_circle(m->x, m->y + mr * 0.15, br);
            } else {                            /* морквина: трикутник вістрям праворуч */
                const double hw = r * 0.15 + 0.6, len = r * 0.95, ty = cy + r * 0.12;
                trap_quad(cy + r * 0.05 - hw, ty, cx, cx, cx, cx + len);
                trap_quad(ty, cy + r * 0.05 + hw, cx, cx + len, cx, cx);
            }
        }
        trap_flush(pass == 0 ? p_red : pass == 1 ? p_dark : p_orange);
    }
}

static void invalidate_rect(int x0, int y0, int x1, int y1);

/* Сніжки перемальовуються кожен кадр (стирання сніжинок лишало б у них
 * дірки). Згладжені краї не можна малювати поверх самих себе, тому місце під
 * кожною сніжкою спершу очищується, а зачеплені колонки замету малюються наново. */
static void balls_clear(void)
{
    for (int i = 0; i < MAX_BALLS; i++) {
        Ball *b = &balls[i];
        if (b->state == B_FREE || b->hidden) {
            if (b->grad) { XRenderFreePicture(S.dpy, b->grad); b->grad = 0; }
            continue;
        }
        int x0 = (int)floorf(b->x - b->r) - 3, x1 = (int)ceilf(b->x + b->r) + 4;
        int y0 = (int)floorf(b->y - b->r) - 3, y1 = (int)ceilf(b->y + b->r) + 3;
        if (y1 > pool[0].y) y1 = pool[0].y;
        if (x0 < 0) x0 = 0;
        if (x1 > S.w) x1 = S.w;
        if (y0 < 0) y0 = 0;
        if (x1 <= x0 || y1 <= y0) continue;
        if (nclear >= RECT_BUF) continue;
        clear_buf[nclear++] = (XRectangle){(short)x0, (short)y0, (unsigned short)(x1 - x0), (unsigned short)(y1 - y0)};
        invalidate_rect(x0, y0, x1, y1);
    }
}

/* ---------- малювання ---------- */

static inline int flake_rects(XRectangle *out, int cls, int x, int y)
{
    switch (cls) {
    case CLS_FAR:
        out[0] = (XRectangle){(short)x, (short)y, 1, 1};
        return 1;
    case CLS_MID:
        out[0] = (XRectangle){(short)x, (short)y, 2, 2};
        return 1;
    default: /* маленький хрестик 3×3 */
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

static void flush_frac(void)
{
    for (int i = 0; i < 3; i++) {
        if (nfrac[i])
            XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &frac_color[i], frac_buf[i], nfrac[i]);
        nfrac[i] = 0;
    }
}

static inline void push_rect(XRectangle *buf, int *n, void (*flush)(void), int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    if (*n >= RECT_BUF) flush();
    buf[(*n)++] = (XRectangle){(short)x, (short)y, (unsigned short)w, (unsigned short)h};
}

/* Висота, якою колонка малюється, у чвертях пікселя: середнє по сусідніх
 * колонках із трикутними вагами. Сама карта висот зубчаста (сніг лягає
 * випадково), а на екрані виходить плавний схил. */
#define SM_R 4
static inline int disp_h(const Win *w, int c)
{
    if (!w->vis[c]) return 0;
    const int n = w->ncols, walls = (w->flags & F_WALLS) != 0;
    const int lo = col_lo(w), hi = col_hi(w);
    int sum = 0;
    for (int k = -SM_R; k <= SM_R; k++) {
        int i = c + k;
        if (i < lo || i > hi) {
            if (!walls) continue;           /* за краєм вікна снігу немає: краї замету заокруглюються */
            i = i < 0 ? 0 : n - 1;
        }
        sum += (SM_R + 1 - (k < 0 ? -k : k)) * w->hgt[i];
    }
    return sum * 4 / ((SM_R + 1) * (SM_R + 1));
}

/* Привести намальоване до згладженої карти висот у діапазоні колонок [lo, hi].
 * Ціла частина висоти малюється суцільною, верхній рядок — напівпрозорим за
 * дробовою частиною (згладжування краю). Сусідні колонки з однаковою зміною
 * зливаються в один прямокутник. */
static void sync_win(Win *w, int lo, int hi)
{
    lo -= SM_R; hi += SM_R;                 /* зміна колонки змінює згладжену висоту сусідів */
    if (lo < 0) lo = 0;
    if (hi >= w->ncols) hi = w->ncols - 1;
    for (int c = lo; c <= hi; ) {
        const int t = disp_h(w, c), d = w->drawn[c];
        if (t == d) { c++; continue; }
        int e = c + 1;
        while (e <= hi && w->drawn[e] == d && disp_h(w, e) == t) e++;
        int px = w->x + c * COLW, pw = (e - c) * COLW;
        if (px + pw > w->x + w->w) pw = w->x + w->w - px;
        const int nf = t >> 2, nr = t & 3, of = d >> 2;
        const int nt = nf + (nr != 0), ot = of + ((d & 3) != 0);
        if (nf > of) push_rect(fill_buf, &nfill, flush_fill, px, w->y - nf, pw, nf - of);
        if (ot > nt) push_rect(clear_buf, &nclear, flush_clear, px, w->y - ot, pw, ot - nt);
        if (nr) {
            if (nfrac[nr - 1] >= RECT_BUF) flush_frac();
            if (pw > 0)
                frac_buf[nr - 1][nfrac[nr - 1]++] =
                    (XRectangle){(short)px, (short)(w->y - nf - 1), (unsigned short)pw, 1};
        }
        memset(w->drawn + c, t, (size_t)(e - c));
        c = e;
    }
    w->d_lo = w->ncols; w->d_hi = -1;
}

/* Стерли щось поверх замету (сніжинку, місце під сніжкою): зачеплені колонки
 * позначаємо, і sync_win намалює їх наново. */
static void invalidate_rect(int x0, int y0, int x1, int y1)
{
    if (x0 < 0) x0 = 0;
    if (x1 > S.w) x1 = S.w;
    for (int x = x0; x < x1; x++) {
        const int sc = x / COLW;
        const Edge *e = edges[sc];
        for (int k = 0, ne = nedges[sc]; k < ne; k++) {
            Win *w = &pool[e[k].win];
            int lx = x - w->x;
            if (lx < 0) continue;
            int lc = lx / COLW;
            if (lc >= w->ncols || !w->drawn[lc]) continue;
            if (y1 > e[k].y - ((w->drawn[lc] + 3) >> 2) && y0 < e[k].y) {
                w->drawn[lc] = 0;
                mark_col(w, lc);
            }
        }
    }
}

static inline void repair(const XRectangle *r)
{
    invalidate_rect(r->x, r->y, r->x + r->width, r->y + r->height);
}

static inline float wipe_front(int band, int nb);

static void full_redraw(void)
{
    XRenderFillRectangle(S.dpy, PictOpSrc, S.pic, &transparent, 0, 0, (unsigned)S.w, (unsigned)S.h);
    if (S.flood >= 1.0f) {                  /* суцільний сніг заметілі: від панелі до піднятої «землі» */
        const int fh = (int)S.flood;
        if (!S.wipe) {
            XRenderFillRectangle(S.dpy, PictOpSrc, S.pic, &flood_color, 0, S.h - fh, (unsigned)S.w, (unsigned)fh);
        } else {                            /* порив вітру: у кожної смуги свій край */
            static XRectangle bands[256];
            int nb = fh / WIPE_BAND + 1, n = 0;
            for (int i = 0; i < nb && n < 256; i++) {
                int y1 = S.h - i * WIPE_BAND, y0 = y1 - WIPE_BAND, x0 = (int)wipe_front(i, nb);
                if (y0 < S.h - fh) y0 = S.h - fh;
                if (x0 < 0) x0 = 0;
                if (y1 <= y0 || x0 >= S.w) continue;
                bands[n++] = (XRectangle){(short)x0, (short)y0, (unsigned short)(S.w - x0), (unsigned short)(y1 - y0)};
            }
            if (n) XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &flood_color, bands, n);
        }
    }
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
static void plow_draw(void);
static void set_cycle_timer(int sec);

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

/* Увімкнути або зняти паузу. Повертає 1, якщо стан змінився. */
static int update_pause(void)
{
    const int want = S.user_paused || S.locked || (S.auto_pause && S.blocked);
    if (want == S.paused) return 0;
    S.paused = want;
    if (want) {
        /* Ховаємо оверлей і зупиняємо таймер. Далі процес прокидається
         * лише за подіями X. */
        nchunks = 0;
        if (S.grab) { S.grab = 0; S.btn = 0; set_input(0); }
        XUnmapWindow(S.dpy, S.win);
        set_timer(0);
    } else {
        XMapRaised(S.dpy, S.win);
        full_redraw();                  /* вміст схованого вікна не зберігається */
        set_timer(1);
    }
    if (S.debug) fprintf(stderr, want ? "=== пауза ===\n" : "=== сніг іде ===\n");
    return 1;
}

/* Застосувати зміни вікон: пауза, відновлення або перемальовування. */
static void apply_layout(void)
{
    if (S.area_dirty) {
        /* Змінилася робоча область (висота панелі, роздільність екрана):
         * рухаємо оверлей і панель-«землю», геометрію вікон рахуємо наново. */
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

/* "Ctrl+Alt+s" → модифікатори й код клавіші. */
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

/* Глобальна клавіша: сервер сам надішле подію, опитувати нічого не треба.
 * Реєструємо й варіанти з NumLock/CapsLock. Повертає 0 у разі успіху. */
static int setup_hotkey(const char *spec, Hot *out, const char *what)
{
    static const unsigned locks[4] = {0, LockMask, Mod2Mask, LockMask | Mod2Mask};
    Hot h;
    if (!strcmp(spec, "none")) return -1;
    if (parse_hotkey(spec, &h) < 0) {
        fprintf(stderr, "snow: не розумію клавішу \"%s\" (приклад: Ctrl+Alt+s)\n", spec);
        return -1;
    }
    S.grab_failed = 0;
    for (int i = 0; i < 4; i++)
        XGrabKey(S.dpy, (int)h.keycode, h.mods | locks[i], S.root, False, GrabModeAsync, GrabModeAsync);
    XSync(S.dpy, False);
    if (S.grab_failed) {
        fprintf(stderr, "snow: клавішу %s (%s) вже зайняла інша програма\n", spec, what);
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

/* ---------- режим «з перервами» ---------- */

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
    S.snowing = 1;                      /* і ввімкнення, і вимкнення починаються зі снігопаду */
    set_cycle_timer(on ? S.cycle_on : 0);
    S.kick = 1;
    if (S.debug)
        fprintf(stderr, on ? "=== режим з перервами: %d с із %d ===\n" : "=== сніг іде постійно ===\n",
                S.cycle_on, S.cycle_period);
}

static void cycle_fire(void)
{
    if (!S.cycle) return;
    S.snowing = !S.snowing;
    set_cycle_timer(S.snowing ? S.cycle_on : S.cycle_period - S.cycle_on);
    S.kick = 1;
    if (S.debug) fprintf(stderr, S.snowing ? "=== снігопад почався ===\n" : "=== перерва ===\n");
}

/* ---------- снігоприбиральна машина ---------- */

#define PLOW_LEN    52         /* px */
#define PLOW_SPEED  380.0f     /* px/с */

/* Перезапуск із прибиранням: снігопад припиняється, сніг із вікон і сніжки
 * падають на панель, зліва виїжджає машина, згрібає замет і ламає сніговиків.
 * Коли вона зникає за правим краєм, програма перезапускається. */
static void plow_start(void)
{
    S.plow = 1;
    /* машина стартує за лівим краєм: поки доїде, сніг із вікон встигне впасти */
    S.plow_x = -(float)PLOW_LEN - PLOW_SPEED * 1.6f;
    S.plow_col = 0;
    S.snowing = 1;                          /* сніг під час прибирання йде далі */
    if (S.grab) { S.grab = 0; S.btn = 0; set_input(0); }
    S.held = S.roll = -1;
    for (int i = 0; i < norder; i++) {
        Win *w = &pool[order[i]];
        shed(w, 0, w->ncols);
    }
    for (int i = 0; i < MAX_BALLS; i++) {
        Ball *b = &balls[i];
        if (b->state == B_FREE) continue;
        if (b->hidden) { b->state = B_FREE; continue; }     /* сніжки на іншому робочому столі прибираємо мовчки */
        if (!(b->sup_ball < 0 && b->sup_win == 0 && b->state == B_REST)) { b->state = B_FALL; b->vy = 0; }
    }
    S.kick = 1;
}

/* Машина зникла за правим краєм. Програма не перезапускається: сніг іде далі,
 * просто панель і вікна тепер чисті. */
static void plow_finish(void)
{
    S.plow = 0;
    set_cycle(S.cycle);
    S.need_full = 1;
}

static void plow_step(void)
{
    S.plow_x += PLOW_SPEED * S.dt;
    const int blade = (int)S.plow_x + PLOW_LEN;
    Win *g = &pool[0];

    /* відвал згрібає замет із панелі; з-під нього летить сніговий пил */
    int c1 = blade / COLW, mass = 0;
    if (c1 >= g->ncols) c1 = g->ncols - 1;
    for (int c = S.plow_col; c <= c1; c++) {
        mass += g->hgt[c];
        g->hgt[c] = 0;
    }
    if (c1 >= S.plow_col) S.plow_col = c1 + 1;
    for (int n = 0; n < 8 && n < mass && blade < S.w + 40 && blade > 0; n++) {
        Chunk *c = chunk_new();
        if (!c) break;
        c->ghost = 1;
        c->cls  = (uint8_t)(rnd() % 3);
        c->life = (uint8_t)(18 + rnd() % 40);
        c->x  = (float)blade + frand(-2, 3);
        c->y  = (float)S.h - frand(8, 24);
        c->vx = -frand(10, 150);
        c->vy = -frand(40, 190);
    }

    /* Сніжки відвал штовхає перед собою до краю екрана. Нижня куля виїжджає з-під
     * верхніх, і сніговик розвалюється: кулі падають і котяться далі разом. */
    for (int i = 0; i < MAX_BALLS; i++) {
        Ball *b = &balls[i];
        if (b->state == B_FREE || (float)blade < b->x - b->r) continue;
        if (b->state == B_REST && b->sup_ball < 0) {
            /* удар по нижній кулі: верхні злітають уперед, що вище — то далі */
            for (int lvl = 1, below = i; lvl <= 3; lvl++) {
                int next = -1;
                for (int j = 0; j < MAX_BALLS; j++) {
                    Ball *r = &balls[j];
                    if (r->state != B_REST || r->sup_ball != below) continue;
                    r->state = B_FALL; r->sup_ball = -1; r->nostack = 1;
                    r->vx = PLOW_SPEED * (1.05f + 0.30f * (float)lvl) + frand(0, 40);
                    r->vy = -(110.0f + 70.0f * (float)lvl);
                    next = j;
                }
                if (next < 0) break;
                below = next;
            }
        }
        if (b->nostack && b->state == B_FALL) continue;    /* ще летить */
        b->x = (float)blade + b->r;
        if (b->x - b->r > (float)S.w + 4) b->state = B_FREE;
    }

    S.balls_moved = 1;                      /* машина рухається: кадр малюємо цілком */
    if (S.plow_x > (float)S.w + 30) plow_finish();
}

/* ---------- заметіль у простої ---------- */

/* Будильник на лічильнику простою X-сервера (IDLETIME): сервер сам надішле
 * подію, коли простій перетне поріг. Опитування немає. */
static XSyncAlarm set_alarm(XSyncAlarm alarm, int test, unsigned ms)
{
    XSyncAlarmAttributes at;
    const unsigned long fl = XSyncCACounter | XSyncCAValueType | XSyncCAValue | XSyncCATestType |
                             XSyncCADelta | XSyncCAEvents;
    at.trigger.counter = S.idle_counter;
    at.trigger.value_type = XSyncAbsolute;
    XSyncIntsToValue(&at.trigger.wait_value, ms, 0);
    at.trigger.test_type = test;
    XSyncIntToValue(&at.delta, 0);
    at.events = True;
    if (alarm) { XSyncChangeAlarm(S.dpy, alarm, fl, &at); return alarm; }
    return XSyncCreateAlarm(S.dpy, fl, &at);
}

/* До комп'ютера давно не торкалися: починається заметіль. */
static void blizzard_start(void)
{
    if (S.bliz || S.plow || S.paused || !S.bliz_on || S.has_full) return;
    S.bliz = 1;
    S.bliz_t = 0;
    S.base_flakes = S.flake_target;
    S.cycle_saved = S.cycle;
    S.cycle = 0;
    set_cycle_timer(0);
    S.snowing = 1;
    S.active_alarm = set_alarm(S.active_alarm, XSyncNegativeTransition, 1500);
    S.kick = 1;
    if (S.debug) fprintf(stderr, "=== заметіль почалася ===\n");
}

/* Людина повернулася після заметілі. Сніг здуває порив вітру: зліва направо
 * екраном проходить косий нерівний фронт (верх замету зриває раніше за низ), за
 * ним снігу немає, а із самого фронту летить сніговий пил. Суцільний сніг для
 * цього малюється горизонтальними смугами, у кожної свій край. */
static inline float wipe_front(int band, int nb)
{
    return S.wipe_x + 420.0f * (float)band / (float)(nb > 1 ? nb - 1 : 1)
         + 24.0f * sin_tab[(band * 5 + (int)S.tick * 7) & (SIN_N - 1)]
         + 9.0f * sin_tab[(band * 17 + (int)S.tick * 3) & (SIN_N - 1)];
}

static void wipe_finish(void)
{
    S.wipe = 0;
    S.flood = 0;
    pool[0].y = S.h;
    S.layout_sig = 0; S.layout_dirty = 1;
    S.speed = S.windk = 1.0f;
    S.accum_k = 1;
    S.flake_target = S.base_flakes;
    S.cycle = S.cycle_saved;
    set_cycle(S.cycle);
    for (int i = 0; i < MAX_BALLS; i++) {   /* сніжки, що лежали на снігу, падають на панель */
        Ball *b = &balls[i];
        if (b->state == B_REST && b->sup_ball < 0 && b->sup_win == 0) { b->state = B_FALL; b->vy = 0; }
    }
    S.need_full = 1;
}

static void wipe_step(void)
{
    const int fh = (int)S.flood, nb = fh / WIPE_BAND + 1;
    S.wipe_x += (float)(S.w + 960) / 1.9f * S.dt;
    S.gust = 650.0f;

    /* хвилястий верх замету зриває разом із верхньою смугою */
    const int top = (int)wipe_front(nb - 1, nb);
    S.flood_clear = top;
    Win *g = &pool[0];
    int c1 = top / COLW;
    if (c1 >= g->ncols) c1 = g->ncols - 1;
    for (int c = S.wipe_col; c <= c1; c++) g->hgt[c] = 0;
    if (c1 >= S.wipe_col) S.wipe_col = c1 + 1;

    /* пил зривається з фронту по всій його висоті й летить за вітром */
    const int n = 12 + nb / 2 > 70 ? 70 : 12 + nb / 2;
    for (int i = 0; i < n; i++) {
        const int band = (int)(rnd() % (unsigned)nb);
        const float fx = wipe_front(band, nb);
        if (fx < -20 || fx > (float)S.w) continue;
        Chunk *c = chunk_new();
        if (!c) break;
        c->ghost = 1;
        c->cls  = (uint8_t)(rnd() % 3);
        c->life = (uint8_t)(14 + rnd() % 34);
        c->x  = fx + frand(0, 16);
        c->y  = (float)S.h - ((float)band + frand(0, 1)) * WIPE_BAND;
        c->vx = frand(250, 800);
        c->vy = frand(-110, 30);
    }

    S.balls_moved = 1;                      /* фронт рухається: кадр малюємо цілком */
    if (S.wipe_x > (float)S.w + 60) wipe_finish();
}

/* Початок пориву: сніг із вікон одразу зносить пилом. */
static void wipe_start(void)
{
    S.bliz = 0;
    S.wipe = 1;
    S.wipe_x = -900.0f;
    S.wipe_col = 0;
    S.flood_clear = 0;
    S.snowing = 1;
    for (int i = 0; i < norder; i++) {      /* замети на вікнах */
        Win *w = &pool[order[i]];
        for (int c = 0; c < w->ncols; c++) {
            const int h = w->hgt[c];
            w->hgt[c] = 0;
            if (!h || !w->vis[c] || !(w->flags & F_SURFACE)) continue;
            for (int yy = 0; yy < h; yy += 7) {
                Chunk *k = chunk_new();
                if (!k) break;
                k->ghost = 1;
                k->cls  = (uint8_t)(rnd() % 3);
                k->life = (uint8_t)(16 + rnd() % 36);
                k->x  = (float)(w->x + c * COLW);
                k->y  = (float)(w->y - yy - 1);
                k->vx = frand(120, 620);
                k->vy = frand(-90, 20);
            }
        }
    }
    S.layout_sig = 0; S.layout_dirty = 1;
    S.kick = 1;
}

/* Людина повернулася: порив вітру здуває весь сніг, і снігопад повертається
 * до звичайного. */
static void blizzard_end(void)
{
    if (!S.bliz) return;
    if (S.debug) fprintf(stderr, "=== людина повернулася ===\n");
    if (S.paused) { S.bliz = 0; S.restart = 1; return; }
    wipe_start();
}

/* Один кадр заметілі. Снігопад плавно посилюється (близько 1000 сніжинок, із 40 %
 * часу — сильний), а сніг на панелі підіймається плавною кривою так, щоб
 * закрити екран цілком рівно до кінця відведеного часу. */
static void blizzard_step(void)
{
    const int base = S.base_flakes;
    S.bliz_t += S.dt;
    const float T = (float)S.cover, t = S.bliz_t, heavy = 0.4f * T;
    float u = t / T, k1 = t / 30.0f, k2 = t < heavy ? 0.0f : (t - heavy) / 30.0f;
    if (u > 1) u = 1;
    if (k1 > 1) k1 = 1;
    if (k2 > 1) k2 = 1;

    int want = base < 1000 ? base + (int)((float)(1000 - base) * k1) : base;
    want += (int)(800.0f * k2);
    if (want > MAX_FLAKES) want = MAX_FLAKES;
    while (S.nflakes < want) {              /* нові чекають за екраном і вступають по одній */
        Flake *f = &flakes[S.nflakes++];
        memset(f, 0, sizeof *f);
        f->parked = 1; f->y = -1000.0f;
    }
    S.flake_target = want;
    S.speed   = 1.0f + 0.25f * k1 + 0.6f * k2;
    S.windk   = 1.0f + 1.0f * k1 + 2.5f * k2;
    S.accum_k = 2 + (int)(4.0f * k2);

    /* «земля» підіймається разом зі снігом; сніжки на ній їдуть угору */
    const float target = (float)(S.h + 45) * powf(u, 2.3f);
    if (target > S.flood) S.flood = target;
    Win *g = &pool[0];
    const int ny = S.h - (int)S.flood;
    if (ny != g->y) {
        lift_balls(0, ny - g->y, ny);
        g->y = ny;
        S.layout_sig = 0; S.layout_dirty = 1;
    }
    if (u >= 1) S.snowing = 0;              /* екран замело: далі малювати нема чого, процес засинає */
}

/* Машина зі згладжених фігур: кузов, кабіна зі склом, колеса, відвал, маячок. */
static void plow_draw(void)
{
    const double k = 1.0, x = S.plow_x, g = S.h;
    if (x + PLOW_LEN * k < 0 || x > S.w) return;
#define PX(u) (x + (u) * k)
#define PY(u) (g - (u) * k)
    /* кузов і кабіна */
    trap_rrect(PX(0), PY(21), 44 * k, 14 * k, 3 * k);
    trap_quad(PY(32), PY(30.5), PX(11.5), PX(22), PX(10), PX(23));
    trap_quad(PY(30.5), PY(20), PX(10), PX(23), PX(8), PX(27.5));
    trap_flush(p_body);
    /* смуга по низу й капот */
    trap_rrect(PX(0), PY(10), 44 * k, 3 * k, 1.2 * k);
    trap_rrect(PX(28), PY(24.5), 13 * k, 3.5 * k, 1.5 * k);
    trap_flush(p_bdark);
    /* скло */
    trap_quad(PY(30), PY(23), PX(13.5), PX(21.8), PX(12.5), PX(25));
    trap_flush(p_glass);
    /* кріплення й вигнутий відвал */
    trap_rrect(PX(43), PY(12), 5 * k, 3 * k, 1 * k);
    trap_quad(PY(23), PY(12), PX(48), PX(50.5), PX(46.5), PX(49.5));
    trap_quad(PY(12), PY(0), PX(46.5), PX(49.5), PX(49), PX(52));
    trap_flush(p_steel);
    /* колеса з дисками */
    trap_circle(PX(10), PY(5.3), 5.3 * k);
    trap_circle(PX(34), PY(5.3), 5.3 * k);
    trap_flush(p_tyre);
    trap_circle(PX(10), PY(5.3), 2.1 * k);
    trap_circle(PX(34), PY(5.3), 2.1 * k);
    trap_flush(p_steel);
    if ((S.tick / 4) & 1) {                 /* маячок, що блимає */
        trap_rrect(PX(14.5), PY(35.5), 5 * k, 4 * k, 1.6 * k);
        trap_flush(p_beacon);
    }
#undef PX
#undef PY
}

/* ---------- блокування екрана ---------- */

/* Екран блокування — вікно без рамки на весь екран. Запам'ятовуємо такі вікна за
 * подіями створення, а клас перевіряємо лише коли вікно показують. */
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
        fprintf(stderr, l ? "=== екран заблоковано ===\n" : "=== екран розблоковано ===\n");
    S.locked = l;
}

/* Область введення оверлея змінюється лише за натисканням і відпусканням клавіші
 * сніжок: затиснуто — оверлей ловить мишу, відпущено — усе проходить наскрізь. */
static void set_input(int on)
{
    if (on) XShapeCombineMask(S.dpy, S.win, ShapeInput, 0, 0, None, ShapeSet);
    else    XShapeCombineRectangles(S.dpy, S.win, ShapeInput, 0, 0, NULL, 0, ShapeSet, Unsorted);
}

/* Порядок важливий: стираємо старі сніжинки → правимо замети → лагодимо зачеплене →
 * малюємо сніжинки. Пікселі через наш процес не проходять. */
static void render(void)
{
    int ne = 0, nd[CLS_COUNT] = {0};

    /* Грудки й пил малюються тими самими формами й кольорами, що сніжинки. */
    for (int i = 0; i < nchunks; ) {
        Chunk *k = &chunks[i];
        if (k->drawn) {
            int n = flake_rects(&erase_rects[ne], k->dcls, k->px, k->py);
            for (int j = 0; j < n; j++) repair(&erase_rects[ne + j]);
            ne += n;
            k->drawn = 0;
        }
        if (k->dead) {                          /* видаляємо, переставляючи останню на її місце */
            *k = chunks[--nchunks];
            continue;
        }
        const int x = (int)k->x, y = (int)k->y;
        int c = k->ghost ? k->cls : (k->mass >= 4 ? CLS_NEAR : k->mass >= 2 ? CLS_MID : CLS_FAR);
        if (k->ghost && k->life < 10 && c > 0) c--;     /* пил під кінець дрібнішає й блідне */
        if (k->ghost && k->life < 5) c = 0;
        if (x >= 1 && x < S.w - 2 && y >= 1 && nd[c] < MAX_FLAKES * 2 + MAX_CHUNKS * 2 - 2 - S.nflakes * 2) {
            nd[c] += flake_rects(&draw_rects[c][nd[c]], c, x, y);
            k->px = (int16_t)x; k->py = (int16_t)y; k->dcls = (uint8_t)c; k->drawn = 1;
        }
        i++;
    }

    for (int i = 0; i < S.nflakes; i++) {
        Flake *f = &flakes[i];

        if (f->drawn) {
            int k = flake_rects(&erase_rects[ne], f->dcls, f->px, f->py);
            for (int j = 0; j < k; j++)
                repair(&erase_rects[ne + j]);
            ne += k;
            f->drawn = 0;
        }
        if (f->y < -2.0f)
            continue;                           /* ще над екраном */

        int x = f->x, y = (int)f->y, c = f->cls;
        nd[c] += flake_rects(&draw_rects[c][nd[c]], c, x, y);
        f->px = (int16_t)x; f->py = (int16_t)y;
        f->dcls = (uint8_t)c; f->drawn = 1;
    }

    if (ne)
        XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &transparent, erase_rects, ne);

    balls_clear();
    for (int i = 0; i <= MAX_WINS; i++) {
        Win *w = &pool[i];
        if (!w->used || w->d_hi < w->d_lo) continue;
        sync_win(w, w->d_lo, w->d_hi);
    }
    flush_clear();
    flush_fill();
    flush_frac();


    int any_ball = 0;
    for (int i = 0; i < MAX_BALLS; i++)
        if (balls[i].state != B_FREE && !balls[i].hidden) { ball_draw(&balls[i]); any_ball = 1; }
    if (any_ball) snowman_deco();

    if (S.plow) plow_draw();

    for (int c = 0; c < CLS_COUNT; c++)
        if (nd[c])
            XRenderFillRectangles(S.dpy, PictOpSrc, S.pic, &cls_color[c], draw_rects[c], nd[c]);
}

/* ---------- X11 ---------- */

/* Робоча область (екран без панелі). Нижня межа — це «земля». */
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
    /* Вікно розміром точно з монітор Muffin вважає повноекранним (і ховає
     * панель). Тому оверлей завжди хоча б на піксель менший за екран. */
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
        fprintf(stderr, "snow: немає 32-бітного візуала (потрібен композитор)\n");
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

    /* Порожня область введення: усі клацання й рухи миші проходять наскрізь. */
    XShapeCombineRectangles(S.dpy, S.win, ShapeInput, 0, 0, NULL, 0, ShapeSet, Unsorted);

    XRenderPictFormat *pf = XRenderFindVisualFormat(S.dpy, vi.visual);
    if (!pf) {
        fprintf(stderr, "snow: XRender не знає формат візуала\n");
        return -1;
    }
    S.pic = XRenderCreatePicture(S.dpy, S.win, pf, 0, NULL);

    XMapRaised(S.dpy, S.win);
    return 0;
}

static void handle_event(XEvent *e)
{
    if (S.sync_ev && e->type == S.sync_ev + XSyncAlarmNotify) {
        XSyncAlarmNotifyEvent *a = (XSyncAlarmNotifyEvent *)e;
        if (a->alarm == S.idle_alarm) {
            S.idle_alarm = set_alarm(S.idle_alarm, XSyncPositiveTransition, (unsigned)S.idle_start * 1000u);
            blizzard_start();
        } else if (a->alarm == S.active_alarm) {
            XSyncDestroyAlarm(S.dpy, S.active_alarm);
            S.active_alarm = None;
            blizzard_end();
        }
        return;
    }
    switch (e->type) {
    case PropertyNotify: {
        Atom a = e->xproperty.atom;
        if (e->xproperty.window == S.root) {
            if (a == S.a_list) { S.list_dirty = 1; S.layout_dirty = 1; }
            else if (a == S.a_workarea) S.area_dirty = 1;      /* панель або екран змінилися */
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
        } else if (hot_match(&e->xkey, &S.restart_hot)) {
            /* Машина змітає сніг, і все накопичується наново. На паузі або з вимкненою
             * машиною — миттєвий перезапуск програми. */
            if (S.plow || S.wipe || S.bliz) { /* машина вже їде або триває заметіль */ }
            else if (S.plow_on && !S.paused) plow_start();
            else S.restart = 1;
        }
        break;
    case Expose:
        if (e->xexpose.count == 0) S.need_full = 1;        /* наприклад, після сну */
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

/* ---------- налаштування ---------- */

static char cfg_pause_key[64] = "Ctrl+Alt+s";
static char cfg_cycle_key[64] = "Ctrl+Alt+c";
static char cfg_restart_key[64] = "Ctrl+Alt+r";
static char cfg_ball_key[64]  = "Control_R";
static int  cfg_start_paused, cfg_snowballs = 1, cfg_plow = 1, cfg_inset = 6;
static int  cfg_bliz = 1, cfg_idle = 300, cfg_cover = 300;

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

/* Файл виду «ключ = значення», # — коментар. Відсутність файлу не помилка. */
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
        else if (!strcmp(k, "restart_key"))  snprintf(cfg_restart_key, sizeof cfg_restart_key, "%s", v);
        else if (!strcmp(k, "snowball_key")) snprintf(cfg_ball_key, sizeof cfg_ball_key, "%s", v);
        else if (!strcmp(k, "snowballs"))    cfg_snowballs = cfg_bool(v);
        else if (!strcmp(k, "mode"))         S.cycle = !strcasecmp(v, "cycle");
        else if (!strcmp(k, "cycle_snow_seconds"))   S.cycle_on = atoi(v);
        else if (!strcmp(k, "cycle_period_seconds")) S.cycle_period = atoi(v);
        else if (!strcmp(k, "pause_when_maximized")) S.auto_pause = cfg_bool(v);
        else if (!strcmp(k, "start_paused")) cfg_start_paused = cfg_bool(v);
        else if (!strcmp(k, "restart_plow")) cfg_plow = cfg_bool(v);
        else if (!strcmp(k, "window_inset")) cfg_inset = atoi(v);
        else if (!strcmp(k, "idle_blizzard")) cfg_bliz = cfg_bool(v);
        else if (!strcmp(k, "idle_blizzard_after_seconds")) cfg_idle = atoi(v);
        else if (!strcmp(k, "idle_blizzard_cover_seconds")) cfg_cover = atoi(v);
        else fprintf(stderr, "snow: невідомий ключ у конфігу: %s\n", k);
    }
    fclose(f);
}

static void usage(const char *argv0)
{
    fprintf(stderr,
        "використання: %s [-c конфіг] [-n сніжинок] [-f fps] [-a накопичення]\n"
        "       [-k клавіша_паузи] [-K клавіша_режиму] [-b клавіша_сніжок] [-C] [-M] [-w] [-d]\n"
        "       [-R клавіша_перезапуску]\n"
        "налаштування за замовчуванням: ~/.config/snow/snow.conf\n", argv0);
}

int main(int argc, char **argv)
{
    S.fps = 20;
    S.nflakes = 300;
    S.accum = 1;
    S.cycle_on = 120;
    S.cycle_period = 600;
    S.held = S.roll = -1;

    /* Порядок: значення за замовчуванням → конфіг → ключі командного рядка. */
    char cfg_path[512];
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (xdg && *xdg) snprintf(cfg_path, sizeof cfg_path, "%s/snow/snow.conf", xdg);
    else snprintf(cfg_path, sizeof cfg_path, "%s/.config/snow/snow.conf", home ? home : ".");
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "-c")) snprintf(cfg_path, sizeof cfg_path, "%s", argv[i + 1]);
    load_config(cfg_path);

    int opt, warm = 0;
    while ((opt = getopt(argc, argv, "c:n:f:a:k:K:R:b:CMwdh")) != -1) {
        switch (opt) {
        case 'c': break;
        case 'n': S.nflakes = atoi(optarg); break;
        case 'f': S.fps = atoi(optarg); break;
        case 'a': S.accum = atoi(optarg); break;
        case 'k': snprintf(cfg_pause_key, sizeof cfg_pause_key, "%s", optarg); break;
        case 'K': snprintf(cfg_cycle_key, sizeof cfg_cycle_key, "%s", optarg); break;
        case 'R': snprintf(cfg_restart_key, sizeof cfg_restart_key, "%s", optarg); break;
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
    S.plow_on = cfg_plow;
    S.bliz_on = cfg_bliz;
    S.idle_start = cfg_idle < 5 ? 5 : cfg_idle;
    S.cover = cfg_cover < 20 ? 20 : cfg_cover;
    S.speed = S.windk = 1.0f;
    S.accum_k = 1;
    S.flake_target = S.base_flakes = S.nflakes;
    if (cfg_inset < 0) cfg_inset = 0;
    if (cfg_inset > 40) cfg_inset = 40;
    S.inset = (cfg_inset + COLW - 1) / COLW;

    S.dpy = XOpenDisplay(NULL);
    if (!S.dpy) {
        fprintf(stderr, "snow: не вдалося відкрити дисплей X11\n");
        return 1;
    }
    S.scr  = DefaultScreen(S.dpy);
    S.root = RootWindow(S.dpy, S.scr);
    XSetErrorHandler(on_xerror);

    int ev, err;
    if (!XShapeQueryExtension(S.dpy, &ev, &err) || !XRenderQueryExtension(S.dpy, &ev, &err)) {
        fprintf(stderr, "snow: потрібні розширення SHAPE і RENDER\n");
        return 1;
    }

    /* Другий екземпляр не потрібен: два оверлеї подвоїли б навантаження. */
    Atom a_sel = XInternAtom(S.dpy, "_SNOW_OVERLAY_RUNNING", False);
    if (XGetSelectionOwner(S.dpy, a_sel) != None) {
        fprintf(stderr, "snow: вже запущено\n");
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
    flood_color         = drift_color;      /* той самий колір, що в замету: межі між ними не видно */
    for (int i = 0; i < 3; i++)
        frac_color[i]   = premul(0.95f, 0.97f, 1.00f, 0.96f * (float)(i + 1) / 4.0f);
    a8_fmt   = XRenderFindStandardFormat(S.dpy, PictStandardA8);
    p_dimple = solid(0.55f, 0.66f, 0.82f, 0.20f);
    p_dark   = solid(0.12f, 0.12f, 0.16f, 1.00f);
    p_orange = solid(0.93f, 0.48f, 0.12f, 1.00f);
    p_red    = solid(0.70f, 0.16f, 0.18f, 1.00f);
    p_body   = solid(0.93f, 0.56f, 0.10f, 1.00f);
    p_bdark  = solid(0.74f, 0.40f, 0.07f, 1.00f);
    p_glass  = solid(0.66f, 0.82f, 0.93f, 1.00f);
    p_steel  = solid(0.62f, 0.67f, 0.73f, 1.00f);
    p_beacon = solid(1.00f, 0.80f, 0.15f, 1.00f);
    p_tyre   = solid(0.12f, 0.12f, 0.16f, 1.00f);

    /* Верхній край панелі: нижній край оверлея, сніг із країв не осипається. */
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

    setup_hotkey(cfg_pause_key, &S.pause_hot, "пауза й продовження");
    setup_hotkey(cfg_cycle_key, &S.cycle_hot, "режим з перервами");
    setup_hotkey(cfg_restart_key, &S.restart_hot, "перезапуск");

    if (strcmp(cfg_ball_key, "none") != 0) {
        KeySym ks = XStringToKeysym(cfg_ball_key);
        KeyCode kc = ks == NoSymbol ? 0 : XKeysymToKeycode(S.dpy, ks);
        if (!kc)
            fprintf(stderr, "snow: не розумію клавішу сніжок \"%s\" (приклад: Control_R)\n", cfg_ball_key);
        else {
            /* Без автоповтору: поки клавішу тримають, надходить лише натискання. */
            XkbSetDetectableAutoRepeat(S.dpy, True, NULL);
            S.grab_failed = 0;
            XGrabKey(S.dpy, kc, AnyModifier, S.root, False, GrabModeAsync, GrabModeAsync);
            XSync(S.dpy, False);
            if (S.grab_failed)
                fprintf(stderr, "snow: клавішу сніжок %s вже зайняла інша програма\n", cfg_ball_key);
            else {
                S.ball_keycode = kc;
                fprintf(stderr, "snow: сніжки — тримайте %s і ведіть мишею по замету\n", cfg_ball_key);
            }
        }
    }

    /* Слухаємо список вікон, робочу область і появу вікон верхнього рівня
     * (для екрана блокування); далі — лише за подіями. */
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

    if (S.bliz_on) {
        int serr, maj, min, n = 0;
        if (XSyncQueryExtension(S.dpy, &S.sync_ev, &serr) && XSyncInitialize(S.dpy, &maj, &min)) {
            XSyncSystemCounter *list = XSyncListSystemCounters(S.dpy, &n);
            for (int i = 0; list && i < n; i++)
                if (!strcmp(list[i].name, "IDLETIME")) S.idle_counter = list[i].counter;
            if (list) XSyncFreeSystemCounterList(list);
        }
        if (S.idle_counter) {
            S.idle_alarm = set_alarm(None, XSyncPositiveTransition, (unsigned)S.idle_start * 1000u);
            /* запустилися, коли за комп'ютером уже давно нікого немає */
            XSyncValue v;
            if (XSyncQueryCounter(S.dpy, S.idle_counter, &v) && !XSyncValueHigh32(v) &&
                XSyncValueLow32(v) >= (unsigned)S.idle_start * 1000u && !S.user_paused)
                blizzard_start();
        } else {
            S.sync_ev = 0;
            fprintf(stderr, "snow: X-сервер не повідомляє час простою, заметіль у простої вимкнено\n");
        }
    }
    S.user_paused = cfg_start_paused;

    /* SIGUSR1 — пауза, SIGUSR2 — режим з перервами. Через signalfd, щоб
     * сигнал не можна було пропустити між перевіркою й засинанням. */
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
            if (update_pause())             /* клавіша, сигнал або блокування екрана */
                XFlush(S.dpy);
            /* На паузі кадрів немає, тому зміни вікон застосовуємо одразу.
             * Запити до сервера могли принести нові події: перевіряємо ще раз. */
            if (S.paused && (S.layout_dirty || S.area_dirty)) {
                apply_layout();
                XFlush(S.dpy);
                continue;
            }
            break;
        }
        if (S.restart) break;
        /* Таймер кадрів стоїть, поки малювати нема чого; будимо його, коли щось сталося. */
        if (!S.paused && !S.timer_on &&
            (S.kick || S.layout_dirty || S.area_dirty || S.grab || S.need_full))
            set_timer(1);
        S.kick = 0;

        if (poll(fds, 4, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[0].revents & (POLLERR | POLLHUP))
            break;                          /* X-сервер закрився */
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
            /* Зміни вікон накопичуємо й застосовуємо раз на кадр, а не на кожну подію. */
            if (S.layout_dirty || S.area_dirty)
                apply_layout();
            if (S.paused) { XFlush(S.dpy); continue; }
            if (S.need_full) { full_redraw(); S.need_full = 0; }
            /* Пропущені тіки не наздоганяємо: один крок фізики на кадр. */
            S.tick++;
            if (S.bliz && !S.plow) blizzard_step();
            physics_step();
            balls_step();
            if (S.plow) plow_step();
            if (S.wipe) wipe_step();
            else if (S.gust > 0) { S.gust *= 0.93f; if (S.gust < 4) S.gust = 0; }   /* вітер стихає */
            if (nchunks) chunks_step();
            if (S.balls_moved) { full_redraw(); S.balls_moved = 0; }
            render();
            XFlush(S.dpy);

            /* Снігопад на перерві й усе вляглося — зупиняємо таймер кадрів.
             * Замети лишаються на екрані, процес спить до наступної події. */
            int busy = S.snowing || S.airborne || nchunks || S.grab || S.layout_dirty || S.plow || S.wipe || S.gust > 0 || (S.bliz && S.snowing);
            for (int i = 0; i < MAX_BALLS && !busy; i++)
                busy = balls[i].state == B_FALL || balls[i].state == B_HELD;
            if (busy) S.idle = 0;
            else if (++S.idle > 3) set_timer(0);
        }
    }

    XDestroyWindow(S.dpy, S.win);
    XCloseDisplay(S.dpy);

    if (S.restart) {
        /* Перезапуск за клавішею: той самий виконуваний файл із тими самими ключами.
     * Замети й сніжки зникають, конфіг читається наново. */
        if (strchr(argv[0], '/')) execv(argv[0], argv);
        execv("/proc/self/exe", argv);
        perror("snow: не вдалося перезапуститися");
        return 1;
    }
    return 0;
}
