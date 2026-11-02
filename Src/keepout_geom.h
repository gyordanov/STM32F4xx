/*
  keepout_geom.h - pure segment-vs-box geometry for the keep-out zone plugin.

  No grblHAL dependencies so it can be unit tested on the host.
  All coordinates are machine coordinates (G53) in mm, XYZ only.

  Part of grblHAL - Public domain.
*/

#ifndef _KEEPOUT_GEOM_H_
#define _KEEPOUT_GEOM_H_

#include <stdbool.h>
#include <math.h>

// Escape moves may lose this much Z to step quantisation of the planner position.
#define KO_Z_ESCAPE_TOL 0.002f

typedef struct {
    float min[3];
    float max[3];
} ko_box_t;

#define KO_ANY_LO       -100000.0f
#define KO_ANY_HI        100000.0f
#define KO_BELOW_Z0      -0.01f     // travelling exactly at the tower zone top Z stays legal

// Tower zone settings: X min, X max, Y min, Y max, top Z. Dock zone settings: X min, X max, Y min, Y max, all Z.
// Index 3 of each is the Y max that tool-change mode replaces.
#define KO_TOWER_ZONE_N 5
#define KO_DOCK_ZONE_N  4
#define KO_ZONE_COORD_MAX 10000.0f

static inline bool ko_zone_coord_ok (float v)
{
    return v >= -KO_ZONE_COORD_MAX && v <= KO_ZONE_COORD_MAX;
}

static inline bool ko_zone_range_ok (float lo, float hi)
{
    return ko_zone_coord_ok(lo) && ko_zone_coord_ok(hi) && lo < hi;
}

// Builds zones[0] towers and zones[1] dock; on an invalid box returns false and leaves zones untouched.
static inline bool ko_zones_from_settings (const float tower[KO_TOWER_ZONE_N], const float dock[KO_DOCK_ZONE_N], ko_box_t zones[2])
{
    if(!(ko_zone_range_ok(tower[0], tower[1]) && ko_zone_range_ok(tower[2], tower[3]) &&
          ko_zone_coord_ok(tower[4]) &&
           ko_zone_range_ok(dock[0], dock[1]) && ko_zone_range_ok(dock[2], dock[3])))
        return false;

    zones[0] = (ko_box_t){ .min = { tower[0], tower[2], KO_ANY_LO }, .max = { tower[1], tower[3], tower[4] + KO_BELOW_Z0 } };
    zones[1] = (ko_box_t){ .min = { dock[0], dock[2], KO_ANY_LO }, .max = { dock[1], dock[3], KO_ANY_HI } };

    return true;
}

// Tool-change boxes: the job zones with Y max cut back to the physical tower and dock bodies.
static inline bool ko_tc_zones_from_settings (const float tower[KO_TOWER_ZONE_N], const float dock[KO_DOCK_ZONE_N],
                                              float tower_body_y_max, float dock_body_y_max, ko_box_t zones[2])
{
    float t[KO_TOWER_ZONE_N], d[KO_DOCK_ZONE_N];

    for(int i = 0; i < KO_TOWER_ZONE_N; i++)
        t[i] = tower[i];
    for(int i = 0; i < KO_DOCK_ZONE_N; i++)
        d[i] = dock[i];
    t[3] = tower_body_y_max;
    d[3] = dock_body_y_max;

    return ko_zones_from_settings(t, d, zones);
}

static inline bool ko_point_in_box (const float p[3], const ko_box_t *b)
{
    for(int i = 0; i < 3; i++) {
        if(p[i] < b->min[i] || p[i] > b->max[i])
            return false;
    }
    return true;
}

// Slab test against the box grown by inflate[axis]; boundaries count as inside.
// Returns the entry parameter t in [0,1], or -1.0f if the segment misses the box.
static inline float ko_segment_enter_t (const float s[3], const float e[3], const ko_box_t *b, const float inflate[3])
{
    float t0 = 0.0f, t1 = 1.0f;

    for(int i = 0; i < 3; i++) {
        float d = e[i] - s[i];
        float lo = b->min[i] - inflate[i], hi = b->max[i] + inflate[i];
        if(d > -1e-9f && d < 1e-9f) {
            if(s[i] < lo || s[i] > hi)
                return -1.0f;
        } else {
            float ta = (lo - s[i]) / d, tb = (hi - s[i]) / d;
            if(ta > tb) {
                float tmp = ta; ta = tb; tb = tmp;
            }
            if(ta > t0)
                t0 = ta;
            if(tb < t1)
                t1 = tb;
            if(t0 > t1)
                return -1.0f;
        }
    }

    return t0;
}

// Earliest t in [0,1] at which segment s->e becomes illegal, or -1.0f if it is legal.
// A segment starting inside a zone may leave it as long as Z does not decrease;
// zones are judged independently, so an escape must still not cross another zone.
static inline float ko_segment_violation_t (const float s[3], const float e[3], const ko_box_t *zones, int n_zones,
                                            const float inflate[3], int *zone_hit)
{
    float first = -1.0f;

    for(int z = 0; z < n_zones; z++) {
        float t;
        if(ko_point_in_box(s, &zones[z]))
            t = e[2] < s[2] - KO_Z_ESCAPE_TOL ? 0.0f : -1.0f;
        else
            t = ko_segment_enter_t(s, e, &zones[z], inflate);
        if(t >= 0.0f && (first < 0.0f || t < first)) {
            first = t;
            if(zone_hit)
                *zone_hit = z;
        }
    }

    return first;
}

#ifndef KO_ARC_SAGITTA
#define KO_ARC_SAGITTA 0.01f
#endif
#ifndef KO_ARC_MAX_CHORDS
#define KO_ARC_MAX_CHORDS 256
#endif

// Arc from s to e around (cx, cy) in plane (a0, a1), linear axis lin, signed angular travel in radians.
// The arc is tested as chords against zones grown by the chord sagitta plus extra_inflate (the
// arc tolerance of the motion planner's own chords). An arc starting inside a zone may only leave
// it as a G17 arc that does not lower Z.
static inline bool ko_arc_allowed (const float s[3], const float e[3], float cx, float cy, float radius,
                                   int a0, int a1, int lin, float travel,
                                   const ko_box_t *zones, int n_zones, float extra_inflate, int *zone_hit)
{
    unsigned start_inside = 0;

    for(int z = 0; z < n_zones && z < 32; z++) {
        if(ko_point_in_box(s, &zones[z])) {
            if(lin != 2 || e[2] < s[2] - KO_Z_ESCAPE_TOL) {
                if(zone_hit)
                    *zone_hit = z;
                return false;
            }
            start_inside |= 1u << z;
        }
    }

    float abs_travel = fabsf(travel);
    float max_step = radius > KO_ARC_SAGITTA ? 2.0f * acosf(1.0f - KO_ARC_SAGITTA / radius) : 1.5707963f;
    int n = (int)ceilf(abs_travel / max_step);

    if(n < 1)
        n = 1;
    if(n > KO_ARC_MAX_CHORDS)
        n = KO_ARC_MAX_CHORDS;

    float inflate[3];
    inflate[a0] = inflate[a1] = radius * (1.0f - cosf(abs_travel / (2.0f * (float)n))) + extra_inflate;
    inflate[lin] = fabsf(e[lin] - s[lin]) / (float)n;

    float angle0 = atan2f(s[a1] - cy, s[a0] - cx);
    float p0[3] = { s[0], s[1], s[2] }, p1[3];

    for(int i = 1; i <= n; i++) {
        if(i == n) {
            p1[0] = e[0]; p1[1] = e[1]; p1[2] = e[2];
        } else {
            float f = (float)i / (float)n, th = angle0 + travel * f;
            p1[a0] = cx + radius * cosf(th);
            p1[a1] = cy + radius * sinf(th);
            p1[lin] = s[lin] + (e[lin] - s[lin]) * f;
        }
        for(int z = 0; z < n_zones; z++) {
            if(!(z < 32 && (start_inside & (1u << z))) && ko_segment_enter_t(p0, p1, &zones[z], inflate) >= 0.0f) {
                if(zone_hit)
                    *zone_hit = z;
                return false;
            }
        }
        p0[0] = p1[0]; p0[1] = p1[1]; p0[2] = p1[2];
    }

    return true;
}

#endif
