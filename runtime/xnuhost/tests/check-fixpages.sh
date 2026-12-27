#!/bin/sh
# check-fixpages.sh FIXPAGES: tools/cachefile/fixpages on made-up pages: which ones the text fixup changes, in which mode. One word at 0x100 of each page.
F=$1; T=$(mktemp) || exit 1; trap 'rm -f "$T"' EXIT; bad=0
page() { p=$(($1 * 4096 + ${3:-256})); printf "$2" | dd of="$T" bs=1 seek=$p conv=notrunc 2>/dev/null; }
truncate -s 98304 "$T"                          # 24 pages
page 1 '\376\243\301\332'                       # paciasppc: x1
page 2 '\143\320\073\325'                       # mrs x3, TPIDRRO_EL0: always
page 3 '\001\020\000\324'                       # svc #0x80: stays, marked
page 4 '\077\043\003\325'                       # paciasp: depac only
page 5 '\040\034\300\132'                       # cnt w0, w1: emulated, stays, marked for x1
page 6 '\040\040\002\232'                       # addpt x0, x1, x2: x1
# a program's header in page 8: its x1 words stay, in the header's page and, as one 16 KiB page, in the three behind it; page 12 starts the next one
page 8 '\317\372\355\376' 0; page 8 '\376\243\301\332'; page 9 '\376\243\301\332'; page 12 '\376\243\301\332'
want() {      # MODE RANGE EXPECTED
  have=$(echo "$2" | "$F" "$T" - "$1" | sed 1d)
  [ "$have" = "$3" ] && echo "check-fixpages: $1, $2: passed" || { echo "check-fixpages: $1, $2: FAIL: $have, not $3"; bad=1; }
}
want plain '0 8000 16'  '..xs....'
want x1 '0 8000 16'     '.xxs.cx.'
want depac '0 8000 16'  '..xsx...'
want x1+depac '0 8000 16' '.xxsxcx.'
want x1 '8000 8000 4'   '.x..x...'
want x1 'c000 1000'     'x'
id=$(for m in plain x1 depac; do "$F" "$T" - $m < /dev/null; done | sort -u | grep -c '^id [0-9a-f]*$'); [ "$id" = 3 ] || { echo "check-fixpages: ids: FAIL"; bad=1; }
echo '800 1000' | "$F" "$T" - x1 > /dev/null 2>&1 && { echo "check-fixpages: an unaligned range: FAIL"; bad=1; }
[ $bad = 0 ] && echo "check-fixpages: all passed"
exit $bad
