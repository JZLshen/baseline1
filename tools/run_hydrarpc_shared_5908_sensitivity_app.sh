#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage:
  tools/run_hydrarpc_shared_5908_sensitivity_app.sh [options]

Options:
  --root-outdir <dir>        Root output directory.
  --binary <path>            gem5 binary. Default: build/X86/gem5.opt
  --disk-image <path>        Guest disk image. Default: run_e2e default
  --restore-checkpoint <dir> Shared5908 checkpoint used for every case.
                             Default: output/shared5908_simcxl_ckpt_c17_minimal/latest
  --parallel-jobs <N>        Max concurrent runs. Default: 17
  --count-per-client <N>     Requests per client. Default: 30
  --window-size <N>          Outstanding requests per client. Default: 1
  --slot-count <N>           Default ring size outside ring-size sweep. Default: 1024
  --client-count <N>         Shared sensitivity/application client count. Default: 16
  --boot-cpu <type>          Boot CPU before the first m5 exit. Default: KVM
  --cpu-type <type>          Benchmark CPU type. Default: TIMING
  --record-count <N>         Application KV record count. Default: 10000
  --dataset-seed <N>         Application dataset seed.
  --workload-seed <N>        Application workload seed.
  --cxl-node <N>             Guest NUMA node used for CXL mappings. Default: 1
  --num-cpus <N>             Guest CPU count passed to the runner. Default: auto
  --terminal-port <N>        Guest COM1 TCP port. Use 0 for file-backed serial log. Default: 0
  --drop-first-per-client <N>
                             Requests dropped per client for steady-state stats. Default: 1
  --skip-build               Reuse the existing gem5 binary.
  --skip-image-setup         Reuse the injected guest binary already in the disk image.
  --skip-existing            Reuse completed result.json files when possible.
  --help                     Show this message.

This runner launches exactly the shared5908 sensitivity + application set:
  - sensitivity req-size: 8,256,1024,4096,8192 bytes
  - sensitivity resp-size: 8,256,1024,4096,8192 bytes
  - sensitivity sparse: density 0/25/50 with sparse clients 1/2/4/8
  - sensitivity CXL latency: +100/+300/+500/+700 ns
  - sensitivity ring size: 16/32/64/128/256/512
  - application: ycsb_a/b/c/d_1k and udb_a/b/c/d
EOF
}

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "$REPO_ROOT"

ROOT_OUTDIR=""
BINARY="build/X86/gem5.opt"
PREFERRED_DISK_IMAGE="${REPO_ROOT}/files/parsec.shared5908.img"
DISK_IMAGE="$PREFERRED_DISK_IMAGE"
if [[ ! -f "$DISK_IMAGE" ]]; then
  DISK_IMAGE="${REPO_ROOT}/files/parsec.img"
fi
RESTORE_CHECKPOINT="${REPO_ROOT}/output/shared5908_simcxl_ckpt_c17_minimal/latest"
PARALLEL_JOBS=17
COUNT_PER_CLIENT=30
WINDOW_SIZE=1
SLOT_COUNT=1024
CLIENT_COUNT=16
BOOT_CPU="KVM"
CPU_TYPE="TIMING"
RECORD_COUNT="10000"
DATASET_SEED="0x9B5D3A4781C26EF1"
WORKLOAD_SEED="0xC7D51A32049EF68B"
CXL_NODE=1
NUM_CPUS=0
TERMINAL_PORT=0
DROP_FIRST_PER_CLIENT=1
SKIP_BUILD=0
SKIP_IMAGE_SETUP=0
SKIP_EXISTING=0
ANY_FAILURES=0
TOTAL_CASES=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --root-outdir)
      ROOT_OUTDIR="$2"
      shift 2
      ;;
    --binary)
      BINARY="$2"
      shift 2
      ;;
    --disk-image)
      DISK_IMAGE="$2"
      shift 2
      ;;
    --restore-checkpoint)
      RESTORE_CHECKPOINT="$2"
      shift 2
      ;;
    --parallel-jobs)
      PARALLEL_JOBS="$2"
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
    --client-count)
      CLIENT_COUNT="$2"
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
    --record-count)
      RECORD_COUNT="$2"
      shift 2
      ;;
    --dataset-seed)
      DATASET_SEED="$2"
      shift 2
      ;;
    --workload-seed)
      WORKLOAD_SEED="$2"
      shift 2
      ;;
    --cxl-node)
      CXL_NODE="$2"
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
    --skip-existing)
      SKIP_EXISTING=1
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

if [[ "$PARALLEL_JOBS" -le 0 ]]; then
  echo "--parallel-jobs must be positive" >&2
  exit 1
fi
if [[ "$COUNT_PER_CLIENT" -le 0 ]]; then
  echo "--count-per-client must be positive" >&2
  exit 1
fi
if [[ "$WINDOW_SIZE" -le 0 ]]; then
  echo "--window-size must be positive" >&2
  exit 1
fi
if [[ "$SLOT_COUNT" -le 0 ]]; then
  echo "--slot-count must be positive" >&2
  exit 1
fi
if [[ "$CLIENT_COUNT" -le 0 ]]; then
  echo "--client-count must be positive" >&2
  exit 1
fi

if [[ -n "$RESTORE_CHECKPOINT" ]]; then
  if [[ ! -d "$RESTORE_CHECKPOINT" ]]; then
    echo "restore checkpoint not found: $RESTORE_CHECKPOINT" >&2
    exit 1
  fi
  RESTORE_CHECKPOINT="$(cd "$RESTORE_CHECKPOINT" && pwd)"
fi

if [[ -z "$ROOT_OUTDIR" ]]; then
  ROOT_OUTDIR="output/shared5908_sensitivity_app_$(date +%Y%m%d_%H%M%S)"
fi
mkdir -p "$ROOT_OUTDIR"
ROOT_OUTDIR="$(cd "$ROOT_OUTDIR" && pwd)"

SUMMARY_CSV="$ROOT_OUTDIR/summary.csv"
STEADY_CSV="$ROOT_OUTDIR/steady_summary.csv"
FAIL_CSV="$ROOT_OUTDIR/failures.csv"
RUN_LOG="$ROOT_OUTDIR/run.log"
RESULTS_LOCK="$ROOT_OUTDIR/.results.lock"
CASE_MANIFEST="$ROOT_OUTDIR/cases.tsv"

rm -f "$SUMMARY_CSV" "$STEADY_CSV" "$FAIL_CSV" "$CASE_MANIFEST"
: >"$RUN_LOG"

log_msg() {
  printf '[%s] %s\n' "$(date '+%F %T')" "$*" | tee -a "$RUN_LOG"
}

append_case_manifest_line() {
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$1" "$2" "$3" "$4" "$5" "$6" "$7" "$8" "$9" "${10}" "${11}" "${12}" "${13}" \
    >>"$CASE_MANIFEST"
  TOTAL_CASES=$((TOTAL_CASES + 1))
}

queue_micro_case() {
  local suite_dir="$1"
  local client_count="$2"
  local req_bytes="$3"
  local resp_bytes="$4"
  local req_min_bytes="${5:--}"
  local req_max_bytes="${6:--}"
  local resp_min_bytes="${7:--}"
  local resp_max_bytes="${8:--}"
  local slot_count="${9:-$SLOT_COUNT}"
  local sparse_level_pct="${10:-0}"
  local sparse_client_count="${11:-0}"
  local cxl_latency="${12:-0ns}"

  append_case_manifest_line \
    "$suite_dir" "$client_count" "$req_bytes" "$resp_bytes" \
    "$req_min_bytes" "$req_max_bytes" "$resp_min_bytes" "$resp_max_bytes" \
    "$slot_count" "$sparse_level_pct" "$sparse_client_count" "$cxl_latency" "-"
}

queue_profile_case() {
  local suite_dir="$1"
  local profile="$2"
  local client_count="${3:-$CLIENT_COUNT}"
  local slot_count="${4:-$SLOT_COUNT}"

  append_case_manifest_line \
    "$suite_dir" "$client_count" "-" "-" \
    "-" "-" "-" "-" \
    "$slot_count" "0" "0" "0ns" "$profile"
}

build_case_manifest() {
  local req_bytes=""
  local resp_bytes=""
  local ring_size=""
  local sparse_level_pct=""
  local sparse_client_count=""
  local latency=""

  : >"$CASE_MANIFEST"
  TOTAL_CASES=0

  for req_bytes in 8 256 1024 4096 8192; do
    queue_micro_case \
      "sensitivity/reqsize_req${req_bytes}_resp230u" \
      "$CLIENT_COUNT" "$req_bytes" 230 - - 115 345
  done

  for resp_bytes in 8 256 1024 4096 8192; do
    queue_micro_case \
      "sensitivity/respsize_req38u_resp${resp_bytes}" \
      "$CLIENT_COUNT" 38 "$resp_bytes" 19 57 - -
  done

  for sparse_level_pct in 0 25 50; do
    for sparse_client_count in 1 2 4 8; do
      if [[ "$sparse_client_count" -gt "$CLIENT_COUNT" ]]; then
        continue
      fi
      queue_micro_case \
        "sensitivity/sparse16_d${sparse_level_pct}_c${sparse_client_count}" \
        "$CLIENT_COUNT" 38 230 19 57 115 345 "$SLOT_COUNT" \
        "$sparse_level_pct" "$sparse_client_count"
    done
  done

  for latency in 100ns 300ns 500ns 700ns; do
    queue_micro_case \
      "sensitivity/cxl_latency_${latency}" \
      "$CLIENT_COUNT" 38 230 19 57 115 345 "$SLOT_COUNT" \
      0 0 "$latency"
  done

  for ring_size in 16 32 64 128 256 512; do
    queue_micro_case \
      "sensitivity/ringsize_s${ring_size}" \
      "$CLIENT_COUNT" 38 230 19 57 115 345 "$ring_size"
  done

  queue_profile_case "application/ycsb_a_1k" "ycsb_a_1k" "$CLIENT_COUNT"
  queue_profile_case "application/ycsb_b_1k" "ycsb_b_1k" "$CLIENT_COUNT"
  queue_profile_case "application/ycsb_c_1k" "ycsb_c_1k" "$CLIENT_COUNT"
  queue_profile_case "application/ycsb_d_1k" "ycsb_d_1k" "$CLIENT_COUNT"
  queue_profile_case "application/udb_a" "udb_a" "$CLIENT_COUNT"
  queue_profile_case "application/udb_b" "udb_b" "$CLIENT_COUNT"
  queue_profile_case "application/udb_c" "udb_c" "$CLIENT_COUNT"
  queue_profile_case "application/udb_d" "udb_d" "$CLIENT_COUNT"
}

normalize_optional() {
  local value="$1"
  if [[ "$value" == "-" ]]; then
    printf '%s\n' ""
  else
    printf '%s\n' "$value"
  fi
}

size_tag() {
  local base_bytes="$1"
  local min_bytes="$2"
  local max_bytes="$3"
  local effective_min="$base_bytes"
  local effective_max="$base_bytes"

  if [[ -n "$min_bytes" ]]; then
    effective_min="$min_bytes"
  fi
  if [[ -n "$max_bytes" ]]; then
    effective_max="$max_bytes"
  fi

  if [[ "$effective_min" != "$effective_max" ]]; then
    printf 'u%s-%s\n' "$effective_min" "$effective_max"
  else
    printf 'b%s\n' "$base_bytes"
  fi
}

outdir_for_case() {
  local suite_dir="$1"
  local client_count="$2"
  local req_bytes="$3"
  local resp_bytes="$4"
  local req_min_bytes="$5"
  local req_max_bytes="$6"
  local resp_min_bytes="$7"
  local resp_max_bytes="$8"
  local slot_count="$9"
  local sparse_level_pct="${10}"
  local sparse_client_count="${11}"
  local cxl_latency="${12}"
  local profile="${13}"
  local req_tag=""
  local resp_tag=""
  local sparse_suffix=""
  local latency_suffix=""

  if [[ -n "$profile" ]]; then
    printf '%s\n' \
      "$ROOT_OUTDIR/${suite_dir}/shared_profile_${profile}_s${slot_count}_c${client_count}_r${COUNT_PER_CLIENT}"
    return 0
  fi

  req_tag="$(size_tag "$req_bytes" "$req_min_bytes" "$req_max_bytes")"
  resp_tag="$(size_tag "$resp_bytes" "$resp_min_bytes" "$resp_max_bytes")"

  if [[ "$sparse_client_count" -gt 0 ]]; then
    sparse_suffix="_sd${sparse_level_pct}_sc${sparse_client_count}"
  fi
  if [[ "$cxl_latency" != "0ns" ]]; then
    latency_suffix="_cxl${cxl_latency}"
  fi

  printf '%s\n' \
    "$ROOT_OUTDIR/${suite_dir}/shared_s${slot_count}_req${req_tag}_resp${resp_tag}${latency_suffix}${sparse_suffix}_c${client_count}_r${COUNT_PER_CLIENT}"
}

has_success_result_json() {
  local result_json="$1"
  [[ -f "$result_json" ]] || return 1
  rg -q '"status"[[:space:]]*:[[:space:]]*"success"' "$result_json" 2>/dev/null
}

prepare_runner_prereqs() {
  if [[ "$SKIP_BUILD" -eq 0 ]]; then
    log_msg "BUILD binary=${BINARY}"
    scons "$BINARY" -j"$(nproc)"
  fi

  if [[ "$SKIP_IMAGE_SETUP" -eq 0 ]]; then
    if [[ ! -f "$DISK_IMAGE" ]]; then
      echo "disk image not found: $DISK_IMAGE" >&2
      exit 1
    fi
    log_msg "SETUP-IMAGE disk=${DISK_IMAGE}"
    bash tools/setup_hydrarpc_shared_5908_disk_image.sh "$DISK_IMAGE"
  fi
}

run_case() {
  local suite_dir="$1"
  local client_count="$2"
  local req_bytes="$3"
  local resp_bytes="$4"
  local req_min_bytes="$5"
  local req_max_bytes="$6"
  local resp_min_bytes="$7"
  local resp_max_bytes="$8"
  local slot_count="$9"
  local sparse_level_pct="${10}"
  local sparse_client_count="${11}"
  local cxl_latency="${12}"
  local profile="${13}"
  local outdir=""
  local console_log=""
  local runner_rc=0
  local cmd=()

  outdir="$(outdir_for_case \
    "$suite_dir" "$client_count" "$req_bytes" "$resp_bytes" \
    "$req_min_bytes" "$req_max_bytes" "$resp_min_bytes" "$resp_max_bytes" \
    "$slot_count" "$sparse_level_pct" "$sparse_client_count" "$cxl_latency" "$profile")"
  console_log="$outdir/console.log"

  mkdir -p "$outdir"
  log_msg "START suite=${suite_dir} profile=${profile} client_count=${client_count} outdir=${outdir}"

  if [[ "$SKIP_EXISTING" -eq 1 ]] && has_success_result_json "$outdir/result.json"; then
    log_msg "REUSE-SUMMARY suite=${suite_dir} profile=${profile} client_count=${client_count} outdir=${outdir}"
    return 0
  fi

  cmd=(
    bash tools/run_e2e_hydrarpc_shared_5908.sh
    --binary "$BINARY"
    --restore-checkpoint "$RESTORE_CHECKPOINT"
    --boot-cpu "$BOOT_CPU"
    --cpu-type "$CPU_TYPE"
    --client-count "$client_count"
    --count-per-client "$COUNT_PER_CLIENT"
    --window-size "$WINDOW_SIZE"
    --slot-count "$slot_count"
    --cxl-node "$CXL_NODE"
    --outdir "$outdir"
    --terminal-port "$TERMINAL_PORT"
    --skip-build
    --skip-image-setup
    --sparse-level-pct "$sparse_level_pct"
    --sparse-client-count "$sparse_client_count"
    --cxl-bridge-extra-latency "$cxl_latency"
  )

  if [[ -n "$DISK_IMAGE" ]]; then
    cmd+=(--disk-image "$DISK_IMAGE")
  fi
  if [[ "$NUM_CPUS" -gt 0 ]]; then
    cmd+=(--num-cpus "$NUM_CPUS")
  fi

  if [[ -n "$profile" ]]; then
    cmd+=(--profile "$profile")
    cmd+=(--record-count "$RECORD_COUNT")
    cmd+=(--dataset-seed "$DATASET_SEED")
    cmd+=(--workload-seed "$WORKLOAD_SEED")
  else
    cmd+=(--req-bytes "$req_bytes" --resp-bytes "$resp_bytes")
    if [[ -n "$req_min_bytes" ]]; then
      cmd+=(--req-min-bytes "$req_min_bytes")
    fi
    if [[ -n "$req_max_bytes" ]]; then
      cmd+=(--req-max-bytes "$req_max_bytes")
    fi
    if [[ -n "$resp_min_bytes" ]]; then
      cmd+=(--resp-min-bytes "$resp_min_bytes")
    fi
    if [[ -n "$resp_max_bytes" ]]; then
      cmd+=(--resp-max-bytes "$resp_max_bytes")
    fi
  fi

  set +e
  "${cmd[@]}" >"$console_log" 2>&1
  runner_rc=$?
  set -e
  printf '%s\n' "$runner_rc" >"$outdir/runner.exitcode"

  if [[ "$runner_rc" -ne 0 ]]; then
    log_msg "RUN-FAIL suite=${suite_dir} profile=${profile} client_count=${client_count} rc=${runner_rc} outdir=${outdir}"
    return "$runner_rc"
  fi

  return 0
}

process_case() {
  local suite_dir="$1"
  local client_count="$2"
  local req_bytes="$3"
  local resp_bytes="$4"
  local req_min_bytes="$5"
  local req_max_bytes="$6"
  local resp_min_bytes="$7"
  local resp_max_bytes="$8"
  local slot_count="$9"
  local sparse_level_pct="${10}"
  local sparse_client_count="${11}"
  local cxl_latency="${12}"
  local profile="${13}"
  local outdir=""
  local log_path=""
  local summary_text=""
  local summary_rc=0
  local expected_total_requests=$((client_count * COUNT_PER_CLIENT))

  outdir="$(outdir_for_case \
    "$suite_dir" "$client_count" "$req_bytes" "$resp_bytes" \
    "$req_min_bytes" "$req_max_bytes" "$resp_min_bytes" "$resp_max_bytes" \
    "$slot_count" "$sparse_level_pct" "$sparse_client_count" "$cxl_latency" "$profile")"
  log_path="$outdir/hydrarpc_shared.result.log"
  if [[ ! -f "$log_path" ]]; then
    log_path="$outdir/board.pc.com_1.device"
  fi

  if [[ "$SKIP_EXISTING" -eq 1 ]] && has_success_result_json "$outdir/result.json"; then
    return 0
  fi

  if [[ ! -f "$log_path" ]]; then
    log_msg "MISSING-LOG suite=${suite_dir} profile=${profile} client_count=${client_count} outdir=${outdir}"
    return 1
  fi

  if [[ "$sparse_client_count" -gt 0 && "$sparse_level_pct" -lt 100 ]]; then
    local sparse_request_count=$(((COUNT_PER_CLIENT * sparse_level_pct + 50) / 100))
    expected_total_requests=$((((client_count - sparse_client_count) * COUNT_PER_CLIENT) + (sparse_client_count * sparse_request_count)))
  fi

  exec {results_fd}> "$RESULTS_LOCK"
  flock "$results_fd"
  set +e
  summary_text="$(
    python3 tools/summarize_hydrarpc_multiclient.py \
      --log "$log_path" \
      --experiment shared_5908_classic \
      --client-count "$client_count" \
      --count-per-client "$COUNT_PER_CLIENT" \
      --expected-total-requests "$expected_total_requests" \
      --drop-first-per-client "$DROP_FIRST_PER_CLIENT" \
      --csv "$SUMMARY_CSV" \
      --steady-csv "$STEADY_CSV" \
      --fail-csv "$FAIL_CSV" \
      --outdir "$outdir" \
      --result-json "$outdir/result.json" \
      --extra-field "category=${suite_dir%%/*}" \
      --extra-field "suite=$suite_dir" \
      --extra-field "req_bytes=$req_bytes" \
      --extra-field "resp_bytes=$resp_bytes" \
      --extra-field "req_min_bytes=$req_min_bytes" \
      --extra-field "req_max_bytes=$req_max_bytes" \
      --extra-field "resp_min_bytes=$resp_min_bytes" \
      --extra-field "resp_max_bytes=$resp_max_bytes" \
      --extra-field "slot_count=$slot_count" \
      --extra-field "request_density_pct=$sparse_level_pct" \
      --extra-field "sparse_client_count=$sparse_client_count" \
      --extra-field "cxl_bridge_extra_latency=$cxl_latency" \
      --extra-field "profile=$profile" \
      --extra-field "record_count=$RECORD_COUNT" \
      --extra-field "dataset_seed=$DATASET_SEED" \
      --extra-field "workload_seed=$WORKLOAD_SEED" \
      --extra-field "window_size=$WINDOW_SIZE"
  )"
  summary_rc=$?
  set -e
  flock -u "$results_fd"
  exec {results_fd}>&-

  if [[ "$summary_rc" -ne 0 ]]; then
    log_msg "SUMMARY-FAIL suite=${suite_dir} profile=${profile} client_count=${client_count} rc=${summary_rc} outdir=${outdir}"
    printf '%s\n' "$summary_text" | tee -a "$RUN_LOG"
    return 1
  fi

  printf '%s\n' "$summary_text" | tee -a "$RUN_LOG"
  log_msg "END suite=${suite_dir} profile=${profile} client_count=${client_count} outdir=${outdir}"
  return 0
}

run_and_process_case() {
  local suite_dir="$1"
  local client_count="$2"
  local req_bytes="$3"
  local resp_bytes="$4"
  local req_min_bytes="$5"
  local req_max_bytes="$6"
  local resp_min_bytes="$7"
  local resp_max_bytes="$8"
  local slot_count="$9"
  local sparse_level_pct="${10}"
  local sparse_client_count="${11}"
  local cxl_latency="${12}"
  local profile="${13}"

  run_case \
    "$suite_dir" "$client_count" "$req_bytes" "$resp_bytes" \
    "$req_min_bytes" "$req_max_bytes" "$resp_min_bytes" "$resp_max_bytes" \
    "$slot_count" "$sparse_level_pct" "$sparse_client_count" "$cxl_latency" "$profile"
  process_case \
    "$suite_dir" "$client_count" "$req_bytes" "$resp_bytes" \
    "$req_min_bytes" "$req_max_bytes" "$resp_min_bytes" "$resp_max_bytes" \
    "$slot_count" "$sparse_level_pct" "$sparse_client_count" "$cxl_latency" "$profile"
}

wait_for_slot() {
  while [[ "$(jobs -pr | wc -l)" -ge "$PARALLEL_JOBS" ]]; do
    if ! wait -n; then
      ANY_FAILURES=1
    fi
  done
}

prepare_runner_prereqs
build_case_manifest
log_msg "QUEUED total_cases=${TOTAL_CASES} manifest=${CASE_MANIFEST}"

while IFS=$'\t' read -r suite_dir client_count req_bytes resp_bytes req_min_bytes req_max_bytes resp_min_bytes resp_max_bytes slot_count sparse_level_pct sparse_client_count cxl_latency profile; do
  req_bytes="$(normalize_optional "$req_bytes")"
  resp_bytes="$(normalize_optional "$resp_bytes")"
  req_min_bytes="$(normalize_optional "$req_min_bytes")"
  req_max_bytes="$(normalize_optional "$req_max_bytes")"
  resp_min_bytes="$(normalize_optional "$resp_min_bytes")"
  resp_max_bytes="$(normalize_optional "$resp_max_bytes")"
  profile="$(normalize_optional "$profile")"

  run_and_process_case \
    "$suite_dir" "$client_count" "$req_bytes" "$resp_bytes" \
    "$req_min_bytes" "$req_max_bytes" "$resp_min_bytes" "$resp_max_bytes" \
    "$slot_count" "$sparse_level_pct" "$sparse_client_count" "$cxl_latency" "$profile" &
  wait_for_slot
done <"$CASE_MANIFEST"

while [[ "$(jobs -pr | wc -l)" -gt 0 ]]; do
  if ! wait -n; then
    ANY_FAILURES=1
  fi
done

if [[ "$ANY_FAILURES" -ne 0 ]]; then
  log_msg "COMPLETE status=failure root_outdir=${ROOT_OUTDIR}"
  exit 1
fi

log_msg "COMPLETE status=success root_outdir=${ROOT_OUTDIR}"
