"""Validated source ownership for main, imported and staging LAT trees."""

import json
import os
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List


@dataclass(frozen=True)
class GeneratedSource:
    source: Path
    target: Path


def _resolve_below(root: Path, relative: str) -> Path:
    if Path(relative).is_absolute():
        raise ValueError(f"path must be relative: {relative}")
    root = root.resolve()
    path = (root / relative).resolve()
    try:
        path.relative_to(root)
    except ValueError as error:
        raise ValueError(f"path escapes {root}: {relative}") from error
    return path


def _read_manifest(latc_root: Path) -> dict:
    return json.loads((latc_root / "aot-v2-source-map.json").read_text())


def _config_new_world(repository_root: Path) -> bool:
    config = repository_root / "build64/config-host.mak"
    if config.is_file():
        return any(line.strip() == "CONFIG_LOONGARCH_NEW_WORLD=y"
                   for line in config.read_text().splitlines())
    try:
        header = subprocess.check_output(
            ["readelf", "-h", sys.executable],
            universal_newlines=True, stderr=subprocess.DEVNULL,
            env=dict(os.environ, LC_ALL="C"))
    except (OSError, subprocess.CalledProcessError):
        return True
    for line in header.splitlines():
        if line.strip().startswith("Flags:"):
            flags = line.split(":", 1)[1].strip().split(",", 1)[0]
            return flags == "0x43"
    return True


def load_generated_sources(repository_root: Path,
                           latc_root: Path) -> List[GeneratedSource]:
    repository_root = repository_root.resolve()
    latc_root = latc_root.resolve()
    manifest = _read_manifest(latc_root)
    result = []
    targets = set()
    for item in manifest.get("generated", []):
        source = _resolve_below(repository_root, item["source"])
        target = _resolve_below(repository_root, item["target"])
        if target in targets:
            raise ValueError(f"duplicate generated target: {item['target']}")
        targets.add(target)
        result.append(GeneratedSource(source=source, target=target))

    imported_root = (latc_root / "lat").resolve()
    local = json.loads((latc_root / "lat-local.json").read_text())
    config_new_world = _config_new_world(repository_root)
    mapped_imports = set()
    for entry in result:
        if config_new_world:
            try:
                entry.target.relative_to(imported_root)
                mapped = True
            except ValueError:
                mapped = False
        else:
            try:
                entry.target.relative_to(imported_root)
                mapped = True
            except ValueError:
                mapped = False
        if mapped:
            mapped_imports.add(str(entry.target.relative_to(latc_root)))
    declared_imports = {
        item["path"]
        for kind in ("added", "modified")
        for item in local.get(kind, [])
        if item.get("generated")
    }
    if declared_imports != mapped_imports:
        missing_map = sorted(declared_imports - mapped_imports)
        missing_flag = sorted(mapped_imports - declared_imports)
        raise ValueError(
            "lat-local generated entries disagree with source map: "
            f"missing_map={missing_map} missing_flag={missing_flag}"
        )
    return result


def load_runner_overlays(repository_root: Path, latc_root: Path,
                         without_aot_v2: bool) -> Dict[str, Path]:
    repository_root = repository_root.resolve()
    latc_root = latc_root.resolve()
    imported_root = (latc_root / "lat").resolve()
    generated = load_generated_sources(repository_root, latc_root)
    overlays = {}
    for entry in generated:
        try:
            target = str(entry.target.relative_to(imported_root))
        except ValueError:
            target = str(entry.target.relative_to(repository_root))
        if target in overlays:
            raise ValueError(f"duplicate runner overlay target: {target}")
        overlays[target] = entry.source

    local = json.loads((latc_root / "lat-local.json").read_text())
    for kind in ("added", "modified"):
        for item in local.get(kind, []):
            imported_name = item["path"]
            if not item.get("generated"):
                imported = _resolve_below(latc_root, imported_name)
                relative = str(Path(imported_name).relative_to("lat"))
                overlays.setdefault(relative, imported)

    if without_aot_v2:
        variant = _read_manifest(latc_root).get(
            "runner_variants", {}).get("without-aot-v2")
        if not variant:
            raise ValueError("missing without-aot-v2 runner variant")
        overlays[variant["target"]] = _resolve_below(
            repository_root, variant["source"]
        )
    return overlays
