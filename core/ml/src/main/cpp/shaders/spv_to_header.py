#!/usr/bin/env python3
"""Converts a compiled SPIR-V binary into a C++ constexpr uint32_t header."""
import struct
import sys
from pathlib import Path

def main() -> None:
    if len(sys.argv) != 4:
        raise SystemExit("Usage: spv_to_header.py <input.spv> <output.h> <symbol_name>")
    spv_path = Path(sys.argv[1])
    out_path = Path(sys.argv[2])
    symbol = sys.argv[3]

    data = spv_path.read_bytes()
    if len(data) % 4 != 0:
        raise ValueError(f"SPIR-V binary size must be a multiple of 4 bytes: {spv_path}")
    words = struct.unpack(f"<{len(data) // 4}I", data)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    lines = [
        "#pragma once",
        "#include <cstdint>",
        "#include <cstddef>",
        "",
        "namespace vulkan_vision::shaders {",
        f"alignas(4) constexpr uint32_t {symbol}[] = {{",
    ]
    for i in range(0, len(words), 8):
        chunk = ", ".join(f"0x{w:08x}u" for w in words[i:i + 8])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append(f"constexpr size_t {symbol}SizeBytes = sizeof({symbol});")
    lines.append("}  // namespace vulkan_vision::shaders")
    lines.append("")
    out_path.write_text("\n".join(lines), encoding="utf-8")

if __name__ == "__main__":
    main()
