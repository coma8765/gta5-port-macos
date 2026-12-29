"""Validate GitHub's build identity on both sides of the Podman boundary."""
import re

REPO = 'coma8765/gta5-port-macos'
OWNER = REPO.split('/')[0]
CLI = 'ps5-cli-macos-arm64.zip'
LIMIT = 100 * 1024 * 1024
REQUEST = rb'([0-9a-f]{32}) (check|photo|video|build|frames|baseline) ([1-9][0-9]{0,14}) ([1-9][0-9]{0,14}) ([0-9a-f]{64}|[0-9a-f]{40}) ([0-9]{10})'


def verify_build(build, number, sha):
    if not (build['path'] == '.github/workflows/macos.yml'
            and build['event'] == 'pull_request'
            and build['actor']['login'] == OWNER
            and build['head_repository']['full_name'] == REPO
            and build['head_sha'] == sha
            and any(pr['number'] == number and pr['base']['ref'] == 'master'
                    and pr['head']['sha'] == sha for pr in build['pull_requests'])):
        raise ValueError('Wrong PR build')


def select(build, items, number, sha, media):
    verify_build(build, number, sha)
    files = []
    for name in ['metal-' + sha] + ([CLI] if media else []):
        matches = [item for item in items if item['name'] == name]
        if len(matches) != 1 or matches[0]['expired']:
            raise ValueError('Missing or expired artifact')
        item = matches[0]
        if not (0 < item['size_in_bytes'] <= LIMIT and
                re.fullmatch('sha256:[0-9a-f]{64}', item['digest'] or '')):
            raise ValueError('Invalid artifact metadata')
        files.append(item)
    return files
