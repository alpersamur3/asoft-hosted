// From build-oneios-hid.py (stage_transport), written out by a helper of the port and kept by hand since.
/// DroidVMVirtioInput.c's lines that change.
pub const HID_TRANSPORT: &[(&str, &str)] = &[
    ("struct droidvm_input_desc { uint64_t address;",
     concat!("// OneiOS (build-oneios-hid.py): a side key's event, OneiOSSideKeys.inc at the end of this file; a touch\n",
             "// frame's scan time, OneiOSTouchTime.inc after it.\n",
             "static bool oneios_side_key(unsigned code, int32_t value);\n",
             "static void oneios_touch_scan(int32_t value);\n",
             "static void oneios_touch_frame_begin(void);\n",
             "static void oneios_touch_frame_end(void);\n",
             "static void oneios_touch_still(void);\n",
             "// a pointer device (xnuhost's mouse=1), ASoftwarePointer.inc at the end of this file\n",
             "#define ASOFT_KIND_POINTER_HOVER 7\n",
             "struct droidvm_input;\n",
             "struct droidvm_input_event;\n",
             "static bool asoft_is_pointer(struct droidvm_input *d, const uint8_t *abs, unsigned nabs, const uint8_t *keys,\n",
             "                              unsigned nkeys);\n",
             "static bool asoft_pointer_event(struct droidvm_input *d, const struct droidvm_input_event *e);\n",
             "static void asoft_pointer_publish(struct droidvm_input *d);\n",
             "struct droidvm_input_desc { uint64_t address;")),
    // backboardd drops every touch whose HID Contact Identifier is 30 or more ("NN >= MAX_PATH_COUNT", iOS's own
    // log, 2026-11-12: 8,711 drops in one session). The source gives 1 + tracking id % 120, and Linux's tracking
    // ids grow with every contact for as long as the phone runs, so most touches, and at times all of them, were
    // dropped. A finger gets the next free identifier of 1..28 instead (rotating, so the next finger of a slot
    // still gets another one); 29 is the pointer's.
    ("                uint8_t id = s < DROIDVM_INPUT_SLOTS ? (uint8_t)(1 + (uint32_t)d->slots[s].id % 120) : 127;\n",
     concat!("                // OneiOS: backboardd takes identifiers below 30 only (MAX_PATH_COUNT); the next free one of 1..28.\n",
             "                uint8_t id = 29;\n",
             "                if (s < DROIDVM_INPUT_SLOTS) {\n",
             "                    static uint8_t oneios_next_id = 1;\n",
             "                    for (unsigned tries = 0; tries < 28; ++tries) {\n",
             "                        uint8_t c = oneios_next_id;\n",
             "                        oneios_next_id = c >= 28 ? 1 : (uint8_t)(c + 1);\n",
             "                        bool used = false;\n",
             "                        for (unsigned j = 0; j < n && !used; ++j) used = next[j].id == c;\n",
             "                        if (!used) { id = c; break; }\n",
             "                    }\n",
             "                }\n")),
    ("    if (e->type == EV_SYN) return e->code == SYN_REPORT;\n",
     concat!("    if (e->type == EV_SYN) return e->code == SYN_REPORT;\n",
             "    if (e->type == EV_KEY && oneios_side_key(e->code, e->value)) return false;   // OneiOS: any device's side keys\n",
             "    if (e->type == 4 && e->code == 5) { oneios_touch_scan(e->value); return false; }   // OneiOS: EV_MSC / MSC_TIMESTAMP\n",
             "    if (d->kind == ASOFT_KIND_POINTER_HOVER) return asoft_pointer_event(d, e);   // OneiOS\n")),
    ("                else touch_frame();\n",
     concat!("                else if (d->kind == ASOFT_KIND_POINTER_HOVER) asoft_pointer_publish(d);   // OneiOS\n",
             "                else { oneios_touch_frame_begin(); touch_frame(); oneios_touch_frame_end(); }   // OneiOS: the scan time\n")),
    // The held-finger resend fired 8 ms after the last frame was handled, stamped "now"; the S25's panel scans every
    // 8.3 ms, so it fell between the frames of a moving finger (a stop and a jump in 23-24 % of the quick swipes of
    // two phone sessions). OneiOSTouchTime.inc reports a held finger on the panel's own cadence and clock instead.
    ("        touch_still();\n",
     "        oneios_touch_still();   // OneiOS: a held finger at the panel's rate on the scan clock (OneiOSTouchTime.inc)\n"),
    // A device with the side keys and no touch screen (xnuhost found no panel) is still read.
    (concat!("        input_bit(abs, nabs, ABS_Z))\n",
             "        return KIND_MOTION;\n",
             "    return KIND_NONE;\n"),
     concat!("        input_bit(abs, nabs, ABS_Z))\n",
             "        return KIND_MOTION;\n",
             "    if (asoft_is_pointer(d, abs, nabs, keys, nkeys)) return ASOFT_KIND_POINTER_HOVER;   // OneiOS\n",
             "    if (oneios_has_side_keys(keys, nkeys)) return KIND_KEYBOARD;   // OneiOS\n",
             "    return KIND_NONE;\n")),
    ("static bool input_bit(const uint8_t *bits, unsigned size, unsigned bit) {\n",
     concat!("static bool oneios_has_side_keys(const uint8_t *keys, unsigned size);\n",
             "static bool input_bit(const uint8_t *bits, unsigned size, unsigned bit) {\n")),
    ("               d->kind == KIND_TRACKPAD ? \"trackpad\" : \"keyboard\");\n",
     concat!("               d->kind == KIND_TRACKPAD ? \"trackpad\" :\n",
             "               d->kind == ASOFT_KIND_POINTER_HOVER ? \"pointer with hover\" : \"keyboard\");   // OneiOS\n")),
];

/// DroidVMVirtioInput.c's lines that change for the iOS 27 guest: the macOS set above without the pointer device's (ASoftwarePointer.inc),
/// which only the Mac's guest has (xnuhost's mouse=1). The iOS 27 kernel was built with this set.
pub const HID_TRANSPORT_IOS: &[(&str, &str)] = &[
    ("struct droidvm_input_desc { uint64_t address;",
     concat!("// OneiOS (build-oneios-hid.py): a side key's event, OneiOSSideKeys.inc at the end of this file; a touch\n",
             "// frame's scan time, OneiOSTouchTime.inc after it.\n",
             "static bool oneios_side_key(unsigned code, int32_t value);\n",
             "static void oneios_touch_scan(int32_t value);\n",
             "static void oneios_touch_frame_begin(void);\n",
             "static void oneios_touch_frame_end(void);\n",
             "static void oneios_touch_still(void);\n",
             "struct droidvm_input_desc { uint64_t address;")),
    // backboardd drops every touch whose HID Contact Identifier is 30 or more ("NN >= MAX_PATH_COUNT", iOS's own
    // log, 2026-11-12: 8,711 drops in one session). The source gives 1 + tracking id % 120, and Linux's tracking
    // ids grow with every contact for as long as the phone runs, so most touches, and at times all of them, were
    // dropped. A finger gets the next free identifier of 1..28 instead (rotating, so the next finger of a slot
    // still gets another one); 29 is the pointer's.
    ("                uint8_t id = s < DROIDVM_INPUT_SLOTS ? (uint8_t)(1 + (uint32_t)d->slots[s].id % 120) : 127;\n",
     concat!("                // OneiOS: backboardd takes identifiers below 30 only (MAX_PATH_COUNT); the next free one of 1..28.\n",
             "                uint8_t id = 29;\n",
             "                if (s < DROIDVM_INPUT_SLOTS) {\n",
             "                    static uint8_t oneios_next_id = 1;\n",
             "                    for (unsigned tries = 0; tries < 28; ++tries) {\n",
             "                        uint8_t c = oneios_next_id;\n",
             "                        oneios_next_id = c >= 28 ? 1 : (uint8_t)(c + 1);\n",
             "                        bool used = false;\n",
             "                        for (unsigned j = 0; j < n && !used; ++j) used = next[j].id == c;\n",
             "                        if (!used) { id = c; break; }\n",
             "                    }\n",
             "                }\n")),
    ("    if (e->type == EV_SYN) return e->code == SYN_REPORT;\n",
     concat!("    if (e->type == EV_SYN) return e->code == SYN_REPORT;\n",
             "    if (e->type == EV_KEY && oneios_side_key(e->code, e->value)) return false;   // OneiOS: any device's side keys\n",
             "    if (e->type == 4 && e->code == 5) { oneios_touch_scan(e->value); return false; }   // OneiOS: EV_MSC / MSC_TIMESTAMP\n")),
    ("                else touch_frame();\n",
     "                else { oneios_touch_frame_begin(); touch_frame(); oneios_touch_frame_end(); }   // OneiOS: the scan time\n"),
    // The held-finger resend fired 8 ms after the last frame was handled, stamped "now"; the S25's panel scans every
    // 8.3 ms, so it fell between the frames of a moving finger (a stop and a jump in 23-24 % of the quick swipes of
    // two phone sessions). OneiOSTouchTime.inc reports a held finger on the panel's own cadence and clock instead.
    ("        touch_still();\n",
     "        oneios_touch_still();   // OneiOS: a held finger at the panel's rate on the scan clock (OneiOSTouchTime.inc)\n"),
    // A device with the side keys and no touch screen (xnuhost found no panel) is still read.
    (concat!("        input_bit(abs, nabs, ABS_Z))\n",
             "        return KIND_MOTION;\n",
             "    return KIND_NONE;\n"),
     concat!("        input_bit(abs, nabs, ABS_Z))\n",
             "        return KIND_MOTION;\n",
             "    if (oneios_has_side_keys(keys, nkeys)) return KIND_KEYBOARD;   // OneiOS\n",
             "    return KIND_NONE;\n")),
    ("static bool input_bit(const uint8_t *bits, unsigned size, unsigned bit) {\n",
     concat!("static bool oneios_has_side_keys(const uint8_t *keys, unsigned size);\n",
             "static bool input_bit(const uint8_t *bits, unsigned size, unsigned bit) {\n")),
];
