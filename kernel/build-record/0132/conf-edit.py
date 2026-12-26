import sys
p = sys.argv[1]
t = open(p, newline='').read()
anchor = "boot-args=debug=0x14e"
assert t.count(anchor) == 1 and t.endswith("\n")
add = '''# mouse=1 (kernel k15, patch 0132): the engine makes a third virtio-input device, the pointer (/arm-io/input-1: "OneiOS mouse"; the touch screen is input-0), and the kernel's "OneiOS crown" HID
# device (a mouse report's Wheel, QEMU's usb-crown descriptor) takes its REL_WHEEL as the Digital Crown: the app's mouse wheel turns the crown (1 step is about 1.7 guest pixels of a list, positive scrolls it down as on
# QEMU). Only the wheel reaches watchOS: the pointer's position and buttons are dropped by the kernel, because a mouse in the guest would take the touch screen's clicks. Nothing else changes for this guest: the device is
# absolute (REL_X/REL_Y only come with display2= or asoft-trackpad=, and this set has display2=off and no trackpad), the watch draws no cursor, and a kernel without 0132 leaves the device unrecognised, as
# any iOS 27 or iOS 16 kernel does. Once the guest posts buffers the engine writes <session>/mouse and the app sends a physical mouse as a pointer (its wheel is the crown; its clicks and motion go nowhere in this guest).
# The kernel reads the boot argument asoft-hid-crown (0 never, 1 whenever there is a pointer device, not given: on a watch only); it is not in the boot-args below.
mouse=1
'''
t = t.replace(anchor, add + anchor)
open(p, 'w', newline='').write(t)
