#!/bin/bash
# ui.sh dump            -> list text/desc + bounds of on-screen nodes
# ui.sh tap "<text>"    -> tap the first node whose text or content-desc matches exactly
export MSYS_NO_PATHCONV=1
xml=$(adb shell 'uiautomator dump /sdcard/ui.xml >/dev/null 2>&1; cat /sdcard/ui.xml')
nodes=$(echo "$xml" | grep -o '<node [^>]*>' )
case "$1" in
  dump) echo "$nodes" | sed -E 's/.*text="([^"]*)".*content-desc="([^"]*)".*checked="([^"]*)".*bounds="([^"]*)".*/\1|\2|chk=\3|\4/' | grep -v '^||' ;;
  tap)  line=$(echo "$nodes" | grep -E "(text|content-desc)=\"$2\"" | head -1)
        b=$(echo "$line" | sed -E 's/.*bounds="\[([0-9]+),([0-9]+)\]\[([0-9]+),([0-9]+)\]".*/\1 \2 \3 \4/')
        [ -z "$line" ] && { echo "not found: $2"; exit 1; }
        set -- $b; x=$(( ($1+$3)/2 )); y=$(( ($2+$4)/2 )); echo "tap $x $y"; adb shell input tap $x $y ;;
esac
