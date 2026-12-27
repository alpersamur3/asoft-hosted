//! The edits for a foldable's second touch screen (iPhone Duo): the staged DroidVMVirtioInput.c and NativeHidInput.cpp, once
//! more, for the inner panel's virtio-input device. The names of the copies' globals are in NAMES; what they share with the first
//! pair of objects (armcpu_spi_attach and the like) keeps its name. kernel/patches/oneios-hosted/hid/ASoftFoldHid.cpp uses them.

/// ASoftInnerNames.h: every external name of the two sources, defined or used, that must be the copy's own.
pub const NAMES: &[(&str, &str)] = &[
    ("native_hid_input_allocate", "asoft_inner_buttons_allocate"),
    ("native_hid_touch_allocate", "asoft_inner_touch_allocate"),
    ("native_hid_input_observed", "asoft_inner_hid_observed"),
    ("native_hid_live_checkpoint", "asoft_inner_hid_checkpoint"),
    ("native_touch_set_sink", "asoft_inner_touch_set_sink"),
    ("native_buttons_set_sink", "asoft_inner_buttons_set_sink"),
    ("native_keyboard_set_sink", "asoft_inner_keyboard_set_sink"),
    ("native_pen_set_sink", "asoft_inner_pen_set_sink"),
    ("native_trackpad_set_sink", "asoft_inner_trackpad_set_sink"),
    ("native_touch_seq", "asoft_inner_touch_seq"),
    ("native_touch_count", "asoft_inner_touch_count"),
    ("native_touch_hid_reports", "asoft_inner_touch_hid_reports"),
    ("native_touch_xs", "asoft_inner_touch_xs"),
    ("native_touch_ys", "asoft_inner_touch_ys"),
    ("native_touch_ids", "asoft_inner_touch_ids"),
    ("native_touch_hid_multi", "asoft_inner_touch_hid_multi"),
    ("native_touch_edge_stats", "asoft_inner_touch_edge_stats"),
    ("native_touch_edge_install", "asoft_inner_touch_edge_install"),
    ("droidvm_input_found", "asoft_inner_input_found"),
    ("droidvm_input_started", "asoft_inner_input_started"),
    ("droidvm_input_kinds", "asoft_inner_input_kinds"),
    ("droidvm_input_events", "asoft_inner_input_events"),
    ("droidvm_input_frames", "asoft_inner_input_frames"),
    ("droidvm_input_published", "asoft_inner_input_published"),
    ("droidvm_input_key_reports", "asoft_inner_input_key_reports"),
    ("droidvm_input_still", "asoft_inner_input_still"),
    ("droidvm_input_pen_reports", "asoft_inner_input_pen_reports"),
    ("droidvm_input_trackpad_reports", "asoft_inner_input_trackpad_reports"),
    ("droidvm_input_irq_counts", "asoft_inner_input_irq_counts"),
    ("droidvm_input_irq", "asoft_inner_input_irq"),
    ("droidvm_input_names", "asoft_inner_input_names"),
    ("droidvm_input_start", "asoft_inner_input_start"),
    ("droidvm_motion", "asoft_inner_motion"),
    ("droidvm_motion_present", "asoft_inner_motion_present"),
    ("droidvm_pen_present", "asoft_inner_pen_present"),
    ("droidvm_trackpad_present", "asoft_inner_trackpad_present"),
    ("droidvm_trackpad_surface", "asoft_inner_trackpad_surface"),
    ("oneios_touch_frame_time", "asoft_inner_touch_frame_time"),
    ("oneios_touch_latency", "asoft_inner_touch_latency"),
    ("oneios_touch_period", "asoft_inner_touch_period"),
    ("oneios_touch_period_us", "asoft_inner_touch_period_us"),
    ("oneios_touch_last", "asoft_inner_touch_last"),
    ("oneios_hid_key_events", "asoft_inner_key_events"),
    ("oneios_hid_button_reports", "asoft_inner_button_reports"),
    ("oneios_hid_ringer_set", "asoft_inner_ringer_set"),
];

/// DroidVMVirtioInput.c (after staged_transport): the inner device's node, the hinge's angle, no snap to the panel's bottom edge.
pub const INNER_TRANSPORT: &[(&str, &str)] = &[
    ("snprintf(path, sizeof(path), \"/arm-io/input-%u\", n);", "snprintf(path, sizeof(path), \"/arm-io/asoft-inner-input-%u\", n);"),
    ("static bool input_event(struct droidvm_input *d, const struct droidvm_input_event *e) {\n",
     r#"// The hinge's angle (ASoftFoldHid.cpp): EV_ABS / ABS_MISC in hundredths of a degree, in a frame of its own.
extern void asoft_fold_angle(int32_t centidegrees);
static bool input_event(struct droidvm_input *d, const struct droidvm_input_event *e) {
    static bool angle_frame;
    if (e->type == EV_ABS && e->code == 0x28) { asoft_fold_angle(e->value); angle_frame = true; return false; }
    if (e->type == EV_SYN && angle_frame) { angle_frame = false; return false; }   // no finger set to publish
"#),
    // The inner panel is mounted turned (display-rotation 270): its own bottom is not the bottom of what it shows.
    ("        if (next[i].fresh) touch_snap(&next[i]);\n", "        (void)touch_snap;\n"),
];

/// NativeHidInput.cpp (after staged_hid), compiled as ASoftInnerTouch.cpp.
pub const INNER_HID: &[(&str, &str)] = &[
    ("static const int32_t kEdgeX=54*65536/1320,kEdgeY=54*65536/2868;", "static const int32_t kEdgeX=54*65536/2007,kEdgeY=54*65536/2853;"),
    ("OSString::withCString(touchOnly?\"OneiOS touch screen\":", "OSString::withCString(touchOnly?\"ASoft inner touch screen\":"),
    ("class NativeHidInput : public IOHIDDevice {\n", "extern \"C\" volatile uint32_t asoft_inner_touch_ready;\nclass NativeHidInput : public IOHIDDevice {\n"),
    // Quick looks until the event service names its display: backboardd reads that when it takes the service.
    ("        if(self->touchOnly){source->setTimeoutMS(1000);return;}\n", "        if(self->touchOnly){source->setTimeoutMS(asoft_inner_touch_ready?1000:50);return;}\n"),
    ("        timer->setTimeoutMS(1000);return true;\n", "        timer->setTimeoutMS(50);return true;\n"),
];
/// The inner panel's class: NativeHidInput's text under this name (a kernel class has one name in the whole registry).
pub const CLASS: (&str, &str) = ("NativeHidInput", "ASoftInnerTouch");
