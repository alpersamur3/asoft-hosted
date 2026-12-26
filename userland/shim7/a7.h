/* liba7: what the three .c files share. */
#ifndef A7_H
#define A7_H
#include <stdint.h>
#include <stddef.h>
#include <mach/mach.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

/* IOKit of iOS 7.1.2 exports the traps; today's SDK header marks them unavailable on iOS */
extern kern_return_t a7_trap1(io_connect_t, uint32_t, uintptr_t) __asm__("_IOConnectTrap1");
extern kern_return_t a7_trap2(io_connect_t, uint32_t, uintptr_t, uintptr_t) __asm__("_IOConnectTrap2");
extern kern_return_t a7_trap3(io_connect_t, uint32_t, uintptr_t, uintptr_t, uintptr_t) __asm__("_IOConnectTrap3");

/* a7_hook.c */
void a7_log_once(const char *what, uint32_t sel, kern_return_t kr);
void a7_log(const char *fmt, ...);

/* a7_surface.c: what goes into IOSurface.framework's IOKit pointers, and into everyone's pointers to the
 * IOSurface getters that read the shared page. */
kern_return_t a7s_CallMethod(mach_port_t conn, uint32_t sel, const uint64_t *in, uint32_t inCnt, const void *ins,
                             size_t insSize, uint64_t *out, uint32_t *outCnt, void *outs, size_t *outsSize);
kern_return_t a7s_CallAsyncMethod(mach_port_t conn, uint32_t sel, mach_port_t wake, uint64_t *ref, uint32_t refCnt,
                             const uint64_t *in, uint32_t inCnt, const void *ins, size_t insSize,
                             uint64_t *out, uint32_t *outCnt, void *outs, size_t *outsSize);
kern_return_t a7s_ServiceOpen(io_service_t service, task_port_t task, uint32_t type, io_connect_t *conn);

struct a7_getter { const char *name; void *replacement; void **original; };
extern struct a7_getter a7_getters[];
extern const unsigned a7_getter_count;
extern uint32_t (*a7_orig_IOSurfaceGetID)(void *);
extern uint32_t (*a7_orig_IOSurfaceClientLookup)(uint32_t);

/* a7_display.c */
kern_return_t a7d_CallScalarMethod(mach_port_t conn, uint32_t sel, const uint64_t *in, uint32_t inCnt,
                             uint64_t *out, uint32_t *outCnt);
kern_return_t a7d_CallStructMethod(mach_port_t conn, uint32_t sel, const void *ins, size_t insSize,
                             void *outs, size_t *outsSize);
CFMutableDictionaryRef a7d_ServiceMatching(const char *name);
kern_return_t a7d_SetNotificationPort(io_connect_t conn, uint32_t type, mach_port_t port, uintptr_t ref);
#endif
