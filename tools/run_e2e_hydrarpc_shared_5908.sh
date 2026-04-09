#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage:
  tools/run_e2e_hydrarpc_shared_5908.sh [options]

Options:
  --outdir <dir>           Output directory.
  --binary <path>          gem5 binary. Default: build/X86/gem5.opt
  --disk-image <path>      Guest disk image. Default: repo-local shared5908 image
                           if present, else files/parsec.img
  --boot-cpu <type>        Boot CPU before the first m5 exit: KVM or ATOMIC. Default: KVM
  --cpu-type <type>        CPU type after boot/restore: TIMING or O3. Default: TIMING
  --restore-checkpoint <dir>
                           Restore from an existing classic boot checkpoint and
                           start directly with CPU_TYPE cores.
  --client-count <N>       Number of client processes. Default: 1
  --count-per-client <N>   Requests per client. Default: 30
  --window-size <N>        Max outstanding requests after the first round. Default: 1
  --slot-count <N>         Shared request-ring depth and per-client response depth. Default: 1024
  --req-bytes <N>          Fixed request payload bytes. Default: 64
  --resp-bytes <N>         Fixed response payload bytes. Default: 64
  --req-min-bytes <N>      Optional uniform minimum request payload bytes.
  --req-max-bytes <N>      Optional uniform maximum request payload bytes.
  --resp-min-bytes <N>     Optional uniform minimum response payload bytes.
  --resp-max-bytes <N>     Optional uniform maximum response payload bytes.
  --profile <name>         Optional application profile:
                           ycsb_a_1k, ycsb_b_1k, ycsb_c_1k, ycsb_d_1k,
                           udb_a, udb_b, udb_c, udb_d
  --record-count <N>       Application KV record count. Default: 10000
  --dataset-seed <N>       Application dataset seed. Default: 0x9B5D3A4781C26EF1
  --workload-seed <N>      Application workload seed. Default: 0xC7D51A32049EF68B
  --sparse-client-count <N>
                           Mark the first N client ids as sparse. Default: 0
  --request-density-pct <N>
                           Effective issue density for sparse clients. Default: 100
  --sparse-level-pct <N>   Convenience alias used by the sweep: same as request-density-pct
  --cxl-bridge-extra-latency <lat>
                           Extra Classic host-side CXL bridge latency. Default: 0ns
  --cxl-node <N>           NUMA node used for remote CXL mappings. Default: 1
  --num-cpus <N>           Guest CPU count. Default: auto, or 34 with --restore-checkpoint
  --server-cpu <N>         Server CPU id. Default: client-count
  --terminal-port <N>      Guest COM1 TCP port. Use 0 for the default file-backed log. Default: 0
  --skip-image-setup       Reuse the guest binary already injected into the disk image.
  --skip-build             Skip scons build.
  --guest-cflags <flags>   Host gcc flags used for the injected guest binary.
  --debug-flags <list>     Optional gem5 debug flags.
  --help                   Show this message.

5908-style flows:
  Direct boot + switch:
    tools/run_e2e_hydrarpc_shared_5908.sh [benchmark args]

  Boot checkpoint + restore:
    tools/create_hydrarpc_boot_checkpoint.sh --mode classic \
      --config-path configs/example/gem5_library/x86-cxl-shared-5908-save-checkpoint.py \
      --outdir <ckpt-dir>
    tools/run_e2e_hydrarpc_shared_5908.sh --restore-checkpoint <ckpt-dir>/latest [benchmark args]
EOF
}

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
KERNEL="${REPO_ROOT}/files/vmlinux"
PREFERRED_DISK_IMAGE="${REPO_ROOT}/files/parsec.shared5908.img"
DISK_IMAGE="$PREFERRED_DISK_IMAGE"
if [[ ! -f "$DISK_IMAGE" ]]; then
  DISK_IMAGE="${REPO_ROOT}/files/parsec.img"
fi
CONFIG_PATH="configs/example/gem5_library/x86-cxl-type3-with-classic.py"
GUEST_BINARY_NAME="hydrarpc_shared_5908"
GUEST_SETUP_SCRIPT="tools/setup_hydrarpc_shared_5908_disk_image.sh"
GUEST_WRAPPER="/home/test_code/run_${GUEST_BINARY_NAME}.sh"

OUTDIR="output/hydrarpc_shared_5908_run"
BINARY="build/X86/gem5.opt"
BOOT_CPU="KVM"
CPU_TYPE="TIMING"
RESTORE_CHECKPOINT=""
CLIENT_COUNT=1
COUNT_PER_CLIENT=30
WINDOW_SIZE=1
SLOT_COUNT=1024
REQ_BYTES=64
RESP_BYTES=64
REQ_MIN_BYTES=""
REQ_MAX_BYTES=""
RESP_MIN_BYTES=""
RESP_MAX_BYTES=""
PROFILE=""
RECORD_COUNT="10000"
DATASET_SEED="0x9B5D3A4781C26EF1"
WORKLOAD_SEED="0xC7D51A32049EF68B"
SPARSE_CLIENT_COUNT=0
REQUEST_DENSITY_PCT=100
SPARSE_LEVEL_PCT=""
CXL_BRIDGE_EXTRA_LATENCY="0ns"
CXL_NODE=1
NUM_CPUS=0
SERVER_CPU=-1
TERMINAL_PORT=0
SKIP_IMAGE_SETUP=0
SKIP_BUILD=0
GUEST_CFLAGS=""
DEBUG_FLAGS=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --outdir)
      OUTDIR="$2"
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
    --boot-cpu)
      BOOT_CPU="$2"
      shift 2
      ;;
    --cpu-type)
      CPU_TYPE="$2"
      shift 2
      ;;
    --restore-checkpoint)
      RESTORE_CHECKPOINT="$2"
      shift 2
      ;;
    --client-count)
      CLIENT_COUNT="$2"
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
    --req-bytes)
      REQ_BYTES="$2"
      shift 2
      ;;
    --resp-bytes)
      RESP_BYTES="$2"
      shift 2
      ;;
    --req-min-bytes)
      REQ_MIN_BYTES="$2"
      shift 2
      ;;
    --req-max-bytes)
      REQ_MAX_BYTES="$2"
      shift 2
      ;;
    --resp-min-bytes)
      RESP_MIN_BYTES="$2"
      shift 2
      ;;
    --resp-max-bytes)
      RESP_MAX_BYTES="$2"
      shift 2
      ;;
    --profile)
      PROFILE="$2"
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
    --sparse-client-count)
      SPARSE_CLIENT_COUNT="$2"
      shift 2
      ;;
    --request-density-pct)
      REQUEST_DENSITY_PCT="$2"
      shift 2
      ;;
    --sparse-level-pct)
      SPARSE_LEVEL_PCT="$2"
      shift 2
      ;;
    --cxl-bridge-extra-latency)
      CXL_BRIDGE_EXTRA_LATENCY="$2"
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
    --server-cpu)
      SERVER_CPU="$2"
      shift 2
      ;;
    --terminal-port)
      TERMINAL_PORT="$2"
      shift 2
      ;;
    --skip-image-setup)
      SKIP_IMAGE_SETUP=1
      shift 1
      ;;
    --skip-build)
      SKIP_BUILD=1
      shift 1
      ;;
    --guest-cflags)
      GUEST_CFLAGS="$2"
      shift 2
      ;;
    --debug-flags)
      DEBUG_FLAGS="$2"
      shift 2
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

cd "$REPO_ROOT"

if [[ -n "$RESTORE_CHECKPOINT" ]]; then
  if [[ ! -d "$RESTORE_CHECKPOINT" ]]; then
    echo "restore checkpoint not found: $RESTORE_CHECKPOINT" >&2
    exit 1
  fi
  RESTORE_CHECKPOINT="$(cd "$RESTORE_CHECKPOINT" && pwd)"
fi

if [[ "$NUM_CPUS" -eq 0 ]]; then
  if [[ -n "$RESTORE_CHECKPOINT" ]]; then
    NUM_CPUS=$((CLIENT_COUNT + 1))
  else
    NUM_CPUS=$((CLIENT_COUNT + 2))
    if [[ "$NUM_CPUS" -lt 4 ]]; then
      NUM_CPUS=4
    fi
    if (( NUM_CPUS % 2 != 0 )); then
      NUM_CPUS=$((NUM_CPUS + 1))
    fi
  fi
fi

if [[ "$SERVER_CPU" -lt 0 ]]; then
  SERVER_CPU="$CLIENT_COUNT"
fi

if [[ -n "$SPARSE_LEVEL_PCT" ]]; then
  if [[ "$SPARSE_LEVEL_PCT" -lt 0 || "$SPARSE_LEVEL_PCT" -gt 100 ]]; then
    echo "--sparse-level-pct must be in [0, 100]" >&2
    exit 1
  fi
  REQUEST_DENSITY_PCT="$SPARSE_LEVEL_PCT"
fi

if [[ "$REQUEST_DENSITY_PCT" -lt 0 || "$REQUEST_DENSITY_PCT" -gt 100 ]]; then
  echo "--request-density-pct must be in [0, 100]" >&2
  exit 1
fi

if [[ "$SPARSE_CLIENT_COUNT" -lt 0 || "$SPARSE_CLIENT_COUNT" -gt "$CLIENT_COUNT" ]]; then
  echo "--sparse-client-count must be in [0, client-count]" >&2
  exit 1
fi

EXPECTED_TOTAL_REQUESTS=$((CLIENT_COUNT * COUNT_PER_CLIENT))
if [[ "$SPARSE_CLIENT_COUNT" -gt 0 && "$REQUEST_DENSITY_PCT" -lt 100 ]]; then
  SPARSE_REQUEST_COUNT=$(((COUNT_PER_CLIENT * REQUEST_DENSITY_PCT + 50) / 100))
  EXPECTED_TOTAL_REQUESTS=$((((CLIENT_COUNT - SPARSE_CLIENT_COUNT) * COUNT_PER_CLIENT) + (SPARSE_CLIENT_COUNT * SPARSE_REQUEST_COUNT)))
fi

if [[ "$SKIP_BUILD" -eq 0 ]]; then
  scons "$BINARY" -j"$(nproc)"
fi

if [[ "$SKIP_IMAGE_SETUP" -eq 0 || ( -z "$RESTORE_CHECKPOINT" && "$BOOT_CPU" == "KVM" ) ]]; then
  if ! sudo -n true >/dev/null 2>&1; then
    echo "shared classic runner requires passwordless sudo or a live sudo ticket" >&2
    exit 1
  fi
fi

if [[ "$SKIP_IMAGE_SETUP" -eq 0 ]]; then
  if [[ -n "$GUEST_CFLAGS" ]]; then
    HYDRARPC_GUEST_CFLAGS="$GUEST_CFLAGS" bash "$GUEST_SETUP_SCRIPT" "$DISK_IMAGE"
  else
    bash "$GUEST_SETUP_SCRIPT" "$DISK_IMAGE"
  fi
fi

mkdir -p "$OUTDIR"
OUTDIR="$(cd "$OUTDIR" && pwd)"

WORKLOAD_FILE="$OUTDIR/hydrarpc_shared_5908.runscript"
RESTORE_WORKLOAD_FILE="$OUTDIR/hydrarpc_shared_5908.restore.runscript"
LOG_PATH="$OUTDIR/board.pc.com_1.device"
GEM5_LOG="$OUTDIR/gem5.stdout"
RESULT_LOG_PATH="$OUTDIR/hydrarpc_shared.result.log"
GUEST_CMD="${GUEST_WRAPPER} --client-count ${CLIENT_COUNT} --count-per-client ${COUNT_PER_CLIENT} --window-size ${WINDOW_SIZE} --slot-count ${SLOT_COUNT} --sparse-client-count ${SPARSE_CLIENT_COUNT} --request-density-pct ${REQUEST_DENSITY_PCT} --cxl-node ${CXL_NODE} --server-cpu ${SERVER_CPU}"

if [[ -n "$PROFILE" ]]; then
  GUEST_CMD+=" --profile ${PROFILE}"
  GUEST_CMD+=" --record-count ${RECORD_COUNT}"
  GUEST_CMD+=" --dataset-seed ${DATASET_SEED}"
  GUEST_CMD+=" --workload-seed ${WORKLOAD_SEED}"
else
  GUEST_CMD+=" --req-bytes ${REQ_BYTES} --resp-bytes ${RESP_BYTES}"
  if [[ -n "$REQ_MIN_BYTES" || -n "$REQ_MAX_BYTES" ]]; then
    GUEST_CMD+=" --req-min-bytes ${REQ_MIN_BYTES:-$REQ_BYTES}"
    GUEST_CMD+=" --req-max-bytes ${REQ_MAX_BYTES:-$REQ_BYTES}"
  fi
  if [[ -n "$RESP_MIN_BYTES" || -n "$RESP_MAX_BYTES" ]]; then
    GUEST_CMD+=" --resp-min-bytes ${RESP_MIN_BYTES:-$RESP_BYTES}"
    GUEST_CMD+=" --resp-max-bytes ${RESP_MAX_BYTES:-$RESP_BYTES}"
  fi
fi

{
  printf "#!/bin/sh\n"
  printf "set -eu\n"
  printf "exec >/dev/null 2>&1\n"
  printf "/sbin/m5 exit\n"
  printf "set +e\n"
  printf "%s\n" "$GUEST_CMD"
  printf "/sbin/m5 exit\n"
} > "$WORKLOAD_FILE"

{
  printf "#!/bin/sh\n"
  printf "set -eu\n"
  printf "exec >/dev/null 2>&1\n"
  printf "set +e\n"
  printf "%s\n" "$GUEST_CMD"
  printf "/sbin/m5 exit\n"
} > "$RESTORE_WORKLOAD_FILE"

gem5_launcher=("$BINARY")
if [[ -z "$RESTORE_CHECKPOINT" && "$BOOT_CPU" == "KVM" ]]; then
  gem5_launcher=(sudo -n "$BINARY")
fi

gem5_args=(
  -d "$OUTDIR"
)

if [[ -n "$DEBUG_FLAGS" ]]; then
  gem5_args+=(--debug-flags="$DEBUG_FLAGS" --debug-file=cxl_trace.log)
fi

gem5_args+=(
  "$CONFIG_PATH"
  --is_asic True
  --cpu_type "$CPU_TYPE"
  --num_cpus "$NUM_CPUS"
  --kernel "$KERNEL"
  --disk-image "$DISK_IMAGE"
  --cxl-bridge-extra-latency "$CXL_BRIDGE_EXTRA_LATENCY"
  --terminal-port "$TERMINAL_PORT"
)

if [[ -n "$RESTORE_CHECKPOINT" ]]; then
  gem5_args+=(
    --restore-checkpoint "$RESTORE_CHECKPOINT"
    --workload-file "$RESTORE_WORKLOAD_FILE"
  )
else
  gem5_args+=(
    --boot_cpu "$BOOT_CPU"
    --workload-file "$WORKLOAD_FILE"
  )
fi

rm -f "$RESULT_LOG_PATH"

if ! "${gem5_launcher[@]}" "${gem5_args[@]}" >"$GEM5_LOG" 2>&1; then
  echo "gem5 run failed" >&2
  echo "=== board log tail ===" >&2
  tail -n 120 "$LOG_PATH" >&2 || true
  echo "=== gem5 log tail ===" >&2
  tail -n 200 "$GEM5_LOG" >&2 || true
  exit 1
fi

if [[ ! -f "$RESULT_LOG_PATH" ]]; then
  echo "missing result log: $RESULT_LOG_PATH" >&2
  echo "=== board log tail ===" >&2
  tail -n 120 "$LOG_PATH" >&2 || true
  echo "=== gem5 log tail ===" >&2
  tail -n 200 "$GEM5_LOG" >&2 || true
  exit 1
fi

echo
echo "=== Shared 5908 raw output ==="
rg -n "^(client_[0-9]+_req_[0-9]+_(client_req_start_ts_ns|client_resp_done_ts_ns|server_req_observe_ts_ns|server_exec_done_ts_ns|server_resp_done_ts_ns)=|server_loop_start_ts_ns=|guest_command_rc=|benchmark_rc=)" \
  "$RESULT_LOG_PATH" | sed 's/^[0-9]*://' || true
echo
echo "=== Shared 5908 summary ==="
python3 tools/summarize_hydrarpc_multiclient.py \
  --log "$RESULT_LOG_PATH" \
  --experiment shared_5908_classic \
  --client-count "$CLIENT_COUNT" \
  --count-per-client "$COUNT_PER_CLIENT" \
  --expected-total-requests "$EXPECTED_TOTAL_REQUESTS"
echo
echo "Output dir: $OUTDIR"
