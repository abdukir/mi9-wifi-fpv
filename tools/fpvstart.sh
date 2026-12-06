# fpvstart.sh (on the phone, root): start the receiver unless it runs; set the chip up first if it is not ready.
# The viewer app runs this through su when nothing serves on 127.0.0.1:5800.
cd /data/local/tmp
pgrep -x fpvrx >/dev/null && exit 0
if ! { test -e /dev/wcss && ./cap info 2>/dev/null | grep -q 'size 0x2000000' && test -s alias.txt && iw dev wlan0 info 2>/dev/null | grep -q monitor; }; then
	sh setup.sh > setup.log 2>&1
fi
sh fpvbg.sh "$@"
