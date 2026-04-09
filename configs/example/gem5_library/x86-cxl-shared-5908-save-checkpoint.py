"""
Save a Classic shared-5908 boot checkpoint at the restore readfile handoff.

This keeps the restore path close to the working /home/wq/sh/SimCXL flow:
the guest boots with the selected boot CPU, settles in userspace, emits two
EXITs, and the host saves the checkpoint on the second EXIT. After restore,
the guest resumes in the same bootstrap script and performs exactly one
follow-up m5 readfile for the real benchmark payload.
"""

import argparse
import time
from pathlib import Path

import m5
from gem5.components.boards.x86_board import X86Board
from gem5.components.cachehierarchies.classic.private_l1_private_l2_shared_l3_cache_hierarchy import (
    PrivateL1PrivateL2SharedL3CacheHierarchy,
)
from gem5.components.memory.single_channel import (
    DIMM_DDR5_4400,
    SingleChannelDDR4_3200,
)
from gem5.components.processors.cpu_types import CPUTypes
from gem5.components.processors.simple_processor import SimpleProcessor
from gem5.isas import ISA
from gem5.resources.resource import DiskImageResource, KernelResource
from gem5.simulate.exit_event import ExitEvent
from gem5.simulate.simulator import Simulator
from gem5.utils.requires import requires


requires(isa_required=ISA.X86)

REPO_ROOT = Path(__file__).resolve().parents[3]
DEFAULT_KERNEL = REPO_ROOT / "files" / "vmlinux"
DEFAULT_DISK_IMAGE = REPO_ROOT / "files" / "parsec.img"


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Save a Classic shared-5908 checkpoint at guest handoff."
    )
    parser.add_argument(
        "--is_asic",
        type=str,
        choices=["True", "False"],
        default="True",
        help="Match the Classic board ASIC/FPGA mode.",
    )
    parser.add_argument(
        "--num_cpus",
        type=int,
        default=34,
        help="Guest CPU count baked into the checkpoint.",
    )
    parser.add_argument(
        "--cpu_type",
        type=str,
        choices=["TIMING", "O3"],
        default="TIMING",
        help="Accepted for CLI compatibility; unused during checkpoint save.",
    )
    parser.add_argument(
        "--boot_cpu",
        type=str,
        choices=["KVM", "ATOMIC", "TIMING"],
        default="KVM",
        help="CPU type used during boot and checkpoint creation.",
    )
    parser.add_argument(
        "--terminal-port",
        type=int,
        default=0,
        help="Host TCP port exposed by guest COM1. 0 keeps the file-backed log.",
    )
    parser.add_argument(
        "--cxl-bridge-extra-latency",
        type=str,
        default="0ns",
        help="Extra Classic host-side CXL bridge latency.",
    )
    parser.add_argument(
        "--kernel",
        type=str,
        default=str(DEFAULT_KERNEL),
        help="Path to Linux kernel image.",
    )
    parser.add_argument(
        "--disk-image",
        type=str,
        default=str(DEFAULT_DISK_IMAGE),
        help="Path to guest disk image.",
    )
    parser.add_argument(
        "--checkpoint-boot",
        action="store_true",
        help="Accepted for compatibility with create_hydrarpc_boot_checkpoint.sh.",
    )
    parser.add_argument(
        "--handoff-deadline-sim-seconds",
        type=int,
        default=90,
        help="Fail if the guest never reaches the handoff EXITs within this many simulated seconds. 0 disables the deadline.",
    )
    parser.add_argument(
        "--run-step-ticks",
        type=int,
        default=5_000_000_000_000,
        help="Maximum ticks per simulator.run() chunk while waiting for the guest handoff.",
    )
    return parser.parse_args()


args = parse_args()

kernel_path = Path(args.kernel)
disk_image_path = Path(args.disk_image)

if not kernel_path.exists():
    raise SystemExit(f"kernel image not found: {kernel_path}")
if not disk_image_path.exists():
    raise SystemExit(f"disk image not found: {disk_image_path}")
if args.handoff_deadline_sim_seconds < 0:
    raise SystemExit("--handoff-deadline-sim-seconds must be >= 0")
if args.num_cpus < 1:
    raise SystemExit("--num_cpus must be >= 1")

cache_hierarchy = PrivateL1PrivateL2SharedL3CacheHierarchy(
    l1d_size="48kB",
    l1d_assoc=6,
    l1i_size="32kB",
    l1i_assoc=8,
    l2_size="2MB",
    l2_assoc=16,
    l3_size="96MB",
    l3_assoc=48,
)

memory = DIMM_DDR5_4400(size="3GB")
cxl_dram = DIMM_DDR5_4400(size="8GB")
if args.is_asic == "False":
    cxl_dram = SingleChannelDDR4_3200(size="8GB")

boot_cpu_type = CPUTypes[args.boot_cpu]
processor = SimpleProcessor(
    cpu_type=boot_cpu_type,
    isa=ISA.X86,
    num_cores=args.num_cpus,
)

for core in processor.get_cores():
    if core.is_kvm_core():
        core.core.usePerf = False

board = X86Board(
    clk_freq="2.4GHz",
    processor=processor,
    memory=memory,
    cache_hierarchy=cache_hierarchy,
    cxl_memory=cxl_dram,
    is_asic=(args.is_asic == "True"),
    cxl_bridge_extra_latency=args.cxl_bridge_extra_latency,
)
if args.terminal_port > 0:
    board.pc.com_1.device.port = args.terminal_port

checkpoint_readfile = f"""
set -u
CKPT_BOOTSTRAP_MAGIC="SHARED_5908_CKPT_HANDOFF_V1"
TRIES=300
CPU_READY=0
while [ "$TRIES" -gt 0 ]; do
  NPROC="$(nproc 2>/dev/null || echo 1)"
  if [ "$NPROC" -ge "{args.num_cpus}" ]; then
    CPU_READY=1
    break
  fi
  TRIES=$((TRIES - 1))
  sleep 1
done
if [ "$CPU_READY" -ne 1 ]; then
  echo "[ckpt-guest] ERROR: timed out waiting for ${{NPROC:-0}}/{args.num_cpus} CPUs"
  m5 fail 101
fi

TRIES=300
SYSTEM_READY=0
while [ "$TRIES" -gt 0 ]; do
  SYS_STATE="$(systemctl is-system-running 2>/dev/null || true)"
  if systemctl is-active --quiet multi-user.target; then
    if [ "$SYS_STATE" = "running" ] || [ "$SYS_STATE" = "degraded" ]; then
      SYSTEM_READY=1
      break
    fi
  fi
  TRIES=$((TRIES - 1))
  sleep 1
done
if [ "$SYSTEM_READY" -ne 1 ]; then
  echo "[ckpt-guest] ERROR: timed out waiting for multi-user.target"
  m5 fail 102
fi

TRIES=300
SYSTEM_QUIESCED=0
while [ "$TRIES" -gt 0 ]; do
  JOB_COUNT="$(systemctl list-jobs --no-legend 2>/dev/null | wc -l || echo 1)"
  TMPFILES_BUSY=0
  for svc in \\
    systemd-tmpfiles-setup.service \\
    systemd-tmpfiles-setup-dev.service \\
    systemd-tmpfiles-clean.service
  do
    TMPFILES_SUBSTATE="$(systemctl show --property=SubState --value "$svc" 2>/dev/null || true)"
    case "$TMPFILES_SUBSTATE" in
      running|start|start-pre|start-post|reload|stop-sigterm|stop-sigkill|stop-post|final-sigterm|final-sigkill)
        TMPFILES_BUSY=1
        break
        ;;
    esac
  done
  if [ "${{JOB_COUNT:-1}}" -eq 0 ] && [ "$TMPFILES_BUSY" -eq 0 ]; then
    SYSTEM_QUIESCED=1
    break
  fi
  TRIES=$((TRIES - 1))
  sleep 1
done
if [ "$SYSTEM_QUIESCED" -ne 1 ]; then
  echo "[ckpt-guest] ERROR: timed out waiting for systemd jobs/tmpfiles to quiesce"
  m5 fail 103
fi

sync
m5 exit
sleep 1
sync
m5 exit

RESTORE_SCRIPT=/tmp/gem5_restore_script.sh
RESTORE_TMP=/tmp/gem5_restore_script.sh.new
rm -f "$RESTORE_TMP"
if ! /sbin/m5 readfile > "$RESTORE_TMP" 2>/dev/null; then
  rm -f "$RESTORE_TMP"
  echo "[ckpt-guest] ERROR: restore readfile failed"
  m5 fail 104
fi
if [ ! -s "$RESTORE_TMP" ]; then
  rm -f "$RESTORE_TMP"
  echo "[ckpt-guest] ERROR: restore readfile returned empty payload"
  m5 fail 105
fi
if grep -q "$CKPT_BOOTSTRAP_MAGIC" "$RESTORE_TMP" 2>/dev/null; then
  rm -f "$RESTORE_TMP"
  echo "[ckpt-guest] ERROR: restore readfile returned checkpoint bootstrap payload again"
  m5 fail 106
fi
mv -f "$RESTORE_TMP" "$RESTORE_SCRIPT"
chmod +x "$RESTORE_SCRIPT"
exec /bin/sh "$RESTORE_SCRIPT"
echo "[ckpt-guest] ERROR: exec restore script failed"
m5 fail 107
"""

board.set_kernel_disk_workload(
    kernel=KernelResource(local_path=str(kernel_path)),
    disk_image=DiskImageResource(local_path=str(disk_image_path)),
    readfile_contents=checkpoint_readfile,
    kernel_args=board.get_default_kernel_args() + ["idle=poll"],
)

checkpoint_root = Path(m5.options.outdir)
checkpoint_state = {"events": 0, "saved": False}
handoff_exit_target = 2
run_step_ticks = max(1, args.run_step_ticks)
status_wall_interval_sec = 15.0
last_status_wall = 0.0


def save_checkpoint(reason: str) -> None:
    checkpoint_path = checkpoint_root / f"cpt.{m5.curTick()}"
    print(f"Saving checkpoint to {checkpoint_path}...")
    print(f"  Save reason: {reason}")
    print(f"  Save curTick: {m5.curTick()}")
    m5.checkpoint(checkpoint_path.as_posix())
    print("Checkpoint saved successfully!")
    print(f"  Restore checkpoint: {checkpoint_path}")


def checkpoint_handler():
    while True:
        checkpoint_state["events"] += 1
        event_count = checkpoint_state["events"]

        if checkpoint_state["saved"]:
            print(
                "Checkpoint trigger observed after save; stopping run "
                f"event_count={event_count} curTick={m5.curTick()}"
            )
            yield True
            continue

        if event_count < handoff_exit_target:
            print(
                "Checkpoint handoff EXIT observed; continuing guest settle "
                f"event_count={event_count}/{handoff_exit_target} "
                f"curTick={m5.curTick()}"
            )
            yield False
            continue

        print(
            "Checkpoint handoff EXIT observed; saving checkpoint "
            f"event_count={event_count}/{handoff_exit_target} "
            f"curTick={m5.curTick()}"
        )
        save_checkpoint("guest-exit-readfile-handoff")
        checkpoint_state["saved"] = True
        yield True


simulator = Simulator(
    board=board,
    on_exit_event={
        ExitEvent.EXIT: checkpoint_handler(),
    },
)

print("=== Shared 5908 Checkpoint Save ===")
print(f"  CPUs: {args.num_cpus}")
print(f"  Boot CPU: {args.boot_cpu}")
print(f"  Kernel: {kernel_path}")
print(f"  Disk: {disk_image_path}")
print(f"  Bridge extra latency: {args.cxl_bridge_extra_latency}")
print("  Save policy: second guest handoff EXIT after guest-side settle")
print(f"  Handoff deadline sim-seconds: {args.handoff_deadline_sim_seconds}")
print(f"  Run step ticks: {run_step_ticks}")

handoff_deadline_ticks = (
    max(0, args.handoff_deadline_sim_seconds) * 1_000_000_000_000
)

while not checkpoint_state["saved"]:
    now_wall = time.monotonic()
    if handoff_deadline_ticks != 0:
        remaining = handoff_deadline_ticks - m5.curTick()
        if remaining <= 0:
            print(
                "ERROR: checkpoint handoff EXIT was not observed before "
                f"handoff deadline at tick {m5.curTick()}."
            )
            raise SystemExit(2)
        if now_wall - last_status_wall >= status_wall_interval_sec:
            print(
                "[ckpt-host] waiting for guest EXIT "
                f"curTick={m5.curTick()} "
                f"handoff_remaining_ticks={remaining} "
                f"next_step_ticks={min(run_step_ticks, remaining)}"
            )
            last_status_wall = now_wall
        simulator.run(max_ticks=min(run_step_ticks, remaining))
    else:
        if now_wall - last_status_wall >= status_wall_interval_sec:
            print(
                "[ckpt-host] waiting for guest EXIT "
                f"curTick={m5.curTick()} next_step_ticks={run_step_ticks}"
            )
            last_status_wall = now_wall
        simulator.run(max_ticks=run_step_ticks)
