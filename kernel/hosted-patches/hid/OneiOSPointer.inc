// SPDX-License-Identifier: MIT
// OneiOS: xnuhost's pointer ("OneiOS mouse", mouse=1), appended to the staged DroidVMVirtioInput.c. Absolute positions on
// ABS_RX and ABS_RY (not ABS_X/Y, so that a transport without this leaves the device alone), BTN_LEFT, BTN_RIGHT,
// BTN_MIDDLE and REL_WHEEL. Each of its frames goes to the sink the HID device registers (oneios_pointer_set_sink,
// OneiOSPointerDevice.cpp): x and y 0..32767, the buttons (1 left, 2 right, 4 middle) and the wheel's steps since the last
// frame. The device is taken only when oneios_pointer_wanted is set (visionOS, or asoft-hid-pointer): a device that is
// taken gets buffers, xnuhost then writes <session>/mouse, and the app drives the guest's own pointer with it.
// After the macOS line's ASoftwarePointer.inc.
enum { ONEIOS_EV_REL = 2, ONEIOS_ABS_RX = 3, ONEIOS_ABS_RY = 4, ONEIOS_REL_WHEEL = 8 };

static struct {
    int32_t min_x, span_x, min_y, span_y, x, y, wheel;
    uint8_t buttons;
} oneios_pointers[DROIDVM_INPUT_DEVICES];
static void (*oneios_pointer_sink)(void *, int32_t, int32_t, uint8_t, int32_t);
static void *oneios_pointer_sink_context;

void oneios_pointer_set_sink(void (*sink)(void *, int32_t, int32_t, uint8_t, int32_t), void *context) {
    oneios_pointer_sink_context = context;
    __atomic_store_n(&oneios_pointer_sink, sink, __ATOMIC_RELEASE);
}

static bool oneios_is_pointer(struct droidvm_input *d, const uint8_t *abs, unsigned nabs, const uint8_t *keys,
                              unsigned nkeys) {
    uint8_t rel[4] = {0};
    if (!oneios_pointer_wanted) return false;
    unsigned nrel = input_config(d, CFG_EV_BITS, ONEIOS_EV_REL, rel, sizeof(rel));
    if (input_bit(abs, nabs, ABS_X) || !input_bit(abs, nabs, ONEIOS_ABS_RX) || !input_bit(abs, nabs, ONEIOS_ABS_RY) ||
        !input_bit(keys, nkeys, BTN_LEFT) || !input_bit(rel, nrel, ONEIOS_REL_WHEEL))
        return false;
    if (!input_axis(d, ONEIOS_ABS_RX, &oneios_pointers[d->index].min_x, &oneios_pointers[d->index].span_x) ||
        !input_axis(d, ONEIOS_ABS_RY, &oneios_pointers[d->index].min_y, &oneios_pointers[d->index].span_y))
        return false;
    oneios_pointer_found = 1;
    return true;
}

static bool oneios_pointer_event(struct droidvm_input *d, const struct droidvm_input_event *e) {
    if (e->type == EV_ABS && e->code == ONEIOS_ABS_RX) oneios_pointers[d->index].x = e->value;
    else if (e->type == EV_ABS && e->code == ONEIOS_ABS_RY) oneios_pointers[d->index].y = e->value;
    else if (e->type == EV_KEY && e->code >= BTN_LEFT && e->code < BTN_LEFT + 3) {
        uint8_t bit = (uint8_t)(1u << (e->code - BTN_LEFT));
        uint8_t held = oneios_pointers[d->index].buttons;
        oneios_pointers[d->index].buttons = e->value ? (uint8_t)(held | bit) : (uint8_t)(held & ~bit);
    } else if (e->type == ONEIOS_EV_REL && e->code == ONEIOS_REL_WHEEL) {
        oneios_pointers[d->index].wheel += e->value;
    }
    return false;
}

// A device's value on 0..32767 (span is the count of its values).
static int32_t oneios_pointer_scale(int32_t value, int32_t min, int32_t span) {
    if (span <= 1) return 0;
    int64_t scaled = ((int64_t)value - min) * 32767 / (span - 1);
    return scaled < 0 ? 0 : scaled > 32767 ? 32767 : (int32_t)scaled;
}

static void oneios_pointer_publish(struct droidvm_input *d) {
    void (*sink)(void *, int32_t, int32_t, uint8_t, int32_t) = __atomic_load_n(&oneios_pointer_sink, __ATOMIC_ACQUIRE);
    int32_t wheel = oneios_pointers[d->index].wheel;
    oneios_pointers[d->index].wheel = 0;
    if (!sink) return;
    sink(oneios_pointer_sink_context,
         oneios_pointer_scale(oneios_pointers[d->index].x, oneios_pointers[d->index].min_x, oneios_pointers[d->index].span_x),
         oneios_pointer_scale(oneios_pointers[d->index].y, oneios_pointers[d->index].min_y, oneios_pointers[d->index].span_y),
         oneios_pointers[d->index].buttons, wheel);
}
