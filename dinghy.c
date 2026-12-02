/* SPDX-License-Identifier: GPL-3.0-only */

/* ALTR: an ambient pad for the M-VAVE FM-1. Built on Dinghy.
 *
 * keys      KEY mode: play the root note, the pad moves to that key over ~3.5 s.
 *           CHORD mode: play a chord, let go, it holds. ALGO picks PLAYED / MAJ / MIN / SUS2 / ADD9.
 * SELECT    picks the section (TONE, MOTION, REVERB, DELAY)
 * KNOB 1-4  edit the parameters of that section, left to right
 * PRESETS   KEY / CHORD
 * ALGO      chord option (CHORD mode)
 * FX        cycles the reverb / delay type (in the REVERB / DELAY section)
 * PLAY      starts / stops the pad
 * MASTER    volume (platform.c)
 * OCT- OCT+ the octave of the keys
 *
 * Integers only, no float, no 64-bit division (see docs/RULES.md). */

#include "platform.c"

#define ALTR_DEBUG 1 /* 1: show the audio load and the raw battery reading in the top bar */
#define REV_IN 2     /* reverb send: higher = quieter reverb */
#define BATT_LO 600  /* raw battery reading for empty / full: calibrate with ALTR_DEBUG */
#define BATT_HI 800

#define NV 8u
#define BLK 256u
#define GATE 2400
#define ST_ATK 1019 /* GATE << 16 per (3.5 s * 44100): a 3.5 s fade in */
#define ST_RK 1019  /* KEY mode release: 3.5 s */
#define ST_RC 713   /* CHORD mode release / stop: 5 s */

/* ---- the sound (runs in the audio ISR: keep it short, no flash, no screen) */

static struct {
    volatile uint32_t inc;   /* phase step of the note */
    volatile int32_t gate;   /* GATE or 0 */
    volatile int32_t rstep;  /* fade-out step per frame */
    int32_t amp;             /* the level now, Q16 */
    uint32_t p0, p1, p2, p3, p4, age;
    uint8_t note;
} voice[NV];

static volatile int32_t g_fc, g_gl, g_gh, g_air, g_sweep, g_drift, g_lfoinc, g_breath, g_binc;
static volatile int32_t g_dmix, g_fb, g_dtl, g_dtr, g_diL, g_diR, g_ds, g_dx, g_dlpk;
static volatile int32_t g_rmix, g_rg, g_rdamp;
static volatile uint32_t audio_us;

#define DN 49152u /* delay length per side, samples (1.1 s) */
static int16_t dbl[DN] __attribute__((section(".pool")));
static int16_t dbr[DN] __attribute__((section(".pool")));
static int32_t rvl[4][2048] __attribute__((section(".pool")));
static int32_t ap1[256], ap2[256];
static const uint32_t RLEN[4] = {1117u, 1361u, 1619u, 1873u};

static int32_t sine(uint32_t ph) /* a full cycle over 2^32 -> -32767..32767 */
{
    int32_t x = (int32_t)ph >> 16, ax = x < 0 ? -x : x, y, ay;
    y = (x * (32768 - ax)) >> 13;
    ay = y < 0 ? -y : y;
    y += ((((y * ay) >> 15) - y) * 7373) >> 15;
    return y > 32767 ? 32767 : y < -32767 ? -32767 : y;
}

static int32_t tri(uint32_t ph)
{
    int32_t x = (int32_t)ph >> 16;
    if (x < 0) x = -x;
    return x * 2 - 32767;
}

static int32_t cl(int32_t x, int32_t m) { return x > m ? m : x < -m ? -m : x; }

static void app_audio(int32_t *out, uint32_t n)
{
    static int32_t padb[BLK], airb[BLK], wlp, tlp, bgp = 32767, dlL, dlR, rd[4];
    static uint32_t lph, lph2, bph, dw, rw, a1w, a2w;
    uint32_t v, i, t0 = fm1_ticks(), dtl, dtr, us;
    int32_t l2, bl, dda, fc, w, wa, bgt, gs, gl, gh, ga, fbk, dmix, rmix, rg, rdp, dk, diL, diR, ds, dx;

    if (n > BLK) n = BLK;
    for (i = 0; i < n; i++) padb[i] = airb[i] = 0;
    lph += 12661u * n; /* the drift LFO: 0.13 Hz */
    lph2 += (uint32_t)g_lfoinc * n; /* the filter LFO: SPEED */
    bph += (uint32_t)g_binc * n;    /* the breath: one cycle in 4 beats */
    dda = (sine(lph) * g_drift) >> 15;
    l2 = sine(lph2);
    bl = sine(bph);

    for (v = 0; v < NV; v++) {
        int32_t amp = voice[v].amp, g = voice[v].gate, tg = g << 16, rs = voice[v].rstep;
        uint32_t inc, i1, i2, i3, i4, p0, p1, p2, p3, p4;
        if (!amp && !g) continue;
        inc = voice[v].inc;
        {
            int32_t dd = ((int32_t)(inc >> 12) * dda) >> 4, sd = (int32_t)(inc >> 9);
            i1 = inc + (uint32_t)(sd + dd);
            i2 = inc - (uint32_t)(sd + dd);
        }
        i3 = inc << 1;
        i4 = inc << 2;
        p0 = voice[v].p0; p1 = voice[v].p1; p2 = voice[v].p2; p3 = voice[v].p3; p4 = voice[v].p4;
        for (i = 0; i < n; i++) {
            int32_t mix, a;
            if (amp < tg) { amp += ST_ATK; if (amp > tg) amp = tg; }
            else if (amp > tg) { amp -= rs; if (amp < tg) amp = tg; }
            mix = (sine(p0) * 8 + (tri(p1) + tri(p2)) * 4) >> 4;
            a = (tri(p3) * 10 + tri(p4) * 6) >> 4;
            padb[i] += (mix * (amp >> 12) / 4) * 3 >> 18;
            airb[i] += (a * (amp >> 12) / 4) * 3 >> 18;
            p0 += inc; p1 += i1; p2 += i2; p3 += i3; p4 += i4;
        }
        voice[v].p0 = p0; voice[v].p1 = p1; voice[v].p2 = p2; voice[v].p3 = p3; voice[v].p4 = p4;
        voice[v].amp = amp;
    }

    gl = g_gl; gh = g_gh; ga = g_air; fbk = g_fb; dmix = g_dmix; rmix = g_rmix; rg = g_rg; rdp = g_rdamp;
    dk = g_dlpk; dtl = (uint32_t)g_dtl; dtr = (uint32_t)g_dtr; diL = g_diL; diR = g_diR; ds = g_ds; dx = g_dx;
    if (dtl >= DN) dtl = DN - 1u;
    if (dtr >= DN) dtr = DN - 1u;
    fc = g_fc + (((g_fc >> 1) * ((l2 * g_sweep) >> 15)) >> 15);
    if (fc < 200) fc = 200;
    if (fc > 9000) fc = 9000;
    w = fc * 4668 / 1000;
    wa = (w * 32768) / (32768 + w);
    bgt = 32767 - ((g_breath * (32767 + bl)) >> 16);
    gs = (bgt - bgp) / (int32_t)n;

    for (i = 0; i < n; i++) {
        int32_t y, yl, yr, wl, wr, oL, oR, rin, d, vv, a, s0, s1, s2, s3, m0, m1, m2, m3, inj, wetL, wetR;
        uint32_t rl, rr, j;
        wlp += ((padb[i] - wlp) * wa) >> 15;    /* warmth */
        tlp += ((wlp - tlp) * 3352) >> 15;      /* split at 800 Hz for the tone tilt */
        y = (tlp * gl + (wlp - tlp) * gh) >> 12;
        y += (airb[i] * ga) >> 12;              /* air skips the warmth */
        bgp += gs;
        y = (y * bgp) >> 15;                    /* breath */

        rl = dw >= dtl ? dw - dtl : dw + DN - dtl;
        rr = dw >= dtr ? dw - dtr : dw + DN - dtr;
        yl = dbl[rl];
        yr = dbr[rr];
        dlL += ((yl - dlL) * dk) >> 15;
        dlR += ((yr - dlR) * dk) >> 15;
        wl = diL * y + (((dlL * ds + dlR * dx) * fbk) >> 12);
        wr = diR * y + (((dlR * ds + dlL * dx) * fbk) >> 12);
        dbl[dw] = (int16_t)cl(wl, 32000);
        dbr[dw] = (int16_t)cl(wr, 32000);
        if (++dw >= DN) dw = 0;
        oL = y + ((dlL * dmix) >> 12);
        oR = y + ((dlR * dmix) >> 12);

        rin = (oL + oR) >> 1;
        d = ap1[(a1w + 256u - 142u) & 255u];
        vv = rin - ((d * 2458) >> 12);
        ap1[a1w & 255u] = cl(vv, 131071);
        rin = d + ((vv * 2458) >> 12);
        a1w++;
        d = ap2[(a2w + 256u - 107u) & 255u];
        vv = rin - ((d * 2458) >> 12);
        ap2[a2w & 255u] = cl(vv, 131071);
        rin = d + ((vv * 2458) >> 12);
        a2w++;
        inj = rin >> REV_IN;
        for (j = 0; j < 4u; j++) {
            a = rvl[j][(rw + 2048u - RLEN[j]) & 2047u];
            rd[j] += ((a - rd[j]) * rdp) >> 12;
        }
        s0 = rd[0] + rd[1]; s1 = rd[0] - rd[1]; s2 = rd[2] + rd[3]; s3 = rd[2] - rd[3];
        m0 = (s0 + s2) >> 1; m1 = (s1 + s3) >> 1; m2 = (s0 - s2) >> 1; m3 = (s1 - s3) >> 1;
        rvl[0][rw & 2047u] = cl(((m0 * rg) >> 12) + inj, 131071);
        rvl[1][rw & 2047u] = cl(((m1 * rg) >> 12) + inj, 131071);
        rvl[2][rw & 2047u] = cl(((m2 * rg) >> 12) + inj, 131071);
        rvl[3][rw & 2047u] = cl(((m3 * rg) >> 12) + inj, 131071);
        rw++;
        wetL = (rd[0] - rd[1] + rd[2] - rd[3]) >> 1;
        wetR = (rd[0] + rd[1] - rd[2] - rd[3]) >> 1;
        out[2u * i] += oL + ((wetL * rmix) >> 12);
        out[2u * i + 1u] += oR + ((wetR * rmix) >> 12);
    }
    bgp = bgt;
    us = (fm1_ticks() - t0) / FM1_TICKS_PER_US;
    if (us > audio_us) audio_us = us;
}

/* ---- the state: what the keys and knobs set (main loop) */

static struct {
    int8_t oct;
    uint8_t mode, quality, rv, dm, ver, pad_;
    int16_t tone, air, rate, move, breath, rev, dly, fb, bpm;
} set;
#define SETVER 1

typedef struct { int16_t *v; int16_t lo, hi, st; } Prm;
static const Prm PRM[4][4] = {
    {{&set.tone, -100, 100, 4}, {&set.air, 0, 100, 2}},
    {{&set.rate, 20, 500, 10}, {&set.move, 0, 100, 2}, {&set.breath, 0, 100, 2}},
    {{&set.rev, 0, 100, 2}},
    {{&set.dly, 0, 100, 2}, {&set.fb, 0, 90, 2}, {&set.bpm, 60, 140, 1}}};
static const uint8_t NP[4] = {2, 3, 1, 3};
static const char *const SECN[4] = {"TONE", "MOTION", "REVERB", "DELAY"};
static const char *const RVN[3] = {"HALL", "PLATE", "CLOUD"};
static const char *const DMN[3] = {"PING", "DOT", "TAPE"};
static const char *const QN[5] = {"PLAYED", "MAJ", "MIN", "SUS2", "ADD9"};

static void defaults(void)
{
    set.oct = 0; set.mode = 1; set.quality = 0; set.rv = 0; set.dm = 0; set.ver = SETVER; set.pad_ = 0;
    set.tone = -15; set.air = 25; set.rate = 80; set.move = 40; set.breath = 25;
    set.rev = 40; set.dly = 30; set.fb = 45; set.bpm = 72;
}

static void apply_params(void)
{
    int32_t t = set.tone, b = 2646000 / (set.bpm > 0 ? set.bpm : 72), tl, tr;
    g_fc = t < 0 ? 1500 + 10 * t : 1500 + 30 * t;
    g_gl = 4096 - t * 20;
    g_gh = 4096 + t * 20;
    g_air = set.air * 24;
    g_sweep = set.move * 147;
    g_drift = set.move * 256 / 100;
    g_lfoinc = set.rate * 97;
    g_breath = set.breath * 164;
    g_binc = set.bpm * 406;
    g_dmix = set.dly * 37;
    g_fb = set.fb * 41;
    switch (set.dm) {
    case 0: g_diL = 1; g_diR = 0; g_ds = 0; g_dx = 1; g_dlpk = 15100; tl = tr = b * 3 / 4; break;
    case 1: g_diL = 1; g_diR = 1; g_ds = 1; g_dx = 0; g_dlpk = 13631; tl = b * 3 / 4; tr = b; break;
    default: g_diL = 1; g_diR = 1; g_ds = 1; g_dx = 0; g_dlpk = 7819; tl = tr = b; break;
    }
    g_dtl = tl > (int32_t)DN - 1 ? (int32_t)DN - 1 : tl;
    g_dtr = tr > (int32_t)DN - 1 ? (int32_t)DN - 1 : tr;
    g_rmix = set.rev * 61;
    switch (set.rv) {
    case 0: g_rg = 3939; g_rdamp = 1229; break;
    case 1: g_rg = 3787; g_rdamp = 2458; break;
    default: g_rg = 3991; g_rdamp = 900; break;
    }
}

/* ---- notes */

static const uint32_t INC_C9[12] = {
    815363807u, 863847862u, 915214929u, 969636441u, 1027294024u, 1088380105u,
    1153098554u, 1221665363u, 1294309365u, 1371273005u, 1452813141u, 1539201906u};
static const int8_t IVK[6] = {-12, 0, 7, 12, 14, 19}; /* KEY: root, fifth, octave, ninth (no third) */
static const int8_t IV[5][6] = {{0}, {-12, 0, 7, 12, 16, 19}, {-12, 0, 7, 12, 15, 19},
                                {-12, 0, 7, 12, 14, 19}, {-12, 0, 7, 12, 14, 16}};

static uint32_t ages, paused, nchord;
static int32_t root = -1;
static uint8_t chord[NV];

static void add_note(uint32_t n)
{
    uint32_t i, j;
    if (nchord >= NV) return;
    for (i = 0; i < nchord; i++) if (chord[i] == n) return;
    for (i = 0; i < nchord && chord[i] < n; i++) {}
    for (j = nchord; j > i; j--) chord[j] = chord[j - 1u];
    chord[i] = (uint8_t)n;
    nchord++;
}

static uint32_t build_target(uint8_t *tg)
{
    uint32_t n = 0, i;
    int32_t r;
    if (paused) return 0;
    if (set.mode == 0) {
        if (root < 0) return 0;
        for (i = 0; i < 6u; i++) tg[n++] = (uint8_t)(48 + root + IVK[i]);
    } else {
        if (!nchord) return 0;
        if (set.quality == 0) {
            for (i = 0; i < nchord; i++) tg[n++] = chord[i];
        } else {
            r = chord[0] % 12u;
            for (i = 0; i < 6u; i++) tg[n++] = (uint8_t)(48 + r + IV[set.quality][i]);
        }
    }
    return n;
}

static void sync_voices(const uint8_t *tg, uint32_t nt)
{
    uint32_t v, t, pick, best;
    int32_t rs = set.mode == 0 ? ST_RK : ST_RC;
    for (v = 0; v < NV; v++)
        if (voice[v].gate) {
            for (t = 0; t < nt && tg[t] != voice[v].note; t++) {}
            if (t == nt) { voice[v].rstep = rs; voice[v].gate = 0; }
        }
    for (t = 0; t < nt; t++) {
        for (v = 0; v < NV && !(voice[v].gate && voice[v].note == tg[t]); v++) {}
        if (v < NV) continue;
        pick = 0; best = 0xFFFFFFFFu;
        for (v = 0; v < NV; v++) {
            uint32_t sc = voice[v].gate ? 0x80000000u + voice[v].age : (uint32_t)voice[v].amp + 1u;
            if (sc < best) { best = sc; pick = v; }
        }
        voice[pick].note = tg[t];
        voice[pick].age = ++ages;
        voice[pick].inc = INC_C9[tg[t] % 12u] >> (10u - tg[t] / 12u);
        voice[pick].rstep = rs;
        voice[pick].gate = GATE;
    }
}

/* ---- the screen */

static const uint8_t K_BG[3] = {244, 239, 227}, K_INK[3] = {43, 42, 39}, K_TEAL[3] = {31, 156, 147},
                     K_ORG[3] = {240, 100, 42}, K_GR[3] = {221, 213, 192}, K_WH[3] = {255, 253, 247};
#define CC(a) RGB((a)[0], (a)[1], (a)[2])
static uint32_t mixc(const uint8_t *a, const uint8_t *b, int32_t t) /* t 0..256: a -> b */
{
    return RGB((a[0] * (256 - t) + b[0] * t) >> 8, (a[1] * (256 - t) + b[1] * t) >> 8,
               (a[2] * (256 - t) + b[2] * t) >> 8);
}

#define KEY0 53u /* key 0 = F3 */
static int black(uint32_t note) { return (0x54Au >> (note % 12u)) & 1u; }
static const char *const NAME[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};

static char *num(char *p, int32_t v)
{
    char t[8];
    int n = 0;
    if (v < 0) { *p++ = '-'; v = -v; }
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *p++ = t[--n];
    return p;
}

static void pval(char *s, uint32_t sc, uint32_t k) /* the value of knob k of section sc, as text */
{
    int32_t v = *PRM[sc][k].v;
    char *p = s;
    if (sc == 0 && k == 0) { if (v > 0) *p++ = '+'; p = num(p, v); }
    else if (sc == 1 && k == 0) { *p++ = '.'; p = num(p, (v / 10) / 10); p = num(p, (v / 10) % 10); }
    else if (sc == 3 && k == 2) p = num(p, v);
    else { p = num(p, v); *p++ = '%'; }
    *p = 0;
}

static void cv_disc(int32_t cx, int32_t cy, int32_t r, uint32_t col)
{
    int32_t dy, dx, q;
    for (dy = -r; dy <= r; dy++) {
        q = r * r - dy * dy;
        for (dx = 0; (dx + 1) * (dx + 1) <= q; dx++) {}
        cv_rect(cx - dx, cy + dy, 2 * dx + 1, 1, col);
    }
}

static void ui_top(int32_t pct, uint32_t load, int32_t raw)
{
    char s[24], *p = s;
    const char *m = set.mode ? "CHORD" : "KEY";
    cv_begin(240, 24, CC(K_INK));
    cv_rect(6, 6, 22, 12, CC(K_BG));
    cv_rect(8, 8, 18, 8, CC(K_INK));
    cv_rect(28, 9, 3, 6, CC(K_BG));
    cv_rect(9, 9, (16 * pct) / 100, 6, CC(K_TEAL));
    cv_text(40, 4, &FONT_S, "ALTR", CC(K_BG));
    cv_text(236 - (int32_t)text_w(&FONT_S, m), 4, &FONT_S, m, CC(K_ORG));
#if ALTR_DEBUG
    *p++ = 'L'; p = num(p, (int32_t)load); *p++ = ' '; *p++ = 'B'; p = num(p, raw); *p = 0;
    cv_text(100, 4, &FONT_S, s, CC(K_GR));
#else
    (void)load; (void)raw; (void)p; (void)s;
#endif
    cv_blit(0, 0);
}

static void ui_name(uint32_t nt)
{
    char s[48], *p = s;
    const char *st, *q = QN[set.quality];
    uint32_t i, last = 99;
    int32_t w;
    cv_begin(240, 56, CC(K_BG));
    if (set.mode == 0) {
        if (root < 0) { *p++ = '-'; } else { const char *n = NAME[root]; while (*n) *p++ = *n++; *p++ = ' '; *p++ = 'K'; *p++ = 'E'; *p++ = 'Y'; }
    } else if (!nchord) {
        *p++ = '-';
    } else if (set.quality == 0) {
        for (i = 0; i < nchord; i++) {
            uint32_t pc = chord[i] % 12u;
            const char *n = NAME[pc];
            if (pc == last) continue;
            last = pc;
            if (p != s) *p++ = ' ';
            while (*n) *p++ = *n++;
        }
    } else {
        const char *n = NAME[chord[0] % 12u];
        while (*n) *p++ = *n++;
        *p++ = ' ';
        while (*q) *p++ = *q++;
    }
    *p = 0;
    w = (int32_t)text_w(&FONT_L, s);
    if (w <= 236) cv_text((240 - w) / 2, 2, &FONT_L, s, CC(K_TEAL));
    else cv_text((240 - (int32_t)text_w(&FONT_S, s)) / 2, 10, &FONT_S, s, CC(K_TEAL));
    p = s;
    st = nt ? "HOLDING" : paused ? "STOPPED" : set.mode ? "PLAY A CHORD" : "PLAY A ROOT";
    while (*st) *p++ = *st++;
    if (set.mode) { q = QN[set.quality]; *p++ = ' '; *p++ = '/'; *p++ = ' '; while (*q) *p++ = *q++; }
    *p = 0;
    cv_text((240 - (int32_t)text_w(&FONT_S, s)) / 2, 38, &FONT_S, s, CC(K_ORG));
    cv_blit(0, 26);
}

static void ui_keys(uint32_t pcm)
{
    uint32_t k, w = 0;
    cv_begin(240, 22, CC(K_BG));
    for (k = 0; k < 27u; k++)
        if (!black(KEY0 + k)) {
            cv_rect(8 + (int32_t)w * 14, 0, 13, 22, pcm >> ((KEY0 + k) % 12u) & 1u ? CC(K_TEAL) : CC(K_WH));
            w++;
        }
    for (k = 0, w = 0; k < 27u; k++)
        if (black(KEY0 + k))
            cv_rect(8 + (int32_t)w * 14 - 5, 0, 9, 13, pcm >> ((KEY0 + k) % 12u) & 1u ? CC(K_ORG) : CC(K_INK));
        else
            w++;
    cv_blit(0, 86);
}

static void ui_boxes(uint32_t row, uint32_t sel)
{
    uint32_t c, j;
    cv_begin(240, 44, CC(K_BG));
    for (c = 0; c < 2u; c++) {
        uint32_t idx = row * 2u + c, on = idx == sel;
        int32_t x0 = 2 + (int32_t)c * 122;
        cv_rect(x0, 0, 114, 44, on ? CC(K_ORG) : CC(K_INK));
        cv_rect(x0 + 2, 2, 110, 40, on ? CC(K_WH) : CC(K_BG));
        cv_text(x0 + 8, 4, &FONT_S, SECN[idx], on ? CC(K_ORG) : CC(K_INK));
        if (idx >= 2u) {
            const char *t = idx == 2u ? RVN[set.rv] : DMN[set.dm];
            cv_text(x0 + 106 - (int32_t)text_w(&FONT_S, t), 4, &FONT_S, t, CC(K_TEAL));
        }
        for (j = 0; j < NP[idx]; j++) {
            const Prm *q = &PRM[idx][j];
            int32_t fw = (98 * (*q->v - q->lo)) / (q->hi - q->lo);
            cv_rect(x0 + 8, 24 + (int32_t)j * 6, 98, 4, CC(K_GR));
            cv_rect(x0 + 8, 24 + (int32_t)j * 6, fw, 4, on ? CC(K_ORG) : CC(K_TEAL));
        }
    }
    cv_blit(0, 112 + (int32_t)row * 46);
}

static void ui_knobs(uint32_t sel)
{
    uint32_t j;
    cv_begin(240, 34, CC(K_BG));
    for (j = 0; j < NP[sel]; j++) {
        const Prm *q = &PRM[sel][j];
        int32_t cx = (int32_t)j * 60 + 14, cy = 17, fq = (65536 * (*q->v - q->lo)) / (q->hi - q->lo);
        uint32_t ph = (uint32_t)((-24576 + ((49152 * fq) >> 16)) << 16);
        char s[12];
        cv_disc(cx, cy, 10, CC(K_INK));
        cv_disc(cx, cy, 8, CC(K_GR));
        cv_line(cx, cy, cx + ((8 * sine(ph)) >> 15), cy - ((8 * sine(ph + 0x40000000u)) >> 15), CC(K_ORG));
        pval(s, sel, j);
        cv_text(cx + 14, 9, &FONT_S, s, CC(K_TEAL));
    }
    cv_blit(0, 206);
}

static void ui_toast(uint32_t sel, int32_t f) /* the type names, fading out: f 0 (full) .. 256 (gone) */
{
    uint32_t i, cur = sel == 2u ? set.rv : set.dm;
    cv_begin(240, 34, CC(K_BG));
    for (i = 0; i < 3u; i++) {
        const char *t = sel == 2u ? RVN[i] : DMN[i];
        int32_t x = 3 + (int32_t)i * 79;
        cv_rect(x, 4, 74, 26, i == cur ? mixc(K_ORG, K_BG, f) : mixc(K_GR, K_BG, f));
        cv_text(x + (74 - (int32_t)text_w(&FONT_S, t)) / 2, 9, &FONT_S, t,
                i == cur ? mixc(K_WH, K_BG, f) : mixc(K_INK, K_BG, f));
    }
    cv_blit(0, 206);
}

/* ---- the main loop */

#define D_TOP 1u
#define D_NAME 2u
#define D_KEYS 4u
#define D_BOX 8u
#define D_KNOB 16u

static void app_main(void)
{
    uint32_t prev = 0, k, dirty = 0xFFu, sel = 0, t_change = 0, saving = 0, toast_t = 0, toast_last = 0, toast_on = 0;
    uint32_t t_batt = 0, pcm = 0, load = 0;
    int32_t pct = 80, raw = 0;
    uint8_t tg[8];

    defaults();
    if (settings_load(&set, sizeof set) || set.ver != SETVER || set.mode > 1 || set.quality > 4 || set.rv > 2 ||
        set.dm > 2 || set.oct < -2 || set.oct > 2 || set.bpm < 60 || set.bpm > 140 || set.rate < 20 ||
        set.rate > 500 || set.tone < -100 || set.tone > 100 || set.fb > 90)
        defaults();
    apply_params();
    lcd_fill(0, 0, 240, 240, CC(K_BG));

    for (;;) {
        uint32_t keys, down, was, rel, b, base, lit = 0, chg = 0, nt;
        int32_t d;

        platform_poll();
        keys = fm1_in.notes;
        was = prev;
        down = keys & ~prev;
        prev = keys;
        base = (uint32_t)(KEY0 + 12 * set.oct);

        if (down) {
            paused = 0;
            chg = 1;
            if (set.mode == 0) {
                for (k = 0; k < 27u; k++) if (down >> k & 1u) { root = (int32_t)((base + k) % 12u); break; }
            } else {
                if (!was) nchord = 0;
                for (k = 0; k < 27u; k++) if (down >> k & 1u) add_note(base + k);
            }
        }

        b = fm1_input_edges(&rel);
        if (b & (1u << BTN_PLAY)) { paused ^= 1u; chg = 1; }
        if (b & (1u << BTN_FX) && (sel == 2u || sel == 3u)) {
            if (sel == 2u) set.rv = (uint8_t)((set.rv + 1u) % 3u); else set.dm = (uint8_t)((set.dm + 1u) % 3u);
            apply_params();
            toast_on = 1; toast_t = fm1_ms; toast_last = 0;
            dirty |= D_BOX; saving = 1; t_change = fm1_ms;
        }
        if (b & (1u << BTN_OCT_DOWN) && set.oct > -2) { set.oct--; saving = 1; t_change = fm1_ms; }
        if (b & (1u << BTN_OCT_UP) && set.oct < 2) { set.oct++; saving = 1; t_change = fm1_ms; }

        d = fm1_enc_take(ENC_SELECT);
        if (d) { sel = (uint32_t)(((int32_t)sel + d % 4 + 4) % 4); toast_on = 0; dirty |= D_BOX | D_KNOB; }
        d = fm1_enc_take(ENC_PRESETS);
        if (d) { set.mode ^= 1u; root = -1; nchord = 0; paused = 0; chg = 1; saving = 1; t_change = fm1_ms; dirty |= D_TOP; }
        d = fm1_enc_take(ENC_ALGORITHM);
        if (d && set.mode) { set.quality = (uint8_t)(((int32_t)set.quality + d % 5 + 5) % 5); chg = 1; saving = 1; t_change = fm1_ms; }
        for (k = 0; k < NP[sel]; k++) {
            const Prm *q = &PRM[sel][k];
            d = fm1_enc_take(ENC_KNOB1 + k);
            if (d) {
                int32_t v = *q->v + d * q->st;
                *q->v = (int16_t)(v < q->lo ? q->lo : v > q->hi ? q->hi : v);
                apply_params();
                dirty |= D_BOX | D_KNOB; saving = 1; t_change = fm1_ms;
            }
        }
        for (; k < 4u; k++) (void)fm1_enc_take(ENC_KNOB1 + k);
        { uint8_t st, d1, d2; while (midi_get(&st, &d1, &d2)) {} }

        if (chg) {
            nt = build_target(tg);
            sync_voices(tg, nt);
            pcm = 0;
            for (k = 0; k < nt; k++) pcm |= 1u << (tg[k] % 12u);
            dirty |= D_NAME | D_KEYS;
        } else {
            nt = 0;
            for (k = 0; k < NV; k++) nt += voice[k].gate ? 1u : 0u;
        }

        for (k = 0; k < 27u; k++) {
            lit = pcm >> ((base + k) % 12u) & 1u;
            fm1_led_key(KEY_LED(k), lit);
        }
        fm1_led_key(BTN_PLAY, !paused && nt);
        fm1_led_key(BTN_FX, sel == 2u || sel == 3u);
        fm1_led_key(BTN_OCT_DOWN, set.oct < 0);
        fm1_led_key(BTN_OCT_UP, set.oct > 0);

        if (fm1_ms - t_batt > 2000u) {
            int32_t r = fm1_adc_read(FM1_ADC_BATT), p;
            t_batt = fm1_ms;
            load = audio_us * 100u / 5800u;
            audio_us = 0;
            if (r >= 0) {
                raw = r;
                p = (r - BATT_LO) * 100 / (BATT_HI - BATT_LO);
                p = p < 0 ? 0 : p > 100 ? 100 : p;
                pct = p;
            }
            dirty |= D_TOP;
        }

        if (dirty & D_TOP) { ui_top(pct, load, raw); dirty &= ~D_TOP; }
        if (dirty & D_NAME) { ui_name(nt); dirty &= ~D_NAME; }
        if (dirty & D_KEYS) { ui_keys(pcm); dirty &= ~D_KEYS; }
        if (dirty & D_BOX) { ui_boxes(0, sel); ui_boxes(1, sel); dirty &= ~D_BOX; }
        if (toast_on) {
            uint32_t age = fm1_ms - toast_t;
            if (age >= 1800u) { toast_on = 0; dirty |= D_KNOB; }
            else if (fm1_ms - toast_last >= 100u || !toast_last) {
                toast_last = fm1_ms | 1u;
                ui_toast(sel, age < 1200u ? 0 : (int32_t)((age - 1200u) * 256u / 600u));
            }
            dirty &= ~D_KNOB;
        }
        if (dirty & D_KNOB) { ui_knobs(sel); dirty &= ~D_KNOB; }

        if (saving && nt == 0 && fm1_ms - t_change > 2000u) { settings_save(&set, sizeof set); saving = 0; }
    }
}
