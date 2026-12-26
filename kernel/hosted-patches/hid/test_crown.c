// SPDX-License-Identifier: MIT
// Host test of ASoftwarePointer.inc as the watch's crown uses it, with the transport's parts the file uses stubbed
// (DroidVMVirtioInput.c: the device records, input_config and input_bit over a made-up configuration space, the
// device tree and the boot arguments). The device configurations are xnuhost's (runtime/xnuhost/src/virtio_input.c):
//   "OneiOS touchscreen"  INPUT_PROP_DIRECT, ABS_MT_POSITION_X/Y, the side keys and BTN_TOUCH
//   "OneiOS mouse"        no properties, ABS_RX/ABS_RY 0..32767, BTN_LEFT/RIGHT/MIDDLE, REL_WHEEL (and REL_X/REL_Y when a
//                         second display or the trackpad asks for relative motion)
// What is checked:
//   - the gate: the pointer is taken on a watch (the device tree's model starts with "Watch"), with asoft-hid-crown=1, and
//     never on an iPhone or with asoft-hid-crown=0, whatever the host's devices are (so the iOS 27 and iOS 16 kernels
//     leave a mouse=1 device as it was);
//   - the identification by what a device says it has (REL_WHEEL, BTN_LEFT, ABS_RX/RY), not by its number: the touch
//     screen is never taken, the mouse is, whichever input-N it is;
//   - the frames: the wheel's steps are summed up to the frame's end and clamped to a signed byte, the buttons and the
//     position are the sink's to ignore (the crown does), and the pointer's own present test.
//   cc -std=c11 -Wall -Wextra -Werror test_crown.c -o /tmp/t && /tmp/t
#define _GNU_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define DROIDVM_INPUT_DEVICES 8
enum { EV_SYN = 0, EV_KEY = 1, EV_ABS = 3 };
enum { ABS_X = 0, ABS_MT_POSITION_X = 0x35, ABS_MT_POSITION_Y = 0x36, BTN_LEFT = 0x110, BTN_TOUCH = 0x14a };
enum { CFG_EV_BITS = 0x11 };
enum { kSuccess = 0 };
typedef int DTEntry;

struct droidvm_input { unsigned kind, index; };
struct droidvm_input_event { uint16_t type, code; int32_t value; };
static struct droidvm_input droidvm_inputs[DROIDVM_INPUT_DEVICES];
static unsigned droidvm_input_count;
#define ASOFT_KIND_POINTER_HOVER 7

// ---- the boot arguments and the device tree ---------------------------------------------------------------------
static int arg_crown = -1;          // -1: not given
static const char *tree_model;
static bool PE_parse_boot_argn(const char *name, void *value, size_t size) {
    if (strcmp(name, "asoft-hid-crown") || arg_crown < 0 || size != sizeof(uint32_t)) return false;
    *(uint32_t *)value = (uint32_t)arg_crown;
    return true;
}
static int SecureDTLookupEntry(void *from, const char *path, DTEntry *entry) { (void)from; (void)entry; return strcmp(path, "/") ? 1 : kSuccess; }
static int SecureDTGetProperty(DTEntry entry, const char *name, const void **value, unsigned int *size) {
    (void)entry;
    if (strcmp(name, "model") || !tree_model) return 1;
    *value = tree_model;
    *size = (unsigned)strlen(tree_model) + 1;
    return kSuccess;
}

// ---- the configuration space of the two devices -----------------------------------------------------------------
static bool relative_pointer;
static bool input_bit(const uint8_t *bits, unsigned size, unsigned bit) { return bit / 8 < size && (bits[bit / 8] >> (bit % 8) & 1); }
static unsigned input_config(const struct droidvm_input *d, uint8_t select, uint8_t subsel, uint8_t *out, unsigned max) {
    (void)select;
    memset(out, 0, max);
    const bool mouse = d->index != 0;      // device 0 is the touch screen, the others the pointer: any order would do
    if (mouse && subsel == EV_KEY) { out[0x110 / 8] = 0x07; return 0x110 / 8 + 1; }
    if (mouse && subsel == 2) { out[0] = relative_pointer ? 0x03 : 0; out[1] = 1; return 2; }
    if (mouse && subsel == EV_ABS) { out[0] = 0x18; return 1; }                     // ABS_RX, ABS_RY
    if (!mouse && subsel == EV_ABS) { out[0x35 / 8] |= 1 << (0x35 % 8); out[0x36 / 8] |= 1 << (0x36 % 8); return 0x36 / 8 + 1; }
    if (!mouse && subsel == EV_KEY) { out[0x14a / 8] |= 1 << (0x14a % 8); return 0x14a / 8 + 1; }
    return 0;
}
static bool input_axis(const struct droidvm_input *d, uint8_t axis, int32_t *min, int32_t *span) {
    (void)d; (void)axis;
    *min = 0;
    *span = 32768;
    return true;
}

#include "ASoftwarePointer.inc"

// ---- the sink -----------------------------------------------------------------------------------------------------
struct seen { unsigned calls; int32_t x, y; uint8_t buttons; int8_t wheel; };
static struct seen seen;
static void sink(void *context, int32_t x, int32_t y, uint8_t buttons, int8_t wheel) {
    if (context != &seen) { puts("FAIL: the sink's context"); exit(1); }
    seen = (struct seen){ seen.calls + 1, x, y, buttons, wheel };
}
static void ev(struct droidvm_input *d, uint16_t type, uint16_t code, int32_t value) {
    struct droidvm_input_event e = { type, code, value };
    if (asoft_pointer_event(d, &e)) { puts("FAIL: a pointer event ends a frame"); exit(1); }
}

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL: %s\n", what); failures++; } } while (0)

// One guest, in a process of its own: the gate is read once.
static int guest(const char *model, int crown_arg, bool relative, bool pointer_first) {
    tree_model = model;
    arg_crown = crown_arg;
    relative_pointer = relative;
    const bool wanted = asoft_crown_wanted();
    // The two devices, in either order (/arm-io/input-0 is the touch screen's today; the test does not rely on it).
    struct droidvm_input *touch = &droidvm_inputs[pointer_first ? 1 : 0], *mouse = &droidvm_inputs[pointer_first ? 0 : 1];
    touch->index = 0;
    mouse->index = 1;
    uint8_t abs[16] = {0}, keys[64] = {0};
    unsigned nabs = input_config(mouse, 0, EV_ABS, abs, sizeof(abs)), nkeys = input_config(mouse, 0, EV_KEY, keys, sizeof(keys));
    const bool took_mouse = asoft_is_pointer(mouse, abs, nabs, keys, nkeys);
    nabs = input_config(touch, 0, EV_ABS, abs, sizeof(abs));
    nkeys = input_config(touch, 0, EV_KEY, keys, sizeof(keys));
    const bool took_touch = asoft_is_pointer(touch, abs, nabs, keys, nkeys);
    CHECK(!took_touch, "the touch screen is never taken as the pointer");
    CHECK(took_mouse == wanted, "the mouse is taken exactly where the crown is wanted");
    if (!wanted) {
        droidvm_input_count = 2;
        CHECK(!asoft_pointer_present(), "no pointer where none is wanted");
        return failures ? 1 : (took_mouse ? 1 : 10);       // 10: not wanted, as it should be
    }
    mouse->kind = ASOFT_KIND_POINTER_HOVER;
    droidvm_input_count = 2;
    CHECK(asoft_pointer_present(), "a taken pointer is present");
    CHECK(native_pointer_relative() == relative, "relative motion is what the device says");

    native_pointer_set_sink(sink, &seen);
    // A frame: the wheel's steps add up, the pointer's position and buttons are in the frame, the sink gets one call.
    ev(mouse, EV_ABS, ASOFT_ABS_RX, 16384);
    ev(mouse, EV_ABS, ASOFT_ABS_RY, 0);
    ev(mouse, EV_KEY, BTN_LEFT, 1);
    ev(mouse, 2, ASOFT_REL_WHEEL, 3);
    ev(mouse, 2, ASOFT_REL_WHEEL, -1);
    asoft_pointer_publish(mouse);
    CHECK(seen.calls == 1 && seen.wheel == 2, "a frame's wheel steps are summed (3 - 1)");
    CHECK(seen.buttons == 1, "the buttons are HID's (1 left)");
    CHECK(seen.x == 16384 && seen.y == 0, "the position is 0..32767");
    // The wheel is taken once: the next frame has none.
    ev(mouse, EV_KEY, BTN_LEFT, 0);
    asoft_pointer_publish(mouse);
    CHECK(seen.calls == 2 && seen.wheel == 0 && seen.buttons == 0, "the wheel is not repeated by the next frame");
    // A burst past a signed byte is clamped, both ways.
    ev(mouse, 2, ASOFT_REL_WHEEL, 1000);
    asoft_pointer_publish(mouse);
    CHECK(seen.wheel == 127, "a wheel burst is clamped to +127");
    ev(mouse, 2, ASOFT_REL_WHEEL, -1000);
    asoft_pointer_publish(mouse);
    CHECK(seen.wheel == -127, "a wheel burst is clamped to -127");
    // Motion on a relative device goes to the relative sink when one is registered, and else to the plain one.
    if (relative) {
        ev(mouse, 2, ASOFT_REL_X, 5);
        ev(mouse, 2, ASOFT_REL_WHEEL, 4);
        const unsigned before = seen.calls;
        asoft_pointer_publish(mouse);
        CHECK(seen.calls == before + 1 && seen.wheel == 4, "without a relative sink the wheel still reaches the plain one");
    }
    // The sink removed: frames are dropped without a call (the device's stop).
    native_pointer_set_sink(NULL, NULL);
    const unsigned before = seen.calls;
    ev(mouse, 2, ASOFT_REL_WHEEL, 1);
    asoft_pointer_publish(mouse);
    CHECK(seen.calls == before, "no sink, no call");
    return failures ? 1 : 0;
}

static int run(const char *model, int crown_arg, bool relative, bool pointer_first, int expect) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) exit(guest(model, crown_arg, relative, pointer_first));
    int status = 0;
    waitpid(pid, &status, 0);
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : 99;
    if (code != expect) { printf("FAIL: guest '%s' asoft-hid-crown=%d relative=%d: exit %d, expected %d\n", model ? model : "(no model)", crown_arg, relative, code, expect); return 1; }
    return 0;
}

int main(void) {
    int bad = 0;
    //        model          arg  relative first  expect (0 = taken and right, 10 = left alone as it should be)
    bad += run("Watch7,1",    -1, false, false, 0);     // the watch: the crown
    bad += run("Watch7,1",    -1, false, true,  0);     // the pointer at input-0 and the touch screen after it
    bad += run("Watch7,1",    -1, true,  false, 0);     // a second display or the trackpad asked for relative motion
    bad += run("Watch7,1",     0, false, false, 10);    // asoft-hid-crown=0: never
    bad += run("iPhone18,2",  -1, false, false, 10);    // iOS 27: the pointer device is left alone, as before
    bad += run("iPad16,3",    -1, false, false, 10);
    bad += run(NULL,          -1, false, false, 10);    // no model in the tree
    bad += run("iPhone18,2",   1, false, false, 0);     // asoft-hid-crown=1: whenever there is one
    bad += run("iPhone18,2",   2, false, false, 10);    // anything else is "not given"
    if (bad) { printf("%d of the crown's guests FAILED\n", bad); return 1; }
    puts("crown: gate, identification and frames ok");
    return 0;
}
