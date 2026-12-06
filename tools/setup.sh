# setup: after a reboot - monitor mode, module, 32 MB buffer + 96 MB alias ring; alias IOVA -> alias.txt
echo mi9cap > /sys/power/wake_lock; svc power stayon true; settings put global stay_on_while_plugged_in 7
cd /data/local/tmp; chmod 755 cap dmn fpvrx; . ./st.sh
st sh mon.sh >/dev/null 2>&1; st sleep 6; st sh relink.sh; iw dev wlan0 info | grep -E "type|chan"
st ./cap alloc 0x2000000; st ./cap alias 0 0x4000000 0x1000000 0x1000000 > alias.log; cat alias.log; awk '{print $3}' alias.log > alias.txt
st sleep 10
