One change to [Droid-VM's NativeMetal](https://github.com/Droid-VM/NativeMetal) (MIT) at `b0d6a07a`, in the Metal plug-ins of every system of 0.2.0 that has one:
a command queue made with a descriptor, late store actions, and the blit copy with options, which Apple's GL renderer asks for.
The build records of the plug-ins call the patched tree `68316ba`.
