#!/usr/bin/env python3
"""Render opacity groups with both Godot backends and retain pixels/identities."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import build_metadata

EXPECTED_ERROR = "ERROR: Weva Godot unsupported backdrop dependency: a descendant filter reads an opacity owner's filtered parent backdrop. Frame rejected; no CPU or flattened fallback."

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--godot', type=Path, required=True)
    parser.add_argument('--project', type=Path, default=Path(__file__).parent / 'project')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    project, engine, out = args.project.resolve(), args.godot.resolve(), args.output.resolve()
    library = project / 'addons/weva/bin' / ('weva_godot.dll' if os.name == 'nt' else 'libweva_godot.so')
    metadata = json.loads(Path(str(library) + '.build.json').read_text())
    if metadata['library_sha256'] != build_metadata.sha256(library) or metadata['source']['sha256'] != build_metadata.source_hash(root):
        raise RuntimeError('Library must match its metadata and current source')
    out.mkdir(parents=True, exist_ok=False)
    runs = []
    for renderer in ['gl_compatibility', 'mobile']:
        folder = out / renderer
        folder.mkdir()
        env = {k:v for k,v in os.environ.items() if not k.startswith('WEVA_')}
        env.update(WEVA_OPACITY_TEST_OUT=str(folder), GODOT_SILENCE_ROOT_WARNING='1')
        command = [str(engine), '--audio-driver', 'Dummy', '--rendering-method', renderer,
                   '--path', str(project), '--scene', 'res://opacity_group_tests.tscn', '--quit-after', '300']
        result = subprocess.run(command, env=env, text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=120)
        (folder / 'run.log').write_text(result.stdout)
        errors = [line for line in result.stdout.splitlines() if 'ERROR:' in line or line.startswith('FAIL')]
        pixels = json.loads((folder / 'pixels.json').read_text()) if (folder / 'pixels.json').is_file() else {}
        passed = result.returncode == 0 and errors == [EXPECTED_ERROR] and pixels.get('checks') == 13 and pixels.get('failures') == 0
        runs.append(dict(renderer=renderer, passed=passed, exit=result.returncode, pixels=pixels))
        print(renderer + ': ' + ('PASS' if passed else 'FAIL'), flush=True)
    receipt = dict(passed=all(r['passed'] for r in runs), engine_sha256=build_metadata.sha256(engine),
                   library_sha256=metadata['library_sha256'], source_sha256=metadata['source']['sha256'],
                   dependency_patch_sha256=build_metadata.sha256(root/'Tools/godot-backdrop-repro/godot-transparent-backbuffer.patch'), runs=runs)
    (out / 'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    return 0 if receipt['passed'] else 1

if __name__ == '__main__':
    raise SystemExit(main())
