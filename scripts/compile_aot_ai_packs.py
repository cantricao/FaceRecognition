#!/usr/bin/env python3
"""
Manages Play AI Pack AOT/INT8 model slices matching app/device_targeting_configuration.xml.

Usage:
  python3 scripts/compile_aot_ai_packs.py --check
  python3 scripts/compile_aot_ai_packs.py --scaffold
  python3 scripts/compile_aot_ai_packs.py --compile-qualcomm --qairt-root /path/to/qairt/sdk
"""
import argparse
import os
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEVICE_CFG = REPO_ROOT / "app" / "device_targeting_configuration.xml"
BASE_ASSETS = REPO_ROOT / "app" / "src" / "main" / "assets"

AI_PACKS = {
    "scrfd_500m": "scrfd500m_480x640_float32.tflite",
    "mobile_face_net": "mobile_face_net.tflite",
}


def load_device_groups() -> list[str]:
    tree = ET.parse(DEVICE_CFG)
    root = tree.getroot()
    groups = []
    for elem in root.iter():
        if elem.tag.endswith("device-group"):
            name = elem.attrib.get("name")
            if name:
                groups.append(name)
    return groups


def check_slices(groups: list[str]) -> int:
    qualcomm_groups = [g for g in groups if g.startswith("Qualcomm_")]
    missing_qualcomm = []
    print(f"Found {len(groups)} SoC groups in {DEVICE_CFG.relative_to(REPO_ROOT)}:")
    for pack, model_name in AI_PACKS.items():
        assets_dir = REPO_ROOT / "ai_pack" / pack / "src" / "main" / "assets"
        present = []
        for g in groups:
            model_path = assets_dir / f"models#group_{g}" / model_name
            if model_path.is_file() and model_path.stat().st_size > 0:
                present.append(g)
            elif g in qualcomm_groups:
                missing_qualcomm.append(f"{pack}:{g}")
        print(f"  - ai_pack/{pack} ({model_name}): {len(present)}/{len(groups)} AOT slices ready")

    if not missing_qualcomm:
        print("\nREADY: All Qualcomm SoC slices are populated.")
        print("You can drop libQnnHtpPrepare.so (~91.6 MB) by building with:")
        print("  ./gradlew -PenableHtpPrepare=false :app:bundleRelease")
        return 0

    print(f"\nPENDING: {len(missing_qualcomm)} Qualcomm AOT slice(s) still missing.")
    print("Keep enableHtpPrepare=true (default) until AOT models are compiled and placed in ai_pack/.")
    return 1


def scaffold_dirs(groups: list[str]) -> None:
    for pack in AI_PACKS:
        assets_dir = REPO_ROOT / "ai_pack" / pack / "src" / "main" / "assets"
        for g in groups:
            target = assets_dir / f"models#group_{g}"
            target.mkdir(parents=True, exist_ok=True)
            keep = target / ".gitkeep"
            if not keep.exists():
                keep.touch()
    print(f"Scaffolded models#group_<SoC>/ directories for {len(groups)} groups across {len(AI_PACKS)} AI packs.")


def compile_qualcomm(groups: list[str], qairt_root: Path | None) -> int:
    compiler = shutil.which("litert_aot_compile")
    if compiler is None and qairt_root is not None:
        candidate = qairt_root / "bin" / "x86_64-linux-clang" / "qnn-context-binary-generator"
        if candidate.is_file():
            compiler = str(candidate)
    if compiler is None:
        print(
            "ERROR: Neither 'litert_aot_compile' nor QAIRT 'qnn-context-binary-generator' was found.\n"
            "Install the Linux QAIRT SDK (v2.53+) or compile remotely via Qualcomm AI Hub (aihub-device skill).",
            file=sys.stderr,
        )
        return 2

    qualcomm_groups = [g for g in groups if g.startswith("Qualcomm_")]
    for pack, model_name in AI_PACKS.items():
        src_model = BASE_ASSETS / model_name
        if not src_model.is_file():
            print(f"SKIP: base model missing at {src_model}")
            continue
        for g in qualcomm_groups:
            soc = g.replace("Qualcomm_", "")
            out_dir = REPO_ROOT / "ai_pack" / pack / "src" / "main" / "assets" / f"models#group_{g}"
            out_dir.mkdir(parents=True, exist_ok=True)
            out_model = out_dir / model_name
            cmd = [
                compiler,
                f"--input_model={src_model}",
                f"--output_model={out_model}",
                f"--soc_model={soc}",
                "--backend=qualcomm_htp",
                "--quantize=int8",
            ]
            print(f"Running: {' '.join(cmd)}")
            if subprocess.call(cmd, env=os.environ.copy()) != 0:
                print(f"ERROR: compilation failed for {pack} on {soc}", file=sys.stderr)
                return 3
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Validate or compile Play AI Pack AOT models.")
    parser.add_argument("--check", action="store_true", help="Report populated AOT slices and HTP Prepare readiness.")
    parser.add_argument("--scaffold", action="store_true", help="Create empty models#group_<SoC>/ directories.")
    parser.add_argument("--compile-qualcomm", action="store_true", help="Compile Qualcomm INT8 AOT models locally.")
    parser.add_argument("--qairt-root", type=Path, default=None, help="Path to local Linux QAIRT SDK root.")
    args = parser.parse_args()

    groups = load_device_groups()
    if args.scaffold:
        scaffold_dirs(groups)
    if args.compile_qualcomm:
        rc = compile_qualcomm(groups, args.qairt_root)
        if rc != 0:
            return rc
    if args.check or (not args.scaffold and not args.compile_qualcomm):
        return check_slices(groups)
    return 0


if __name__ == "__main__":
    sys.exit(main())
