// Runs ko_home_clear_y() against a simulated Y axis: switches at both ends on one input, hard stops behind them.
#include <stdio.h>
#include <math.h>
#include "keepout_home.h"

#define TRAVEL  843.0f
#define PULLOFF 2.0f
#define ZONES   100.0f
#define CLEAR   (ZONES + KO_HOME_MARGIN + PULLOFF)
#define STEP    0.05f
#define FRONT   (-PULLOFF)          // switch positions, machine coordinates
#define BACK    (TRAVEL + 1.0f)

static float y, lowest, highest, glitch_at;
static int stuck, abort_move, moves, failed, checks;

static bool pressed (void)
{
    return stuck || y <= FRONT || y >= BACK;
}

static bool move (float distance, ko_home_stop_t stop, float *moved)
{
    float start = y, dir = distance < 0.0f ? -1.0f : 1.0f;

    *moved = 0.0f;
    if(++moves == abort_move)
        return false;

    while(fabsf(y - start) < fabsf(distance)) {
        bool p = pressed() || (glitch_at > 0.0f && y >= glitch_at && y < glitch_at + STEP);
        if(stop != KO_StopNever && p == (stop == KO_StopPressed))
            break;
        y += dir * STEP;
        lowest = fminf(lowest, y);
        highest = fmaxf(highest, y);
    }
    *moved = fabsf(y - start);

    return true;
}

static const ko_home_io_t io = { pressed, move };

static ko_home_result_t run (float real, bool known, float reported)
{
    ko_home_y_t p = { known, reported, CLEAR, TRAVEL, PULLOFF };

    y = lowest = highest = real;
    moves = 0;

    return ko_home_clear_y(&io, &p);
}

#define CHECK(c) do { checks++; if(!(c)) { failed++; printf("FAIL line %d: %s (y %.2f, %d moves)\n", __LINE__, #c, y, moves); } } while(0)

int main (void)
{
    float s;

    // every start between the switches: ends clear of the zones, off the switch, and never runs past the back switch
    for(s = FRONT + STEP; s < BACK; s += 0.5f) {
        CHECK(run(s, false, 0.0f) == KO_HomeOk);
        CHECK(!pressed() && y >= ZONES + KO_HOME_MARGIN - 0.1f && highest <= BACK + STEP);
        CHECK(run(s, true, s) == KO_HomeOk);
        CHECK(!pressed() && y >= CLEAR - 0.1f && highest <= BACK + STEP);
        CHECK(s < CLEAR || (y == s && moves == 0));     // already behind the zones: stays
        CHECK(s >= CLEAR || y <= CLEAR + STEP);         // otherwise only as far as needed
    }

    // a switch already pressed at the start
    CHECK(run(BACK + 0.5f, false, 0.0f) == KO_HomeAmbiguous && moves == 0);
    CHECK(run(FRONT - 0.5f, false, 0.0f) == KO_HomeAmbiguous && moves == 0);
    CHECK(run(BACK + 0.5f, true, 400.0f) == KO_HomeAmbiguous && moves == 0);
    CHECK(run(BACK + 0.5f, true, 60.0f) == KO_HomeAmbiguous && moves == 0);
    CHECK(run(BACK + 0.5f, true, BACK) == KO_HomeOk && !pressed() && y > TRAVEL - 5.0f && highest <= BACK + 0.5f);
    CHECK(run(FRONT - 0.5f, true, 0.0f) == KO_HomeOk && !pressed() && y > ZONES && lowest >= FRONT - 0.5f);

    // position believed known but wrong: the back switch still stops it
    CHECK(run(BACK - 20.0f, true, 10.0f) == KO_HomeOk && !pressed() && highest <= BACK + STEP);

    // noise must not pass for the back switch, a switch that stays on must not be driven on
    glitch_at = 50.0f;
    CHECK(run(10.0f, false, 0.0f) == KO_HomeGlitch);
    glitch_at = 0.0f;
    stuck = 1;
    CHECK(run(0.0f, true, 0.0f) == KO_HomeStuck && highest <= KO_HOME_RELEASE_MAX + STEP);
    CHECK(run(BACK, true, BACK) == KO_HomeStuck);
    stuck = 0;

    // reset during any of the moves
    abort_move = 1; CHECK(run(10.0f, false, 0.0f) == KO_HomeAborted && moves == 1);
    abort_move = 2; CHECK(run(BACK - 20.0f, false, 0.0f) == KO_HomeAborted && moves == 2);
    abort_move = 3; CHECK(run(BACK - 20.0f, false, 0.0f) == KO_HomeAborted && moves == 3);
    abort_move = 0;

    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
