#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage:
  tools/run_shared_multirepo_pool.sh [options]

Coordinate three independent shared/sparse experiment pools with one global
parallelism cap. Each project keeps using its own disk image and its own
checkpoint set; this wrapper only multiplexes single-run commands.

Options:
  --pool-root <dir>       Scheduler metadata root.
                          Default: output/SHARED/multi_repo_pool_<timestamp>
  --parallel-jobs <N>     Global max concurrent gem5 jobs. Default: 15
  --skip-simcxl           Do not queue SimCXL main-project tasks.
  --prepare-only          Generate/import manifests but do not launch jobs.
  --skip-import           Do not import ready shared5908 moti runs.
  --help                  Show this message.

Project-local outputs:
  - backup/SimCXL:
      /home/wq/sh/backup/SimCXL/output/SHARED
  - baseline-simcxl:
      /home/wq/sh/backup/baseline-simcxl/output/noncc_dedicated_sparse_retest_multirepo
  - SimCXL:
      /home/wq/sh/SimCXL/output/shared_sparse_retest_multirepo
EOF
}

SIM5908_REPO="/home/wq/sh/backup/SimCXL"
BASELINE_REPO="/home/wq/sh/backup/baseline-simcxl"
SIMCXL_REPO="/home/wq/sh/SimCXL"

SIM5908_OUTPUT_ROOT="${SIM5908_REPO}/output/SHARED"
BASELINE_OUTPUT_ROOT="${BASELINE_REPO}/output/noncc_dedicated_sensitivity_aligned_multirepo"
SIMCXL_OUTPUT_ROOT="${SIMCXL_REPO}/output/simcxl_sensitivity_aligned_multirepo"

SIM5908_CKPT_ROOT="${SIM5908_REPO}/output"
BASELINE_CKPT_ROOT="${BASELINE_REPO}/output/motivation_m2/checkpoints/classic_n34/latest"
SIMCXL_CKPT_DIR="${SIMCXL_REPO}/output/rpc_current_flat_queue_20260403_222258/checkpoints/clients_32_lanes_32_mq_1024_cxlp_0ns"

POOL_ROOT=""
PARALLEL_JOBS=15
SKIP_SIMCXL=0
PREPARE_ONLY=0
SKIP_IMPORT=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --pool-root)
      POOL_ROOT="$2"
      shift 2
      ;;
    --parallel-jobs)
      PARALLEL_JOBS="$2"
      shift 2
      ;;
    --skip-simcxl)
      SKIP_SIMCXL=1
      shift 1
      ;;
    --prepare-only)
      PREPARE_ONLY=1
      shift 1
      ;;
    --skip-import)
      SKIP_IMPORT=1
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

if [[ -z "$POOL_ROOT" ]]; then
  POOL_ROOT="${SIM5908_OUTPUT_ROOT}/multi_repo_pool_$(date +%Y%m%d_%H%M%S)"
fi
mkdir -p "$POOL_ROOT"
POOL_ROOT="$(cd "$POOL_ROOT" && pwd)"

LOG_PATH="${POOL_ROOT}/pool.log"
MANIFEST_5908="${POOL_ROOT}/shared5908_tasks.tsv"
MANIFEST_BASELINE="${POOL_ROOT}/baseline_sparse_tasks.tsv"
MANIFEST_SIMCXL="${POOL_ROOT}/simcxl_sparse_tasks.tsv"
COMBINED_MANIFEST="${POOL_ROOT}/combined_tasks.tsv"
IMPORT_LOG="${POOL_ROOT}/import.log"

declare -A BLOCKED_5908_DESTS=()

log_msg() {
  printf '[%s] %s\n' "$(date '+%F %T')" "$*" | tee -a "$LOG_PATH"
}

shell_join() {
  local joined=""
  printf -v joined '%q ' "$@"
  printf '%s\n' "${joined% }"
}

shared5908_log_path() {
  local outdir="$1"
  if [[ -f "$outdir/hydrarpc_shared.result.log" ]]; then
    printf '%s\n' "$outdir/hydrarpc_shared.result.log"
  else
    printf '%s\n' "$outdir/board.pc.com_1.device"
  fi
}

has_guest_rc_zero() {
  local log_file="$1"
  [[ -f "$log_file" ]] || return 1
  rg -q 'guest_command_rc=0' "$log_file"
}

has_result_json_success() {
  local result_json="$1"
  [[ -f "$result_json" ]] || return 1
  rg -q '"status"[[:space:]]*:[[:space:]]*"success"' "$result_json" 2>/dev/null
}

resolve_baseline_checkpoint_dir() {
  local checkpoint_path_file="${BASELINE_CKPT_ROOT}/checkpoint.path"

  if [[ -f "$checkpoint_path_file" ]]; then
    cat "$checkpoint_path_file"
    return 0
  fi

  printf '%s\n' "$BASELINE_CKPT_ROOT"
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

shared5908_outdir() {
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
      "${SIM5908_OUTPUT_ROOT}/${suite_dir}/shared_profile_${profile}_s${slot_count}_c${client_count}_r30"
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
    "${SIM5908_OUTPUT_ROOT}/${suite_dir}/shared_s${slot_count}_req${req_tag}_resp${resp_tag}${latency_suffix}${sparse_suffix}_c${client_count}_r30"
}

shared5908_expected_total() {
  local client_count="$1"
  local sparse_level_pct="$2"
  local sparse_client_count="$3"
  local count_per_client=30
  local expected_total=$((client_count * count_per_client))

  if [[ "$sparse_client_count" -gt 0 && "$sparse_level_pct" -lt 100 ]]; then
    local sparse_request_count=$(((count_per_client * sparse_level_pct + 50) / 100))
    expected_total=$((((client_count - sparse_client_count) * count_per_client) +
                     (sparse_client_count * sparse_request_count)))
  fi

  printf '%s\n' "$expected_total"
}

summarize_shared5908_outdir() {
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
  local outdir="${14}"
  local category="${suite_dir%%/*}"
  local drop_first=1
  local expected_total=""
  local log_file=""

  log_file="$(shared5908_log_path "$outdir")"
  [[ -f "$log_file" ]] || return 1

  if [[ -n "$profile" ]]; then
    drop_first=5
  fi
  expected_total="$(shared5908_expected_total "$client_count" "$sparse_level_pct" "$sparse_client_count")"

  (
    cd "$SIM5908_REPO"
    python3 tools/summarize_hydrarpc_multiclient.py \
      --log "$log_file" \
      --experiment shared_5908_classic \
      --client-count "$client_count" \
      --count-per-client 30 \
      --expected-total-requests "$expected_total" \
      --drop-first-per-client "$drop_first" \
      --outdir "$outdir" \
      --result-json "$outdir/result.json" \
      --extra-field "category=$category" \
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
      --extra-field "record_count=10000" \
      --extra-field "dataset_seed=0x9B5D3A4781C26EF1" \
      --extra-field "workload_seed=0xC7D51A32049EF68B" \
      --extra-field "window_size=16" \
      >/dev/null
  )
}

baseline_expected_total() {
  local client_count=32
  local slow_client_count=0
  local slow_count_per_client=0
  local count_per_client=30

  if [[ "$#" -eq 2 ]]; then
    slow_client_count="$1"
    slow_count_per_client="$2"
  else
    client_count="$1"
    slow_client_count="$2"
    slow_count_per_client="$3"
  fi

  printf '%s\n' $((((client_count - slow_client_count) * count_per_client) +
                  (slow_client_count * slow_count_per_client)))
}

summarize_baseline_outdir() {
  local outdir="$1"
  local slow_client_count="$2"
  local slow_count_per_client="$3"
  local expected_total=""
  local log_file="${outdir}/hydrarpc_dedicated.result.log"

  [[ -f "$log_file" ]] || return 1
  expected_total="$(baseline_expected_total "$slow_client_count" "$slow_count_per_client")"

  (
    cd "$BASELINE_REPO"
    python3 tools/summarize_hydrarpc_multiclient.py \
      --log "$log_file" \
      --experiment dedicated \
      --client-count 32 \
      --count-per-client 30 \
      --expected-total-requests "$expected_total" \
      --outdir "$outdir" \
      --result-json "$outdir/result.json" \
      --extra-field "category=sensitivity" \
      --extra-field "suite=sensitivity/sparse32_sc${slow_client_count}_sq${slow_count_per_client}" \
      --extra-field "req_bytes=64" \
      --extra-field "resp_bytes=64" \
      --extra-field "slot_count=1024" \
      --extra-field "slow_client_count=$slow_client_count" \
      --extra-field "slow_count_per_client=$slow_count_per_client" \
      --extra-field "slow_send_gap_ns=20000" \
      --extra-field "window_size=16" \
      >/dev/null
  )
}

maybe_summarize_existing_baseline() {
  local outdir="$1"
  local slow_client_count="$2"
  local slow_count_per_client="$3"

  if has_result_json_success "$outdir/result.json"; then
    return 0
  fi
  if has_guest_rc_zero "$outdir/hydrarpc_dedicated.result.log"; then
    summarize_baseline_outdir "$outdir" "$slow_client_count" "$slow_count_per_client"
  fi
}

maybe_summarize_existing_5908() {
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
  local outdir="${14}"

  if has_result_json_success "$outdir/result.json"; then
    return 0
  fi
  if has_guest_rc_zero "$outdir/hydrarpc_shared.result.log" ||
     has_guest_rc_zero "$outdir/board.pc.com_1.device"; then
    summarize_shared5908_outdir \
      "$suite_dir" "$client_count" "$req_bytes" "$resp_bytes" \
      "$req_min_bytes" "$req_max_bytes" "$resp_min_bytes" "$resp_max_bytes" \
      "$slot_count" "$sparse_level_pct" "$sparse_client_count" "$cxl_latency" \
      "$profile" "$outdir"
  fi
}

import_ready_shared5908_moti() {
  local sources=(
    "${SIM5908_REPO}/output/shared5908_reval_fix_c1_r30_20260405"
    "${SIM5908_REPO}/output/shared5908_reval_fix_c2_r30_20260405"
    "${SIM5908_REPO}/output/shared5908_reval_fix_c4_v2_20260405"
    "${SIM5908_REPO}/output/shared5908_reval_fix_c8_v1_20260405"
    "${SIM5908_REPO}/output/shared5908_reval_fix_c16_v1_20260405"
    "${SIM5908_REPO}/output/shared5908_reval_fix_c32_v1_20260405"
  )
  local destinations=(
    "${SIM5908_OUTPUT_ROOT}/moti/req64_resp64/shared_s1024_reqb64_respb64_c1_r30"
    "${SIM5908_OUTPUT_ROOT}/moti/req64_resp64/shared_s1024_reqb64_respb64_c2_r30"
    "${SIM5908_OUTPUT_ROOT}/moti/req64_resp64/shared_s1024_reqb64_respb64_c4_r30"
    "${SIM5908_OUTPUT_ROOT}/moti/req64_resp64/shared_s1024_reqb64_respb64_c8_r30"
    "${SIM5908_OUTPUT_ROOT}/moti/req64_resp64/shared_s1024_reqb64_respb64_c16_r30"
    "${SIM5908_OUTPUT_ROOT}/moti/req64_resp64/shared_s1024_reqb64_respb64_c32_r30"
  )
  local clients=(1 2 4 8 16 32)
  local i=0
  local src=""
  local dst=""
  local client_count=0

  : >"$IMPORT_LOG"
  for i in "${!sources[@]}"; do
    src="${sources[$i]}"
    dst="${destinations[$i]}"
    client_count="${clients[$i]}"

    mkdir -p "$(dirname "$dst")"

    if has_result_json_success "$dst/result.json"; then
      printf 'reuse\t%s\t%s\n' "$src" "$dst" >>"$IMPORT_LOG"
      continue
    fi

    if [[ -d "$dst" ]]; then
      maybe_summarize_existing_5908 \
        "moti/req64_resp64" "$client_count" 64 64 "" "" "" "" \
        1024 100 0 0ns "" "$dst"
      printf 'existing\t%s\t%s\n' "$src" "$dst" >>"$IMPORT_LOG"
      continue
    fi

    if [[ -d "$src" ]] &&
       (has_guest_rc_zero "$src/hydrarpc_shared.result.log" ||
        has_guest_rc_zero "$src/board.pc.com_1.device"); then
      mv "$src" "$dst"
      maybe_summarize_existing_5908 \
        "moti/req64_resp64" "$client_count" 64 64 "" "" "" "" \
        1024 100 0 0ns "" "$dst"
      printf 'imported\t%s\t%s\n' "$src" "$dst" >>"$IMPORT_LOG"
      continue
    fi

    BLOCKED_5908_DESTS["$dst"]=1
    printf 'pending\t%s\t%s\n' "$src" "$dst" >>"$IMPORT_LOG"
  done
}

append_task() {
  local manifest="$1"
  local project="$2"
  local label="$3"
  local workdir="$4"
  local command="$5"
  printf '%s\t%s\t%s\t%s\n' "$project" "$label" "$workdir" "$command" >>"$manifest"
}

generate_shared5908_tasks() {
  : >"$MANIFEST_5908"
  printf 'project\tlabel\tworkdir\tcommand\n' >>"$MANIFEST_5908"

  local suite_dir=""
  local client_count=0
  local req_bytes=""
  local resp_bytes=""
  local req_min=""
  local req_max=""
  local resp_min=""
  local resp_max=""
  local slot_count=1024
  local sparse_level=100
  local sparse_clients=0
  local cxl_latency="0ns"
  local profile=""
  local outdir=""
  local label=""
  local ckpt=""
  local -a run_cmd=()
  local -a sum_cmd=()
  local cmd=""

  add_5908_case() {
    suite_dir="$1"
    client_count="$2"
    req_bytes="$3"
    resp_bytes="$4"
    req_min="$5"
    req_max="$6"
    resp_min="$7"
    resp_max="$8"
    slot_count="$9"
    sparse_level="${10}"
    sparse_clients="${11}"
    cxl_latency="${12}"
    profile="${13}"

    outdir="$(shared5908_outdir \
      "$suite_dir" "$client_count" "$req_bytes" "$resp_bytes" \
      "$req_min" "$req_max" "$resp_min" "$resp_max" \
      "$slot_count" "$sparse_level" "$sparse_clients" "$cxl_latency" "$profile")"

    if [[ -n "${BLOCKED_5908_DESTS[$outdir]:-}" ]]; then
      log_msg "BLOCK shared5908 label=${suite_dir} client_count=${client_count} outdir=${outdir}"
      return 0
    fi

    mkdir -p "$(dirname "$outdir")"
    maybe_summarize_existing_5908 \
      "$suite_dir" "$client_count" "$req_bytes" "$resp_bytes" \
      "$req_min" "$req_max" "$resp_min" "$resp_max" "$slot_count" \
      "$sparse_level" "$sparse_clients" "$cxl_latency" "$profile" "$outdir"

    if has_result_json_success "$outdir/result.json"; then
      return 0
    fi

    ckpt="${SIM5908_CKPT_ROOT}/shared5908_simcxl_ckpt_c$((client_count + 1))_minimal/latest"
    if [[ ! -d "$ckpt" ]]; then
      echo "missing shared5908 checkpoint: $ckpt" >&2
      exit 1
    fi

    label="${suite_dir//\//__}"
    if [[ -n "$profile" ]]; then
      label+="_${profile}"
    fi
    if [[ "$sparse_clients" -gt 0 ]]; then
      label+="_sd${sparse_level}_sc${sparse_clients}"
    fi
    if [[ "$cxl_latency" != "0ns" ]]; then
      label+="_${cxl_latency}"
    fi
    label+="_c${client_count}"

    run_cmd=(
      bash tools/run_e2e_hydrarpc_shared_5908.sh
      --outdir "$outdir"
      --restore-checkpoint "$ckpt"
      --skip-image-setup
      --skip-build
      --client-count "$client_count"
      --count-per-client 30
      --window-size 16
      --slot-count "$slot_count"
      --sparse-level-pct "$sparse_level"
      --sparse-client-count "$sparse_clients"
      --cxl-bridge-extra-latency "$cxl_latency"
      --terminal-port 0
    )

    if [[ -n "$profile" ]]; then
      run_cmd+=(--profile "$profile" --record-count 10000 \
                --dataset-seed 0x9B5D3A4781C26EF1 \
                --workload-seed 0xC7D51A32049EF68B)
    else
      run_cmd+=(--req-bytes "$req_bytes" --resp-bytes "$resp_bytes")
      if [[ -n "$req_min" ]]; then
        run_cmd+=(--req-min-bytes "$req_min")
      fi
      if [[ -n "$req_max" ]]; then
        run_cmd+=(--req-max-bytes "$req_max")
      fi
      if [[ -n "$resp_min" ]]; then
        run_cmd+=(--resp-min-bytes "$resp_min")
      fi
      if [[ -n "$resp_max" ]]; then
        run_cmd+=(--resp-max-bytes "$resp_max")
      fi
    fi

    sum_cmd=(
      bash -lc
      "$(shell_join \
        python3 tools/summarize_hydrarpc_multiclient.py \
        --log "$outdir/hydrarpc_shared.result.log" \
        --experiment shared_5908_classic \
        --client-count "$client_count" \
        --count-per-client 30 \
        --expected-total-requests "$(shared5908_expected_total "$client_count" "$sparse_level" "$sparse_clients")" \
        --drop-first-per-client "$([[ -n "$profile" ]] && printf 5 || printf 1)" \
        --outdir "$outdir" \
        --result-json "$outdir/result.json" \
        --extra-field "category=${suite_dir%%/*}" \
        --extra-field "suite=$suite_dir" \
        --extra-field "req_bytes=$req_bytes" \
        --extra-field "resp_bytes=$resp_bytes" \
        --extra-field "req_min_bytes=$req_min" \
        --extra-field "req_max_bytes=$req_max" \
        --extra-field "resp_min_bytes=$resp_min" \
        --extra-field "resp_max_bytes=$resp_max" \
        --extra-field "slot_count=$slot_count" \
        --extra-field "request_density_pct=$sparse_level" \
        --extra-field "sparse_client_count=$sparse_clients" \
        --extra-field "cxl_bridge_extra_latency=$cxl_latency" \
        --extra-field "profile=$profile" \
        --extra-field "record_count=10000" \
        --extra-field "dataset_seed=0x9B5D3A4781C26EF1" \
        --extra-field "workload_seed=0xC7D51A32049EF68B" \
        --extra-field "window_size=16")"
    )

    cmd="$(shell_join "${run_cmd[@]}") && cd $(printf '%q' "$SIM5908_REPO") && $(printf '%q ' "${sum_cmd[@]}")"
    cmd="${cmd% }"
    append_task "$MANIFEST_5908" "shared5908" "$label" "$SIM5908_REPO" "$cmd"
  }

  for client_count in 16 32; do
    add_5908_case "moti/req64_resp64" "$client_count" 64 64 "" "" "" "" 1024 100 0 0ns ""
  done

  # `100%` sparse density is canonicalized to the moti c16 req64/resp64 point.
  for sparse_level in 0 25 50; do
    for sparse_clients in 1 2 4 8; do
      add_5908_case "moti/sparse16_d${sparse_level}_c${sparse_clients}" 16 64 64 "" "" "" "" 1024 "$sparse_level" "$sparse_clients" 0ns ""
    done
  done

  for client_count in 1 2 4 8 16 32; do
    add_5908_case "overall/req1530_resp315_uniform" "$client_count" 1530 315 765 2295 158 472 1024 100 0 0ns ""
    add_5908_case "overall/req38_resp230_uniform" "$client_count" 38 230 19 57 115 345 1024 100 0 0ns ""
  done

  for req_bytes in 8 64 256 1024 4096 8192; do
    add_5908_case "sensitivity/reqsize_req${req_bytes}_resp230u" 32 "$req_bytes" 230 "" "" 115 345 1024 100 0 0ns ""
  done

  for resp_bytes in 8 64 256 1024 4096 8192; do
    add_5908_case "sensitivity/respsize_req38u_resp${resp_bytes}" 32 38 "$resp_bytes" 19 57 "" "" 1024 100 0 0ns ""
  done

  for slot_count in 16 32 64 128 256 512; do
    add_5908_case "sensitivity/ringsize_s${slot_count}" 32 38 230 19 57 115 345 "$slot_count" 100 0 0ns ""
  done

  # `100%` sparse density is canonicalized to the overall c16 req38/resp230 point.
  for sparse_level in 0 25 50; do
    for sparse_clients in 1 2 4 8; do
      add_5908_case "sensitivity/sparse16_d${sparse_level}_c${sparse_clients}" 16 38 230 19 57 115 345 1024 "$sparse_level" "$sparse_clients" 0ns ""
    done
  done

  for cxl_latency in 100ns 200ns 300ns 400ns 500ns 600ns; do
    add_5908_case "sensitivity/cxl_latency_${cxl_latency}" 32 38 230 19 57 115 345 1024 100 0 "$cxl_latency" ""
  done

  for profile in ycsb_a_1k ycsb_b_1k ycsb_c_1k ycsb_d_1k udb_a udb_b udb_c udb_d; do
    add_5908_case "application/${profile}" 32 "" "" "" "" "" "" 1024 100 0 0ns "$profile"
  done
}

generate_baseline_tasks() {
  : >"$MANIFEST_BASELINE"
  printf 'project\tlabel\tworkdir\tcommand\n' >>"$MANIFEST_BASELINE"

  local slow_client_count=0
  local slow_count_per_client=0
  local density_label=0
  local req_bytes=0
  local resp_bytes=0
  local req_min=""
  local req_max=""
  local resp_min=""
  local resp_max=""
  local client_count=32
  local slot_count=1024
  local cxl_latency="0ns"
  local suite=""
  local outdir=""
  local label=""
  local baseline_ckpt=""
  local -a run_cmd=()
  local -a sum_cmd=()
  local cmd=""

  baseline_ckpt="$(resolve_baseline_checkpoint_dir)"
  if [[ ! -d "$baseline_ckpt" ]]; then
    echo "missing baseline checkpoint: $baseline_ckpt" >&2
    exit 1
  fi

  add_baseline_case() {
    suite="$1"
    label="$2"
    req_bytes="$3"
    resp_bytes="$4"
    req_min="$5"
    req_max="$6"
    resp_min="$7"
    resp_max="$8"
    slot_count="$9"
    slow_client_count="${10}"
    slow_count_per_client="${11}"
    cxl_latency="${12}"
    client_count="${13:-32}"
    outdir="${BASELINE_OUTPUT_ROOT}/${suite}"

    mkdir -p "$(dirname "$outdir")"
    if has_result_json_success "$outdir/result.json"; then
      return 0
    fi

    run_cmd=(
      bash tools/run_e2e_hydrarpc_dedicated.sh
      --outdir "$outdir"
      --restore-checkpoint "$baseline_ckpt"
      --skip-image-setup
      --skip-build
      --client-count "$client_count"
      --count-per-client 30
      --window-size 16
      --num-cpus 34
      --slot-count "$slot_count"
      --req-bytes "$req_bytes"
      --resp-bytes "$resp_bytes"
      --request-transfer-mode staging
      --response-transfer-mode staging
      --cxl-bridge-extra-latency "$cxl_latency"
      --terminal-port 0
    )
    if [[ -n "$req_min" ]]; then
      run_cmd+=(--req-min-bytes "$req_min")
    fi
    if [[ -n "$req_max" ]]; then
      run_cmd+=(--req-max-bytes "$req_max")
    fi
    if [[ -n "$resp_min" ]]; then
      run_cmd+=(--resp-min-bytes "$resp_min")
    fi
    if [[ -n "$resp_max" ]]; then
      run_cmd+=(--resp-max-bytes "$resp_max")
    fi
    if [[ "$slow_client_count" -gt 0 ]]; then
      run_cmd+=(
        --slow-client-count "$slow_client_count"
        --slow-count-per-client "$slow_count_per_client"
        --slow-send-gap-ns 20000
      )
    fi

    sum_cmd=(
      python3 tools/summarize_hydrarpc_multiclient.py
      --log "$outdir/hydrarpc_dedicated.result.log"
      --experiment dedicated
      --client-count "$client_count"
      --count-per-client 30
      --expected-total-requests "$(baseline_expected_total "$client_count" "$slow_client_count" "$slow_count_per_client")"
      --outdir "$outdir"
      --result-json "$outdir/result.json"
      --extra-field "category=${suite%%/*}"
      --extra-field "suite=$suite"
      --extra-field "req_bytes=$req_bytes"
      --extra-field "resp_bytes=$resp_bytes"
      --extra-field "req_min_bytes=$req_min"
      --extra-field "req_max_bytes=$req_max"
      --extra-field "resp_min_bytes=$resp_min"
      --extra-field "resp_max_bytes=$resp_max"
      --extra-field "client_count=$client_count"
      --extra-field "slot_count=$slot_count"
      --extra-field "slow_client_count=$slow_client_count"
      --extra-field "slow_count_per_client=$slow_count_per_client"
      --extra-field "slow_send_gap_ns=$([[ "$slow_client_count" -gt 0 ]] && printf 20000 || printf 0)"
      --extra-field "window_size=16"
      --extra-field "cxl_bridge_extra_latency=$cxl_latency"
    )
    cmd="$(shell_join "${run_cmd[@]}") && cd $(printf '%q' "$BASELINE_REPO") && $(shell_join "${sum_cmd[@]}")"
    append_task "$MANIFEST_BASELINE" "baseline" "$label" "$BASELINE_REPO" "$cmd"
  }

  # `100%` sparse density is canonicalized to the dedicated overall c16 req64/resp64 point.
  for slow_client_count in 1 2 4 8; do
    for slow_count_per_client in 0 8 15; do
      case "$slow_count_per_client" in
        0) density_label=0 ;;
        8) density_label=25 ;;
        15) density_label=50 ;;
        *) density_label="$slow_count_per_client" ;;
      esac
      add_baseline_case \
        "moti/sparse16_d${density_label}_c${slow_client_count}" \
        "moti_sparse16_d${density_label}_c${slow_client_count}" \
        64 64 "" "" "" "" 1024 "$slow_client_count" "$slow_count_per_client" 0ns 16
    done
  done

  for req_bytes in 8 64 256 1024 4096 8192; do
    add_baseline_case \
      "sensitivity/reqsize_req${req_bytes}_resp230u" \
      "reqsize_req${req_bytes}_resp230u" \
      "$req_bytes" 230 "" "" 115 345 1024 0 0 0ns
  done

  for resp_bytes in 8 64 256 1024 4096 8192; do
    add_baseline_case \
      "sensitivity/respsize_req38u_resp${resp_bytes}" \
      "respsize_req38u_resp${resp_bytes}" \
      38 "$resp_bytes" 19 57 "" "" 1024 0 0 0ns
  done

  for slot_count in 16 32 64 128 256 512; do
    add_baseline_case \
      "sensitivity/ringsize_s${slot_count}" \
      "ringsize_s${slot_count}" \
      38 230 19 57 115 345 "$slot_count" 0 0 0ns
  done

  # `100%` sparse density is canonicalized to the overall c16 req38/resp230 point.
  for slow_client_count in 1 2 4 8; do
    for slow_count_per_client in 0 8 15; do
      case "$slow_count_per_client" in
        0) density_label=0 ;;
        8) density_label=25 ;;
        15) density_label=50 ;;
        *) density_label="$slow_count_per_client" ;;
      esac
      add_baseline_case \
        "sensitivity/sparse16_d${density_label}_c${slow_client_count}" \
        "sparse16_d${density_label}_c${slow_client_count}" \
        38 230 19 57 115 345 1024 "$slow_client_count" "$slow_count_per_client" 0ns 16
    done
  done

  for cxl_latency in 100ns 200ns 300ns 400ns 500ns 600ns; do
    add_baseline_case \
      "sensitivity/cxl_latency_${cxl_latency}" \
      "cxl_latency_${cxl_latency}" \
      38 230 19 57 115 345 1024 0 0 "$cxl_latency"
  done
}

simcxl_task_ok() {
  local batch_name="$1"
  local csv_path="${SIMCXL_OUTPUT_ROOT}/${batch_name}/experiments.csv"
  [[ -f "$csv_path" ]] || return 1
  rg -q ',ok$' "$csv_path" || rg -q 'status,.*|.*\bok\b' "$csv_path"
}

generate_simcxl_tasks() {
  : >"$MANIFEST_SIMCXL"
  printf 'project\tlabel\tworkdir\tcommand\n' >>"$MANIFEST_SIMCXL"

  local slow_client_count=0
  local slow_count_per_client=0
  local exp_id=""
  local batch_name=""
  local label=""
  local -a cmd_arr=()
  local cmd=""

  add_simcxl_case() {
    exp_id="$1"
    batch_name="simcxl_${exp_id}"
    if simcxl_task_ok "$batch_name"; then
      return 0
    fi

    label="$exp_id"
    cmd_arr=(
      python3 tests/test-progs/cxl-rpc/scripts/run_rpc_matrix_kvm_timing_ckpt.py
      --repo-root "$SIMCXL_REPO"
      --output-base "output/$(basename "$SIMCXL_OUTPUT_ROOT")"
      --batch-name "$batch_name"
      --checkpoint-dir "$SIMCXL_CKPT_DIR"
      --skip-inject
      --allow-concurrent-runs
      --inter-experiment-sleep-sec 0
      --only-exp-id "$exp_id"
    )
    cmd="$(shell_join "${cmd_arr[@]}")"
    append_task "$MANIFEST_SIMCXL" "simcxl" "$label" "$SIMCXL_REPO" "$cmd"
  }

  for req_bytes in 8 64 256 1024 4096 8192; do
    add_simcxl_case "req${req_bytes}_respu115-345_c32_r30"
  done

  for resp_bytes in 8 64 256 1024 4096 8192; do
    add_simcxl_case "requ19-57_resp${resp_bytes}_c32_r30"
  done

  for slot_count in 16 32 64 128 256 512; do
    add_simcxl_case "requ19-57_respu115-345_c32_r30_mq${slot_count}"
  done

  # `100%` sparse density is canonicalized to the overall c16 req38/resp230 point.
  for slow_client_count in 1 2 4 8; do
    for slow_count_per_client in 0 8 15; do
      if [[ "$slow_count_per_client" -eq 0 ]]; then
        exp_id="requ19-57_respu115-345_c16_r30_slow${slow_client_count}_sq0"
      else
        exp_id="requ19-57_respu115-345_c16_r30_slow${slow_client_count}_sq${slow_count_per_client}_sp16384"
      fi
      add_simcxl_case "$exp_id"
    done
  done

  # `100%` sparse density is canonicalized to the overall c16 req64/resp64 point.
  for slow_client_count in 1 2 4 8; do
    for slow_count_per_client in 0 8 15; do
      if [[ "$slow_count_per_client" -eq 0 ]]; then
        exp_id="req64_resp64_c16_r30_slow${slow_client_count}_sq0"
      else
        exp_id="req64_resp64_c16_r30_slow${slow_client_count}_sq${slow_count_per_client}_sp16384"
      fi
      add_simcxl_case "$exp_id"
    done
  done

  for cxl_latency_ns in 100 200 300 400 500 600; do
    add_simcxl_case "requ19-57_respu115-345_c32_r30_cxlp${cxl_latency_ns}ns"
  done
}

combine_manifests() {
  python3 - "$MANIFEST_5908" "$MANIFEST_BASELINE" "$MANIFEST_SIMCXL" "$COMBINED_MANIFEST" <<'PY'
import csv
import sys
from collections import deque

src_5908, src_baseline, src_simcxl, dst = sys.argv[1:]

def load(path):
    with open(path, "r", encoding="utf-8", newline="") as f:
        rows = list(csv.DictReader(f, delimiter="\t"))
    return deque(rows)

queues = {
    "shared5908": load(src_5908),
    "baseline": load(src_baseline),
    "simcxl": load(src_simcxl),
}
order = ["shared5908", "shared5908", "shared5908", "baseline", "simcxl"]

with open(dst, "w", encoding="utf-8", newline="") as f:
    writer = csv.DictWriter(
        f,
        fieldnames=["project", "label", "workdir", "command"],
        delimiter="\t",
        lineterminator="\n",
    )
    writer.writeheader()
    while any(queues.values()):
        progressed = False
        for project in order:
            if queues[project]:
                writer.writerow(queues[project].popleft())
                progressed = True
        if not progressed:
            break
PY
}

run_pool() {
  local rc=0
  local any_failures=0
  local task_idx=0
  local total_tasks=0
  local project=""
  local label=""
  local workdir=""
  local command=""
  local task_log=""

  total_tasks=$(( $(wc -l < "$COMBINED_MANIFEST") - 1 ))
  log_msg "POOL-START total_tasks=${total_tasks} parallel_jobs=${PARALLEL_JOBS}"

  wait_for_one() {
    local wait_rc=0
    set +e
    wait -n
    wait_rc=$?
    set -e
    if [[ "$wait_rc" -ne 0 ]]; then
      any_failures=1
      log_msg "TASK-FAIL background_rc=${wait_rc}"
    fi
  }

  while IFS=$'\t' read -r project label workdir command; do
    project="${project%$'\r'}"
    label="${label%$'\r'}"
    workdir="${workdir%$'\r'}"
    command="${command%$'\r'}"
    if [[ "$project" == "project" ]]; then
      continue
    fi
    task_idx=$((task_idx + 1))
    task_log="${POOL_ROOT}/task_$(printf '%03d' "$task_idx")_${project}.log"

    (
      printf '[%s] START %s %s\n' "$(date '+%F %T')" "$project" "$label" >>"$task_log"
      cd "$workdir"
      bash -lc "$command" >>"$task_log" 2>&1
      printf '[%s] END %s %s rc=0\n' "$(date '+%F %T')" "$project" "$label" >>"$task_log"
    ) &
    log_msg "TASK-START idx=${task_idx}/${total_tasks} project=${project} label=${label}"

    while [[ "$(jobs -pr | wc -l)" -ge "$PARALLEL_JOBS" ]]; do
      wait_for_one
    done
  done <"$COMBINED_MANIFEST"

  while [[ "$(jobs -pr | wc -l)" -gt 0 ]]; do
    wait_for_one
  done

  if [[ "$any_failures" -ne 0 ]]; then
    log_msg "POOL-END status=failures"
    return 1
  fi

  log_msg "POOL-END status=success"
  return 0
}

: >"$LOG_PATH"
log_msg "POOL-ROOT=${POOL_ROOT}"
log_msg "SIM5908-OUTPUT-ROOT=${SIM5908_OUTPUT_ROOT}"
log_msg "BASELINE-OUTPUT-ROOT=${BASELINE_OUTPUT_ROOT}"
log_msg "SIMCXL-OUTPUT-ROOT=${SIMCXL_OUTPUT_ROOT}"

if [[ "$SKIP_IMPORT" -eq 0 ]]; then
  import_ready_shared5908_moti
else
  log_msg "SKIP-IMPORT enabled"
fi

generate_shared5908_tasks
generate_baseline_tasks
if [[ "$SKIP_SIMCXL" -eq 0 ]]; then
  generate_simcxl_tasks
else
  : >"$MANIFEST_SIMCXL"
  printf 'project\tlabel\tworkdir\tcommand\n' >>"$MANIFEST_SIMCXL"
  log_msg "SKIP-SIMCXL enabled"
fi
combine_manifests

log_msg "TASKS shared5908=$(($(wc -l < "$MANIFEST_5908") - 1)) baseline=$(($(wc -l < "$MANIFEST_BASELINE") - 1)) simcxl=$(($(wc -l < "$MANIFEST_SIMCXL") - 1)) total=$(($(wc -l < "$COMBINED_MANIFEST") - 1))"
log_msg "MANIFEST-5908=${MANIFEST_5908}"
log_msg "MANIFEST-BASELINE=${MANIFEST_BASELINE}"
log_msg "MANIFEST-SIMCXL=${MANIFEST_SIMCXL}"
log_msg "MANIFEST-COMBINED=${COMBINED_MANIFEST}"

if [[ "$PREPARE_ONLY" -eq 1 ]]; then
  log_msg "PREPARE-ONLY done"
  exit 0
fi

run_pool
