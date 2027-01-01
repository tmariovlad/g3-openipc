# SPDX-License-Identifier: AGPL-3.0-or-later
# For the lanes that run one program many times in slowed time, a case each:
#   panel_cases PROGRAM DIRECTORY CASE...
# A case ends with 0: as it should be; 1: something came too late; else it is wrong. All at once they want a computer that has time
# for them, so those that end with 1 run again, alone and slower, two times at most. What is wrong is not tried again,
# and that is also what the sanitizers find: by themselves they would end with 1.
panel_cases() {
  local program=$1 dir=$2 bad=0 i r again pids=()
  local slow=${OIPC_SLOW:-4}
  shift 2
  export ASAN_OPTIONS=detect_leaks=0:exitcode=99 UBSAN_OPTIONS=exitcode=99 # the display's memory is never freed on purpose
  local cases=("$@")
  for i in "${!cases[@]}"; do
    # shellcheck disable=SC2086 # a case is several arguments
    OIPC_SLOW=$slow OIPC_FAKE_PANEL="$dir/panel-$i" "$program" ${cases[$i]} >"$dir/log-$i" 2>&1 &
    pids+=($!)
  done
  for i in "${!cases[@]}"; do
    r=0
    wait "${pids[$i]}" || r=$?
    echo "-- ${cases[$i]}"
    cat "$dir/log-$i"
    for again in 1 2; do
      [ "$r" = 1 ] || break
      echo "-- ${cases[$i]}: too late for something, again alone ($again)"
      r=0
      # shellcheck disable=SC2086
      OIPC_SLOW=$((slow + slow / 2)) OIPC_FAKE_PANEL="$dir/panel-$i-$again" "$program" ${cases[$i]} 2>&1 || r=$?
    done
    [ "$r" = 0 ] || bad=1
  done
  return "$bad"
}
