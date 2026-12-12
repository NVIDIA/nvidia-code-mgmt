# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
# All rights reserved.

"""Compile the actual wrapper methods against GPIO/process test doubles.

No BMC, GPIO hardware or system flashrom is used. Probe tests use real pipes
and child processes; only their deadline is shortened to keep the suite fast.
"""

import pathlib
import sys

kind, source_path, template_path, output_path = sys.argv[1:]
source = pathlib.Path(source_path).read_text()
bounds = {
    "shutdown": (
        "bool Spi::hasActiveOperation()",
        "SpiFailureReason Spi::startSpiOperation(",
    ),
    "mux": ("bool Spi::setSpiMux()", "bool Spi::checkDumpFiles()"),
    "cleanup": ("void Spi::finishSpiOperation(", "bool Spi::setSpiMux()"),
    "probe": (
        "std::string Spi::detectChipModel()",
        "/**\n * @brief function to initialize dump folder",
    ),
}
start, end = bounds[kind]
body = source[source.index(start) : source.index(end, source.index(start))]
if kind == "shutdown":
    begin = source.index("void Spi::finishSpiOperation(")
    body += source[begin : source.index("bool Spi::setSpiMux()", begin)]
    begin = source.index("static void waitForSpiShutdown(")
    body += source[begin : source.index("/**\n * @brief main function", begin)]
if kind in {"cleanup", "shutdown"}:
    body = body.replace("::kill(", "testKill(")
if kind == "probe":
    deadline = "std::chrono::seconds(10)"
    if body.count(deadline) != 1:
        raise RuntimeError("Update the probe test deadline injection")
    body = body.replace(deadline, "std::chrono::milliseconds(100)")
template = pathlib.Path(template_path).read_text()
pathlib.Path(output_path).write_text(template.replace("@METHODS@", body))
