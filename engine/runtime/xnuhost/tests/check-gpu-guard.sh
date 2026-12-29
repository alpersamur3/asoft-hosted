#!/bin/bash
# make check-gpu-guard: the refusal of a 2D-only Android build (gpu-renderer-check in the Makefile), three ways.
#   check-gpu-guard.sh
# A VIRGL that is not there must stop the target with the two build: lines, XNUHOST_2D_ONLY=1 must let it through, and the real checkout
# (external/virglrenderer, when this tree has it) must pass without the switch. Only the guard target runs: no compiler, no NDK.
cd "$(dirname "$0")/.." || exit 1
unset MAKEFLAGS MAKELEVEL MFLAGS
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
MISSING=$T/no-virglrenderer
fail=0 count=0

ok() { count=$((count + 1)); echo "check-gpu-guard: ok: $1"; }
bad() { count=$((count + 1)); echo "check-gpu-guard: FAILED: $1"; fail=$((fail + 1)); }

# a VIRGL that is not there, no switch: refused, with both lines
code=0; make -s VIRGL="$MISSING" XNUHOST_2D_ONLY= gpu-renderer-check > "$T/a.out" 2> "$T/a.err" || code=$?
if [ "$code" != 0 ] && grep -qF "build: no GPU renderer: $MISSING/src/drm/drm2kgsl is missing" "$T/a.err" \
   && grep -qF 'build: copy or fetch external/virglrenderer (VIRGL=DIR names another checkout), or set XNUHOST_2D_ONLY=1 for a 2D-only xnuhost' "$T/a.err"; then
  ok "a missing VIRGL is refused (exit $code, both lines)"
else bad "a missing VIRGL: exit $code, stderr: $(cat "$T/a.err")"; fi

# a value other than 1 does not count as the switch
code=0; make -s VIRGL="$MISSING" XNUHOST_2D_ONLY=0 gpu-renderer-check > /dev/null 2>&1 || code=$?
if [ "$code" != 0 ]; then ok "XNUHOST_2D_ONLY=0 is refused too"; else bad "XNUHOST_2D_ONLY=0 went through"; fi

# the switch: a 2D-only build goes on
code=0; make -s VIRGL="$MISSING" XNUHOST_2D_ONLY=1 gpu-renderer-check > "$T/b.out" 2> "$T/b.err" || code=$?
if [ "$code" = 0 ] && [ ! -s "$T/b.err" ]; then ok "XNUHOST_2D_ONLY=1 lets a missing VIRGL through"; else bad "XNUHOST_2D_ONLY=1: exit $code, stderr: $(cat "$T/b.err")"; fi

# the guard is a recipe-time check: a dry run and clean-style targets of a tree without the checkout still parse
code=0; make -n VIRGL="$MISSING" XNUHOST_2D_ONLY= clean > /dev/null 2>&1 || code=$?
if [ "$code" = 0 ]; then ok "make -n clean works without the checkout"; else bad "make -n clean: exit $code"; fi

# the real checkout, when this tree has one
if [ -e ../../external/virglrenderer/src/drm/drm2kgsl/drm2kgsl_renderer.c ]; then
  code=0; make -s XNUHOST_2D_ONLY= gpu-renderer-check > "$T/c.out" 2> "$T/c.err" || code=$?
  if [ "$code" = 0 ] && [ ! -s "$T/c.err" ]; then ok "the real checkout passes without the switch"; else bad "the real checkout: exit $code, stderr: $(cat "$T/c.err")"; fi
else echo "check-gpu-guard: no external/virglrenderer here: the real-checkout check is skipped"; fi

if [ $fail = 0 ]; then echo "check-gpu-guard: $count checks, all ok"; else echo "check-gpu-guard: $fail of $count checks failed"; exit 1; fi
