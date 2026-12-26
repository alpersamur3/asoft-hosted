// SPDX-License-Identifier: MIT
// OneiOS: the hovering pointer's decisions and report queue (OneiOSPointerDevice.cpp includes it; test_pointer.c tests it
// on the host). No kernel calls here; the caller holds the lock.
//
// Boot argument asoft-hid-pointer:
//   0  no pointer device (the transport leaves xnuhost's mouse alone)
//   1  published at the first motion, button or wheel step
//   2  published with the other devices, at the start
// Without the argument: 0, on visionOS too: with a mouse present visionOS makes its windows follow the user (seen on a
// phone).
//
// visionOS takes a RELATIVE mouse (README.md, "The pointer"), xnuhost gives a position. The report's motion is the change
// of that position, in mouse counts: the whole range across is 1920 counts, down 1080 (the frame's pixels), and the
// remainder of each division is kept. The position is only a carrier: whoever sends it may bring it back to the middle
// before it reaches an edge, and a step of more than a quarter of the range is such a move, not motion.
// BTN_MIDDLE is not a button here: while it is held the wheel's steps are horizontal (xnuhost's device has no REL_HWHEEL).
enum { ONEIOS_POINTER_OFF = 0, ONEIOS_POINTER_AT_FIRST_EVENT = 1, ONEIOS_POINTER_AT_START = 2 };

#define ONEIOS_POINTER_RANGE 32767
#define ONEIOS_POINTER_JUMP 8192
#define ONEIOS_POINTER_COUNTS_X 1920
#define ONEIOS_POINTER_COUNTS_Y 1080
// buttons, X (16 bits), Y (16 bits), wheel, pan.
#define ONEIOS_POINTER_REPORT 7u
#define ONEIOS_POINTER_QUEUE 32u

static unsigned oneios_pointer_mode(bool given, uint32_t value, bool visionos) {
    if (given && value <= ONEIOS_POINTER_AT_START) return value;
    (void)visionos;
    return ONEIOS_POINTER_OFF;
}

struct oneios_pointer_step {
    int32_t dx, dy, wheel, pan;
    uint8_t buttons;
    bool edge;                   // the buttons changed with this step: later motion is not merged into it
};

struct oneios_pointer_queue {
    bool wanted;                 // the device is to be there
    int32_t x, y;                // the last position
    int32_t rest_x, rest_y;      // the remainders of the division to counts
    uint8_t buttons;             // the last buttons
    unsigned head, count;
    uint32_t merged, moved_back; // steps merged into the newest; positions taken as a move back, not as motion
    struct oneios_pointer_step step[ONEIOS_POINTER_QUEUE];
};

static void oneios_pointer_queue_init(struct oneios_pointer_queue *q, unsigned mode) {
    memset(q, 0, sizeof(*q));
    q->x = q->y = ONEIOS_POINTER_RANGE / 2;          // xnuhost starts its position in the middle
    q->wanted = mode == ONEIOS_POINTER_AT_START;
}

// A frame from the transport: true when it says something (and was kept).
static bool oneios_pointer_push(struct oneios_pointer_queue *q, int32_t x, int32_t y, uint8_t buttons, int32_t wheel) {
    int32_t across = x - q->x, down = y - q->y;
    q->x = x;
    q->y = y;
    if (across > ONEIOS_POINTER_JUMP || across < -ONEIOS_POINTER_JUMP || down > ONEIOS_POINTER_JUMP || down < -ONEIOS_POINTER_JUMP) {
        across = down = 0;
        q->moved_back++;
    }
    const int32_t nx = across * ONEIOS_POINTER_COUNTS_X + q->rest_x, ny = down * ONEIOS_POINTER_COUNTS_Y + q->rest_y;
    struct oneios_pointer_step s = {nx / ONEIOS_POINTER_RANGE, ny / ONEIOS_POINTER_RANGE, 0, 0, (uint8_t)(buttons & 3), false};
    q->rest_x = nx - s.dx * ONEIOS_POINTER_RANGE;
    q->rest_y = ny - s.dy * ONEIOS_POINTER_RANGE;
    if (buttons & 4) s.pan = wheel;
    else s.wheel = wheel;
    s.edge = s.buttons != q->buttons;
    if (!s.edge && !s.dx && !s.dy && !s.wheel && !s.pan) return false;
    q->buttons = s.buttons;
    q->wanted = true;
    if (q->count) {
        struct oneios_pointer_step *last = &q->step[(q->head + q->count - 1) % ONEIOS_POINTER_QUEUE];
        // Motion on top of motion adds up (the newest position wins); a full queue takes anything, so the last state
        // of the buttons is never lost.
        if ((!s.edge && !last->edge) || q->count == ONEIOS_POINTER_QUEUE) {
            last->dx += s.dx;
            last->dy += s.dy;
            last->wheel += s.wheel;
            last->pan += s.pan;
            last->buttons = s.buttons;
            last->edge = last->edge || s.edge;
            q->merged++;
            return true;
        }
    }
    q->step[(q->head + q->count) % ONEIOS_POINTER_QUEUE] = s;
    q->count++;
    return true;
}

static int32_t oneios_pointer_take(int32_t *left, int32_t limit) {
    const int32_t v = *left > limit ? limit : *left < -limit ? -limit : *left;
    *left -= v;
    return v;
}

// The next report; a step larger than a report holds stays at the head for the rest.
static bool oneios_pointer_pop(struct oneios_pointer_queue *q, uint8_t *report) {
    if (!q->count) return false;
    struct oneios_pointer_step *s = &q->step[q->head];
    const int32_t dx = oneios_pointer_take(&s->dx, 32767), dy = oneios_pointer_take(&s->dy, 32767);
    const int32_t wheel = oneios_pointer_take(&s->wheel, 127), pan = oneios_pointer_take(&s->pan, 127);
    report[0] = s->buttons;
    report[1] = (uint8_t)dx;
    report[2] = (uint8_t)((uint32_t)dx >> 8);
    report[3] = (uint8_t)dy;
    report[4] = (uint8_t)((uint32_t)dy >> 8);
    report[5] = (uint8_t)wheel;
    report[6] = (uint8_t)pan;
    if (!s->dx && !s->dy && !s->wheel && !s->pan) {
        q->head = (q->head + 1) % ONEIOS_POINTER_QUEUE;
        q->count--;
    }
    return true;
}
