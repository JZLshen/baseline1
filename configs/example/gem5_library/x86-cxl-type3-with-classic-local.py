# Copyright (c) 2021 The Regents of the University of California
# All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

"""

Local classic-mode config kept intentionally close to the 5908 baseline
`x86-cxl-type3-with-classic.py`, with only the minimal additions needed for
HydraRPC boot/checkpoint/restore flows.
"""

import argparse
from pathlib import Path

import m5
from m5.util.convert import anyToLatency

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
from gem5.components.processors.simple_switchable_processor import (
    SimpleSwitchableProcessor,
)
from gem5.isas import ISA
from gem5.resources.resource import DiskImageResource, KernelResource
from gem5.simulate.exit_event import ExitEvent
from gem5.simulate.simulator import Simulator
from gem5.utils.requires import requires

requires(isa_required=ISA.X86)

REPO_ROOT = Path(__file__).resolve().parents[3]
DEFAULT_KERNEL = REPO_ROOT / "files" / "vmlinux"
DEFAULT_DISK_IMAGE = REPO_ROOT / "files" / "parsec.img"
DEFAULT_CHECKPOINT_BOOT_SCRIPT = REPO_ROOT / "configs" / "boot" / "hack_back_ckpt.rcS"

parser = argparse.ArgumentParser(description="CXL system parameters.")
parser.add_argument(
    "--is_asic",
    action="store",
    type=str,
    nargs="?",
    choices=["True", "False"],
    default="True",
    help="Choose to simulate CXL ASIC Device or FPGA Device.",
)
test_choices = [
    "lmbench_cxl.sh",
    "lmbench_dram.sh",
    "merci_dram.sh",
    "merci_cxl.sh",
    "merci_dram+cxl.sh",
    "stream_dram.sh",
    "stream_cxl.sh",
]
parser.add_argument(
    "--test_cmd",
    type=str,
    choices=test_choices,
    default="lmbench_cxl.sh",
    help="Choose a test to run.",
)
parser.add_argument("--num_cpus", type=int, default=1, help="Number of CPUs")
parser.add_argument(
    "--cpu_type",
    type=str,
    choices=["TIMING", "O3"],
    default="TIMING",
    help="CPU type",
)
parser.add_argument(
    "--boot_cpu",
    type=str,
    choices=["KVM", "ATOMIC"],
    default="KVM",
    help="Boot CPU type before switching.",
)
parser.add_argument(
    "--terminal-port",
    type=int,
    default=0,
    help="Host TCP port exposed by the guest COM1 terminal. Use 0 to keep the default file-backed serial log.",
)
parser.add_argument(
    "--cxl_mem_type",
    type=str,
    choices=["DRAM"],
    default="DRAM",
    help="CXL memory type",
)
parser.add_argument(
    "--cxl-bridge-extra-latency",
    type=str,
    default="0ns",
    help="Extra latency added to the Classic-mode host CXL bridge. Default: 0ns",
)
parser.add_argument("--kernel", type=str, default="", help="Path to kernel image.")
parser.add_argument("--disk-image", type=str, default="", help="Path to disk image.")
parser.add_argument(
    "--workload-file",
    type=str,
    default="",
    help="Optional host file whose contents are written to the guest readfile.",
)
parser.add_argument(
    "--checkpoint-boot",
    action="store_true",
    help="Boot with the fast boot CPU, run a checkpoint-prep script, and exit after checkpoint generation.",
)
parser.add_argument(
    "--checkpoint-boot-script",
    type=str,
    default="",
    help="Optional host script used instead of configs/boot/hack_back_ckpt.rcS when --checkpoint-boot is set.",
)
parser.add_argument(
    "--restore-checkpoint",
    type=str,
    default="",
    help="Restore from a checkpoint directory and start directly with --cpu_type cores.",
)

args = parser.parse_args()

if args.checkpoint_boot and args.restore_checkpoint:
    parser.error("--checkpoint-boot and --restore-checkpoint are mutually exclusive")

kernel_path = Path(args.kernel) if args.kernel else DEFAULT_KERNEL
disk_image_path = Path(args.disk_image) if args.disk_image else DEFAULT_DISK_IMAGE
workload_path = Path(args.workload_file) if args.workload_file else None
restore_checkpoint = Path(args.restore_checkpoint) if args.restore_checkpoint else None
checkpoint_boot_script = (
    Path(args.checkpoint_boot_script)
    if args.checkpoint_boot_script
    else DEFAULT_CHECKPOINT_BOOT_SCRIPT
)

if not kernel_path.exists():
    parser.error(f"kernel image not found: {kernel_path}")
if not disk_image_path.exists():
    parser.error(f"disk image not found: {disk_image_path}")
if workload_path is not None and not workload_path.exists():
    parser.error(f"workload file not found: {workload_path}")
if restore_checkpoint is not None and not restore_checkpoint.exists():
    parser.error(f"checkpoint directory not found: {restore_checkpoint}")
if args.checkpoint_boot and not checkpoint_boot_script.exists():
    parser.error(f"checkpoint boot script not found: {checkpoint_boot_script}")


def add_latency(base_latency: str, extra_latency: str) -> str:
    total_seconds = anyToLatency(base_latency) + anyToLatency(extra_latency)
    return f"{total_seconds * 1e9:.12g}ns"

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

timing_cpu_type = CPUTypes.O3 if args.cpu_type == "O3" else CPUTypes.TIMING
boot_cpu_type = CPUTypes.KVM if args.boot_cpu == "KVM" else CPUTypes.ATOMIC

if restore_checkpoint is not None:
    processor = SimpleProcessor(
        cpu_type=timing_cpu_type,
        isa=ISA.X86,
        num_cores=args.num_cpus,
    )
elif args.checkpoint_boot:
    processor = SimpleProcessor(
        cpu_type=boot_cpu_type,
        isa=ISA.X86,
        num_cores=args.num_cpus,
    )
else:
    processor = SimpleSwitchableProcessor(
        starting_core_type=boot_cpu_type,
        switch_core_type=timing_cpu_type,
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

command = None
if args.checkpoint_boot:
    command = checkpoint_boot_script.read_text(encoding="utf-8")
elif workload_path is not None:
    command = workload_path.read_text(encoding="utf-8")
else:
    command = (
        "m5 exit;"
        + "numactl -H;"
        + "m5 resetstats;"
        + "numactl -N 0 -m 1 /home/test_code/simple_test;"
    )

board.set_kernel_disk_workload(
    kernel=KernelResource(local_path=str(kernel_path)),
    disk_image=DiskImageResource(local_path=str(disk_image_path)),
    readfile_contents=command,
    checkpoint=restore_checkpoint,
    kernel_args=board.get_default_kernel_args() + ["idle=poll"],
)


def checkpoint_then_exit_generator():
    checkpoint_dir = Path(m5.options.outdir)
    while True:
        m5.checkpoint((checkpoint_dir / f"cpt.{m5.curTick()}").as_posix())
        yield True


def switch_then_exit_generator():
    switched = False
    while True:
        if not switched:
            processor.switch()
            switched = True
            yield False
        else:
            yield True


if restore_checkpoint is not None or args.checkpoint_boot:
    simulator = Simulator(
        board=board,
        on_exit_event={
            ExitEvent.CHECKPOINT: checkpoint_then_exit_generator(),
        },
    )
else:
    simulator = Simulator(
        board=board,
        on_exit_event={
            ExitEvent.EXIT: switch_then_exit_generator(),
            ExitEvent.CHECKPOINT: checkpoint_then_exit_generator(),
        },
    )

print("Running the simulation Classic MESI Three Level protocol...")
if restore_checkpoint is not None:
    print(f"Restoring from checkpoint {restore_checkpoint} with {args.cpu_type} cores")
elif args.checkpoint_boot:
    print(f"Using {args.boot_cpu} cpu for boot/checkpoint generation")
else:
    print(f"Using {args.boot_cpu} cpu for boot")

m5.stats.reset()

simulator.run()
