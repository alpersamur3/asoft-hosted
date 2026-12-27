// OneiOS: a pointer (xnuhost's mouse=1), appended to the staged DroidVMVirtioInput.c. A mouse or trackpad that the
// host keeps the cursor of: absolute positions on ABS_RX and ABS_RY (not ABS_X/Y, so that a transport without this
// leaves the device alone), BTN_LEFT, BTN_RIGHT and BTN_MIDDLE, REL_WHEEL. Each of its frames goes to the sink a HID
// device registers (native_pointer_set_sink; ASoftwareMacHid.cpp's absolute pointer): x and y 0..32767 across and down
// the screen, the buttons as HID's (1 left, 2 right, 4 middle) and the wheel's steps since the last frame.
// With a second display (a monitor) the device also says REL_X and REL_Y: the cursor is then the guest's, and the frames go to the
// relative sink (native_pointer_set_relative_sink) with the motion since the last frame, when a HID device registered one.
enum { ASOFT_EV_REL = 2, ASOFT_ABS_RX = 3, ASOFT_ABS_RY = 4, ASOFT_REL_X = 0, ASOFT_REL_Y = 1, ASOFT_REL_WHEEL = 8,
       ASOFT_POINTER_RANGE = 32767 };

static struct {
    int32_t min_x, span_x, min_y, span_y, x, y, wheel, dx, dy;
    uint8_t buttons, relative;
} asoft_pointers[DROIDVM_INPUT_DEVICES];
static void (*asoft_pointer_sink)(void *, int32_t, int32_t, uint8_t, int8_t);
static void *asoft_pointer_sink_context;
volatile uint64_t asoft_pointer_reports, asoft_pointer_relative_reports;
static void (*asoft_relative_sink)(void *, int32_t, int32_t, uint8_t, int8_t);
static void *asoft_relative_sink_context;
static int asoft_pointer_has_relative;

// Whether a pointer device found by the transport's start says relative motion.
int native_pointer_relative(void) { return asoft_pointer_has_relative; }

void native_pointer_set_relative_sink(void (*sink)(void *, int32_t, int32_t, uint8_t, int8_t), void *context) {
    asoft_relative_sink_context = context;
    __atomic_store_n(&asoft_relative_sink, sink, __ATOMIC_RELEASE);
}

void native_pointer_set_sink(void (*sink)(void *, int32_t, int32_t, uint8_t, int8_t), void *context) {
    asoft_pointer_sink_context = context;
    __atomic_store_n(&asoft_pointer_sink, sink, __ATOMIC_RELEASE);
}

static bool asoft_is_pointer(struct droidvm_input *d, const uint8_t *abs, unsigned nabs, const uint8_t *keys,
                              unsigned nkeys) {
    uint8_t rel[4] = {0};
    unsigned nrel = input_config(d, CFG_EV_BITS, ASOFT_EV_REL, rel, sizeof(rel));
    if (input_bit(abs, nabs, ABS_X) || !input_bit(abs, nabs, ASOFT_ABS_RX) || !input_bit(abs, nabs, ASOFT_ABS_RY) ||
        !input_bit(keys, nkeys, BTN_LEFT) || !input_bit(rel, nrel, ASOFT_REL_WHEEL))
        return false;
    if (!input_axis(d, ASOFT_ABS_RX, &asoft_pointers[d->index].min_x, &asoft_pointers[d->index].span_x) ||
        !input_axis(d, ASOFT_ABS_RY, &asoft_pointers[d->index].min_y, &asoft_pointers[d->index].span_y))
        return false;
    asoft_pointers[d->index].relative = input_bit(rel, nrel, ASOFT_REL_X) && input_bit(rel, nrel, ASOFT_REL_Y);
    if (asoft_pointers[d->index].relative) asoft_pointer_has_relative = 1;
    return true;
}

static bool asoft_pointer_event(struct droidvm_input *d, const struct droidvm_input_event *e) {
    if (e->type == EV_ABS && e->code == ASOFT_ABS_RX) asoft_pointers[d->index].x = e->value;
    else if (e->type == EV_ABS && e->code == ASOFT_ABS_RY) asoft_pointers[d->index].y = e->value;
    else if (e->type == EV_KEY && e->code >= BTN_LEFT && e->code < BTN_LEFT + 3) {
        uint8_t bit = (uint8_t)(1u << (e->code - BTN_LEFT));
        uint8_t held = asoft_pointers[d->index].buttons;
        asoft_pointers[d->index].buttons = e->value ? (uint8_t)(held | bit) : (uint8_t)(held & ~bit);
    } else if (e->type == ASOFT_EV_REL && e->code == ASOFT_REL_WHEEL) {
        asoft_pointers[d->index].wheel += e->value;
    } else if (e->type == ASOFT_EV_REL && e->code == ASOFT_REL_X) {
        asoft_pointers[d->index].dx += e->value;
    } else if (e->type == ASOFT_EV_REL && e->code == ASOFT_REL_Y) {
        asoft_pointers[d->index].dy += e->value;
    }
    return false;
}

// A device's value on 0..ASOFT_POINTER_RANGE (span is the count of its values).
static int32_t asoft_pointer_scale(int32_t value, int32_t min, int32_t span) {
    if (span <= 1) return 0;
    int64_t scaled = ((int64_t)value - min) * ASOFT_POINTER_RANGE / (span - 1);
    return scaled < 0 ? 0 : scaled > ASOFT_POINTER_RANGE ? ASOFT_POINTER_RANGE : (int32_t)scaled;
}

static void asoft_pointer_publish(struct droidvm_input *d) {
    void (*sink)(void *, int32_t, int32_t, uint8_t, int8_t) = __atomic_load_n(&asoft_pointer_sink, __ATOMIC_ACQUIRE);
    void (*relative)(void *, int32_t, int32_t, uint8_t, int8_t) = __atomic_load_n(&asoft_relative_sink, __ATOMIC_ACQUIRE);
    int32_t wheel = asoft_pointers[d->index].wheel, dx = asoft_pointers[d->index].dx, dy = asoft_pointers[d->index].dy;
    asoft_pointers[d->index].wheel = asoft_pointers[d->index].dx = asoft_pointers[d->index].dy = 0;
    wheel = wheel < -127 ? -127 : wheel > 127 ? 127 : wheel;
    if (relative && asoft_pointers[d->index].relative) {
        relative(asoft_relative_sink_context, dx, dy, asoft_pointers[d->index].buttons, (int8_t)wheel);
        asoft_pointer_relative_reports = asoft_pointer_relative_reports + 1;
        return;
    }
    if (!sink) return;
    sink(asoft_pointer_sink_context,
         asoft_pointer_scale(asoft_pointers[d->index].x, asoft_pointers[d->index].min_x, asoft_pointers[d->index].span_x),
         asoft_pointer_scale(asoft_pointers[d->index].y, asoft_pointers[d->index].min_y, asoft_pointers[d->index].span_y),
         asoft_pointers[d->index].buttons, (int8_t)wheel);
    asoft_pointer_reports = asoft_pointer_reports + 1;
}
