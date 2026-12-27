import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HOST = ROOT / 'hosts/godot'

# Not run by check.sh, and why.
BY_HAND = {
    'font_warmup_render_tests': 'a timing and a picture to look at; needs WEVA_WARMUP_IMAGE',
    'opacity_group_tests': 'check_opacity_groups.py: compares two renderers, one of them Vulkan',
    'retained_canvas_tests': 'check_retained_canvas.py: the same, for WEVA_GODOT_RETAIN_BATCHES',
}


def scenes():
    return {p.stem for p in (HOST / 'project').glob('*_tests.tscn')}


class GodotSceneListTests(unittest.TestCase):
    """A suite no list names can go red with every gate green."""

    def test_the_gate_runs_every_suite(self):
        gate = (ROOT / 'check.sh').read_text(encoding='utf-8')
        missing = {s for s in scenes() if not re.search(rf'\b{s}\b', gate)}
        self.assertEqual(missing, set(BY_HAND))

    def test_the_host_runner_names_scenes_that_exist(self):
        listed = re.search(r'SCENES = \[(.*?)\]', (HOST / 'run_host_suite.py').read_text(encoding='utf-8'), re.S).group(1)
        names = set(re.findall(r"'(\w+)'", listed))
        self.assertEqual({n for n in names if not (HOST / 'project' / f'{n}.tscn').is_file()}, set())
        # It is headless; these need a window.
        self.assertEqual(scenes() - names - set(BY_HAND), {'layer_order_tests'})


if __name__ == '__main__':
    unittest.main()
