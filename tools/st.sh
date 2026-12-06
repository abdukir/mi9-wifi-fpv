# st.sh: source me. st <cmd...> runs cmd after appending "<uptime> <cmd>" to steps.log (synced) - finds the step a reset hit
st() { echo "$(cut -d' ' -f1 /proc/uptime) $*" >> /data/local/tmp/steps.log; sync; "$@"; }
