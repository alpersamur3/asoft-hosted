# GLAsoft7: iOS 7.1.2's GLEngine.bundle over a7gl (Mesa)

OpenGLES.framework dlopens `<framework>/GLEngine.bundle/GLEngine` (patched to `.../GLAsoft7`), dlsyms
`gliInitializeLibrary` and the 18 `_eagl_gli_names`, and calls GL through two 0x40b-entry tables that
`gliCreateContextWithShared` fills (the GL context is every entry's first argument).

    userland/shim7/gl/build.sh test     the engine over the host build of a7gl, softpipe
    userland/shim7/gl/build.sh ios      /root/ios7/shim/gl/GLAsoft7 (needs $GL7/out/liba7gl.a; else a stub trial link)

| file | what |
|---|---|
| `a7engine.c` | gli functions, share groups, contexts, IOSurface binding, CAEAGLLayer present, hand-written entries |
| `gen_thunks.py` | the table from `gltable.json` and the Khronos ES headers (`a7thunks.c`, `a7_index.h`) |
| `a7plat_ios.c` | IOSurface, blocks/queues, swap signal, OpenGLES's three gfx* pointers (`../a7_rebind.h`) |
| `test/` | fake EAGL record, layer and surfaces; compiles QuartzCore's stored programs read from the cache |

## How it differs from Apple's engine
- Share groups: OpenGLES takes them from libGFXShared; the constructor points its three slots at ours.
- A CAEAGLLayer renderbuffer keeps ordinary GPU storage; present blits it, flipped, into the layer's next
  surface through an ES3 context of the same share group, and waits for the GPU.
- No kernel fences: glFlush on a context that has bound a surface, block fences and swap notifications wait.
- Fragment shaders without a default float precision get `precision highp float;`.
- GL_APPLE_fence over sync objects; multisample resolve over glBlitFramebuffer.

## setParameter: / gliSetInteger
| name | sent by | answer |
|---|---|---|
| 0x38e | texImageIOSurface:, attachImage:toCoreSurface: | binds the surface's memory; 10008 if it cannot |
| 0x399 | same, {target, invert} | accepted; invert logged, not done |
| 0x263 / 0x264 | setBlockFence:onQueue: | queue kept; block dispatched after waiting for the GPU |
| 0x2c1 | sendNotification:, swapNotification: | waits; type 0 calls IOMobileFramebufferSwapSignal(main, ...) |
| 0x260 | context priority (QuartzCore, CoreImage) | ignored |
| 0x2bd, 0x3e3, 0x3a1, 0x3a0, 0x39f | context creation | accepted |
| other | | 10004, logged |

getParameter: (gliGetInteger): only 0xe0 (table bytes, 0x2058); other names 10004.
