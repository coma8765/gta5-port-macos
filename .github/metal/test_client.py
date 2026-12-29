import io
import json
import os
from pathlib import Path
import runpy
import sys
import tempfile
import unittest
from unittest.mock import patch


class FrameClientTest(unittest.TestCase):
    def test_both_paths_export_only_verified_rows(self):
        with tempfile.TemporaryDirectory() as folder:
            event = Path(folder)/'event'
            output = Path(folder)/'output'
            event.write_text(json.dumps(dict(action='synchronize', pull_request=dict(
                number=7, head=dict(sha='a'*64), base=dict(sha='b'*64)))))
            env = dict(GITHUB_REPOSITORY='coma8765/gta5-port-macos', GITHUB_EVENT_PATH=str(event),
                       GITHUB_RUN_ID='12', GITHUB_OUTPUT=str(output), GH_TOKEN='test')
            script = Path(__file__).with_name('client.py')
            for mode, revision in [('frames', 'a'), ('baseline', 'b')]:
                def answer(path, dest):
                    self.assertEqual(str(dest), '/tmp/metal-request')
                    self.assertIn(f' {mode} 12 7 ', path.read_text())
                    path.write_text(json.dumps(dict(ok=True, message='done', revision=revision*64,
                                                    frames=[[963, 1, 2, 3]])))

                def local_path(name):
                    return event.parent / name.rsplit('/', 1)[-1]

                with patch('pathlib.Path', side_effect=local_path), patch.dict(os.environ, env), patch.object(sys, 'argv', [str(script), mode]), \
                     patch.object(Path, 'replace', answer), patch('artifact.select', return_value=[]), \
                     patch('urllib.request.urlopen', side_effect=lambda *a, **kw: io.BytesIO(b'{"id":12,"artifacts":[]}')), \
                     patch('sys.stdout', io.StringIO()), self.assertRaises(SystemExit) as done:
                    runpy.run_path(str(script), run_name='__main__')
                self.assertEqual(done.exception.code, 0)
                self.assertEqual(output.read_text(), 'frames=[[963,1,2,3]]\n')
                output.unlink()
