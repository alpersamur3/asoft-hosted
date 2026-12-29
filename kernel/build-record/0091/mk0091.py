import sys
src, dst = sys.argv[1], sys.argv[2]
t = open(src).read()
head, body = t.split("\n--- a/", 1)
head = """asoft hosted 0091 (iOS 27 24A446): TPIDR_EL0 is the kernel's current thread; XNU writes the user's value there no more.

Port of the macOS hosted kernel's 0091 (phone run M4, 2026-12-09, macOS 26B131: about 90 s after the desktop one vCPU
looped for good in hosted_irq_upcall with TPIDR_EL0 = thread | 1 << 48). ml_task_post_signature_processing_hook,
called from task_wait_to_return for a thread whose task keeps x18, sets MACHDEP_TPIDR_FLAG_PRESERVE_X18 in TPIDR_EL0:
on hardware the user's register, here the current thread pointer. On iOS a task keeps x18 only with the entitlement
com.apple.private.custom-x18-abi or com.apple.private.uexc (machine_task.c; com.apple.security.custom-x18-abi-toggle
alone sets preserve_x18_entitled, which machine_switch_cpu_data reads). Under XNU_HOSTED the hook,
machine_switch_cpu_data and ml_parse_cpu_topology leave TPIDR_EL0 alone; the hook and the switch turn INITIAL into
SAVE, the flag thread_run reads to keep x18 (hosted_user.c keep_x18). The switch also no longer turns SAVE off from
bit 48 of a thread pointer. The hook logs its first 16 threads: "asoft-x18: NAME[PID] keeps x18 (flags 0x..)".
"""
body = body.replace('printf("oneios-x18: ', 'printf("asoft-x18: ').replace("OneiOS hosted 0091", "asoft hosted 0091")
assert 'asoft-x18: ' in body and 'oneios-x18' not in body
open(dst, "w").write(head + "\n--- a/" + body)
print("ok")
