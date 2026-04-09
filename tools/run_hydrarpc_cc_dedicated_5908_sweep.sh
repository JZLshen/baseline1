#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage:
  tools/run_hydrarpc_cc_dedicated_5908_sweep.sh [options]

Options:
  --root-outdir <dir>      Root output directory.
  --client-counts <list>   Quoted list, e.g. "1 2 4 8 16 32".
  --count-per-client <N>   Requests per client. Default: 30
  --window-size <N>        Max outstanding requests after the first round. Default: 1
  --slot-count <N>         Per-client ring depth. Default: 1024
  --boot-cpu <type>        Boot CPU type before the first m5 exit. Default: KVM
  --cpu-type <type>        CPU type after the first m5 exit. Default: TIMING
  --num-cpus <N>           Guest CPU count passed to the runner. Default: auto
  --terminal-port <N>      Guest COM1 TCP port. Use 0 for file-backed serial log. Default: 0
  --parallel-jobs <N>      Number of runs to execute concurrently. Default: 1
  --drop-first-per-client <N>
                           Requests dropped per client for steady-state stats. Default: 1
  --skip-build             Skip scons build.
  --skip-image-setup       Reuse the guest binary already injected into the disk image.
  --help                   Show this message.
EOF
}

ROOT_OUTDIR=""
CLIENT_COUNTS="1 2 4 8 16 32"
COUNT_PER_CLIENT=30
WINDOW_SIZE=1
SLOT_COUNT=1024
BOOT_CPU="KVM"
CPU_TYPE="TIMING"
NUM_CPUS=0
TERMINAL_PORT=0
PARALLEL_JOBS=1
DROP_FIRST_PER_CLIENT=1
SKIP_BUILD=0
SKIP_IMAGE_SETUP=0
ANY_FAILURES=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --root-outdir)
      ROOT_OUTDIR="$2"
      shift 2
      ;;
    --client-counts)
      CLIENT_COUNTS="$2"
      shift 2
      ;;
    --count-per-client)
      COUNT_PER_CLIENT="$2"
      shift 2
      ;;
    --window-size)
      WINDOW_SIZE="$2"
      shift 2
      ;;
    --slot-count)
      SLOT_COUNT="$2"
      shift 2
      ;;
    --boot-cpu)
      BOOT_CPU="$2"
      shift 2
      ;;
    --cpu-type)
      CPU_TYPE="$2"
      shift 2
      ;;
    --num-cpus)
      NUM_CPUS="$2"
      shift 2
      ;;
    --terminal-port)
      TERMINAL_PORT="$2"
      shift 2
      ;;
    --parallel-jobs)
      PARALLEL_JOBS="$2"
      shift 2
      ;;
    --drop-first-per-client)
      DROP_FIRST_PER_CLIENT="$2"
      shift 2
      ;;
    --skip-build)
      SKIP_BUILD=1
      shift 1
      ;;
    --skip-image-setup)
      SKIP_IMAGE_SETUP=1
      shift 1
      ;;
    --help|-h)
      usage
      exit 0
      ;;
    *)
      echo "Unknown argument: $1" >&2
      usage
      exit 1
      ;;
  esac
done

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
DISK_IMAGE="${REPO_ROOT}/files/parsec.img"
SUMMARY_SCRIPT="${REPO_ROOT}/tools/summarize_hydrarpc_multiclient.py"
RUNNER="${REPO_ROOT}/tools/run_e2e_hydrarpc_cc_dedicated_5908.sh"
SETUP_IMAGE_SCRIPT="${REPO_ROOT}/tools/setup_hydrarpc_dedicated_disk_image.sh"

cd "$REPO_ROOT"

if [[ -z "$ROOT_OUTDIR" ]]; then
  ROOT_OUTDIR="output/hydrarpc_cc_dedicated_5908_sweep_$(date +%Y%m%d_%H%M%S)"
fi

mkdir -p "$ROOT_OUTDIR"
ROOT_OUTDIR="$(cd "$ROOT_OUTDIR" && pwd)"

SUMMARY_CSV="$ROOT_OUTDIR/summary.csv"
STEADY_CSV="$ROOT_OUTDIR/steady_summary.csv"
FAIL_CSV="$ROOT_OUTDIR/failures.csv"
RUN_LOG="$ROOT_OUTDIR/run.log"

rm -f "$SUMMARY_CSV" "$STEADY_CSV" "$FAIL_CSV"

if [[ "$PARALLEL_JOBS" -le 0 ]]; then
  echo "--parallel-jobs must be positive" >&2
  exit 1
fi

run_outdir() {
  local client_count="$1"

  printf '%s\n' \
    "$ROOT_OUTDIR/cc_dedicated_5908_c${client_count}_r${COUNT_PER_CLIENT}_w${WINDOW_SIZE}_s${SLOT_COUNT}"
}

run_one() {
  local client_count="$1"
  local outdir=""
  local console_log=""
  local runner_rc=0
  local runner_args=()

  outdir="$(run_outdir "$client_count")"
  console_log="$outdir/console.log"

  mkdir -p "$outdir"
  echo "[$(date '+%F %T')] START client_count=${client_count} outdir=${outdir}" \
    | tee -a "$RUN_LOG"

  runner_args=(
    --outdir "$outdir"
    --skip-build
    --skip-image-setup
    --boot-cpu "$BOOT_CPU"
    --cpu-type "$CPU_TYPE"
    --client-count "$client_count"
    --count-per-client "$COUNT_PER_CLIENT"
    --window-size "$WINDOW_SIZE"
    --slot-count "$SLOT_COUNT"
    --terminal-port "$TERMINAL_PORT"
  )
  if [[ "$NUM_CPUS" -gt 0 ]]; then
    runner_args+=(--num-cpus "$NUM_CPUS")
  fi

  set +e
  bash "$RUNNER" "${runner_args[@]}" >"$console_log" 2>&1
  runner_rc=$?
  set -e

  printf '%s\n' "$runner_rc" >"$outdir/runner.exitcode"
  echo "[$(date '+%F %T')] RUN-END client_count=${client_count} rc=${runner_rc} outdir=${outdir}" \
    | tee -a "$RUN_LOG"
}

summarize_one() {
  local client_count="$1"
  local outdir=""
  local log_path=""
  local runner_rc=0
  local expected_total_requests=0

  outdir="$(run_outdir "$client_count")"
  log_path="$outdir/board.pc.com_1.device"
  expected_total_requests=$((client_count * COUNT_PER_CLIENT))

  if [[ -f "$outdir/runner.exitcode" ]]; then
    runner_rc="$(<"$outdir/runner.exitcode")"
  fi

  if [[ ! -f "$log_path" ]]; then
    echo "[$(date '+%F %T')] MISSING-LOG client_count=${client_count} outdir=${outdir}" \
      | tee -a "$RUN_LOG"
    ANY_FAILURES=1
    return 1
  fi

  if ! python3 "$SUMMARY_SCRIPT" \
      --log "$log_path" \
      --experiment cc_dedicated_5908_direct \
      --client-count "$client_count" \
      --count-per-client "$COUNT_PER_CLIENT" \
      --expected-total-requests "$expected_total_requests" \
      --drop-first-per-client "$DROP_FIRST_PER_CLIENT" \
      --csv "$SUMMARY_CSV" \
      --steady-csv "$STEADY_CSV" \
      --fail-csv "$FAIL_CSV" \
      --outdir "$outdir" \
      --result-json "$outdir/result.json"; then
    echo "[$(date '+%F %T')] SUMMARY-FAIL client_count=${client_count} runner_rc=${runner_rc} outdir=${outdir}" \
      | tee -a "$RUN_LOG"
    ANY_FAILURES=1
    return 1
  fi

  if [[ "$runner_rc" -ne 0 ]]; then
    echo "[$(date '+%F %T')] SALVAGED-SUCCESS client_count=${client_count} runner_rc=${runner_rc} outdir=${outdir}" \
      | tee -a "$RUN_LOG"
  else
    echo "[$(date '+%F %T')] SUMMARY-OK client_count=${client_count} outdir=${outdir}" \
      | tee -a "$RUN_LOG"
  fi

  return 0
}

wait_for_slot() {
  while [[ "$(jobs -pr | wc -l)" -ge "$PARALLEL_JOBS" ]]; do
    wait -n || true
  done
}

if [[ "$SKIP_BUILD" -eq 0 ]]; then
  scons build/X86/gem5.opt -j"$(nproc)"
fi

if [[ "$SKIP_IMAGE_SETUP" -eq 0 ]]; then
  HYDRARPC_BINARY_NAME=hydrarpc_cc_dedicated_5908 \
    HYDRARPC_GUEST_SOURCE="${REPO_ROOT}/tools/hydrarpc_cc_dedicated_5908.c" \
    bash "$SETUP_IMAGE_SCRIPT" "$DISK_IMAGE"
fi

for client_count in $CLIENT_COUNTS; do
  run_one "$client_count" &
  wait_for_slot
done

while [[ "$(jobs -pr | wc -l)" -gt 0 ]]; do
  wait -n || true
done

for client_count in $CLIENT_COUNTS; do
  summarize_one "$client_count" || true
done

echo
if [[ "$ANY_FAILURES" -ne 0 ]]; then
  echo "Sweep complete with failures."
else
  echo "Sweep complete."
fi
echo "root_outdir=$ROOT_OUTDIR"
echo "summary_csv=$SUMMARY_CSV"
echo "steady_csv=$STEADY_CSV"
echo "fail_csv=$FAIL_CSV"
