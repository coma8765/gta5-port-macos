import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class GuardTest(unittest.TestCase):
    def test_allowlist(self):
        repo = 'coma8765/gta5-port-macos'
        with tempfile.TemporaryDirectory() as directory:
            event = Path(directory) / 'event'
            context = dict(GITHUB_REPOSITORY=repo, GITHUB_ACTOR='coma8765',
                           GITHUB_EVENT_NAME='pull_request', GITHUB_EVENT_PATH=str(event),
                           GITHUB_WORKFLOW_REF=repo + '/.github/workflows/macos.yml@refs/pull/7/merge')

            def allowed(source=repo, owner='coma8765', base='master', action='synchronize', label='', **changes):
                event.write_text(json.dumps({'action': action, 'label': {'name': label}, 'pull_request': {
                    'user': {'login': owner}, 'head': {'repo': {'full_name': source}},
                    'base': {'ref': base}}}))
                return subprocess.run([sys.executable, '-I', Path(__file__).with_name('guard.py')],
                                      env={**context, **changes}, capture_output=True).returncode == 0

            self.assertTrue(allowed())
            labels = context['GITHUB_WORKFLOW_REF'].replace('/macos.yml', '/metal.yml')
            self.assertFalse(allowed(GITHUB_WORKFLOW_REF=labels))
            self.assertFalse(allowed(action='labeled', label='other', GITHUB_WORKFLOW_REF=labels))
            self.assertTrue(allowed(action='labeled', label='metal-photo', GITHUB_WORKFLOW_REF=labels))
            self.assertFalse(allowed(source='fork/project'))
            self.assertFalse(allowed(owner='contributor'))
            self.assertFalse(allowed(base='other'))
            self.assertFalse(allowed(GITHUB_ACTOR='contributor'))
            self.assertFalse(allowed(GITHUB_EVENT_NAME='push'))
            self.assertFalse(allowed(GITHUB_WORKFLOW_REF=repo + '/.github/workflows/a.yml@refs/pull/7/merge'))


if __name__ == '__main__':
    unittest.main()
