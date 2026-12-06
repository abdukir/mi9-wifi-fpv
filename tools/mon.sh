# on phone: Wi-Fi country GB (enables 5500-5720 and 5845/5865: more FPV channels in reach), monitor mode on the
# saved channel centre (fpv.freq, default 5745 = ch149) + wcss.ko
F=$(cut -d' ' -f2 /data/local/tmp/fpv.freq 2>/dev/null); [ -n "$F" ] || F=5745
if [ "$(iw reg get | sed -n '/phy#0/,$p' | grep -m1 country | cut -d' ' -f2)" != "GB:" ]; then
	# the country can only be set with Wi-Fi up in normal mode
	echo 0 > /sys/module/wlan/parameters/con_mode; svc wifi enable
	i=0; while [ $i -lt 20 ] && ! iw dev wlan0 info 2>/dev/null | grep -q "type managed"; do sleep 1; i=$((i+1)); done
	sleep 2; cmd wifi force-country-code enabled GB; sleep 3
fi
svc wifi disable; sleep 2; ip link set wlan0 down; echo 4 > /sys/module/wlan/parameters/con_mode; ip link set wlan0 up; sleep 2
iw dev wlan0 set freq $F; iw dev wlan0 info | grep -E "type|channel"; iw reg get | sed -n '/phy#0/,$p' | grep -m1 country
lsmod | grep -q '^wcss' || insmod /data/local/tmp/wcss.ko
