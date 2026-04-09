#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage:
  tools/run_e2e_hydrarpc_cc_dedicated_5908.sh [options]

Options:
  --outdir <dir>           Output directory.
  --binary <path>          gem5 binary. Default: build/X86/gem5.opt
  --boot-cpu <type>        Boot CPU type before the first m5 exit: KVM or ATOMIC. Default: KVM
  --cpu-type <type>        CPU type after the first m5 exit: TIMING or O3. Default: TIMING
  --client-count <N>       Number of client processes. Default: 1
  --count-per-client <N>   Requests per client. Default: 30
  --window-size <N>        Max outstanding requests after the first round. Default: 1
  --slot-count <N>         Per-client ring depth. Default: 1024
  --cxl-node <N>           NUMA node used for remote CXL mappings. Default: 1
  --num-cpus <N>           Guest CPU count. Default: client-count + 2 rounded up
  --server-cpu <N>         Server CPU id. Default: client-count
  --terminal-port <N>      Guest COM1 TCP port. Use 0 for the default file-backed log. Default: 0
  --skip-image-setup       Reuse the guest binary already injected into the disk image.
  --skip-build             Skip scons build.
  --guest-cflags <flags>   Host gcc flags used for the injected guest binary.
  --debug-flags <list>     Optional gem5 debug flags.
  --help                   Show this message.
EOF
}

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
KERNEL="${REPO_ROOT}/files/vmlinux"
DISK_IMAGE="${REPO_ROOT}/files/parsec.img"
CONFIG_PATH="configs/example/gem5_library/x86-cxl-type3-with-ruby-local.py"
GUEST_BINARY_NAME="hydrarpc_cc_dedicated_5908"
GUEST_SOURCE="${REPO_ROOT}/tools/hydrarpc_cc_dedicated_5908.c"
GUEST_WRAPPER="/home/test_code/run_${GUEST_BINARY_NAME}.sh"

OUTDIR="output/hydrarpc_cc_dedicated_5908_run"
BINARY="build/X86/gem5.opt"
BOOT_CPU="KVM"
CPU_TYPE="TIMING"
CLIENT_COUNT=1
COUNT_PER_CLIENT=30
WINDOW_SIZE=1
SLOT_COUNT=1024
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
    --boot-cpu)
      BOOT_CPU="$2"
      shift 2
      ;;
    --cpu-type)
      CPU_TYPE="$2"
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

if [[ "$NUM_CPUS" -eq 0 ]]; then
  NUM_CPUS=$((CLIENT_COUNT + 2))
  if [[ "$NUM_CPUS" -lt 4 ]]; then
    NUM_CPUS=4
  fi
  if (( NUM_CPUS % 2 != 0 )); then
    NUM_CPUS=$((NUM_CPUS + 1))
  fi
fi

if [[ "$SERVER_CPU" -lt 0 ]]; then
  SERVER_CPU="$CLIENT_COUNT"
fi

EXPECTED_TOTAL_REQUESTS=$((CLIENT_COUNT * COUNT_PER_CLIENT))

if [[ "$SKIP_BUILD" -eq 0 ]]; then
  scons "$BINARY" -j"$(nproc)"
fi

if [[ "$BOOT_CPU" == "KVM" || "$SKIP_IMAGE_SETUP" -eq 0 ]]; then
  if ! sudo -n true >/dev/null 2>&1; then
    echo "direct Ruby runner requires passwordless sudo or a live sudo ticket" >&2
    exit 1
  fi
fi

if [[ "$SKIP_IMAGE_SETUP" -eq 0 ]]; then
  setup_env=(
    "HYDRARPC_BINARY_NAME=${GUEST_BINARY_NAME}"
    "HYDRARPC_GUEST_SOURCE=${GUEST_SOURCE}"
  )
  if [[ -n "$GUEST_CFLAGS" ]]; then
    setup_env+=("HYDRARPC_GUEST_CFLAGS=${GUEST_CFLAGS}")
  fi
  env "${setup_env[@]}" \
    bash tools/setup_hydrarpc_dedicated_disk_image.sh "$DISK_IMAGE"
fi

mkdir -p "$OUTDIR"
OUTDIR="$(cd "$OUTDIR" && pwd)"

WORKLOAD_FILE="$OUTDIR/hydrarpc_cc_dedicated_5908.runscript"
LOG_PATH="$OUTDIR/board.pc.com_1.device"
GEM5_LOG="$OUTDIR/gem5.stdout"

{
  printf "#!/bin/sh\n"
  printf "set -eu\n"
  printf "exec >/dev/ttyS0 2>&1\n"
  printf "/sbin/m5 exit\n"
  printf "set +e\n"
  printf "%s --client-count %s --count-per-client %s --window-size %s --slot-count %s --cxl-node %s --server-cpu %s\n" \
    "$GUEST_WRAPPER" \
    "$CLIENT_COUNT" \
    "$COUNT_PER_CLIENT" \
    "$WINDOW_SIZE" \
    "$SLOT_COUNT" \
    "$CXL_NODE" \
    "$SERVER_CPU"
  printf "rc=\$?\n"
  printf "printf 'guest_command_rc=%%s\\\\n' \"\$rc\"\n"
  printf "/sbin/m5 exit\n"
} > "$WORKLOAD_FILE"

gem5_launcher=("$BINARY")
if [[ "$BOOT_CPU" == "KVM" ]]; then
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
  --boot_cpu "$BOOT_CPU"
  --cpu_type "$CPU_TYPE"
  --num_cpus "$NUM_CPUS"
  --kernel "$KERNEL"
  --disk-image "$DISK_IMAGE"
  --workload-file "$WORKLOAD_FILE"
  --terminal-port "$TERMINAL_PORT"
)

if ! "${gem5_launcher[@]}" "${gem5_args[@]}" >"$GEM5_LOG" 2>&1; then
  echo "gem5 run failed" >&2
  echo "=== board log tail ===" >&2
  tail -n 120 "$LOG_PATH" >&2 || true
  echo "=== gem5 log tail ===" >&2
  tail -n 200 "$GEM5_LOG" >&2 || true
  exit 1
fi

echo
echo "=== CC dedicated raw output ==="
rg -n "^(client_[0-9]+_req_[0-9]+_(client_req_start_ts_ns|client_resp_done_ts_ns|server_req_observe_ts_ns|server_exec_done_ts_ns|server_resp_done_ts_ns)|server_loop_start_ts_ns=|guest_command_rc=|benchmark_rc=)" \
  "$LOG_PATH" | sed 's/^[0-9]*://' || true
echo
echo "=== CC dedicated summary ==="
python3 tools/summarize_hydrarpc_multiclient.py \
  --log "$LOG_PATH" \
  --experiment cc_dedicated_5908_direct \
  --client-count "$CLIENT_COUNT" \
  --count-per-client "$COUNT_PER_CLIENT" \
  --expected-total-requests "$EXPECTED_TOTAL_REQUESTS"
echo
echo "Output dir: $OUTDIR"
