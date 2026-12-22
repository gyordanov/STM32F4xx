/*
  keepout_home.h - moves Y clear of the keep-out zones before X is homed.

  No grblHAL dependencies so it can be unit tested on the host (test/keepout_home).
  Y homes to its low end. The switches at both ends share one input: a hit during a move is told apart by the
  direction of the move, one that is already pressed at the start only by a known position.

  Part of grblHAL - Public domain.
*/

#ifndef _KEEPOUT_HOME_H_
#define _KEEPOUT_HOME_H_

#include <stdbool.h>

#define KO_HOME_MARGIN      5.0f    // mm beyond the zones
#define KO_HOME_RELEASE_MAX 10.0f   // mm within which a pressed switch must release
#define KO_HOME_END_TOL     50.0f   // mm from the end of travel where the high end switch is believed

typedef enum {
    KO_HomeOk = 0,
    KO_HomeAmbiguous,   // switch pressed at the start, and the position does not say which one
    KO_HomeGlitch,      // switch input tripped during the move, but is not pressed
    KO_HomeStuck,       // switch does not release
    KO_HomeAborted      // reset or safety door, already reported
} ko_home_result_t;

typedef enum {
    KO_StopNever = 0,
    KO_StopPressed,
    KO_StopReleased
} ko_home_stop_t;

typedef struct {
    bool (*pressed)(void);
    // Relative Y move, stops early on the switch condition. Sets moved to the distance travelled; false if aborted.
    bool (*move)(float distance, ko_home_stop_t stop, float *moved);
} ko_home_io_t;

typedef struct {
    bool known;     // y is valid
    float y;        // machine position
    float clear;    // machine Y beyond all zones
    float travel;   // length of the Y axis
    float pulloff;  // homing pull-off distance
} ko_home_y_t;

// Moves off a pressed switch, direction is +1 or -1, and on by the pull-off distance.
static inline ko_home_result_t ko_home_release (const ko_home_io_t *io, float direction, float pulloff, float *moved)
{
    float d;

    if(!io->move(direction * KO_HOME_RELEASE_MAX, KO_StopReleased, moved))
        return KO_HomeAborted;

    if(io->pressed())
        return KO_HomeStuck;

    if(!io->move(direction * pulloff, KO_StopNever, &d))
        return KO_HomeAborted;

    *moved += d;

    return io->pressed() ? KO_HomeStuck : KO_HomeOk;
}

static inline ko_home_result_t ko_home_clear_y (const ko_home_io_t *io, const ko_home_y_t *p)
{
    ko_home_result_t result;
    float moved, distance = p->known ? p->clear - p->y : p->clear;

    if(io->pressed()) {

        if(p->known && p->y >= p->travel - KO_HOME_END_TOL)
            return ko_home_release(io, -1.0f, p->pulloff, &moved);

        if(!(p->known && p->y <= p->pulloff + KO_HOME_RELEASE_MAX))
            return KO_HomeAmbiguous;

        if((result = ko_home_release(io, 1.0f, p->pulloff, &moved)) != KO_HomeOk)
            return result;

        distance -= moved;
    }

    if(distance <= 0.0f)
        return KO_HomeOk;

    if(!io->move(distance, KO_StopPressed, &moved))
        return KO_HomeAborted;

    if(io->pressed())   // moving up, so this is the high end: Y is as far from the zones as it gets
        return ko_home_release(io, -1.0f, p->pulloff, &moved);

    return moved < distance - 0.1f ? KO_HomeGlitch : KO_HomeOk;
}

#endif
