/* main.c - WipeOut Pocket for the Neo Geo Pocket Color
 * Studio So Not Kansai
 *
 * The road is a raster effect: an H-blank interrupt (Timer 0 clocked by
 * H-blank) writes, every line,
 *     scroll plane 1 X and Y   (texture row select + curve/steer shift)
 *     palette 0 colour 1       (track stripes / finish line)
 *     the backdrop colour      (per-line sky gradient above the horizon)
 * from tables built a frame ahead, double-buffered and swapped in V-blank.
 * Scroll plane 2 holds each track's horizon; ships, gantry, pads, mines,
 * rockets and the HUD are sprites. 60 fps.
 *
 * Flow: TITLE (attract mode) -> SHIP -> TRACK -> RACE -> RESULT ->
 *       RETRY / TRACKS / RECORDS. CONTROLS from the title.
 *
 * Race: Up thrust, Down airbrake, Left/Right steer, A fire the newest
 * item (stack of 3), B barrel roll, Option retire.
 *
 * Tuning constants are near the top of this file: BOOST, BUMP_*,
 * CATCH_GAP, HIT_VX, LOCK_T, ROLL_*, ship_top/thrust/grip.
 * Set SHOW_IDLE to 1 to see spare CPU instead of speed.
 */

#define CARTHDR_IMPL
#include "carthdr.h"
#include "ngpc.h"
#include "library.h"
#include "road_tex.h"

/* ---- registers not in ngpc.h (TLCS-900/H on-chip) -------------------- */
#define R_TRUN     (*(volatile u8 *)0x0020)
#define R_TREG0    (*(volatile u8 *)0x0022)
#define R_T01MOD   (*(volatile u8 *)0x0024)
#define R_INTET10  (*(volatile u8 *)0x0073)   /* low nibble: INTT0 level */
#define R_SCR1_X   (*(volatile u8 *)0x8032)
#define R_SCR1_Y   (*(volatile u8 *)0x8033)
#define R_RAS_Y    (*(volatile u8 *)0x8009)
#define R_TRK_COL  (*(volatile u16 *)0x8282)  /* scroll 1 palette 0, colour 1 */
#define R_SCR2_X   (*(volatile u8 *)0x8034)

#define RASTER_LEVEL 5
#define LINES        152

/* sprites */
#define SPR_PLAYER  0                 /* 0-5   */
#define SPR_RIVAL   6                 /* 6-11, 12-17 */
#define SPR_GANTRY  18                /* world pool 18-39: objects, gantry, pads */
#define N_GANTRY    22
#define SPR_HUD0    40                /* HUD packs 40-63 (24 max) */
#define SHOW_IDLE   0                 /* 1: spare-CPU count instead of speed */
#define N_SPR       64
#define GANTRY_MIN  8                 /* dy range the gantry is drawn in */
#define GANTRY_MAX  44
#define T_CHEQ      (SHIP_BASE + N_SHIP_TILES)   /* gantry tiles after the ships */
#define T_PYLON_L   (T_CHEQ + 4)       /* +w-1, w = 1..4 px */
#define T_PYLON_R   (T_CHEQ + 8)
#define GRID_BACK   700               /* start this far behind the line */
#define RACE_LAPS   3
#define T_BAR       (T_CHEQ + 12)      /* menu stat bar: full, empty */
#define T_PAD       (T_CHEQ + 14)      /* speed pad, 2/4/6/8 rows */
#define T_IPAD      (T_CHEQ + 18)      /* item pad, 2/4/6/8 rows */
#define T_MINE      (T_CHEQ + 22)      /* near, far */
#define T_ROCKET    (T_CHEQ + 24)      /* near, far */
#define T_SHIELD    (T_CHEQ + 26)      /* HUD icon */
#define T_LIGHT     (T_CHEQ + 27)      /* start lights: red, green, off */
#define CD_LIGHT    60                 /* frames per red light */
#define CD_GO       (CD_LIGHT * 3)     /* green: race on */

/* items: one slot. A uses it, B is the barrel roll. */
#define IT_NONE     0
#define IT_TURBO    1                  /* 2 s of pad boost */
#define IT_SHIELD   2                  /* 3 s: rockets and mines can't touch you */
#define IT_MINE     3                  /* dropped behind; stops ANY ship dead */
#define IT_ROCKET   4                  /* flies ahead; hits like a huge bump */
#define TURBO_T     120
#define SHIELD_T    180
#define ROLL_T      24                 /* barrel roll frames */
#define ROLL_SAFE0  4                  /* untouchable from ... */
#define ROLL_SAFE1  20                 /* ... to */
#define ROLL_CD     90                 /* before the next roll */
#define N_OBJ       6
#define OB_MINE     1
#define OB_ROCKET   2
#define ROCKET_ADD  3000               /* rocket speed over the firer's */
#define ROCKET_T    120                /* frames before it fizzles */
#define MINE_ARM    20                 /* frames before a mine is live */
#define HIT_VX      120                /* rocket's sideways knock */
#define LOCK_T      30                 /* CPU lock-on warning: 0.5 s */
#define ME          0                  /* owner ids: 0 you, 1-2 CPU ships */
#define PLAYER_Z    190                /* your ship sits this far ahead of the camera */
#define BOOST       1600               /* a pad lets you go this far over top speed */
#define BOOST_T     90                 /* for 1.5 s */
#define BUMP_Z      60                 /* ships touch closer than this along the track */
#define BUMP_X      72                 /* ... and this across it (px units) */
#define BUMP_VX     40                 /* sideways knock */
#define CATCH_GAP   1250               /* rubber band maxes out (+2500) this far behind */

/* ships: Kitsune balanced, Tanuki quick off the line and grippy,
   Tengu fastest and twitchy. Physics in 8.8. */
static const char * const ship_name[3] = {"KITSUNE", "TANUKI", "TENGU"};
static const u16 ship_top[3]    = {6000, 5700, 6400};
static const u8  ship_thrust[3] = {60, 78, 46};
static const u8  ship_grip[3]   = {10, 12, 8};
static const u8  ship_bar[3][3] = {{6, 5, 5}, {4, 8, 7}, {8, 3, 3}};  /* of 8 */
static u8  ship;                      /* yours */
static u16 top_speed;
static u8  thrust, grip;

/* ---- double-buffered per-line tables --------------------------------- */
static u8  tab_x[2][LINES];
static u8  tab_y[2][LINES];
static u16 tab_c[2][LINES];
static volatile u8 front;          /* buffer the interrupt reads */
static u8  * volatile isr_x;       /* the interrupt reads through these, */
static u8  * volatile isr_y;       /* swapped in V-blank: no index maths  */
static u16 * volatile isr_c;       /* in the interrupt                    */
static volatile u8 ras_adj;        /* line offset, calibrated with B */
static volatile u8 raster_on;

/* per-frame state */
static u32 camz;
static u16 zfrac;                  /* camz fraction, /512 */
static s16 pvx;                    /* your sideways knock from bumps */
static u8  boost_t;                /* frames of pad boost left */
#define MAX_ITEMS 3
static u8  items[MAX_ITEMS];       /* your stack: newest on top, A fires the top */
static u8  n_items;
static u8  on_ipad;                /* one pickup per pass over an item pad */
static u8  shield_t, roll_t, roll_cd, warn_t;
static u8  cd_t;                   /* start countdown frames */
static u16 rnd;
static s16 px;                     /* lateral, +-256 = road edge */
static s16 speed;
static s16 cen[NFLOOR + 1];        /* road centre offset per floor line */
static u8  tun[NFLOOR + 1];        /* tunnel flag per floor line */
static u16 sky_x;                  /* 8.8 */
static s8  bank;                   /* -1 left, 0, 1 right */

typedef struct { u32 z; s16 x; s16 speed; s16 vx; u16 f; u8 kind; u8 boost; u8 item; u8 lock; u8 shield; u8 db; } RIVAL;
typedef struct { u32 z; s16 x; s16 speed; u8 kind; u8 t; u8 owner; } OBJ;
static OBJ obj[N_OBJ];
typedef struct { u32 z; s16 x; s16 speed; s16 vx; } BODY;
static RIVAL rival[2];

/* ship sprites are positioned with the frame they belong to and written
   in V-blank with the table swap, so ships and road move together */
typedef struct { u16 tile; u8 x, y, pal, on; } SPR;
static SPR pend[N_SPR];

/* sprite palette 3: 1 = near black, 2 = yellow, 3 = white (the BIOS font
   draws in colour 3). Gantry tiles scale with distance: 4 banners (2-8 rows
   deep, 2-4 px chequer) and 1-4 px pylons for each side. */
static const u16 gantry_tiles[30][8] = {
    {0xF5F5, 0xF5F5, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000},   /* banner 2 rows, 2px chequer */
    {0xF5F5, 0xF5F5, 0x5F5F, 0x5F5F, 0x0000, 0x0000, 0x0000, 0x0000},   /* banner 4 rows, 2px chequer */
    {0xFD5F, 0xFD5F, 0xFD5F, 0x57F5, 0x57F5, 0x57F5, 0x0000, 0x0000},   /* banner 6 rows, 3px chequer */
    {0xFF55, 0xFF55, 0xFF55, 0xFF55, 0x55FF, 0x55FF, 0x55FF, 0x55FF},   /* banner 8 rows, 4px chequer */
    {0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000},   /* left pylon 1px */
    {0xA000, 0xA000, 0xA000, 0xA000, 0xA000, 0xA000, 0xA000, 0xA000},   /* left pylon 2px */
    {0xA800, 0xA800, 0xA800, 0xA800, 0xA800, 0xA800, 0xA800, 0xA800},   /* left pylon 3px */
    {0xAA00, 0xAA00, 0xAA00, 0xAA00, 0xAA00, 0xAA00, 0xAA00, 0xAA00},   /* left pylon 4px */
    {0x0002, 0x0002, 0x0002, 0x0002, 0x0002, 0x0002, 0x0002, 0x0002},   /* right pylon 1px */
    {0x000A, 0x000A, 0x000A, 0x000A, 0x000A, 0x000A, 0x000A, 0x000A},   /* right pylon 2px */
    {0x002A, 0x002A, 0x002A, 0x002A, 0x002A, 0x002A, 0x002A, 0x002A},   /* right pylon 3px */
    {0x00AA, 0x00AA, 0x00AA, 0x00AA, 0x00AA, 0x00AA, 0x00AA, 0x00AA},   /* right pylon 4px */
    {0x0000, 0x0000, 0x3FFC, 0x3FFC, 0x3FFC, 0x3FFC, 0x0000, 0x0000},   /* menu bar, full (colour 3) */
    {0x0000, 0x0000, 0x1554, 0x1554, 0x1554, 0x1554, 0x0000, 0x0000},   /* menu bar, empty (colour 1) */
    {0x5AA5, 0x9696, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000},   /* speed pad, 2 rows */
    {0x5AA5, 0x9696, 0xA55A, 0x6969, 0x0000, 0x0000, 0x0000, 0x0000},   /* speed pad, 4 rows */
    {0x5AA5, 0x9696, 0xA55A, 0x6969, 0x5AA5, 0x9696, 0x0000, 0x0000},   /* speed pad, 6 rows */
    {0x5AA5, 0x9696, 0xA55A, 0x6969, 0x5AA5, 0x9696, 0xA55A, 0x6969},   /* speed pad, 8 rows */
    {0x5FF5, 0xD7D7, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000},   /* item pad, 2 rows */
    {0x5FF5, 0xD7D7, 0xF55F, 0x7D7D, 0x0000, 0x0000, 0x0000, 0x0000},   /* item pad, 4 rows */
    {0x5FF5, 0xD7D7, 0xF55F, 0x7D7D, 0x5FF5, 0xD7D7, 0x0000, 0x0000},   /* item pad, 6 rows */
    {0x5FF5, 0xD7D7, 0xF55F, 0x7D7D, 0x5FF5, 0xD7D7, 0xF55F, 0x7D7D},   /* item pad, 8 rows */
    {0x0000, 0x0200, 0x2148, 0x07D0, 0x27D8, 0x0550, 0x2008, 0x0000},   /* mine, near */
    {0x0000, 0x0000, 0x0000, 0x0200, 0x0740, 0x0100, 0x0000, 0x0000},   /* mine, far */
    {0x0140, 0x0690, 0x1AA4, 0x1BE4, 0x1BE4, 0x07D0, 0x0280, 0x0200},   /* rocket, near */
    {0x0000, 0x0000, 0x0100, 0x0640, 0x0740, 0x0200, 0x0000, 0x0000},   /* rocket, far */
    {0x0FF0, 0x3AAC, 0xE00B, 0xE00B, 0xE00B, 0x382C, 0x0EB0, 0x03C0},   /* shield icon (HUD) */
    {0x0550, 0x1FF4, 0x7FFD, 0x7FFD, 0x7FFD, 0x7FFD, 0x1FF4, 0x0550},   /* start light, colour 3 (red with palette 0) */
    {0x0550, 0x1AA4, 0x6AA9, 0x6AA9, 0x6AA9, 0x6AA9, 0x1AA4, 0x0550},   /* start light, colour 2 (green with palette 2) */
    {0x0550, 0x1554, 0x5555, 0x5555, 0x5555, 0x5555, 0x1554, 0x0550},   /* start light, off */
};

/* current track */
static u8  track;
static u8  reverse;                   /* driving this track backwards */
static u8  rev_ok;                    /* Konami code entered */
static u8  rtrk;                      /* records index: track, +3 if reversed */
static const TRACK *T;
static u32 lap_len;
static u16 col_a, col_b;
static const u16 *grad;               /* per-line sky colours, read by the ISR */
static volatile u16 below;            /* backdrop under the horizon */

/* race state */
static u8  lap, done, started;
static u32 next_line;
static u16 race_fr, lap_fr, lap_start, best_lap;
static u8  split_t;                   /* frames left showing the last lap */

/* ---- sign-safe helpers (hockey.c) -------------------------------------- */
static s32 sar32(s32 v, u8 n) {
    u32 m;
    if (v >= 0) { m = (u32)v; return (s32)(m >> n); }
    m = (u32)(0 - v);
    return (s32)(0 - (s32)(m >> n));
}

/* ---- the H-blank interrupt ------------------------------------------- */
void __interrupt hbl_isr(void) {
    u8 y;
    if (!raster_on) return;
    y = (u8)(R_RAS_Y + ras_adj);
    if (y < LINES) {
        R_SCR1_X = isr_x[y];
        R_SCR1_Y = isr_y[y];
        R_TRK_COL = isr_c[y];
        if (y < HZ) BG_PAL = grad[y];     /* sky gradient, one colour a line */
        else if (y == HZ) BG_PAL = below; /* menus: dark panel under the sky */
    }
}

static void raster_start(void) {
    __asm(" di");
    HBL_INT = hbl_isr;                        /* same vector as TI0 */
    R_T01MOD = (u8)(R_T01MOD & 0xFC);         /* T0 clock = TI0 = H-blank */
    R_TREG0 = 1;                              /* interrupt every line */
    R_INTET10 = (u8)((R_INTET10 & 0xF0) | RASTER_LEVEL);
    R_TRUN = (u8)(R_TRUN | 0x81);             /* prescaler + timer 0 run */
    __asm(" ei");
}

/* ---- build next frame's tables --------------------------------------- */
static void build_tables(u8 b) {
    u32 xu;                           /* curve offset, 8.8, biased +0x8000 px */
    s16 dx, sh, c, lim;
    u16 pb, hw;
    u16 zl, lz, end, segpos, to_finish;
    u16 z;
    u8 dy, u, y, si, sj, row, ns;
    u32 lapz;
    const u16 *sl;
    const s8 *sc;
    const u8 *st;

    sl = T->seg_len; sc = T->seg_curve; st = T->seg_tunnel; ns = T->n_segs;

    /* where in the lap, and which segment we're in */
    lapz = camz % lap_len;
    to_finish = (u16)(lap_len - lapz);
    si = 0;
    z = (u16)lapz;
    while (z >= sl[si]) { z = (u16)(z - sl[si]); si++; }
    segpos = z;

    /* no function calls per line: the curve sum is kept biased so its >>8
       is unsigned, and the steer shift uses px+256 (always positive here)
       so it is a 16-bit unsigned multiply. Same road, to within a pixel. */
    xu = 0x800000UL; dx = 0;
    pb = (u16)(px + 256);
    sj = si;
    end = sl[si];
    for (dy = NFLOOR; dy >= 1; dy--) {
        zl = z_of_dy[dy];
        if (zl > ZFAR) zl = ZFAR;
        lz = (u16)(segpos + zl);
        while (lz >= end) {                   /* walk segments outward */
            sj++;
            if (sj >= ns) sj = 0;
            end = (u16)(end + sl[sj]);
        }
        dx = (s16)(dx + sc[sj]);
        xu += (u32)(s32)dx;
        hw = hw_of_dy[dy];
        sh = (s16)((u16)((u16)(pb * hw) >> 8) - hw);
        c = (s16)((s16)((u16)(xu >> 8) - 0x8000U) - sh);
        lim = (s16)(176 - hw - (hw >> 1));
        if (c > lim) c = lim;
        if (c < (s16)(0 - lim)) c = (s16)(0 - lim);
        cen[dy] = c;
        tun[dy] = st[sj];

        y = (u8)(HZ + dy - 1);
        row = (u8)(dy - 1);
        if (tun[dy]) row = (u8)(row + ROW_TUN);
        tab_x[b][y] = (u8)(48 - c);
        tab_y[b][y] = (u8)(row - y);
        if (zl >= to_finish && zl < to_finish + FINISH_W)
            tab_c[b][y] = COL_FINISH;
        else if ((((u16)camz + zl) >> STRIPE_SH) & 1)
            tab_c[b][y] = col_b;
        else
            tab_c[b][y] = col_a;
    }

    /* above the horizon: ceiling rows inside tunnels, else transparent */
    for (u = 1; u <= NROOF; u++) {
        y = (u8)(HZ - u);
        if (tun[u]) {
            tab_x[b][y] = (u8)(48 - cen[u]);
            tab_y[b][y] = (u8)(ROW_ROOF + u - 1 - y);
            tab_c[b][y] = tab_c[b][HZ + u - 1];
        } else {
            tab_x[b][y] = 0;
            tab_y[b][y] = (u8)(ROW_BLANK + 2 - y);   /* middle of the 4 blank
                                       rows, so a line of raster lag either way
                                       still lands on see-through */
            tab_c[b][y] = col_a;
        }
    }
}

/* ---- speed pads, bumps ------------------------------------------------ */
static s16 decay(s16 v) {                     /* ease a knock back to 0 */
    s16 m;
    if (v > 0) { m = (s16)(v - (v >> 3) - 1); if (m < 0) m = 0; return m; }
    if (v < 0) { m = (s16)(0 - v); m = (s16)(m - (m >> 3) - 1); if (m < 0) m = 0; return (s16)(0 - m); }
    return 0;
}

static s16 absv(s16 v) {
    if (v < 0) return (s16)(0 - v);
    return v;
}

/* a pad within 900 ahead: returns its kind (0 none) and its x */
static u8 pad_ahead(u32 z, s16 *x) {
    u16 lz, d;
    u8 i;
    lz = (u16)(z % lap_len);
    for (i = 0; i < T->n_pads; i++) {
        if (T->pad_z[i] >= lz) d = (u16)(T->pad_z[i] - lz);
        else d = (u16)(T->pad_z[i] + (u16)lap_len - lz);
        if (d < 900) { *x = T->pad_x[i]; return T->pad_t[i]; }
    }
    return 0;
}

/* air-hockey bump: the ship behind hands 3/4 of its closing speed to the
   one in front, and both get knocked apart sideways */
static void bump(BODY *a, BODY *b) {
    s32 dz;
    s16 dx, cl, t;
    BODY *rear, *fr;
    dz = (s32)(b->z - a->z);
    if (dz >= BUMP_Z || dz <= -BUMP_Z) return;
    dx = (s16)(b->x - a->x);
    if (absv(dx) >= BUMP_X) return;
    if (dx >= 0) { a->vx = -BUMP_VX; b->vx = BUMP_VX; }
    else         { a->vx = BUMP_VX;  b->vx = -BUMP_VX; }
    if (dz >= 0) { rear = a; fr = b; } else { rear = b; fr = a; }
    cl = (s16)(rear->speed - fr->speed);
    if (cl > 0) {
        t = (s16)((cl >> 1) + (cl >> 2));
        rear->speed = (s16)(rear->speed - t);
        fr->speed = (s16)(fr->speed + t);
    }
    fr->z = rear->z + BUMP_Z;                 /* separate (forward only) */
}

static void bumps(void) {
    BODY p, r0, r1;
    p.z = camz + PLAYER_Z; p.x = px; p.speed = speed; p.vx = pvx;
    r0.z = rival[0].z; r0.x = rival[0].x; r0.speed = rival[0].speed; r0.vx = rival[0].vx;
    r1.z = rival[1].z; r1.x = rival[1].x; r1.speed = rival[1].speed; r1.vx = rival[1].vx;
    bump(&p, &r0);
    bump(&p, &r1);
    bump(&r0, &r1);
    camz = p.z - PLAYER_Z; px = p.x; speed = p.speed; pvx = p.vx;
    rival[0].z = r0.z; rival[0].x = r0.x; rival[0].speed = r0.speed; rival[0].vx = r0.vx;
    rival[1].z = r1.z; rival[1].x = r1.x; rival[1].speed = r1.speed; rival[1].vx = r1.vx;
}

/* ---- items and objects ------------------------------------------------ */
static u8 random_item(void) {
    u8 r;
    rnd = (u16)(rnd * 109U + 89U);
    r = (u8)(rnd >> 8);
    while (r >= 20) r = (u8)(r - 20);         /* no %: cc900 */
    if (r < 6) return IT_TURBO;               /* 30% */
    if (r < 9) return IT_SHIELD;              /* 15% */
    if (r < 14) return IT_MINE;               /* 25% */
    return IT_ROCKET;                         /* 30% */
}

/* which pad kind is under z/x: 0 none, PAD_SPEED, PAD_ITEM */
static u8 pad_under(u32 z, s16 x) {
    u16 lz;
    u8 i;
    lz = (u16)(z % lap_len);
    for (i = 0; i < T->n_pads; i++) {
        if (lz >= T->pad_z[i] && lz < (u16)(T->pad_z[i] + PAD_LEN) &&
            absv((s16)(x - T->pad_x[i])) < PAD_HW + 24) return T->pad_t[i];
    }
    return 0;
}

static void spawn(u8 kind, u32 z, s16 x, s16 sp, u8 owner) {
    u8 k;
    for (k = 0; k < N_OBJ; k++) {
        if (obj[k].kind == 0) {
            obj[k].kind = kind; obj[k].z = z; obj[k].x = x;
            obj[k].speed = sp; obj[k].t = 0; obj[k].owner = owner;
            return;
        }
    }
}

/* id 0 = you, 1-2 = CPU ships. Can it be hit right now? */
static u8 hittable(u8 id) {
    if (id == ME) {
        if (shield_t) return 0;
        if (roll_t > ROLL_T - ROLL_SAFE1 && roll_t <= ROLL_T - ROLL_SAFE0) return 0;
        return 1;
    }
    return (u8)(rival[id - 1].shield == 0);
}

static void ship_pos(u8 id, u32 *z, s16 *x) {
    if (id == ME) { *z = camz + PLAYER_Z; *x = px; }
    else { *z = rival[id - 1].z; *x = rival[id - 1].x; }
}

/* a rocket hit: a huge bump. Knocked hard away from where it came in,
   a third of the speed gone. */
static void rocket_hit(u8 id, s16 from_x) {
    s16 x, kv;
    u32 z;
    ship_pos(id, &z, &x);
    kv = HIT_VX;
    if (x < from_x) kv = (s16)(0 - HIT_VX);
    if (id == ME) { pvx = kv; speed = (s16)(speed - (s16)((u16)speed / 3U)); boost_t = 0; }
    else {
        rival[id - 1].vx = kv;
        rival[id - 1].speed = (s16)(rival[id - 1].speed - (s16)((u16)rival[id - 1].speed / 3U));
        rival[id - 1].boost = 0;
    }
}

static void mine_hit(u8 id) {
    if (id == ME) { speed = 0; boost_t = 0; pvx = 24; }
    else { rival[id - 1].speed = 0; rival[id - 1].boost = 0; rival[id - 1].vx = 24; }
}

static void objects_update(void) {
    u8 k, id;
    u32 z;
    s16 x;
    s32 dz;
    for (k = 0; k < N_OBJ; k++) {
        if (obj[k].kind == 0) continue;
        if (obj[k].t < 255) obj[k].t++;
        if (obj[k].kind == OB_ROCKET) {
            obj[k].z += (u32)((u16)obj[k].speed >> 9);
            if (obj[k].t > ROCKET_T) { obj[k].kind = 0; continue; }
        }
        for (id = 0; id < 3; id++) {
            if (obj[k].kind == OB_ROCKET && id == obj[k].owner) continue;
            if (obj[k].kind == OB_MINE && obj[k].t < MINE_ARM) continue;
            ship_pos(id, &z, &x);
            dz = (s32)(z - obj[k].z);
            if (obj[k].kind == OB_ROCKET) { if (dz < -20 || dz > 60) continue; }
            else if (dz < -40 || dz > 40) continue;
            if (absv((s16)(x - obj[k].x)) >= 56) continue;
            if (hittable(id)) {
                if (obj[k].kind == OB_ROCKET) rocket_hit(id, obj[k].x);
                else mine_hit(id);
            }
            obj[k].kind = 0;                  /* spent, even on a shield */
            break;
        }
    }
}

/* you: A uses the item, B rolls */
static void player_actions(u8 press) {
    u8 it;
    if (shield_t) shield_t--;
    if (roll_cd) roll_cd--;
    if (roll_t) roll_t--;
    if (warn_t) warn_t--;
    if ((press & J_B) && roll_cd == 0 && started) {
        roll_t = ROLL_T;
        roll_cd = ROLL_CD;
        speed = (s16)(speed - (s16)((u16)speed / 10U));
    }
    if ((press & J_A) && n_items && started) {
        it = items[--n_items];                /* newest first */
        if (it == IT_TURBO) boost_t = TURBO_T;
        else if (it == IT_SHIELD) shield_t = SHIELD_T;
        else if (it == IT_MINE) spawn(OB_MINE, camz + PLAYER_Z - 90, px, 0, ME);
        else if (it == IT_ROCKET)
            spawn(OB_ROCKET, camz + PLAYER_Z + 40, px, (s16)(speed + ROCKET_ADD), ME);
    }
}

/* ---- physics ---------------------------------------------------------- */
static s8 curve_at(u32 zz) {
    u32 z;
    u8 i;
    z = zz % lap_len;
    i = 0;
    while (z >= T->seg_len[i]) { z -= T->seg_len[i]; i++; }
    return T->seg_curve[i];
}

static void physics(u8 pad) {
    s8 cv;
    u8 k;
    if (!started) pad = (u8)(pad & (u8)~J_UP);   /* no jump starts */
    cv = curve_at(camz);
    if (pad & J_UP) speed = (s16)(speed + (thrust >> 1));   /* 60 fps: half per frame */
    else speed = (s16)(speed - (speed >> 8));   /* coast when off the throttle */
    if (pad & J_DOWN) speed = (s16)(speed - (speed >> 6));
    k = pad_under(camz + PLAYER_Z, px);
    if (k == PAD_SPEED && boost_t < BOOST_T) boost_t = BOOST_T;
    if (k == PAD_ITEM && !on_ipad && n_items < MAX_ITEMS) items[n_items++] = random_item();
    on_ipad = (u8)(k == PAD_ITEM);
    if (boost_t) {                            /* pad: extra push, higher cap */
        boost_t--;
        speed = (s16)(speed + (thrust >> 1));
        if (speed > (s16)(top_speed + BOOST)) speed = (s16)(top_speed + BOOST);
    } else if (speed > (s16)top_speed) {      /* ease back down after */
        speed = (s16)(speed - ((speed - (s16)top_speed) >> 5) - 1);
    }
    if (speed < 0) speed = 0;
    bank = 0;
    if (pad & J_LEFT)  { px = (s16)(px - grip); bank = -1; }
    if (pad & J_RIGHT) { px = (s16)(px + grip); bank = 1; }
    sky_x = (u16)(sky_x + (s16)sar32(Multiply32bit(cv, speed), 3));   /* parallax */
    px = (s16)(px - (s16)sar32(Multiply32bit(cv, speed), 12));   /* corners push out */
    px = (s16)(px + pvx);                     /* bump knock */
    pvx = decay(pvx);
    if (px > 200)  { px = 200;  speed = (s16)(speed - (speed >> 4)); }
    if (px < -200) { px = -200; speed = (s16)(speed - (speed >> 4)); }
    zfrac = (u16)(zfrac + (u16)speed);       /* 60 fps: speed/512 a frame, */
    camz += (u32)(zfrac >> 9);               /* fraction carried over      */
    zfrac = (u16)(zfrac & 511);
    if (started && !done) race_fr++;
    if (camz >= next_line) {                 /* crossed the line */
        next_line += lap_len;
        if (lap == 0) {                      /* off the grid: lap 1 starts */
            lap = 1;
            lap_start = race_fr;
        } else if (!done) {
            lap_fr = (u16)(race_fr - lap_start);
            lap_start = race_fr;
            split_t = 180;                   /* show LAP time for 3 s */
            if (best_lap == 0 || lap_fr < best_lap) best_lap = lap_fr;
            if (lap >= RACE_LAPS) done = 1;
            else lap++;
        }
    }
}

/* ---- CPU ships -------------------------------------------------------
 * Inside line (lean into the bend), lift for tight corners, steer for a
 * pad when one is coming up, and rubber-band: the further behind you
 * they are, the higher their top speed; well ahead, they ease off. */
static void rivals_update(void) {
    u8 i, k;
    s8 cv;
    s16 top, tx, acv, acc, px_pad;
    s32 gap, gap0;
    u8 pk, it, aim;
    for (i = 0; i < 2; i++) {
        k = rival[i].kind;
        cv = curve_at(rival[i].z);
        acv = absv(cv);
        top = (s16)(ship_top[k] - 400 - (s16)Multiply32bit(acv, 140));
        acc = (s16)((ship_thrust[k] >> 2) + 5);
        gap = (s32)((camz + PLAYER_Z) - rival[i].z);      /* + = behind you */
        gap0 = gap;
        aim = 0;
        if (gap > 0) {                                    /* behind you */
            if (gap > CATCH_GAP) gap = CATCH_GAP;
            top = (s16)(top + (s16)(gap << 1));           /* +2 per unit */
            if (gap > 200) acc = (s16)(acc << 1);
        } else if (gap < -1500) {
            top = (s16)(top - 300);
        }
        pk = pad_under(rival[i].z, rival[i].x);
        if (pk == PAD_SPEED && rival[i].boost < BOOST_T) rival[i].boost = BOOST_T;
        if (pk == PAD_ITEM && rival[i].item == IT_NONE) rival[i].item = random_item();
        if (rival[i].shield) rival[i].shield--;
        /* hostile: drop back behind you with a rocket, mine you from in
           front, turbo when behind, shield straight away */
        it = rival[i].item;
        if (it == IT_SHIELD) { rival[i].shield = SHIELD_T; rival[i].item = IT_NONE; }
        else if (it == IT_TURBO && gap0 > 100) { rival[i].boost = TURBO_T; rival[i].item = IT_NONE; }
        else if (it == IT_ROCKET) {
            if (gap0 < 150) {                                 /* drop back, 5 s max */
                if (rival[i].db < 255) rival[i].db++;
                if (rival[i].db < 250) top = (s16)(top - 2500);
            } else if (gap0 < 1500) {
                rival[i].db = 0;
                aim = 1;                                      /* line up */
                if (absv((s16)(rival[i].x - px)) < 56) {
                    rival[i].lock++;
                    if (warn_t < 2) warn_t = 2;               /* "!" on your HUD */
                    if (rival[i].lock >= LOCK_T) {
                        spawn(OB_ROCKET, rival[i].z + 40, rival[i].x,
                              (s16)(rival[i].speed + ROCKET_ADD), (u8)(i + 1));
                        rival[i].item = IT_NONE;
                        rival[i].lock = 0;
                    }
                } else if (rival[i].lock) rival[i].lock--;    /* wind down, not reset */
            }
        } else if (it == IT_MINE && gap0 < -150 && gap0 > -1200) {
            aim = 1;                                          /* get in your lane */
            if (absv((s16)(rival[i].x - px)) < 30) {
                spawn(OB_MINE, rival[i].z - 90, rival[i].x, 0, (u8)(i + 1));
                rival[i].item = IT_NONE;
            }
        }
        if (rival[i].boost) {
            rival[i].boost--;
            top = (s16)(top + BOOST);
            acc = (s16)(acc << 1);
        }
        if (rival[i].speed < top) {
            rival[i].speed = (s16)(rival[i].speed + acc);
            if (rival[i].speed > top) rival[i].speed = top;
        } else {
            rival[i].speed = (s16)(rival[i].speed - ((rival[i].speed - top) >> 5) - 1);
        }
        rival[i].f = (u16)(rival[i].f + (u16)rival[i].speed);
        rival[i].z += (u32)(rival[i].f >> 9);
        rival[i].f = (u16)(rival[i].f & 511);
        tx = (s16)Multiply32bit(cv, 20);                  /* inside of the bend */
        pk = pad_ahead(rival[i].z, &px_pad);              /* or a pad worth having */
        if (pk == PAD_SPEED || (pk == PAD_ITEM && rival[i].item == IT_NONE)) tx = px_pad;
        if (aim) tx = px;                                 /* or your lane */
        rival[i].x = (s16)(rival[i].x + (s16)sar32((s32)(tx - rival[i].x), 4));
        rival[i].x = (s16)(rival[i].x + rival[i].vx);
        rival[i].vx = decay(rival[i].vx);
        if (rival[i].x > 200) rival[i].x = 200;
        if (rival[i].x < -200) rival[i].x = -200;
    }
}

static void place_frame(u8 slot, u8 count, const FRAME *f, s16 x0, s16 y0, u8 pal) {
    u8 i, tx, ty;
    s16 x, y;
    i = 0;
    for (ty = 0; ty < f->ht; ty++) {
        for (tx = 0; tx < f->wt; tx++) {
            x = (s16)(x0 + (tx << 3));
            y = (s16)(y0 + (ty << 3));
            pend[slot + i].tile = (u16)(f->tile + i);
            pend[slot + i].pal = pal;
            pend[slot + i].on = (u8)(x > -8 && x < 160 && y > -8 && y < 152);
            pend[slot + i].x = (u8)x;
            pend[slot + i].y = (u8)y;
            i++;
        }
    }
    for (; i < count; i++) pend[slot + i].on = 0;
}

static void place_ships(void) {
    u8 i, k, lod, fr, dy, pl;
    s32 dz;
    s16 cx, yo;
    const FRAME *f;

    /* you: fixed at the bottom, banking with the steering */
    fr = FR_CENTRE;
    if (bank < 0) fr = FR_BANK_L;
    if (bank > 0) fr = FR_BANK_R;
    yo = 0;
    if (roll_t) {                             /* barrel roll: L, flat, R, flat + hop */
        k = (u8)((u8)(ROLL_T - roll_t) / 6U);
        if (k == 0) fr = FR_BANK_L;
        else if (k == 2) fr = FR_BANK_R;
        else fr = FR_CENTRE;
        k = (u8)(ROLL_T - roll_t);
        if (k > ROLL_T / 2) k = (u8)(ROLL_T - k);
        yo = (s16)(k >> 1);
    }
    pl = ship;
    if (shield_t && (shield_t & 4)) pl = 3;   /* shield: flicker white */
    place_frame(SPR_PLAYER, 6, &ship_frames[ship * 7 + fr], 80 - 12, (s16)(124 - yo), pl);

    /* CPU ships at their depth on the road */
    for (i = 0; i < 2; i++) {
        k = rival[i].kind;
        dz = (s32)(rival[i].z - camz);
        while (dz < 0) dz += (s32)lap_len;
        while (dz >= (s32)lap_len) dz -= (s32)lap_len;
        if (dz < (s32)z_of_dy[NFLOOR] || dz > (s32)z_of_dy[3]) {
            place_frame((u8)(SPR_RIVAL + i * 6), 6, &ship_frames[k * 7 + FR_LOD3], 0, -16, k);
            continue;
        }
        dy = (u8)(16384UL / (u32)dz);
        if (dy < 1) dy = 1;
        if (dy > NFLOOR) dy = NFLOOR;
        lod = 3;
        if (dy > 14) lod = 2;
        if (dy > 30) lod = 1;
        if (dy > 60) lod = 0;
        f = &ship_frames[k * 7 + FR_LOD0 + lod];
        cx = (s16)(80 + cen[dy] + (s16)sar32(Multiply32bit(rival[i].x, hw_of_dy[dy]), 8));
        pl = k;
        if (rival[i].shield & 4) pl = 3;
        place_frame((u8)(SPR_RIVAL + i * 6), 6, f,
                    (s16)(cx - (f->wpx >> 1)), (s16)(HZ + dy - (s16)f->hpx), pl);
    }
}

static void put_spr(u8 slot, u16 tile, s16 x, s16 y, u8 pal) {
    pend[slot].tile = tile;
    pend[slot].pal = pal;
    pend[slot].on = (u8)(x > -8 && x < 160 && y > -8 && y < 152);
    pend[slot].x = (u8)x;
    pend[slot].y = (u8)y;
}

/* start/finish gantry: chequered banner across the walls on two pylons,
   one camera-height tall, at the depth of the line ahead */
/* one speed pad, flat on the road at its depth: a row of chevron tiles
   (2-8 rows deep by distance). Returns the next free gantry slot. */
static u8 place_pad(u8 n, u8 i) {
    u16 lz, dz, dyf, hw, w;
    u8 dy, lv, k, nt;
    s16 cx, x0, x;
    u16 tb;
    tb = T_PAD;
    if (T->pad_t[i] == PAD_ITEM) tb = T_IPAD;
    lz = (u16)(camz % lap_len);
    if (T->pad_z[i] >= lz) dz = (u16)(T->pad_z[i] - lz);
    else dz = (u16)(T->pad_z[i] + (u16)lap_len - lz);
    if (dz <= z_of_dy[NFLOOR] || dz >= z_of_dy[6]) return n;
    dy = (u8)(16384U / dz);
    if (dy > NFLOOR) dy = NFLOOR;
    dyf = (u16)(16384U / (u16)(dz + PAD_LEN));
    lv = (u8)((dy - dyf) >> 1);               /* depth on screen -> tile */
    if (lv > 3) lv = 3;
    hw = hw_of_dy[dy];
    cx = (s16)(80 + cen[dy] + (s16)((u16)((u16)((u16)(T->pad_x[i] + 256) * hw) >> 8)) - (s16)hw);
    w = (u16)((u16)(PAD_HW * 2 * hw) >> 8);
    if (w < 4) w = 4;
    nt = (u8)((w + 7) >> 3);
    if (nt > 4) nt = 4;
    x0 = (s16)(cx - (s16)(w >> 1));
    for (k = 0; k < nt && n < N_GANTRY; k++) {
        x = (s16)(x0 + (k << 3));
        if (k == nt - 1) x = (s16)(x0 + (s16)w - 8);
        put_spr((u8)(SPR_GANTRY + n), (u16)(tb + lv),
                x, (s16)(HZ + dy - 2 - (lv << 1)), 3);
        n++;
    }
    return n;
}

/* mines and rockets: one sprite at their depth, two sizes */
static u8 place_objects(u8 n) {
    u8 k, dy;
    s32 dz;
    u16 hw;
    s16 cx, y;
    for (k = 0; k < N_OBJ && n < N_GANTRY; k++) {
        if (obj[k].kind == 0) continue;
        dz = (s32)(obj[k].z - camz);
        if (dz <= (s32)z_of_dy[NFLOOR] || dz >= (s32)z_of_dy[4]) continue;
        dy = (u8)(16384UL / (u32)dz);
        if (dy > NFLOOR) dy = NFLOOR;
        hw = hw_of_dy[dy];
        cx = (s16)(80 + cen[dy] + (s16)((u16)((u16)((u16)(obj[k].x + 256) * hw) >> 8)) - (s16)hw);
        y = (s16)(HZ + dy - 8);
        if (obj[k].kind == OB_ROCKET) {
            y = (s16)(y - (dy >> 3) - 2);       /* it flies */
            if (dy > 30) put_spr((u8)(SPR_GANTRY + n), T_ROCKET, (s16)(cx - 4), y, 3);
            else put_spr((u8)(SPR_GANTRY + n), (u16)(T_ROCKET + 1), (s16)(cx - 4), y, 3);
        } else {
            if (dy > 30) put_spr((u8)(SPR_GANTRY + n), T_MINE, (s16)(cx - 4), y, 3);
            else put_spr((u8)(SPR_GANTRY + n), (u16)(T_MINE + 1), (s16)(cx - 4), y, 3);
        }
        n++;
    }
    return n;
}

static void place_gantry(void) {
    u8 n, i, dy, nb, np, lv, pw, bh;
    u32 dz;
    s16 cx, half, x0, x1, top, by, y;

    n = place_objects(0);
    dz = lap_len - camz % lap_len;
    if (dz >= (u32)z_of_dy[GANTRY_MIN] || dz <= (u32)z_of_dy[GANTRY_MAX]) {
        dy = 0;
    } else {
        dy = (u8)(16384UL / dz);
    }
    if (dy >= GANTRY_MIN && dy <= GANTRY_MAX) {
        cx = (s16)(80 + cen[dy]);
        half = (s16)(hw_of_dy[dy] + (hw_of_dy[dy] >> 1));
        by = (s16)(HZ + dy - 1);
        top = (s16)(by - dy);
        x0 = (s16)(cx - half);
        x1 = (s16)(cx + half);                /* one past the right edge */
        lv = 3;                               /* banner depth + chequer size */
        if (dy < 36) lv = 2;
        if (dy < 26) lv = 1;
        if (dy < 16) lv = 0;
        bh = (u8)((lv + 1) << 1);
        pw = (u8)(1 + dy / 14);               /* pylon width 1..4 px */
        if (pw > 4) pw = 4;
        /* banner: last tile pulled back so it ends exactly at the wall */
        nb = (u8)(((x1 - x0) + 7) >> 3);
        if (nb > 11) nb = 11;
        for (i = 0; i < nb; i++) {
            y = (s16)(x0 + (i << 3));
            if (i == nb - 1) y = (s16)(x1 - 8);
            if (n < N_GANTRY) put_spr((u8)(SPR_GANTRY + n++), (u16)(T_CHEQ + lv), y, top, 3);
        }
        /* pylons from under the banner to the road, last tile pulled up */
        np = (u8)(((by + 1) - (top + bh) + 7) >> 3);
        if (np > 5) np = 5;
        for (i = 0; i < np; i++) {
            y = (s16)(top + bh + (i << 3));
            if (i == np - 1) y = (s16)(by + 1 - 8);
            if (n + 1 < N_GANTRY) {
                put_spr((u8)(SPR_GANTRY + n++), (u16)(T_PYLON_L + pw - 1), x0, y, 3);
                put_spr((u8)(SPR_GANTRY + n++), (u16)(T_PYLON_R + pw - 1), (s16)(x1 - 8), y, 3);
            }
        }
    }
    /* speed pads in the slots the gantry left */
    for (i = 0; i < T->n_pads; i++) n = place_pad(n, i);
    for (; n < N_GANTRY; n++) pend[SPR_GANTRY + n].on = 0;
}

static u8 slen(const char *t) {
    u8 n;
    n = 0;
    while (t[n]) n++;
    return n;
}

static u8 nxt;                        /* next free sprite slot */

/* sprite text that skips spaces, so a gap costs no sprite */
static void spr_text(s16 x, s16 y, const char *t) {
    u8 i;
    for (i = 0; t[i] && nxt < N_SPR; i++) {
        if (t[i] != ' ') put_spr(nxt++, (u16)(u8)t[i], (s16)(x + (i << 3)), y, 3);
    }
}

static void fmt_time(char *t, u16 fr) {
    u16 d;
    d = (u16)(fr / 6);                       /* tenths of a second */
    t[0] = (char)('0' + (d / 600) % 10);
    t[1] = ':';
    t[2] = (char)('0' + (d / 100) % 6);
    t[3] = (char)('0' + (d / 10) % 10);
    t[4] = '.';
    t[5] = (char)('0' + d % 10);
}


/* start lights, stacked top-centre: red one per second, then all green */
static void place_lights(void) {
    u8 k;
    u16 tl;
    u8 pl;
    if (cd_t >= CD_GO + 60) return;
    for (k = 0; k < 3 && nxt < N_SPR; k++) {
        if (started) { tl = (u16)(T_LIGHT + 1); pl = 2; }          /* green */
        else if (cd_t >= (u8)((u16)k * (u16)CD_LIGHT)) { tl = T_LIGHT; pl = 0; }  /* red */
        else { tl = (u16)(T_LIGHT + 2); pl = 0; }                  /* off */
        put_spr(nxt++, tl, 76, (s16)(6 + (k << 3) + (k << 1)), pl);
    }
}

/* HUD, packed from slot 40 (spaces cost nothing).
   Racing: L1/3 (4) + time (6) + L split (7) + speed (3) + items (3) +
   lock '!' (1) = 24. The 3 green lights only show in the first second,
   before any split, item or lock. At FINISH: FINISH (6) + time (6) +
   BEST time (10) = 22. */
static void place_hud(u16 idle) {
    char t[8];
    u16 v;
    u8 i, k, it;
    nxt = SPR_HUD0;
    if (!started) {                      /* on the grid: lights and the track name */
        place_lights();
        spr_text((s16)(80 - (slen(T->name) << 2)), 44, T->name);
        if (reverse) spr_text(52, 54, "REVERSE");
        while (nxt < N_SPR) pend[nxt++].on = 0;
        return;
    }
    place_lights();                      /* green for the first second */
    /* top-left: L1/3, or FINISH */
    if (done) spr_text(2, 2, "FINISH");
    else {
        t[0]='L'; t[1]=(char)('0' + lap); t[2]='/'; t[3]=(char)('0' + RACE_LAPS); t[4]=0;
        if (lap == 0) t[1] = '1';           /* run-up to the line */
        spr_text(2, 2, t);
    }
    /* top-right: race time */
    fmt_time(t, race_fr); t[6] = 0;
    spr_text(110, 2, t);
    /* under it: LAP <last lap> for 3 s after each line, BEST at the end */
    if (done) {
        spr_text(70, 11, "BEST");
        fmt_time(t, best_lap); t[6] = 0;
        spr_text(110, 11, t);
    } else if (split_t) {
        split_t--;
        spr_text(94, 11, "L");
        fmt_time(t, lap_fr); t[6] = 0;
        spr_text(110, 11, t);
    }
    if (done) { while (nxt < N_SPR) pend[nxt++].on = 0; return; }
    /* bottom-right: your stack as icons, next to fire on the left */
    for (k = 0; k < n_items && nxt < N_SPR; k++) {
        it = items[n_items - 1 - k];
        v = (u16)(T_PAD + 3);                 /* turbo: a speed-pad chevron */
        if (it == IT_SHIELD) v = T_SHIELD;
        if (it == IT_MINE) v = T_MINE;
        if (it == IT_ROCKET) v = T_ROCKET;
        put_spr(nxt++, v, (s16)(128 + (k << 3) + (k << 1)), 142, 3);
    }
    if (warn_t && (race_fr & 8)) spr_text(76, 40, "!");   /* CPU lock-on */
    /* bottom-left: speed (speed/8, so top speeds read 700-800) */
    v = (u16)speed >> 3;
    if (SHOW_IDLE) v = idle;
    for (i = 3; i > 0; i--) { t[i - 1] = (char)('0' + v % 10); v = (u16)(v / 10); }
    t[3] = 0;
    if (t[0] == '0') { t[0] = ' '; if (t[1] == '0') t[1] = ' '; }
    spr_text(2, 142, t);
    while (nxt < N_SPR) pend[nxt++].on = 0;
}

static void apply_sprites(void) {
    u8 i;
    for (i = 0; i < N_SPR; i++) {
        if (pend[i].on) SetSprite(i, pend[i].tile, 0, pend[i].x, pend[i].y, pend[i].pal);
        else UnsetSprite(i);
    }
}

/* ---- setup ------------------------------------------------------------ */
static void load_common(void) {
    u16 i;
    u16 *map;
    InstallTileSetAt(road_tiles, N_ROAD_TILES * 8, TILE_BASE);
    map = SCROLL_PLANE_1;
    for (i = 0; i < 1024; i++) map[i] = road_map[i];
    InstallTileSetAt(ship_tiles, N_SHIP_TILES * 8, SHIP_BASE);
    SetColors(SPRITE_PLANE, 0, ship_cols[0][0], ship_cols[0][1], ship_cols[0][2]);
    SetColors(SPRITE_PLANE, 1, ship_cols[1][0], ship_cols[1][1], ship_cols[1][2]);
    SetColors(SPRITE_PLANE, 2, ship_cols[2][0], ship_cols[2][1], ship_cols[2][2]);
    InstallTileSetAt(gantry_tiles, 30 * 8, T_CHEQ);
    SetColors(SPRITE_PLANE, 3, RGB(1,1,2), RGB(15,12,2), RGB(15,15,15));
    /* plane 1 text: palette 2 white, palette 3 yellow (font is colour 3),
       colour 1 = dim grey for empty stat bars */
    SetColors(SCR_1_PLANE, 2, RGB(4,4,7), RGB(4,4,7), RGB(15,15,15));
    SetColors(SCR_1_PLANE, 3, RGB(4,4,7), RGB(4,4,7), RGB(15,13,3));
}

/* reverse tracks (Konami code): the same track driven the other way.
   Segments run backwards with their bends flipped; pads are mirrored in
   both position and side. Built in RAM when the track loads. */
#define MAX_SEGS 16
#define MAX_PADS 8
static TRACK rev_t;
static u16 rev_len[MAX_SEGS];
static s8  rev_curve[MAX_SEGS];
static u8  rev_tun[MAX_SEGS];
static u16 rev_pz[MAX_PADS];
static s16 rev_px[MAX_PADS];
static u8  rev_pt[MAX_PADS];

static void build_reverse(const TRACK *f) {
    u8 i, n;
    n = f->n_segs;
    for (i = 0; i < n; i++) {
        rev_len[i] = f->seg_len[n - 1 - i];
        rev_curve[i] = (s8)(0 - f->seg_curve[n - 1 - i]);
        rev_tun[i] = f->seg_tunnel[n - 1 - i];
    }
    n = f->n_pads;
    for (i = 0; i < n; i++) {             /* reversed order keeps them sorted */
        rev_pz[i] = (u16)((u16)f->lap_len - f->pad_z[n - 1 - i] - PAD_LEN);
        rev_px[i] = (s16)(0 - f->pad_x[n - 1 - i]);
        rev_pt[i] = f->pad_t[n - 1 - i];
    }
    rev_t = *f;
    rev_t.seg_len = rev_len;
    rev_t.seg_curve = rev_curve;
    rev_t.seg_tunnel = rev_tun;
    rev_t.pad_z = rev_pz;
    rev_t.pad_x = rev_px;
    rev_t.pad_t = rev_pt;
}

/* swap in a track: road colours, horizon tiles + map, sky gradient */
static void load_track(u8 t) {
    u16 i;
    u16 *map;
    track = t;
    T = &tracks[t];
    rtrk = t;
    if (reverse) {
        build_reverse(T);
        T = &rev_t;
        rtrk = (u8)(t + N_TRACKS);
    }
    lap_len = T->lap_len;
    col_a = T->trk_a;
    col_b = T->trk_b;
    __asm(" di");
    grad = T->grad;                           /* the ISR reads this */
    __asm(" ei");
    SetColors(SCR_1_PLANE, 0, T->trk_a, T->wall, T->grnd);
    SetColors(SCR_1_PLANE, 1, T->lip, T->wall, T->grnd);
    InstallTileSetAt(T->sky_tiles, T->n_sky * 8, SKY_BASE);
    map = SCROLL_PLANE_2;
    for (i = 0; i < 1024; i++) map[i] = T->sky_map[i];
    SetColors(SCR_2_PLANE, 0, T->hz1, T->hz2, T->hz3);
    SetBackgroundColour(grad[0]);
}

/* back to the grid, 700 units behind the line */
static void reset_race(void) {
    camz = lap_len - GRID_BACK; px = 0; speed = 0; sky_x = 0; bank = 0;
    rival[0].z = camz + 120; rival[0].x = -90; rival[0].speed = 0;
    rival[1].z = camz + 260; rival[1].x = 80;  rival[1].speed = 0;
    rival[0].f = 0; rival[1].f = 0; zfrac = 0;
    rival[0].vx = 0; rival[1].vx = 0; rival[0].boost = 0; rival[1].boost = 0;
    pvx = 0; boost_t = 0;
    cd_t = 0;
    n_items = 0; on_ipad = 0; shield_t = 0; roll_t = 0; roll_cd = 0; warn_t = 0;
    rival[0].item = 0; rival[1].item = 0; rival[0].lock = 0; rival[1].lock = 0;
    rival[0].shield = 0; rival[1].shield = 0; rival[0].db = 0; rival[1].db = 0;
    { u8 k; for (k = 0; k < N_OBJ; k++) obj[k].kind = 0; }
    rival[0].kind = (u8)((ship + 1) % 3);
    rival[1].kind = (u8)((ship + 2) % 3);
    top_speed = ship_top[ship]; thrust = ship_thrust[ship]; grip = ship_grip[ship];
    lap = 0; done = 0; started = 0; next_line = lap_len; split_t = 0;
    race_fr = 0; lap_fr = 0; lap_start = 0; best_lap = 0;
}

/* ======================================================================
 * Menus: TITLE -> SHIP -> TRACK -> RACE -> RESULT -> (RETRY/TRACKS/RECORDS)
 * Text is on scroll plane 1 (the road plane) with the raster tables held
 * flat, so the track's horizon and sky gradient stay up behind the text.
 * ==================================================================== */
#define GAME_TITLE  "WIPEOUT POCKET"      /* working title */
#define ST_TITLE    0
#define ST_SHIP     1
#define ST_TRACK    2
#define ST_RACE     3
#define ST_RESULT   4
#define ST_RECORDS  5
#define ST_CONTROLS 6
#define PAL_TXT     2
#define PAL_HI      3
#define N_REC       5
#define NO_TIME     0xFFFF
#define COL_PANEL   RGB(1,1,3)

/* records live in RAM (DESIGN.md section 11) */
typedef struct { u16 frames; u16 lap; u8 ship; char init[3]; } RECORD;
static RECORD race_rec[N_TRACKS * 2][N_REC];   /* 0-2 forward, 3-5 reverse */
static RECORD lap_rec[N_TRACKS * 2];
static char  last_init[3];

static u8  state, cursor, redraw, place, timer, ini_pos, rec_slot, new_lap;
static void enter_attract(void);
static const u8 konami[10] = {J_UP, J_UP, J_DOWN, J_DOWN, J_LEFT, J_RIGHT,
                              J_LEFT, J_RIGHT, J_B, J_A};
static u8 kpos;
static u16 anim;
static char ini[3];

/* ---- text helpers ---------------------------------------------------- */

static void cls(void) {
    u16 i;
    u16 *map;
    map = SCROLL_PLANE_1;
    for (i = 0; i < 1024; i++) map[i] = (u16)(' ' | (PAL_TXT << 9));
}

static void txt(u8 x, u8 y, const char *t, u8 pal) {
    PrintString(SCR_1_PLANE, pal, x, y, t);
}

static void txtc(u8 y, const char *t, u8 pal) {
    txt((u8)((20 - slen(t)) >> 1), y, t, pal);
}

/* "1:02.3" into t (6 chars + NUL); NO_TIME prints "-:--.-" */
static void time_str(char *t, u16 fr) {
    if (fr == NO_TIME) {
        t[0] = '-'; t[1] = ':'; t[2] = '-'; t[3] = '-'; t[4] = '.'; t[5] = '-';
    } else {
        fmt_time(t, fr);
    }
    t[6] = 0;
}

/* unsigned decimal, returns chars written (no NUL) */
static u8 put_u(char *t, u16 v) {
    char d[5];
    u8 n, i;
    n = 0;
    do { d[n++] = (char)('0' + v % 10); v = (u16)(v / 10); } while (v);
    for (i = 0; i < n; i++) t[i] = d[n - 1 - i];
    return n;
}

static void bar(u8 x, u8 y, u8 n) {
    u8 i;
    for (i = 0; i < 8; i++) {
        if (i < n) PutTile(SCR_1_PLANE, PAL_TXT, (u8)(x + i), y, T_BAR);
        else PutTile(SCR_1_PLANE, PAL_TXT, (u8)(x + i), y, (u16)(T_BAR + 1));
    }
}

static void sprites_off(void) {
    u8 i;
    for (i = 0; i < N_SPR; i++) pend[i].on = 0;
}

/* raster tables flat: plane 1 shows the text map unscrolled */
static void menu_mode(void) {
    u8 b, y;
    for (b = 0; b < 2; b++)
        for (y = 0; y < LINES; y++) { tab_x[b][y] = 0; tab_y[b][y] = 0; tab_c[b][y] = 0; }
    below = COL_PANEL;
    cls();
    sprites_off();
}

static void go(u8 st) {
    state = st;
    cursor = 0;
    redraw = 1;
    timer = 0;
    if (st == ST_TITLE) enter_attract();
    else if (st != ST_RACE) menu_mode();
}

/* ---- records ---------------------------------------------------------- */
/* default records, arcade style: 1st is about 8% slower than a clean
   autopilot race (Hakone 25.7 s laps, Osaka 21.6, Sakurajima 19.4),
   then 4 s apart. Seconds x 60 = frames. */
static const u16 def_race1[N_TRACKS] = {85 * 60, 72 * 60, 65 * 60};
static const u16 def_lap[N_TRACKS]   = {1650, 23 * 60, 21 * 60};   /* 27.5 s, 23 s, 21 s */
static const char def_init[N_REC][3] = {
    {'S','N','K'}, {'U','4','2'}, {'K','I','T'}, {'T','A','N'}, {'T','E','N'}};
static const u8 def_ship[N_REC] = {2, 0, 0, 1, 2};

static void records_init(void) {
    u8 t, i, j, b;
    for (t = 0; t < N_TRACKS * 2; t++) {
        b = t;                                /* reverse shares the defaults */
        if (b >= N_TRACKS) b = (u8)(b - N_TRACKS);
        for (i = 0; i < N_REC; i++) {
            race_rec[t][i].frames = (u16)(def_race1[b] + i * 240);
            race_rec[t][i].lap = (u16)(def_lap[b] + i * 60);
            race_rec[t][i].ship = def_ship[i];
            for (j = 0; j < 3; j++) race_rec[t][i].init[j] = def_init[i][j];
        }
        lap_rec[t].frames = def_lap[b];
        lap_rec[t].lap = def_lap[b];
        lap_rec[t].ship = 2;
        for (j = 0; j < 3; j++) lap_rec[t].init[j] = def_init[0][j];
    }
    last_init[0] = 'A'; last_init[1] = 'A'; last_init[2] = 'A';
}

/* slot this race would take in the top 5, or N_REC if none */
static u8 race_slot(void) {
    u8 i;
    for (i = 0; i < N_REC; i++)
        if (race_fr < race_rec[rtrk][i].frames) return i;
    return N_REC;
}

static void store_records(void) {
    u8 i;
    if (rec_slot < N_REC) {
        for (i = N_REC - 1; i > rec_slot; i--) race_rec[rtrk][i] = race_rec[rtrk][i - 1];
        race_rec[rtrk][rec_slot].frames = race_fr;
        race_rec[rtrk][rec_slot].lap = best_lap;
        race_rec[rtrk][rec_slot].ship = ship;
        for (i = 0; i < 3; i++) race_rec[rtrk][rec_slot].init[i] = ini[i];
    }
    if (new_lap) {
        lap_rec[rtrk].frames = best_lap;
        lap_rec[rtrk].lap = best_lap;
        lap_rec[rtrk].ship = ship;
        for (i = 0; i < 3; i++) lap_rec[rtrk].init[i] = ini[i];
    }
    for (i = 0; i < 3; i++) last_init[i] = ini[i];
}

/* ---- QR hook ----------------------------------------------------------
 * Payload (DESIGN.md 11): WOP1-<track>-<ship>-<race fr>-<lap fr>-<ABC>-<chk>
 * STUB: A on the records screen builds the payload and calls qr_show(),
 * which does nothing yet. Swap in the real QR encoder here. */
void qr_show(const char *payload) {
    (void)payload;
}

static void qr_payload(char *t, u8 tr) {
    RECORD *r;
    u8 n, i;
    u16 sum;
    r = &race_rec[tr][0];
    t[0] = 'W'; t[1] = 'O'; t[2] = 'P'; t[3] = '1'; t[4] = '-';
    n = 5;
    t[n++] = (char)('0' + tr); t[n++] = '-';
    t[n++] = (char)('0' + r->ship); t[n++] = '-';
    n = (u8)(n + put_u(t + n, r->frames)); t[n++] = '-';
    n = (u8)(n + put_u(t + n, r->lap)); t[n++] = '-';
    t[n++] = r->init[0]; t[n++] = r->init[1]; t[n++] = r->init[2]; t[n++] = '-';
    sum = 0;
    for (i = 0; i < n; i++) sum = (u16)(sum + (u8)t[i]);
    sum = (u16)(sum % 36);
    if (sum < 10) t[n++] = (char)('0' + sum);
    else t[n++] = (char)('A' + sum - 10);
    t[n] = 0;
}

/* ---- screens ---------------------------------------------------------- */
/* ---- title: attract mode ---------------------------------------------
 * A live demo race behind the title: the autopilot drives, the CPU ships
 * race it, and every 2 laps it moves on to the next track. All title text
 * is sprites, because the road is on plane 1. */
#define SPR_TEXT0   18                /* title text packs from here up */
#define N_TITLE_OPT 3


static void enter_attract(void) {
    u16 i;
    u16 *map;
    map = SCROLL_PLANE_1;
    for (i = 0; i < 1024; i++) map[i] = road_map[i];
    sprites_off();
    ship = track;                     /* a different ship on each track */
    reset_race();
    started = 1;
    below = T->grnd;
    build_tables(0);
    build_tables(1);
}

/* the autopilot: hold the inside line, lift off for the tight bends */
static u8 autopilot(void) {
    s8 cv;
    s16 target, acv;
    u8 pad;
    cv = curve_at(camz);
    acv = cv;
    if (acv < 0) acv = (s16)(0 - acv);
    pad = 0;
    if (speed < (s16)(top_speed - (u16)Multiply32bit(acv, 150))) pad = J_UP;
    target = (s16)Multiply32bit(cv, 20);
    if (px < (s16)(target - 24)) pad = (u8)(pad | J_RIGHT);
    if (px > (s16)(target + 24)) pad = (u8)(pad | J_LEFT);
    return pad;
}

static void attract_frame(u8 idle_back) {
    u8 a;
    a = 0;
    if (n_items && (anim & 63) == 0) a = J_A;    /* demo: use the item about once a second */
    player_actions(a);
    physics(autopilot());
    rivals_update();
    bumps();
    objects_update();
    build_tables(idle_back);
    place_ships();
    /* ships use 0-17; text packs 18 up: 13 + 5 + 7 + 8 + 1 + 11 = 45 -> 63 */
    nxt = SPR_TEXT0;
    spr_text(24, 20, GAME_TITLE);
    spr_text(64, 64, "START");
    spr_text(64, 76, "RECORDS");
    spr_text(64, 88, "CONTROLS");
    put_spr(nxt++, '>', 52, (s16)(64 + cursor * 12), 3);
    if (rev_ok) spr_text(40, 142, "REVERSE ON");   /* 9: fits the budget */
    else spr_text(28, 142, "SO NOT KANSAI");
    while (nxt < N_SPR) pend[nxt++].on = 0;
    if (lap >= 3) {                   /* 2 laps shown: next track */
        load_track((u8)((track + 1) % N_TRACKS));
        enter_attract();
    }
}

static void draw_ship(void) {
    u8 i, x;
    char t[14];
    txtc(1, "SELECT SHIP", PAL_TXT);
    for (i = 0; i < 3; i++) {
        x = (u8)(2 + i * 6);
        if (i == ship) { txt(x, 3, "---", PAL_HI); txt(x, 7, "---", PAL_HI); }
        else { txt(x, 3, "   ", PAL_TXT); txt(x, 7, "   ", PAL_TXT); }
    }
    txt(0, 10, "                    ", PAL_TXT);
    t[0] = '<'; t[1] = ' ';
    for (i = 0; ship_name[ship][i]; i++) t[2 + i] = ship_name[ship][i];
    t[2 + i] = ' '; t[3 + i] = '>'; t[4 + i] = 0;
    txtc(10, t, PAL_HI);
    txt(2, 12, "SPEED", PAL_TXT);  bar(10, 12, ship_bar[ship][0]);
    txt(2, 13, "THRUST", PAL_TXT); bar(10, 13, ship_bar[ship][1]);
    txt(2, 14, "GRIP", PAL_TXT);   bar(10, 14, ship_bar[ship][2]);
    txtc(17, "A: GO   B: BACK", PAL_TXT);
}

static void ship_sprites(void) {
    u8 i, fr;
    for (i = 0; i < 3; i++) {
        fr = FR_CENTRE;
        if (i == ship) {                      /* the chosen one banks */
            if (anim & 64) fr = FR_BANK_L;
            else fr = FR_BANK_R;
        }
        place_frame((u8)(i * 6), 6, &ship_frames[i * 7 + fr],
                    (s16)(16 + i * 48), 34, i);
    }
}

static void draw_track(void) {
    char t[22];
    u8 i, n;
    txtc(1, "SELECT TRACK", PAL_TXT);
    txt(0, 9, "                    ", PAL_TXT);
    n = slen(T->name);
    if (n <= 16) {
        t[0] = '<'; t[1] = ' ';
        for (i = 0; i < n; i++) t[2 + i] = T->name[i];
        t[2 + n] = ' '; t[3 + n] = '>'; t[4 + n] = 0;
        txtc(9, t, PAL_HI);
    } else {
        txtc(9, T->name, PAL_HI);
    }
    t[0] = 'T'; t[1] = 'R'; t[2] = 'A'; t[3] = 'C'; t[4] = 'K'; t[5] = ' ';
    t[6] = (char)('1' + track); t[7] = '/'; t[8] = (char)('0' + N_TRACKS); t[9] = 0;
    txtc(11, t, PAL_TXT);
    txt(0, 15, "                    ", PAL_TXT);
    if (rev_ok) {
        if (reverse) txtc(15, "REVERSE  (UP/DN)", PAL_HI);
        else txtc(15, "FORWARD  (UP/DN)", PAL_TXT);
    }
    txt(0, 13, "                    ", PAL_TXT);
    t[0] = 'B'; t[1] = 'E'; t[2] = 'S'; t[3] = 'T'; t[4] = ' ';
    time_str(t + 5, race_rec[rtrk][0].frames);
    txtc(13, t, PAL_TXT);
    txtc(17, "A: RACE  B: BACK", PAL_TXT);
}

static void draw_result(void) {
    char t[22];
    u8 i;
    txtc(2, "RACE OVER", PAL_TXT);
    t[0] = (char)('0' + place);
    if (place == 1) { t[1] = 'S'; t[2] = 'T'; }
    else if (place == 2) { t[1] = 'N'; t[2] = 'D'; }
    else { t[1] = 'R'; t[2] = 'D'; }
    t[3] = ' ';
    for (i = 0; ship_name[ship][i]; i++) t[4 + i] = ship_name[ship][i];
    t[4 + i] = 0;
    txt(4, 5, t, PAL_HI);
    txt(4, 7, "TIME", PAL_TXT);
    time_str(t, race_fr); txt(10, 7, t, PAL_TXT);
    txt(4, 8, "BEST LAP", PAL_TXT);
    time_str(t, best_lap); txt(13, 8, t, PAL_TXT);
    if (ini_pos < 3) {                        /* entering initials */
        txtc(11, "NEW RECORD!", PAL_HI);
        txt(4, 13, "ENTER", PAL_TXT);
        for (i = 0; i < 3; i++) {
            t[0] = ini[i]; t[1] = 0;
            if (i == ini_pos) txt((u8)(11 + i * 2), 13, t, PAL_HI);
            else txt((u8)(11 + i * 2), 13, t, PAL_TXT);
        }
        txt(0, 16, "                    ", PAL_TXT);
        txtc(16, "UP/DN  A: NEXT", PAL_TXT);
    } else {
        txt(0, 11, "                    ", PAL_TXT);
        txt(0, 13, "                    ", PAL_TXT);
        if (rec_slot < N_REC || new_lap) txtc(11, "RECORD SAVED", PAL_HI);
        txt(0, 16, "                    ", PAL_TXT);
        txt(1, 16, "RETRY", PAL_TXT);
        txt(8, 16, "TRACKS", PAL_TXT);
        txt(15, 16, "RECS", PAL_TXT);
        if (cursor == 0) txt(1, 16, "RETRY", PAL_HI);
        if (cursor == 1) txt(8, 16, "TRACKS", PAL_HI);
        if (cursor == 2) txt(15, 16, "RECS", PAL_HI);
    }
}

static void draw_controls(void) {
    txtc(1, "CONTROLS", PAL_HI);
    txt(1, 4,  "UP      THRUST", PAL_TXT);
    txt(1, 5,  "DOWN    AIRBRAKE", PAL_TXT);
    txt(1, 6,  "L/R     STEER", PAL_TXT);
    txt(1, 7,  "OPTION  RETIRE", PAL_TXT);
    txt(1, 8,  "A       USE ITEM", PAL_TXT);
    txt(1, 9,  "B       BARREL ROLL", PAL_TXT);
    txt(1, 11, "WHITE PADS: ITEMS", PAL_HI);
    txt(0, 12, "HOLD 3, NEWEST FIRST", PAL_TXT);
    txt(1, 13, "TURBO SHIELD MINE", PAL_TXT);
    txt(1, 14, "ROCKET", PAL_TXT);
    txt(1, 15, "! = LOCKED ON: ROLL", PAL_TXT);
    txtc(17, "B: BACK", PAL_TXT);
}

static void draw_records(void) {
    char t[22];
    u8 i, j, n;
    RECORD *r;
    for (i = 0; i < 19; i++) txt(0, i, "                    ", PAL_TXT);
    txtc(1, T->name, PAL_HI);
    if (reverse) txtc(2, "REVERSE", PAL_HI);
    for (i = 0; i < N_REC; i++) {
        r = &race_rec[rtrk][i];
        t[0] = (char)('1' + i); t[1] = ' ';
        if (r->frames == NO_TIME) { t[2] = '-'; t[3] = '-'; t[4] = '-'; }
        else { t[2] = r->init[0]; t[3] = r->init[1]; t[4] = r->init[2]; }
        t[5] = ' ';
        time_str(t + 6, r->frames);
        t[12] = ' ';
        if (r->frames == NO_TIME) { t[13] = 0; }
        else { for (j = 0; j < 3; j++) t[13 + j] = ship_name[r->ship][j]; t[16] = 0; }
        if (i == 0) txt(2, (u8)(4 + (i << 1)), t, PAL_HI);    /* double-spaced */
        else txt(2, (u8)(4 + (i << 1)), t, PAL_TXT);
    }
    r = &lap_rec[rtrk];
    t[0] = 'B'; t[1] = 'E'; t[2] = 'S'; t[3] = 'T'; t[4] = ' '; t[5] = 'L';
    t[6] = 'A'; t[7] = 'P'; t[8] = ' ';
    n = 9;
    if (r->frames == NO_TIME) { t[n++] = '-'; t[n++] = '-'; t[n++] = '-'; }
    else { t[n++] = r->init[0]; t[n++] = r->init[1]; t[n++] = r->init[2]; }
    t[n++] = ' ';
    time_str(t + n, r->frames);
    txtc(14, t, PAL_TXT);
    txtc(17, "< >: TRACK  B: BACK", PAL_TXT);
}

/* ---- per-state input ------------------------------------------------- */
static void enter_race(void) {
    u16 i;
    u16 *map;
    rnd = (u16)(rnd + anim);                 /* different items each race */
    map = SCROLL_PLANE_1;
    for (i = 0; i < 1024; i++) map[i] = road_map[i];
    sprites_off();
    reset_race();
    below = T->grnd;
    build_tables(0);
    build_tables(1);
    state = ST_RACE;
}

static void finish_race(void) {
    u8 i;
    place = 1;
    for (i = 0; i < 2; i++) if (rival[i].z > camz + PLAYER_Z) place++;
    rec_slot = race_slot();
    new_lap = (u8)(best_lap < lap_rec[rtrk].frames);
    for (i = 0; i < 3; i++) ini[i] = last_init[i];
    if (rec_slot < N_REC || new_lap) ini_pos = 0;
    else ini_pos = 3;
    go(ST_RESULT);
}

static void menu_input(u8 press) {
    char t[32];
    switch (state) {
    case ST_TITLE:
        /* Konami code: Up Up Down Down Left Right Left Right B A */
        if (press) {
            if (press == konami[kpos]) kpos++;
            else if (press == konami[0]) kpos = 1;
            else kpos = 0;
            if (kpos == 10) {                 /* reverse tracks unlocked */
                kpos = 0;
                rev_ok = 1;
                break;                        /* the final A doesn't start */
            }
        }
        if (press & J_UP)   cursor = (u8)((cursor + N_TITLE_OPT - 1) % N_TITLE_OPT);
        if (press & J_DOWN) cursor = (u8)((cursor + 1) % N_TITLE_OPT);
        if (press & J_A) {
            if (cursor == 0) go(ST_SHIP);
            else if (cursor == 1) go(ST_RECORDS);
            else go(ST_CONTROLS);
        }
        break;
    case ST_SHIP:
        if (press & J_LEFT)  { ship = (u8)((ship + 2) % 3); redraw = 1; }
        if (press & J_RIGHT) { ship = (u8)((ship + 1) % 3); redraw = 1; }
        if (press & J_A) go(ST_TRACK);
        if (press & J_B) go(ST_TITLE);
        break;
    case ST_TRACK:
        if (press & J_LEFT)  { load_track((u8)((track + N_TRACKS - 1) % N_TRACKS)); redraw = 1; }
        if (press & J_RIGHT) { load_track((u8)((track + 1) % N_TRACKS)); redraw = 1; }
        if ((press & (J_UP | J_DOWN)) && rev_ok) {
            reverse = (u8)(reverse ^ 1);
            load_track(track);
            redraw = 1;
        }
        if (press & J_A) enter_race();
        if (press & J_B) go(ST_SHIP);
        break;
    case ST_RESULT:
        if (ini_pos < 3) {
            if (press & J_UP)   { ini[ini_pos]++; if (ini[ini_pos] > 'Z') ini[ini_pos] = 'A'; redraw = 1; }
            if (press & J_DOWN) { ini[ini_pos]--; if (ini[ini_pos] < 'A') ini[ini_pos] = 'Z'; redraw = 1; }
            if ((press & J_B) && ini_pos > 0) { ini_pos--; redraw = 1; }
            if (press & J_A) {
                ini_pos++;
                if (ini_pos == 3) store_records();
                redraw = 1;
            }
        } else {
            if (press & J_LEFT)  { cursor = (u8)((cursor + 2) % 3); redraw = 1; }
            if (press & J_RIGHT) { cursor = (u8)((cursor + 1) % 3); redraw = 1; }
            if (press & J_A) {
                if (cursor == 0) enter_race();
                else if (cursor == 1) go(ST_TRACK);
                else go(ST_RECORDS);
            }
        }
        break;
    case ST_CONTROLS:
        if (press & (J_A | J_B)) go(ST_TITLE);
        break;
    case ST_RECORDS:
        if ((press & (J_UP | J_DOWN)) && rev_ok) {
            reverse = (u8)(reverse ^ 1);
            load_track(track);
            redraw = 1;
        }
        if (press & J_LEFT)  { load_track((u8)((track + N_TRACKS - 1) % N_TRACKS)); redraw = 1; }
        if (press & J_RIGHT) { load_track((u8)((track + 1) % N_TRACKS)); redraw = 1; }
        if ((press & J_A) && race_rec[rtrk][0].frames != NO_TIME) {
            qr_payload(t, rtrk);
            qr_show(t);                   /* stub: shows nothing yet */
        }
        if (press & J_B) go(ST_TITLE);
        break;
    }
}

static void menu_draw(void) {
    if (!redraw) return;
    redraw = 0;
    switch (state) {
    case ST_SHIP:    draw_ship();    break;
    case ST_TRACK:   draw_track();   break;
    case ST_RESULT:  draw_result();  break;
    case ST_RECORDS: draw_records(); break;
    case ST_CONTROLS: draw_controls(); break;
    }
}

void main(void) {
    u8 pad, prev, press, vb, back;
    u16 idle;

    InitNGPC();
    SysSetSystemFont();
    ClearScreen(SCR_1_PLANE);
    ClearScreen(SCR_2_PLANE);
    load_common();
    grad = tracks[0].grad;
    below = COL_PANEL;
    load_track(0);
    ship = 0;
    reset_race();
    records_init();
    front = 0; ras_adj = 1; raster_on = 1;
    go(ST_TITLE);
    isr_x = tab_x[0];
    isr_y = tab_y[0];
    isr_c = tab_c[0];
    raster_start();

    prev = 0; idle = 0; anim = 0;
    WaitVsync();
    while (1) {
        /* 60 fps: the spare-time loop at the bottom ends exactly as the
           next V-blank starts, so there's no second wait here (that made
           it 30 fps). If a frame overruns, the loop just waits one more. */
        /* V-blank: show the buffer built last frame, prime line 0 */
        front = (u8)(front ^ 1);
        isr_x = tab_x[front];
        isr_y = tab_y[front];
        isr_c = tab_c[front];
        R_SCR1_X = tab_x[front][0];
        R_SCR1_Y = tab_y[front][0];
        R_TRK_COL = tab_c[front][0];
        BG_PAL = grad[0];
        R_SCR2_X = (u8)(sky_x >> 8);
        apply_sprites();

        pad = JOYPAD;
        press = (u8)(pad & (u8)~prev);
        prev = pad;
        anim++;

        if (state == ST_RACE) {
            /* Option: retire to track select */
            if (press & J_OPTION) go(ST_TRACK);
            else {
                if (cd_t < CD_GO + 60) cd_t++;       /* lights, then 1 s of green */
                if (cd_t >= CD_GO) started = 1;
                player_actions(press);
                physics(pad);
                if (started) { rivals_update(); bumps(); objects_update(); }
                back = (u8)(front ^ 1);
                build_tables(back);
                place_ships();            /* uses this frame's road centres */
                place_gantry();
                place_hud(idle);
                if (done) {               /* 2 s past the line, then results */
                    timer++;
                    if (timer > 120) finish_race();
                }
            }
        } else if (state == ST_TITLE) {
            attract_frame((u8)(front ^ 1));
            menu_input(press);
        } else {
            sky_x = (u16)(sky_x + 24);   /* slow drift behind the menus */
            menu_input(press);
            menu_draw();
            if (state == ST_SHIP) ship_sprites();
        }

        /* spare time until the next V-blank */
        vb = VBCounter;
        idle = 0;
        while (VBCounter == vb) idle++;
    }
}
