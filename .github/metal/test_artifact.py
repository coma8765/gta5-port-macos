import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
import zipfile

from artifact import REPO, select
from receive import prepare, receive, unpack


class ArtifactTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.work = Path(folder.name)
        self.sha = 'a' * 64
        self.pr = dict(number=42, head=dict(sha=self.sha), base=dict(ref='master'))
        self.build = dict(path='.github/workflows/macos.yml', event='pull_request',
                          actor=dict(login='coma8765'), head_repository=dict(full_name=REPO),
                          head_sha=self.sha, pull_requests=[self.pr])
        self.asset = dict(name='metal-' + self.sha, expired=False, id=123,
                          size_in_bytes=10, digest='sha256:' + 'b'*64)

    def test_exact_pr(self):
        self.assertEqual(select(self.build, [self.asset], 42, self.sha, False), [self.asset])
        for field in (dict(head_sha='b'*64), dict(path='other.yml'), dict(event='push'),
                      dict(head_repository=dict(full_name='fork/other')), dict(pull_requests=[])):
            with self.assertRaises(ValueError):
                select({**self.build, **field}, [self.asset], 42, self.sha, False)

    def test_missing_expired_duplicate_or_no_cli(self):
        for items in ([], [dict(self.asset, expired=True)], [self.asset]*2):
            with self.assertRaises(ValueError):
                select(self.build, items, 42, self.sha, False)
        with self.assertRaises(ValueError):
            select(self.build, [self.asset], 42, self.sha, True)

    def test_stale_commit(self):
        stale = dict(state='open', user=dict(login='coma8765'), head=dict(sha='b'*64))
        with patch('receive.time.sleep'), patch('receive.api', side_effect=[self.build, stale, stale]):
            with self.assertRaises(ValueError):
                prepare('e'*32, 'check', '1', '42', self.sha, self.work, 1)

    def test_tampered(self):
        def download(*args, **kw):
            kw['stdout'].write(b'0123456789')
        with patch('receive.subprocess.run', side_effect=download):
            with self.assertRaisesRegex(ValueError, 'integrity'):
                receive('e'*32, self.asset, self.work, 1)

    def test_zip_paths(self):
        for path in ('../escape', '/absolute', 'ps5-cli/../../escape'):
            archive = io.BytesIO()
            with zipfile.ZipFile(archive, 'w') as z:
                z.writestr(path, b'bad')
            with self.assertRaises(ValueError):
                unpack(archive, self.work, cli=True)
