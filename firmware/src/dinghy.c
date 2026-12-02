/* SPDX-License-Identifier: GPL-3.0-only */

/* ALTR: an ambient pad for the M-VAVE FM-1. Built on Dinghy.
 *
 * CHORD mode  play a root note, the pad builds a chord on it and holds it. ALGO picks MAJ / MIN / SUS2 / ADD9.
 *             A new root moves the pad over about 3.5 s.
 * FREE mode   play the keys like normal. REC holds the notes you are pressing; REC with no keys down lets go.
 * SELECT      picks the section (TONE, MOTION, REVERB, DELAY)
 * KNOB 1-4    edit the parameters of that section, left to right
 * PRESETS     CHORD / FREE
 * ALGO        chord type (CHORD mode)
 * FX          cycles the reverb / delay type (in the REVERB / DELAY section)
 * PLAY        stops / starts the pad
 * MASTER    volume (platform.c)
 * OCT- OCT+ the octave of the keys
 *
 * Integers only, no float, no 64-bit division (see docs/RULES.md). */

#include "platform.c"

#define ALTR_DEBUG 0 /* 1: show the audio load and the raw battery reading in the top bar */
#define REV_IN 2     /* reverb send: higher = quieter reverb */
#define BATT_LO 500  /* raw battery reading for empty / full: calibrate with ALTR_DEBUG */
#define BATT_HI 630

#define NV 8u
#define BLK 256u
#define GATE 2400
#define ST_ATK 1019 /* GATE << 16 per (3.5 s * 44100): a 3.5 s fade in */
#define ST_RK 1019  /* CHORD mode release: 3.5 s */
#define ST_AF 2378  /* FREE mode attack: 1.5 s */
#define ST_RF 1426  /* FREE mode release: 2.5 s */

/* ---- the sound (runs in the audio ISR: keep it short, no flash, no screen) */

static struct {
    volatile uint32_t inc;   /* phase step of the note */
    volatile int32_t gate;   /* GATE or 0 */
    volatile int32_t rstep;  /* fade-out step per frame */
    volatile int32_t astep;  /* fade-in step per frame */
    int32_t amp;             /* the level now, Q16 */
    uint32_t p0, p1, p2, p3, p4, age;
    uint8_t note;
} voice[NV];

static volatile int32_t g_fc, g_gl, g_gh, g_air, g_sweep, g_drift, g_lfoinc, g_breath, g_binc;
static volatile int32_t g_dmix, g_fb, g_dtl, g_dtr, g_diL, g_diR, g_ds, g_dx, g_dlpk;
static volatile int32_t g_rmix, g_rg, g_rdamp, g_ahp, g_alp;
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
    static int32_t padb[BLK], airb[BLK], wlp, tlp, bgp = 32767, dlL, dlR, rd[4], hl1, hl2, ll1, ll2;
    static uint32_t lph, lph2, bph, dw, rw, a1w, a2w;
    uint32_t v, i, t0 = fm1_ticks(), dtl, dtr, us;
    int32_t l2, bl, dda, fc, w, wa, bgt, gs, gl, gh, ga, fbk, dmix, rmix, rg, rdp, dk, diL, diR, ds, dx, ahp, alp;

    if (n > BLK) n = BLK;
    for (i = 0; i < n; i++) padb[i] = airb[i] = 0;
    lph += 12661u * n; /* the drift LFO: 0.13 Hz */
    lph2 += (uint32_t)g_lfoinc * n; /* the filter LFO: SPEED */
    bph += (uint32_t)g_binc * n;    /* the breath: one cycle in 4 beats */
    dda = (sine(lph) * g_drift) >> 15;
    l2 = sine(lph2);
    bl = sine(bph);

    for (v = 0; v < NV; v++) {
        int32_t amp = voice[v].amp, g = voice[v].gate, tg = g << 16, rs = voice[v].rstep, as = voice[v].astep;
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
            if (amp < tg) { amp += as; if (amp > tg) amp = tg; }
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

    ahp = g_ahp; alp = g_alp; gl = g_gl; gh = g_gh; ga = g_air; fbk = g_fb; dmix = g_dmix; rmix = g_rmix; rg = g_rg; rdp = g_rdamp;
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
        y = (y * bgp) >> 15;
        hl1 += ((y - hl1) * ahp) >> 15; y -= hl1;   /* high pass, two poles */
        hl2 += ((y - hl2) * ahp) >> 15; y -= hl2;
        ll1 += ((y - ll1) * alp) >> 15;             /* low pass, two poles */
        ll2 += ((ll1 - ll2) * alp) >> 15; y = ll2;                    /* breath */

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
    int16_t tone, air, rate, move, breath, rev, dly, fb, bpm, hpf, lpf;
} set;
#define SETVER 3

typedef struct { int16_t *v; int16_t lo, hi, st; } Prm;
static const Prm PRM[4][4] = {
    {{&set.tone, -100, 100, 4}, {&set.air, 0, 100, 2}, {&set.hpf, 0, 100, 2}, {&set.lpf, 0, 100, 2}},
    {{&set.rate, 20, 500, 10}, {&set.move, 0, 100, 2}, {&set.breath, 0, 100, 2}},
    {{&set.rev, 0, 100, 2}},
    {{&set.dly, 0, 100, 2}, {&set.fb, 0, 90, 2}, {&set.bpm, 60, 140, 1}}};
static const uint8_t NP[4] = {4, 3, 1, 3};
static const char *const SECN[4] = {"TONE", "MOTION", "REVERB", "DELAY"};
static const char *const RVN[3] = {"HALL", "PLATE", "CLOUD"};
static const char *const DMN[3] = {"PING", "DOT", "TAPE"};
static const char *const QN[4] = {"MAJ", "MIN", "SUS2", "ADD9"};

/* the tone filters: knob position 0..100 -> cutoff in Hz (11 points, joined by straight lines) */
static const uint16_t HPF_T[11] = {20, 30, 45, 65, 95, 135, 190, 270, 380, 540, 800};
static const uint16_t LPF_T[11] = {250, 350, 500, 700, 1000, 1500, 2200, 3200, 5000, 8000, 12000};

static int32_t tbl(const uint16_t *t, int32_t pos)
{
    int32_t i = pos / 10, f = pos % 10;
    if (pos <= 0) return t[0];
    if (i >= 10) return t[10];
    return t[i] + ((int32_t)t[i + 1] - (int32_t)t[i]) * f / 10;
}

static int32_t hz_to_a(int32_t hz) /* one-pole coefficient, Q15, for a cutoff in Hz at 44.1 kHz */
{
    int32_t w = hz * 4668 / 1000;
    return (w * 32768) / (32768 + w);
}

static void defaults(void)
{
    set.oct = 0; set.mode = 1; set.quality = 0; set.rv = 0; set.dm = 0; set.ver = SETVER; set.pad_ = 0;
    set.tone = -15; set.air = 25; set.rate = 80; set.move = 40; set.breath = 25; set.hpf = 0; set.lpf = 100;
    set.rev = 40; set.dly = 30; set.fb = 45; set.bpm = 72;
}

static void apply_params(void)
{
    int32_t t = set.tone, b = 2646000 / (set.bpm > 0 ? set.bpm : 72), tl, tr;
    g_fc = t < 0 ? 1500 + 10 * t : 1500 + 30 * t;
    g_gl = 4096 - t * 20;
    g_gh = 4096 + t * 20;
    g_air = set.air * 24;
    g_ahp = hz_to_a(tbl(HPF_T, set.hpf));
    g_alp = hz_to_a(tbl(LPF_T, set.lpf));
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
static const int8_t IV[4][6] = {{-12, 0, 7, 12, 16, 19}, {-12, 0, 7, 12, 15, 19},
                                {-12, 0, 7, 12, 14, 19}, {-12, 0, 7, 12, 14, 16}}; /* MAJ MIN SUS2 ADD9 */

static uint32_t ages, paused, nlatch;
static int32_t root = -1;
static uint8_t latch[NV], heldnote[27]; /* FREE mode: the notes REC holds; the note each key started */

static void latch_add(uint32_t n)
{
    uint32_t i;
    if (nlatch >= NV) return;
    for (i = 0; i < nlatch; i++) if (latch[i] == n) return;
    latch[nlatch++] = (uint8_t)n;
}

static uint32_t build_target(uint8_t *tg, uint32_t keys) /* the notes that should sound now */
{
    uint32_t n = 0, i, k;
    if (paused) return 0;
    if (set.mode == 1) { /* CHORD: the root you played, built into a chord */
        if (root < 0) return 0;
        for (i = 0; i < 6u; i++) tg[n++] = (uint8_t)(48 + root + IV[set.quality][i]);
        return n;
    }
    for (k = 0; k < 27u; k++) /* FREE: the keys held now, then the notes REC holds */
        if (keys >> k & 1u) {
            for (i = 0; i < n && tg[i] != heldnote[k]; i++) {}
            if (i == n && n < NV) tg[n++] = heldnote[k];
        }
    for (k = 0; k < nlatch; k++) {
        for (i = 0; i < n && tg[i] != latch[k]; i++) {}
        if (i == n && n < NV) tg[n++] = latch[k];
    }
    return n;
}

static void sync_voices(const uint8_t *tg, uint32_t nt)
{
    uint32_t v, t, pick, best;
    int32_t rs = set.mode == 1 ? ST_RK : ST_RF, as = set.mode == 1 ? ST_ATK : ST_AF;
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
        voice[pick].astep = as;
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

static char *fmt_hz(char *p, int32_t hz)
{
    if (hz < 1000) return num(p, hz);
    if (hz < 10000) { p = num(p, hz / 1000); *p++ = '.'; p = num(p, (hz % 1000) / 100); *p++ = 'K'; return p; }
    p = num(p, hz / 1000);
    *p++ = 'K';
    return p;
}

static void pval(char *s, uint32_t sc, uint32_t k) /* the value of knob k of section sc, as text */
{
    int32_t v = *PRM[sc][k].v;
    char *p = s;
    if (sc == 0 && k == 0) { if (v > 0) *p++ = '+'; p = num(p, v); }
    else if (sc == 0 && k == 2) { if (!v) { *p++ = 'O'; *p++ = 'F'; *p++ = 'F'; } else p = fmt_hz(p, tbl(HPF_T, v)); }
    else if (sc == 0 && k == 3) { if (v >= 100) { *p++ = 'O'; *p++ = 'P'; *p++ = 'E'; *p++ = 'N'; } else p = fmt_hz(p, tbl(LPF_T, v)); }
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
    const char *m = set.mode ? "CHORD" : "FREE";
    cv_begin(240, 20, CC(K_BG));
    cv_rect(6, 4, 22, 12, CC(K_INK));
    cv_rect(8, 6, 18, 8, CC(K_BG));
    cv_rect(28, 7, 3, 6, CC(K_INK));
    cv_rect(9, 7, (16 * pct) / 100, 6, CC(K_TEAL));
    cv_text(40, 2, &FONT_S, "ALTR", CC(K_TEAL)); /* drawn twice, a pixel apart: bolder */
    cv_text(41, 2, &FONT_S, "ALTR", CC(K_TEAL));
    cv_text(236 - (int32_t)text_w(&FONT_S, m), 2, &FONT_S, m, CC(K_ORG));
#if ALTR_DEBUG
    *p++ = 'L'; p = num(p, (int32_t)load); *p++ = ' '; *p++ = 'B'; p = num(p, raw); *p = 0;
    cv_text(100, 2, &FONT_S, s, CC(K_INK));
#else
    (void)load; (void)raw; (void)p; (void)s;
#endif
    cv_blit(0, 0);
}

/* ---- clouds (FREE mode): they roll in from the left, one more for each note, and shrink away when nothing sounds */

#define CW 240 /* the size of the canvas the clouds are drawn on */
#define CH 64

static void cvr(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t c) /* cv_rect, cut to the canvas */
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > CW) w = CW - x;
    if (y + h > CH) h = CH - y;
    if (w > 0 && h > 0) cv_rect(x, y, w, h, c);
}

static void cvd(int32_t cx, int32_t cy, int32_t r, uint32_t col) /* a disc, cut to the canvas */
{
    int32_t dy, dx, q;
    for (dy = -r; dy <= r; dy++) {
        q = r * r - dy * dy;
        for (dx = 0; (dx + 1) * (dx + 1) <= q; dx++) {}
        cvr(cx - dx, cy + dy, 2 * dx + 1, 1, col);
    }
}

typedef struct { int32_t x, y; int16_t r, sp, sc; uint8_t on, col; } Cloud;
static Cloud cld[NV];
static uint32_t cseed = 2463534242u, cspawn;
static const uint8_t *const CCOL[4] = {K_WH, K_TEAL, K_WH, K_ORG};

static uint32_t crnd(void)
{
    cseed = cseed * 1664525u + 1013904223u;
    return cseed >> 16;
}

static uint32_t clouds_step(uint32_t target) /* one tick (100 ms); returns how many clouds are alive */
{
    uint32_t i, alive = 0;
    for (i = 0; i < NV; i++) {
        Cloud *c = &cld[i];
        if (!c->on) continue;
        if (!target) { c->sc -= 3; if (c->sc <= 0) { c->on = 0; continue; } } /* nothing sounds: shrink away */
        c->x += c->sp;
        if ((c->x >> 4) - c->r * 3 > CW) { c->on = 0; continue; }              /* off the right edge */
        alive++;
    }
    if (target > alive && fm1_ms - cspawn > 1500u) { /* fewer clouds than notes: one more, slowly */
        for (i = 0; i < NV && cld[i].on; i++) {}
        if (i < NV) {
            Cloud *c = &cld[i];
            c->r = (int16_t)(7 + 3 * (int32_t)(crnd() % 3u));
            c->x = -(c->r * 3 + 4) * 16;
            c->y = 18 + (int32_t)(crnd() % 8u);
            c->sp = (int16_t)(18 + crnd() % 22u); /* 1.1 .. 2.5 px per tick */
            c->sc = 16;
            c->col = (uint8_t)(crnd() % 4u);
            c->on = 1;
            cspawn = fm1_ms;
            alive++;
        }
    }
    return alive;
}

static void draw_cloud(const Cloud *c)
{
    int32_t r = c->r * c->sc / 16, x = c->x >> 4, y = c->y, a, b, by, yb;
    uint32_t f = CC(CCOL[c->col]);
    if (r < 2) return;
    a = r * 3 / 2; b = r * 3 / 4; by = y + r / 3; yb = by + b;
    cvd(x, y, r + 2, CC(K_INK));                /* the outline first ... */
    cvd(x - a, by, b + 2, CC(K_INK));
    cvd(x + a, by, b + 2, CC(K_INK));
    cvr(x - a, y, 2 * a + 1, yb - y + 2, CC(K_INK));
    cvd(x, y, r, f);                            /* ... then the fill over it */
    cvd(x - a, by, b, f);
    cvd(x + a, by, b, f);
    cvr(x - a, y, 2 * a + 1, yb - y, f);
}

static void ui_hero(uint32_t nt) /* CHORD: the chord name. FREE: the clouds. Then a line of status. */
{
    char s[48], *p = s;
    const char *st, *q;
    int32_t w;
    uint32_t i;
    cv_begin(CW, CH, CC(K_BG));
    for (i = 0; i < NV; i++) if (cld[i].on) draw_cloud(&cld[i]); /* the clouds go behind everything else */
    if (set.mode == 1) {
        if (root < 0) {
            *p++ = '-';
        } else {
            q = NAME[root]; while (*q) *p++ = *q++;
            *p++ = ' ';
            q = QN[set.quality]; while (*q) *p++ = *q++;
        }
        *p = 0;
        w = (int32_t)text_w(&FONT_L, s);
        if (w <= 236) {
            static const int8_t HO[8][2] = {{-2, 0}, {2, 0}, {0, -2}, {0, 2}, {-2, -2}, {2, -2}, {-2, 2}, {2, 2}};
            for (i = 0; i < 8u; i++) /* an off-white edge round the name, so it reads over a cloud */
                cv_text((240 - w) / 2 + HO[i][0], 6 + HO[i][1], &FONT_L, s, CC(K_BG));
            cv_text((240 - w) / 2, 6, &FONT_L, s, CC(K_TEAL));
        } else {
            cv_text((240 - (int32_t)text_w(&FONT_S, s)) / 2, 14, &FONT_S, s, CC(K_TEAL));
        }
    }
    p = s;
    if (paused) st = "STOPPED";
    else if (set.mode == 1) st = root < 0 ? "PLAY A ROOT" : "HOLDING";
    else if (nlatch) st = "HELD";
    else st = nt ? "PLAYING" : "PLAY NOTES";
    while (*st) *p++ = *st++;
    if (set.mode == 0 && nlatch && !paused) { *p++ = ' '; *p++ = (char)('0' + nlatch); }
    *p = 0;
    cv_text((240 - (int32_t)text_w(&FONT_S, s)) / 2, 46, &FONT_S, s, CC(K_ORG));
    cv_blit(0, 22);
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
            cv_rect(x0 + 8, 22 + (int32_t)j * 5, 98, 3, CC(K_GR));
            cv_rect(x0 + 8, 22 + (int32_t)j * 5, fw, 3, on ? CC(K_ORG) : CC(K_TEAL));
        }
    }
    cv_blit(0, 92 + (int32_t)row * 46);
}

static const char *const PL[4][4] = {{"TONE", "AIR", "HPF", "LPF"}, {"SPEED", "MOVE", "BREATH"}, {"MIX"}, {"MIX", "FDBK", "BPM"}};

static void ui_knobs(uint32_t sel)
{
    uint32_t j;
    cv_begin(240, 44, CC(K_BG));
    for (j = 0; j < NP[sel]; j++) {
        const Prm *q = &PRM[sel][j];
        int32_t x0 = (int32_t)j * 60, cx = x0 + 12, cy = 31, fq = (65536 * (*q->v - q->lo)) / (q->hi - q->lo);
        uint32_t ph = (uint32_t)((-24576 + ((49152 * fq) >> 16)) << 16);
        char s[12];
        cv_text(x0 + (60 - (int32_t)text_w(&FONT_S, PL[sel][j])) / 2, 1, &FONT_S, PL[sel][j], CC(K_INK));
        cv_disc(cx, cy, 10, CC(K_INK));
        cv_disc(cx, cy, 8, CC(K_GR));
        cv_line(cx, cy, cx + ((8 * sine(ph)) >> 15), cy - ((8 * sine(ph + 0x40000000u)) >> 15), CC(K_ORG));
        pval(s, sel, j);
        cv_text(x0 + 24, 23, &FONT_S, s, CC(K_TEAL));
    }
    cv_blit(0, 190);
}

static void ui_toast(uint32_t sel, int32_t f) /* the type names, fading out: f 0 (full) .. 256 (gone) */
{
    uint32_t i, cur = sel == 2u ? set.rv : set.dm;
    cv_begin(240, 44, CC(K_BG));
    for (i = 0; i < 3u; i++) {
        const char *t = sel == 2u ? RVN[i] : DMN[i];
        int32_t x = 3 + (int32_t)i * 79;
        cv_rect(x, 8, 74, 28, i == cur ? mixc(K_ORG, K_BG, f) : mixc(K_GR, K_BG, f));
        cv_text(x + (74 - (int32_t)text_w(&FONT_S, t)) / 2, 14, &FONT_S, t,
                i == cur ? mixc(K_WH, K_BG, f) : mixc(K_INK, K_BG, f));
    }
    cv_blit(0, 190);
}

/* ---- the main loop */

#define D_TOP 1u
#define D_NAME 2u
#define D_BOX 8u
#define D_KNOB 16u

static void app_main(void)
{
    uint32_t prev = 0, k, dirty = 0xFFu, sel = 0, t_change = 0, saving = 0, toast_t = 0, toast_last = 0, toast_on = 0;
    uint32_t t_batt = 0, pcm = 0, load = 0, ntg = 0, cl_t = 0, cl_alive = 0;
    int32_t pct = 80, raw = 0;
    uint8_t tg[NV];

    defaults();
    if (settings_load(&set, sizeof set) || set.ver != SETVER || set.mode > 1 || set.quality > 3 || set.rv > 2 ||
        set.dm > 2 || set.oct < -2 || set.oct > 2 || set.bpm < 60 || set.bpm > 140 || set.rate < 20 ||
        set.rate > 500 || set.tone < -100 || set.tone > 100 || set.fb > 90 || set.hpf < 0 || set.hpf > 100 ||
        set.lpf < 0 || set.lpf > 100)
        defaults();
    apply_params();
    lcd_fill(0, 0, 240, 240, CC(K_BG));

    for (;;) {
        uint32_t keys, down, up, rel, b, base, chg = 0, quiet = 1, lm = 0;
        int32_t d;

        platform_poll();
        keys = fm1_in.notes;
        down = keys & ~prev;
        up = prev & ~keys;
        prev = keys;
        base = (uint32_t)(KEY0 + 12 * set.oct);

        if (down) {
            paused = 0;
            chg = 1;
            for (k = 0; k < 27u; k++) if (down >> k & 1u) heldnote[k] = (uint8_t)(base + k);
            if (set.mode == 1)
                for (k = 0; k < 27u; k++) if (down >> k & 1u) { root = (int32_t)((base + k) % 12u); break; }
        }
        if (up && set.mode == 0) chg = 1;

        b = fm1_input_edges(&rel);
        if (b & (1u << BTN_PLAY)) { paused ^= 1u; chg = 1; }
        if (b & (1u << BTN_REC) && set.mode == 0) { /* hold the keys down now; with none down, let go */
            if (keys) {
                for (k = 0; k < 27u; k++) if (keys >> k & 1u) latch_add(heldnote[k]);
                paused = 0;
            } else {
                nlatch = 0;
            }
            chg = 1;
        }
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
        if (d) {
            set.mode ^= 1u; root = -1; nlatch = 0; paused = 0; chg = 1; saving = 1; t_change = fm1_ms;
            for (k = 0; k < 27u; k++) heldnote[k] = (uint8_t)(base + k);
            for (k = 0; k < NV; k++) cld[k].on = 0;
            cl_alive = 0;
            dirty |= D_TOP;
        }
        d = fm1_enc_take(ENC_ALGORITHM);
        if (d && set.mode == 1) { set.quality = (uint8_t)(((int32_t)set.quality + d % 4 + 4) % 4); chg = 1; saving = 1; t_change = fm1_ms; }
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
            ntg = build_target(tg, keys);
            sync_voices(tg, ntg);
            pcm = 0;
            for (k = 0; k < ntg; k++) pcm |= 1u << (tg[k] % 12u);
            dirty |= D_NAME;
        }
        for (k = 0; k < NV; k++) if (voice[k].gate || voice[k].amp) quiet = 0;

        if (fm1_ms - cl_t >= 100u) { /* the clouds move 10 times a second: one per note in FREE, three behind a chord */
            uint32_t was = cl_alive;
            cl_t = fm1_ms;
            cl_alive = clouds_step(set.mode == 0 ? ntg : (ntg ? 3u : 0u));
            if (cl_alive || was) dirty |= D_NAME;
        }

        if (set.mode == 0) /* FREE: light exactly the keys that sound, not the same note in other octaves */
            for (k = 0; k < ntg; k++)
                if (tg[k] >= base && tg[k] - base < 27u) lm |= 1u << (tg[k] - base);
        for (k = 0; k < 27u; k++)
            fm1_led_key(KEY_LED(k), set.mode == 0 ? (lm >> k & 1u) : (pcm >> ((base + k) % 12u) & 1u));
        fm1_led_key(BTN_PLAY, !paused && ntg);
        fm1_led_key(BTN_REC, set.mode == 0 && nlatch);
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
        if (dirty & D_NAME) { ui_hero(ntg); dirty &= ~D_NAME; }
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

        if (saving && quiet && fm1_ms - t_change > 2000u) { settings_save(&set, sizeof set); saving = 0; }
    }
}
