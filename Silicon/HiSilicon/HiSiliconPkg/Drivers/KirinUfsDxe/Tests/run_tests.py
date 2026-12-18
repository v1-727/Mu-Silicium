#!/usr/bin/env python3
"""Run the standalone Kirin platform, transport, handoff and Block I/O tests.

SPDX-License-Identifier: BSD-2-Clause-Patent
"""

import os
from pathlib import Path
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
workspace = tests.parents[5]
basecore = workspace / "Mu_Basecore"

with tempfile.TemporaryDirectory(prefix="kirin-ufs-test-") as output:
    for name in ("HostTest", "TransportTest"):
        executable = Path(output) / name
        command = [
            os.environ.get("CC", "cc"),
            "-std=c11", "-g", "-O1", "-fshort-wchar", "-fno-strict-aliasing",
            "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
            "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
            "-DMDEPKG_NDEBUG", "-D_PCD_VALUE_PcdUfsHcBaseAddress=0xFF3C0000ULL",
            "-D_PCD_VALUE_PcdUfsSysCtrlBaseAddress=0xFF3E0000ULL",
            "-D_PCD_GET_MODE_32_PcdMaximumDevicePathNodeCount=1024U",
            "-I", str(basecore / "MdePkg/Include"),
            "-I", str(basecore / "MdePkg/Include/X64"),
            "-I", str(basecore / "MdeModulePkg/Include"),
            "-I", str(basecore / "EmbeddedPkg/Include"),
            str(tests / (name + ".c")), "-o", str(executable),
        ]
        for source in ("SwapBytes16.c", "SwapBytes32.c", "Unaligned.c"):
            command.append(str(basecore / "MdePkg/Library/BaseLib" / source))
        command.append(str(basecore / "MdePkg/Library/UefiDevicePathLib/DevicePathUtilities.c"))
        subprocess.run(command, check=True)
        subprocess.run([str(executable)], check=True)
