# Sourced by the run-*.sh oracle scripts.
#
# stream_compare <dir> <out-a> <out-b>: runs the commands in the arrays named by $cmd_a and $cmd_b with stdout
# streamed through FIFOs into cmp, so neither output is held in memory or on disk. Succeeds only when the outputs
# match and both commands exit 0; two producers that both fail with empty output do not compare as equal. Sets
# streams_differ to 1 when the outputs differ (the producers then die of SIGPIPE, so their statuses say nothing), and
# status_a and status_b to the commands' exit statuses.
stream_compare() {
  local dir=$1 fifo_a fifo_b pid_a pid_b same=0
  fifo_a=$(mktemp -u "$dir/a.XXXXXX")
  fifo_b=$(mktemp -u "$dir/b.XXXXXX")
  mkfifo "$fifo_a" "$fifo_b"
  local -n run_a=$cmd_a run_b=$cmd_b
  "${run_a[@]}" >"$fifo_a" 2>/dev/null &
  pid_a=$!
  "${run_b[@]}" >"$fifo_b" 2>/dev/null &
  pid_b=$!
  cmp -s "$fifo_a" "$fifo_b" || same=1
  streams_differ=$same
  # When cmp stops at a difference, the producers die of SIGPIPE; the comparison has already failed then.
  status_a=0
  wait "$pid_a" || status_a=$?
  status_b=0
  wait "$pid_b" || status_b=$?
  rm -f "$fifo_a" "$fifo_b"
  [[ $same -eq 0 && $status_a -eq 0 && $status_b -eq 0 ]]
}
