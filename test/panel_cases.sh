# SPDX-License-Identifier: AGPL-3.0-or-later
# For the lanes that run a program on the made-up panel in virtual time (oipc_virtual_clock.c):
#   panel_build OUT FLAG... TEST.c
#   panel_cases PROGRAM DIRECTORY CASE...   all at once; a case is the program's arguments
panel_build() {
  local out=$1 f wrap=()
  shift
  for f in dlopen dlsym dlerror clock_gettime clock_nanosleep usleep pthread_cond_wait pthread_cond_timedwait pthread_cond_signal \
    pthread_cond_broadcast pthread_create pthread_join; do
    wrap+=("-Wl,--wrap=$f")
  done
  cc -std=c11 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -DOIPC_VIEW_TEST -Iinclude -Itest "$@" \
    service/oipc_{rtp,join,video,view}.c service/{video_out,panel_out,fpvos_enlarge}.c test/oipc_panel_fake.c test/oipc_virtual_clock.c \
    -o "$out" "${wrap[@]}" -lpthread -ldl -lm
}

export ASAN_OPTIONS=detect_leaks=0 # the display's memory is never freed on purpose

panel_cases() {
  local program=$1 dir=$2 bad=0 i pids=()
  shift 2
  local cases=("$@")
  for i in "${!cases[@]}"; do
    # shellcheck disable=SC2086 # a case is several arguments
    OIPC_FAKE_PANEL="$dir/panel-$i" timeout 300 "$program" ${cases[$i]} >"$dir/log-$i" 2>&1 &
    pids+=($!)
  done
  for i in "${!cases[@]}"; do
    wait "${pids[$i]}" || bad=1
    echo "-- ${cases[$i]}"
    cat "$dir/log-$i"
  done
  return "$bad"
}
