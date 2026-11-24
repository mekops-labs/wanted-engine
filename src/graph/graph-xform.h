/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A layer transform as written: decimals held as integers scaled by 10,000. */
#define GRAPH_XF_SCALE 10000

typedef struct graph_xf_t {
    int64_t ax, ay, px, py;
    int64_t rot; /* 0 to 360 degrees, exclusive */
    int64_t zoom;
    int64_t vx, vy, vrot;
    uint16_t ease; /* milliseconds */
} graph_xf_t;

/* A transform at one instant, in plain units. */
typedef struct graph_pose_t {
    double ax, ay, px, py;
    double rot; /* degrees clockwise */
    double zoom;
} graph_pose_t;

/* The default transform: identity, no velocity. */
void GraphXfDefault(graph_xf_t *x);

/* Parse the ten-field `xform` text. 0, or -EINVAL with `*x` unchanged. */
int GraphXfParse(graph_xf_t *x, const char *text, size_t len);

/* Format as the `xform` line, with a trailing newline. Returns the length. */
size_t GraphXfFormat(const graph_xf_t *x, char *out, size_t cap);

/* The pose `dt` seconds after the transform became current, extrapolating
 * along its velocity. */
void GraphXfPose(const graph_xf_t *x, double dt, graph_pose_t *out);

/* The pose `u` of the way (0 to 1) from `from` to `to`, on an ease-in-out
 * curve: a, q and rot linear, zoom geometric, rotation the short way. */
void GraphPoseEase(const graph_pose_t *from, const graph_pose_t *to, double u,
                   graph_pose_t *out);

/* The pose as a layer-pixel to screen-pixel map, `m[0..5]` = a b c d e f. */
void GraphPoseMatrix(const graph_pose_t *p, float *m);

/* Parse a non-negative or signed decimal, optional '.', scaled by
 * GRAPH_XF_SCALE, with at most `intDigits` before and `fracDigits` after the
 * point. */
bool GraphParseDecimal(const char *s, size_t len, int intDigits, int fracDigits,
                       int64_t *out);
