#!/bin/bash
source "$(dirname "$0")/cc_check.sh" "${1:-E:/DISCWB/.cc_out}"
COMMON="tank advisor render backgrounds icons vicons icons4 progression setup audio notice sounds battery update wifi_nets advanced shelf boot_show passport link tank_link collection gift sdgift swap jelly octo octopus school piranha_spike lib_thumbs lib_pics xt_notice"
fails=0
for f in $COMMON; do
  extra=""
  [ "$f" = vicons ] && extra="-fno-fast-math -ffp-contract=off"
  out=$(compile "upstream/common/$f.c" $extra)
  if [ -n "$out" ]; then echo "### $f"; echo "$out" | head -8; fails=$((fails+1)); fi
done
for f in q4_model word_tok advisor_core; do
  out=$(compile "upstream/common/llm/$f.c")
  if [ -n "$out" ]; then echo "### llm/$f"; echo "$out" | head -8; fails=$((fails+1)); fi
done
echo "fails=$fails"
