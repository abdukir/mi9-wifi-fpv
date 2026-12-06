# fpvbg.sh ARGS...: (on phone, root) start fpvrx detached with ARGS, log to /data/local/tmp/fpvrx.log
cd /data/local/tmp
pkill -x fpvrx 2>/dev/null; sleep 0.3
./dmn /system/bin/sh -c "cd /data/local/tmp; exec ./fpvrx $* > /data/local/tmp/fpvrx.log 2>&1"
