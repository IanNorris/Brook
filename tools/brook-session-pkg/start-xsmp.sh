# Run by Brook init as the desktop user. The kernel grants the child, and
# only the named broker child, admission to the checked session handoff.
set -eu
if [[ ! -f /etc/brook-xsmp ]] || [[ "$(< /etc/brook-xsmp)" != 1 ]]; then
    exit 0
fi
manager=$1
child=
stop() {
    if [[ -n "$child" ]]; then
        kill "$child" 2>/dev/null || :
        wait "$child" 2>/dev/null || :
    fi
    exit 0
}
trap stop TERM INT
while :; do
    "$manager" &
    child=$!
    wait "$child" || :
    child=
    sleep 2
done
