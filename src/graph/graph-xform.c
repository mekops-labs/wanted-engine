/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "graph-xform.h"

#define XF_FIELDS 10
#define XF_TEXT_MAX 192
#define PX_LIMIT (4000000LL * GRAPH_XF_SCALE)
#define ROT_LIMIT (3600LL * GRAPH_XF_SCALE)
#define VEL_LIMIT (100000LL * GRAPH_XF_SCALE)
#define VROT_LIMIT (3600LL * GRAPH_XF_SCALE)
#define ZOOM_MIN (GRAPH_XF_SCALE / 100)
#define ZOOM_MAX (64LL * GRAPH_XF_SCALE)
#define EASE_MAX 10000
#define TURN (360LL * GRAPH_XF_SCALE)
#define DEG_TO_RAD 0.017453292519943295
#define PI_DEG 180.0

void GraphXfDefault(graph_xf_t *x) {
    memset(x, 0, sizeof(*x));
    x->zoom = GRAPH_XF_SCALE;
}

bool GraphParseDecimal(const char *s, size_t len, int intDigits, int fracDigits,
                       int64_t *out) {
    size_t i = 0;
    bool neg = false;
    int64_t whole = 0;
    int64_t frac = 0;
    int nInt = 0;
    int nFrac = 0;

    if (len > 0 && s[0] == '-') {
        neg = true;
        i++;
    }
    for (; i < len && s[i] >= '0' && s[i] <= '9'; i++) {
        whole = whole * 10 + (s[i] - '0');
        nInt++;
    }
    if (nInt == 0 || nInt > intDigits)
        return false;
    if (i < len && s[i] == '.') {
        i++;
        for (; i < len && s[i] >= '0' && s[i] <= '9'; i++) {
            frac = frac * 10 + (s[i] - '0');
            nFrac++;
        }
        if (nFrac == 0 || nFrac > fracDigits)
            return false;
    }
    if (i != len)
        return false;
    for (int k = nFrac; k < 4; k++)
        frac *= 10;
    int64_t v = (whole * GRAPH_XF_SCALE) + frac;
    *out = neg ? -v : v;
    return true;
}

static bool parseInt(const char *s, size_t len, int max, uint16_t *out) {
    int v = 0;
    if (len == 0 || len > 5)
        return false;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10 + (s[i] - '0');
    }
    if (v > max)
        return false;
    *out = (uint16_t)v;
    return true;
}

static bool inRange(int64_t v, int64_t lo, int64_t hi) {
    return v >= lo && v <= hi;
}

int GraphXfParse(graph_xf_t *x, const char *text, size_t len) {
    const char *tok[XF_FIELDS];
    size_t tlen[XF_FIELDS];
    size_t n = 0;
    size_t start = 0;
    graph_xf_t v;

    if (len > 0 && text[len - 1] == '\n')
        len--;
    if (len == 0 || len > XF_TEXT_MAX)
        return -EINVAL;
    for (size_t i = 0; i <= len; i++) {
        if (i < len && text[i] != ' ')
            continue;
        if (n == XF_FIELDS || i == start)
            return -EINVAL;
        tok[n] = text + start;
        tlen[n++] = i - start;
        start = i + 1;
    }
    if (n != XF_FIELDS)
        return -EINVAL;

    int64_t *dst[9] = {&v.ax,   &v.ay, &v.px, &v.py,  &v.rot,
                       &v.zoom, &v.vx, &v.vy, &v.vrot};
    for (size_t i = 0; i < 9; i++) {
        if (!GraphParseDecimal(tok[i], tlen[i], 7, 4, dst[i]))
            return -EINVAL;
    }
    if (!parseInt(tok[9], tlen[9], EASE_MAX, &v.ease))
        return -EINVAL;
    if (!inRange(v.ax, -PX_LIMIT, PX_LIMIT) ||
        !inRange(v.ay, -PX_LIMIT, PX_LIMIT) ||
        !inRange(v.px, -PX_LIMIT, PX_LIMIT) ||
        !inRange(v.py, -PX_LIMIT, PX_LIMIT) ||
        !inRange(v.rot, -ROT_LIMIT, ROT_LIMIT) ||
        !inRange(v.zoom, ZOOM_MIN, ZOOM_MAX) ||
        !inRange(v.vx, -VEL_LIMIT, VEL_LIMIT) ||
        !inRange(v.vy, -VEL_LIMIT, VEL_LIMIT) ||
        !inRange(v.vrot, -VROT_LIMIT, VROT_LIMIT))
        return -EINVAL;
    v.rot %= TURN;
    if (v.rot < 0)
        v.rot += TURN;
    *x = v;
    return 0;
}

/* One scaled value as text. */
static int putScaled(char *out, size_t cap, int64_t v) {
    const char *sign = v < 0 ? "-" : "";
    int64_t a = v < 0 ? -v : v;
    return snprintf(out, cap, "%s%lld.%04lld", sign,
                    (long long)(a / GRAPH_XF_SCALE),
                    (long long)(a % GRAPH_XF_SCALE));
}

size_t GraphXfFormat(const graph_xf_t *x, char *out, size_t cap) {
    const int64_t f[9] = {x->ax,   x->ay, x->px, x->py,  x->rot,
                          x->zoom, x->vx, x->vy, x->vrot};
    size_t used = 0;

    for (size_t i = 0; i < 9; i++) {
        if (used >= cap)
            return used;
        int n = putScaled(out + used, cap - used, f[i]);
        if (n < 0)
            return used;
        used += (size_t)n;
        if (used < cap)
            out[used++] = ' ';
    }
    if (used >= cap)
        return used;
    int n = snprintf(out + used, cap - used, "%u\n", (unsigned)x->ease);
    return n < 0 ? used : used + (size_t)n;
}

static double toUnit(int64_t v) { return (double)v / GRAPH_XF_SCALE; }

void GraphXfPose(const graph_xf_t *x, double dt, graph_pose_t *out) {
    out->ax = toUnit(x->ax);
    out->ay = toUnit(x->ay);
    out->px = toUnit(x->px) + toUnit(x->vx) * dt;
    out->py = toUnit(x->py) + toUnit(x->vy) * dt;
    out->rot = toUnit(x->rot) + toUnit(x->vrot) * dt;
    out->zoom = toUnit(x->zoom);
}

/* The shortest signed turn from `a` to `b` in degrees; exactly 180 is +180. */
static double turnBetween(double a, double b) {
    double d = fmod(b - a, 360.0);
    if (d <= -PI_DEG)
        d += 360.0;
    if (d > PI_DEG)
        d -= 360.0;
    return d;
}

void GraphPoseEase(const graph_pose_t *from, const graph_pose_t *to, double u,
                   graph_pose_t *out) {
    double s;
    if (u <= 0.0) {
        *out = *from;
        return;
    }
    if (u >= 1.0) {
        *out = *to;
        return;
    }
    s = u * u * (3.0 - 2.0 * u);
    out->ax = from->ax + (to->ax - from->ax) * s;
    out->ay = from->ay + (to->ay - from->ay) * s;
    out->px = from->px + (to->px - from->px) * s;
    out->py = from->py + (to->py - from->py) * s;
    /* Equal ends skip the turn and the power; the result is the same. */
    out->rot = from->rot == to->rot
                   ? from->rot
                   : from->rot + (turnBetween(from->rot, to->rot) * s);
    out->zoom = from->zoom == to->zoom
                    ? from->zoom
                    : from->zoom * pow(to->zoom / from->zoom, s);
}

void GraphPoseMatrix(const graph_pose_t *p, float *m) {
    double c = p->zoom;
    double s = 0.0;

    /* An unrotated layer needs no trigonometry: cos 0 is 1 and sin 0 is 0. */
    if (p->rot != 0.0) {
        double r = p->rot * DEG_TO_RAD;
        c = cos(r) * p->zoom;
        s = sin(r) * p->zoom;
    }
    /* x' = ax + c (x - px) - s (y - py); y' = ay + s (x - px) + c (y - py) */
    m[0] = (float)c;
    m[1] = (float)s;
    m[2] = (float)-s;
    m[3] = (float)c;
    m[4] = (float)(p->ax - (c * p->px - s * p->py));
    m[5] = (float)(p->ay - (s * p->px + c * p->py));
}
